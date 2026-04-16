// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
// ============================================================================
// input_common.h — Shared Definitions for RetroDE Input System
// ============================================================================
// OCM memory layout, button bitmap definitions, evdev mapping,
// OSD helper functions, and input state structures.
// ============================================================================

#ifndef INPUT_COMMON_H
#define INPUT_COMMON_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <stdint.h>
#include <linux/input.h>
#include <poll.h>
#include <dirent.h>
#include <errno.h>

// ---------------------------------------------------------------
// Memory barrier helper (ARM64 uses DMB; others use full compiler+CPU fence)
// ---------------------------------------------------------------
#ifdef __aarch64__
#define DMB_OSHST() __asm__ volatile("dmb oshst" ::: "memory")
#else
#define DMB_OSHST() __sync_synchronize()
#endif

// ---------------------------------------------------------------
// Bridge Memory Map (hps2fpga at 0x40000000)
// ---------------------------------------------------------------
#define HPS2FPGA_BASE    0x40000000
#define BRIDGE_MAP_SIZE  (256 * 1024)     // 256KB mapping window

// ABI v1.0 common registers
#define CORE_ID_OFF      0x000            // CORE_ID (read-only)
#define ABI_VERSION_OFF  0x004            // ABI_VERSION (read-only)
#define CORE_STATUS_OFF  0x008            // CORE_STATUS (read-only)
#define CORE_CAPS_OFF    0x00C            // CORE_CAPS (read-only)
#define CORE_CTRL_OFF    0x010            // CORE_CTRL (latched: reset, rom_loaded, pause)
#define CORE_PULSE_OFF   0x014            // CORE_PULSE (self-clearing pulses)

// Input registers (ABI v1.0)
#define JOY0_REG_OFF     0x040            // INPUT_P1: remapped buttons for core (32-bit write)
#define JOY1_REG_OFF     0x044            // INPUT_P2: player 2 (32-bit write)
#define JOY0_RAW_OFF     0x048            // INPUT_P1_RAW: un-remapped buttons for OSD (32-bit write)

// Video/HDMI status (ABI v1.0)
#define VIDEO_STATUS_OFF 0x060            // VIDEO_STATUS (read-only)
#define HDMI_DIAG_OFF    0x064            // HDMI_DIAG (read-only)

// Save RAM status (ABI v1.0)
#define SAVE_STATUS_OFF  0x080            // SAVE_STATUS: [0]=save_dirty
#define SAVE_SEQ_OFF     0x084            // SAVE_SEQ: write sequence counter (read-only)

// DS2 wired controller (platform shell — read-only)
#define DS2_STATUS_OFF   0x0F0            // DS2_STATUS: [0]=connected, [1]=error
#define DS2_BUTTONS_OFF  0x0F4            // DS2_BUTTONS: RetroDE joy bitmap (active-high)

// OSD registers (bridge address space)
#define OSD_CTRL_OFF     0x000100         // OSD_CTRL: [0]=enable, [2]=force_open, [3]=force_close, [4]=input_lock
                                         //           [5]=save_pause
#define OSD_STATUS_OFF   0x000104         // OSD_STATUS: [0]=active, [12:8]=cursor_row
#define OSD_TRIGGER_OFF  0x000108         // OSD_TRIGGER: W1C, [4]=action, [5]=back, [6]=scroll_down,
                                         //   [7]=scroll_up, [12:8]=action_row, [16]=osd_open
#define OSD_INPUT_OFF    0x00010C         // OSD_INPUT: debug override
#define OSD_CFG0_OFF     0x000110         // OSD_CFG0: [5:0]=cols, [12:8]=rows, [23:16]=x_chars, [31:24]=y_chars
#define OSD_CFG1_OFF     0x000114         // OSD_CFG1: [4:0]=first_row, [12:8]=last_row, [23:16]=highlight_attr, [31:24]=normal_attr
#define OSD_TILE_OFF     0x001000         // Tile RAM window (4KB, 2048 × 16-bit cells, 64-wide stride)

// Savestate registers (bridge address space, 0x200-0x214)
#define SS_CMD_OFF           0x000200     // SS_CMD: bit0=save, bit1=load (write-only, 1-cycle pulse)
#define SS_STATUS_OFF_SS     0x000204     // SS_STATUS: [0]=busy, [1]=done, [3]=mapper_has_ss,
                                         //   [4]=save_empty, [5]=save_full, [6]=load_empty, [7]=load_full,
                                         //   [15:8]=save_usedw, [23:16]=load_usedw
#define SS_DATA_LO_OFF       0x000208     // SS_DATA_LO: write=latch lower 32 for load push,
                                         //             read=pop save FIFO + return lower 32
#define SS_DATA_HI_OFF       0x00020C     // SS_DATA_HI: write=auto-push {hi,lo} to load FIFO,
                                         //             read=return upper 32 of last pop
#define SS_TOTAL_OFF         0x000210     // SS_TOTAL: read=165473 (64-bit words per savestate)

// Atari BRAM-path alias for the SS_TOTAL slot (same register, transport-specific name).
// For BRAM-transport cores the value is the savestate payload size in BYTES,
// not 64-bit words — software dispatches based on CORE_CAPS_SS_TRANSPORT_BRAM.
#define SS_PAYLOAD_LEN_OFF   SS_TOTAL_OFF

// Direct-BRAM window base for small-state cores (Atari2600 etc.)
// Range: 0x300..0xCFF = 2560 bytes = 640 × 32-bit words (little-endian)
#define SS_BRAM_OFF          0x000300

// CORE_CAPS bit for transport selection:
//   1 = direct-BRAM window (ss_save_direct / ss_load_direct)
//   0 = FIFO streaming path (ss_save_fifo / ss_load_fifo, legacy NES path)
#define CORE_CAPS_SS_TRANSPORT_BRAM (1u << 21)

// SS_STATUS bit definitions
#define SS_STATUS_BUSY       (1u << 0)
#define SS_STATUS_DONE       (1u << 1)
#define SS_STATUS_MAPPER_SS  (1u << 3)
#define SS_STATUS_SAVE_EMPTY (1u << 4)
#define SS_STATUS_SAVE_FULL  (1u << 5)
#define SS_STATUS_LOAD_EMPTY (1u << 6)
#define SS_STATUS_LOAD_FULL  (1u << 7)
#define SS_SAVE_USEDW_SHIFT  8
#define SS_LOAD_USEDW_SHIFT  16

// OSD trigger bits
#define OSD_TRIG_ACTION      (1u << 4)    // action pending (FPGA sets, HPS W1C clears)
#define OSD_TRIG_BACK        (1u << 5)    // back pending (B button, FPGA sets, HPS W1C clears)
#define OSD_TRIG_ROW_SHIFT   8            // action_row in bits [12:8]
#define OSD_TRIG_ROW_MASK    0x1F00       // 5-bit action_row field

// CORE_CTRL bits (ABI v1.0)
#define CORE_CTRL_RESET       (1u << 0)   // hold 1 = core in reset
#define CORE_CTRL_ROM_LOADED  (1u << 1)   // set 1 after ROM write complete
#define CORE_CTRL_PAUSE       (1u << 2)   // hold 1 = core paused

// CORE_PULSE bits (ABI v1.0, self-clearing)
#define CORE_PULSE_DIRTY_CLR  (1u << 0)   // clear save_dirty flag
#define CORE_PULSE_SS_DONE_CLR (1u << 1)  // clear savestate done flag
#define CORE_PULSE_VIDEO_REC  (1u << 2)   // trigger HDMI re-init
#define CORE_PULSE_HDMI_CLR   (1u << 3)   // clear HDMI diagnostic counters

// OSD_CTRL bits
#define OSD_CTRL_ENABLE       (1u << 0)
#define OSD_CTRL_FORCE_OPEN   (1u << 2)
#define OSD_CTRL_FORCE_CLOSE  (1u << 3)
#define OSD_CTRL_INPUT_LOCK   (1u << 4)
#define OSD_CTRL_SAVE_PAUSE   (1u << 5)   // HPS: pause core for BRAM snapshot

// OSD_STATUS bits (ABI v1.0: simplified, save/pause moved to own blocks)
#define OSD_STATUS_ACTIVE     (1u << 0)
// cursor_row in bits [12:8]

// CORE_STATUS bits (ABI v1.0, at 0x008)
#define CORE_STATUS_READY     (1u << 0)
#define CORE_STATUS_PAUSED    (1u << 1)
#define CORE_STATUS_ROM_LOADED (1u << 2)
#define CORE_STATUS_OSD_ACTIVE (1u << 3)

// Screen resolution
#define SCREEN_W         1280
#define SCREEN_H         720

// ---------------------------------------------------------------
// Gamepad Button Bitmap (32-bit, SNES-style)
// ---------------------------------------------------------------
#define JOY_RIGHT        (1u << 0)
#define JOY_LEFT         (1u << 1)
#define JOY_DOWN         (1u << 2)
#define JOY_UP           (1u << 3)
#define JOY_START        (1u << 4)
#define JOY_SELECT       (1u << 5)
#define JOY_Y            (1u << 6)
#define JOY_B            (1u << 7)
#define JOY_X            (1u << 8)
#define JOY_A            (1u << 9)
#define JOY_L            (1u << 10)
#define JOY_R            (1u << 11)
#define JOY_L2           (1u << 12)
#define JOY_R2           (1u << 13)
#define JOY_L3           (1u << 14)
#define JOY_R3           (1u << 15)
#define JOY_OSD          (1u << 16)

// ---------------------------------------------------------------
// Keyboard Bitmap (128-bit, stored as 4 x uint32_t)
// ---------------------------------------------------------------
#define KB_A             0
#define KB_B             1
#define KB_C             2
#define KB_D             3
#define KB_E             4
#define KB_F             5
#define KB_G             6
#define KB_H             7
#define KB_I             8
#define KB_J             9
#define KB_K             10
#define KB_L             11
#define KB_M             12
#define KB_N             13
#define KB_O             14
#define KB_P             15
#define KB_Q             16
#define KB_R             17
#define KB_S             18
#define KB_T             19
#define KB_U             20
#define KB_V             21
#define KB_W             22
#define KB_X             23
#define KB_Y             24
#define KB_Z             25
#define KB_0             26
#define KB_1             27
#define KB_2             28
#define KB_3             29
#define KB_4             30
#define KB_5             31
#define KB_6             32
#define KB_7             33
#define KB_8             34
#define KB_9             35
#define KB_SPACE         36
#define KB_ENTER         37
#define KB_ESC           38
#define KB_BACKSPACE     39
#define KB_TAB           40
#define KB_UP            41
#define KB_DOWN          42
#define KB_LEFT          43
#define KB_RIGHT         44
#define KB_F1            45
#define KB_F2            46
#define KB_F3            47
#define KB_F4            48
#define KB_F5            49
#define KB_F6            50
#define KB_F7            51
#define KB_F8            52
#define KB_F9            53
#define KB_F10           54
#define KB_F11           55
#define KB_F12           56
#define KB_LSHIFT        57
#define KB_RSHIFT        58
#define KB_LCTRL         59
#define KB_RCTRL         60
#define KB_LALT          61
#define KB_RALT          62
#define KB_DELETE        63

// ---------------------------------------------------------------
// evdev → Gamepad bitmap mapping
// ---------------------------------------------------------------
static inline int evdev_btn_to_joy_bit(int code) {
    switch (code) {
        case BTN_DPAD_RIGHT: return 0;
        case BTN_DPAD_LEFT:  return 1;
        case BTN_DPAD_DOWN:  return 2;
        case BTN_DPAD_UP:    return 3;
        case BTN_START:      return 4;
        case BTN_SELECT:     return 5;
        case BTN_C:          return 5;   // Select (Arduino/simple HID gamepads)
        case KEY_BACK:       return 5;   // Select (Shield BT BACK button)
        case BTN_Z:          return 4;   // Start  (Arduino/simple HID gamepads)
        case KEY_SEARCH:     return 16;  // Shield logo button (reported as code 217)
        case BTN_MODE:       return 16;  // Generic gamepad "mode/home" button
        case BTN_WEST:       return 6;   // Y
        case BTN_SOUTH:      return 9;   // A  (standard Linux: SOUTH=A)
        case BTN_NORTH:      return 8;   // X
        case BTN_EAST:       return 7;   // B  (standard Linux: EAST=B)
        case BTN_TL:         return 10;  // L
        case BTN_TR:         return 11;  // R
        case BTN_TL2:        return 12;  // L2
        case BTN_TR2:        return 13;  // R2
        case BTN_THUMBL:     return 14;  // L3
        case BTN_THUMBR:     return 15;  // R3
        default:             return -1;
    }
}

// ---------------------------------------------------------------
// evdev → Keyboard bitmap mapping
// ---------------------------------------------------------------
static inline int evdev_key_to_kb_bit(int code) {
    // Letters: evdev KEY_* codes are NOT alphabetical (they follow QWERTY layout)
    // so we must map each individually
    switch (code) {
        case KEY_A: return KB_A;  case KEY_B: return KB_B;
        case KEY_C: return KB_C;  case KEY_D: return KB_D;
        case KEY_E: return KB_E;  case KEY_F: return KB_F;
        case KEY_G: return KB_G;  case KEY_H: return KB_H;
        case KEY_I: return KB_I;  case KEY_J: return KB_J;
        case KEY_K: return KB_K;  case KEY_L: return KB_L;
        case KEY_M: return KB_M;  case KEY_N: return KB_N;
        case KEY_O: return KB_O;  case KEY_P: return KB_P;
        case KEY_Q: return KB_Q;  case KEY_R: return KB_R;
        case KEY_S: return KB_S;  case KEY_T: return KB_T;
        case KEY_U: return KB_U;  case KEY_V: return KB_V;
        case KEY_W: return KB_W;  case KEY_X: return KB_X;
        case KEY_Y: return KB_Y;  case KEY_Z: return KB_Z;

        case KEY_0: return KB_0;  case KEY_1: return KB_1;
        case KEY_2: return KB_2;  case KEY_3: return KB_3;
        case KEY_4: return KB_4;  case KEY_5: return KB_5;
        case KEY_6: return KB_6;  case KEY_7: return KB_7;
        case KEY_8: return KB_8;  case KEY_9: return KB_9;

        case KEY_SPACE:     return KB_SPACE;
        case KEY_ENTER:     return KB_ENTER;
        case KEY_ESC:       return KB_ESC;
        case KEY_BACKSPACE: return KB_BACKSPACE;
        case KEY_TAB:       return KB_TAB;
        case KEY_UP:        return KB_UP;
        case KEY_DOWN:      return KB_DOWN;
        case KEY_LEFT:      return KB_LEFT;
        case KEY_RIGHT:     return KB_RIGHT;

        // F-keys: F1-F10 are sequential but F11/F12 are NOT contiguous
        case KEY_F1:  return KB_F1;   case KEY_F2:  return KB_F2;
        case KEY_F3:  return KB_F3;   case KEY_F4:  return KB_F4;
        case KEY_F5:  return KB_F5;   case KEY_F6:  return KB_F6;
        case KEY_F7:  return KB_F7;   case KEY_F8:  return KB_F8;
        case KEY_F9:  return KB_F9;   case KEY_F10: return KB_F10;
        case KEY_F11: return KB_F11;  case KEY_F12: return KB_F12;

        case KEY_LEFTSHIFT:  return KB_LSHIFT;
        case KEY_RIGHTSHIFT: return KB_RSHIFT;
        case KEY_LEFTCTRL:   return KB_LCTRL;
        case KEY_RIGHTCTRL:  return KB_RCTRL;
        case KEY_LEFTALT:    return KB_LALT;
        case KEY_RIGHTALT:   return KB_RALT;
        case KEY_DELETE:     return KB_DELETE;
        default:             return -1;
    }
}

// Helpers for 128-bit keyboard bitmap (stored as 4 x uint32_t)
static inline void kb_set_bit(uint32_t keys[4], int bit) {
    if (bit >= 0 && bit < 128)
        keys[bit / 32] |= (1u << (bit % 32));
}

static inline void kb_clear_bit(uint32_t keys[4], int bit) {
    if (bit >= 0 && bit < 128)
        keys[bit / 32] &= ~(1u << (bit % 32));
}

static inline int kb_test_bit(const uint32_t keys[4], int bit) {
    if (bit >= 0 && bit < 128)
        return (keys[bit / 32] >> (bit % 32)) & 1;
    return 0;
}

// ---------------------------------------------------------------
// CGA color indices
// ---------------------------------------------------------------
#define BLACK            0
#define BLUE             1
#define GREEN            2
#define CYAN             3
#define RED              4
#define MAGENTA          5
#define BROWN            6
#define LGRAY            7
#define DGRAY            8
#define LBLUE            9
#define LGREEN           10
#define LCYAN            11
#define LRED             12
#define LMAGENTA         13
#define YELLOW           14
#define WHITE            15

// ---------------------------------------------------------------
// OSD Character Cell
// ---------------------------------------------------------------
// Attribute byte: [7]=transparent_bg, [6:4]=bg_color(0-7), [3:0]=fg_color(0-15)
#define ATTR(fg, bg, transp) \
    (uint8_t)(((transp) << 7) | (((bg) & 7) << 4) | ((fg) & 0xF))

// Character cell: {attr, char_code} in little-endian 16-bit
#define CELL(ch, fg, bg, transp) \
    (uint16_t)((ATTR(fg, bg, transp) << 8) | (uint8_t)(ch))

// Box-drawing characters (CP437 double-line)
#define DBOX_TL   0xC9
#define DBOX_TR   0xBB
#define DBOX_BL   0xC8
#define DBOX_BR   0xBC
#define DBOX_H    0xCD
#define DBOX_V    0xBA
// Single-line
#define BOX_H     0xC4
#define BOX_V     0xB3

// ---------------------------------------------------------------
// OSD Helper Functions (bridge tile RAM, 32-bit aligned writes)
// ---------------------------------------------------------------
// Tile RAM: 64-wide stride, 16-bit cells packed 2-per-32-bit word.
// Word address: (row * 64 + col) / 2
// Even cell in lower 16 bits, odd cell in upper 16 bits.

static volatile uint32_t *osd_tile32;
static int osd_cols, osd_rows;

static void osd_setup(void *map, int cols, int rows, int x_chars, int y_chars,
                       int first_row, int last_row,
                       uint8_t highlight_attr, uint8_t normal_attr)
{
    osd_tile32 = (volatile uint32_t *)((uint8_t *)map + OSD_TILE_OFF);
    if (cols > 63) cols = 63;
    if (rows > 31) rows = 31;
    osd_cols = cols;
    osd_rows = rows;

    volatile uint32_t *cfg0 = (volatile uint32_t *)((uint8_t *)map + OSD_CFG0_OFF);
    volatile uint32_t *cfg1 = (volatile uint32_t *)((uint8_t *)map + OSD_CFG1_OFF);

    *cfg0 = ((uint32_t)(y_chars & 0xFF) << 24) |
            ((uint32_t)(x_chars & 0xFF) << 16) |
            ((uint32_t)(rows & 0x1F) << 8) |
            (cols & 0x3F);
    *cfg1 = ((uint32_t)(normal_attr) << 24) |
            ((uint32_t)(highlight_attr) << 16) |
            ((uint32_t)(last_row & 0x1F) << 8) |
            (first_row & 0x1F);
}

static void osd_enable(void *map, int enable, int input_lock)
{
    volatile uint32_t *ctrl = (volatile uint32_t *)((uint8_t *)map + OSD_CTRL_OFF);
    uint32_t val = 0;
    if (enable) val |= 0x01;
    if (input_lock) val |= 0x10;
    *ctrl = val;
}

static void osd_putchar(int row, int col, int ch, uint8_t fg, uint8_t bg, int transp)
{
    if (row < 0 || row >= osd_rows || col < 0 || col >= osd_cols)
        return;
    int cell_idx = row * 64 + col;
    int word_idx = cell_idx >> 1;
    uint32_t val = osd_tile32[word_idx];
    uint16_t cell = CELL(ch, fg, bg, transp);
    if (cell_idx & 1)
        val = (val & 0x0000FFFF) | ((uint32_t)cell << 16);
    else
        val = (val & 0xFFFF0000) | cell;
    osd_tile32[word_idx] = val;
}

static void osd_clear(uint8_t fg, uint8_t bg, int transp)
{
    uint16_t cell = CELL(' ', fg, bg, transp);
    uint32_t pair = ((uint32_t)cell << 16) | cell;
    // Clear all 2048 cells (1024 words)
    for (int i = 0; i < 1024; i++)
        osd_tile32[i] = pair;
}

static void osd_puts(int row, int col, const char *str, uint8_t fg, uint8_t bg, int transp)
{
    while (*str && col < osd_cols) {
        osd_putchar(row, col, *str, fg, bg, transp);
        str++;
        col++;
    }
}

static void osd_box(int r1, int c1, int r2, int c2, uint8_t fg, uint8_t bg)
{
    osd_putchar(r1, c1, DBOX_TL, fg, bg, 0);
    osd_putchar(r1, c2, DBOX_TR, fg, bg, 0);
    osd_putchar(r2, c1, DBOX_BL, fg, bg, 0);
    osd_putchar(r2, c2, DBOX_BR, fg, bg, 0);
    for (int c = c1 + 1; c < c2; c++) {
        osd_putchar(r1, c, DBOX_H, fg, bg, 0);
        osd_putchar(r2, c, DBOX_H, fg, bg, 0);
    }
    for (int r = r1 + 1; r < r2; r++) {
        osd_putchar(r, c1, DBOX_V, fg, bg, 0);
        osd_putchar(r, c2, DBOX_V, fg, bg, 0);
    }
}

// ---------------------------------------------------------------
// Device Discovery
// ---------------------------------------------------------------

#define DEV_GAMEPAD   0
#define DEV_KEYBOARD  1
#define MAX_DEVICES   8

#define NBITS(x) ((((x) - 1) / (sizeof(long) * 8)) + 1)
#define TEST_BIT(bit, array) ((array[(bit) / (sizeof(long) * 8)] >> ((bit) % (sizeof(long) * 8))) & 1)

typedef struct {
    int  fd;
    char path[64];
    char name[256];
    int  type;     // DEV_GAMEPAD or DEV_KEYBOARD
    int  player;   // 0 or 1 for gamepads
    int  syn_dropped; // 1 = device out-of-sync, discard events until SYN_REPORT
} input_dev_t;

static int discover_devices(input_dev_t devs[], int max_devs)
{
    int count = 0;
    int gamepad_idx = 0;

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
        } else if (is_keyboard) {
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

#endif // INPUT_COMMON_H
