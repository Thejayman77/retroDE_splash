// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
// ============================================================================
// input_daemon — RetroDE Input Daemon (Evdev → retrodesd over Unix Socket)
// ============================================================================
// Reads USB gamepad and keyboard input via Linux evdev, forwards the player
// state to retrodesd over SOCK_SEQPACKET at /run/retrodesd/input.sock.
//
// This daemon does NOT mmap the FPGA bridge. retrodesd is the sole owner of
// INPUT_P1, INPUT_P2, and INPUT_P1_RAW (see osd_input.c). input_daemon is a
// pure event producer that hands snapshots to retrodesd; retrodesd merges
// them with any local keyboard sources and writes the bridge registers.
//
// Prior to the Phase A splash rebuild, this daemon mmap'd the bridge and
// wrote 0x040/0x044/0x048 from its own address space, racing with ao486_
// keyboard.c's in-process writes. The socket-only design eliminates the
// cross-process race while keeping evdev handling (which belongs in a
// dedicated daemon anyway) out of retrodesd's critical path.
//
// Compile:
//   aarch64-linux-gnu-gcc -O2 -static -o input_daemon software/input_daemon.c
//
// Usage:
//   sudo ./input_daemon [-v] [--shield-remap=auto|on|off]
//     -v    Verbose: print events and connection state to stdout
// ============================================================================

#define _GNU_SOURCE
#include "input_common.h"
#include "osd_input_proto.h"

#include <signal.h>
#include <time.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/types.h>

static volatile int running = 1;

typedef enum {
    SHIELD_REMAP_AUTO = 0,  // remap only NVIDIA Shield controllers
    SHIELD_REMAP_ON   = 1,  // force remap on all gamepads
    SHIELD_REMAP_OFF  = 2,  // disable remap
} shield_remap_mode_t;

static shield_remap_mode_t g_shield_remap_mode = SHIELD_REMAP_AUTO;

static void sighandler(int sig) {
    (void)sig;
    running = 0;
}

// ---------------------------------------------------------------
// Gamepad + keyboard state
// ---------------------------------------------------------------
typedef struct {
    uint32_t buttons;
    uint32_t raw_buttons;   // un-remapped (standard mapping) for OSD FSM
    int      present;
    int      hat_seen;
    int      shield_profile;
    uint8_t  analog_x;      // 0-255, 128 = stick centered
    uint8_t  analog_y;      // 0-255, 128 = stick centered
} gamepad_state_t;

// Per-gamepad_state_t default constructor — used on (re)connect to reset
// analog axes to the centered position, which is what the CoCo2 DAC
// comparator expects when no stick input is present.
static void gamepad_state_reset_analog(gamepad_state_t *s)
{
    s->analog_x = 128;
    s->analog_y = 128;
}

static gamepad_state_t joy[2] = {
    { .analog_x = 128, .analog_y = 128 },
    { .analog_x = 128, .analog_y = 128 },
};
static uint32_t kb_keys[4] = {0};
static int kb_present = 0;

// Keyboard OSD-navigation bitmap: mirrors the same KEY_UP→JOY_UP mapping
// that ao486_keyboard.c uses, so keyboard OSD nav works on all cores (not
// just ao486). F12 = OSD toggle via JOY_OSD bit 16.
static uint32_t kb_osd_buttons = 0;
static int kb_osd_dirty = 0;

// Dirty flags: set whenever a state mutator changes the cached state; cleared
// after a snapshot is sent for that source. Guarantees we always send fresh
// state on SYN_REPORT boundaries without sending redundant messages.
static int joy_dirty[2] = {0, 0};
// Separate dirty flag for the analog-stick snapshot so analog updates don't
// force a redundant button-snapshot resend and vice versa.
static int joy_analog_dirty[2] = {0, 0};

static int is_nvidia_shield(const char *name)
{
    return name && strstr(name, "NVIDIA") != NULL;
}

static int should_apply_shield_remap(int player)
{
    if (g_shield_remap_mode == SHIELD_REMAP_ON)
        return 1;
    if (g_shield_remap_mode == SHIELD_REMAP_OFF)
        return 0;
    return (player >= 0 && player <= 1) ? joy[player].shield_profile : 0;
}

static int map_btn_to_joy_bit(int player, int code)
{
    if (should_apply_shield_remap(player)) {
        // A/B swap mode:
        //   Physical A (SOUTH) -> NES B
        //   Physical B (EAST)  -> NES A
        if (code == BTN_SOUTH) return 7; // JOY_B
        if (code == BTN_EAST)  return 9; // JOY_A
    }
    return evdev_btn_to_joy_bit(code);
}

// ---------------------------------------------------------------
// Event processing (mutates joy[]/kb_keys[], unchanged from the
// pre-refactor version except for setting the dirty flag)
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
                // SOCD cleanup: pressing a direction clears its opposite
                switch (bit) {
                    case 0: joy[player].buttons &= ~JOY_LEFT;  break; // R clears L
                    case 1: joy[player].buttons &= ~JOY_RIGHT; break; // L clears R
                    case 2: joy[player].buttons &= ~JOY_UP;    break; // D clears U
                    case 3: joy[player].buttons &= ~JOY_DOWN;  break; // U clears D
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
                // Compute the scaled 0-255 analog value for the CoCo2 DAC
                // comparator (CoCo2_JOY_ANALOG reg @ bridge offset 0x028).
                // This happens even when hat_seen is set, so games that
                // want analog input (Downland) get fresh values regardless
                // of whether a HAT is providing the D-pad view.
                {
                    uint8_t new_x;
                    if (ev->value >= -128 && ev->value <= 127) {
                        new_x = (uint8_t)(ev->value + 128); // 8-bit signed -> 0..255
                    } else {
                        // 16-bit signed -> 0..255, clamp at edges
                        int v = ev->value;
                        if (v < -32768) v = -32768;
                        if (v >  32767) v =  32767;
                        new_x = (uint8_t)(((v + 32768) >> 8) & 0xFF);
                    }
                    if (new_x != joy[player].analog_x) {
                        joy[player].analog_x = new_x;
                        joy_analog_dirty[player] = 1;
                    }
                }
                // D-pad view — skip when HAT D-pad is available to prevent
                // event-queue flooding from stick drift (SYN_DROPPED).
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
                {
                    uint8_t new_y;
                    if (ev->value >= -128 && ev->value <= 127) {
                        new_y = (uint8_t)(ev->value + 128);
                    } else {
                        int v = ev->value;
                        if (v < -32768) v = -32768;
                        if (v >  32767) v =  32767;
                        new_y = (uint8_t)(((v + 32768) >> 8) & 0xFF);
                    }
                    if (new_y != joy[player].analog_y) {
                        joy[player].analog_y = new_y;
                        joy_analog_dirty[player] = 1;
                    }
                }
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
        joy[player].raw_buttons != prev_raw) {
        joy_dirty[player] = 1;
    }
}

static void process_keyboard_event(struct input_event *ev)
{
    if (ev->type != EV_KEY) return;

    // Track the full keyboard bitmap (for future use / diagnostics)
    int bit = evdev_key_to_kb_bit(ev->code);
    if (bit >= 0) {
        if (ev->value)  // 1=press, 2=repeat
            kb_set_bit(kb_keys, bit);
        else
            kb_clear_bit(kb_keys, bit);
    }

    // Map OSD-relevant keys to joypad bits so the FPGA's osd_menu_fsm
    // can consume them via INPUT_P1_RAW — same mapping as ao486_keyboard.c.
    // This makes keyboard OSD navigation work on ALL cores, not just ao486.
    uint32_t prev = kb_osd_buttons;
    int joy_bit = -1;
    switch (ev->code) {
    case KEY_UP:    joy_bit = 3;  break;  // JOY_UP
    case KEY_DOWN:  joy_bit = 2;  break;  // JOY_DOWN
    case KEY_LEFT:  joy_bit = 1;  break;  // JOY_LEFT
    case KEY_RIGHT: joy_bit = 0;  break;  // JOY_RIGHT
    case KEY_ENTER: joy_bit = 9;  break;  // JOY_A
    case KEY_ESC:   joy_bit = 7;  break;  // JOY_B
    case KEY_F12:   joy_bit = 16; break;  // JOY_OSD (OSD toggle)
    }
    if (joy_bit >= 0) {
        if (ev->value)  // 1=press, 2=repeat (repeat keeps it held)
            kb_osd_buttons |= (1u << joy_bit);
        else
            kb_osd_buttons &= ~(1u << joy_bit);
    }
    if (kb_osd_buttons != prev)
        kb_osd_dirty = 1;
}

// ---------------------------------------------------------------
// Socket client — connect to retrodesd and send snapshots
// ---------------------------------------------------------------
static int g_sock_fd = -1;
static uint64_t g_seq = 0;
static struct timespec g_start_time;

static uint32_t uptime_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint32_t)((now.tv_sec - g_start_time.tv_sec) * 1000 +
                      (now.tv_nsec - g_start_time.tv_nsec) / 1000000);
}

static int try_connect(int verbose)
{
    if (g_sock_fd >= 0) return 0;

    int fd = socket(AF_UNIX, SOCK_SEQPACKET, 0);
    if (fd < 0) {
        if (verbose) perror("socket");
        return -1;
    }

    struct sockaddr_un addr = {0};
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", OSD_INPUT_SOCK_PATH);

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        if (verbose)
            fprintf(stderr, "input_daemon: connect %s: %s\n",
                    OSD_INPUT_SOCK_PATH, strerror(errno));
        close(fd);
        return -1;
    }

    g_sock_fd = fd;

    // Send HELLO immediately.
    osd_input_msg_hello_t hello;
    memset(&hello, 0, sizeof(hello));
    osd_input_proto_fill_hdr(&hello.hdr, OSD_INPUT_MSG_HELLO, ++g_seq);
    snprintf(hello.client_name, sizeof(hello.client_name), "input_daemon");
    hello.pid = (uint32_t)getpid();
    if (send(g_sock_fd, &hello, sizeof(hello), MSG_NOSIGNAL) != (ssize_t)sizeof(hello)) {
        if (verbose)
            fprintf(stderr, "input_daemon: failed to send HELLO\n");
        close(g_sock_fd);
        g_sock_fd = -1;
        return -1;
    }

    if (verbose)
        printf("input_daemon: connected to retrodesd at %s\n", OSD_INPUT_SOCK_PATH);

    // Re-send all current state after a connect/reconnect so retrodesd's
    // per-source state matches ours immediately. Mark all sources dirty
    // (buttons AND analog) so a cold retrodesd sees a centered-stick
    // initial position.
    joy_dirty[0]        = 1;
    joy_dirty[1]        = 1;
    joy_analog_dirty[0] = 1;
    joy_analog_dirty[1] = 1;
    kb_osd_dirty        = 1;

    return 0;
}

static void drop_connection(int verbose)
{
    if (g_sock_fd >= 0) {
        close(g_sock_fd);
        g_sock_fd = -1;
        if (verbose)
            fprintf(stderr, "input_daemon: connection dropped\n");
    }
}

static void send_snapshot_for_player(int player, int verbose)
{
    if (g_sock_fd < 0) return;
    if (player < 0 || player > 1) return;

    osd_input_msg_snapshot_t snap;
    memset(&snap, 0, sizeof(snap));
    osd_input_proto_fill_hdr(&snap.hdr, OSD_INPUT_MSG_SNAPSHOT, ++g_seq);
    snap.src = (player == 0) ? OSD_INPUT_SRC_REMOTE_P1_GP
                              : OSD_INPUT_SRC_REMOTE_P2_GP;
    snap.flags            = joy[player].present ? 1 : 0;
    snap.buttons_remapped = joy[player].buttons;
    snap.buttons_raw      = joy[player].raw_buttons;

    ssize_t n = send(g_sock_fd, &snap, sizeof(snap), MSG_NOSIGNAL);
    if (n != (ssize_t)sizeof(snap)) {
        if (verbose)
            fprintf(stderr, "input_daemon: send(snapshot p%d) failed: %s\n",
                    player, strerror(errno));
        drop_connection(verbose);
    } else {
        joy_dirty[player] = 0;
    }
}

static void send_analog_for_player(int player, int verbose)
{
    if (g_sock_fd < 0) return;
    if (player < 0 || player > 1) return;

    osd_input_msg_analog_t msg;
    memset(&msg, 0, sizeof(msg));
    osd_input_proto_fill_hdr(&msg.hdr, OSD_INPUT_MSG_ANALOG, ++g_seq);
    msg.src      = (player == 0) ? OSD_INPUT_SRC_REMOTE_P1_GP
                                 : OSD_INPUT_SRC_REMOTE_P2_GP;
    msg.flags    = joy[player].present ? 1 : 0;
    msg.analog_x = joy[player].analog_x;
    msg.analog_y = joy[player].analog_y;

    ssize_t n = send(g_sock_fd, &msg, sizeof(msg), MSG_NOSIGNAL);
    if (n != (ssize_t)sizeof(msg)) {
        if (verbose)
            fprintf(stderr, "input_daemon: send(analog p%d) failed: %s\n",
                    player, strerror(errno));
        drop_connection(verbose);
    } else {
        joy_analog_dirty[player] = 0;
    }
}

static void send_heartbeat(int verbose)
{
    if (g_sock_fd < 0) return;
    osd_input_msg_heartbeat_t hb;
    memset(&hb, 0, sizeof(hb));
    osd_input_proto_fill_hdr(&hb.hdr, OSD_INPUT_MSG_HEARTBEAT, ++g_seq);
    hb.uptime_ms = uptime_ms();
    if (send(g_sock_fd, &hb, sizeof(hb), MSG_NOSIGNAL) != (ssize_t)sizeof(hb)) {
        if (verbose)
            fprintf(stderr, "input_daemon: send(heartbeat) failed: %s\n",
                    strerror(errno));
        drop_connection(verbose);
    }
}

static void send_keyboard_osd_snapshot(int verbose)
{
    if (g_sock_fd < 0) return;

    osd_input_msg_snapshot_t snap;
    memset(&snap, 0, sizeof(snap));
    osd_input_proto_fill_hdr(&snap.hdr, OSD_INPUT_MSG_SNAPSHOT, ++g_seq);
    snap.src              = OSD_INPUT_SRC_REMOTE_KBD;
    snap.flags            = kb_present ? 1 : 0;
    snap.buttons_remapped = kb_osd_buttons;  // keyboard has no remap
    snap.buttons_raw      = kb_osd_buttons;

    ssize_t n = send(g_sock_fd, &snap, sizeof(snap), MSG_NOSIGNAL);
    if (n != (ssize_t)sizeof(snap)) {
        if (verbose)
            fprintf(stderr, "input_daemon: send(kb_osd) failed: %s\n",
                    strerror(errno));
        drop_connection(verbose);
    } else {
        kb_osd_dirty = 0;
    }
}

static void flush_dirty_snapshots(int verbose)
{
    for (int p = 0; p < 2; p++) {
        if (joy_dirty[p])
            send_snapshot_for_player(p, verbose);
        if (joy_analog_dirty[p])
            send_analog_for_player(p, verbose);
    }
    if (kb_osd_dirty)
        send_keyboard_osd_snapshot(verbose);
}

// ---------------------------------------------------------------
// Hot-plug device rescan (unchanged from pre-refactor except
// update_bridge_joypad() replaced by joy_dirty flag)
// ---------------------------------------------------------------

static int64_t timespec_diff_ms(struct timespec *a, struct timespec *b) {
    return (a->tv_sec - b->tv_sec) * 1000 +
           (a->tv_nsec - b->tv_nsec) / 1000000;
}

static int rescan_devices(input_dev_t devs[], int *ndevs, struct pollfd pfds[],
                          int verbose)
{
    // Snapshot pre-rescan state so we can (a) restore button state for
    // gamepads that are still present but had no live events to re-read,
    // and (b) propagate disconnects for players that vanished. See the
    // disconnect-dirty block at the end of this function.
    int      was_present[2]    = { joy[0].present,     joy[1].present };
    uint32_t saved_buttons[2]  = { joy[0].buttons,     joy[1].buttons };
    uint32_t saved_raw[2]      = { joy[0].raw_buttons, joy[1].raw_buttons };

    for (int i = 0; i < *ndevs; i++)
        close(devs[i].fd);

    memset(&joy[0], 0, sizeof(joy[0]));
    memset(&joy[1], 0, sizeof(joy[1]));
    memset(kb_keys, 0, sizeof(kb_keys));
    kb_present = 0;

    *ndevs = discover_devices(devs, MAX_DEVICES);

    static const int btn_codes[] = {
        BTN_SOUTH, BTN_EAST, BTN_NORTH, BTN_WEST,
        BTN_C, BTN_START, BTN_SELECT, KEY_BACK, KEY_SEARCH, BTN_MODE,
        BTN_TL, BTN_TR, BTN_TL2, BTN_TR2,
        BTN_THUMBL, BTN_THUMBR,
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

            int got_keys = 0;
            unsigned long key_bits[(KEY_MAX + 8) / (sizeof(unsigned long) * 8) + 1];
            memset(key_bits, 0, sizeof(key_bits));
            if (ioctl(devs[i].fd, EVIOCGKEY(sizeof(key_bits)), key_bits) == 0) {
                struct input_event synth;
                memset(&synth, 0, sizeof(synth));
                synth.type = EV_KEY;
                synth.value = 1;
                for (int b = 0; b < btn_codes_n; b++) {
                    int code = btn_codes[b];
                    if (key_bits[code / (sizeof(unsigned long) * 8)] &
                        (1UL << (code % (sizeof(unsigned long) * 8)))) {
                        synth.code = code;
                        process_gamepad_event(p, &synth);
                        got_keys = 1;
                    }
                }
            }

            if (!got_keys && saved_buttons[p]) {
                joy[p].buttons = saved_buttons[p];
                joy[p].raw_buttons = saved_raw[p];
            }

            struct input_absinfo abs_info;
            // If device supports HAT axes at all, use D-pad for directions
            // (not analog sticks). Prevents stick drift from registering as input.
            if (ioctl(devs[i].fd, EVIOCGABS(ABS_HAT0X), &abs_info) == 0)
                joy[p].hat_seen = 1;
            if (ioctl(devs[i].fd, EVIOCGABS(ABS_HAT0Y), &abs_info) == 0)
                joy[p].hat_seen = 1;

            struct input_event synth;
            memset(&synth, 0, sizeof(synth));
            synth.type = EV_ABS;

            if (ioctl(devs[i].fd, EVIOCGABS(ABS_X), &abs_info) == 0) {
                synth.code = ABS_X;
                synth.value = abs_info.value;
                process_gamepad_event(p, &synth);
            }
            if (ioctl(devs[i].fd, EVIOCGABS(ABS_Y), &abs_info) == 0) {
                synth.code = ABS_Y;
                synth.value = abs_info.value;
                process_gamepad_event(p, &synth);
            }
            if (joy[p].hat_seen) {
                if (ioctl(devs[i].fd, EVIOCGABS(ABS_HAT0X), &abs_info) == 0) {
                    synth.code = ABS_HAT0X;
                    synth.value = abs_info.value;
                    process_gamepad_event(p, &synth);
                }
                if (ioctl(devs[i].fd, EVIOCGABS(ABS_HAT0Y), &abs_info) == 0) {
                    synth.code = ABS_HAT0Y;
                    synth.value = abs_info.value;
                    process_gamepad_event(p, &synth);
                }
            }

            // Always mark dirty after rescan so the first snapshot after
            // hot-plug (or daemon restart) matches hardware state.
            joy_dirty[p]        = 1;
            joy_analog_dirty[p] = 1;
            // Reset analog axes to centered on hot-plug; fresh stick reads
            // will update them.
            gamepad_state_reset_analog(&joy[p]);
        } else {
            kb_present = 1;
        }

        if (verbose)
            printf("[HOTPLUG] %s: %s (%s)\n",
                   devs[i].type == DEV_GAMEPAD ? "PAD" : "KB ",
                   devs[i].name, devs[i].path);
    }

    // Propagate disconnects: for any player that was present before the
    // rescan but is NOT present after, mark their slot dirty so the next
    // snapshot flush pushes present=0/buttons=0 to retrodesd. Without
    // this, retrodesd would keep the player's stale remote state held
    // until an explicit socket EOF or daemon shutdown.
    for (int p = 0; p < 2; p++) {
        if (was_present[p] && !joy[p].present) {
            if (verbose)
                printf("[HOTPLUG] P%d gamepad disconnected — flushing disconnect snapshot\n",
                       p + 1);
            // joy[p] is already zeroed by the memset at the top, so the
            // outgoing snapshot will carry flags=0 (not-present) and
            // buttons=0. Just mark dirty so the flush happens. Also
            // re-center analog axes so retrodesd doesn't carry a stale
            // deflection value for a disconnected pad.
            (void)saved_buttons[p];
            (void)saved_raw[p];
            gamepad_state_reset_analog(&joy[p]);
            joy_dirty[p]        = 1;
            joy_analog_dirty[p] = 1;
        }
    }

    return *ndevs;
}

// ---------------------------------------------------------------
// Main
// ---------------------------------------------------------------

int main(int argc, char *argv[])
{
    int verbose = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-v") == 0)
            verbose = 1;
        else if (strcmp(argv[i], "--shield-remap=auto") == 0)
            g_shield_remap_mode = SHIELD_REMAP_AUTO;
        else if (strcmp(argv[i], "--shield-remap=on") == 0)
            g_shield_remap_mode = SHIELD_REMAP_ON;
        else if (strcmp(argv[i], "--shield-remap=off") == 0)
            g_shield_remap_mode = SHIELD_REMAP_OFF;
        else {
            fprintf(stderr, "Unknown option: %s\n", argv[i]);
            fprintf(stderr, "Usage: %s [-v] [--shield-remap=auto|on|off]\n", argv[0]);
            return 2;
        }
    }

    clock_gettime(CLOCK_MONOTONIC, &g_start_time);

    input_dev_t devs[MAX_DEVICES];
    struct pollfd pfds[MAX_DEVICES];
    int ndevs = 0;
    rescan_devices(devs, &ndevs, pfds, verbose);

    if (ndevs == 0)
        printf("No input devices found. Waiting for hot-plug...\n");
    else
        printf("Monitoring %d device(s).\n", ndevs);

    signal(SIGINT, sighandler);
    signal(SIGTERM, sighandler);
    // SIGPIPE ignored — we use MSG_NOSIGNAL on every send() but belt-and-braces.
    signal(SIGPIPE, SIG_IGN);

    printf("RetroDE input daemon running (socket client → %s).\n",
           OSD_INPUT_SOCK_PATH);
    if (g_shield_remap_mode == SHIELD_REMAP_AUTO)
        printf("Shield face remap: AUTO (NVIDIA controllers only)\n");
    else if (g_shield_remap_mode == SHIELD_REMAP_ON)
        printf("Shield face remap: ON (forced for all controllers)\n");
    else
        printf("Shield face remap: OFF\n");

    // Initial connect attempt — non-fatal if it fails (retrodesd may not
    // be up yet). We retry in the main loop.
    try_connect(verbose);

    struct timespec last_rescan, last_resync, last_heartbeat, last_connect_try;
    clock_gettime(CLOCK_MONOTONIC, &last_rescan);
    last_resync      = last_rescan;
    last_heartbeat   = last_rescan;
    last_connect_try = last_rescan;

    while (running) {
        int ret = poll(pfds, ndevs, 16);

        if (ret > 0) {
            for (int i = 0; i < ndevs; i++) {
                if (!(pfds[i].revents & POLLIN)) continue;

                struct input_event ev;
                ssize_t rd;
                while ((rd = read(devs[i].fd, &ev, sizeof(ev))) == (ssize_t)sizeof(ev)) {
                    // SYN_DROPPED: kernel evdev queue overflowed, state is
                    // unreliable. Force a full device rescan to re-sync.
                    if (ev.type == EV_SYN && ev.code == SYN_DROPPED) {
                        if (verbose)
                            printf("[INPUT] SYN_DROPPED on %s — forcing resync\n",
                                   devs[i].path);
                        // Force immediate resync (re-read state via ioctls),
                        // NOT a full rescan (close/reopen) which clears all
                        // buttons to 0 and causes dropped inputs.
                        last_resync.tv_sec = 0;
                        break;
                    }
                    // Flush any dirty state at each SYN_REPORT boundary so
                    // intermediate states (press before release) are visible
                    if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
                        flush_dirty_snapshots(verbose);
                        continue;
                    }

                    if (devs[i].type == DEV_GAMEPAD)
                        process_gamepad_event(devs[i].player, &ev);
                    else
                        process_keyboard_event(&ev);

                    if (verbose && ev.type != EV_SYN) {
                        printf("[%s P%d] type=%d code=%d val=%d\n",
                               devs[i].type == DEV_GAMEPAD ? "PAD" : "KB ",
                               devs[i].player + 1,
                               ev.type, ev.code, ev.value);
                    }
                }

                if (rd == 0 || (rd < 0 && errno != EAGAIN)) {
                    if (verbose)
                        printf("[HOTPLUG] Device %s disconnected\n", devs[i].path);
                    last_rescan.tv_sec = 0;
                }
            }
        }

        // Belt-and-braces flush in case any dirty state escaped the
        // SYN_REPORT path (e.g. after rescan, resync, or initial connect).
        flush_dirty_snapshots(verbose);

        // Reconnect attempts — exponential-ish with a 500ms floor.
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (g_sock_fd < 0 && timespec_diff_ms(&now, &last_connect_try) >= 500) {
            last_connect_try = now;
            try_connect(verbose);
        }

        // Heartbeat @ ~2 Hz. Helps retrodesd detect a silently wedged
        // daemon (no events, no EOF) via missing heartbeats.
        if (g_sock_fd >= 0 && timespec_diff_ms(&now, &last_heartbeat) >= 500) {
            last_heartbeat = now;
            send_heartbeat(verbose);
        }

        // Hot-plug rescan
        int rescan_ms = (last_rescan.tv_sec == 0) ? 0 : 10000;
        if (timespec_diff_ms(&now, &last_rescan) >= rescan_ms) {
            last_rescan = now;
            int old_ndevs = ndevs;
            rescan_devices(devs, &ndevs, pfds, verbose);
            if (ndevs != old_ndevs && verbose)
                printf("[HOTPLUG] Device count: %d -> %d\n", old_ndevs, ndevs);
        }

        // Periodic state resync: re-read full hardware state via ioctl
        // every 200ms to heal silently missed release events (wireless jitter).
        // Direction-only: do not clobber face buttons (can truncate BT-held jumps).
        // Uses process_gamepad_event() for SOCD cleanup and normalization.
        if (timespec_diff_ms(&now, &last_resync) >= 200) {
            last_resync = now;
            static const int dpad_codes[] = {
                BTN_DPAD_UP, BTN_DPAD_DOWN, BTN_DPAD_LEFT, BTN_DPAD_RIGHT,
            };
            static const int dpad_codes_n = sizeof(dpad_codes) / sizeof(dpad_codes[0]);

            for (int i = 0; i < ndevs; i++) {
                if (devs[i].type != DEV_GAMEPAD) continue;
                int p = devs[i].player;

                // Keep action buttons; only repair directional state.
                joy[p].buttons &= ~(JOY_RIGHT | JOY_LEFT | JOY_DOWN | JOY_UP);
                joy[p].raw_buttons &= ~(JOY_RIGHT | JOY_LEFT | JOY_DOWN | JOY_UP);

                // Re-read key state (for D-pad fallback when no HAT exists)
                unsigned long key_bits[(KEY_MAX + 8) / (sizeof(unsigned long) * 8) + 1];
                memset(key_bits, 0, sizeof(key_bits));
                int have_keys = (ioctl(devs[i].fd, EVIOCGKEY(sizeof(key_bits)), key_bits) == 0);

                // Re-read axes (HAT + stick) through same normalization path
                struct input_absinfo abs_info;
                struct input_event synth;
                memset(&synth, 0, sizeof(synth));
                synth.type = EV_ABS;

                int has_hat_x = 0, has_hat_y = 0;
                int hat_x = 0, hat_y = 0;

                if (ioctl(devs[i].fd, EVIOCGABS(ABS_HAT0X), &abs_info) == 0) {
                    has_hat_x = 1;
                    hat_x = abs_info.value;
                }
                if (ioctl(devs[i].fd, EVIOCGABS(ABS_HAT0Y), &abs_info) == 0) {
                    has_hat_y = 1;
                    hat_y = abs_info.value;
                }
                joy[p].hat_seen = has_hat_x || has_hat_y;

                if (joy[p].hat_seen) {
                    if (has_hat_x) {
                        synth.code = ABS_HAT0X;
                        synth.value = hat_x;
                        process_gamepad_event(p, &synth);
                    }
                    if (has_hat_y) {
                        synth.code = ABS_HAT0Y;
                        synth.value = hat_y;
                        process_gamepad_event(p, &synth);
                    }
                } else {
                    if (have_keys) {
                        struct input_event key_ev;
                        memset(&key_ev, 0, sizeof(key_ev));
                        key_ev.type = EV_KEY;
                        key_ev.value = 1;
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
                        synth.code = ABS_X;
                        synth.value = abs_info.value;
                        process_gamepad_event(p, &synth);
                    }
                    if (ioctl(devs[i].fd, EVIOCGABS(ABS_Y), &abs_info) == 0) {
                        synth.code = ABS_Y;
                        synth.value = abs_info.value;
                        process_gamepad_event(p, &synth);
                    }
                }
            }
            // Push resynced state to retrodesd immediately.
            flush_dirty_snapshots(verbose);
        }
    }

    // Cleanup
    printf("\nShutting down...\n");

    if (g_sock_fd >= 0) {
        // Send GOODBYE + mark all sources disconnected so retrodesd
        // clears any residual held bits.
        joy[0].present = 0;
        joy[1].present = 0;
        joy[0].buttons = joy[0].raw_buttons = 0;
        joy[1].buttons = joy[1].raw_buttons = 0;
        gamepad_state_reset_analog(&joy[0]);
        gamepad_state_reset_analog(&joy[1]);
        kb_osd_buttons = 0;
        kb_present = 0;
        joy_dirty[0]        = 1;
        joy_dirty[1]        = 1;
        joy_analog_dirty[0] = 1;
        joy_analog_dirty[1] = 1;
        kb_osd_dirty        = 1;
        flush_dirty_snapshots(0);

        osd_input_msg_goodbye_t bye;
        memset(&bye, 0, sizeof(bye));
        osd_input_proto_fill_hdr(&bye.hdr, OSD_INPUT_MSG_GOODBYE, ++g_seq);
        (void)send(g_sock_fd, &bye, sizeof(bye), MSG_NOSIGNAL);
        close(g_sock_fd);
        g_sock_fd = -1;
    }

    for (int i = 0; i < ndevs; i++)
        close(devs[i].fd);

    printf("RetroDE input daemon stopped.\n");
    return 0;
}
