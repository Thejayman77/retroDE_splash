// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
// ============================================================================
// coco2_backend.h — CoCo2 Backend Internal Header
// ============================================================================
// Defines coco2_session_t and all cross-file function prototypes for the
// CoCo2 session backend. Included by coco2_backend.c, coco2_bios_load.c,
// coco2_cart_load.c, coco2_keyboard.c, and coco2_osd.c.
//
// This is an INTERNAL header — not part of the public retrodesd API.
// External code only sees `session_backend_t coco2_backend` declared at
// the bottom of this header and defined in coco2_backend.c.
// ============================================================================

#ifndef COCO2_BACKEND_H
#define COCO2_BACKEND_H

#include <stdint.h>
#include <stddef.h>

#include "coco2_defs.h"
#include "session_backend.h"

// ---------------------------------------------------------------
// Keyboard constants
// ---------------------------------------------------------------
#define COCO2_MAX_KEYBOARD_DEVS 8
#define COCO2_MAX_KEYBOARD_INFO 128

typedef struct {
    uint8_t code;       // PS/2 Set 2 scancode (0xFF = unmapped)
    uint8_t extended;   // 1 = prefix with 0xE0
} coco2_ps2_map_t;

// ---------------------------------------------------------------
// OSD state machine (main thread only)
// ---------------------------------------------------------------
typedef enum {
    COCO2_OSD_MAIN,          // top-level menu (Load/Eject/Video/NTSC/Reset/Power)
    COCO2_OSD_BROWSER,       // cart file browser
    COCO2_OSD_VIDEO,         // video settings submenu (toggles)
    COCO2_OSD_NTSC,          // NTSC tuning submenu, row navigation
    COCO2_OSD_NTSC_EDIT,     // NTSC tuning submenu, adjusting one row's value
} coco2_osd_state_t;

// ---------------------------------------------------------------
// File browser
// ---------------------------------------------------------------
#define COCO2_MAX_FILES     256
#define COCO2_MAX_FNAME_LEN 256
#define COCO2_BROWSER_VISIBLE 9  // rows 3..11 visible at once

// ---------------------------------------------------------------
// Core state machine
// ---------------------------------------------------------------
// Tracks whether we've booted into BASIC (no cart) or have a cart loaded.
// Transitions happen in the backend via coco2_cart_load / coco2_cart_eject.
typedef enum {
    COCO2_CORE_IDLE,           // session created, before start()
    COCO2_CORE_RUNNING_BASIC,  // BIOS staged, no cart, at BASIC prompt
    COCO2_CORE_RUNNING_CART,   // BIOS + cart staged, cart running
} coco2_core_state_t;

// ---------------------------------------------------------------
// CoCo2 session state — ALL mutable state lives here
// ---------------------------------------------------------------
typedef struct coco2_session {
    volatile uint8_t   *base;
    const core_entry_t *manifest;

    // ---- Lifecycle ----
    coco2_core_state_t  core_state;
    int                 reset_pending;   // deferred reset release on first poll

    // ---- BIOS paths (resolved from manifest slots at init time) ----
    char ext_basic_path[512];
    char color_basic_path[512];

    // ---- Cart paths ----
    char rom_dir[512];       // browse root for cart files (from manifest rom_dir=)
    char current_cart[512];  // empty = no cart loaded; else absolute path

    // ---- Persisted settings (mirrors MACHINE_CFG bridge register) ----
    int  cfg_artifact_phase;    // 0=normal, 1=reverse
    int  cfg_artifact_enable;   // 0=off, 1=on
    int  cfg_overscan;          // 0=hidden, 1=visible
    int  cfg_scale_mode;        // 0=integer, 1=fit, 2=full
    char last_cart[512];        // metadata only — NEVER auto-loaded

    // ---- Persisted NTSC tuning (mirrors NTSC_TUNE bridge register) ----
    int  cfg_ntsc_phase;        // 0..3
    int  cfg_ntsc_parity;       // 0/1
    int  cfg_ntsc_u_gain;       // 0..255 (128 unity)
    int  cfg_ntsc_v_gain;       // 0..255 (128 unity)
    int  cfg_ntsc_black_floor;  // 0..255
    int  ntsc_edit_row;         // current row being adjusted in NTSC_EDIT state

    // ---- Keyboard state (service thread) ----
    coco2_ps2_map_t ps2_keymap[256];
    int  keyboard_fds[COCO2_MAX_KEYBOARD_DEVS];
    int  keyboard_grabbed[COCO2_MAX_KEYBOARD_DEVS];
    char keyboard_name[COCO2_MAX_KEYBOARD_DEVS][COCO2_MAX_KEYBOARD_INFO];
    int  keyboard_count;
    int  keyboard_ready;
    uint32_t keyboard_ev_count;
    uint32_t keyboard_ps2_count;
    uint32_t keyboard_swallow_count;
    uint32_t keyboard_fd_error_count;

    // OSD-boundary flush bookkeeping. key_pressed[c] = user is physically
    // holding Linux KEY_c. key_sent[c] = matrix bit is currently asserted
    // to the core. The two diverge while OSD is open (we release-all in
    // the core view but keep tracking physical state), and get reconciled
    // when OSD closes. Prevents stuck matrix bits that make the cart's
    // POLCAT edge-trigger miss the next press of any key held across an
    // OSD transition.
    uint8_t  key_pressed[256];
    uint8_t  key_sent[256];
    uint64_t key_repress_due_ms[256];  // !=0 => re-press this code at monotonic ms
    int      osd_was_open;  // tracks OSD_STATUS[0] edge between pumps

    // Keyboard-driven OSD intent bitmap (service thread).
    // Published via osd_input_update_local(OSD_INPUT_SRC_KEYBOARD, joy0_raw)
    // once per pump cycle when any bit changes. Mirrors ao486_keyboard.c.
    uint32_t joy0_raw;

    // ---- OSD state (main thread only) ----
    coco2_osd_state_t osd_state;

    // Tile RAM (OSD character cells)
    volatile uint32_t *tile32;
    uint32_t tile_shadow[1024];
    int osd_cols;
    int osd_rows;

    // File browser state
    char browse_dir[512];
    char files[COCO2_MAX_FILES][COCO2_MAX_FNAME_LEN];
    int  file_is_dir[COCO2_MAX_FILES];
    int  file_count;
    int  file_scroll;

    // Shared-visible snapshot (not heavily used on CoCo2 — no media slots)
    session_visible_t visible;

} coco2_session_t;

// ---------------------------------------------------------------
// Cross-file function prototypes
// ---------------------------------------------------------------

// --- coco2_bios_load.c ---
// Stage Extended BASIC + Color BASIC through the bridge ROM ioctl window.
// Does NOT touch CORE_CTRL — caller manages reset/rom_loaded sequencing.
// Returns 0 on success, -1 on failure (with stderr message).
int coco2_bios_load(coco2_session_t *s);

// Low-level word-push helper: writes `size` bytes from `buf` to the bridge
// ROM staging window starting at `target_off` (a bridge byte offset in the
// 0x100000..0x1FFFFF range). Bytes beyond `size` are truncated.
int coco2_bios_push_rom_data(volatile uint8_t *base,
                              uint32_t target_off,
                              const uint8_t *buf,
                              uint32_t size);

// --- coco2_cart_load.c ---
// Full boot sequence: assert reset → stage BASIC ROMs → stage optional cart
// → write machine config → set rom_loaded → release reset. Preserves the
// exact delays and barriers from the standalone coco2_loader.c.
//
// If cart_path is NULL, boots to BASIC prompt (no cart).
// If cart_path is non-NULL, loads the cart and starts RUNNING_CART.
//
// Returns 0 on success, -1 on failure (session left in reset on failure).
int coco2_cart_load(coco2_session_t *s, const char *cart_path);

// Eject current cart and reboot to BASIC prompt. Equivalent to
// coco2_cart_load(s, NULL) but also clears s->current_cart.
// Returns 0 on success, -1 on failure.
int coco2_cart_eject(coco2_session_t *s);

// Write MACHINE_CFG register from the persisted settings in s->cfg_*.
// Safe to call while core is running (the register is sampled live).
void coco2_apply_machine_cfg(coco2_session_t *s);

// Write NTSC_TUNE register (0x034) from the five s->cfg_ntsc_* fields.
// Live-previewable: the artifact stage samples this register directly, so
// changes take effect on the next frame without a reset.
void coco2_apply_ntsc_tune(coco2_session_t *s);

// --- coco2_keyboard.c ---
// Initialize the Linux KEY_* → CoCo2 PS/2 Set 2 scancode lookup table.
// Must be called once before coco2_keyboard_pump_events().
void coco2_keyboard_init_keymap(coco2_session_t *s);

// Enumerate /dev/input/event*, filter for real keyboards (not mice /
// gamepads / consumer-control HID sub-interfaces), grab with EVIOCGRAB,
// stash fds in the session struct. Mirrors ao486_keyboard_open_devices().
void coco2_keyboard_open_devices(coco2_session_t *s);

// Ungrab and close all open keyboard fds. Called from stop() and as a
// safety net from destroy().
void coco2_keyboard_close_devices(coco2_session_t *s);

// Pump one batch of pending evdev events. Translates to PS/2 scancodes
// and writes to the bridge PS2_KEY register, or — if OSD is active —
// intercepts arrow/Enter/Esc and maps them to joy-nav bits (swallowing
// the key so the CoCo2 CPU never sees it). F12 is always routed to
// JOY_OSD bit 16 via osd_input_update_local(), never written to PS/2.
void coco2_keyboard_pump_events(coco2_session_t *s);

// --- coco2_osd.c ---
// Initialize OSD tile RAM window pointer and config registers.
// Draws the initial main menu. Called once at start().
void coco2_osd_init(coco2_session_t *s);

// Re-apply OSD config registers (CFG0, CFG1, CTRL) from the static
// CoCo2 geometry constants. Called by osd_enter_cb so every OSD open
// guarantees valid rows/cols/origin/attr even if the bridge was
// re-reset or the registers were clobbered. Does NOT touch tile RAM
// or draw the menu — callers redraw afterwards.
void coco2_osd_apply_regs(coco2_session_t *s);

// Draw the main menu (load/eject/video/reset/power).
void coco2_osd_draw_main_menu(coco2_session_t *s);

// Draw the video settings submenu.
void coco2_osd_draw_video_menu(coco2_session_t *s);
void coco2_osd_draw_ntsc_menu(coco2_session_t *s);

// Draw the file browser (cart selection).
void coco2_osd_draw_browser(coco2_session_t *s);

// OSD action handlers (called from session vtable dispatch).
svr_request_t coco2_osd_handle_action(coco2_session_t *s, int action_row);
int           coco2_osd_handle_back(coco2_session_t *s);
void          coco2_osd_handle_scroll(coco2_session_t *s, int direction);

// Persisted config file I/O (coco2.cfg).
void coco2_osd_load_config(coco2_session_t *s);
void coco2_osd_save_config(coco2_session_t *s);

// ---------------------------------------------------------------
// Backend vtable — published to retrodesd via this single extern
// ---------------------------------------------------------------
extern session_backend_t coco2_backend;

#endif // COCO2_BACKEND_H
