// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
// ============================================================================
// input_test — USB Input Test for RetroDE Phase 5
// ============================================================================
// Reads USB gamepad and keyboard input via Linux evdev, writes standardized
// state to OCM shared memory, and optionally displays live input on OSD.
//
// Compile:  gcc -O2 -o input_test input_test.c        (native on HPS)
//      or:  aarch64-linux-gnu-gcc -O2 -static -o input_test software/input_test.c
//
// Usage:    sudo ./input_test [options]
//   --scan    Scan for input devices and exit
//   --raw     Print raw evdev events
//   --osd     Display live input state on OSD (default)
//   --no-osd  OCM write only, no OSD display
// ============================================================================

#include "input_common.h"
#include <signal.h>
#include <time.h>

static volatile int running = 1;

static void sighandler(int sig) {
    (void)sig;
    running = 0;
}

// ---------------------------------------------------------------
// Gamepad state
// ---------------------------------------------------------------
typedef struct {
    uint32_t buttons;
    int8_t   ax, ay;
    int      present;
} gamepad_state_t;

static gamepad_state_t joy[2] = {0};
static uint32_t kb_keys[4] = {0};
static int kb_present = 0;
static uint8_t seq_num = 0;

// ---------------------------------------------------------------
// Event processing
// ---------------------------------------------------------------

static void process_gamepad_event(int player, struct input_event *ev)
{
    if (player < 0 || player > 1) return;

    if (ev->type == EV_KEY) {
        int bit = evdev_btn_to_joy_bit(ev->code);
        if (bit >= 0) {
            if (ev->value)
                joy[player].buttons |= (1u << bit);
            else
                joy[player].buttons &= ~(1u << bit);
        }
    } else if (ev->type == EV_ABS) {
        switch (ev->code) {
            case ABS_HAT0X:
                joy[player].buttons &= ~(JOY_RIGHT | JOY_LEFT);
                if (ev->value > 0)  joy[player].buttons |= JOY_RIGHT;
                if (ev->value < 0)  joy[player].buttons |= JOY_LEFT;
                break;
            case ABS_HAT0Y:
                joy[player].buttons &= ~(JOY_DOWN | JOY_UP);
                if (ev->value > 0)  joy[player].buttons |= JOY_DOWN;
                if (ev->value < 0)  joy[player].buttons |= JOY_UP;
                break;
            case ABS_X:
                // D-pad: some gamepads send D-pad as ABS_X/Y (±127)
                joy[player].buttons &= ~(JOY_RIGHT | JOY_LEFT);
                if (ev->value > 64)   joy[player].buttons |= JOY_RIGHT;
                if (ev->value < -64)  joy[player].buttons |= JOY_LEFT;
                // Also store as analog value
                if (ev->value >= -128 && ev->value <= 127)
                    joy[player].ax = (int8_t)(ev->value);
                else
                    joy[player].ax = (int8_t)(ev->value * 127 / 32767);
                break;
            case ABS_Y:
                joy[player].buttons &= ~(JOY_DOWN | JOY_UP);
                if (ev->value > 64)   joy[player].buttons |= JOY_DOWN;
                if (ev->value < -64)  joy[player].buttons |= JOY_UP;
                if (ev->value >= -128 && ev->value <= 127)
                    joy[player].ay = (int8_t)(ev->value);
                else
                    joy[player].ay = (int8_t)(ev->value * 127 / 32767);
                break;
        }
    }
}

static void process_keyboard_event(struct input_event *ev)
{
    if (ev->type == EV_KEY) {
        int bit = evdev_key_to_kb_bit(ev->code);
        if (bit >= 0) {
            if (ev->value)  // 1=press, 2=repeat
                kb_set_bit(kb_keys, bit);
            else
                kb_clear_bit(kb_keys, bit);
        }
    }
}

// ---------------------------------------------------------------
// OCM write
// ---------------------------------------------------------------

static void update_ocm_input(void *map)
{
    volatile input_block_t *inp = (volatile input_block_t *)
        ((uint8_t *)map + INPUT_OFF);

    // Seqlock protocol: odd seq = write in progress, even = committed.
    // FPGA skips reads when seq is odd, and verifies seq unchanged after.
    seq_num += 2;

    // 1. Begin: mark write-in-progress (odd)
    inp->seq_num = (uint8_t)(seq_num - 1);
    DMB_OSHST();

    // 2. Write all data fields
    inp->joy0_buttons = joy[0].buttons;
    inp->joy1_buttons = joy[1].buttons;
    inp->joy0_ax = joy[0].ax;
    inp->joy0_ay = joy[0].ay;
    inp->joy1_ax = joy[1].ax;
    inp->joy1_ay = joy[1].ay;

    uint8_t flags = 0;
    if (joy[0].present) flags |= 0x01;
    if (joy[1].present) flags |= 0x02;
    if (kb_present)     flags |= 0x04;
    inp->input_flags = flags;
    inp->reserved = 0;

    inp->key_state[0] = kb_keys[0];
    inp->key_state[1] = kb_keys[1];
    inp->key_state[2] = kb_keys[2];
    inp->key_state[3] = kb_keys[3];

    // 3. End: mark write-complete (even)
    DMB_OSHST();
    inp->seq_num = (uint8_t)seq_num;
}

// ---------------------------------------------------------------
// OSD display of input state
// ---------------------------------------------------------------

static void draw_button(int row, int col, const char *label, int pressed)
{
    uint8_t fg = pressed ? WHITE : DGRAY;
    uint8_t bg = pressed ? CYAN  : BLUE;
    osd_puts(row, col, label, fg, bg, 0);
}

static void draw_input_osd(void *map)
{
    int cols = 36, rows = 14;
    int x = (SCREEN_W - cols * 8) / 2;
    int y = (SCREEN_H - rows * 8) / 2;

    osd_setup(map, cols, rows, x, y, 1);
    osd_clear(LGRAY, BLUE, 0);
    osd_box(0, 0, rows - 1, cols - 1, LCYAN, BLUE);

    // Title
    osd_puts(1, 2, "RetroDE Input Test", WHITE, BLUE, 0);
    for (int c = 1; c < cols - 1; c++)
        osd_putchar(2, c, BOX_H, LCYAN, BLUE, 0);

    // Player 1 gamepad
    osd_puts(3, 2, "P1:", LGRAY, BLUE, 0);
    if (!joy[0].present) {
        osd_puts(3, 6, "(not connected)", DGRAY, BLUE, 0);
    } else {
        // D-pad
        draw_button(3, 6, "U", joy[0].buttons & JOY_UP);
        draw_button(3, 8, "D", joy[0].buttons & JOY_DOWN);
        draw_button(3, 10, "L", joy[0].buttons & JOY_LEFT);
        draw_button(3, 12, "R", joy[0].buttons & JOY_RIGHT);

        // Face buttons
        draw_button(3, 15, "A", joy[0].buttons & JOY_A);
        draw_button(3, 17, "B", joy[0].buttons & JOY_B);
        draw_button(3, 19, "X", joy[0].buttons & JOY_X);
        draw_button(3, 21, "Y", joy[0].buttons & JOY_Y);

        // Shoulder + menu
        draw_button(4, 6, "L", joy[0].buttons & JOY_L);
        draw_button(4, 8, "R", joy[0].buttons & JOY_R);
        osd_putchar(4, 10, ' ', LGRAY, BLUE, 0);
        draw_button(4, 11, "St", joy[0].buttons & JOY_START);
        draw_button(4, 14, "Se", joy[0].buttons & JOY_SELECT);

        // Analog
        char abuf[20];
        snprintf(abuf, sizeof(abuf), "AX:%+4d AY:%+4d", joy[0].ax, joy[0].ay);
        osd_puts(5, 6, abuf, LGRAY, BLUE, 0);
    }

    // Player 2 gamepad
    osd_puts(7, 2, "P2:", LGRAY, BLUE, 0);
    if (!joy[1].present) {
        osd_puts(7, 6, "(not connected)", DGRAY, BLUE, 0);
    } else {
        draw_button(7, 6, "U", joy[1].buttons & JOY_UP);
        draw_button(7, 8, "D", joy[1].buttons & JOY_DOWN);
        draw_button(7, 10, "L", joy[1].buttons & JOY_LEFT);
        draw_button(7, 12, "R", joy[1].buttons & JOY_RIGHT);
        draw_button(7, 15, "A", joy[1].buttons & JOY_A);
        draw_button(7, 17, "B", joy[1].buttons & JOY_B);
        draw_button(7, 19, "X", joy[1].buttons & JOY_X);
        draw_button(7, 21, "Y", joy[1].buttons & JOY_Y);
    }

    // Keyboard
    for (int c = 1; c < cols - 1; c++)
        osd_putchar(9, c, BOX_H, LCYAN, BLUE, 0);
    osd_puts(10, 2, "KB:", LGRAY, BLUE, 0);
    if (!kb_present) {
        osd_puts(10, 6, "(not connected)", DGRAY, BLUE, 0);
    } else {
        // Arrow keys
        draw_button(10, 6, "^", kb_test_bit(kb_keys, KB_UP));
        draw_button(10, 8, "v", kb_test_bit(kb_keys, KB_DOWN));
        draw_button(10, 10, "<", kb_test_bit(kb_keys, KB_LEFT));
        draw_button(10, 12, ">", kb_test_bit(kb_keys, KB_RIGHT));

        // Common keys
        draw_button(10, 15, "Ent", kb_test_bit(kb_keys, KB_ENTER));
        draw_button(10, 19, "Esc", kb_test_bit(kb_keys, KB_ESC));
        draw_button(10, 23, "Spc", kb_test_bit(kb_keys, KB_SPACE));

        // Show last pressed letter keys
        char letters[16] = {0};
        int li = 0;
        for (int i = KB_A; i <= KB_Z && li < 14; i++) {
            if (kb_test_bit(kb_keys, i))
                letters[li++] = 'A' + (i - KB_A);
        }
        if (li > 0)
            osd_puts(11, 6, letters, YELLOW, BLUE, 0);
        else
            osd_puts(11, 6, "             ", DGRAY, BLUE, 0);
    }

    // Status line
    char sbuf[36];
    snprintf(sbuf, sizeof(sbuf), "Seq:%3d Flags:0x%02X",
             seq_num, (joy[0].present ? 1 : 0) |
                      (joy[1].present ? 2 : 0) |
                      (kb_present ? 4 : 0));
    osd_puts(rows - 2, 2, sbuf, DGRAY, BLUE, 0);
}

// ---------------------------------------------------------------
// Scan mode
// ---------------------------------------------------------------

static void cmd_scan(void)
{
    input_dev_t devs[MAX_DEVICES];
    int ndevs = discover_devices(devs, MAX_DEVICES);

    if (ndevs == 0) {
        printf("No input devices found.\n");
        printf("Make sure USB devices are connected and you have permissions.\n");
        return;
    }

    printf("Found %d input device(s):\n\n", ndevs);
    for (int i = 0; i < ndevs; i++) {
        printf("  [%d] %s\n", i, devs[i].path);
        printf("      Name: %s\n", devs[i].name);
        printf("      Type: %s", devs[i].type == DEV_GAMEPAD ? "Gamepad" : "Keyboard");
        if (devs[i].type == DEV_GAMEPAD)
            printf(" (Player %d)", devs[i].player + 1);
        printf("\n\n");
        close(devs[i].fd);
    }
}

// ---------------------------------------------------------------
// Raw mode
// ---------------------------------------------------------------

static void cmd_raw(void)
{
    input_dev_t devs[MAX_DEVICES];
    int ndevs = discover_devices(devs, MAX_DEVICES);

    if (ndevs == 0) {
        printf("No input devices found.\n");
        return;
    }

    printf("Raw event monitor (%d devices). Press Ctrl+C to exit.\n\n", ndevs);

    struct pollfd pfds[MAX_DEVICES];
    for (int i = 0; i < ndevs; i++) {
        pfds[i].fd = devs[i].fd;
        pfds[i].events = POLLIN;
    }

    signal(SIGINT, sighandler);

    while (running) {
        int ret = poll(pfds, ndevs, 100);
        if (ret <= 0) continue;

        for (int i = 0; i < ndevs; i++) {
            if (!(pfds[i].revents & POLLIN)) continue;

            struct input_event ev;
            while (read(devs[i].fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
                if (ev.type == EV_SYN) continue;  // skip sync events
                printf("[%s] type=%d code=%d value=%d",
                       devs[i].type == DEV_GAMEPAD ? "PAD" : "KB ",
                       ev.type, ev.code, ev.value);

                // Decode common types
                if (ev.type == EV_KEY) {
                    printf("  (KEY %s)", ev.value ? "PRESS" : "RELEASE");
                } else if (ev.type == EV_ABS) {
                    printf("  (ABS)");
                }
                printf("\n");
            }
        }
    }

    for (int i = 0; i < ndevs; i++)
        close(devs[i].fd);
    printf("\nDone.\n");
}

// ---------------------------------------------------------------
// Main event loop (OSD or no-OSD mode)
// ---------------------------------------------------------------

static void cmd_run(int show_osd)
{
    // Open /dev/mem for OCM access
    int mem_fd = open("/dev/mem", O_RDWR | O_SYNC);
    if (mem_fd < 0) {
        perror("open /dev/mem (try sudo)");
        return;
    }

    void *map = mmap(NULL, OCM_MAP_SIZE, PROT_READ | PROT_WRITE,
                     MAP_SHARED, mem_fd, HPS2FPGA_BASE);
    if (map == MAP_FAILED) {
        perror("mmap");
        close(mem_fd);
        return;
    }

    // Discover input devices
    input_dev_t devs[MAX_DEVICES];
    int ndevs = discover_devices(devs, MAX_DEVICES);

    if (ndevs == 0) {
        printf("No input devices found. Running anyway (OCM zeroed).\n");
    } else {
        printf("Monitoring %d device(s):\n", ndevs);
        for (int i = 0; i < ndevs; i++) {
            printf("  [%s] %s (%s)\n",
                   devs[i].type == DEV_GAMEPAD ? "PAD" : "KB ",
                   devs[i].name, devs[i].path);

            if (devs[i].type == DEV_GAMEPAD)
                joy[devs[i].player].present = 1;
            else
                kb_present = 1;
        }
    }

    // Setup poll
    struct pollfd pfds[MAX_DEVICES];
    for (int i = 0; i < ndevs; i++) {
        pfds[i].fd = devs[i].fd;
        pfds[i].events = POLLIN;
    }

    signal(SIGINT, sighandler);
    signal(SIGTERM, sighandler);

    printf("\nRunning%s. Press Ctrl+C to exit.\n",
           show_osd ? " (OSD enabled)" : " (no OSD)");
    printf("hps2fpga: 0x%08X, input block: 0x%08X + 0x%05X\n",
           HPS2FPGA_BASE, HPS2FPGA_BASE, INPUT_OFF);

    while (running) {
        // Poll input (16ms timeout ≈ 60fps)
        int ret = poll(pfds, ndevs, 16);

        if (ret > 0) {
            for (int i = 0; i < ndevs; i++) {
                if (!(pfds[i].revents & POLLIN)) continue;

                struct input_event ev;
                while (read(devs[i].fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
                    if (ev.type == EV_SYN) continue;

                    if (devs[i].type == DEV_GAMEPAD)
                        process_gamepad_event(devs[i].player, &ev);
                    else
                        process_keyboard_event(&ev);
                }
            }
        }

        // Write input state to OCM
        update_ocm_input(map);

        // Update OSD display
        if (show_osd)
            draw_input_osd(map);
    }

    // Cleanup
    printf("\nShutting down...\n");
    if (show_osd)
        osd_enable(map, 0);

    // Zero the input block
    memset((uint8_t *)map + INPUT_OFF, 0, sizeof(input_block_t));

    for (int i = 0; i < ndevs; i++)
        close(devs[i].fd);

    munmap(map, OCM_MAP_SIZE);
    close(mem_fd);
    printf("Done.\n");
}

// ---------------------------------------------------------------
// Main
// ---------------------------------------------------------------

int main(int argc, char *argv[])
{
    if (argc >= 2 && strcmp(argv[1], "--scan") == 0) {
        cmd_scan();
        return 0;
    }

    if (argc >= 2 && strcmp(argv[1], "--raw") == 0) {
        cmd_raw();
        return 0;
    }

    int show_osd = 1;
    if (argc >= 2 && strcmp(argv[1], "--no-osd") == 0)
        show_osd = 0;

    cmd_run(show_osd);
    return 0;
}
