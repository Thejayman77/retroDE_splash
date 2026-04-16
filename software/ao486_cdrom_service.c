// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
#define _GNU_SOURCE
// ============================================================================
// ao486_cdrom_service.c — ATAPI CD-ROM Service for ao486 Backend
// ============================================================================
// Handles secondary IDE channel (ATAPI) for CD-ROM emulation.
// SCSI commands: TEST UNIT READY, REQUEST SENSE, INQUIRY, READ CAPACITY,
// READ(10), MODE SENSE(10), READ TOC, START/STOP, PREVENT/ALLOW.
// ============================================================================

#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "ao486_backend.h"

// ---------------------------------------------------------------
// Channel-generic IDE helpers (secondary channel)
// ---------------------------------------------------------------
static void ide_read_cmd_ch(volatile uint8_t *base, uint16_t chan, struct ide_cmd *cmd)
{
    for (int i = 0; i < 6; i++)
        cmd->reg[i] = mgmt_read_reg(base, IDE_CH_REG(chan, i));
    cmd->features     = (cmd->reg[0] >> 8) & 0xFF;
    cmd->sector_count = cmd->reg[1] & 0xFF;
    cmd->sector_num   = (cmd->reg[1] >> 8) & 0xFF;
    cmd->cylinder     = cmd->reg[2];
    cmd->drv_head     = cmd->reg[5] & 0xFF;
    cmd->command      = (cmd->reg[5] >> 8) & 0xFF;
    cmd->is_lba       = (cmd->drv_head >> 6) & 1;
    cmd->lba          = 0;
}

static void ide_write_buffer_ch(volatile uint8_t *base, uint16_t chan, const uint8_t *data)
{
    const uint16_t *w = (const uint16_t *)data;
    for (int i = 0; i < 256; i++)
        mgmt_write_reg(base, IDE_CH_REG(chan, 15), w[i]);
}

static void ide_read_buffer_ch(volatile uint8_t *base, uint16_t chan, uint8_t *data)
{
    uint16_t *w = (uint16_t *)data;
    for (int i = 0; i < 256; i++)
        w[i] = mgmt_read_reg(base, IDE_CH_REG(chan, 15));
}

static void ide_set_regs_ch(volatile uint8_t *base, uint16_t chan,
                             uint8_t io_size, uint8_t error,
                             uint8_t sector_count, uint8_t sector_num,
                             uint16_t cylinder, uint8_t drv_head,
                             uint16_t pkt_io_size, uint8_t status_byte)
{
    mgmt_write_reg(base, IDE_CH_REG(chan, 0), ((uint16_t)error << 8) | io_size);
    mgmt_write_reg(base, IDE_CH_REG(chan, 1), ((uint16_t)sector_num << 8) | sector_count);
    mgmt_write_reg(base, IDE_CH_REG(chan, 2), cylinder);
    mgmt_write_reg(base, IDE_CH_REG(chan, 3), 0x0000);
    mgmt_write_reg(base, IDE_CH_REG(chan, 4), pkt_io_size);
    mgmt_write_reg(base, IDE_CH_REG(chan, 5), ((uint16_t)status_byte << 8) | drv_head);
}

// ---------------------------------------------------------------
// ATAPI helpers
// ---------------------------------------------------------------
static void atapi_abort(volatile uint8_t *base)
{
    ide_set_regs_ch(base, IDE_SECONDARY, 0x01, 0x04, 0, 0, 0xEB14, 0x00, 0, 0x41);
    mgmt_write_reg(base, IDE_CH_REG(IDE_SECONDARY, 5), IDE_ST_DRDY | IDE_ST_ERR | IDE_ST_IRQ);
}

// ATAPI data phase status: DRDY|DSC|DRQ|FAST_READ|IRQ = 0x7C
// (matches old ao486_loader.c atapi_send_data)
#define ATAPI_DATA_STATUS  0x7C

static void atapi_send_data(volatile uint8_t *base, const uint8_t *data,
                             int byte_count)
{
    uint8_t buf[512];
    memset(buf, 0, sizeof(buf));
    if (byte_count > 512) byte_count = 512;
    memcpy(buf, data, byte_count);

    int words = (byte_count + 1) / 2;

    // io_size=0x80 triggers blk_size[15] (reg4 override path in ide.v)
    // interrupt_reason = 0x02 (I/O, data to host)
    ide_set_regs_ch(base, IDE_SECONDARY, 0x80, 0x00,
                     0x02, 0x00,
                     (uint16_t)(byte_count & 0xFFFF), 0x00,
                     (uint16_t)words,
                     ATAPI_DATA_STATUS);

    // Write exact word count — NOT full 256-word buffer
    const uint16_t *w = (const uint16_t *)buf;
    for (int i = 0; i < words; i++)
        mgmt_write_reg(base, IDE_CH_REG(IDE_SECONDARY, 15), w[i]);
}

static void atapi_check_condition(volatile uint8_t *base, struct cdrom_drive *cd,
                                    uint8_t key, uint8_t asc, uint8_t ascq)
{
    cd->sense_key = key;
    cd->asc = asc;
    cd->ascq = ascq;
    // error register: sense_key << 4 (NOT ABRT=0x04)
    mgmt_write_reg(base, IDE_CH_REG(IDE_SECONDARY, 0), ((uint16_t)(key << 4) << 8) | 0x01);
    mgmt_write_reg(base, IDE_CH_REG(IDE_SECONDARY, 1), 0x0003);  // I/O=1, C/D=1
    mgmt_write_reg(base, IDE_CH_REG(IDE_SECONDARY, 2), 0x0000);
    mgmt_write_reg(base, IDE_CH_REG(IDE_SECONDARY, 3), 0x0000);
    mgmt_write_reg(base, IDE_CH_REG(IDE_SECONDARY, 4), 0x0000);
    mgmt_write_reg(base, IDE_CH_REG(IDE_SECONDARY, 5), IDE_ST_DRDY | IDE_ST_ERR | IDE_ST_IRQ);
}

static void atapi_complete_ok(volatile uint8_t *base)
{
    ide_set_regs_ch(base, IDE_SECONDARY, 0x01, 0x00,
                     0x03, 0x00, 0x0000, 0x00, 0, 0x50);
    mgmt_write_reg(base, IDE_CH_REG(IDE_SECONDARY, 5), IDE_ST_DRDY | IDE_ST_DSC | IDE_ST_IRQ);
}

// ---------------------------------------------------------------
// Public: init secondary channel
// ---------------------------------------------------------------
void ao486_cdrom_init_secondary(ao486_session_t *s)
{
    volatile uint8_t *base = s->base;
    if (s->cdrom.fp) {
        mgmt_write_reg(base, IDE_CH_REG(IDE_SECONDARY, 6), 0x0009);
        mgmt_write_reg(base, IDE_CH_REG(IDE_SECONDARY, 0), 0x0001);
        mgmt_write_reg(base, IDE_CH_REG(IDE_SECONDARY, 1), 0x0101);
        mgmt_write_reg(base, IDE_CH_REG(IDE_SECONDARY, 2), 0xEB14);
        mgmt_write_reg(base, IDE_CH_REG(IDE_SECONDARY, 5), IDE_ST_DRDY | IDE_ST_DSC);
        printf("ao486: CDROM secondary initialized (ATAPI 0xEB14)\n");
    } else {
        mgmt_write_reg(base, IDE_CH_REG(IDE_SECONDARY, 6), 0x0008);
        mgmt_write_reg(base, IDE_CH_REG(IDE_SECONDARY, 5), IDE_ST_DRDY | IDE_ST_DSC);
        printf("ao486: CDROM secondary cleared\n");
    }
    s->cdrom_state = CDROM_STATE_IDLE;
}

// ---------------------------------------------------------------
// Public: handle new command on secondary channel
// ---------------------------------------------------------------
void ao486_cdrom_handle_new_command(ao486_session_t *s)
{
    volatile uint8_t *base = s->base;
    struct ide_cmd cmd;
    ide_read_cmd_ch(base, IDE_SECONDARY, &cmd);

    switch (cmd.command) {
    case ATA_CMD_IDENTIFY:  // 0xEC — ATAPI devices reject this
        atapi_abort(base);
        break;

    case ATA_CMD_IDENTIFY_PKT: {  // 0xA1 — IDENTIFY PACKET DEVICE
        if (!s->cdrom.fp) { atapi_abort(base); break; }
        // Buffer first (BSY holds off CPU), then regs with LAST_READ
        ide_write_buffer_ch(base, IDE_SECONDARY, (const uint8_t *)s->cdrom.identify);
        ide_set_regs_ch(base, IDE_SECONDARY, 0x01, 0x00,
                         0, 1, 0x0000, 0xA0, 0,
                         0x5E);  // DRDY|DSC|DRQ|IRQ|LAST_READ
        break;
    }

    case ATA_CMD_PACKET: {  // 0xA0 — request CDB
        if (!s->cdrom.fp) { atapi_abort(base); break; }
        // blk_size trick: reg0 io_size=0x80 → blk_size[15], reg4 = 6 words
        mgmt_write_reg(base, IDE_CH_REG(IDE_SECONDARY, 0), ((uint16_t)0x00 << 8) | 0x80);
        mgmt_write_reg(base, IDE_CH_REG(IDE_SECONDARY, 4), 0x0006);
        // Interrupt reason: C/D=1, I/O=0 (command transfer to device)
        mgmt_write_reg(base, IDE_CH_REG(IDE_SECONDARY, 1), 0x0001);
        mgmt_write_reg(base, IDE_CH_REG(IDE_SECONDARY, 2), 0x0000);
        mgmt_write_reg(base, IDE_CH_REG(IDE_SECONDARY, 3), 0x0000);
        // Status: DRQ only (no IRQ per ATAPI spec)
        mgmt_write_reg(base, IDE_CH_REG(IDE_SECONDARY, 5), IDE_ST_DRQ);
        s->cdrom_state = CDROM_STATE_RECV_CDB;
        break;
    }

    case ATA_CMD_SET_FEATURES:
    case ATA_CMD_IDLE_IMMEDIATE:
        mgmt_write_reg(base, IDE_CH_REG(IDE_SECONDARY, 5), IDE_ST_DRDY | IDE_ST_IRQ);
        break;

    default:
        atapi_abort(base);
        break;
    }
}

// ---------------------------------------------------------------
// Public: handle data transfer on secondary channel
// ---------------------------------------------------------------
void ao486_cdrom_handle_data_xfer(ao486_session_t *s)
{
    volatile uint8_t *base = s->base;

    if (s->cdrom_state == CDROM_STATE_RECV_CDB) {
        // Read 12-byte CDB (6 words) from buffer — NOT a full 256-word read
        uint8_t cdb[12];
        uint16_t cdb_words[6];
        for (int i = 0; i < 6; i++)
            cdb_words[i] = mgmt_read_reg(base, IDE_CH_REG(IDE_SECONDARY, 15));
        memcpy(cdb, cdb_words, 12);

        uint8_t opcode = cdb[0];

        switch (opcode) {
        case 0x00: // TEST UNIT READY
            if (s->cdrom.medium_present)
                atapi_complete_ok(base);
            else {
                atapi_check_condition(base, &s->cdrom, 0x02, 0x3A, 0x00);
            }
            break;

        case 0x03: { // REQUEST SENSE
            uint8_t resp[18];
            memset(resp, 0, sizeof(resp));
            resp[0] = 0x70;
            resp[2] = s->cdrom.sense_key;
            resp[7] = 10;
            resp[12] = s->cdrom.asc;
            resp[13] = s->cdrom.ascq;
            int alloc_rs = cdb[4];
            if (alloc_rs == 0) alloc_rs = 18;  // SCSI default
            int len = alloc_rs < 18 ? alloc_rs : 18;
            atapi_send_data(base, resp, len);
            s->cdrom.sense_key = 0; s->cdrom.asc = 0; s->cdrom.ascq = 0;
            s->cdrom_state = CDROM_STATE_SHORT_RESP;
            break;
        }

        case 0x12: { // INQUIRY
            uint8_t resp[36];
            memset(resp, 0, sizeof(resp));
            resp[0] = 0x05;
            resp[1] = 0x80;
            resp[2] = 0x02;  // SPC (SCSI-2), matches old code
            resp[3] = 0x02;  // response data format, matches old code
            resp[4] = 31;
            memcpy(&resp[8],  "ao486   ", 8);
            memcpy(&resp[16], "Virtual CD-ROM  ", 16);
            memcpy(&resp[32], "1.0 ", 4);
            int alloc_inq = ((int)cdb[3] << 8) | cdb[4];
            if (alloc_inq == 0) alloc_inq = 36;  // SCSI default
            int len = alloc_inq < 36 ? alloc_inq : 36;
            atapi_send_data(base, resp, len);
            s->cdrom_state = CDROM_STATE_SHORT_RESP;
            break;
        }

        case 0x25: { // READ CAPACITY
            if (!s->cdrom.medium_present) {
                atapi_check_condition(base, &s->cdrom, 0x02, 0x3A, 0);
                break;
            }
            uint8_t resp[8];
            uint32_t last = s->cdrom.total_sectors - 1;
            resp[0] = (last >> 24) & 0xFF;
            resp[1] = (last >> 16) & 0xFF;
            resp[2] = (last >> 8) & 0xFF;
            resp[3] = last & 0xFF;
            resp[4] = 0; resp[5] = 0; resp[6] = 0x08; resp[7] = 0x00;
            atapi_send_data(base, resp, 8);
            s->cdrom_state = CDROM_STATE_SHORT_RESP;
            break;
        }

        case 0x28: { // READ(10)
            if (!s->cdrom.medium_present || !s->cdrom.fp) {
                atapi_check_condition(base, &s->cdrom, 0x02, 0x3A, 0);
                break;
            }
            uint32_t lba = ((uint32_t)cdb[2] << 24) | ((uint32_t)cdb[3] << 16) |
                           ((uint32_t)cdb[4] << 8) | cdb[5];
            uint16_t count = ((uint16_t)cdb[7] << 8) | cdb[8];
            if (count == 0) { atapi_complete_ok(base); break; }
            if (lba + count > s->cdrom.total_sectors) {
                atapi_check_condition(base, &s->cdrom, 0x05, 0x21, 0);
                break;
            }
            // Set up multi-sector read — send first 512-byte chunk,
            // remaining chunks delivered via DATA_XFER callbacks
            s->cdrom_xfer.lba = lba;
            s->cdrom_xfer.sectors_left = count;
            s->cdrom_state = CDROM_STATE_SEND_DATA;
            // Fall through to send first chunk immediately
            // (cdrom_send_next_chunk handles the read + buffer write)
            goto send_cdrom_chunk;
        }

        case 0x1E: // PREVENT/ALLOW MEDIUM REMOVAL
        case 0x1B: // START/STOP UNIT
            atapi_complete_ok(base);
            break;

        case 0x5A: { // MODE SENSE(10)
            int alloc_len = ((int)cdb[7] << 8) | cdb[8];
            int page_code = cdb[2] & 0x3F;
            uint8_t resp[40];
            memset(resp, 0, sizeof(resp));

            if (page_code == 0x2A || page_code == 0x3F) {
                int hdr_len = 8, page_len = 20;
                int total = hdr_len + page_len;
                resp[0] = ((total - 2) >> 8) & 0xFF;
                resp[1] = (total - 2) & 0xFF;
                resp[hdr_len + 0] = 0x2A;
                resp[hdr_len + 1] = page_len - 2;
                resp[hdr_len + 2] = 0x01;  // read CD-R
                int send_len = alloc_len < total ? alloc_len : total;
                atapi_send_data(base, resp, send_len);
                s->cdrom_state = CDROM_STATE_SHORT_RESP;
            } else {
                atapi_check_condition(base, &s->cdrom, 0x05, 0x24, 0);
            }
            break;
        }

        case 0x43: { // READ TOC
            if (!s->cdrom.medium_present) {
                atapi_check_condition(base, &s->cdrom, 0x02, 0x3A, 0);
                break;
            }
            int alloc_len = ((int)cdb[7] << 8) | cdb[8];
            int format = cdb[2] & 0x0F;

            if (format == 0) {
                // Standard TOC with lead-out
                uint8_t toc[20];
                memset(toc, 0, sizeof(toc));
                toc[0] = 0; toc[1] = 18;
                toc[2] = 1; toc[3] = 1;
                toc[5] = 0x14; toc[6] = 1;  // track 1, data
                // Lead-out (track 0xAA)
                toc[13] = 0x14; toc[14] = 0xAA;
                uint32_t lo = s->cdrom.total_sectors;
                toc[16] = (lo >> 24) & 0xFF;
                toc[17] = (lo >> 16) & 0xFF;
                toc[18] = (lo >> 8) & 0xFF;
                toc[19] = lo & 0xFF;
                int send_len = alloc_len < 20 ? alloc_len : 20;
                atapi_send_data(base, toc, send_len);
                s->cdrom_state = CDROM_STATE_SHORT_RESP;
            } else if (format == 1) {
                // Session info
                uint8_t sess[12];
                memset(sess, 0, sizeof(sess));
                sess[0] = 0; sess[1] = 10;
                sess[2] = 1; sess[3] = 1;
                sess[5] = 0x14; sess[6] = 1;
                int send_len = alloc_len < 12 ? alloc_len : 12;
                atapi_send_data(base, sess, send_len);
                s->cdrom_state = CDROM_STATE_SHORT_RESP;
            } else {
                atapi_check_condition(base, &s->cdrom, 0x05, 0x24, 0);
            }
            break;
        }

        default:
            printf("ao486: CDROM unsupported SCSI opcode 0x%02X\n", opcode);
            atapi_check_condition(base, &s->cdrom, 0x05, 0x20, 0);
            break;
        }

        // Commands that set their own state (SEND_DATA, SHORT_RESP) already did so.
        // Everything else (no-data commands, errors) returns to IDLE.
        if (s->cdrom_state == CDROM_STATE_RECV_CDB)
            s->cdrom_state = CDROM_STATE_IDLE;
        return;
    }

    if (s->cdrom_state == CDROM_STATE_SEND_DATA) {
send_cdrom_chunk:
        // Send one 512-byte chunk from the current CD sector.
        // A 2048-byte CD sector = 4 x 512-byte buffer transfers.
        // We use a sub-chunk counter embedded in cdrom_xfer to track position.
        if (s->cdrom_xfer.sectors_left > 0 && s->cdrom.fp) {
            fseek(s->cdrom.fp, (off_t)s->cdrom_xfer.lba * 2048, SEEK_SET);
            size_t got = fread(s->cd_sector_buf, 1, 2048, s->cdrom.fp);
            if (got < 2048) memset(s->cd_sector_buf + got, 0, 2048 - got);

            s->cdrom_xfer.lba++;
            s->cdrom_xfer.sectors_left--;

            int is_last = (s->cdrom_xfer.sectors_left == 0);

            // Send 2048 bytes as one ATAPI data phase (1024 words)
            // Status: ATAPI_DATA_STATUS = 0x7C (DRDY|DSC|DRQ|FAST_READ|IRQ)
            int words = 1024;
            ide_set_regs_ch(base, IDE_SECONDARY, 0x80, 0x00,
                             0x02, 0x00,
                             2048,  // byte count
                             0x00,
                             (uint16_t)words,
                             ATAPI_DATA_STATUS);  // DRDY|DSC|DRQ|FAST_READ|IRQ

            // Write 1024 words (2048 bytes) to buffer
            const uint16_t *w = (const uint16_t *)s->cd_sector_buf;
            for (int i = 0; i < 1024; i++)
                mgmt_write_reg(base, IDE_CH_REG(IDE_SECONDARY, 15), w[i]);

            if (is_last) {
                // Next DATA_XFER will send completion status
                s->cdrom_state = CDROM_STATE_SHORT_RESP;
            }
            // Stay in SEND_DATA otherwise — next DATA_XFER sends next sector
        } else {
            atapi_complete_ok(base);
            s->cdrom_state = CDROM_STATE_IDLE;
        }
        return;  // don't fall through to SHORT_RESP check
    }

    if (s->cdrom_state == CDROM_STATE_SHORT_RESP) {
        // Final DATA_XFER after last sector — send completion
        atapi_complete_ok(base);
        s->cdrom_state = CDROM_STATE_IDLE;
        return;
    }

    // Spurious DATA_XFER in IDLE state — ACK with DRDY
    if (s->cdrom_state == CDROM_STATE_IDLE) {
        mgmt_write_reg(base, IDE_CH_REG(IDE_SECONDARY, 5), IDE_ST_DRDY);
        return;
    }
}

// ---------------------------------------------------------------
// Public: handle reset on secondary channel
// ---------------------------------------------------------------
void ao486_cdrom_handle_reset(ao486_session_t *s)
{
    ao486_cdrom_init_secondary(s);
}
