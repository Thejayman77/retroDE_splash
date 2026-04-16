// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
#define _GNU_SOURCE
// ============================================================================
// ao486_bios_load.c — BIOS Loading for ao486 Backend
// ============================================================================
// Loads system BIOS and VGA BIOS into LPDDR4B via the bridge register loader.
// Extracted from ao486_loader.c load_file_to_lpddr4b().
// ============================================================================

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>

#include "ao486_backend.h"

static int ao486_wait_for_emif_calibration(volatile uint8_t *base,
                                           int timeout_ms,
                                           const char *context)
{
    volatile uint32_t *loader_status = (volatile uint32_t *)(base + LOADER_STATUS_OFF);
    volatile uint32_t *lpddr_flags   = (volatile uint32_t *)(base + LPDDR_FLAGS_OFF);
    volatile uint32_t *mem_status    = (volatile uint32_t *)(base + MEM_STATUS_OFF);
    volatile uint32_t *mem_error     = (volatile uint32_t *)(base + MEM_ERROR_OFF);

    if (context && *context)
        printf("ao486: waiting for EMIF calibration (%s)...\n", context);
    else
        printf("ao486: waiting for EMIF calibration...\n");

    for (int i = 0; i < timeout_ms; i++) {
        uint32_t st = *loader_status;
        if (st & 2) {
            printf("ao486: EMIF calibrated (LOADER_STATUS=0x%08X LPDDR_FLAGS=0x%08X MEM_STATUS=0x%08X)\n",
                   st, *lpddr_flags, *mem_status);
            return 0;
        }
        usleep(1000);
    }

    fprintf(stderr,
            "ao486: EMIF calibration timeout (LOADER_STATUS=0x%08X LPDDR_FLAGS=0x%08X MEM_STATUS=0x%08X MEM_ERROR=0x%08X)\n",
            *loader_status, *lpddr_flags, *mem_status, *mem_error);
    return -1;
}

// ---------------------------------------------------------------
// Load a file into LPDDR4B at a given x86 physical address
// ---------------------------------------------------------------
int ao486_load_file_to_lpddr4b(volatile uint8_t *base, uint32_t target_addr,
                                const char *filepath, uint32_t max_size,
                                uint32_t *out_size)
{
    volatile uint32_t *loader_addr   = (volatile uint32_t *)(base + LOADER_ADDR_OFF);
    volatile uint32_t *loader_data   = (volatile uint32_t *)(base + LOADER_DATA_OFF);
    volatile uint32_t *loader_status = (volatile uint32_t *)(base + LOADER_STATUS_OFF);

    FILE *fp = fopen(filepath, "rb");
    if (!fp) {
        fprintf(stderr, "ao486: cannot open '%s': %s\n", filepath, strerror(errno));
        return -1;
    }

    fseek(fp, 0, SEEK_END);
    long fsize = ftell(fp);
    fseek(fp, 0, SEEK_SET);

    if (fsize <= 0) {
        fprintf(stderr, "ao486: file '%s' is empty\n", filepath);
        fclose(fp);
        return -1;
    }
    if ((uint32_t)fsize > max_size) {
        fprintf(stderr, "ao486: file '%s' is %ld bytes, max %u\n", filepath, fsize, max_size);
        fclose(fp);
        return -1;
    }

    // Pad to 4-byte alignment
    size_t padded = ((size_t)fsize + 3) & ~3u;
    uint8_t *buf = calloc(1, padded);
    if (!buf) {
        fprintf(stderr, "ao486: malloc(%zu) failed\n", padded);
        fclose(fp);
        return -1;
    }

    if (fread(buf, 1, (size_t)fsize, fp) != (size_t)fsize) {
        fprintf(stderr, "ao486: failed to read '%s'\n", filepath);
        free(buf);
        fclose(fp);
        return -1;
    }
    fclose(fp);

    // Wait for EMIF calibration.
    if (ao486_wait_for_emif_calibration(base, 10000, filepath) != 0) {
        free(buf);
        return -1;
    }

    // Set starting address
    *loader_addr = target_addr;

    // Write 32-bit words (auto-increment)
    uint32_t *words = (uint32_t *)buf;
    size_t nwords = padded / 4;
    int timeout;

    for (size_t i = 0; i < nwords; i++) {
        timeout = 100000;
        while ((*loader_status & 1) && --timeout > 0) ;
        if (timeout == 0) {
            fprintf(stderr, "ao486: loader busy timeout at word %zu/%zu\n", i, nwords);
            free(buf);
            return -1;
        }
        *loader_data = words[i];
    }

    // Wait for final write
    timeout = 1000;
    while ((*loader_status & 1) && --timeout > 0) ;

    free(buf);
    *out_size = (uint32_t)fsize;
    printf("ao486: loaded '%s' (%u bytes) to 0x%08X\n", filepath, (uint32_t)fsize, target_addr);
    return 0;
}

// ---------------------------------------------------------------
// Load all BIOS slots from the manifest
// ---------------------------------------------------------------
int ao486_load_bios(ao486_session_t *s)
{
    volatile uint8_t *base = s->base;

    volatile uint32_t *cfg1 = (volatile uint32_t *)(base + CFG1_OFF);
    volatile uint32_t *ctrl = (volatile uint32_t *)(base + CORE_CTRL_OFF);

    // The generic core-ready bit is not enough for ao486; wait until the
    // LPDDR loader sees EMIF calibration before touching BIOS staging.
    // 30s timeout to distinguish "slow calibration" from "never calibrates".
    if (ao486_wait_for_emif_calibration(base, 30000, "pre-BIOS") != 0)
        return -1;

    // CORE_CTRL_ROM_LOADED switches the EMIF mux away from the loader.
    // Clear it only if needed, but preserve the caller-managed reset state.
    uint32_t ctrl_val = *ctrl;
    if (ctrl_val & CORE_CTRL_ROM_LOADED) {
        ctrl_val &= ~CORE_CTRL_ROM_LOADED;
        *ctrl = ctrl_val;
        usleep(10000);  // let mux settle across CDC
    }

    // Match the standalone loader: preserve existing CFG1 state, enable LPDDR,
    // mark the base layout valid, and defer *_PRESENT flags until each blob
    // has actually been loaded.
    uint32_t cfg = *cfg1;
    cfg &= ~(CFG1_BIOS_PRESENT | CFG1_VGABIOS_PRESENT);
    cfg |= CFG1_LPDDR_ENABLE | CFG1_LAYOUT_VALID;
    *cfg1 = cfg;

    // Set up memory layout registers
    *(volatile uint32_t *)(base + LPDDR_BASE_LO_OFF) = ARENA_BASE;
    *(volatile uint32_t *)(base + LPDDR_BASE_HI_OFF) = 0;
    *(volatile uint32_t *)(base + LPDDR_SIZE_OFF) = ARENA_SIZE;
    *(volatile uint32_t *)(base + LOWMEM_OFF_OFF) = LOWMEM_X86_OFFSET;
    *(volatile uint32_t *)(base + LOWMEM_SIZE_OFF) = LOWMEM_SIZE;
    *(volatile uint32_t *)(base + HIMEM_OFF_OFF) = HIMEM_X86_OFFSET;
    *(volatile uint32_t *)(base + HIMEM_SIZE_OFF) = HIMEM_SIZE;

    // Load each BIOS slot
    for (int i = 0; i < s->manifest->num_bios; i++) {
        const char *slot = s->manifest->bios[i].slot;
        const char *file = s->manifest->bios[i].file;
        uint32_t actual_size = 0;

        if (strcmp(slot, "bios") == 0) {
            if (ao486_load_file_to_lpddr4b(base, BIOS_X86_OFFSET, file,
                                            BIOS_MAX_SIZE, &actual_size) != 0)
                return -1;
            *(volatile uint32_t *)(base + BIOS_OFF_OFF) = BIOS_X86_OFFSET;
            *(volatile uint32_t *)(base + BIOS_SIZE_OFF) = actual_size;
            cfg |= CFG1_BIOS_PRESENT;
        } else if (strcmp(slot, "vgabios") == 0) {
            if (ao486_load_file_to_lpddr4b(base, VGABIOS_X86_OFFSET, file,
                                            VGABIOS_MAX_SIZE, &actual_size) != 0)
                return -1;
            *(volatile uint32_t *)(base + VGABIOS_OFF_OFF) = VGABIOS_X86_OFFSET;
            *(volatile uint32_t *)(base + VGABIOS_SIZE_OFF) = actual_size;
            cfg |= CFG1_VGABIOS_PRESENT;
        } else {
            fprintf(stderr, "ao486: unknown BIOS slot '%s'\n", slot);
        }
    }

    *cfg1 = cfg;

    // Mark ROM loaded (ctrl already declared at top of function)
    *ctrl = *ctrl | CORE_CTRL_ROM_LOADED;

    // Enable video + audio
    volatile uint32_t *cfg0 = (volatile uint32_t *)(base + CFG0_OFF);
    *cfg0 = *cfg0 | CFG0_VIDEO_EN | CFG0_AUDIO_EN;

    printf("ao486: BIOS loaded, CFG1=0x%08X\n", cfg);
    return 0;
}
