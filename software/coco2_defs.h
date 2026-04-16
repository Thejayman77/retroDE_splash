// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
// ============================================================================
// coco2_defs.h — CoCo2 backend constants
// ============================================================================
// Bridge register offsets and fixed constants for the CoCo2 session backend.
//
// CoCo2 uses the ABI v1.0 common OSD block at 0x100+ (unlike ao486, which
// is a legacy outlier at 0x400+). The OSD offsets here must match the
// values decoded in retroDE_coco2/rtl/coco2/coco2_hps_bridge.sv.
// ============================================================================

#ifndef COCO2_DEFS_H
#define COCO2_DEFS_H

#include <stdint.h>

// ---------------------------------------------------------------
// Bridge register offsets (common ABI + CoCo2-specific)
// ---------------------------------------------------------------

// Identity (0x000–0x00F)
#define COCO2_CORE_ID_OFF       0x000
#define COCO2_ABI_VERSION_OFF   0x004
#define COCO2_CORE_STATUS_OFF   0x008
#define COCO2_CORE_CAPS_OFF     0x00C

// Control (0x010–0x01F)
#define COCO2_CORE_CTRL_OFF     0x010
#define COCO2_CORE_PULSE_OFF    0x014   // stubbed in RTL

// CoCo2-specific state/debug (0x020–0x03F)
// 0x020/0x024 now expose the live MiSTer keyboard matrix as two 32-bit
// active-low halves: {row3,row2,row1,row0} and {row7,row6,row5,row4}.
#define COCO2_KEYBOARD_LO_OFF   0x020
#define COCO2_KEYBOARD_HI_OFF   0x024
#define COCO2_JOY_ANALOG_OFF    0x028
#define COCO2_MACHINE_CFG_OFF   0x02C
#define COCO2_PS2_KEY_OFF       0x030
#define COCO2_NTSC_TUNE_OFF     0x034
#define COCO2_KB_SCAN_OFF       0x32C   // {16'd0, kb_cols[7:0], kb_rows[7:0]}

// Input (0x040–0x04F)
#define COCO2_INPUT_P1_OFF      0x040
#define COCO2_INPUT_P2_OFF      0x044
#define COCO2_INPUT_P1_RAW_OFF  0x048

// Video status (0x060–0x07F)
#define COCO2_VIDEO_STATUS_OFF  0x060

// Screenshot (0x080–0x08F)
#define COCO2_SS_COORD_OFF      0x080
#define COCO2_SS_DATA_OFF       0x084

// DS2 wired controller (0x0F0/0x0F4) — platform ABI, shared software path
#define COCO2_DS2_STATUS_OFF    0x0F0
#define COCO2_DS2_BUTTONS_OFF   0x0F4
#define COCO2_DS2_ANALOG_OFF    0x0F8   // packed {RY,RX,LY,LX}, 0x80 centered

// OSD register block (ABI v1.0 common)
#define COCO2_OSD_CTRL_OFF      0x100
#define COCO2_OSD_STATUS_OFF    0x104
#define COCO2_OSD_TRIGGER_OFF   0x108
#define COCO2_OSD_CFG0_OFF      0x110
#define COCO2_OSD_CFG1_OFF      0x114
#define COCO2_OSD_TILE_OFF      0x1000  // 2048 × 16-bit cells, 2 per 32-bit HPS word

// ROM staging window (0x100000–0x1FFFFF)
// The bridge's ROM path maps:
//   wr_addr[20]=1 → ioctl staging
//   wr_addr[19:0] < 0x4000 → BASIC ROMs (ioctl_index=0x00), addr = rom_offset
//   wr_addr[19:0] >= 0x4000 → cart (ioctl_index=0x01), addr = rom_offset - 0x4000
// The CPU memory map:
//   Extended BASIC → CPU 0x8000 (8 KB)  → bridge 0x100000 (staging offset 0x0000)
//   Color BASIC    → CPU 0xA000 (8 KB)  → bridge 0x102000 (staging offset 0x2000)
//   Cartridge ROM  → CPU 0xC000 (≤16 KB) → bridge 0x104000 (staging offset 0x4000)
#define COCO2_ROM_STAGING_BASE  0x100000
#define COCO2_ROM_EXT_BASIC_OFF 0x100000  // bridge byte address, Extended BASIC
#define COCO2_ROM_COLOR_BASIC_OFF 0x102000  // bridge byte address, Color BASIC
#define COCO2_ROM_CART_OFF      0x104000  // bridge byte address, cartridge

#define COCO2_ROM_BAS_SIZE      0x2000    // 8 KB per BASIC ROM
#define COCO2_ROM_CART_MAX      0x4000    // 16 KB max cartridge

// ---------------------------------------------------------------
// CORE_CTRL bits (ABI v1.0)
// ---------------------------------------------------------------
#define COCO2_CORE_CTRL_RESET       (1u << 0)
#define COCO2_CORE_CTRL_ROM_LOADED  (1u << 1)
#define COCO2_CORE_CTRL_FRAME_FREEZE (1u << 2)

// ---------------------------------------------------------------
// MACHINE_CFG bits (CoCo2-specific, decoded in coco2_hps_bridge.sv:214)
// ---------------------------------------------------------------
#define COCO2_CFG_ARTIFACT_PHASE    (1u << 0)   // 0=normal, 1=reverse
#define COCO2_CFG_ARTIFACT_DISABLE  (1u << 1)   // 0=enabled, 1=disabled
#define COCO2_CFG_OVERSCAN          (1u << 2)   // 0=hidden, 1=visible
#define COCO2_CFG_SCALE_SHIFT       13          // scale_mode [14:13]
#define COCO2_CFG_SCALE_MASK        (3u << 13)

// ---------------------------------------------------------------
// Config file location
// ---------------------------------------------------------------
#define COCO2_CONFIG_PATH   "/home/terasic/cores/coco2.cfg"

// Persisted config defaults
#define COCO2_DEFAULT_ARTIFACT_PHASE   0
#define COCO2_DEFAULT_ARTIFACT_ENABLE  1
#define COCO2_DEFAULT_OVERSCAN         0
#define COCO2_DEFAULT_SCALE_MODE       0   // 0=integer

// NTSC_TUNE (0x034) field layout — matches coco2_hps_bridge.sv:313-318.
// [1:0]=phase_offset, [2]=parity_en, [10:3]=u_gain, [18:11]=black_floor,
// [26:19]=v_gain. Defaults match the power-on preset in the bridge.
#define COCO2_NTSC_PHASE_SHIFT      0
#define COCO2_NTSC_PARITY_SHIFT     2
#define COCO2_NTSC_U_GAIN_SHIFT     3
#define COCO2_NTSC_BLACK_SHIFT      11
#define COCO2_NTSC_V_GAIN_SHIFT     19

#define COCO2_DEFAULT_NTSC_PHASE   0
#define COCO2_DEFAULT_NTSC_PARITY  0
#define COCO2_DEFAULT_NTSC_U_GAIN  128
#define COCO2_DEFAULT_NTSC_V_GAIN  128
#define COCO2_DEFAULT_NTSC_BLACK   27

// ---------------------------------------------------------------
// OSD layout
// ---------------------------------------------------------------
// Matches the other cores' common ABI OSD config:
//   40 columns × 16 rows, 2× scale on 720p.
#define COCO2_OSD_COLS              40
#define COCO2_OSD_ROWS              16
#define COCO2_OSD_FIRST_ROW         3    // first selectable menu row
#define COCO2_OSD_LAST_ROW          14   // last selectable menu row

// Origin in character units. Cell size = 8 px font × 2× scale = 16 px.
// 40 cols × 16 px = 640 wide; 16 rows × 16 px = 256 tall. Centered on
// the 1280×720 viewport:
//   x_chars = (1280 - 640) / (2 × 16) = 20
//   y_chars = (720  - 256) / (2 × 16) = 14  (rounded down from 14.5)
//
// NOTE: origin_x MUST NOT be 0 — osd_overlay.sv uses (pixel_x == osd_x)
// as the per-scanline row-advance sentinel. During hblank, pixel_x is
// held at 0 (see video_timing.sv), so osd_x=0 would trigger y_advance
// hundreds of times per scanline and rip through all rows before the
// first active pixel, producing a single-row OSD in the top-left.
#define COCO2_OSD_ORIGIN_X_CHARS    20
#define COCO2_OSD_ORIGIN_Y_CHARS    14

// OSD color attributes (bg << 4 | fg, VGA palette indices).
// 0x07 = light gray on black (body text)
// 0x0F = white on black (titles)
// 0x70 = black on light gray (cursor highlight)
#define COCO2_OSD_ATTR_NORMAL       0x07
#define COCO2_OSD_ATTR_TITLE        0x0F
#define COCO2_OSD_ATTR_CURSOR       0x70

// OSD CTRL bits (common ABI)
#define COCO2_OSD_CTRL_ENABLE       (1u << 0)
#define COCO2_OSD_CTRL_FORCE_OPEN   (1u << 2)
#define COCO2_OSD_CTRL_FORCE_CLOSE  (1u << 3)
#define COCO2_OSD_CTRL_INPUT_LOCK   (1u << 4)

// OSD TRIGGER bits (W1C from HPS, set from FSM)
#define COCO2_OSD_TRIG_SELECT       (1u << 4)
#define COCO2_OSD_TRIG_BACK         (1u << 5)
#define COCO2_OSD_TRIG_SCROLL_DOWN  (1u << 6)
#define COCO2_OSD_TRIG_SCROLL_UP    (1u << 7)
#define COCO2_OSD_TRIG_ROW_SHIFT    8
#define COCO2_OSD_TRIG_ROW_MASK     (0x1Fu << 8)
#define COCO2_OSD_TRIG_OPEN         (1u << 16)

// ---------------------------------------------------------------
// Expected identity values (sanity-checked on session init)
// ---------------------------------------------------------------
#define COCO2_EXPECTED_CORE_ID      0x434F4300u  // "COC\0"
#define COCO2_MIN_ABI_VERSION       0x00000100u  // v1.0

// ---------------------------------------------------------------
// BIOS slot names (looked up by slot name in manifest, NOT by index)
// ---------------------------------------------------------------
#define COCO2_BIOS_SLOT_EXT_BASIC   "ext_basic"
#define COCO2_BIOS_SLOT_COLOR_BASIC "color_basic"

#endif // COCO2_DEFS_H
