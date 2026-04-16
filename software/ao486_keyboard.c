// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
#define _GNU_SOURCE
// ============================================================================
// ao486_keyboard.c — Keyboard Input for ao486 Backend
// ============================================================================
// PS/2 keyboard emulation via Linux evdev → bridge PS/2 FIFO for the ao486
// CPU, PLUS OSD navigation via the shared osd_input owner.
//
// POST-Phase-A NOTE: This file used to also own an in-process gamepad reader
// (ao486_gamepad_open/pump/close) and wrote INPUT_P1_RAW directly. Both have
// been removed. Gamepad handling is now the sole responsibility of
// input_daemon, which forwards events to retrodesd over a unix socket, and
// INPUT_P1_RAW writes go through osd_input_update_local(). See
// docs/phase_a_audit.md for the full rationale.
//
// All state via ao486_session_t *s — no globals.
// ============================================================================

#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <linux/input.h>

#include "ao486_backend.h"
#include "osd_input.h"

#define PS2_KBD_FIFO_FULL (1u << 0)
#define OSD_HOTKEY        KEY_F12

// Joypad button bits (match osd_menu_fsm) — used locally to encode the
// keyboard-derived "intent" bitmap that we feed to osd_input_update_local().
#define JOY_RIGHT  (1u << 0)
#define JOY_LEFT   (1u << 1)
#define JOY_DOWN   (1u << 2)
#define JOY_UP     (1u << 3)
#define JOY_B      (1u << 7)
#define JOY_A      (1u << 9)
#define JOY_OSD    (1u << 16)

// ---------------------------------------------------------------
// PS/2 keymap init
// ---------------------------------------------------------------
void ao486_init_ps2_keymap(ao486_session_t *s)
{
    memset(s->ps2_keymap, 0xFF, sizeof(s->ps2_keymap));

    #define M(k, c, e) s->ps2_keymap[k] = (ps2_map_t){c, e}
    M(KEY_A,0x1C,0); M(KEY_B,0x32,0); M(KEY_C,0x21,0); M(KEY_D,0x23,0);
    M(KEY_E,0x24,0); M(KEY_F,0x2B,0); M(KEY_G,0x34,0); M(KEY_H,0x33,0);
    M(KEY_I,0x43,0); M(KEY_J,0x3B,0); M(KEY_K,0x42,0); M(KEY_L,0x4B,0);
    M(KEY_M,0x3A,0); M(KEY_N,0x31,0); M(KEY_O,0x44,0); M(KEY_P,0x4D,0);
    M(KEY_Q,0x15,0); M(KEY_R,0x2D,0); M(KEY_S,0x1B,0); M(KEY_T,0x2C,0);
    M(KEY_U,0x3C,0); M(KEY_V,0x2A,0); M(KEY_W,0x1D,0); M(KEY_X,0x22,0);
    M(KEY_Y,0x35,0); M(KEY_Z,0x1A,0);

    M(KEY_1,0x16,0); M(KEY_2,0x1E,0); M(KEY_3,0x26,0); M(KEY_4,0x25,0);
    M(KEY_5,0x2E,0); M(KEY_6,0x36,0); M(KEY_7,0x3D,0); M(KEY_8,0x3E,0);
    M(KEY_9,0x46,0); M(KEY_0,0x45,0);

    M(KEY_MINUS,0x4E,0); M(KEY_EQUAL,0x55,0);
    M(KEY_LEFTBRACE,0x54,0); M(KEY_RIGHTBRACE,0x5B,0);
    M(KEY_SEMICOLON,0x4C,0); M(KEY_APOSTROPHE,0x52,0);
    M(KEY_GRAVE,0x0E,0); M(KEY_BACKSLASH,0x5D,0);
    M(KEY_COMMA,0x41,0); M(KEY_DOT,0x49,0); M(KEY_SLASH,0x4A,0);

    M(KEY_ENTER,0x5A,0); M(KEY_SPACE,0x29,0); M(KEY_BACKSPACE,0x66,0);
    M(KEY_TAB,0x0D,0); M(KEY_ESC,0x76,0); M(KEY_CAPSLOCK,0x58,0);

    M(KEY_LEFTSHIFT,0x12,0); M(KEY_RIGHTSHIFT,0x59,0);
    M(KEY_LEFTCTRL,0x14,0); M(KEY_RIGHTCTRL,0x14,1);
    M(KEY_LEFTALT,0x11,0); M(KEY_RIGHTALT,0x11,1);

    M(KEY_F1,0x05,0); M(KEY_F2,0x06,0); M(KEY_F3,0x04,0); M(KEY_F4,0x0C,0);
    M(KEY_F5,0x03,0); M(KEY_F6,0x0B,0); M(KEY_F7,0x83,0); M(KEY_F8,0x0A,0);
    M(KEY_F9,0x01,0); M(KEY_F10,0x09,0); M(KEY_F11,0x78,0); M(KEY_F12,0x07,0);

    M(KEY_UP,0x75,1); M(KEY_DOWN,0x72,1); M(KEY_LEFT,0x6B,1); M(KEY_RIGHT,0x74,1);
    M(KEY_HOME,0x6C,1); M(KEY_END,0x69,1);
    M(KEY_PAGEUP,0x7D,1); M(KEY_PAGEDOWN,0x7A,1);
    M(KEY_INSERT,0x70,1); M(KEY_DELETE,0x71,1);

    M(KEY_KPENTER,0x5A,1); M(KEY_KPSLASH,0x4A,1);
    M(KEY_KPASTERISK,0x7C,0); M(KEY_KPMINUS,0x7B,0); M(KEY_KPPLUS,0x79,0);
    M(KEY_KP0,0x70,0); M(KEY_KP1,0x69,0); M(KEY_KP2,0x72,0);
    M(KEY_KP3,0x7A,0); M(KEY_KP4,0x6B,0); M(KEY_KP5,0x73,0);
    M(KEY_KP6,0x74,0); M(KEY_KP7,0x6C,0); M(KEY_KP8,0x75,0);
    M(KEY_KP9,0x7D,0); M(KEY_KPDOT,0x71,0);
    #undef M
}

// ---------------------------------------------------------------
// Keyboard helpers
// ---------------------------------------------------------------
static int is_keyboard_fd(int fd)
{
    unsigned long evbits[2] = {0};
    unsigned long keybits[(KEY_MAX / (8 * sizeof(unsigned long))) + 1];
    memset(keybits, 0, sizeof(keybits));
    if (ioctl(fd, EVIOCGBIT(0, sizeof(evbits)), evbits) < 0) return 0;
    if (!(evbits[0] & (1UL << EV_KEY))) return 0;
    if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keybits)), keybits) < 0) return 0;
    return (keybits[KEY_A / (8 * sizeof(unsigned long))] >>
            (KEY_A % (8 * sizeof(unsigned long)))) & 1UL;
}

static int keyboard_is_consumer(const char *name)
{
    return strstr(name, "Consumer Control") || strstr(name, "System Control");
}

static int keyboard_write_byte(ao486_session_t *s, uint8_t byte)
{
    volatile uint32_t *data = (volatile uint32_t *)(s->base + KBD_DATA_OFF);
    volatile uint32_t *status = (volatile uint32_t *)(s->base + KBD_STATUS_OFF);
    int spins = 2000;
    while ((*status & PS2_KBD_FIFO_FULL) && spins-- > 0) usleep(100);
    if (*status & PS2_KBD_FIFO_FULL) return -1;
    *data = byte;
    return 0;
}

static void keyboard_send_event(ao486_session_t *s, uint16_t code, int pressed)
{
    if (code >= 256) return;
    ps2_map_t map = s->ps2_keymap[code];
    if (map.code == 0xFF) return;
    if (map.extended && keyboard_write_byte(s, 0xE0) != 0) return;
    if (!pressed && keyboard_write_byte(s, 0xF0) != 0) return;
    keyboard_write_byte(s, map.code);
}

// ---------------------------------------------------------------
// Open keyboard devices
// ---------------------------------------------------------------
void ao486_keyboard_open_devices(ao486_session_t *s)
{
    ao486_keyboard_close_devices(s);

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

        char name[MAX_KEYBOARD_INFO] = "unknown";
        ioctl(fd, EVIOCGNAME(sizeof(name)), name);

        if (keyboard_is_consumer(name)) { close(fd); continue; }

        if (s->keyboard_count >= MAX_KEYBOARD_DEVS) { close(fd); break; }

        ioctl(fd, EVIOCGRAB, 1);
        s->keyboard_fds[s->keyboard_count] = fd;
        s->keyboard_grabbed[s->keyboard_count] = 1;
        snprintf(s->keyboard_name[s->keyboard_count],
                 sizeof(s->keyboard_name[0]), "%s", name);
        s->keyboard_count++;
    }
    closedir(dir);

    s->keyboard_ready = 1;
    if (s->keyboard_count > 0)
        printf("ao486: keyboard: %s\n", s->keyboard_name[0]);
}

void ao486_keyboard_close_devices(ao486_session_t *s)
{
    for (int i = 0; i < s->keyboard_count; i++) {
        if (s->keyboard_fds[i] >= 0) {
            if (s->keyboard_grabbed[i])
                ioctl(s->keyboard_fds[i], EVIOCGRAB, 0);
            close(s->keyboard_fds[i]);
        }
        s->keyboard_fds[i] = -1;
        s->keyboard_grabbed[i] = 0;
    }
    s->keyboard_count = 0;
    s->keyboard_ready = 0;

    // Surrender our keyboard contribution to osd_input so any held
    // nav-key bits clear when the ao486 session tears down.
    osd_input_update_local(OSD_INPUT_SRC_KEYBOARD, 0);
}

// ---------------------------------------------------------------
// Pump keyboard events
// ---------------------------------------------------------------
// Runs from the ao486 service thread via ao486_backend.c's poll().
//
// Key routing policy (unchanged from the pre-extraction behavior):
//   - F12 always toggles JOY_OSD (bit 16) regardless of OSD state. This is
//     how the OSD opens in the first place — osd_menu_fsm sees the bit flip
//     and flips osd_active.
//   - When OSD is open (OSD_STATUS bit 0), nav keys (arrows/Enter/Esc) are
//     intercepted and become joy bits; they do NOT reach the ao486 CPU's
//     PS/2 FIFO.
//   - When OSD is closed, all keys flow through to PS/2 normally.
//
// OSD joy-bit contributions are published via osd_input_update_local() —
// this module no longer touches INPUT_P1_RAW directly.
void ao486_keyboard_pump_events(ao486_session_t *s)
{
    if (!s->keyboard_ready)
        ao486_keyboard_open_devices(s);

    volatile uint32_t *osd_st_reg = (volatile uint32_t *)(s->base + OSD_STATUS_OFF);
    int state_changed = 0;

    for (int i = 0; i < s->keyboard_count; i++) {
        struct input_event ev;
        ssize_t got;
        do {
            got = read(s->keyboard_fds[i], &ev, sizeof(ev));
            if (got != (ssize_t)sizeof(ev) || ev.type != EV_KEY)
                continue;

            // F12 = OSD toggle, always routed to joy_osd bit.
            if (ev.code == OSD_HOTKEY) {
                if (ev.value == 1) s->joy0_raw |= JOY_OSD;
                else if (ev.value == 0) s->joy0_raw &= ~JOY_OSD;
                state_changed = 1;
                continue;
            }

            // OSD open — map arrows/enter/esc to joypad bits and SWALLOW
            // the key (do not forward to PS/2 FIFO).
            uint32_t osd_status = *osd_st_reg;
            if (osd_status & 1) {
                int bit = -1;
                switch (ev.code) {
                case KEY_UP:    bit = 3; break;
                case KEY_DOWN:  bit = 2; break;
                case KEY_LEFT:  bit = 1; break;
                case KEY_RIGHT: bit = 0; break;
                case KEY_ENTER: bit = 9; break;
                case KEY_ESC:   bit = 7; break;
                }
                if (bit >= 0) {
                    if (ev.value) s->joy0_raw |= (1u << bit);
                    else          s->joy0_raw &= ~(1u << bit);
                    state_changed = 1;
                }
                continue;  // swallow all keys while OSD open
            }

            // Normal key → PS/2 FIFO to ao486 CPU
            if (ev.value == 1 || ev.value == 2)
                keyboard_send_event(s, ev.code, 1);
            else if (ev.value == 0)
                keyboard_send_event(s, ev.code, 0);
        } while (got == (ssize_t)sizeof(ev));
    }

    // Publish the keyboard's OSD-intent bitmap to the shared merge owner.
    // One call per pump, not per event, to minimize cross-thread locking.
    if (state_changed)
        osd_input_update_local(OSD_INPUT_SRC_KEYBOARD, s->joy0_raw);
}
