// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
#define _GNU_SOURCE
// ============================================================================
// ao486_fdd_service.c — Floppy Drive Service for ao486 Backend
// ============================================================================

#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "ao486_backend.h"

void ao486_fdd_handle_request(ao486_session_t *s)
{
    volatile uint8_t *base = s->base;
    uint8_t buf[512];

    uint16_t info = mgmt_read_reg(base, FDD0_REG(0));
    uint32_t req = fdd0_get_request(base);
    uint32_t sel = (info >> 15) & 1u;
    uint32_t sector = info & 0x7FFFu;

    struct floppy_drive *drv = sel ? &s->fdd_b : &s->fdd_a;
    uint16_t fdd_reg = sel ? 0xF280 : 0xF200;

    if (!drv->fp) {
        // Drive not present — ack the request
        if (req == 1) {
            memset(buf, 0, sizeof(buf));
            for (int i = 0; i < 512; i++)
                mgmt_write_reg(base, fdd_reg | 0xF, buf[i]);
        } else if (req == 2) {
            for (int i = 0; i < 512; i++)
                (void)mgmt_read_reg(base, fdd_reg | 0xF);
        }
        return;
    }

    if (sector >= drv->total_sectors)
        sector = drv->total_sectors ? (drv->total_sectors - 1) : 0;

    if (req == 1) {
        // Read
        memset(buf, 0, sizeof(buf));
        fseek(drv->fp, (off_t)sector * 512, SEEK_SET);
        size_t got = fread(buf, 1, sizeof(buf), drv->fp);
        if (got < sizeof(buf))
            memset(buf + got, 0, sizeof(buf) - got);
        for (int i = 0; i < 512; i++)
            mgmt_write_reg(base, fdd_reg | 0xF, buf[i]);
    } else if (req == 2) {
        // Write
        for (int i = 0; i < 512; i++)
            buf[i] = (uint8_t)mgmt_read_reg(base, fdd_reg | 0xF);
        if (!drv->read_only) {
            fseek(drv->fp, (off_t)sector * 512, SEEK_SET);
            if (fwrite(buf, 1, sizeof(buf), drv->fp) != sizeof(buf))
                fprintf(stderr, "ao486: FDD%u write error at sector %u\n", sel, sector);
            fflush(drv->fp);
        }
    } else {
        fprintf(stderr, "ao486: FDD%u unexpected request %u — ACK to clear\n", sel, req);
        // ACK: if bit 0 set (read direction), write zeros to data reg.
        // If bit 1 set (write direction), read data reg to drain.
        // For unknown value 3 (both bits), do both to be safe.
        if (req & 1) {
            memset(buf, 0, sizeof(buf));
            for (int i = 0; i < 512; i++)
                mgmt_write_reg(base, fdd_reg | 0xF, buf[i]);
        }
        if (req & 2) {
            for (int i = 0; i < 512; i++)
                (void)mgmt_read_reg(base, fdd_reg | 0xF);
        }
    }
}
