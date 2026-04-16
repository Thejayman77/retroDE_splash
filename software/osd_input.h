// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
// ============================================================================
// osd_input.h — Sole Owner of INPUT_P1 / INPUT_P2 / INPUT_P1_RAW
// ============================================================================
// This module is the ONLY code anywhere in retrodesd that writes bridge
// offsets 0x040 (INPUT_P1), 0x044 (INPUT_P2), and 0x048 (INPUT_P1_RAW).
//
// Rationale: prior to Phase A of the splash rebuild, two processes
// (retrodesd via ao486_keyboard.c, and input_daemon) wrote 0x048
// concurrently with no coordination. Last-writer-wins races weren't
// observed in practice because humans don't mash keyboard and gamepad
// simultaneously, but the architecture was fragile and could not be
// extended to a main menu (splash) that needs the full superset of
// input methods from the moment of first boot.
//
// Fix: retrodesd owns all three input registers. Multiple sources can
// contribute intent — ao486's in-process keyboard feeds locally via
// osd_input_update_local(); input_daemon feeds remotely over a unix
// socket at /run/retrodesd/input.sock (see osd_input_proto.h). The
// merge owner keeps per-source state, recomputes the merged register
// values on every update, and writes all three registers atomically.
//
// Merge policy:
//   INPUT_P1     = REMOTE_P1_GP.buttons_remapped  |  LOCAL_KBD.buttons
//   INPUT_P2     = REMOTE_P2_GP.buttons_remapped
//   INPUT_P1_RAW = REMOTE_P1_GP.buttons_raw       |  LOCAL_KBD.buttons
//
// (Keyboard contributes to INPUT_P1 in addition to INPUT_P1_RAW so that
// gameplay input from keyboard still reaches the core. Shield remap is
// applied at the source — input_daemon — not here, because the remap is
// per-controller and input_daemon is the one that knows which controller
// is on which device node.)
//
// Thread model:
//   - osd_input_init() starts a dedicated listener thread that owns the
//     server socket and all remote-source state.
//   - osd_input_update_local() is safe to call from any thread (including
//     the ao486 service thread via ao486_keyboard.c). Internally
//     serialized with a mutex.
//   - osd_input_reset_all() and osd_input_shutdown() are main-thread only.
// ============================================================================

#ifndef OSD_INPUT_H
#define OSD_INPUT_H

#include <stdint.h>

// ---------------------------------------------------------------
// Source enum (internal identity of each input lane)
// ---------------------------------------------------------------
typedef enum {
    OSD_INPUT_SRC_KEYBOARD       = 0,  // local keyboard
    OSD_INPUT_SRC_P1_GAMEPAD     = 1,  // BT/USB gamepad player 1
    OSD_INPUT_SRC_P2_GAMEPAD     = 2,  // BT/USB gamepad player 2
    OSD_INPUT_SRC_KBD_REMOTE     = 3,  // keyboard-over-socket (future)
    OSD_INPUT_SRC_DS2_WIRED      = 4,  // DS2 wired controller via FPGA bridge
    OSD_INPUT_SRC_COUNT          = 5,
} osd_input_src_t;

// ---------------------------------------------------------------
// Input source filter (for diagnostic isolation)
// ---------------------------------------------------------------
typedef enum {
    OSD_INPUT_FILTER_ALL,         // all sources contribute (default)
    OSD_INPUT_FILTER_DS2_ONLY,    // only DS2 wired source (gameplay lane)
    OSD_INPUT_FILTER_BT_ONLY,     // only BT gamepad sources (gameplay lane)
} osd_input_filter_t;

void osd_input_set_filter(osd_input_filter_t mode);

// ---------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------
// Call once from retrodesd main() after bridge_map(). Creates the socket
// directory, removes any stale socket, binds SOCK_SEQPACKET on the path,
// spawns the listener thread, and zeros all per-source state.
//
// `bridge` must remain mapped for the lifetime of the module.
// `osd_status_off` is the initial core's OSD_STATUS offset (see
// osd_input_rebind for the per-core rationale). Subsequent reloads/
// switches should call osd_input_rebind() with the new backend's offset.
//
// Returns 0 on success, -1 on error (logs the reason to stderr).
int osd_input_init(volatile uint8_t *bridge, uint32_t osd_status_off);

// Call from retrodesd main() on shutdown. Signals the listener thread,
// joins it, closes the server socket, unlinks the socket path, and
// writes 0 to all three input registers.
void osd_input_shutdown(void);

// Call from retrodesd's core-load/reload/switch path AFTER the new
// fabric is up and bridge is re-validated, BEFORE the new backend's
// init() runs. Clears all per-source state and writes 0 to all three
// input registers so no stale button state leaks across reconfiguration.
void osd_input_reset_all(void);

// Rebind the writer to a new bridge pointer AND tell it where the active
// core's OSD_STATUS register lives. Call this after each bridge_unmap()/
// bridge_map() cycle (i.e. on every core reload/switch) so the next
// register write targets the newly-mapped memory region and the OSD-open
// detection gates debounce against the correct register.
//
// osd_status_off varies per core: the common ABI puts it at 0x104, the
// legacy ao486 map puts it at 0x404. Retrodesd passes the active
// backend's osd_status_off from its session_backend_t vtable.
//
// Safe to call from any thread — internally serialized with the same
// mutex that protects source state.
void osd_input_rebind(volatile uint8_t *bridge, uint32_t osd_status_off);

// ---------------------------------------------------------------
// Local (in-process) source feed
// ---------------------------------------------------------------
// Report the current button state for a local source (keyboard). The
// caller passes a FULL snapshot — this is the new state, not a delta.
// The owner merges it with all other sources and writes the bridge
// registers.
//
// For the keyboard source, the same bitmap contributes to both the
// remapped (INPUT_P1) and raw (INPUT_P1_RAW) views — keyboard has no
// shield-remap concept.
//
// Thread-safe. Called from the ao486 service thread (via
// ao486_keyboard.c) and eventually from splash_backend's keyboard
// thread. Internally mutex-protected.
void osd_input_update_local(osd_input_src_t src, uint32_t buttons);

// Extended version with separate remapped/raw bitmaps. Used by the
// input thread for gamepad sources where Shield remap causes the
// remapped and raw views to differ. For keyboard sources (no remap),
// use the simpler single-value version above.
void osd_input_update_local_ext(osd_input_src_t src,
                                  uint32_t buttons_remapped,
                                  uint32_t buttons_raw);

// ---------------------------------------------------------------
// Analog-stick state (currently used only by CoCo2)
// ---------------------------------------------------------------
// Thread-safe. The input thread calls osd_input_update_analog() from
// its ABS_X/ABS_Y handler; per-core backends call osd_input_get_analog()
// to read the current centered-0..255 value and write it to whatever
// bridge register their core exposes. Values are 8-bit, 128 = centered.
// Stored per-source, not merged across sources (unlike buttons).
void osd_input_update_analog(osd_input_src_t src, uint8_t x, uint8_t y);
void osd_input_get_analog(osd_input_src_t src, uint8_t *x_out, uint8_t *y_out);

// ---------------------------------------------------------------
// Active debounce tick — call periodically (every poll iteration)
// ---------------------------------------------------------------
// Expires stale release-debounce timers and rewrites bridge registers
// if any timer expired. This is the active half of the debounce model:
// debounce_apply() starts timers on button release, and osd_input_tick()
// ensures they expire even when no new input events arrive.
//
// Thread-safe. Intended to be called from the input thread's poll loop.
void osd_input_tick(void);

// ---------------------------------------------------------------
// DS2 wired controller helpers
// ---------------------------------------------------------------
// Read DS2 bridge registers under the lock (bridge-lifecycle safe).
// Returns 1 on success, 0 if bridge is unmapped.
int osd_input_read_ds2_regs(uint32_t *status_out, uint32_t *buttons_out);

// Update DS2 source with new button state (sets connected=1).
void osd_input_update_ds2(uint32_t buttons);

// Disconnect DS2 source (clears buttons, sets connected=0).
void osd_input_disconnect_ds2(void);

// ---------------------------------------------------------------
// Diagnostics / tests
// ---------------------------------------------------------------
// Read the last-written value of each merged register. Used by the
// host-side unit test. Not intended for production code — the bridge
// registers themselves are the source of truth.
uint32_t osd_input_debug_last_p1(void);
uint32_t osd_input_debug_last_p2(void);
uint32_t osd_input_debug_last_raw(void);

// Test-only: install a mock bridge pointer. Used exclusively by
// test_osd_input.c to point the writer at an aligned test buffer
// instead of /dev/mem. Do not call from production code.
void osd_input_test_set_bridge(volatile uint8_t *bridge);

// Test-only: feed a "remote snapshot" without going through the socket.
// Used by test_osd_input.c to avoid spinning up the listener thread in
// unit tests. Bypasses the HELLO handshake and versioning.
void osd_input_test_inject_remote(osd_input_src_t src,
                                    uint32_t buttons_remapped,
                                    uint32_t buttons_raw,
                                    int connected);

// Test-only: enable the injected monotonic clock and set it to `ms`. After
// this call, all subsequent now_ms() reads return the injected value, and
// osd_input_test_advance_clock() mutates it. Tests MUST call this before
// any source updates whose debounce timestamps they intend to verify —
// enabling the test clock lazily after real timestamps have been recorded
// would leave those timestamps in real-clock space, unable to be expired
// by the injected clock.
void osd_input_test_enable_clock(uint64_t initial_ms);

// Test-only: advance the injected monotonic clock by `ms` milliseconds.
// REQUIRES osd_input_test_enable_clock() to have been called first.
void osd_input_test_advance_clock(int ms);

// ---------------------------------------------------------------
// Release debounce tuning (exposed so tests can assert against it)
// ---------------------------------------------------------------
// Action buttons (Start/Select/Y/B/X/A, bits 4-9) hold their pressed
// state for this many milliseconds after the source reports release.
// Absorbs Bluetooth radio dropouts and sub-frame taps. D-pad excluded
// (L+R / U+D conflicts are worse than a missed tap).
#define OSD_INPUT_RELEASE_DEBOUNCE_MS 12  // 12ms — absorbs Bluetooth radio dropouts

#endif // OSD_INPUT_H
