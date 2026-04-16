// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
// ============================================================================
// input_thread.c — Evdev Input Thread for retrodesd (Option B collapse)
// ============================================================================
// All evdev logic from the former standalone input_daemon, now running as a
// pthread inside retrodesd. Feeds gamepad and keyboard state directly into
// the osd_input merge owner via osd_input_update_local() — no socket IPC.
//
// Preserves all input_daemon behavior: Shield remap, HAT/stick preference,
// SOCD cleanup, hot-plug rescan, periodic resync, keyboard OSD nav mapping.
// ============================================================================

#define _GNU_SOURCE
#include "input_thread.h"
#include "input_common.h"
#include "osd_input.h"

#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <signal.h>
#include <time.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sys/ioctl.h>
#include <linux/input.h>

// ---------------------------------------------------------------
// Thread control
// ---------------------------------------------------------------
static pthread_t g_thread;
static volatile int g_running = 0;
static _Atomic int g_keyboard_osd_enabled = 1;
static _Atomic int g_force_rescan = 0;

// ---------------------------------------------------------------
// Gamepad + keyboard state (thread-local, no external access)
// ---------------------------------------------------------------
typedef enum {
    SHIELD_REMAP_AUTO = 0,
    SHIELD_REMAP_ON   = 1,
    SHIELD_REMAP_OFF  = 2,
} shield_remap_mode_t;

static shield_remap_mode_t g_shield_remap_mode = SHIELD_REMAP_AUTO;

typedef struct {
    uint32_t buttons;
    uint32_t raw_buttons;
    int      present;
    int      hat_seen;
    int      shield_profile;
} gamepad_state_t;

static gamepad_state_t joy[2];
static uint32_t kb_osd_buttons;
static int kb_present;

// Dirty flags
static int joy_dirty[2];
static int kb_osd_dirty;

static int is_nvidia_shield(const char *name)
{
    return name && strstr(name, "NVIDIA") != NULL;
}

static int should_apply_shield_remap(int player)
{
    if (g_shield_remap_mode == SHIELD_REMAP_ON) return 1;
    if (g_shield_remap_mode == SHIELD_REMAP_OFF) return 0;
    return (player >= 0 && player <= 1) ? joy[player].shield_profile : 0;
}

static int map_btn_to_joy_bit(int player, int code)
{
    if (should_apply_shield_remap(player)) {
        if (code == BTN_SOUTH) return 7;
        if (code == BTN_EAST)  return 9;
    }
    return evdev_btn_to_joy_bit(code);
}

// ---------------------------------------------------------------
// Event processing (identical to input_daemon.c)
// ---------------------------------------------------------------
static void process_gamepad_event(int player, struct input_event *ev)
{
    if (player < 0 || player > 1) return;

    uint32_t prev_buttons = joy[player].buttons;
    uint32_t prev_raw     = joy[player].raw_buttons;

    if (ev->type == EV_KEY) {
        int bit = map_btn_to_joy_bit(player, ev->code);
        int raw_bit = evdev_btn_to_joy_bit(ev->code);
        if (bit >= 0) {
            if (ev->value) {
                joy[player].buttons |= (1u << bit);
                switch (bit) {
                    case 0: joy[player].buttons &= ~JOY_LEFT;  break;
                    case 1: joy[player].buttons &= ~JOY_RIGHT; break;
                    case 2: joy[player].buttons &= ~JOY_UP;    break;
                    case 3: joy[player].buttons &= ~JOY_DOWN;  break;
                }
            } else {
                joy[player].buttons &= ~(1u << bit);
            }
        }
        if (raw_bit >= 0) {
            if (ev->value) {
                joy[player].raw_buttons |= (1u << raw_bit);
                switch (raw_bit) {
                    case 0: joy[player].raw_buttons &= ~JOY_LEFT;  break;
                    case 1: joy[player].raw_buttons &= ~JOY_RIGHT; break;
                    case 2: joy[player].raw_buttons &= ~JOY_UP;    break;
                    case 3: joy[player].raw_buttons &= ~JOY_DOWN;  break;
                }
            } else {
                joy[player].raw_buttons &= ~(1u << raw_bit);
            }
        }
    } else if (ev->type == EV_ABS) {
        switch (ev->code) {
            case ABS_HAT0X:
                joy[player].hat_seen = 1;
                joy[player].buttons &= ~(JOY_RIGHT | JOY_LEFT);
                joy[player].raw_buttons &= ~(JOY_RIGHT | JOY_LEFT);
                if (ev->value > 0)  { joy[player].buttons |= JOY_RIGHT; joy[player].raw_buttons |= JOY_RIGHT; }
                if (ev->value < 0)  { joy[player].buttons |= JOY_LEFT;  joy[player].raw_buttons |= JOY_LEFT;  }
                break;
            case ABS_HAT0Y:
                joy[player].hat_seen = 1;
                joy[player].buttons &= ~(JOY_DOWN | JOY_UP);
                joy[player].raw_buttons &= ~(JOY_DOWN | JOY_UP);
                if (ev->value > 0)  { joy[player].buttons |= JOY_DOWN; joy[player].raw_buttons |= JOY_DOWN; }
                if (ev->value < 0)  { joy[player].buttons |= JOY_UP;   joy[player].raw_buttons |= JOY_UP;   }
                break;
            case ABS_X: {
                // Push the scaled analog value to osd_input regardless of
                // hat_seen — cores like CoCo2 need the full analog range
                // even when a HAT is providing the D-pad view for OSD nav.
                uint8_t scaled;
                if (ev->value >= -128 && ev->value <= 127) {
                    scaled = (uint8_t)(ev->value + 128);
                } else {
                    int v = ev->value;
                    if (v < -32768) v = -32768;
                    if (v >  32767) v =  32767;
                    scaled = (uint8_t)(((v + 32768) >> 8) & 0xFF);
                }
                osd_input_src_t src = (player == 0)
                    ? OSD_INPUT_SRC_P1_GAMEPAD
                    : OSD_INPUT_SRC_P2_GAMEPAD;
                // Read current Y, then update both so we don't lose it.
                uint8_t cur_y = 128;
                osd_input_get_analog(src, NULL, &cur_y);
                osd_input_update_analog(src, scaled, cur_y);
                if (joy[player].hat_seen) break;
                joy[player].buttons &= ~(JOY_RIGHT | JOY_LEFT);
                joy[player].raw_buttons &= ~(JOY_RIGHT | JOY_LEFT);
                if (ev->value >= -1 && ev->value <= 1) {
                    if (ev->value > 0) { joy[player].buttons |= JOY_RIGHT; joy[player].raw_buttons |= JOY_RIGHT; }
                    if (ev->value < 0) { joy[player].buttons |= JOY_LEFT;  joy[player].raw_buttons |= JOY_LEFT;  }
                } else {
                    int thr = (ev->value >= -128 && ev->value <= 127) ? 96 : 16000;
                    if (ev->value > thr)  { joy[player].buttons |= JOY_RIGHT; joy[player].raw_buttons |= JOY_RIGHT; }
                    if (ev->value < -thr) { joy[player].buttons |= JOY_LEFT;  joy[player].raw_buttons |= JOY_LEFT;  }
                }
                break;
            }
            case ABS_Y: {
                uint8_t scaled;
                if (ev->value >= -128 && ev->value <= 127) {
                    scaled = (uint8_t)(ev->value + 128);
                } else {
                    int v = ev->value;
                    if (v < -32768) v = -32768;
                    if (v >  32767) v =  32767;
                    scaled = (uint8_t)(((v + 32768) >> 8) & 0xFF);
                }
                osd_input_src_t src = (player == 0)
                    ? OSD_INPUT_SRC_P1_GAMEPAD
                    : OSD_INPUT_SRC_P2_GAMEPAD;
                uint8_t cur_x = 128;
                osd_input_get_analog(src, &cur_x, NULL);
                osd_input_update_analog(src, cur_x, scaled);
                if (joy[player].hat_seen) break;
                joy[player].buttons &= ~(JOY_DOWN | JOY_UP);
                joy[player].raw_buttons &= ~(JOY_DOWN | JOY_UP);
                if (ev->value >= -1 && ev->value <= 1) {
                    if (ev->value > 0) { joy[player].buttons |= JOY_DOWN; joy[player].raw_buttons |= JOY_DOWN; }
                    if (ev->value < 0) { joy[player].buttons |= JOY_UP;   joy[player].raw_buttons |= JOY_UP;   }
                } else {
                    int thr = (ev->value >= -128 && ev->value <= 127) ? 96 : 16000;
                    if (ev->value > thr)  { joy[player].buttons |= JOY_DOWN; joy[player].raw_buttons |= JOY_DOWN; }
                    if (ev->value < -thr) { joy[player].buttons |= JOY_UP;   joy[player].raw_buttons |= JOY_UP;   }
                }
                break;
            }
        }
    }

    if (joy[player].buttons != prev_buttons ||
        joy[player].raw_buttons != prev_raw)
        joy_dirty[player] = 1;
}

static void process_keyboard_event(struct input_event *ev)
{
    if (ev->type != EV_KEY) return;

    uint32_t prev = kb_osd_buttons;
    int joy_bit = -1;
    switch (ev->code) {
    case KEY_UP:    joy_bit = 3;  break;
    case KEY_DOWN:  joy_bit = 2;  break;
    case KEY_LEFT:  joy_bit = 1;  break;
    case KEY_RIGHT: joy_bit = 0;  break;
    case KEY_ENTER: joy_bit = 9;  break;
    case KEY_ESC:   joy_bit = 7;  break;
    case KEY_F12:   joy_bit = 16; break;
    }
    if (joy_bit >= 0) {
        if (ev->value)
            kb_osd_buttons |= (1u << joy_bit);
        else
            kb_osd_buttons &= ~(1u << joy_bit);
    }
    if (kb_osd_buttons != prev)
        kb_osd_dirty = 1;
}

static int discover_devices_filtered(input_dev_t devs[], int max_devs)
{
    int count = 0;
    int gamepad_idx = 0;
    int allow_keyboards =
        atomic_load_explicit(&g_keyboard_osd_enabled, memory_order_acquire);

    for (int i = 0; i < 32 && count < max_devs; i++) {
        char path[32];
        snprintf(path, sizeof(path), "/dev/input/event%d", i);

        int fd = open(path, O_RDONLY | O_NONBLOCK);
        if (fd < 0) continue;

        char name[256] = "Unknown";
        ioctl(fd, EVIOCGNAME(sizeof(name)), name);

        unsigned long evbits[NBITS(EV_MAX)] = {0};
        unsigned long keybits[NBITS(KEY_MAX)] = {0};
        unsigned long absbits[NBITS(ABS_MAX)] = {0};

        ioctl(fd, EVIOCGBIT(0, sizeof(evbits)), evbits);
        ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keybits)), keybits);
        ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(absbits)), absbits);

        int is_gamepad = TEST_BIT(BTN_GAMEPAD, keybits) ||
                         TEST_BIT(BTN_SOUTH, keybits) ||
                         (TEST_BIT(EV_ABS, evbits) && TEST_BIT(ABS_HAT0X, absbits));
        int is_keyboard = TEST_BIT(EV_KEY, evbits) &&
                          TEST_BIT(KEY_A, keybits) &&
                          TEST_BIT(KEY_Z, keybits) &&
                          TEST_BIT(KEY_ENTER, keybits);

        if (is_gamepad) {
            devs[count].fd = fd;
            snprintf(devs[count].path, sizeof(devs[count].path), "%s", path);
            snprintf(devs[count].name, sizeof(devs[count].name), "%s", name);
            devs[count].type = DEV_GAMEPAD;
            devs[count].player = (gamepad_idx < 2) ? gamepad_idx : 0;
            gamepad_idx++;
            count++;
        } else if (is_keyboard && allow_keyboards) {
            devs[count].fd = fd;
            snprintf(devs[count].path, sizeof(devs[count].path), "%s", path);
            snprintf(devs[count].name, sizeof(devs[count].name), "%s", name);
            devs[count].type = DEV_KEYBOARD;
            devs[count].player = -1;
            count++;
        } else {
            close(fd);
        }
    }

    return count;
}

// ---------------------------------------------------------------
// Full state rebuild from kernel truth (recovery path)
// ---------------------------------------------------------------
// Queries ALL button and axis state from the kernel via ioctl,
// rebuilds the complete button bitmap using the same remap and
// hat-vs-analog precedence logic as normal event processing.
// Used by: periodic resync, SYN_DROPPED recovery.
static void rebuild_gamepad_state(int player, int fd)
{
    if (player < 0 || player > 1) return;

    uint32_t new_buttons = 0;
    uint32_t new_raw     = 0;

    // --- Query all key (button) states ---
    unsigned long key_bits[NBITS(KEY_MAX + 1)];
    memset(key_bits, 0, sizeof(key_bits));
    int have_keys = (ioctl(fd, EVIOCGKEY(sizeof(key_bits)), key_bits) == 0);

    if (have_keys) {
        // All mapped face buttons + D-pad buttons
        static const int all_btn_codes[] = {
            BTN_SOUTH, BTN_EAST, BTN_WEST, BTN_NORTH,
            BTN_START, BTN_SELECT, BTN_C, BTN_Z,
            BTN_TL, BTN_TR, BTN_TL2, BTN_TR2,
            BTN_THUMBL, BTN_THUMBR, BTN_MODE,
            BTN_DPAD_UP, BTN_DPAD_DOWN, BTN_DPAD_LEFT, BTN_DPAD_RIGHT,
            KEY_BACK, KEY_SEARCH,
        };
        static const int all_btn_count = sizeof(all_btn_codes) / sizeof(all_btn_codes[0]);

        for (int b = 0; b < all_btn_count; b++) {
            int code = all_btn_codes[b];
            if (TEST_BIT(code, key_bits)) {
                int bit = map_btn_to_joy_bit(player, code);
                int raw_bit = evdev_btn_to_joy_bit(code);
                if (bit >= 0)     new_buttons |= (1u << bit);
                if (raw_bit >= 0) new_raw     |= (1u << raw_bit);
            }
        }
    }

    // --- Query axis/hat state (same precedence as event processing) ---
    struct input_absinfo abs_info;
    int has_hat_x = 0, has_hat_y = 0;

    if (ioctl(fd, EVIOCGABS(ABS_HAT0X), &abs_info) == 0) {
        has_hat_x = 1;
        if (abs_info.value > 0)  { new_buttons |= JOY_RIGHT; new_raw |= JOY_RIGHT; }
        if (abs_info.value < 0)  { new_buttons |= JOY_LEFT;  new_raw |= JOY_LEFT;  }
    }
    if (ioctl(fd, EVIOCGABS(ABS_HAT0Y), &abs_info) == 0) {
        has_hat_y = 1;
        if (abs_info.value > 0)  { new_buttons |= JOY_DOWN; new_raw |= JOY_DOWN; }
        if (abs_info.value < 0)  { new_buttons |= JOY_UP;   new_raw |= JOY_UP;   }
    }

    joy[player].hat_seen = has_hat_x || has_hat_y;

    // Analog stick fallback (only if no hat)
    if (!joy[player].hat_seen) {
        // Clear direction bits from key-based D-pad (analog overrides)
        new_buttons &= ~(JOY_RIGHT | JOY_LEFT | JOY_DOWN | JOY_UP);
        new_raw     &= ~(JOY_RIGHT | JOY_LEFT | JOY_DOWN | JOY_UP);

        if (ioctl(fd, EVIOCGABS(ABS_X), &abs_info) == 0) {
            int v = abs_info.value;
            if (v >= -1 && v <= 1) {
                if (v > 0) { new_buttons |= JOY_RIGHT; new_raw |= JOY_RIGHT; }
                if (v < 0) { new_buttons |= JOY_LEFT;  new_raw |= JOY_LEFT;  }
            } else {
                int thr = (v >= -128 && v <= 127) ? 96 : 16000;
                if (v > thr)  { new_buttons |= JOY_RIGHT; new_raw |= JOY_RIGHT; }
                if (v < -thr) { new_buttons |= JOY_LEFT;  new_raw |= JOY_LEFT;  }
            }
        }
        if (ioctl(fd, EVIOCGABS(ABS_Y), &abs_info) == 0) {
            int v = abs_info.value;
            if (v >= -1 && v <= 1) {
                if (v > 0) { new_buttons |= JOY_DOWN; new_raw |= JOY_DOWN; }
                if (v < 0) { new_buttons |= JOY_UP;   new_raw |= JOY_UP;   }
            } else {
                int thr = (v >= -128 && v <= 127) ? 96 : 16000;
                if (v > thr)  { new_buttons |= JOY_DOWN; new_raw |= JOY_DOWN; }
                if (v < -thr) { new_buttons |= JOY_UP;   new_raw |= JOY_UP;   }
            }
        }
    }

    // Atomic replacement — no clear-then-read gap
    joy[player].buttons     = new_buttons;
    joy[player].raw_buttons = new_raw;
    joy_dirty[player] = 1;
}

// ---------------------------------------------------------------
// Direction-only resync from kernel truth (periodic maintenance)
// ---------------------------------------------------------------
// Only rebuilds D-pad/hat/analog stick state. Preserves face button
// state from the event stream. Full face-button rebuild via EVIOCGKEY
// can truncate Bluetooth-held button presses because the kernel's key
// state snapshot may lag the actual physical state by a radio frame.
// Direction-only is safe because directions are absolute (hat/axis
// value reflects current physical state), not edge-triggered.
static void resync_directions(int player, int fd)
{
    if (player < 0 || player > 1) return;

    #define DPAD_MASK (JOY_RIGHT | JOY_LEFT | JOY_DOWN | JOY_UP)

    uint32_t new_dpad = 0;
    struct input_absinfo abs_info;
    int has_hat_x = 0, has_hat_y = 0;

    if (ioctl(fd, EVIOCGABS(ABS_HAT0X), &abs_info) == 0) {
        has_hat_x = 1;
        if (abs_info.value > 0)  new_dpad |= JOY_RIGHT;
        if (abs_info.value < 0)  new_dpad |= JOY_LEFT;
    }
    if (ioctl(fd, EVIOCGABS(ABS_HAT0Y), &abs_info) == 0) {
        has_hat_y = 1;
        if (abs_info.value > 0)  new_dpad |= JOY_DOWN;
        if (abs_info.value < 0)  new_dpad |= JOY_UP;
    }

    joy[player].hat_seen = has_hat_x || has_hat_y;

    if (!joy[player].hat_seen) {
        // Analog stick fallback — also check D-pad keys
        unsigned long key_bits[NBITS(KEY_MAX + 1)];
        memset(key_bits, 0, sizeof(key_bits));
        if (ioctl(fd, EVIOCGKEY(sizeof(key_bits)), key_bits) == 0) {
            if (TEST_BIT(BTN_DPAD_UP, key_bits))    new_dpad |= JOY_UP;
            if (TEST_BIT(BTN_DPAD_DOWN, key_bits))  new_dpad |= JOY_DOWN;
            if (TEST_BIT(BTN_DPAD_LEFT, key_bits))  new_dpad |= JOY_LEFT;
            if (TEST_BIT(BTN_DPAD_RIGHT, key_bits)) new_dpad |= JOY_RIGHT;
        }

        if (ioctl(fd, EVIOCGABS(ABS_X), &abs_info) == 0) {
            int v = abs_info.value;
            if (v >= -1 && v <= 1) {
                if (v > 0) new_dpad |= JOY_RIGHT;
                if (v < 0) new_dpad |= JOY_LEFT;
            } else {
                int thr = (v >= -128 && v <= 127) ? 96 : 16000;
                if (v > thr)  new_dpad |= JOY_RIGHT;
                if (v < -thr) new_dpad |= JOY_LEFT;
            }
        }
        if (ioctl(fd, EVIOCGABS(ABS_Y), &abs_info) == 0) {
            int v = abs_info.value;
            if (v >= -1 && v <= 1) {
                if (v > 0) new_dpad |= JOY_DOWN;
                if (v < 0) new_dpad |= JOY_UP;
            } else {
                int thr = (v >= -128 && v <= 127) ? 96 : 16000;
                if (v > thr)  new_dpad |= JOY_DOWN;
                if (v < -thr) new_dpad |= JOY_UP;
            }
        }
    }

    // Atomic swap of direction bits only — face buttons untouched
    uint32_t prev_buttons = joy[player].buttons;
    uint32_t prev_raw     = joy[player].raw_buttons;
    joy[player].buttons     = (prev_buttons & ~DPAD_MASK) | new_dpad;
    joy[player].raw_buttons = (prev_raw     & ~DPAD_MASK) | new_dpad;

    if (joy[player].buttons != prev_buttons || joy[player].raw_buttons != prev_raw)
        joy_dirty[player] = 1;

    #undef DPAD_MASK
}

// ---------------------------------------------------------------
// Flush dirty state → osd_input (direct call, no socket)
// ---------------------------------------------------------------
static void flush_dirty(void)
{
    for (int p = 0; p < 2; p++) {
        if (!joy_dirty[p]) continue;
        osd_input_src_t src = (p == 0) ? OSD_INPUT_SRC_P1_GAMEPAD
                                        : OSD_INPUT_SRC_P2_GAMEPAD;
        if (joy[p].present)
            osd_input_update_local_ext(src, joy[p].buttons, joy[p].raw_buttons);
        else
            osd_input_update_local_ext(src, 0, 0);
        joy_dirty[p] = 0;
    }
    if (kb_osd_dirty) {
        osd_input_update_local(OSD_INPUT_SRC_KBD_REMOTE, kb_osd_buttons);
        kb_osd_dirty = 0;
    }
}

// ---------------------------------------------------------------
// Hot-plug rescan
// ---------------------------------------------------------------
static int64_t timespec_diff_ms(struct timespec *a, struct timespec *b) {
    return (a->tv_sec - b->tv_sec) * 1000 +
           (a->tv_nsec - b->tv_nsec) / 1000000;
}

static int rescan_devices(input_dev_t devs[], int *ndevs, struct pollfd pfds[])
{
    int was_present[2] = { joy[0].present, joy[1].present };
    uint32_t prev_kb_buttons = kb_osd_buttons;

    for (int i = 0; i < *ndevs; i++)
        close(devs[i].fd);

    memset(&joy[0], 0, sizeof(joy[0]));
    memset(&joy[1], 0, sizeof(joy[1]));
    kb_present = 0;

    *ndevs = discover_devices_filtered(devs, MAX_DEVICES);

    for (int i = 0; i < *ndevs; i++) {
        pfds[i].fd = devs[i].fd;
        pfds[i].events = POLLIN;
        devs[i].syn_dropped = 0;

        int p = devs[i].player;
        if (devs[i].type == DEV_GAMEPAD) {
            joy[p].present = 1;
            joy[p].shield_profile = is_nvidia_shield(devs[i].name);
            // Use canonical full-state rebuild — one authoritative path
            rebuild_gamepad_state(p, devs[i].fd);
        } else {
            kb_present = 1;
        }
    }

    // Propagate disconnects
    for (int p = 0; p < 2; p++) {
        if (was_present[p] && !joy[p].present)
            joy_dirty[p] = 1;
    }

    if (prev_kb_buttons &&
        (!kb_present ||
         !atomic_load_explicit(&g_keyboard_osd_enabled, memory_order_acquire))) {
        kb_osd_buttons = 0;
        kb_osd_dirty = 1;
    }

    return *ndevs;
}

// ---------------------------------------------------------------
// Thread main loop
// ---------------------------------------------------------------
static void *input_thread_fn(void *arg)
{
    (void)arg;

    input_dev_t devs[MAX_DEVICES];
    struct pollfd pfds[MAX_DEVICES];
    int ndevs = 0;

    rescan_devices(devs, &ndevs, pfds);
    if (ndevs > 0)
        fprintf(stderr, "input_thread: monitoring %d device(s)\n", ndevs);

    struct timespec last_rescan, last_resync;
    clock_gettime(CLOCK_MONOTONIC, &last_rescan);
    last_resync = last_rescan;

    while (g_running) {
        if (atomic_exchange_explicit(&g_force_rescan, 0, memory_order_acq_rel))
            rescan_devices(devs, &ndevs, pfds);

        int ret = poll(pfds, ndevs, 16);

        if (ret > 0) {
            for (int i = 0; i < ndevs; i++) {
                if (!(pfds[i].revents & POLLIN)) continue;

                struct input_event ev;
                ssize_t rd;

                while ((rd = read(devs[i].fd, &ev, sizeof(ev))) == (ssize_t)sizeof(ev)) {
                    if (ev.type == EV_SYN && ev.code == SYN_DROPPED) {
                        // Mark device out-of-sync — discard events until next SYN_REPORT
                        devs[i].syn_dropped = 1;
                        continue;
                    }
                    if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
                        if (devs[i].syn_dropped) {
                            // Sync boundary after SYN_DROPPED — rebuild full state from kernel
                            devs[i].syn_dropped = 0;
                            if (devs[i].type == DEV_GAMEPAD)
                                rebuild_gamepad_state(devs[i].player, devs[i].fd);
                        }
                        flush_dirty();
                        continue;
                    }

                    // Discard events while out-of-sync
                    if (devs[i].syn_dropped) continue;

                    if (devs[i].type == DEV_GAMEPAD)
                        process_gamepad_event(devs[i].player, &ev);
                    else
                        process_keyboard_event(&ev);
                }

                if (rd == 0 || (rd < 0 && errno != EAGAIN))
                    last_rescan.tv_sec = 0;
            }
        }

        flush_dirty();
        osd_input_tick();  // expire stale debounce timers even when no events arrived

        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);

        // Hot-plug rescan
        int rescan_ms = (last_rescan.tv_sec == 0) ? 0 : 10000;
        if (timespec_diff_ms(&now, &last_rescan) >= rescan_ms) {
            last_rescan = now;
            rescan_devices(devs, &ndevs, pfds);
        }

        // Periodic resync disabled — event-driven input only.
        // Full rebuild happens on SYN_DROPPED, startup, and hot-plug.
        // Direction-only resync available via resync_directions() if needed.
        (void)last_resync;
    }

    // Cleanup: close all devices, zero all sources
    for (int i = 0; i < ndevs; i++)
        close(devs[i].fd);

    osd_input_update_local(OSD_INPUT_SRC_P1_GAMEPAD, 0);
    osd_input_update_local(OSD_INPUT_SRC_P2_GAMEPAD, 0);
    osd_input_update_local(OSD_INPUT_SRC_KBD_REMOTE, 0);

    fprintf(stderr, "input_thread: stopped\n");
    return NULL;
}

// ---------------------------------------------------------------
// Public API
// ---------------------------------------------------------------
int input_thread_start(void)
{
    memset(joy, 0, sizeof(joy));
    kb_osd_buttons = 0;
    kb_present = 0;
    joy_dirty[0] = joy_dirty[1] = 0;
    kb_osd_dirty = 0;

    g_running = 1;
    if (pthread_create(&g_thread, NULL, input_thread_fn, NULL) != 0) {
        fprintf(stderr, "input_thread: pthread_create failed: %s\n",
                strerror(errno));
        g_running = 0;
        return -1;
    }
    fprintf(stderr, "input_thread: started\n");
    return 0;
}

void input_thread_set_keyboard_osd_enabled(int enabled)
{
    atomic_store_explicit(&g_keyboard_osd_enabled, enabled ? 1 : 0,
                          memory_order_release);
    atomic_store_explicit(&g_force_rescan, 1, memory_order_release);
}

void input_thread_stop(void)
{
    if (!g_running) return;
    g_running = 0;
    pthread_join(g_thread, NULL);
}
