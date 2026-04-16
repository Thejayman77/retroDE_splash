// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
#define _GNU_SOURCE
// ============================================================================
// ao486_cmos.c — Drive Init + CMOS/RTC for ao486 Backend
// ============================================================================
// Extracted from ao486_loader.c: build_identify, open_*_image,
// init_cmos_*, configure_floppy, set_rtc, apply_boot_order.
// All functions take explicit pointers — no global state.
// ============================================================================

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <errno.h>

#include "ao486_backend.h"

// ---------------------------------------------------------------
// Build IDENTIFY response for IDE HDD
// ---------------------------------------------------------------
void ao486_build_identify(struct ide_drive *drv)
{
    uint16_t *id = drv->identify;
    memset(id, 0, 512);

    uint16_t chs_cyl = drv->cylinders;
    uint16_t chs_hds = drv->heads;
    uint16_t chs_spt = drv->spt;
    if (chs_cyl > 1024) chs_cyl = 1024;
    if (chs_hds > 16)   chs_hds = 16;
    if (chs_spt > 63)   chs_spt = 63;

    id[0]  = 0x0040;
    id[1]  = chs_cyl;
    id[3]  = chs_hds;
    id[4]  = (uint16_t)(512 * chs_spt);
    id[5]  = 512;
    id[6]  = chs_spt;
    ata_pack_string(&id[10], "BXHD0011            ", 10);
    id[20] = 3;
    id[21] = 512;
    id[22] = 4;
    ata_pack_string(&id[27], "HDmodel                             ", 20);
    id[47] = 16;
    id[48] = 1;
    id[49] = 1 << 9;
    id[51] = 0x0200;
    id[52] = 0x0200;
    id[53] = 0x0007;
    id[54] = chs_cyl;
    id[55] = chs_hds;
    id[56] = chs_spt;
    id[57] = drv->total_sectors & 0xFFFF;
    id[58] = (drv->total_sectors >> 16) & 0xFFFF;
    id[60] = drv->total_sectors & 0xFFFF;
    id[61] = (drv->total_sectors >> 16) & 0xFFFF;
    id[65] = 120; id[66] = 120; id[67] = 120; id[68] = 120;
    id[80] = 0x007E;
    id[82] = 1 << 14;
    id[83] = (1 << 14) | (1 << 13) | (1 << 12) | (1 << 10);
    id[84] = 1 << 14;
    id[85] = 1 << 14;
    id[86] = (1 << 14) | (1 << 13) | (1 << 12) | (1 << 10);
    id[87] = 1 << 14;
    id[93] = 1 | (1 << 14) | 0x2000;
    id[100] = drv->total_sectors & 0xFFFF;
    id[101] = (drv->total_sectors >> 16) & 0xFFFF;
}

// ---------------------------------------------------------------
// Build ATAPI IDENTIFY for CD-ROM
// ---------------------------------------------------------------
void ao486_build_atapi_identify(struct cdrom_drive *drv)
{
    uint16_t *id = drv->identify;
    memset(id, 0, 512);
    id[0]  = 0x8580;
    ata_pack_string(&id[10], "ao486CD0            ", 10);
    ata_pack_string(&id[23], "1.0     ", 4);
    ata_pack_string(&id[27], "ao486 Virtual CD-ROM                ", 20);
    id[49] = 1 << 9;
    id[53] = 0x0006;
    id[63] = 0x0007;
    id[80] = 0x007E;
    id[82] = (1 << 4);
    id[85] = (1 << 4);
}

// ---------------------------------------------------------------
// Open IDE image
// ---------------------------------------------------------------
int ao486_open_ide_image(const char *path, struct ide_drive *drv)
{
    memset(drv, 0, sizeof(*drv));
    if (!path || !path[0]) return 0;

    drv->fp = fopen(path, "r+b");
    if (!drv->fp) {
        fprintf(stderr, "ao486: cannot open IDE image '%s' for read/write: %s\n", path, strerror(errno));
        return -1;
    }

    fseek(drv->fp, 0, SEEK_END);
    long fsize = ftell(drv->fp);
    fseek(drv->fp, 0, SEEK_SET);

    if (fsize <= 0 || (fsize & 511) != 0) {
        fprintf(stderr, "ao486: IDE image '%s' has invalid size %ld\n", path, fsize);
        fclose(drv->fp); drv->fp = NULL;
        return -1;
    }

    drv->total_sectors = (uint32_t)(fsize / 512);
    // Standard CHS: 16 heads, 63 spt
    drv->spt = 63;
    drv->heads = 16;
    drv->cylinders = drv->total_sectors / (drv->heads * drv->spt);
    if (drv->cylinders == 0) drv->cylinders = 1;

    ao486_build_identify(drv);
    printf("ao486: IDE '%s' %uMB (%u sectors, CHS=%u/%u/%u)\n",
           path, drv->total_sectors / 2048, drv->total_sectors,
           drv->cylinders, drv->heads, drv->spt);
    return 0;
}

// ---------------------------------------------------------------
// Open floppy image
// ---------------------------------------------------------------
int ao486_open_floppy_image(const char *path, struct floppy_drive *drv)
{
    memset(drv, 0, sizeof(*drv));
    if (!path || !path[0]) return 0;

    drv->fp = fopen(path, "r+b");
    if (!drv->fp) {
        drv->fp = fopen(path, "rb");
        if (!drv->fp) {
            fprintf(stderr, "ao486: cannot open floppy '%s': %s\n", path, strerror(errno));
            return -1;
        }
        drv->read_only = 1;
    }

    fseek(drv->fp, 0, SEEK_END);
    long fsize = ftell(drv->fp);
    fseek(drv->fp, 0, SEEK_SET);

    if (fsize <= 0 || (fsize & 511) != 0) {
        fprintf(stderr, "ao486: floppy '%s' invalid size %ld\n", path, fsize);
        fclose(drv->fp); drv->fp = NULL;
        return -1;
    }

    drv->total_sectors = (uint32_t)(fsize / 512);

    switch (fsize) {
    case 163840:  drv->cylinders=40; drv->heads=1; drv->spt=8;  drv->cmos_type=6; break;
    case 184320:  drv->cylinders=40; drv->heads=1; drv->spt=9;  drv->cmos_type=7; break;
    case 327680:  drv->cylinders=40; drv->heads=2; drv->spt=8;  drv->cmos_type=8; break;
    case 368640:  drv->cylinders=40; drv->heads=2; drv->spt=9;  drv->cmos_type=1; break;
    case 737280:  drv->cylinders=80; drv->heads=2; drv->spt=9;  drv->cmos_type=3; break;
    case 1228800: drv->cylinders=80; drv->heads=2; drv->spt=15; drv->cmos_type=2; break;
    case 1474560: drv->cylinders=80; drv->heads=2; drv->spt=18; drv->cmos_type=4; break;
    case 2949120: drv->cylinders=80; drv->heads=2; drv->spt=36; drv->cmos_type=5; break;
    default:
        fprintf(stderr, "ao486: unsupported floppy size %ld for '%s'\n", fsize, path);
        fclose(drv->fp); drv->fp = NULL;
        return -1;
    }

    printf("ao486: FDD '%s' %uKB\n", path, drv->total_sectors / 2);
    return 0;
}

// ---------------------------------------------------------------
// Open CD-ROM image
// ---------------------------------------------------------------
int ao486_open_cdrom_image(const char *path, struct cdrom_drive *drv)
{
    memset(drv, 0, sizeof(*drv));
    if (!path || !path[0]) return 0;

    drv->fp = fopen(path, "rb");
    if (!drv->fp) {
        fprintf(stderr, "ao486: cannot open CD-ROM '%s': %s\n", path, strerror(errno));
        return -1;
    }

    fseek(drv->fp, 0, SEEK_END);
    long fsize = ftell(drv->fp);
    fseek(drv->fp, 0, SEEK_SET);

    if (fsize <= 0 || fsize % 2048 != 0) {
        fprintf(stderr, "ao486: CD-ROM '%s' invalid size %ld\n", path, fsize);
        fclose(drv->fp); drv->fp = NULL;
        return -1;
    }

    drv->total_sectors = (uint32_t)(fsize / 2048);
    drv->medium_present = 1;
    ao486_build_atapi_identify(drv);

    printf("ao486: CD-ROM '%s' %uMB (%u sectors)\n",
           path, (unsigned)(fsize / (1024*1024)), drv->total_sectors);
    return 0;
}

// ---------------------------------------------------------------
// Configure floppy drive via management registers
// ---------------------------------------------------------------
void ao486_configure_floppy_drive(volatile uint8_t *base,
                                   const struct floppy_drive *drv, int drive_idx)
{
    uint16_t r = drive_idx ? 0xF280 : 0xF200;
    mgmt_write_reg(base, r | 0, 1);
    mgmt_write_reg(base, r | 1, drv->read_only ? 1 : 0);
    mgmt_write_reg(base, r | 2, drv->cylinders);
    mgmt_write_reg(base, r | 3, drv->spt);
    mgmt_write_reg(base, r | 4, (uint16_t)drv->total_sectors);
    mgmt_write_reg(base, r | 5, drv->heads);
}

// ---------------------------------------------------------------
// CMOS: HDD geometry
// ---------------------------------------------------------------
void ao486_init_cmos_hdd(volatile uint8_t *base, const struct ide_drive *drv0,
                          const struct ide_drive *drv1)
{
    int have0 = drv0 && drv0->fp;
    int have1 = drv1 && drv1->fp;

    uint8_t type_byte = (have0 ? 0xF0 : 0x00) | (have1 ? 0x0F : 0x00);
    mgmt_write_reg(base, RTC_REG(0x12), type_byte);
    mgmt_write_reg(base, RTC_REG(0x19), have0 ? 47 : 0);
    mgmt_write_reg(base, RTC_REG(0x1A), have1 ? 47 : 0);

    if (have0) {
        uint16_t cyl = drv0->cylinders > 1024 ? 1024 : drv0->cylinders;
        uint8_t hds = drv0->heads > 16 ? 16 : (uint8_t)drv0->heads;
        uint8_t spt = drv0->spt > 63 ? 63 : (uint8_t)drv0->spt;
        mgmt_write_reg(base, RTC_REG(0x1B), cyl & 0xFF);
        mgmt_write_reg(base, RTC_REG(0x1C), (cyl >> 8) & 0xFF);
        mgmt_write_reg(base, RTC_REG(0x1D), hds);
        mgmt_write_reg(base, RTC_REG(0x1E), 0xFF);
        mgmt_write_reg(base, RTC_REG(0x1F), 0xFF);
        mgmt_write_reg(base, RTC_REG(0x20), 0xC8);
        mgmt_write_reg(base, RTC_REG(0x21), cyl & 0xFF);
        mgmt_write_reg(base, RTC_REG(0x22), (cyl >> 8) & 0xFF);
        mgmt_write_reg(base, RTC_REG(0x23), spt);
    }

    if (have1) {
        uint16_t cyl = drv1->cylinders > 1024 ? 1024 : drv1->cylinders;
        uint8_t hds = drv1->heads > 16 ? 16 : (uint8_t)drv1->heads;
        uint8_t spt = drv1->spt > 63 ? 63 : (uint8_t)drv1->spt;
        mgmt_write_reg(base, RTC_REG(0x24), cyl & 0xFF);
        mgmt_write_reg(base, RTC_REG(0x25), (cyl >> 8) & 0xFF);
        mgmt_write_reg(base, RTC_REG(0x26), hds);
        mgmt_write_reg(base, RTC_REG(0x27), 0xFF);
        mgmt_write_reg(base, RTC_REG(0x28), 0xFF);
        mgmt_write_reg(base, RTC_REG(0x29), 0xC8);
        mgmt_write_reg(base, RTC_REG(0x2A), cyl & 0xFF);
        mgmt_write_reg(base, RTC_REG(0x2B), (cyl >> 8) & 0xFF);
        mgmt_write_reg(base, RTC_REG(0x2C), spt);
    }

    uint8_t xlat = (have0 ? 0x01 : 0x00) | (have1 ? 0x10 : 0x00);
    mgmt_write_reg(base, RTC_REG(0x39), xlat);
}

// ---------------------------------------------------------------
// CMOS: Memory size
// ---------------------------------------------------------------
void ao486_init_cmos_memory(volatile uint8_t *base)
{
    mgmt_write_reg(base, RTC_REG(0x15), 0x80);
    mgmt_write_reg(base, RTC_REG(0x16), 0x02);

    uint32_t ext_kb = (USABLE_EXT_MEM_END - 0x00100000u) / 1024;
    mgmt_write_reg(base, RTC_REG(0x17), ext_kb & 0xFF);
    mgmt_write_reg(base, RTC_REG(0x18), (ext_kb >> 8) & 0xFF);
    mgmt_write_reg(base, RTC_REG(0x30), ext_kb & 0xFF);
    mgmt_write_reg(base, RTC_REG(0x31), (ext_kb >> 8) & 0xFF);

    uint32_t above_16m = 0;
    if (USABLE_EXT_MEM_END > 0x01000000u)
        above_16m = (USABLE_EXT_MEM_END - 0x01000000u) / 65536;
    mgmt_write_reg(base, RTC_REG(0x34), above_16m & 0xFF);
    mgmt_write_reg(base, RTC_REG(0x35), (above_16m >> 8) & 0xFF);
}

// ---------------------------------------------------------------
// CMOS: Floppy types
// ---------------------------------------------------------------
void ao486_init_cmos_floppy(volatile uint8_t *base,
                             const struct floppy_drive *drv_a,
                             const struct floppy_drive *drv_b)
{
    uint8_t ta = (drv_a && drv_a->fp) ? drv_a->cmos_type : 0;
    uint8_t tb = (drv_b && drv_b->fp) ? drv_b->cmos_type : 0;
    mgmt_write_reg(base, RTC_REG(0x10), (uint8_t)((ta << 4) | tb));

    int num = (ta ? 1 : 0) + (tb ? 1 : 0);
    uint8_t reg14 = (num == 2) ? 0x4D : (num == 1) ? 0x0D : 0x0C;
    mgmt_write_reg(base, RTC_REG(0x14), reg14);
}

// ---------------------------------------------------------------
// RTC: Set from system time
// ---------------------------------------------------------------
void ao486_set_rtc_from_system(volatile uint8_t *base)
{
    time_t t = time(NULL);
    struct tm *tm = localtime(&t);
    if (!tm) return;

    // BCD encode
    #define BCD(v) ((uint8_t)(((v)/10 << 4) | ((v)%10)))
    mgmt_write_reg(base, RTC_REG(0x00), BCD(tm->tm_sec));
    mgmt_write_reg(base, RTC_REG(0x02), BCD(tm->tm_min));
    mgmt_write_reg(base, RTC_REG(0x04), BCD(tm->tm_hour));
    mgmt_write_reg(base, RTC_REG(0x06), BCD(tm->tm_wday + 1));
    mgmt_write_reg(base, RTC_REG(0x07), BCD(tm->tm_mday));
    mgmt_write_reg(base, RTC_REG(0x08), BCD(tm->tm_mon + 1));
    mgmt_write_reg(base, RTC_REG(0x09), BCD(tm->tm_year % 100));
    mgmt_write_reg(base, RTC_REG(0x32), BCD(19 + tm->tm_year / 100));
    // Status register B: 24h mode, no BCD auto-convert
    mgmt_write_reg(base, RTC_REG(0x0B), 0x02);
    #undef BCD
}

// ---------------------------------------------------------------
// Apply boot order to CFG0 register
// ---------------------------------------------------------------
void ao486_apply_boot_order(volatile uint8_t *base, int boot_order)
{
    if (boot_order < 0 || boot_order >= NUM_BOOT_COMBOS)
        boot_order = 0;

    volatile uint32_t *cfg0 = (volatile uint32_t *)(base + CFG0_OFF);
    uint32_t val = *cfg0;
    val &= ~(0x3u << CFG0_FLOPPY_SHIFT);
    val &= ~(0x3u << CFG0_BOOT_SHIFT);
    val |= (boot_combos[boot_order].first  & 3) << CFG0_FLOPPY_SHIFT;
    val |= (boot_combos[boot_order].second & 3) << CFG0_BOOT_SHIFT;
    *cfg0 = val;
}

// ---------------------------------------------------------------
// Combined: configure all drives + CMOS + RTC + boot order
// ---------------------------------------------------------------
void ao486_init_drives_and_cmos(ao486_session_t *s)
{
    volatile uint8_t *base = s->base;

    // IDE primary: always mark both present for BIOS probing
    if (s->ide0.fp || s->ide1.fp) {
        mgmt_write_reg(base, IDE0_REG(6), 0x0099);
        mgmt_write_reg(base, IDE0_REG(0), 0x0001);
        mgmt_write_reg(base, IDE0_REG(1), 0x0101);
        mgmt_write_reg(base, IDE0_REG(2), 0x0000);
        ao486_init_cmos_hdd(base, &s->ide0, &s->ide1);
    } else {
        mgmt_write_reg(base, IDE0_REG(6), 0x0088);
    }

    ao486_init_cmos_memory(base);

    // Floppy A
    if (s->fdd_a.fp)
        ao486_configure_floppy_drive(base, &s->fdd_a, 0);
    else
        mgmt_write_reg(base, FDD0_REG(0), 0);

    // Floppy B
    if (s->fdd_b.fp)
        ao486_configure_floppy_drive(base, &s->fdd_b, 1);
    else
        mgmt_write_reg(base, FDD1_REG(0), 0);

    ao486_init_cmos_floppy(base, &s->fdd_a, &s->fdd_b);

    // CD-ROM on secondary channel
    ao486_cdrom_init_secondary(s);

    // RTC + boot order
    ao486_set_rtc_from_system(base);
    ao486_apply_boot_order(base, s->boot_order);

    // Apply video mode + CPU speed
    *(volatile uint32_t *)(base + VIDEO_MODE_OFF) = (uint32_t)(s->video_output & 0x3);
    *(volatile uint32_t *)(base + CPU_SPEED_OFF) = (uint32_t)(cpu_speed_options[s->cpu_speed].index & 0x7);

    printf("ao486: drives + CMOS initialized (cpu_speed=%s, video=%s)\n",
           cpu_speed_options[s->cpu_speed].label,
           video_output_options[s->video_output].label);
}
