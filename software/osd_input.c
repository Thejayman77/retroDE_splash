// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
// ============================================================================
// osd_input.c — Sole Owner of INPUT_P1 / INPUT_P2 / INPUT_P1_RAW
// ============================================================================
// See osd_input.h for architecture notes. This file implements the merge
// owner: per-source state, mutex-serialized updates, socket listener thread
// for remote gamepad producers, and the only code in retrodesd that writes
// bridge offsets 0x040/0x044/0x048.
// ============================================================================

#define _GNU_SOURCE
#include "osd_input.h"
#include "input_common.h"    // for JOY0_REG_OFF, JOY1_REG_OFF, JOY0_RAW_OFF

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <pthread.h>
#include <time.h>

// ---------------------------------------------------------------
// Per-source state
// ---------------------------------------------------------------
// Every lane tracks its own "current believed state" independently. The
// merge owner recomputes the register values from these on every update.
// Disconnect sets connected=0 and clears the buttons — merging a dead
// source contributes nothing.
typedef struct {
    uint32_t buttons_remapped; // contributes to INPUT_P1 or INPUT_P2
    uint32_t buttons_raw;      // contributes to INPUT_P1_RAW (P1 sources only)
    int      connected;        // 0 after explicit disconnect / never seen
    uint64_t last_update_ms;

    // Analog stick state — primarily used by CoCo2 (DAC comparator via
    // bridge offset 0x028) but stored generically in case other cores
    // grow analog needs. Range 0-255, 128 = stick centered. Updated
    // independently of buttons_* so a cart can use analog and digital
    // simultaneously without one pathway invalidating the other.
    uint8_t  analog_x;
    uint8_t  analog_y;
} osd_input_src_state_t;

// ---------------------------------------------------------------
// Release debounce (mirrors the pre-extraction input_daemon behavior,
// with two corrections identified during Phase A board testing)
// ---------------------------------------------------------------
// Applies to face-action buttons only: Y/B/X/A (bits 6-9). D-pad (0-3)
// is excluded because holding a direction + its opposite is a worse
// failure mode than a missed sub-frame tap. Start (bit 4) and Select
// (bit 5) are ALSO excluded because they participate in the OSD open/
// close combo detected by osd_menu_fsm: if the debounce extends the
// Start+Select hold past the FSM's combo threshold after physical
// release, the OSD toggle fires a second time and the menu flickers.
// Missing a Start/Select tap by 16-40 ms is cosmetic; a flickering
// OSD is not.
//
// Additionally, debounce is SKIPPED ENTIRELY when the OSD is open
// (see recompute_and_write_locked). Menu interaction is human-paced
// and benefits from immediate action-button re-press (e.g. cycling
// CPU-speed options by tapping A repeatedly). The 40ms window exists
// to paper over Bluetooth radio dropouts during gameplay, which is
// a concern that doesn't apply to menu navigation.
#define DEBOUNCE_BIT_FIRST  6
#define DEBOUNCE_BIT_LAST   9   // inclusive — covers Y, B, X, A only
#define DEBOUNCE_BIT_COUNT  (DEBOUNCE_BIT_LAST - DEBOUNCE_BIT_FIRST + 1)
#define DEBOUNCE_BIT_MASK   (((1u << DEBOUNCE_BIT_COUNT) - 1u) << DEBOUNCE_BIT_FIRST)

typedef struct {
    uint64_t release_at_ms[DEBOUNCE_BIT_COUNT]; // 0 = not in debounce window
    uint32_t prev_raw;  // previous pre-debounce bitmap for edge detection
} osd_input_debounce_t;

// ---------------------------------------------------------------
// Module state
// ---------------------------------------------------------------
static struct {
    pthread_mutex_t       lock;
    volatile uint8_t     *bridge;
    uint32_t              osd_status_off; // per-backend offset (0x104 common,
                                          // 0x404 legacy ao486)
    osd_input_src_state_t sources[OSD_INPUT_SRC_COUNT];

    // Debounce state. Three independent state machines so that a source
    // reporting different remapped/raw bitmaps (Shield-style A/B swap, where
    // physical A is raw bit 9 but remapped bit 7) sees correct edge detection
    // on each lane — the action bit that transitions on remapped is NOT
    // necessarily the same action bit that transitions on raw.
    osd_input_debounce_t  debounce_p1_remapped;  // for INPUT_P1 (0x040) lane
    osd_input_debounce_t  debounce_p1_raw;       // for INPUT_P1_RAW (0x048) lane
    osd_input_debounce_t  debounce_p2;           // for INPUT_P2 (0x044) lane

    // Last-written register values (for diagnostics + test assertions)
    uint32_t              last_p1;
    uint32_t              last_p2;
    uint32_t              last_raw;

    // Input source filter for diagnostic isolation
    osd_input_filter_t    filter;

    // Test mode: when set, use this clock instead of CLOCK_MONOTONIC.
    // The test advances it manually via osd_input_test_advance_clock().
    int                   test_clock_enabled;
    uint64_t              test_clock_ms;
} g;

// ---------------------------------------------------------------
// Clock helper — CLOCK_MONOTONIC in ms, or the test clock in ms
// ---------------------------------------------------------------
static uint64_t now_ms(void)
{
    if (g.test_clock_enabled)
        return g.test_clock_ms;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000u);
}

// ---------------------------------------------------------------
// Debounce: take a raw pre-debounce bitmap, return post-debounce bitmap
// ---------------------------------------------------------------
// Action buttons (bits 4-9) linger as "pressed" for RELEASE_DEBOUNCE_MS
// after the source reports release. D-pad (bits 0-3) and everything
// above bit 9 pass through unchanged.
//
// Must be called with g.lock held.
static uint32_t debounce_apply(osd_input_debounce_t *d, uint32_t raw)
{
#if OSD_INPUT_RELEASE_DEBOUNCE_MS == 0
    // Debounce disabled — pass through unchanged
    d->prev_raw = raw;
    return raw;
#endif
    uint64_t ms = now_ms();
    uint32_t falling = d->prev_raw & ~raw & DEBOUNCE_BIT_MASK;
    uint32_t out = raw;

    for (int i = 0; i < DEBOUNCE_BIT_COUNT; i++) {
        uint32_t mask = 1u << (DEBOUNCE_BIT_FIRST + i);

        if (raw & mask) {
            // Currently pressed — clear any pending release timer.
            d->release_at_ms[i] = 0;
        } else if (falling & mask) {
            // Just released this update — start timer, hold the bit.
            d->release_at_ms[i] = ms + OSD_INPUT_RELEASE_DEBOUNCE_MS;
            out |= mask;
        } else if (d->release_at_ms[i] != 0) {
            // In the debounce window — keep held until timer expires.
            if (ms < d->release_at_ms[i])
                out |= mask;
            else
                d->release_at_ms[i] = 0;
        }
    }

    d->prev_raw = raw;
    return out;
}

// ---------------------------------------------------------------
// Recompute + write — the ONLY code that touches the three registers
// ---------------------------------------------------------------
// Must be called with g.lock held.
static void recompute_and_write_locked(void)
{
    if (!g.bridge) return;

    // ---- Determine filter + OSD state ----
    int osd_open_early = 0;
    if (g.osd_status_off != 0) {
        volatile uint32_t *osd_status =
            (volatile uint32_t *)(g.bridge + g.osd_status_off);
        osd_open_early = (*osd_status & 0x1u) ? 1 : 0;
    }
    // Filter bypassed when OSD is open — all sources contribute for menu recovery
    osd_input_filter_t eff_filter = osd_open_early ? OSD_INPUT_FILTER_ALL : g.filter;

    // ---- Assemble P1-facing state (gameplay lane — filter applies) ----
    uint32_t p1_remapped_pre = 0;
    uint32_t p1_raw_pre      = 0;

    // Keyboard: always contributes to raw lane (menu recovery);
    // contributes to gameplay lane only when filter is ALL
    if (g.sources[OSD_INPUT_SRC_KEYBOARD].connected) {
        uint32_t b = g.sources[OSD_INPUT_SRC_KEYBOARD].buttons_remapped;
        p1_raw_pre |= b;  // always in raw (menu lane)
        if (eff_filter == OSD_INPUT_FILTER_ALL)
            p1_remapped_pre |= b;
    }

    // BT gamepad: contributes when filter is ALL or BT_ONLY
    if (g.sources[OSD_INPUT_SRC_P1_GAMEPAD].connected &&
        (eff_filter == OSD_INPUT_FILTER_ALL || eff_filter == OSD_INPUT_FILTER_BT_ONLY)) {
        p1_remapped_pre |= g.sources[OSD_INPUT_SRC_P1_GAMEPAD].buttons_remapped;
        p1_raw_pre      |= g.sources[OSD_INPUT_SRC_P1_GAMEPAD].buttons_raw;
    }

    // KBD remote: same rules as keyboard
    if (g.sources[OSD_INPUT_SRC_KBD_REMOTE].connected) {
        uint32_t b = g.sources[OSD_INPUT_SRC_KBD_REMOTE].buttons_remapped;
        p1_raw_pre |= b;
        if (eff_filter == OSD_INPUT_FILTER_ALL)
            p1_remapped_pre |= b;
    }

    // DS2 wired: contributes when filter is ALL or DS2_ONLY
    if (g.sources[OSD_INPUT_SRC_DS2_WIRED].connected &&
        (eff_filter == OSD_INPUT_FILTER_ALL || eff_filter == OSD_INPUT_FILTER_DS2_ONLY)) {
        uint32_t b = g.sources[OSD_INPUT_SRC_DS2_WIRED].buttons_remapped;
        p1_remapped_pre |= b;
        p1_raw_pre      |= b;  // DS2 has no remap — same for both lanes
    }

    // ---- Assemble P2-facing state ----
    uint32_t p2_remapped_pre = 0;
    if (g.sources[OSD_INPUT_SRC_P2_GAMEPAD].connected &&
        (eff_filter == OSD_INPUT_FILTER_ALL || eff_filter == OSD_INPUT_FILTER_BT_ONLY)) {
        p2_remapped_pre |= g.sources[OSD_INPUT_SRC_P2_GAMEPAD].buttons_remapped;
    }

    // ---- Debounce gate: skip entirely when OSD is open ----
    uint32_t p1_remapped, p1_raw, p2_remapped;
    if (osd_open_early) {
        // Pass-through: reset the per-lane debounce edge state so the
        // first release event AFTER the OSD closes is treated as a
        // fresh edge, not a continuation of a stale window.
        memset(&g.debounce_p1_remapped, 0, sizeof(g.debounce_p1_remapped));
        memset(&g.debounce_p1_raw,      0, sizeof(g.debounce_p1_raw));
        memset(&g.debounce_p2,          0, sizeof(g.debounce_p2));
        p1_remapped = p1_remapped_pre;
        p1_raw      = p1_raw_pre;
        p2_remapped = p2_remapped_pre;
    } else {
        // ---- Apply release debounce (three independent lanes) ----
        // The raw lane MUST use its own debounce state, because a remap
        // (Shield physical A → raw bit 9, remapped bit 7) means the two
        // lanes see transitions on different bit positions and cannot
        // share edge state.
        p1_remapped = debounce_apply(&g.debounce_p1_remapped, p1_remapped_pre);
        p1_raw      = debounce_apply(&g.debounce_p1_raw,      p1_raw_pre);
        p2_remapped = debounce_apply(&g.debounce_p2,          p2_remapped_pre);
    }

    // ---- Write registers ----
    volatile uint32_t *reg_p1  = (volatile uint32_t *)(g.bridge + JOY0_REG_OFF);
    volatile uint32_t *reg_p2  = (volatile uint32_t *)(g.bridge + JOY1_REG_OFF);
    volatile uint32_t *reg_raw = (volatile uint32_t *)(g.bridge + JOY0_RAW_OFF);

    *reg_p1  = p1_remapped;
    *reg_p2  = p2_remapped;
    *reg_raw = p1_raw;
    DMB_OSHST();  // ensure all bridge writes are visible before mutex release

    g.last_p1  = p1_remapped;
    g.last_p2  = p2_remapped;
    g.last_raw = p1_raw;
}

// ---------------------------------------------------------------
// Public API — local feed
// ---------------------------------------------------------------
void osd_input_update_local(osd_input_src_t src, uint32_t buttons)
{
    osd_input_update_local_ext(src, buttons, buttons);
}

// ---------------------------------------------------------------
// Analog-stick update (unused by most cores; CoCo2 is the first consumer)
// ---------------------------------------------------------------
void osd_input_update_analog(osd_input_src_t src, uint8_t x, uint8_t y)
{
    if ((unsigned)src >= OSD_INPUT_SRC_COUNT) return;
    pthread_mutex_lock(&g.lock);
    g.sources[src].analog_x = x;
    g.sources[src].analog_y = y;
    // Don't flip `connected` from analog — buttons_* path is the canonical
    // presence indicator. Don't recompute register writes either; analog
    // isn't merged into the button registers, it's read per-core through
    // osd_input_get_analog() below.
    pthread_mutex_unlock(&g.lock);
}

// Read the analog axes for a given source. If the source is disconnected
// or has never reported, returns centered (128, 128). Thread-safe.
void osd_input_get_analog(osd_input_src_t src, uint8_t *x_out, uint8_t *y_out)
{
    uint8_t x = 128, y = 128;
    if ((unsigned)src < OSD_INPUT_SRC_COUNT) {
        pthread_mutex_lock(&g.lock);
        x = g.sources[src].analog_x;
        y = g.sources[src].analog_y;
        pthread_mutex_unlock(&g.lock);
    }
    if (x_out) *x_out = x;
    if (y_out) *y_out = y;
}

void osd_input_update_local_ext(osd_input_src_t src,
                                  uint32_t buttons_remapped,
                                  uint32_t buttons_raw)
{
    if ((int)src < 0 || (int)src >= OSD_INPUT_SRC_COUNT) return;

    pthread_mutex_lock(&g.lock);
    g.sources[src].buttons_remapped = buttons_remapped;
    g.sources[src].buttons_raw      = buttons_raw;
    g.sources[src].connected        = 1;
    g.sources[src].last_update_ms   = now_ms();
    recompute_and_write_locked();
    pthread_mutex_unlock(&g.lock);
}

// ---------------------------------------------------------------
// Reset all (core load/switch hook)
// ---------------------------------------------------------------
void osd_input_reset_all(void)
{
    pthread_mutex_lock(&g.lock);
    for (int i = 0; i < OSD_INPUT_SRC_COUNT; i++) {
        g.sources[i].buttons_remapped = 0;
        g.sources[i].buttons_raw      = 0;
        g.sources[i].connected        = 0;
        g.sources[i].last_update_ms   = 0;
    }
    memset(&g.debounce_p1_remapped, 0, sizeof(g.debounce_p1_remapped));
    memset(&g.debounce_p1_raw,      0, sizeof(g.debounce_p1_raw));
    memset(&g.debounce_p2,          0, sizeof(g.debounce_p2));
    recompute_and_write_locked();
    pthread_mutex_unlock(&g.lock);
}

// ---------------------------------------------------------------
// Active debounce tick
// ---------------------------------------------------------------
// Check all three debounce lanes for expired timers. If any timer
// expired, recompute and rewrite the bridge registers so the held
// bit finally drops. Called every poll iteration from the input thread.
void osd_input_tick(void)
{
#if OSD_INPUT_RELEASE_DEBOUNCE_MS == 0
    return;  // debounce disabled — nothing to expire
#endif
    uint64_t ms = now_ms();
    int any_expired = 0;

    pthread_mutex_lock(&g.lock);

    // Scan all three lanes for active timers that have expired
    osd_input_debounce_t *lanes[] = {
        &g.debounce_p1_remapped,
        &g.debounce_p1_raw,
        &g.debounce_p2,
    };
    for (int lane = 0; lane < 3; lane++) {
        for (int i = 0; i < DEBOUNCE_BIT_COUNT; i++) {
            if (lanes[lane]->release_at_ms[i] != 0 &&
                ms >= lanes[lane]->release_at_ms[i]) {
                lanes[lane]->release_at_ms[i] = 0;
                any_expired = 1;
            }
        }
    }

    if (any_expired)
        recompute_and_write_locked();

    pthread_mutex_unlock(&g.lock);
}

// ---------------------------------------------------------------
// DS2 wired controller helpers
// ---------------------------------------------------------------
int osd_input_read_ds2_regs(uint32_t *status_out, uint32_t *buttons_out)
{
    pthread_mutex_lock(&g.lock);
    if (!g.bridge) {
        pthread_mutex_unlock(&g.lock);
        return 0;
    }
    volatile uint32_t *ds2_status  = (volatile uint32_t *)(g.bridge + DS2_STATUS_OFF);
    volatile uint32_t *ds2_buttons = (volatile uint32_t *)(g.bridge + DS2_BUTTONS_OFF);
    *status_out  = *ds2_status;
    *buttons_out = *ds2_buttons;
    pthread_mutex_unlock(&g.lock);
    return 1;
}

void osd_input_update_ds2(uint32_t buttons)
{
    pthread_mutex_lock(&g.lock);
    g.sources[OSD_INPUT_SRC_DS2_WIRED].buttons_remapped = buttons;
    g.sources[OSD_INPUT_SRC_DS2_WIRED].buttons_raw      = buttons;
    g.sources[OSD_INPUT_SRC_DS2_WIRED].connected        = 1;
    g.sources[OSD_INPUT_SRC_DS2_WIRED].last_update_ms   = now_ms();
    recompute_and_write_locked();
    pthread_mutex_unlock(&g.lock);
}

void osd_input_disconnect_ds2(void)
{
    pthread_mutex_lock(&g.lock);
    g.sources[OSD_INPUT_SRC_DS2_WIRED].buttons_remapped = 0;
    g.sources[OSD_INPUT_SRC_DS2_WIRED].buttons_raw      = 0;
    g.sources[OSD_INPUT_SRC_DS2_WIRED].connected        = 0;
    recompute_and_write_locked();
    pthread_mutex_unlock(&g.lock);
}

void osd_input_set_filter(osd_input_filter_t mode)
{
    pthread_mutex_lock(&g.lock);
    g.filter = mode;
    recompute_and_write_locked();
    pthread_mutex_unlock(&g.lock);
}

// ---------------------------------------------------------------
// Init / shutdown (post-Option-B: purely in-process, no socket IPC)
// ---------------------------------------------------------------

int osd_input_init(volatile uint8_t *bridge, uint32_t osd_status_off)
{
    memset(&g, 0, sizeof(g));
    pthread_mutex_init(&g.lock, NULL);
    g.bridge         = bridge;
    g.osd_status_off = osd_status_off;

    // Zero the registers immediately — fresh fabric, no sources yet.
    recompute_and_write_locked();

    fprintf(stderr, "osd_input: initialized (in-process mode)\n");
    return 0;
}

void osd_input_shutdown(void)
{
    // Write zeros to the bridge so the next process that maps it sees
    // a clean state.
    pthread_mutex_lock(&g.lock);
    memset(g.sources, 0, sizeof(g.sources));
    recompute_and_write_locked();
    pthread_mutex_unlock(&g.lock);

    pthread_mutex_destroy(&g.lock);
}

// ---------------------------------------------------------------
// Bridge rebind — called by retrodesd on every core reload/switch
// ---------------------------------------------------------------
void osd_input_rebind(volatile uint8_t *bridge, uint32_t osd_status_off)
{
    pthread_mutex_lock(&g.lock);
    g.bridge         = bridge;
    g.osd_status_off = osd_status_off;
    // Re-emit the current merged state to the new bridge so any state
    // that survived the reload (typically nothing, since reset_all is
    // also called on reload, but keyboard intent from a key held across
    // the switch could legitimately remain) reaches the new fabric.
    recompute_and_write_locked();
    pthread_mutex_unlock(&g.lock);
}

// ---------------------------------------------------------------
// Debug / test hooks
// ---------------------------------------------------------------
uint32_t osd_input_debug_last_p1(void)  { return g.last_p1; }
uint32_t osd_input_debug_last_p2(void)  { return g.last_p2; }
uint32_t osd_input_debug_last_raw(void) { return g.last_raw; }

void osd_input_test_set_bridge(volatile uint8_t *bridge)
{
    // Test alias for osd_input_rebind() — same semantics, reserved
    // name so tests can express "this is test-only" at the call site.
    // Passes osd_status_off=0 so the debounce gate stays in gameplay
    // mode for merge-semantics tests (the OSD-open path would need a
    // mock bridge with a writable status register, which the tests
    // don't currently provide).
    osd_input_rebind(bridge, 0);
}

void osd_input_test_inject_remote(osd_input_src_t src,
                                    uint32_t buttons_remapped,
                                    uint32_t buttons_raw,
                                    int connected)
{
    if (connected)
        osd_input_update_local_ext(src, buttons_remapped, buttons_raw);
    else {
        // Simulate disconnect: zero the source's contribution
        pthread_mutex_lock(&g.lock);
        g.sources[src].buttons_remapped = 0;
        g.sources[src].buttons_raw      = 0;
        g.sources[src].connected        = 0;
        recompute_and_write_locked();
        pthread_mutex_unlock(&g.lock);
    }
}

void osd_input_test_enable_clock(uint64_t initial_ms)
{
    pthread_mutex_lock(&g.lock);
    g.test_clock_enabled = 1;
    g.test_clock_ms = initial_ms;
    // Clear debounce timestamps — any values recorded before the clock
    // was switched over are in real-clock space and would never expire
    // against the injected clock. Starting fresh avoids that trap.
    memset(&g.debounce_p1_remapped, 0, sizeof(g.debounce_p1_remapped));
    memset(&g.debounce_p1_raw,      0, sizeof(g.debounce_p1_raw));
    memset(&g.debounce_p2,          0, sizeof(g.debounce_p2));
    pthread_mutex_unlock(&g.lock);
}

void osd_input_test_advance_clock(int ms)
{
    pthread_mutex_lock(&g.lock);
    if (!g.test_clock_enabled) {
        // Programming error — but recover by enabling at 0 rather than
        // silently doing nothing.
        g.test_clock_enabled = 1;
        g.test_clock_ms = 0;
    }
    g.test_clock_ms += (uint64_t)ms;
    // Re-run the merge so debounce-window expirations take effect
    // even without a new source update.
    recompute_and_write_locked();
    pthread_mutex_unlock(&g.lock);
}
