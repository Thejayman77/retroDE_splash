// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
// ============================================================================
// coco2_keyboard.c — CoCo2 evdev → PS/2 scancode pump
// ============================================================================
// Linux evdev → CoCo2 PS/2 Set 2 scancode translator. Writes to the bridge
// PS2_KEY register (0x030), which feeds dragoncoco's MiSTer-style keyboard
// module.
//
// PS2 register format (MiSTer ps2_key[10:0] — matches the CoCo2 bridge):
//   [7:0]  = PS/2 Set 2 scancode
//   [8]    = extended flag (E0-prefixed)
//   [9]    = pressed (1 = down, 0 = up)
//   [10]   = toggle (flips on every event — tells keyboard.sv "new event")
//
// Modelled on ao486_keyboard.c. The keymap is transcribed verbatim from
// the standalone coco2_input.c:54 (init_keymap).
//
// F12 handling: F12 is intercepted and routed to JOY_OSD (bit 16) via
// osd_input_update_local(OSD_INPUT_SRC_KEYBOARD, joy0_raw), matching the
// ao486 pattern. It is NEVER forwarded to the CoCo2 PS/2 register. This
// plugs into the shared input merge owner so all input sources (keyboard
// F12, DS2 combo, gamepad combo) can open/close the OSD through the same
// path and cleanly coexist.
//
// When the OSD is open, arrow/Enter/Esc keys are intercepted and mapped
// to joy-nav bits, SWALLOWED rather than forwarded to the CoCo2 CPU, so
// the CoCo2 never sees stray keystrokes while the user is navigating.
// ============================================================================

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <linux/input.h>
#include <time.h>

#include "bridge_common.h"
#include "coco2_backend.h"
#include "osd_input.h"

// ---------------------------------------------------------------
// Constants
// ---------------------------------------------------------------
#define COCO2_OSD_HOTKEY  KEY_F12

// RetroDE JOY bitmap bits used for OSD navigation
// (matches the shared ABI used by ao486 and every other core)
#define JOY_OSD     (1u << 16)
#define JOY_RIGHT   (1u << 0)
#define JOY_LEFT    (1u << 1)
#define JOY_DOWN    (1u << 2)
#define JOY_UP      (1u << 3)
#define JOY_A       (1u << 9)   // ENTER → A → OSD select
#define JOY_B       (1u << 7)   // ESC   → B → OSD back

// ---------------------------------------------------------------
// PS/2 Set 2 scancode table (Linux KEY_* → CoCo2 PS/2)
// ---------------------------------------------------------------
// Transcribed verbatim from coco2_input.c:54 (init_keymap). Don't
// invent new mappings — this table is the authoritative source.
void coco2_keyboard_init_keymap(coco2_session_t *s)
{
    memset(s->ps2_keymap, 0xFF, sizeof(s->ps2_keymap));

    #define MAP(k, c, e) s->ps2_keymap[(k)] = (coco2_ps2_map_t){(c), (e)}

    // Letters
    MAP(KEY_A, 0x1C, 0); MAP(KEY_B, 0x32, 0); MAP(KEY_C, 0x21, 0);
    MAP(KEY_D, 0x23, 0); MAP(KEY_E, 0x24, 0); MAP(KEY_F, 0x2B, 0);
    MAP(KEY_G, 0x34, 0); MAP(KEY_H, 0x33, 0); MAP(KEY_I, 0x43, 0);
    MAP(KEY_J, 0x3B, 0); MAP(KEY_K, 0x42, 0); MAP(KEY_L, 0x4B, 0);
    MAP(KEY_M, 0x3A, 0); MAP(KEY_N, 0x31, 0); MAP(KEY_O, 0x44, 0);
    MAP(KEY_P, 0x4D, 0); MAP(KEY_Q, 0x15, 0); MAP(KEY_R, 0x2D, 0);
    MAP(KEY_S, 0x1B, 0); MAP(KEY_T, 0x2C, 0); MAP(KEY_U, 0x3C, 0);
    MAP(KEY_V, 0x2A, 0); MAP(KEY_W, 0x1D, 0); MAP(KEY_X, 0x22, 0);
    MAP(KEY_Y, 0x35, 0); MAP(KEY_Z, 0x1A, 0);

    // Numbers (top row)
    MAP(KEY_1, 0x16, 0); MAP(KEY_2, 0x1E, 0); MAP(KEY_3, 0x26, 0);
    MAP(KEY_4, 0x25, 0); MAP(KEY_5, 0x2E, 0); MAP(KEY_6, 0x36, 0);
    MAP(KEY_7, 0x3D, 0); MAP(KEY_8, 0x3E, 0); MAP(KEY_9, 0x46, 0);
    MAP(KEY_0, 0x45, 0);

    // Punctuation / special
    MAP(KEY_MINUS,      0x4E, 0);
    MAP(KEY_EQUAL,      0x55, 0);
    MAP(KEY_LEFTBRACE,  0x54, 0);
    MAP(KEY_RIGHTBRACE, 0x5B, 0);
    MAP(KEY_SEMICOLON,  0x4C, 0);
    MAP(KEY_APOSTROPHE, 0x52, 0);
    MAP(KEY_GRAVE,      0x0E, 0);
    MAP(KEY_BACKSLASH,  0x5D, 0);
    MAP(KEY_COMMA,      0x41, 0);
    MAP(KEY_DOT,        0x49, 0);
    MAP(KEY_SLASH,      0x4A, 0);

    // Control keys
    MAP(KEY_ENTER,      0x5A, 0);
    MAP(KEY_SPACE,      0x29, 0);
    MAP(KEY_BACKSPACE,  0x66, 0);
    MAP(KEY_TAB,        0x0D, 0);
    MAP(KEY_ESC,        0x76, 0);
    MAP(KEY_CAPSLOCK,   0x58, 0);

    // Modifiers
    MAP(KEY_LEFTSHIFT,  0x12, 0);
    MAP(KEY_RIGHTSHIFT, 0x59, 0);
    MAP(KEY_LEFTCTRL,   0x14, 0);
    MAP(KEY_RIGHTCTRL,  0x14, 1);   // E0 14
    MAP(KEY_LEFTALT,    0x11, 0);
    MAP(KEY_RIGHTALT,   0x11, 1);   // E0 11

    // Function keys — F1..F11 forwarded normally; F12 is the OSD hotkey
    // (intercepted in the pump, never written to the PS/2 register).
    MAP(KEY_F1,  0x05, 0);
    MAP(KEY_F2,  0x06, 0);
    MAP(KEY_F3,  0x04, 0);
    MAP(KEY_F4,  0x0C, 0);
    MAP(KEY_F5,  0x03, 0);
    MAP(KEY_F6,  0x0B, 0);
    MAP(KEY_F7,  0x83, 0);
    MAP(KEY_F8,  0x0A, 0);
    MAP(KEY_F9,  0x01, 0);
    MAP(KEY_F10, 0x09, 0);
    MAP(KEY_F11, 0x78, 0);
    // F12: see pump_events — not mapped to PS/2

    // Arrow keys (E0-prefixed)
    MAP(KEY_UP,    0x75, 1);
    MAP(KEY_DOWN,  0x72, 1);
    MAP(KEY_LEFT,  0x6B, 1);
    MAP(KEY_RIGHT, 0x74, 1);

    // Navigation (E0-prefixed)
    MAP(KEY_HOME,     0x6C, 1);
    MAP(KEY_END,      0x69, 1);
    MAP(KEY_PAGEUP,   0x7D, 1);
    MAP(KEY_PAGEDOWN, 0x7A, 1);
    MAP(KEY_INSERT,   0x70, 1);
    MAP(KEY_DELETE,   0x71, 1);

    #undef MAP
}

// ---------------------------------------------------------------
// Keyboard device filtering helpers — mirror ao486_keyboard.c exactly
// ---------------------------------------------------------------
// Only grab real keyboards, not mice / touchpads / gamepads / HID
// consumer-control sub-interfaces.
static int is_keyboard_fd(int fd)
{
    unsigned long evbits[2] = {0};
    unsigned long keybits[(KEY_MAX / (8 * sizeof(unsigned long))) + 1];
    memset(keybits, 0, sizeof(keybits));
    if (ioctl(fd, EVIOCGBIT(0, sizeof(evbits)), evbits) < 0) return 0;
    if (!(evbits[0] & (1UL << EV_KEY))) return 0;
    if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keybits)), keybits) < 0) return 0;
    // Must have KEY_A in its key bit set → real alphanumeric keyboard
    return (keybits[KEY_A / (8 * sizeof(unsigned long))] >>
            (KEY_A % (8 * sizeof(unsigned long)))) & 1UL;
}

static int keyboard_is_consumer(const char *name)
{
    return (strstr(name, "Consumer Control") != NULL) ||
           (strstr(name, "System Control") != NULL);
}

// ---------------------------------------------------------------
// Open + grab keyboard devices
// ---------------------------------------------------------------
void coco2_keyboard_open_devices(coco2_session_t *s)
{
    coco2_keyboard_close_devices(s);

    DIR *dir = opendir("/dev/input");
    if (!dir) return;

    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (strncmp(ent->d_name, "event", 5) != 0) continue;

        char path[512];
        snprintf(path, sizeof(path), "/dev/input/%s", ent->d_name);
        int fd = open(path, O_RDONLY | O_NONBLOCK);
        if (fd < 0) continue;

        if (!is_keyboard_fd(fd)) { close(fd); continue; }

        char name[COCO2_MAX_KEYBOARD_INFO] = "unknown";
        ioctl(fd, EVIOCGNAME(sizeof(name)), name);

        if (keyboard_is_consumer(name)) { close(fd); continue; }

        if (s->keyboard_count >= COCO2_MAX_KEYBOARD_DEVS) {
            close(fd);
            break;
        }

        int grab_rc = ioctl(fd, EVIOCGRAB, 1);
        int grab_errno = errno;
        s->keyboard_fds[s->keyboard_count] = fd;
        s->keyboard_grabbed[s->keyboard_count] = (grab_rc == 0) ? 1 : 0;
        snprintf(s->keyboard_name[s->keyboard_count],
                 sizeof(s->keyboard_name[0]), "%s", name);
        if (grab_rc == 0) {
            printf("coco2: keyboard: opened+grabbed [%d] %s (%s)\n",
                   s->keyboard_count, name, path);
        } else {
            printf("coco2: keyboard: opened (NOT grabbed) [%d] %s (%s) — "
                   "EVIOCGRAB failed: %s\n",
                   s->keyboard_count, name, path, strerror(grab_errno));
        }
        s->keyboard_count++;
    }
    closedir(dir);

    // keyboard_ready means "scan completed", but we only consider it a
    // successful scan if we actually found at least one keyboard. Otherwise
    // keep keyboard_ready=0 so pump_events() will rescan on the next poll.
    s->keyboard_ready = (s->keyboard_count > 0);
    if (!s->keyboard_ready) {
        printf("coco2: keyboard: no devices found, will rescan on next poll\n");
    }
}

// ---------------------------------------------------------------
// Close + ungrab keyboard devices
// ---------------------------------------------------------------
void coco2_keyboard_close_devices(coco2_session_t *s)
{
    for (int i = 0; i < s->keyboard_count; i++) {
        if (s->keyboard_grabbed[i])
            ioctl(s->keyboard_fds[i], EVIOCGRAB, 0);
        if (s->keyboard_fds[i] >= 0)
            close(s->keyboard_fds[i]);
        s->keyboard_fds[i] = -1;
        s->keyboard_grabbed[i] = 0;
    }
    s->keyboard_count = 0;
    s->keyboard_ready = 0;

    // Clear any lingering OSD-intent bits so the merge owner doesn't
    // think the keyboard is still pressing something after stop().
    s->joy0_raw = 0;
    osd_input_update_local(OSD_INPUT_SRC_KEYBOARD, 0);

    // Drop press-tracking state — on next open we start from a clean
    // slate and reconcile will rebuild the matrix from fresh events.
    memset(s->key_pressed,         0, sizeof(s->key_pressed));
    memset(s->key_sent,            0, sizeof(s->key_sent));
    memset(s->key_repress_due_ms,  0, sizeof(s->key_repress_due_ms));
    s->osd_was_open = 0;
}

// ---------------------------------------------------------------
// Write one MiSTer-format ps2_key event to the bridge
// ---------------------------------------------------------------
// Packs {toggle[10], pressed[9], extended[8], scancode[7:0]} and writes
// to PS2_KEY_OFF. The toggle bit flips on every event (including repeats)
// so that dragoncoco's keyboard.sv can tell "new event" from "same event".
static void coco2_keyboard_log_summary(coco2_session_t *s, const char *reason)
{
    printf("coco2: keyboard: %s ev=%u ps2=%u swallow=%u fd_err=%u\n",
           reason,
           s->keyboard_ev_count,
           s->keyboard_ps2_count,
           s->keyboard_swallow_count,
           s->keyboard_fd_error_count);
}

static void coco2_ps2_send(coco2_session_t *s, coco2_ps2_map_t m, int pressed)
{
    static uint32_t toggle = 0;
    toggle ^= 1;

    uint32_t val = (uint32_t)m.code
                 | ((uint32_t)m.extended << 8)
                 | ((uint32_t)(pressed ? 1 : 0) << 9)
                 | (toggle << 10);

    s->keyboard_ps2_count++;

    if (s->keyboard_ps2_count <= 8) {
        printf("coco2: ps2_send #%u: ps2=0x%02X ext=%d %s val=0x%08X\n",
               s->keyboard_ps2_count, m.code, m.extended,
               pressed ? "DOWN" : "UP", val);
        if (s->keyboard_ps2_count == 8) {
            printf("coco2: keyboard: per-event PS/2 logging capped after 8 "
                   "events; summary lines continue every 64 PS/2 writes\n");
        }
    } else if ((s->keyboard_ps2_count % 64u) == 0u) {
        coco2_keyboard_log_summary(s, "ps2-progress");
    }

    volatile uint32_t *ps2_reg =
        (volatile uint32_t *)(s->base + COCO2_PS2_KEY_OFF);
    *ps2_reg = val;
    // Barrier is load-bearing: back-to-back writes to the same bridge
    // register can be coalesced by the ARM write buffer. Release+press
    // of the same key flips the toggle bit twice (net no change) and
    // carries identical code/press bits, so a coalesced pair lands on
    // the FPGA as a single value identical to the prior state — the
    // edge detector sees no transition and the second press is lost.
    dmb();
}

// ---------------------------------------------------------------
// Pump pending keyboard events
// ---------------------------------------------------------------
// Called every poll() iteration. Drains all buffered evdev events from
// every grabbed keyboard, translates to PS/2 + routes appropriately.
//
// Routing policy (matches ao486_keyboard_pump_events):
//   - F12 → JOY_OSD bit via osd_input_update_local() — always, never PS/2
//   - OSD open: arrow/Enter/Esc → joy-nav bits, SWALLOW from PS/2
//   - OSD closed: normal PS/2 forward (autorepeat ignored — CoCo2
//     handles repeat internally)
// Autorepeat dwell — time the matrix bit is held released during a
// synthesized repeat cycle. Must exceed one POLCAT scan period (~16.7ms
// at 60Hz IRQ) so the core's shadow sees the release edge. Anything
// below ~17ms risks losing every other repeat; above ~30ms starts to
// feel sluggish to the user.
#define COCO2_AUTOREPEAT_DWELL_MS 20u

static uint64_t coco2_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

// Flush every currently-asserted matrix bit back to released. Called on
// OSD-open so the cart can't see stray key events while the user is
// navigating the menu. Preserves key_pressed[] so OSD-close can re-press
// whatever is still physically held.
static void coco2_keyboard_release_all_sent(coco2_session_t *s)
{
    for (int c = 0; c < 256; c++) {
        if (!s->key_sent[c]) continue;
        coco2_ps2_map_t m = s->ps2_keymap[c];
        if (m.code != 0xFF)
            coco2_ps2_send(s, m, 0);
        s->key_sent[c] = 0;
    }
}

// Re-assert matrix bits for every key still physically held. Called on
// OSD-close so the cart's next POLCAT scan reflects the user's actual
// finger state instead of whatever it was when the OSD opened.
static void coco2_keyboard_repress_held(coco2_session_t *s)
{
    for (int c = 0; c < 256; c++) {
        if (!s->key_pressed[c] || s->key_sent[c]) continue;
        coco2_ps2_map_t m = s->ps2_keymap[c];
        if (m.code == 0xFF) continue;
        coco2_ps2_send(s, m, 1);
        s->key_sent[c] = 1;
    }
}

void coco2_keyboard_pump_events(coco2_session_t *s)
{
    if (!s->keyboard_ready)
        coco2_keyboard_open_devices(s);

    volatile uint32_t *osd_st_reg =
        (volatile uint32_t *)(s->base + COCO2_OSD_STATUS_OFF);
    int state_changed = 0;

    for (int i = 0; i < s->keyboard_count; i++) {
        struct input_event ev;
        for (;;) {
            ssize_t got = read(s->keyboard_fds[i], &ev, sizeof(ev));

            if (got != (ssize_t)sizeof(ev)) {
                if (got == 0) {
                    s->keyboard_fd_error_count++;
                    printf("coco2: keyboard: fd %d returned EOF; closing and "
                           "rescanning\n", i);
                    coco2_keyboard_log_summary(s, "fd-eof");
                    coco2_keyboard_close_devices(s);
                    return;
                }

                if (got < 0) {
                    if (errno == EAGAIN || errno == EWOULDBLOCK)
                        break;

                    if (errno == ENODEV || errno == EIO || errno == EBADF) {
                        s->keyboard_fd_error_count++;
                        printf("coco2: keyboard: fd %d read failed: %s; "
                               "closing and rescanning\n", i, strerror(errno));
                        coco2_keyboard_log_summary(s, "fd-read-failure");
                        coco2_keyboard_close_devices(s);
                        return;
                    }
                }

                break;
            }

            if (ev.type != EV_KEY)
                continue;

            s->keyboard_ev_count++;
            if ((s->keyboard_ev_count % 64u) == 0u)
                coco2_keyboard_log_summary(s, "ev-progress");

            // F12 = OSD toggle, always routed to JOY_OSD bit via the
            // shared input merge. NEVER forwarded to the CoCo2 PS/2.
            if (ev.code == COCO2_OSD_HOTKEY) {
                if (ev.value == 1)      s->joy0_raw |= JOY_OSD;
                else if (ev.value == 0) s->joy0_raw &= ~JOY_OSD;
                state_changed = 1;
                continue;
            }

            // OSD open — map arrows/Enter/Esc to joy-nav bits and
            // SWALLOW the key (do not forward to PS/2). Still track
            // physical press state so OSD-close can re-press whatever
            // the user is still holding.
            uint32_t osd_status = *osd_st_reg;
            if (osd_status & 1) {
                if (ev.value == 0 && ev.code < 256) s->key_pressed[ev.code] = 0;
                else if (ev.value == 1 && ev.code < 256) s->key_pressed[ev.code] = 1;
                uint32_t bit = 0;
                switch (ev.code) {
                case KEY_UP:    bit = JOY_UP;    break;
                case KEY_DOWN:  bit = JOY_DOWN;  break;
                case KEY_LEFT:  bit = JOY_LEFT;  break;
                case KEY_RIGHT: bit = JOY_RIGHT; break;
                case KEY_ENTER: bit = JOY_A;     break;
                case KEY_ESC:   bit = JOY_B;     break;
                default: bit = 0; break;
                }
                if (bit) {
                    if (ev.value) s->joy0_raw |=  bit;
                    else          s->joy0_raw &= ~bit;
                    state_changed = 1;
                }

                if (ev.value)
                    s->keyboard_swallow_count++;

                // Swallow ALL keys while OSD is open — even unmapped ones.
                // This prevents stray keystrokes reaching the CoCo2 CPU
                // while the user is navigating the menu.
                if (ev.value && s->keyboard_swallow_count <= 8 && bit == 0) {
                    printf("coco2: keyboard: SWALLOW non-OSD key code=%u "
                           "(OSD_STATUS=0x%08X) — if you didn't expect OSD to "
                           "be open, this is the bug\n",
                           ev.code, osd_status);
                    if (s->keyboard_swallow_count == 8) {
                        printf("coco2: keyboard: per-event swallow logging capped "
                               "after 8 hits; summary lines continue every 64 "
                               "events\n");
                    }
                } else if (ev.value && (s->keyboard_swallow_count % 64u) == 0u) {
                    coco2_keyboard_log_summary(s, "swallow-progress");
                }
                continue;
            }

            // OSD closed — forward to PS/2 immediately. One write per
            // event is essential: if press+release+press all happen
            // between two POLCAT polls, the core's shadow must see every
            // edge or the second press looks identical to the first and
            // gets reported as "no new key".
            if (ev.code >= 256) continue;
            coco2_ps2_map_t m = s->ps2_keymap[ev.code];
            if (m.code == 0xFF) continue;

            if (ev.value == 1) {
                s->key_pressed[ev.code] = 1;
                s->key_repress_due_ms[ev.code] = 0;
                coco2_ps2_send(s, m, 1);
                s->key_sent[ev.code] = 1;
            } else if (ev.value == 0) {
                s->key_pressed[ev.code] = 0;
                s->key_repress_due_ms[ev.code] = 0;
                coco2_ps2_send(s, m, 0);
                s->key_sent[ev.code] = 0;
            } else if (ev.value == 2) {
                // Linux autorepeat. Color BASIC's KEYIN has no built-in
                // repeat, so a held matrix bit just produces one char.
                // Synthesize a release edge here and schedule a re-press
                // after COCO2_AUTOREPEAT_DWELL_MS so POLCAT's shadow sees
                // the release->press transition on its next two scans.
                // Skip if we're already mid-cycle (waiting on re-press).
                if (s->key_sent[ev.code] && !s->key_repress_due_ms[ev.code]) {
                    coco2_ps2_send(s, m, 0);
                    s->key_sent[ev.code] = 0;
                    s->key_repress_due_ms[ev.code] =
                        coco2_now_ms() + COCO2_AUTOREPEAT_DWELL_MS;
                }
            }
        }
    }

    // Complete any autorepeat cycles whose dwell has expired. Done once
    // per pump (not per event) because the timer is wall-clock, not
    // event-driven — autorepeat holds produce events only every ~33ms.
    uint64_t now = coco2_now_ms();
    for (int c = 0; c < 256; c++) {
        if (!s->key_repress_due_ms[c]) continue;
        if (now < s->key_repress_due_ms[c]) continue;
        s->key_repress_due_ms[c] = 0;
        if (!s->key_pressed[c]) continue;  // user released during dwell
        coco2_ps2_map_t m = s->ps2_keymap[c];
        if (m.code == 0xFF) continue;
        coco2_ps2_send(s, m, 1);
        s->key_sent[c] = 1;
    }

    // OSD boundary handling. Only act on edges, not every pump.
    int osd_open = (*osd_st_reg) & 1;
    if (osd_open && !s->osd_was_open)
        coco2_keyboard_release_all_sent(s);
    else if (!osd_open && s->osd_was_open)
        coco2_keyboard_repress_held(s);
    s->osd_was_open = osd_open;

    // Publish the keyboard's OSD-intent bitmap to the shared merge owner.
    // Single call per pump, not per event, to minimize cross-thread locking.
    if (state_changed)
        osd_input_update_local(OSD_INPUT_SRC_KEYBOARD, s->joy0_raw);
}
