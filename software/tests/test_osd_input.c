// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
// ============================================================================
// test_osd_input.c — Host-Side Unit Test for osd_input Merge Owner
// ============================================================================
// Runs on any POSIX host (no FPGA required). Uses a mock bridge (aligned
// buffer) as the register target. Covers the merge semantics, disconnect
// handling, reset behavior, and release debounce that the audit identified
// as mandatory to preserve.
//
// Build (from retroDE/software/):
//   gcc -O0 -g -Wall -Wextra -pthread -I. -o /tmp/test_osd_input
//       tests/test_osd_input.c osd_input.c
//   /tmp/test_osd_input
//
// Exit code: 0 = all tests passed; non-zero = number of failures.
//
// Note: osd_input.c's socket listener thread is NOT exercised by this test —
// the public osd_input_test_inject_remote() helper lets us simulate remote
// snapshots without spinning up a real socket. The on-wire protocol is
// exercised by integration tests (not in this file).
// ============================================================================

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <assert.h>

#include "../osd_input.h"
#include "../input_common.h"  // for JOY_UP / JOY_DOWN / JOY_A / JOY_B / JOY0_REG_OFF etc.

// ---------------------------------------------------------------
// Mock bridge — a 4KB aligned buffer with the three input registers
// ---------------------------------------------------------------
// We only need the bytes up through offset 0x04C, but rounding up to 4KB
// avoids any concern about alignment or stray writes off the end.
static uint8_t mock_bridge[4096] __attribute__((aligned(64)));

static uint32_t read_reg(uint32_t off) {
    return *(volatile uint32_t *)(mock_bridge + off);
}

// ---------------------------------------------------------------
// Test harness
// ---------------------------------------------------------------
static int failures = 0;
static const char *current_test = "?";

#define TEST(name) do { \
    current_test = name; \
    printf("  RUN  %s\n", name); \
} while (0)

#define EXPECT_EQ(actual, expected) do { \
    uint32_t _a = (uint32_t)(actual); \
    uint32_t _e = (uint32_t)(expected); \
    if (_a != _e) { \
        printf("  FAIL %s: " #actual " = 0x%08x, expected 0x%08x\n", \
               current_test, _a, _e); \
        failures++; \
    } \
} while (0)

#define EXPECT_REG(off, expected) \
    EXPECT_EQ(read_reg(off), (expected))

// Re-init osd_input against the mock bridge for a clean per-test slate.
// We call shutdown first to clean up any listener state from a prior test,
// but suppress the socket-bind step by setting a test bridge directly
// without going through init()'s socket path — we'd need to stub that out,
// but since we don't care about the socket for merge-semantics tests, we
// use test_set_bridge + reset_all instead.
//
// Except: the first test needs to call init() to set up the mutex. After
// that we just reset.
static int initialized = 0;
static void fresh_start(void) {
    if (!initialized) {
        // First call: go through init(). If the socket bind fails (e.g.
        // running as non-root, or /run/retrodesd/ not writable), that's
        // fine — the mutex still got initialized, and we'll just redirect
        // the bridge pointer. We ignore init's return value deliberately.
        // Pass osd_status_off=0 so the debounce gate stays in gameplay
        // mode for all tests. Menu-gated (OSD-open) behavior would need
        // a mock bridge with a writable status register, which is out
        // of scope for these merge-semantics tests.
        (void)osd_input_init((volatile uint8_t *)mock_bridge, 0);
        initialized = 1;
    }
    osd_input_test_set_bridge((volatile uint8_t *)mock_bridge);
    // Enable the injected clock BEFORE any state mutations that could
    // stamp real-clock values into debounce timers. Every test starts
    // from t=1000ms — nonzero so a "first press" has a valid prev_raw
    // baseline, and advance_clock(N) is easy to reason about.
    osd_input_test_enable_clock(1000);
    // reset_all() zeros both the per-source state and the registers.
    osd_input_reset_all();
    memset(mock_bridge, 0xAA, sizeof(mock_bridge));
    // After reset_all + test_set_bridge, a following update will write
    // the bridge. But we just stomped the registers with 0xAA; force a
    // re-write by doing one more reset.
    osd_input_reset_all();
}

// ---------------------------------------------------------------
// Tests
// ---------------------------------------------------------------

// (1) Keyboard alone: press UP → register shows JOY_UP. Release → 0.
static void t_keyboard_alone(void) {
    TEST("keyboard_alone");
    fresh_start();

    osd_input_update_local(OSD_INPUT_SRC_KEYBOARD, JOY_UP);
    EXPECT_REG(JOY0_RAW_OFF, JOY_UP);
    EXPECT_REG(JOY0_REG_OFF, JOY_UP);  // keyboard also feeds remapped lane
    EXPECT_REG(JOY1_REG_OFF, 0);       // P2 untouched

    osd_input_update_local(OSD_INPUT_SRC_KEYBOARD, 0);
    EXPECT_REG(JOY0_RAW_OFF, 0);
    EXPECT_REG(JOY0_REG_OFF, 0);
}

// (2a) Remote gamepad alone, no remap: both lanes agree.
static void t_remote_gamepad_no_remap(void) {
    TEST("remote_gamepad_no_remap");
    fresh_start();

    osd_input_test_inject_remote(OSD_INPUT_SRC_P1_GAMEPAD,
                                    JOY_A,              // remapped
                                    JOY_A,              // raw
                                    1);                  // connected
    EXPECT_REG(JOY0_REG_OFF, JOY_A);
    EXPECT_REG(JOY0_RAW_OFF, JOY_A);
}

// (2b) Shield A/B swap: raw lane carries physical bit positions, remapped
// lane carries core-facing (swapped) bit positions. The two must disagree
// cleanly with NO bleed between lanes — verifies independent debounce
// state machines per lane.
static void t_remote_gamepad_shield_remap(void) {
    TEST("remote_gamepad_shield_remap");
    fresh_start();

    // Fresh press: source reports physical A (raw bit 9) as remapped bit 7
    // (Shield A/B swap). The remap is fixed for the controller's lifetime,
    // so there is no "switchover" event — the very first press carries both
    // values already.
    osd_input_test_inject_remote(OSD_INPUT_SRC_P1_GAMEPAD, JOY_B, JOY_A, 1);
    EXPECT_REG(JOY0_REG_OFF, JOY_B);  // core sees B (post-remap)
    EXPECT_REG(JOY0_RAW_OFF, JOY_A);  // OSD sees A (pre-remap, physical)

    // Release: both lanes enter debounce. Different bit positions, so the
    // two debounce state machines must track independently.
    osd_input_test_inject_remote(OSD_INPUT_SRC_P1_GAMEPAD, 0, 0, 1);
    // In the debounce window both lanes still "see" their own respective
    // held bit — not cross-contaminated.
    EXPECT_REG(JOY0_REG_OFF, JOY_B);
    EXPECT_REG(JOY0_RAW_OFF, JOY_A);

    // After debounce expires, both lanes clear cleanly.
    osd_input_test_advance_clock(OSD_INPUT_RELEASE_DEBOUNCE_MS + 10);
    EXPECT_REG(JOY0_REG_OFF, 0);
    EXPECT_REG(JOY0_RAW_OFF, 0);
}

// (3) Keyboard + gamepad different bits → OR merge.
static void t_merge_different_bits(void) {
    TEST("merge_different_bits");
    fresh_start();

    osd_input_update_local(OSD_INPUT_SRC_KEYBOARD, JOY_UP);
    osd_input_test_inject_remote(OSD_INPUT_SRC_P1_GAMEPAD, JOY_DOWN, JOY_DOWN, 1);

    EXPECT_REG(JOY0_RAW_OFF, JOY_UP | JOY_DOWN);
    EXPECT_REG(JOY0_REG_OFF, JOY_UP | JOY_DOWN);
}

// (4) Keyboard + gamepad same bit → still just that bit (OR is idempotent).
static void t_merge_same_bit(void) {
    TEST("merge_same_bit");
    fresh_start();

    osd_input_update_local(OSD_INPUT_SRC_KEYBOARD, JOY_A);
    osd_input_test_inject_remote(OSD_INPUT_SRC_P1_GAMEPAD, JOY_A, JOY_A, 1);

    EXPECT_REG(JOY0_RAW_OFF, JOY_A);
    EXPECT_REG(JOY0_REG_OFF, JOY_A);
}

// (5) Gamepad disconnect while held → its contribution clears immediately.
static void t_disconnect_clears_only_source(void) {
    TEST("disconnect_clears_only_source");
    fresh_start();

    osd_input_update_local(OSD_INPUT_SRC_KEYBOARD, JOY_UP);
    osd_input_test_inject_remote(OSD_INPUT_SRC_P1_GAMEPAD, JOY_DOWN, JOY_DOWN, 1);
    EXPECT_REG(JOY0_RAW_OFF, JOY_UP | JOY_DOWN);

    // Gamepad disconnects — raw buttons zeroed, connected=0.
    osd_input_test_inject_remote(OSD_INPUT_SRC_P1_GAMEPAD, 0, 0, 0);
    EXPECT_REG(JOY0_RAW_OFF, JOY_UP);    // keyboard's contribution survives
    EXPECT_REG(JOY0_REG_OFF, JOY_UP);
}

// (6) reset_all() clears everything.
static void t_reset_all(void) {
    TEST("reset_all");
    fresh_start();

    osd_input_update_local(OSD_INPUT_SRC_KEYBOARD, JOY_A | JOY_B);
    osd_input_test_inject_remote(OSD_INPUT_SRC_P1_GAMEPAD,
                                    JOY_START, JOY_START, 1);

    osd_input_reset_all();
    EXPECT_REG(JOY0_REG_OFF, 0);
    EXPECT_REG(JOY0_RAW_OFF, 0);
    EXPECT_REG(JOY1_REG_OFF, 0);

    // After reset, a new press works normally (no stuck bits).
    osd_input_update_local(OSD_INPUT_SRC_KEYBOARD, JOY_UP);
    EXPECT_REG(JOY0_RAW_OFF, JOY_UP);
}

// (7) P2 gamepad: contributes to JOY1_REG, NOT JOY0_RAW.
static void t_p2_isolated(void) {
    TEST("p2_isolated");
    fresh_start();

    osd_input_test_inject_remote(OSD_INPUT_SRC_P2_GAMEPAD,
                                    JOY_A, JOY_A, 1);
    EXPECT_REG(JOY1_REG_OFF, JOY_A);
    EXPECT_REG(JOY0_REG_OFF, 0);   // P2 does not bleed into P1
    EXPECT_REG(JOY0_RAW_OFF, 0);   // P2 does not contribute to OSD nav
}

// (8) Release debounce: action button held for DEBOUNCE_MS after release.
static void t_release_debounce(void) {
    TEST("release_debounce");
    fresh_start();

    // Press A via gamepad.
    osd_input_test_inject_remote(OSD_INPUT_SRC_P1_GAMEPAD, JOY_A, JOY_A, 1);
    EXPECT_REG(JOY0_REG_OFF, JOY_A);

    // Release A at t=0.
    osd_input_test_inject_remote(OSD_INPUT_SRC_P1_GAMEPAD, 0, 0, 1);
    // Should still be "pressed" because we're in the debounce window.
    EXPECT_REG(JOY0_REG_OFF, JOY_A);

    // Advance past the debounce window.
    osd_input_test_advance_clock(OSD_INPUT_RELEASE_DEBOUNCE_MS + 10);
    EXPECT_REG(JOY0_REG_OFF, 0);
}

// (9) D-pad release is NOT debounced (would cause L+R conflicts in practice).
static void t_dpad_not_debounced(void) {
    TEST("dpad_not_debounced");
    fresh_start();

    osd_input_test_inject_remote(OSD_INPUT_SRC_P1_GAMEPAD, JOY_LEFT, JOY_LEFT, 1);
    EXPECT_REG(JOY0_REG_OFF, JOY_LEFT);

    osd_input_test_inject_remote(OSD_INPUT_SRC_P1_GAMEPAD, 0, 0, 1);
    // D-pad bit releases immediately (no debounce window).
    EXPECT_REG(JOY0_REG_OFF, 0);
}

// (10) Debounce state cleared by reset_all.
static void t_reset_clears_debounce(void) {
    TEST("reset_clears_debounce");
    fresh_start();

    osd_input_test_inject_remote(OSD_INPUT_SRC_P1_GAMEPAD, JOY_A, JOY_A, 1);
    osd_input_test_inject_remote(OSD_INPUT_SRC_P1_GAMEPAD, 0, 0, 1);
    EXPECT_REG(JOY0_REG_OFF, JOY_A);  // in debounce window

    osd_input_reset_all();
    // Should be 0 post-reset and NOT come back on a subsequent unrelated
    // update, because the debounce release_at_ms values were cleared.
    EXPECT_REG(JOY0_REG_OFF, 0);
    osd_input_test_inject_remote(OSD_INPUT_SRC_P1_GAMEPAD, 0, 0, 1);
    EXPECT_REG(JOY0_REG_OFF, 0);
}

// ---------------------------------------------------------------
int main(void) {
    printf("test_osd_input — merge owner unit tests\n");

    t_keyboard_alone();
    t_remote_gamepad_no_remap();
    t_remote_gamepad_shield_remap();
    t_merge_different_bits();
    t_merge_same_bit();
    t_disconnect_clears_only_source();
    t_reset_all();
    t_p2_isolated();
    t_release_debounce();
    t_dpad_not_debounced();
    t_reset_clears_debounce();

    // Note: socket listener path is NOT unit-tested here. That path is
    // exercised by integration tests that run retrodesd + a fake
    // input_daemon against real sockets. The public *_test_inject_remote
    // helper gives merge-level coverage without the socket machinery.

    if (failures) {
        printf("FAIL: %d failure(s)\n", failures);
        return failures;
    }
    printf("PASS: all tests passed\n");

    osd_input_shutdown();
    return 0;
}
