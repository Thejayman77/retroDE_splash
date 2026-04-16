// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
// ============================================================================
// coco2_cart_load.c — CoCo2 cart load / eject / reset orchestration
// ============================================================================
// Owns the exact preserved boot sequence from coco2_loader.c:498 —
// the delays and barriers are load-bearing and MUST match the standalone
// loader's sequence exactly. Changing them can break BASIC boot.
//
// Reset lifecycle (same every time, whether loading cart or booting bare):
//
//   1. *core_ctrl = CORE_CTRL_RESET;           dmb();  usleep(1000);
//   2. stage Extended BASIC  (0x100000)         dmb();
//   3. stage Color BASIC     (0x102000)         dmb();
//   4. stage cart if present (0x104000)         dmb();
//   5. write MACHINE_CFG (while still in reset) dmb();
//   6. *core_ctrl = RESET | ROM_LOADED;         dmb();  usleep(100);
//   7. *core_ctrl = ROM_LOADED;                 dmb();  (release reset)
//
// The backend state transitions to either RUNNING_BASIC (cart_path == NULL)
// or RUNNING_CART (cart_path != NULL).
// ============================================================================

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>

#include "bridge_common.h"   // dmb()
#include "coco2_backend.h"

// ---------------------------------------------------------------
// Load a cart ROM into a freshly malloc'd buffer
// ---------------------------------------------------------------
// Copied from coco2_bios_load.c's load_rom_file but with a different name
// so both translation units can be linked without a static-name clash
// (both are static in their own file anyway — but keeping the two copies
// simple beats inventing a shared header just for one helper).
static long cart_load_file(const char *path, uint8_t **buf_out)
{
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        fprintf(stderr, "coco2: cannot open cart '%s': %s\n", path, strerror(errno));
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
        fprintf(stderr, "coco2: cart '%s' is empty or invalid\n", path);
        fclose(fp);
        return -1;
    }

    uint8_t *buf = (uint8_t *)malloc((size_t)size);
    if (!buf) {
        fprintf(stderr, "coco2: out of memory for %ld-byte cart '%s'\n", size, path);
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
// Write MACHINE_CFG register from persisted settings
// ---------------------------------------------------------------
// Bit layout (matches coco2_hps_bridge.sv:214):
//   [0]     artifact_phase     (0=normal, 1=reverse)
//   [1]     artifact_disable   (inverted — 0=enabled, 1=disabled)
//   [2]     overscan
//   [14:13] scale_mode         (0=integer, 1=fit, 2=full)
void coco2_apply_machine_cfg(coco2_session_t *s)
{
    volatile uint32_t *cfg_reg =
        (volatile uint32_t *)(s->base + COCO2_MACHINE_CFG_OFF);

    uint32_t cfg = 0;
    if (s->cfg_artifact_phase)   cfg |= COCO2_CFG_ARTIFACT_PHASE;
    if (!s->cfg_artifact_enable) cfg |= COCO2_CFG_ARTIFACT_DISABLE;
    if (s->cfg_overscan)         cfg |= COCO2_CFG_OVERSCAN;
    cfg |= ((uint32_t)s->cfg_scale_mode & 0x3u) << COCO2_CFG_SCALE_SHIFT;

    *cfg_reg = cfg;
    dmb();
}

// ---------------------------------------------------------------
// Write NTSC_TUNE register from persisted settings
// ---------------------------------------------------------------
// Field packing matches coco2_hps_bridge.sv:313-318. All five fields
// are sampled combinationally by coco2_artifact_stage so writes take
// effect on the next frame — no reset needed.
void coco2_apply_ntsc_tune(coco2_session_t *s)
{
    volatile uint32_t *tune_reg =
        (volatile uint32_t *)(s->base + COCO2_NTSC_TUNE_OFF);

    uint32_t v = 0;
    v |= ((uint32_t)(s->cfg_ntsc_phase       & 0x03u)) << COCO2_NTSC_PHASE_SHIFT;
    v |= ((uint32_t)(s->cfg_ntsc_parity      & 0x01u)) << COCO2_NTSC_PARITY_SHIFT;
    v |= ((uint32_t)(s->cfg_ntsc_u_gain      & 0xFFu)) << COCO2_NTSC_U_GAIN_SHIFT;
    v |= ((uint32_t)(s->cfg_ntsc_black_floor & 0xFFu)) << COCO2_NTSC_BLACK_SHIFT;
    v |= ((uint32_t)(s->cfg_ntsc_v_gain      & 0xFFu)) << COCO2_NTSC_V_GAIN_SHIFT;

    *tune_reg = v;
    dmb();
}

// ---------------------------------------------------------------
// Full boot sequence: reset → stage → rom_loaded → release
// ---------------------------------------------------------------
// If cart_path is NULL, boots bare (BASIC prompt).
// If cart_path is non-NULL, stages the cart and enters RUNNING_CART.
//
// This is the ONLY function that touches CORE_CTRL's reset bit during the
// boot sequence. The caller must not pre-assert reset — this function
// handles all of that and leaves the core running on success.
int coco2_cart_load(coco2_session_t *s, const char *cart_path)
{
    if (!s || !s->base) {
        fprintf(stderr, "coco2: coco2_cart_load: null session\n");
        return -1;
    }

    volatile uint32_t *core_ctrl =
        (volatile uint32_t *)(s->base + COCO2_CORE_CTRL_OFF);

    // ---- Pre-load cart file into memory (before asserting reset) ----
    // This keeps the core-in-reset window as short as possible — file I/O
    // errors bail out cleanly without having to unwind a reset state.
    uint8_t *cart_buf = NULL;
    long cart_size = 0;

    if (cart_path && cart_path[0] != '\0') {
        cart_size = cart_load_file(cart_path, &cart_buf);
        if (cart_size < 0)
            return -1;
        if (cart_size > COCO2_ROM_CART_MAX) {
            fprintf(stderr, "coco2: cart '%s' is %ld bytes, truncating to %d\n",
                    cart_path, cart_size, COCO2_ROM_CART_MAX);
            cart_size = COCO2_ROM_CART_MAX;
        }
    }

    // ---- Step 1: assert reset, clear rom_loaded ----
    *core_ctrl = COCO2_CORE_CTRL_RESET;
    dmb();
    usleep(1000);

    // ---- Steps 2–3: stage Extended BASIC + Color BASIC ----
    if (coco2_bios_load(s) != 0) {
        fprintf(stderr, "coco2: BIOS stage failed — leaving core in reset\n");
        free(cart_buf);
        return -1;
    }

    // ---- Step 4: stage cart (or force cart_loaded=0 on eject) ----
    //
    // dragoncoco tracks cart presence via a `cart_loaded` flag that
    // latches on the falling edge of ioctl_download (see
    // dragoncoco.sv:409-416). At that moment, if the last ioctl_index
    // was 1 (cart slot), cart_loaded captures (ioctl_addr > 0x100):
    //     > 0x100  → cart_loaded = 1 → CART line asserted → FIRQ on
    //                reset → BIOS jumps to $C000 (the cart entry point)
    //     ≤ 0x100  → cart_loaded = 0 → CART line deasserted → BASIC
    //                boots normally and $C000-$FEFF reads as 0xFF
    //
    // For a real cart load, we push the full 16 KB so ioctl_addr ends
    // at 0x3FFF → cart_loaded latches to 1 → the game starts. ✓
    //
    // For eject / bare BASIC boot, we do NOT wipe the cart BRAM (doing
    // so pushes ioctl_addr past 0x100 and leaves cart_loaded=1, which
    // then FIRQs into all-zero cart content and hangs). Instead, we
    // emit a tiny "phantom" 4-byte write at the start of the cart
    // slot so that the next ioctl_download falling edge sees
    // load_cart=1 with ioctl_addr=3 (≤ 0x100) and latches
    // cart_loaded=0. The old cart content in BRAM is masked by
    // romC_dout_mux returning 0xFF when cart_loaded=0, so it's
    // harmless to leave in place.
    //
    // This also hardens cold boot: dragoncoco's cart_loaded register
    // has no reset default and isn't cleared by roms_reset_pulse, so
    // its power-on value was previously undefined. The phantom write
    // forces a known state on every bare-BASIC boot.
    if (cart_buf) {
        if (coco2_bios_push_rom_data(s->base, COCO2_ROM_CART_OFF,
                                      cart_buf, (uint32_t)cart_size) != 0) {
            fprintf(stderr, "coco2: cart stage failed — leaving core in reset\n");
            free(cart_buf);
            return -1;
        }
        printf("coco2: staged cart: %s (%ld bytes → CPU 0xC000)\n",
               cart_path, cart_size);
        dmb();
        free(cart_buf);
    } else {
        // Phantom write: 4 zero bytes at the start of the cart slot.
        // This triggers load_cart=1 on the next ioctl_download falling
        // edge with ioctl_addr ending at 3, latching cart_loaded=0.
        uint8_t zero4[4] = {0, 0, 0, 0};
        if (coco2_bios_push_rom_data(s->base, COCO2_ROM_CART_OFF,
                                      zero4, 4) != 0) {
            fprintf(stderr, "coco2: cart phantom write failed — leaving core in reset\n");
            return -1;
        }
        printf("coco2: cleared cart_loaded flag (phantom 4-byte write to cart slot)\n");
        dmb();
    }

    // ---- Step 5: write MACHINE_CFG + NTSC_TUNE while still in reset ----
    coco2_apply_machine_cfg(s);
    coco2_apply_ntsc_tune(s);

    // ---- Step 6: set rom_loaded (still in reset) ----
    *core_ctrl = COCO2_CORE_CTRL_RESET | COCO2_CORE_CTRL_ROM_LOADED;
    dmb();
    usleep(100);

    // ---- Step 7: release reset → core starts executing ----
    *core_ctrl = COCO2_CORE_CTRL_ROM_LOADED;
    dmb();

    // ---- Update backend state ----
    if (cart_path && cart_path[0] != '\0') {
        strncpy(s->current_cart, cart_path, sizeof(s->current_cart) - 1);
        s->current_cart[sizeof(s->current_cart) - 1] = '\0';
        strncpy(s->last_cart, cart_path, sizeof(s->last_cart) - 1);
        s->last_cart[sizeof(s->last_cart) - 1] = '\0';
        s->core_state = COCO2_CORE_RUNNING_CART;
        printf("coco2: running cart '%s'\n", cart_path);
    } else {
        s->current_cart[0] = '\0';
        s->core_state = COCO2_CORE_RUNNING_BASIC;
        printf("coco2: running BASIC prompt (no cart)\n");
    }

    return 0;
}

// ---------------------------------------------------------------
// Eject cart → reboot to BASIC prompt
// ---------------------------------------------------------------
// Equivalent to coco2_cart_load(s, NULL) but clears s->current_cart first
// and logs the eject event. Preserves s->last_cart so the OSD can show
// "last loaded: foo.ccc" as a hint on the next browser entry.
int coco2_cart_eject(coco2_session_t *s)
{
    if (!s)
        return -1;

    if (s->core_state != COCO2_CORE_RUNNING_CART) {
        // Not running a cart — nothing to eject
        return 0;
    }

    printf("coco2: ejecting cart '%s'\n", s->current_cart);
    s->current_cart[0] = '\0';

    return coco2_cart_load(s, NULL);
}
