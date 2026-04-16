// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
// ============================================================================
// coco2_backend.c — CoCo2 Session Backend for retrodesd (vtable + lifecycle)
// ============================================================================
// Implements session_backend_t for the Tandy Color Computer 2 core.
//
// Lifecycle:
//   init()    → allocate session, load config, init keymap, resolve BIOS paths
//   start()   → run full boot sequence (BASIC prompt by default)
//   poll()    → pump keyboard events every cycle
//   stop()    → release keyboard, assert reset
//   destroy() → free session (fallback keyboard close)
//
// OSD flow:
//   osd_enter()  → paint main menu
//   osd_scroll() → move cursor up/down (browser only)
//   osd_action() → handle A-button press on current row
//   osd_back()   → handle B-button press
//
// Service logic split across:
//   coco2_bios_load.c, coco2_cart_load.c, coco2_keyboard.c, coco2_osd.c
// All share coco2_session_t via coco2_backend.h.
// ============================================================================

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "bridge_common.h"
#include "coco2_backend.h"
#include "osd_input.h"

// ---------------------------------------------------------------
// Helper: look up a BIOS path in the manifest by slot name
// ---------------------------------------------------------------
// Manifest has bios.N=slot:/path entries. We look up by slot name here
// because boot ordering depends on slot name semantics, not manifest
// entry order — see coco2_upgrade_plan.md for rationale.
static const char *find_bios_slot(const core_entry_t *entry, const char *slot)
{
    for (int i = 0; i < entry->num_bios; i++) {
        if (strcmp(entry->bios[i].slot, slot) == 0)
            return entry->bios[i].file;
    }
    return NULL;
}

// ---------------------------------------------------------------
// Lifecycle: init (main thread, pre-service)
// ---------------------------------------------------------------
static void *coco2_init(volatile uint8_t *base, const core_entry_t *entry)
{
    coco2_session_t *s = calloc(1, sizeof(*s));
    if (!s) return NULL;

    s->base = base;
    s->manifest = entry;
    s->core_state = COCO2_CORE_IDLE;
    s->osd_state = COCO2_OSD_MAIN;

    // Initialize keyboard fd slots to -1 so close_devices() doesn't
    // accidentally close stdin on a fresh session.
    for (int i = 0; i < COCO2_MAX_KEYBOARD_DEVS; i++)
        s->keyboard_fds[i] = -1;

    // Build the PS/2 keymap lookup table
    coco2_keyboard_init_keymap(s);

    // Resolve BIOS paths from manifest by SLOT NAME (not entry index)
    const char *ext = find_bios_slot(entry, COCO2_BIOS_SLOT_EXT_BASIC);
    const char *col = find_bios_slot(entry, COCO2_BIOS_SLOT_COLOR_BASIC);
    if (ext) {
        strncpy(s->ext_basic_path, ext, sizeof(s->ext_basic_path) - 1);
        s->ext_basic_path[sizeof(s->ext_basic_path) - 1] = '\0';
    }
    if (col) {
        strncpy(s->color_basic_path, col, sizeof(s->color_basic_path) - 1);
        s->color_basic_path[sizeof(s->color_basic_path) - 1] = '\0';
    }

    // Copy ROM browse root from manifest
    if (entry->rom_dir[0]) {
        strncpy(s->rom_dir, entry->rom_dir, sizeof(s->rom_dir) - 1);
        s->rom_dir[sizeof(s->rom_dir) - 1] = '\0';
    } else {
        strncpy(s->rom_dir, "/home/terasic/roms/coco2",
                sizeof(s->rom_dir) - 1);
    }

    // Load persisted config (artifact settings, last_cart hint)
    coco2_osd_load_config(s);

    printf("coco2: session initialized\n");
    printf("coco2:   ext_basic=%s\n", s->ext_basic_path[0] ? s->ext_basic_path : "(unset)");
    printf("coco2:   color_basic=%s\n", s->color_basic_path[0] ? s->color_basic_path : "(unset)");
    printf("coco2:   rom_dir=%s\n", s->rom_dir);
    return s;
}

// ---------------------------------------------------------------
// Lifecycle: start (main thread, pre-service)
// ---------------------------------------------------------------
// Runs the full preserved boot sequence and brings the core to the
// BASIC prompt. last_cart is NOT auto-loaded — the boot policy is
// "bare BASIC prompt by default" per coco2_upgrade_plan.md.
static int coco2_start(void *session)
{
    coco2_session_t *s = (coco2_session_t *)session;

    // Sanity check: BIOS paths must be resolved from the manifest
    if (s->ext_basic_path[0] == '\0' || s->color_basic_path[0] == '\0') {
        fprintf(stderr,
                "coco2: start() failed — BIOS slot missing in manifest\n"
                "       need bios.N=%s:/path and bios.N=%s:/path\n",
                COCO2_BIOS_SLOT_EXT_BASIC, COCO2_BIOS_SLOT_COLOR_BASIC);
        return -1;
    }

    // Boot to BASIC (no cart). coco2_cart_load(NULL) runs the full
    // preserved reset/stage/rom_loaded/release sequence from
    // coco2_loader.c:498.
    if (coco2_cart_load(s, NULL) != 0) {
        fprintf(stderr, "coco2: initial boot failed\n");
        return -1;
    }

    // Grab keyboard devices and paint the initial OSD state.
    coco2_keyboard_open_devices(s);
    coco2_osd_init(s);

    printf("coco2: core started (BASIC prompt)\n");
    return 0;
}

// ---------------------------------------------------------------
// Lifecycle: poll (service thread, tight loop)
// ---------------------------------------------------------------
// Must be non-blocking. Only touches pre-opened keyboard fds and
// bridge registers. No filesystem, no malloc, no OSD draw calls.
// Push analog-stick state to the dragoncoco DAC comparator register at
// bridge offset 0x028. Word layout — must match the dragoncoco DAC
// input format where each 16-bit half is {X[15:8], Y[7:0]}:
//   [7:0]   = P1 Y axis (0-255, 128 centered)
//   [15:8]  = P1 X axis
//   [23:16] = P2 Y axis
//   [31:24] = P2 X axis
// Bridge assigns joya1=reg[15:0], joya2=reg[31:16]; dragoncoco.sv dpad
// overrides at lines 920-930 show the X/Y byte positions within each
// joya register. Getting this wrong swaps up/down with left/right in
// the game, which is how we originally noticed the mistake.
//
// Source priority:
//   1. DS2 wired controller if analog-mode and connected (register 0x0F8
//      is pre-packed in the same layout — direct pass-through).
//   2. Bluetooth/USB gamepads via osd_input_get_analog() — one byte per
//      axis, centered at 0x80.
// DS2 wins when present because it's a true analog pot source; BT pad
// analog comes from a digital D-pad that input_thread synthesizes, so
// using it alongside a real stick would produce a smaller effective
// range.
// Pack a single (X,Y) byte pair into the 32-bit joystick_analog register
// mirrored across P1 and P2 halves. Each half: X at [15:8], Y at [7:0].
static inline uint32_t pack_joy_analog(uint8_t x, uint8_t y)
{
    uint32_t half = ((uint32_t)x << 8) | (uint32_t)y;
    return half | (half << 16);
}

static inline uint8_t snap_axis_center(uint8_t v)
{
    int delta = (int)v - 0x80;
    if (delta > -24 && delta < 24)
        return 0x80;
    return v;
}

static inline uint32_t apply_ds2_deadzone(uint32_t v)
{
    uint8_t ly = (uint8_t)(v >> 0);
    uint8_t lx = (uint8_t)(v >> 8);
    uint8_t ry = (uint8_t)(v >> 16);
    uint8_t rx = (uint8_t)(v >> 24);

    lx = snap_axis_center(lx);
    ly = snap_axis_center(ly);
    rx = snap_axis_center(rx);
    ry = snap_axis_center(ry);

    return (uint32_t)ly |
          ((uint32_t)lx << 8) |
          ((uint32_t)ry << 16) |
          ((uint32_t)rx << 24);
}

// Synthesize an (X,Y) analog pair from a RetroDE joy bitmap's D-pad bits.
// Bit 0=R, 1=L, 2=D, 3=U. Centered at 0x80; full deflection at 0x00/0xFF.
static inline void dpad_to_analog(uint32_t buttons, uint8_t *x, uint8_t *y)
{
    *x = 0x80;
    *y = 0x80;
    if (buttons & (1u << 0)) *x = 0xFF;   // right
    if (buttons & (1u << 1)) *x = 0x00;   // left
    if (buttons & (1u << 2)) *y = 0xFF;   // down
    if (buttons & (1u << 3)) *y = 0x00;   // up
}

static void coco2_push_joystick_analog(coco2_session_t *s)
{
    uint32_t v;
    volatile uint32_t *ds2_status =
        (volatile uint32_t *)(s->base + COCO2_DS2_STATUS_OFF);
    uint32_t status = *ds2_status;
    int ds2_on   = status & 1;
    uint8_t id   = (uint8_t)(status >> 24);
    int ds2_analog_mode = (id == 0x73) || (id == 0x79);

    if (ds2_on && ds2_analog_mode) {
        // True analog pot source — left stick feeds both CoCo ports via
        // the wrapper's joya_core mirror.
        volatile uint32_t *ds2_analog =
            (volatile uint32_t *)(s->base + COCO2_DS2_ANALOG_OFF);
        v = apply_ds2_deadzone(*ds2_analog);
    } else if (ds2_on) {
        // Controller refused analog negotiation (cheap clone, or 0x44
        // config rejected). Fake analog from the D-pad so Downland etc.
        // still work. joy_use_dpad=0 in the wrapper means digital D-pad
        // bits never reach the DAC; this is the software equivalent.
        volatile uint32_t *ds2_buttons =
            (volatile uint32_t *)(s->base + COCO2_DS2_BUTTONS_OFF);
        uint8_t x, y;
        dpad_to_analog(*ds2_buttons, &x, &y);
        v = pack_joy_analog(x, y);
    } else {
        // Fallback: BT/USB gamepad via osd_input. P1 stick only — the
        // wrapper mirrors it to both CoCo ports anyway.
        uint8_t p1x, p1y, p2x, p2y;
        osd_input_get_analog(OSD_INPUT_SRC_P1_GAMEPAD, &p1x, &p1y);
        osd_input_get_analog(OSD_INPUT_SRC_P2_GAMEPAD, &p2x, &p2y);
        v =  (uint32_t)p1y        |   // P1 Y -> [7:0]
            ((uint32_t)p1x << 8)  |   // P1 X -> [15:8]
            ((uint32_t)p2y << 16) |   // P2 Y -> [23:16]
            ((uint32_t)p2x << 24);    // P2 X -> [31:24]
    }

    volatile uint32_t *reg =
        (volatile uint32_t *)(s->base + COCO2_JOY_ANALOG_OFF);
    static uint32_t last = 0xFFFFFFFFu;  // force initial write (128,128 packed != sentinel)
    if (v != last) {
        *reg = v;
        last = v;
    }
}

static int coco2_poll(void *session)
{
    coco2_session_t *s = (coco2_session_t *)session;

    // Idle throttle. The service thread is otherwise a tight busy-spin
    // that burns ~100% of an HPS core for no gain — keyboard events
    // arrive at single-digit Hz and autorepeat dwell is 20ms, neither
    // of which needs microsecond response. If this pump drained no new
    // events AND no autorepeat re-press is due within the sleep window,
    // yield ~500µs so kernel buffers accumulate before the next call.
    uint32_t ev_before = s->keyboard_ev_count;
    coco2_keyboard_pump_events(s);
    coco2_push_joystick_analog(s);

    if (s->keyboard_ev_count != ev_before)
        return 0;  // work happened, keep spinning tight

    // Scan for the nearest autorepeat re-press deadline. If one is due
    // within ~1ms we skip the sleep so the drain loop in the pump can
    // fire it on schedule instead of stalling behind the usleep.
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t now = (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
    for (int c = 0; c < 256; c++) {
        if (!s->key_repress_due_ms[c]) continue;
        if (s->key_repress_due_ms[c] <= now + 1)
            return 0;  // deadline imminent — don't sleep
    }

    usleep(500);
    return 0;
}

// ---------------------------------------------------------------
// Lifecycle: stop (main thread, after service thread joined)
// ---------------------------------------------------------------
// Release keyboard grabs, save config, assert reset. Called before
// destroy() on a clean shutdown / core switch.
static void coco2_stop(void *session)
{
    coco2_session_t *s = (coco2_session_t *)session;

    printf("coco2: stopping\n");

    // Release keyboard devices here (not in destroy) — matches
    // ao486_backend.c:529, as specified in coco2_upgrade_plan.md.
    coco2_keyboard_close_devices(s);

    // Persist config on clean shutdown
    coco2_osd_save_config(s);

    // Assert reset so the core stops running after we stop polling
    volatile uint32_t *core_ctrl =
        (volatile uint32_t *)(s->base + COCO2_CORE_CTRL_OFF);
    *core_ctrl = COCO2_CORE_CTRL_RESET;
    dmb();

    s->core_state = COCO2_CORE_IDLE;
}

// ---------------------------------------------------------------
// Lifecycle: destroy (main thread, session teardown)
// ---------------------------------------------------------------
static void coco2_destroy(void *session)
{
    coco2_session_t *s = (coco2_session_t *)session;
    if (!s) return;

    // Safety net — stop() should have already closed these, but if a
    // session was torn down without a clean stop (e.g. panic path),
    // make sure we don't leak fds.
    coco2_keyboard_close_devices(s);

    free(s);
}

// ---------------------------------------------------------------
// OSD callbacks
// ---------------------------------------------------------------
static void coco2_osd_enter_cb(void *session)
{
    coco2_session_t *s = (coco2_session_t *)session;
    // Reset OSD state machine to main whenever the OSD is re-entered
    // from outside (e.g. F12 press from in-game).
    s->osd_state = COCO2_OSD_MAIN;
    // Re-seed CFG0/CFG1/CTRL before drawing — cheap insurance against
    // the hardware registers drifting from the backend's intended
    // geometry (e.g. if the bridge was re-reset between init and now).
    coco2_osd_apply_regs(s);
    coco2_osd_draw_main_menu(s);
}

static svr_request_t coco2_osd_action_cb(void *session, int action_row)
{
    coco2_session_t *s = (coco2_session_t *)session;
    return coco2_osd_handle_action(s, action_row);
}

static int coco2_osd_back_cb(void *session)
{
    coco2_session_t *s = (coco2_session_t *)session;
    return coco2_osd_handle_back(s);
}

static void coco2_osd_scroll_cb(void *session, int direction)
{
    coco2_session_t *s = (coco2_session_t *)session;
    coco2_osd_handle_scroll(s, direction);
}

// ---------------------------------------------------------------
// Cross-thread commands (unused — CoCo2 has no mount_media slots)
// ---------------------------------------------------------------
static int coco2_mount_media_cb(void *session, const char *slot, int fd)
{
    (void)session; (void)slot;
    // CoCo2 has no disk/cassette mounting in this release. Reject
    // any enqueued mount by closing the fd — the caller owns it.
    if (fd >= 0) close(fd);
    return -1;
}

static void coco2_apply_config_cb(void *session, const char *key, const char *value)
{
    // Not used in the first release — all settings come through the
    // OSD handlers, which update the session struct directly and call
    // coco2_apply_machine_cfg() + coco2_osd_save_config() inline.
    (void)session; (void)key; (void)value;
}

static const session_visible_t *coco2_get_visible_cb(void *session)
{
    coco2_session_t *s = (coco2_session_t *)session;
    return &s->visible;
}

// ---------------------------------------------------------------
// Backend vtable (exported to retrodesd)
// ---------------------------------------------------------------
session_backend_t coco2_backend = {
    .name                 = "coco2",
    .needs_service_thread = 1,
    .owns_keyboard_evdev  = 1,

    // CoCo2 uses the ABI v1.0 common OSD register map at 0x100+,
    // matching NES / Atari2600 / GB. ao486 is a legacy outlier at
    // 0x400+.
    .osd_ctrl_off         = COCO2_OSD_CTRL_OFF,
    .osd_status_off       = COCO2_OSD_STATUS_OFF,
    .osd_trigger_off      = COCO2_OSD_TRIGGER_OFF,
    .osd_cfg0_off         = COCO2_OSD_CFG0_OFF,
    .osd_cfg1_off         = COCO2_OSD_CFG1_OFF,
    .osd_tile_off         = COCO2_OSD_TILE_OFF,

    .init                 = coco2_init,
    .start                = coco2_start,
    .poll                 = coco2_poll,
    .stop                 = coco2_stop,
    .destroy              = coco2_destroy,

    .osd_enter            = coco2_osd_enter_cb,
    .osd_action           = coco2_osd_action_cb,
    .osd_back             = coco2_osd_back_cb,
    .osd_scroll           = coco2_osd_scroll_cb,

    .mount_media          = coco2_mount_media_cb,
    .apply_config         = coco2_apply_config_cb,
    .get_visible          = coco2_get_visible_cb,

    .save_state           = NULL,
    .load_state           = NULL,
};
