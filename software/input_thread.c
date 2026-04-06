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
#include <sys/ioctl.h>
#include <linux/input.h>

// ---------------------------------------------------------------
// Thread control
// ---------------------------------------------------------------
static pthread_t g_thread;
static volatile int g_running = 0;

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
            case ABS_X:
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
            case ABS_Y:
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

    for (int i = 0; i < *ndevs; i++)
        close(devs[i].fd);

    memset(&joy[0], 0, sizeof(joy[0]));
    memset(&joy[1], 0, sizeof(joy[1]));
    kb_present = 0;

    *ndevs = discover_devices(devs, MAX_DEVICES);

    static const int btn_codes[] = {
        BTN_SOUTH, BTN_EAST, BTN_NORTH, BTN_WEST,
        BTN_C, BTN_START, BTN_SELECT, KEY_BACK, KEY_SEARCH, BTN_MODE,
        BTN_TL, BTN_TR, BTN_TL2, BTN_TR2, BTN_THUMBL, BTN_THUMBR,
        BTN_DPAD_UP, BTN_DPAD_DOWN, BTN_DPAD_LEFT, BTN_DPAD_RIGHT,
    };
    static const int btn_codes_n = sizeof(btn_codes) / sizeof(btn_codes[0]);

    for (int i = 0; i < *ndevs; i++) {
        pfds[i].fd = devs[i].fd;
        pfds[i].events = POLLIN;

        int p = devs[i].player;
        if (devs[i].type == DEV_GAMEPAD) {
            joy[p].present = 1;
            joy[p].shield_profile = is_nvidia_shield(devs[i].name);

            unsigned long key_bits[(KEY_MAX + 8) / (sizeof(unsigned long) * 8) + 1];
            memset(key_bits, 0, sizeof(key_bits));
            if (ioctl(devs[i].fd, EVIOCGKEY(sizeof(key_bits)), key_bits) == 0) {
                struct input_event synth = { .type = EV_KEY, .value = 1 };
                for (int b = 0; b < btn_codes_n; b++) {
                    int code = btn_codes[b];
                    if (key_bits[code / (sizeof(unsigned long) * 8)] &
                        (1UL << (code % (sizeof(unsigned long) * 8)))) {
                        synth.code = code;
                        process_gamepad_event(p, &synth);
                    }
                }
            }

            struct input_absinfo abs_info;
            if (ioctl(devs[i].fd, EVIOCGABS(ABS_HAT0X), &abs_info) == 0)
                joy[p].hat_seen = 1;
            if (ioctl(devs[i].fd, EVIOCGABS(ABS_HAT0Y), &abs_info) == 0)
                joy[p].hat_seen = 1;

            struct input_event synth = { .type = EV_ABS };
            if (ioctl(devs[i].fd, EVIOCGABS(ABS_X), &abs_info) == 0) {
                synth.code = ABS_X; synth.value = abs_info.value;
                process_gamepad_event(p, &synth);
            }
            if (ioctl(devs[i].fd, EVIOCGABS(ABS_Y), &abs_info) == 0) {
                synth.code = ABS_Y; synth.value = abs_info.value;
                process_gamepad_event(p, &synth);
            }
            if (joy[p].hat_seen) {
                if (ioctl(devs[i].fd, EVIOCGABS(ABS_HAT0X), &abs_info) == 0) {
                    synth.code = ABS_HAT0X; synth.value = abs_info.value;
                    process_gamepad_event(p, &synth);
                }
                if (ioctl(devs[i].fd, EVIOCGABS(ABS_HAT0Y), &abs_info) == 0) {
                    synth.code = ABS_HAT0Y; synth.value = abs_info.value;
                    process_gamepad_event(p, &synth);
                }
            }
            joy_dirty[p] = 1;
        } else {
            kb_present = 1;
        }
    }

    // Propagate disconnects
    for (int p = 0; p < 2; p++) {
        if (was_present[p] && !joy[p].present)
            joy_dirty[p] = 1;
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
        int ret = poll(pfds, ndevs, 16);

        if (ret > 0) {
            for (int i = 0; i < ndevs; i++) {
                if (!(pfds[i].revents & POLLIN)) continue;

                struct input_event ev;
                ssize_t rd;
                while ((rd = read(devs[i].fd, &ev, sizeof(ev))) == (ssize_t)sizeof(ev)) {
                    if (ev.type == EV_SYN && ev.code == SYN_DROPPED) {
                        last_resync.tv_sec = 0;
                        break;
                    }
                    if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
                        flush_dirty();
                        continue;
                    }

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

        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);

        // Hot-plug rescan
        int rescan_ms = (last_rescan.tv_sec == 0) ? 0 : 10000;
        if (timespec_diff_ms(&now, &last_rescan) >= rescan_ms) {
            last_rescan = now;
            rescan_devices(devs, &ndevs, pfds);
        }

        // Periodic D-pad resync (200ms)
        if (timespec_diff_ms(&now, &last_resync) >= 200) {
            last_resync = now;
            static const int dpad_codes[] = {
                BTN_DPAD_UP, BTN_DPAD_DOWN, BTN_DPAD_LEFT, BTN_DPAD_RIGHT,
            };
            static const int dpad_codes_n = sizeof(dpad_codes) / sizeof(dpad_codes[0]);

            for (int i = 0; i < ndevs; i++) {
                if (devs[i].type != DEV_GAMEPAD) continue;
                int p = devs[i].player;

                joy[p].buttons &= ~(JOY_RIGHT | JOY_LEFT | JOY_DOWN | JOY_UP);
                joy[p].raw_buttons &= ~(JOY_RIGHT | JOY_LEFT | JOY_DOWN | JOY_UP);

                unsigned long key_bits[(KEY_MAX + 8) / (sizeof(unsigned long) * 8) + 1];
                memset(key_bits, 0, sizeof(key_bits));
                int have_keys = (ioctl(devs[i].fd, EVIOCGKEY(sizeof(key_bits)), key_bits) == 0);

                struct input_absinfo abs_info;
                struct input_event synth = { .type = EV_ABS };
                int has_hat_x = 0, has_hat_y = 0, hat_x = 0, hat_y = 0;

                if (ioctl(devs[i].fd, EVIOCGABS(ABS_HAT0X), &abs_info) == 0) {
                    has_hat_x = 1; hat_x = abs_info.value;
                }
                if (ioctl(devs[i].fd, EVIOCGABS(ABS_HAT0Y), &abs_info) == 0) {
                    has_hat_y = 1; hat_y = abs_info.value;
                }
                joy[p].hat_seen = has_hat_x || has_hat_y;

                if (joy[p].hat_seen) {
                    if (has_hat_x) { synth.code = ABS_HAT0X; synth.value = hat_x; process_gamepad_event(p, &synth); }
                    if (has_hat_y) { synth.code = ABS_HAT0Y; synth.value = hat_y; process_gamepad_event(p, &synth); }
                } else {
                    if (have_keys) {
                        struct input_event key_ev = { .type = EV_KEY, .value = 1 };
                        for (int b = 0; b < dpad_codes_n; b++) {
                            int code = dpad_codes[b];
                            if (key_bits[code / (sizeof(unsigned long) * 8)] &
                                (1UL << (code % (sizeof(unsigned long) * 8)))) {
                                key_ev.code = code;
                                process_gamepad_event(p, &key_ev);
                            }
                        }
                    }
                    if (ioctl(devs[i].fd, EVIOCGABS(ABS_X), &abs_info) == 0) {
                        synth.code = ABS_X; synth.value = abs_info.value;
                        process_gamepad_event(p, &synth);
                    }
                    if (ioctl(devs[i].fd, EVIOCGABS(ABS_Y), &abs_info) == 0) {
                        synth.code = ABS_Y; synth.value = abs_info.value;
                        process_gamepad_event(p, &synth);
                    }
                }
            }
            flush_dirty();
        }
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

void input_thread_stop(void)
{
    if (!g_running) return;
    g_running = 0;
    pthread_join(g_thread, NULL);
}
