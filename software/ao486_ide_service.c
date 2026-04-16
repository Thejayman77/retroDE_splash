// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
#define _GNU_SOURCE
// ============================================================================
// ao486_ide_service.c — IDE Primary Channel Service for ao486 Backend
// ============================================================================
// Handles ATA commands on the primary IDE channel: IDENTIFY, READ SECTORS,
// WRITE SECTORS, INIT DEV PARAMS, SET FEATURES, etc.
// All state accessed via ao486_session_t *s — no globals.
// ============================================================================

#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "ao486_backend.h"

// ---------------------------------------------------------------
// Low-level IDE register helpers
// ---------------------------------------------------------------
static void ide0_read_cmd(volatile uint8_t *base, struct ide_cmd *cmd)
{
    for (int i = 0; i < 6; i++)
        cmd->reg[i] = mgmt_read_reg(base, IDE0_REG(i));

    cmd->features     = (cmd->reg[0] >> 8) & 0xFF;
    cmd->sector_count = cmd->reg[1] & 0xFF;
    cmd->sector_num   = (cmd->reg[1] >> 8) & 0xFF;
    cmd->cylinder     = cmd->reg[2];
    cmd->drv_head     = cmd->reg[5] & 0xFF;
    cmd->command      = (cmd->reg[5] >> 8) & 0xFF;
    cmd->is_lba       = (cmd->drv_head >> 6) & 1;

    if (cmd->is_lba)
        cmd->lba = ((uint32_t)(cmd->drv_head & 0x0F) << 24) |
                   ((uint32_t)cmd->cylinder << 8) | cmd->sector_num;
    else
        cmd->lba = 0;
}

static void ide0_write_buffer(volatile uint8_t *base, const uint8_t *data)
{
    const uint16_t *w = (const uint16_t *)data;
    for (int i = 0; i < 256; i++)
        mgmt_write_reg(base, IDE0_REG(15), w[i]);
}

static void ide0_read_buffer(volatile uint8_t *base, uint8_t *data)
{
    uint16_t *w = (uint16_t *)data;
    for (int i = 0; i < 256; i++)
        w[i] = mgmt_read_reg(base, IDE0_REG(15));
}

static void ide_set_regs(volatile uint8_t *base,
                          uint8_t io_size, uint8_t error,
                          uint8_t sector_count, uint8_t sector_num,
                          uint16_t cylinder, uint8_t drv_head,
                          uint8_t status_byte)
{
    mgmt_write_reg(base, IDE0_REG(0), ((uint16_t)error << 8) | io_size);
    mgmt_write_reg(base, IDE0_REG(1), ((uint16_t)sector_num << 8) | sector_count);
    mgmt_write_reg(base, IDE0_REG(2), cylinder);
    mgmt_write_reg(base, IDE0_REG(3), 0x0000);
    mgmt_write_reg(base, IDE0_REG(4), 0x0000);
    mgmt_write_reg(base, IDE0_REG(5), ((uint16_t)status_byte << 8) | drv_head);
}

// ---------------------------------------------------------------
// Sector transfer helpers
// ---------------------------------------------------------------
static void send_next_sector(ao486_session_t *s)
{
    volatile uint8_t *base = s->base;
    struct xfer_state *x = &s->xfer;
    struct ide_drive *drv = x->drv;
    uint8_t buf[512];

    off_t offset = (off_t)x->lba * 512;
    fseek(drv->fp, offset, SEEK_SET);
    size_t got = fread(buf, 1, 512, drv->fp);
    if (got < 512) memset(buf + got, 0, 512 - got);

    x->lba++;
    x->sectors_left--;

    uint8_t sec_cnt = (uint8_t)x->sectors_left;
    uint8_t sec_num;
    uint16_t cyl;
    uint8_t head;
    uint32_t cur = x->lba ? x->lba - 1 : 0;

    if (x->is_lba) {
        sec_num = cur & 0xFF;
        cyl     = (cur >> 8) & 0xFFFF;
        head    = ((cur >> 24) & 0x0F) | 0xE0;
    } else {
        uint16_t h = drv->log_heads ? drv->log_heads : drv->heads;
        uint16_t sp = drv->log_spt  ? drv->log_spt  : drv->spt;
        uint32_t hspt = (uint32_t)h * sp;
        cyl     = hspt ? cur / hspt : 0;
        uint32_t rem = hspt ? cur % hspt : 0;
        head    = sp ? (rem / sp) : 0;
        sec_num = sp ? (rem % sp) + 1 : 1;
        head   |= 0xA0;
    }

    uint8_t st = 0x7C;  // RDP|RDY|DSC|DRQ|IRQ
    if (x->sectors_left == 0) st |= 0x02;  // END

    ide_set_regs(base, 1, 0, sec_cnt, sec_num, cyl, head, st);
    ide0_write_buffer(base, buf);
}

static void recv_next_sector(ao486_session_t *s)
{
    volatile uint8_t *base = s->base;
    struct xfer_state *x = &s->xfer;
    struct ide_drive *drv = x->drv;
    uint8_t buf[512];

    mgmt_read_reg(base, IDE0_REG(0));  // reset mgmt_cnt
    ide0_read_buffer(base, buf);

    off_t offset = (off_t)x->lba * 512;
    fseek(drv->fp, offset, SEEK_SET);
    if (fwrite(buf, 1, 512, drv->fp) != 512)
        fprintf(stderr, "ao486: IDE write short at LBA %u\n", x->lba);
    fflush(drv->fp);

    x->lba++;
    x->sectors_left--;

    uint8_t sec_cnt = (uint8_t)x->sectors_left;
    uint8_t sec_num;
    uint16_t cyl;
    uint8_t head;
    uint32_t next = x->lba ? x->lba - 1 : 0;

    if (x->is_lba) {
        sec_num = next & 0xFF;
        cyl     = (next >> 8) & 0xFFFF;
        head    = ((next >> 24) & 0x0F) | 0xE0;
    } else {
        uint16_t h = drv->log_heads ? drv->log_heads : drv->heads;
        uint16_t sp = drv->log_spt  ? drv->log_spt  : drv->spt;
        uint32_t hspt = (uint32_t)h * sp;
        cyl     = hspt ? next / hspt : 0;
        uint32_t rem = hspt ? next % hspt : 0;
        head    = sp ? (rem / sp) : 0;
        sec_num = sp ? (rem % sp) + 1 : 1;
        head   |= 0xA0;
    }

    if (x->sectors_left > 0)
        ide_set_regs(base, 1, 0, sec_cnt, sec_num, cyl, head, 0x5C);  // RDY|DSC|DRQ|IRQ
    else
        ide_set_regs(base, 1, 0, sec_cnt, sec_num, cyl, head, 0x54);  // RDY|DSC|IRQ
}

// ---------------------------------------------------------------
// Command handlers
// ---------------------------------------------------------------
static void handle_identify(ao486_session_t *s, struct ide_drive *drv)
{
    ide0_write_buffer(s->base, (const uint8_t *)drv->identify);
    ide_set_regs(s->base, 1, 0, 0, 1, 0, 0xA0, 0x5E);
}

static void handle_read_sectors(ao486_session_t *s, struct ide_drive *drv,
                                 const struct ide_cmd *cmd)
{
    int count = cmd->sector_count ? cmd->sector_count : 256;
    uint32_t lba;

    if (cmd->is_lba) {
        lba = cmd->lba;
    } else {
        uint16_t h = drv->log_heads ? drv->log_heads : drv->heads;
        uint16_t sp = drv->log_spt  ? drv->log_spt  : drv->spt;
        lba = ((uint32_t)cmd->cylinder * h * sp) +
              ((uint32_t)(cmd->drv_head & 0x0F) * sp) +
              (cmd->sector_num - 1);
    }

    if (lba + count > drv->total_sectors) {
        printf("ao486: IDE READ out of range LBA=%u cnt=%d\n", lba, count);
        ide_set_regs(s->base, 1, 0x04, 0, 0, 0, cmd->drv_head, 0x45);
        return;
    }

    s->xfer.lba = lba;
    s->xfer.sectors_left = count;
    s->xfer.is_write = 0;
    s->xfer.is_lba = cmd->is_lba;
    s->xfer.drv_head = cmd->drv_head;
    s->xfer.drv = drv;
    send_next_sector(s);
}

static void handle_write_sectors(ao486_session_t *s, struct ide_drive *drv,
                                  const struct ide_cmd *cmd)
{
    int count = cmd->sector_count ? cmd->sector_count : 256;
    uint32_t lba;

    if (cmd->is_lba) {
        lba = cmd->lba;
    } else {
        uint16_t h = drv->log_heads ? drv->log_heads : drv->heads;
        uint16_t sp = drv->log_spt  ? drv->log_spt  : drv->spt;
        lba = ((uint32_t)cmd->cylinder * h * sp) +
              ((uint32_t)(cmd->drv_head & 0x0F) * sp) +
              (cmd->sector_num - 1);
    }

    if (lba + count > drv->total_sectors) {
        printf("ao486: IDE WRITE out of range LBA=%u cnt=%d\n", lba, count);
        ide_set_regs(s->base, 1, 0x04, 0, 0, 0, cmd->drv_head, 0x45);
        return;
    }

    s->xfer.lba = lba;
    s->xfer.sectors_left = count;
    s->xfer.is_write = 1;
    s->xfer.is_lba = cmd->is_lba;
    s->xfer.drv_head = cmd->drv_head;
    s->xfer.drv = drv;

    uint8_t head = cmd->is_lba ? (0xE0 | (cmd->drv_head & 0x1F))
                                : (0xA0 | (cmd->drv_head & 0x1F));
    ide_set_regs(s->base, 1, 0, count & 0xFF, cmd->sector_num,
                 cmd->cylinder, head, 0x5C);
}

static void handle_init_dev_params(struct ide_drive *drv, const struct ide_cmd *cmd,
                                    volatile uint8_t *base)
{
    drv->log_spt = cmd->sector_count;
    drv->log_heads = (cmd->drv_head & 0x0F) + 1;
    if (drv->log_spt && drv->log_heads)
        drv->log_cylinders = drv->total_sectors / (drv->log_heads * drv->log_spt);
    // Only write reg5 status — don't touch regs 0-4
    mgmt_write_reg(base, IDE0_REG(5), IDE_ST_DRDY | IDE_ST_IRQ);
}

// ---------------------------------------------------------------
// Public: handle new IDE command
// ---------------------------------------------------------------
void ao486_ide_handle_new_command(ao486_session_t *s)
{
    volatile uint8_t *base = s->base;
    struct ide_cmd cmd;
    ide0_read_cmd(base, &cmd);

    int drv_sel = (cmd.drv_head >> 4) & 1;
    struct ide_drive *drv = drv_sel ? &s->ide1 : &s->ide0;

    if (!drv->fp) {
        if (cmd.command == ATA_CMD_IDENTIFY) {
            uint8_t empty[512];
            memset(empty, 0, sizeof(empty));
            ide0_write_buffer(base, empty);
            ide_set_regs(base, 1, 0, 0, 1, 0, cmd.drv_head, 0x5E);
        } else {
            ide_set_regs(base, 1, 0x04, 0, 0, 0, cmd.drv_head, 0x45);
        }
        return;
    }

    if (s->verbose)
        printf("ao486: IDE cmd=0x%02X drv=%d\n", cmd.command, drv_sel);

    switch (cmd.command) {
    case ATA_CMD_IDENTIFY:
        handle_identify(s, drv);
        break;
    case ATA_CMD_READ_SECTORS:
        handle_read_sectors(s, drv, &cmd);
        break;
    case ATA_CMD_WRITE_SECTORS:
        handle_write_sectors(s, drv, &cmd);
        break;
    case ATA_CMD_INIT_DEV_PARAMS:
        handle_init_dev_params(drv, &cmd, base);
        break;
    case ATA_CMD_SET_FEATURES:
    case ATA_CMD_IDLE_IMMEDIATE:
    case ATA_CMD_SET_MULTIPLE:
        mgmt_write_reg(base, IDE0_REG(5), IDE_ST_DRDY | IDE_ST_IRQ);
        break;
    default:
        if ((cmd.command & 0xF0) == 0x10) {  // RECALIBRATE
            mgmt_write_reg(base, IDE0_REG(5), IDE_ST_DRDY | IDE_ST_DSC | IDE_ST_IRQ);
            break;
        }
        printf("ao486: IDE unsupported cmd 0x%02X\n", cmd.command);
        ide_set_regs(base, 1, 0x04, 0, 0, 0, cmd.drv_head, 0x45);
        break;
    }
}

// ---------------------------------------------------------------
// Public: handle IDE data transfer continuation
// ---------------------------------------------------------------
void ao486_ide_handle_data_xfer(ao486_session_t *s)
{
    struct ide_drive *drv = s->xfer.drv;
    if (!drv || !drv->fp) {
        // Spurious or no-drive — ACK with DRDY
        mgmt_write_reg(s->base, IDE0_REG(5), IDE_ST_DRDY);
        return;
    }
    if (s->xfer.is_write) {
        recv_next_sector(s);
    } else if (s->xfer.sectors_left > 0) {
        send_next_sector(s);
    } else {
        // Read complete, spurious DATA_XFER — ACK with DRDY
        mgmt_write_reg(s->base, IDE0_REG(5), IDE_ST_DRDY);
    }
}

// ---------------------------------------------------------------
// Public: handle IDE reset
// ---------------------------------------------------------------
void ao486_ide_handle_reset(ao486_session_t *s)
{
    volatile uint8_t *base = s->base;

    // Wait for mgmt idle (matches old 2s timeout)
    for (int i = 0; i < 2000; i++) {
        uint32_t st = *(volatile uint32_t *)(base + MGMT_STATUS_OFF);
        if ((st & 3) == 0) break;
        usleep(1000);
    }

    // Re-assert drive presence + ATA signature
    if (s->ide0.fp || s->ide1.fp) {
        mgmt_write_reg(base, IDE0_REG(6), 0x0099);  // both present
        mgmt_write_reg(base, IDE0_REG(0), 0x0001);   // blk_size = 256 words
        mgmt_write_reg(base, IDE0_REG(1), 0x0101);   // ATA signature
        mgmt_write_reg(base, IDE0_REG(2), 0x0000);   // cylinder = 0
    } else {
        mgmt_write_reg(base, IDE0_REG(6), 0x0088);   // no drives present
    }

    // Refresh CMOS (HDD geometry, memory, floppy types)
    ao486_init_cmos_hdd(base, &s->ide0, &s->ide1);
    ao486_init_cmos_memory(base);

    // Reconfigure floppies
    if (s->fdd_a.fp)
        ao486_configure_floppy_drive(base, &s->fdd_a, 0);
    else
        mgmt_write_reg(base, FDD0_REG(0), 0);
    if (s->fdd_b.fp)
        ao486_configure_floppy_drive(base, &s->fdd_b, 1);
    else
        mgmt_write_reg(base, FDD1_REG(0), 0);
    ao486_init_cmos_floppy(base, &s->fdd_a, &s->fdd_b);

    // Boot order
    ao486_apply_boot_order(base, s->boot_order);

    // Slave-absent trick: check which drive BIOS selected before SRST.
    // If slave is selected and has no image, set cyl=FFFF so BIOS skips IDENTIFY.
    {
        uint16_t r5 = mgmt_read_reg(base, IDE0_REG(5));
        uint8_t drv_sel = (r5 >> 4) & 1;
        if (drv_sel == 1 && !s->ide1.fp) {
            mgmt_write_reg(base, IDE0_REG(2), 0xFFFF);
            mgmt_write_reg(base, IDE0_REG(4), 0xFFFF);
        }
    }

    // Reinit CDROM secondary
    ao486_cdrom_init_secondary(s);

    // ACK reset with 10µs polling intervals (matches old ao486_loader.c:4921)
    // This clears the request and avoids consuming subsequent SRSTs
    for (int i = 0; i < 2000; i++) {
        mgmt_write_reg(base, IDE0_REG(5), IDE_ST_DRDY | IDE_ST_DSC);
        usleep(10);
        if (ide0_get_request(base) != IDE_REQ_RESET) break;
        usleep(10);
    }

    // Clear transfer state
    memset(&s->xfer, 0, sizeof(s->xfer));
    s->cdrom_state = CDROM_STATE_IDLE;
}
