// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
// ============================================================================
// ao486_defs.h — Shared Definitions for ao486 Backend
// ============================================================================
// Register offsets, drive structures, CMOS constants, and IDE/FDD register
// macros. Single source of truth for all ao486-specific hardware constants.
// ============================================================================

#ifndef AO486_DEFS_H
#define AO486_DEFS_H

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>

// ao486 uses its own OSD and core control register maps. We deliberately
// do NOT include input_common.h here to avoid pulling in its generic OSD
// helper functions (osd_box, osd_setup, etc.) which would collide with
// the ao486-specific versions in ao486_osd.c.
//
// ao486 OSD registers live at 0x400+ (legacy compatibility).
// New cores use the common ABI at 0x100+ via input_common.h.
#ifndef CORE_CTRL_OFF
#define CORE_CTRL_OFF    0x010
#endif
#ifndef CORE_STATUS_OFF
#define CORE_STATUS_OFF  0x008
#endif

// Force ao486 OSD offsets (override anything that might have leaked in)
#undef OSD_CTRL_OFF
#undef OSD_STATUS_OFF
#undef OSD_TRIGGER_OFF
#undef OSD_CFG0_OFF
#undef OSD_CFG1_OFF
#undef OSD_TILE_OFF
#define OSD_CTRL_OFF         0x400
#define OSD_STATUS_OFF       0x404
#define OSD_TRIGGER_OFF      0x408
#define OSD_CFG0_OFF         0x410
#define OSD_CFG1_OFF         0x414
#define OSD_TILE_OFF         0x1000

// ---------------------------------------------------------------
// ao486-specific bridge register offsets (beyond ABI common)
// ---------------------------------------------------------------
#define CFG0_OFF             0x020
#define CFG1_OFF             0x024
#define CPU_SPEED_OFF        0x028
#define VIDEO_MODE_OFF       0x030

#define KBD_DATA_OFF         0x04C
#define KBD_STATUS_OFF       0x050
#define MOUSE_DATA_OFF       0x054

#define LPDDR_FLAGS_OFF      0x068
#define MEM_STATUS_OFF       0x06C
#define MEM_SERVICE_STATUS_OFF 0x070
#define MEM_REQ_COUNT_OFF    0x074
#define MEM_CPL_COUNT_OFF    0x078
#define MEM_SVC_ERR_OFF      0x07C

#define LPDDR_BASE_LO_OFF   0x080
#define LPDDR_BASE_HI_OFF   0x084
#define LPDDR_SIZE_OFF       0x088
#define LOWMEM_OFF_OFF       0x090
#define LOWMEM_SIZE_OFF      0x094
#define HIMEM_OFF_OFF        0x098
#define HIMEM_SIZE_OFF       0x09C
#define BIOS_OFF_OFF         0x0A0
#define BIOS_SIZE_OFF        0x0A4
#define VGABIOS_OFF_OFF      0x0A8
#define VGABIOS_SIZE_OFF     0x0AC
#define BOOTBLOB_OFF_OFF     0x0B0
#define BOOTBLOB_SIZE_OFF    0x0B4

#define LOWMEM_ABS_HI_OFF   0x0C4
#define LOWMEM_ABS_LO_OFF   0x0C0
#define HIMEM_ABS_HI_OFF    0x0CC
#define HIMEM_ABS_LO_OFF    0x0C8
#define BIOS_ABS_HI_OFF     0x0D4
#define BIOS_ABS_LO_OFF     0x0D0
#define VGABIOS_ABS_HI_OFF  0x0DC
#define VGABIOS_ABS_LO_OFF  0x0D8
#define BOOTBLOB_ABS_LO_OFF 0x0E0
#define BOOTBLOB_ABS_HI_OFF 0x0E4
#define MEM_ERROR_OFF       0x0E8

#define LOADER_ADDR_OFF      0x100
#define LOADER_DATA_OFF      0x104
#define LOADER_STATUS_OFF    0x108
#define LOADER_RD_TRIG_OFF   0x10C
#define LOADER_RD_DATA_OFF   0x110

#define MGMT_ADDR_OFF        0x200
#define MGMT_WDATA_TRIG_OFF  0x204
#define MGMT_STATUS_OFF      0x208
#define MGMT_RD_TRIG_OFF     0x20C
#define MGMT_RDATA_OFF       0x210

#define FRAME_CNT_OFF        0x300
#define AUDIO_CNT_OFF        0x304
#define BRIDGE_REQ_CNT_OFF   0x320
#define BRIDGE_DONE_CNT_OFF  0x324
#define BRIDGE_STATE_OFF     0x328
#define CPU_RESET_DIAG_OFF   0x32C

// ---------------------------------------------------------------
// CFG0 / CFG1 bit fields
// ---------------------------------------------------------------
#define CFG0_VIDEO_EN        (1u << 0)
#define CFG0_AUDIO_EN        (1u << 1)
#define CFG0_FLOPPY_SHIFT    2
#define CFG0_BOOT_SHIFT      4

#define CFG1_LPDDR_ENABLE    (1u << 0)
#define CFG1_LAYOUT_VALID    (1u << 1)
#define CFG1_BIOS_PRESENT    (1u << 2)
#define CFG1_VGABIOS_PRESENT (1u << 3)
#define CFG1_BOOTBLOB_PRESENT (1u << 4)

// Backward-compatible alias from earlier extraction.
#define CFG1_LPDDR_PRESENT   CFG1_LPDDR_ENABLE

#define CORE_CTRL_RESET      (1u << 0)
#define CORE_CTRL_ROM_LOADED (1u << 1)

// ---------------------------------------------------------------
// DDR memory carveout
// ---------------------------------------------------------------
#define ARENA_BASE           0x30000000u
#define ARENA_SIZE           (128u * 1024 * 1024)
#define LOWMEM_X86_OFFSET    0x00000000u
#define LOWMEM_SIZE          (640u * 1024)
#define HIMEM_X86_OFFSET     0x00100000u
#define HIMEM_SIZE           (127u * 1024 * 1024)
#define BIOS_X86_OFFSET      0x000F0000u
#define BIOS_MAX_SIZE        0x00010000u
#define VGABIOS_X86_OFFSET   0x000C0000u
#define VGABIOS_MAX_SIZE     0x00010000u

#define SVGA_VRAM_BASE       0x03700000u
#define SVGA_VRAM_SIZE       0x00800000u
#define CAPTURE_FB_BASE_ADDR 0x03F00000u
#define CAPTURE_FB_SIZE_TOTAL 0x00200000u
#define USABLE_EXT_MEM_END   SVGA_VRAM_BASE

// ---------------------------------------------------------------
// IDE / FDD management register macros
// ---------------------------------------------------------------
#define IDE_PRIMARY     0
#define IDE_SECONDARY   1

#define IDE_CH_REG(ch, reg)  (0xF000 + ((ch) * 0x100) + (reg))
#define IDE0_REG(n)          IDE_CH_REG(IDE_PRIMARY, (n))
#define IDE1_REG(n)          IDE_CH_REG(IDE_SECONDARY, (n))

// Management-bus register bases — these MUST match the decode in
// retroDE_ao486/rtl/ao486/system.v:
//     mgmt_ide0_cs = addr[15:8] == 8'hF0
//     mgmt_ide1_cs = addr[15:8] == 8'hF1
//     mgmt_fdd_cs  = addr[15:8] == 8'hF2
//     mgmt_rtc_cs  = addr[15:8] == 8'hF4
//
// Floppy uses 0xF200 (drive 0) / 0xF280 (drive 1).
#define FDD0_REG(n)          (0xF200 + (n))
#define FDD1_REG(n)          (0xF280 + (n))

// RTC/CMOS lives at 0xF4xx — do NOT put this at 0xF200 or writes will
// land in the floppy management block instead of CMOS, which manifests
// as "DOS reports only 640K and extended memory is missing" because
// the CMOS memory-size bytes (0x15-0x18, 0x30-0x35) never get written.
// Historical bug: splash centralization originally set this to 0xF200
// to match FDD, which clobbered floppy regs and silently dropped all
// CMOS writes.
#define RTC_REG(n)           (0xF400 | (n))

// IDE request codes (from MGMT_STATUS bit fields)
#define IDE_REQ_IDLE        0
#define IDE_REQ_NEW_CMD     4
#define IDE_REQ_DATA_XFER   5
#define IDE_REQ_RESET       6

// ATA command codes
#define ATA_CMD_RECALIBRATE      0x10
#define ATA_CMD_READ_SECTORS     0x20
#define ATA_CMD_WRITE_SECTORS    0x30
#define ATA_CMD_INIT_DEV_PARAMS  0x91
#define ATA_CMD_SET_MULTIPLE     0xC6
#define ATA_CMD_IDLE_IMMEDIATE   0xE1
#define ATA_CMD_PACKET           0xA0
#define ATA_CMD_IDENTIFY_PKT     0xA1
#define ATA_CMD_IDENTIFY         0xEC
#define ATA_CMD_SET_FEATURES     0xEF

// IDE status register bits (written to mgmt reg 5 upper byte)
// These are shifted left 8 for the mgmt register format.
#define IDE_ST_ERR           (1u << 8)
#define IDE_ST_LAST_READ     (1u << 9)
#define IDE_ST_IRQ           (1u << 10)
#define IDE_ST_DRQ           (1u << 11)
#define IDE_ST_DSC           (1u << 12)
#define IDE_ST_FAST_READ     (1u << 13)
#define IDE_ST_DRDY          (1u << 14)
#define IDE_ST_BSY           (1u << 15)

// ---------------------------------------------------------------
// Drive structures (exact copies from ao486_loader.c)
// ---------------------------------------------------------------
struct ide_drive {
    FILE     *fp;
    uint32_t  total_sectors;
    uint16_t  cylinders;
    uint16_t  heads;
    uint16_t  spt;
    uint16_t  log_cylinders;  // set by INIT_DEV_PARAMS
    uint16_t  log_heads;
    uint16_t  log_spt;
    uint16_t  identify[256];
};

struct floppy_drive {
    FILE     *fp;
    uint32_t  total_sectors;
    uint16_t  cylinders;
    uint8_t   heads;
    uint8_t   spt;
    uint8_t   cmos_type;
    int       read_only;
};

struct ide_cmd {
    uint16_t reg[6];
    uint8_t  command;
    uint8_t  drv_head;
    uint8_t  features;
    uint8_t  sector_count;
    uint8_t  sector_num;
    uint16_t cylinder;
    int      is_lba;
    uint32_t lba;
};

struct cdrom_drive {
    FILE     *fp;
    uint32_t  total_sectors;
    uint16_t  identify[256];
    uint8_t   sense_key;
    uint8_t   asc;
    uint8_t   ascq;
    int       medium_present;
};

struct xfer_state {
    uint32_t lba;
    int      sectors_left;
    int      is_write;
    int      is_lba;
    uint8_t  drv_head;
    struct ide_drive *drv;
};

struct cdrom_xfer_state {
    uint32_t lba;
    int      sectors_left;
};

enum cdrom_state_e {
    CDROM_STATE_IDLE = 0,
    CDROM_STATE_RECV_CDB,
    CDROM_STATE_SEND_DATA,
    CDROM_STATE_SHORT_RESP,
};

// ---------------------------------------------------------------
// Management register helpers (inline, no global state)
// ---------------------------------------------------------------
static inline void mgmt_write_reg(volatile uint8_t *base, uint16_t addr, uint16_t data)
{
    volatile uint32_t *mgmt_a = (volatile uint32_t *)(base + MGMT_ADDR_OFF);
    volatile uint32_t *mgmt_w = (volatile uint32_t *)(base + MGMT_WDATA_TRIG_OFF);
    volatile uint32_t *mgmt_s = (volatile uint32_t *)(base + MGMT_STATUS_OFF);
    int timeout = 100000;
    while ((*mgmt_s & 1) && --timeout > 0) ;
    *mgmt_a = addr;
    *mgmt_w = data;
}

static inline uint16_t mgmt_read_reg(volatile uint8_t *base, uint16_t addr)
{
    volatile uint32_t *mgmt_a = (volatile uint32_t *)(base + MGMT_ADDR_OFF);
    volatile uint32_t *mgmt_r = (volatile uint32_t *)(base + MGMT_RD_TRIG_OFF);
    volatile uint32_t *mgmt_s = (volatile uint32_t *)(base + MGMT_STATUS_OFF);
    volatile uint32_t *mgmt_d = (volatile uint32_t *)(base + MGMT_RDATA_OFF);
    int timeout = 100000;
    while ((*mgmt_s & 2) && --timeout > 0) ;
    *mgmt_a = addr;
    *mgmt_r = 1;
    timeout = 100000;
    while ((*mgmt_s & 2) && --timeout > 0) ;
    return (uint16_t)(*mgmt_d & 0xFFFF);
}

// IDE/FDD request polling
static inline uint32_t ide0_get_request(volatile uint8_t *base)
{
    return (*(volatile uint32_t *)(base + MGMT_STATUS_OFF) >> 3) & 7;
}

static inline uint32_t ide1_get_request(volatile uint8_t *base)
{
    return (*(volatile uint32_t *)(base + MGMT_STATUS_OFF) >> 6) & 7;
}

static inline uint32_t fdd0_get_request(volatile uint8_t *base)
{
    return (*(volatile uint32_t *)(base + MGMT_STATUS_OFF) >> 9) & 3;
}

// ATA string packing (for IDENTIFY response)
static inline void ata_pack_string(uint16_t *dst, const char *src, int nwords)
{
    for (int i = 0; i < nwords; i++) {
        char c0 = *src ? *src++ : ' ';
        char c1 = *src ? *src++ : ' ';
        dst[i] = ((uint16_t)(uint8_t)c0 << 8) | (uint8_t)c1;
    }
}

#endif // AO486_DEFS_H
