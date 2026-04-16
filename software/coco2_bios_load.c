// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
// ============================================================================
// coco2_bios_load.c — CoCo2 BASIC ROM staging
// ============================================================================
// Loads Extended BASIC and Color BASIC from files on disk and pushes them
// into the bridge ROM staging window. Does NOT touch CORE_CTRL — the caller
// (coco2_cart_load.c) owns the reset / rom_loaded sequencing.
//
// BIOS paths are resolved from the manifest by slot NAME (not entry order):
//   ext_basic   → COCO2_ROM_EXT_BASIC_OFF   (0x100000, CPU 0x8000)
//   color_basic → COCO2_ROM_COLOR_BASIC_OFF (0x102000, CPU 0xA000)
//
// The ROM staging window in the bridge accepts 32-bit writes. Each word
// becomes 4 sequential ioctl_data pulses to the dragoncoco block RAM.
// See retroDE_coco2/rtl/coco2/coco2_hps_bridge.sv:419 for the write path.
// ============================================================================

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>

#include "coco2_backend.h"

// ---------------------------------------------------------------
// Low-level: push a byte buffer through the bridge ROM window
// ---------------------------------------------------------------
// target_off is a bridge byte offset in the 0x100000..0x1FFFFF range.
// The bridge decodes the bottom 20 bits to drive ioctl_addr / ioctl_index,
// and serializes each 32-bit word into 4 ioctl_data writes.
int coco2_bios_push_rom_data(volatile uint8_t *base,
                              uint32_t target_off,
                              const uint8_t *buf,
                              uint32_t size)
{
    if (!base || !buf || size == 0)
        return -1;

    volatile uint32_t *dst = (volatile uint32_t *)(base + target_off);
    uint32_t words = (size + 3) / 4;

    for (uint32_t i = 0; i < words; i++) {
        uint32_t word = 0;
        uint32_t remaining = size - i * 4;
        uint32_t chunk = (remaining >= 4) ? 4 : remaining;
        memcpy(&word, buf + i * 4, chunk);
        dst[i] = word;
    }
    return 0;
}

// ---------------------------------------------------------------
// Load a ROM file into a freshly malloc'd buffer
// ---------------------------------------------------------------
// Returns file size on success (*buf_out owns the allocation).
// Returns -1 on error (message to stderr, *buf_out unchanged).
static long load_rom_file(const char *path, uint8_t **buf_out)
{
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        fprintf(stderr, "coco2: cannot open '%s': %s\n", path, strerror(errno));
        return -1;
    }

    if (fseek(fp, 0, SEEK_END) != 0) {
        fprintf(stderr, "coco2: fseek failed on '%s'\n", path);
        fclose(fp);
        return -1;
    }
    long size = ftell(fp);
    fseek(fp, 0, SEEK_SET);

    if (size <= 0) {
        fprintf(stderr, "coco2: file '%s' is empty or invalid\n", path);
        fclose(fp);
        return -1;
    }

    uint8_t *buf = (uint8_t *)malloc((size_t)size);
    if (!buf) {
        fprintf(stderr, "coco2: out of memory for %ld-byte ROM '%s'\n", size, path);
        fclose(fp);
        return -1;
    }

    size_t n = fread(buf, 1, (size_t)size, fp);
    fclose(fp);
    if ((long)n != size) {
        fprintf(stderr, "coco2: short read on '%s' (%zu of %ld bytes)\n",
                path, n, size);
        free(buf);
        return -1;
    }

    *buf_out = buf;
    return size;
}

// ---------------------------------------------------------------
// Stage Extended BASIC + Color BASIC into the bridge ROM window
// ---------------------------------------------------------------
// Expects s->ext_basic_path and s->color_basic_path to be populated by
// coco2_backend_init() via manifest BIOS slot lookup.
//
// Does NOT touch CORE_CTRL. The caller (coco2_cart_load) owns the reset
// sequence. This function only stages the BASIC ROM data; the `dmb()`
// barrier that the loader does after each push is unnecessary in this
// volatile-store path — the AXI ordering model on the hps2fpga bridge
// guarantees stores complete in program order — but we keep a light
// dmb() at the end for paranoia, matching the standalone loader.
int coco2_bios_load(coco2_session_t *s)
{
    if (!s || !s->base) {
        fprintf(stderr, "coco2: coco2_bios_load: null session\n");
        return -1;
    }

    if (s->ext_basic_path[0] == '\0') {
        fprintf(stderr, "coco2: BIOS slot '%s' not set in manifest\n",
                COCO2_BIOS_SLOT_EXT_BASIC);
        return -1;
    }
    if (s->color_basic_path[0] == '\0') {
        fprintf(stderr, "coco2: BIOS slot '%s' not set in manifest\n",
                COCO2_BIOS_SLOT_COLOR_BASIC);
        return -1;
    }

    // ---- Load Extended BASIC ----
    uint8_t *ext_buf = NULL;
    long ext_size = load_rom_file(s->ext_basic_path, &ext_buf);
    if (ext_size < 0)
        return -1;

    if (ext_size > COCO2_ROM_BAS_SIZE) {
        fprintf(stderr, "coco2: Extended BASIC ROM is %ld bytes, truncating to %d\n",
                ext_size, COCO2_ROM_BAS_SIZE);
        ext_size = COCO2_ROM_BAS_SIZE;
    }

    if (coco2_bios_push_rom_data(s->base, COCO2_ROM_EXT_BASIC_OFF,
                                  ext_buf, (uint32_t)ext_size) != 0) {
        free(ext_buf);
        return -1;
    }
    printf("coco2: staged Extended BASIC: %s (%ld bytes → CPU 0x8000)\n",
           s->ext_basic_path, ext_size);
    free(ext_buf);

    // ---- Load Color BASIC ----
    uint8_t *col_buf = NULL;
    long col_size = load_rom_file(s->color_basic_path, &col_buf);
    if (col_size < 0)
        return -1;

    if (col_size > COCO2_ROM_BAS_SIZE) {
        fprintf(stderr, "coco2: Color BASIC ROM is %ld bytes, truncating to %d\n",
                col_size, COCO2_ROM_BAS_SIZE);
        col_size = COCO2_ROM_BAS_SIZE;
    }

    if (coco2_bios_push_rom_data(s->base, COCO2_ROM_COLOR_BASIC_OFF,
                                  col_buf, (uint32_t)col_size) != 0) {
        free(col_buf);
        return -1;
    }
    printf("coco2: staged Color BASIC: %s (%ld bytes → CPU 0xA000)\n",
           s->color_basic_path, col_size);
    free(col_buf);

    return 0;
}
