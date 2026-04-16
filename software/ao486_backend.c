// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
#define _GNU_SOURCE
// ============================================================================
// ao486_backend.c — ao486 Session Backend for retrodesd (vtable + lifecycle)
// ============================================================================
// Implements session_backend_t for the ao486 x86 PC core.
// Service logic split across:
//   ao486_ide_service.c, ao486_fdd_service.c, ao486_cdrom_service.c,
//   ao486_cmos.c, ao486_bios_load.c, ao486_osd.c
// All share ao486_session_t via ao486_backend.h.
// ============================================================================

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// IMPORTANT: bridge_common.h pulls in input_common.h which defines OSD
// offsets for the common ABI (0x100+). We need to include it FIRST so
// that ao486_backend.h → ao486_defs.h can override those defines with
// the legacy ao486 OSD map (0x400+).
#include "bridge_common.h"
#include "ao486_backend.h"

// ---------------------------------------------------------------
// Lookup tables (const, shared across files via extern in header)
// ---------------------------------------------------------------
const struct boot_combo boot_combos[NUM_BOOT_COMBOS] = {
    { 2, 1, "HDD, Floppy"  },
    { 1, 2, "Floppy, HDD"  },
    { 2, 0, "HDD only"     },
    { 1, 0, "Floppy only"  },
    { 3, 2, "CDROM, HDD"   },
};

const struct cpu_speed_opt cpu_speed_options[NUM_CPU_SPEEDS] = {
    { 0, "Turbo (90 MHz)" },
    { 1, "Slow (15 MHz)"  },
    { 2, "Medium (30 MHz)" },
    { 3, "Fast (56 MHz)"  },
};

const struct video_mode_opt video_output_options[NUM_VIDEO_MODES] = {
    { 0, "720p"  },
    { 1, "1080p" },
};

// ---------------------------------------------------------------
// Lifecycle: init
// ---------------------------------------------------------------
static void *ao486_init(volatile uint8_t *base, const core_entry_t *entry)
{
    ao486_session_t *s = calloc(1, sizeof(*s));
    if (!s) return NULL;

    s->base = base;
    s->manifest = entry;
    s->tile32 = (volatile uint32_t *)(base + OSD_TILE_OFF);

    cmd_queue_init(&s->cmd_q);
    ao486_init_ps2_keymap(s);

    // Load config if path specified
    if (entry->config[0])
        ao486_osd_load_config(s);

    printf("ao486: session initialized\n");
    return s;
}

// ---------------------------------------------------------------
// Lifecycle: start (called with service thread NOT yet running)
// ---------------------------------------------------------------
static int ao486_start(void *session)
{
    ao486_session_t *s = (ao486_session_t *)session;

    // NOTE: Do NOT assert reset here. The old standalone loader never does
    // before BIOS load, and asserting reset prevents EMIF calibration from
    // completing. ao486_load_bios() manages ROM_LOADED (which switches the
    // EMIF mux) and leaves RESET alone. Reset is asserted later, just before
    // releasing it at the end of start() via the reset_pending flag.

    // Load BIOS files
    if (ao486_load_bios(s) != 0) {
        fprintf(stderr, "ao486: BIOS load failed\n");
        return -1;
    }

    // NOW assert reset, after BIOS is loaded and CFG1 is fully configured
    bridge_set_reset(s->base, 1);

    // Open drives from config paths.
    // IDE0, IDE1, and floppy A are boot-critical — hard-fail if path set but open fails.
    // Floppy B and CD-ROM are optional — warn and continue.
    if (s->ide0_path[0]) {
        if (ao486_open_ide_image(s->ide0_path, &s->ide0) != 0) {
            fprintf(stderr, "ao486: FATAL — could not open IDE0 '%s'\n", s->ide0_path);
            return -1;
        }
    }
    if (s->ide1_path[0]) {
        if (ao486_open_ide_image(s->ide1_path, &s->ide1) != 0) {
            fprintf(stderr, "ao486: FATAL — could not open IDE1 '%s'\n", s->ide1_path);
            return -1;
        }
    }
    if (s->floppy_a_path[0]) {
        if (ao486_open_floppy_image(s->floppy_a_path, &s->fdd_a) != 0) {
            fprintf(stderr, "ao486: FATAL — could not open floppy A '%s'\n", s->floppy_a_path);
            return -1;
        }
    }
    if (s->floppy_b_path[0]) {
        if (ao486_open_floppy_image(s->floppy_b_path, &s->fdd_b) != 0)
            fprintf(stderr, "ao486: warning — could not open floppy B '%s'\n", s->floppy_b_path);
    }
    if (s->cdrom_path[0]) {
        if (ao486_open_cdrom_image(s->cdrom_path, &s->cdrom) != 0)
            fprintf(stderr, "ao486: warning — could not open CD-ROM '%s'\n", s->cdrom_path);
    }

    // Configure drives + CMOS + RTC + boot order
    ao486_init_drives_and_cmos(s);

    // Open keyboard devices. Gamepad handling is owned by input_daemon
    // (post-Phase-A) — ao486 no longer reads gamepads locally.
    ao486_keyboard_open_devices(s);

    // Reset stays held — released on first poll() after service thread starts
    s->reset_pending = 1;
    printf("ao486: core staged (reset held)\n");

    return 0;
}

// ---------------------------------------------------------------
// Lifecycle: poll (service thread, tight loop)
// ---------------------------------------------------------------
static int ao486_poll(void *session)
{
    ao486_session_t *s = (ao486_session_t *)session;

    // Release reset on first poll — full reconfigure sequence matching
    // ao486_loader.c reconfigure_ide_and_floppy_after_reset + combined_service_loop
    if (s->reset_pending) {
        bridge_set_reset(s->base, 0);
        s->reset_pending = 0;
        printf("ao486: reset released (service thread active)\n");

        // Wait for ao486 CPU to come out of reset
        volatile uint32_t *diag = (volatile uint32_t *)(s->base + CPU_RESET_DIAG_OFF);
        for (int i = 0; i < 1000; i++) {
            if ((*diag >> 3) & 1) break;
            usleep(1000);
        }

        // Wait for management bus idle
        volatile uint32_t *mgmt_st = (volatile uint32_t *)(s->base + MGMT_STATUS_OFF);
        for (int i = 0; i < 2000; i++) {
            if ((*mgmt_st & 3u) == 0) break;
            usleep(1000);
        }

        // Re-assert IDE drive presence + ATA signature
        if (s->ide0.fp || s->ide1.fp) {
            mgmt_write_reg(s->base, IDE0_REG(6), 0x0099);
            mgmt_write_reg(s->base, IDE0_REG(0), 0x0001);
            mgmt_write_reg(s->base, IDE0_REG(1), 0x0101);
            mgmt_write_reg(s->base, IDE0_REG(2), 0x0000);
            ao486_init_cmos_hdd(s->base, &s->ide0, &s->ide1);
        } else {
            mgmt_write_reg(s->base, IDE0_REG(6), 0x0088);
        }

        ao486_init_cmos_memory(s->base);

        // Reconfigure floppies
        if (s->fdd_a.fp)
            ao486_configure_floppy_drive(s->base, &s->fdd_a, 0);
        else
            mgmt_write_reg(s->base, FDD0_REG(0), 0);
        if (s->fdd_b.fp)
            ao486_configure_floppy_drive(s->base, &s->fdd_b, 1);
        else
            mgmt_write_reg(s->base, FDD1_REG(0), 0);
        ao486_init_cmos_floppy(s->base, &s->fdd_a, &s->fdd_b);

        // Reinit CD-ROM secondary channel
        ao486_cdrom_init_secondary(s);

        // Refresh RTC + boot order
        ao486_set_rtc_from_system(s->base);
        ao486_apply_boot_order(s->base, s->boot_order);

        // ACK any pending hw-reset with 10µs poll intervals
        // (matches old reconfigure_ide_and_floppy_after_reset)
        if (ide0_get_request(s->base) == IDE_REQ_RESET) {
            for (int i = 0; i < 2000; i++) {
                mgmt_write_reg(s->base, IDE0_REG(5), IDE_ST_DRDY | IDE_ST_DSC);
                usleep(10);
                if (ide0_get_request(s->base) != IDE_REQ_RESET) break;
                usleep(10);
            }
        }

        // Secondary channel (CD-ROM): ACK reset with ATAPI reinit
        if (ide1_get_request(s->base) == IDE_REQ_RESET) {
            for (int i = 0; i < 2000; i++) {
                ao486_cdrom_init_secondary(s);
                usleep(10);
                if (ide1_get_request(s->base) != IDE_REQ_RESET) break;
                usleep(10);
            }
        }

        // Clear any stale transfer state
        memset(&s->xfer, 0, sizeof(s->xfer));
        s->cdrom_state = CDROM_STATE_IDLE;
    }

    // Helper: abort any in-flight IDE transfer with an error to the guest
    #define FENCE_IDE_XFER(s_) do { \
        if ((s_)->xfer.drv && (s_)->xfer.sectors_left > 0) { \
            fprintf(stderr, "ao486: aborting in-flight IDE %s (lba=%u left=%d)\n", \
                    (s_)->xfer.is_write ? "WRITE" : "READ", \
                    (s_)->xfer.lba, (s_)->xfer.sectors_left); \
            mgmt_write_reg((s_)->base, IDE0_REG(0), 0x0401); /* error=ABRT */ \
            mgmt_write_reg((s_)->base, IDE0_REG(5), \
                           IDE_ST_DRDY | IDE_ST_ERR | IDE_ST_IRQ | (s_)->xfer.drv_head); \
        } \
        memset(&(s_)->xfer, 0, sizeof((s_)->xfer)); \
    } while (0)

    // Returns 1 if an abort was sent (caller should defer reinit), 0 if was idle
    #define FENCE_CDROM_XFER(s_, aborted_) do { \
        (aborted_) = 0; \
        if ((s_)->cdrom_state != CDROM_STATE_IDLE) { \
            fprintf(stderr, "ao486: aborting in-flight CDROM (state=%d)\n", (s_)->cdrom_state); \
            (s_)->cdrom.sense_key = 0x04; (s_)->cdrom.asc = 0x00; (s_)->cdrom.ascq = 0x00; \
            mgmt_write_reg((s_)->base, IDE_CH_REG(IDE_SECONDARY, 0), \
                           ((uint16_t)(0x04 << 4) << 8) | 0x01); \
            mgmt_write_reg((s_)->base, IDE_CH_REG(IDE_SECONDARY, 1), 0x0003); \
            mgmt_write_reg((s_)->base, IDE_CH_REG(IDE_SECONDARY, 2), 0x0000); \
            mgmt_write_reg((s_)->base, IDE_CH_REG(IDE_SECONDARY, 3), 0x0000); \
            mgmt_write_reg((s_)->base, IDE_CH_REG(IDE_SECONDARY, 4), 0x0000); \
            mgmt_write_reg((s_)->base, IDE_CH_REG(IDE_SECONDARY, 5), \
                           IDE_ST_DRDY | IDE_ST_ERR | IDE_ST_IRQ); \
            (aborted_) = 1; \
        } \
        (s_)->cdrom_state = CDROM_STATE_IDLE; \
        memset(&(s_)->cdrom_xfer, 0, sizeof((s_)->cdrom_xfer)); \
    } while (0)

    // Track whether a CDROM abort was issued this cycle — skip secondary
    // channel polling to avoid overwriting the CHECK CONDITION status.
    int cdrom_abort_this_cycle = 0;

    // Drain command queue from main thread
    cmd_entry_t cmd;
    while (cmd_queue_pop(&s->cmd_q, &cmd)) {
        switch (cmd.type) {
        case CMD_MOUNT_MEDIA: {
            printf("ao486: mount %s fd=%d\n", cmd.slot, cmd.fd);
            int mount_read_only = 0;
            FILE *new_fp = fdopen(cmd.fd, "r+b");
            if (!new_fp) {
                new_fp = fdopen(cmd.fd, "rb");
                mount_read_only = 1;
            }
            if (!new_fp) { close(cmd.fd); break; }

            if (strcmp(cmd.slot, "ide0") == 0) {
                // Validate BEFORE closing old image
                if (mount_read_only) {
                    fprintf(stderr, "ao486: IDE0 image must be writable\n");
                    fclose(new_fp); goto mount_done;
                }
                fseek(new_fp, 0, SEEK_END);
                long sz = ftell(new_fp); fseek(new_fp, 0, SEEK_SET);
                if (sz <= 0 || (sz & 511) != 0) {
                    fprintf(stderr, "ao486: IDE0 image invalid size %ld\n", sz);
                    fclose(new_fp); goto mount_done;
                }
                // Valid — now swap
                if (s->ide0.fp) fclose(s->ide0.fp);
                memset(&s->ide0, 0, sizeof(s->ide0));
                s->ide0.fp = new_fp;
                s->ide0.total_sectors = (uint32_t)(sz / 512);
                s->ide0.spt = 63; s->ide0.heads = 16;
                s->ide0.cylinders = s->ide0.total_sectors / (63 * 16);
                if (!s->ide0.cylinders) s->ide0.cylinders = 1;
                ao486_build_identify(&s->ide0);
                FENCE_IDE_XFER(s);
                mgmt_write_reg(s->base, IDE0_REG(6), 0x0099);
                ao486_init_cmos_hdd(s->base, &s->ide0, &s->ide1);
            } else if (strcmp(cmd.slot, "ide1") == 0) {
                if (mount_read_only) {
                    fprintf(stderr, "ao486: IDE1 image must be writable\n");
                    fclose(new_fp); goto mount_done;
                }
                fseek(new_fp, 0, SEEK_END);
                long sz = ftell(new_fp); fseek(new_fp, 0, SEEK_SET);
                if (sz <= 0 || (sz & 511) != 0) {
                    fprintf(stderr, "ao486: IDE1 image invalid size %ld\n", sz);
                    fclose(new_fp); goto mount_done;
                }
                if (s->ide1.fp) fclose(s->ide1.fp);
                memset(&s->ide1, 0, sizeof(s->ide1));
                s->ide1.fp = new_fp;
                s->ide1.total_sectors = (uint32_t)(sz / 512);
                s->ide1.spt = 63; s->ide1.heads = 16;
                s->ide1.cylinders = s->ide1.total_sectors / (63 * 16);
                if (!s->ide1.cylinders) s->ide1.cylinders = 1;
                ao486_build_identify(&s->ide1);
                FENCE_IDE_XFER(s);
                mgmt_write_reg(s->base, IDE0_REG(6), 0x0099);
                ao486_init_cmos_hdd(s->base, &s->ide0, &s->ide1);
            } else if (strcmp(cmd.slot, "cdrom") == 0) {
                // Validate before closing old
                fseek(new_fp, 0, SEEK_END);
                long sz = ftell(new_fp); fseek(new_fp, 0, SEEK_SET);
                if (sz <= 0 || sz % 2048 != 0) {
                    fprintf(stderr, "ao486: CD-ROM image size %ld not a multiple of 2048\n", sz);
                    fclose(new_fp); goto mount_done;
                }
                // Valid — swap
                if (s->cdrom.fp) fclose(s->cdrom.fp);
                memset(&s->cdrom, 0, sizeof(s->cdrom));
                s->cdrom.fp = new_fp;
                s->cdrom.total_sectors = (uint32_t)(sz / 2048);
                s->cdrom.medium_present = 1;
                ao486_build_atapi_identify(&s->cdrom);
                { int aborted; FENCE_CDROM_XFER(s, aborted);
                  if (aborted) {
                      s->cdrom_reinit_pending = 2;
                      cdrom_abort_this_cycle = 1;
                  } else {
                      ao486_cdrom_init_secondary(s);
                  }
                }
            } else if (strcmp(cmd.slot, "fdd_a") == 0) {
                // Validate size before closing old
                fseek(new_fp, 0, SEEK_END);
                long sz = ftell(new_fp); fseek(new_fp, 0, SEEK_SET);
                struct floppy_drive tmp;
                memset(&tmp, 0, sizeof(tmp));
                switch (sz) {
                case 163840:  tmp.cylinders=40; tmp.heads=1; tmp.spt=8;  tmp.cmos_type=6; break;
                case 184320:  tmp.cylinders=40; tmp.heads=1; tmp.spt=9;  tmp.cmos_type=7; break;
                case 327680:  tmp.cylinders=40; tmp.heads=2; tmp.spt=8;  tmp.cmos_type=8; break;
                case 368640:  tmp.cylinders=40; tmp.heads=2; tmp.spt=9;  tmp.cmos_type=1; break;
                case 737280:  tmp.cylinders=80; tmp.heads=2; tmp.spt=9;  tmp.cmos_type=3; break;
                case 1228800: tmp.cylinders=80; tmp.heads=2; tmp.spt=15; tmp.cmos_type=2; break;
                case 1474560: tmp.cylinders=80; tmp.heads=2; tmp.spt=18; tmp.cmos_type=4; break;
                case 2949120: tmp.cylinders=80; tmp.heads=2; tmp.spt=36; tmp.cmos_type=5; break;
                default:
                    fprintf(stderr, "ao486: unsupported floppy A size %ld\n", sz);
                    fclose(new_fp); goto mount_done;
                }
                // Valid — swap
                if (s->fdd_a.fp) fclose(s->fdd_a.fp);
                s->fdd_a = tmp;
                s->fdd_a.fp = new_fp;
                s->fdd_a.total_sectors = (uint32_t)(sz / 512);
                s->fdd_a.read_only = mount_read_only;
                ao486_configure_floppy_drive(s->base, &s->fdd_a, 0);
                ao486_init_cmos_floppy(s->base, &s->fdd_a, &s->fdd_b);
            } else if (strcmp(cmd.slot, "fdd_b") == 0) {
                fseek(new_fp, 0, SEEK_END);
                long sz = ftell(new_fp); fseek(new_fp, 0, SEEK_SET);
                struct floppy_drive tmp;
                memset(&tmp, 0, sizeof(tmp));
                switch (sz) {
                case 163840:  tmp.cylinders=40; tmp.heads=1; tmp.spt=8;  tmp.cmos_type=6; break;
                case 184320:  tmp.cylinders=40; tmp.heads=1; tmp.spt=9;  tmp.cmos_type=7; break;
                case 327680:  tmp.cylinders=40; tmp.heads=2; tmp.spt=8;  tmp.cmos_type=8; break;
                case 368640:  tmp.cylinders=40; tmp.heads=2; tmp.spt=9;  tmp.cmos_type=1; break;
                case 737280:  tmp.cylinders=80; tmp.heads=2; tmp.spt=9;  tmp.cmos_type=3; break;
                case 1228800: tmp.cylinders=80; tmp.heads=2; tmp.spt=15; tmp.cmos_type=2; break;
                case 1474560: tmp.cylinders=80; tmp.heads=2; tmp.spt=18; tmp.cmos_type=4; break;
                case 2949120: tmp.cylinders=80; tmp.heads=2; tmp.spt=36; tmp.cmos_type=5; break;
                default:
                    fprintf(stderr, "ao486: unsupported floppy B size %ld\n", sz);
                    fclose(new_fp); goto mount_done;
                }
                if (s->fdd_b.fp) fclose(s->fdd_b.fp);
                s->fdd_b = tmp;
                s->fdd_b.fp = new_fp;
                s->fdd_b.total_sectors = (uint32_t)(sz / 512);
                s->fdd_b.read_only = mount_read_only;
                ao486_configure_floppy_drive(s->base, &s->fdd_b, 1);
                ao486_init_cmos_floppy(s->base, &s->fdd_a, &s->fdd_b);
            } else {
                fclose(new_fp);  // unknown slot
            }
mount_done:
            break;
        }
        case CMD_EJECT_MEDIA:
            printf("ao486: eject %s\n", cmd.slot);
            if (strcmp(cmd.slot, "ide0") == 0) {
                if (s->ide0.fp) fclose(s->ide0.fp);
                memset(&s->ide0, 0, sizeof(s->ide0));
                FENCE_IDE_XFER(s);
                if (!s->ide0.fp && !s->ide1.fp)
                    mgmt_write_reg(s->base, IDE0_REG(6), 0x0088);
                ao486_init_cmos_hdd(s->base, &s->ide0, &s->ide1);
            } else if (strcmp(cmd.slot, "ide1") == 0) {
                if (s->ide1.fp) fclose(s->ide1.fp);
                memset(&s->ide1, 0, sizeof(s->ide1));
                FENCE_IDE_XFER(s);
                if (!s->ide0.fp && !s->ide1.fp)
                    mgmt_write_reg(s->base, IDE0_REG(6), 0x0088);
                ao486_init_cmos_hdd(s->base, &s->ide0, &s->ide1);
            } else if (strcmp(cmd.slot, "cdrom") == 0) {
                { int aborted; FENCE_CDROM_XFER(s, aborted);
                  uint8_t sk = s->cdrom.sense_key;
                  uint8_t asc = s->cdrom.asc;
                  uint8_t ascq = s->cdrom.ascq;
                  if (s->cdrom.fp) fclose(s->cdrom.fp);
                  memset(&s->cdrom, 0, sizeof(s->cdrom));
                  s->cdrom.sense_key = sk;
                  s->cdrom.asc = asc;
                  s->cdrom.ascq = ascq;
                  if (aborted) {
                      s->cdrom_reinit_pending = 2;
                      cdrom_abort_this_cycle = 1;
                  } else
                      ao486_cdrom_init_secondary(s);
                }
            } else if (strcmp(cmd.slot, "fdd_a") == 0) {
                if (s->fdd_a.fp) fclose(s->fdd_a.fp);
                memset(&s->fdd_a, 0, sizeof(s->fdd_a));
                mgmt_write_reg(s->base, FDD0_REG(0), 0);
                ao486_init_cmos_floppy(s->base, &s->fdd_a, &s->fdd_b);
            } else if (strcmp(cmd.slot, "fdd_b") == 0) {
                if (s->fdd_b.fp) fclose(s->fdd_b.fp);
                memset(&s->fdd_b, 0, sizeof(s->fdd_b));
                mgmt_write_reg(s->base, FDD1_REG(0), 0);
                ao486_init_cmos_floppy(s->base, &s->fdd_a, &s->fdd_b);
            }
            break;
        case CMD_APPLY_CONFIG:
            printf("ao486: config %s=%s\n", cmd.key, cmd.value);
            break;
        case CMD_SHUTDOWN:
            return -1;  // signal service thread to exit
        default:
            break;
        }
    }

    // Pump keyboard events. Gamepad input comes in from input_daemon via
    // the shared osd_input owner — no local gamepad pump needed.
    ao486_keyboard_pump_events(s);

    // Poll IDE primary channel
    uint32_t ide_req = ide0_get_request(s->base);
    if (ide_req == IDE_REQ_NEW_CMD)
        ao486_ide_handle_new_command(s);
    else if (ide_req == IDE_REQ_DATA_XFER)
        ao486_ide_handle_data_xfer(s);
    else if (ide_req == IDE_REQ_RESET)
        ao486_ide_handle_reset(s);

    // Poll IDE secondary channel (CDROM)
    // Skip entirely on abort cycle. During reinit countdown, service NEW_CMD
    // and RESET (guest-initiated) but skip DATA_XFER (likely stale from the
    // aborted transfer — IDLE fallback would overwrite ERR with plain DRDY).
    uint32_t sec_req = IDE_REQ_IDLE;
    if (!cdrom_abort_this_cycle) {
        sec_req = ide1_get_request(s->base);
        if (sec_req == IDE_REQ_NEW_CMD)
            ao486_cdrom_handle_new_command(s);
        else if (sec_req == IDE_REQ_DATA_XFER && !s->cdrom_reinit_pending)
            ao486_cdrom_handle_data_xfer(s);
        else if (sec_req == IDE_REQ_RESET)
            ao486_cdrom_handle_reset(s);
    }

    // Deferred CDROM reinit — fires after secondary polling, only when
    // the secondary channel is idle. Guest commands during the countdown
    // are serviced normally above; reinit waits until quiescent.
    if (s->cdrom_reinit_pending > 0 && !cdrom_abort_this_cycle) {
        if (sec_req == IDE_REQ_IDLE) {
            s->cdrom_reinit_pending--;
            if (s->cdrom_reinit_pending == 0)
                ao486_cdrom_init_secondary(s);
        }
        // If secondary is busy, hold the countdown — don't reinit mid-command
    }

    // Poll floppy
    uint32_t fdd_req = fdd0_get_request(s->base);
    if (fdd_req)
        ao486_fdd_handle_request(s);

    // Idle backoff — matches old combined_service_loop 50µs sleep
    // Prevents 100% CPU when no device requests are pending
    if (ide_req == IDE_REQ_IDLE && sec_req == IDE_REQ_IDLE && !fdd_req)
        usleep(50);

    return 0;
}

// ---------------------------------------------------------------
// Lifecycle: stop
// ---------------------------------------------------------------
static void ao486_stop(void *session)
{
    ao486_session_t *s = (ao486_session_t *)session;

    bridge_set_reset(s->base, 1);

    // Drain leftover mount fds
    cmd_entry_t cmd;
    while (cmd_queue_pop(&s->cmd_q, &cmd)) {
        if (cmd.type == CMD_MOUNT_MEDIA && cmd.fd >= 0)
            close(cmd.fd);
    }

    // Close drives
    if (s->ide0.fp)  { fclose(s->ide0.fp);  s->ide0.fp = NULL; }
    if (s->ide1.fp)  { fclose(s->ide1.fp);  s->ide1.fp = NULL; }
    if (s->fdd_a.fp) { fclose(s->fdd_a.fp); s->fdd_a.fp = NULL; }
    if (s->fdd_b.fp) { fclose(s->fdd_b.fp); s->fdd_b.fp = NULL; }
    if (s->cdrom.fp) { fclose(s->cdrom.fp); s->cdrom.fp = NULL; }

    ao486_keyboard_close_devices(s);

    printf("ao486: core stopped\n");
}

// ---------------------------------------------------------------
// Lifecycle: destroy
// ---------------------------------------------------------------
static void ao486_destroy(void *session)
{
    ao486_session_t *s = (ao486_session_t *)session;
    // Safety net: close any drives that stop() didn't reach (e.g., start() failed mid-way)
    if (s->ide0.fp)  { fclose(s->ide0.fp);  s->ide0.fp = NULL; }
    if (s->ide1.fp)  { fclose(s->ide1.fp);  s->ide1.fp = NULL; }
    if (s->fdd_a.fp) { fclose(s->fdd_a.fp); s->fdd_a.fp = NULL; }
    if (s->fdd_b.fp) { fclose(s->fdd_b.fp); s->fdd_b.fp = NULL; }
    if (s->cdrom.fp) { fclose(s->cdrom.fp); s->cdrom.fp = NULL; }
    free(s);
}

// ---------------------------------------------------------------
// OSD callbacks (main thread)
// ---------------------------------------------------------------
static void ao486_osd_enter_cb(void *session)
{
    ao486_session_t *s = (ao486_session_t *)session;
    s->osd_state = AO486_OSD_MAIN;
    ao486_osd_init(s);
    ao486_osd_draw_main_menu(s);
}

static svr_request_t ao486_osd_action_cb(void *session, int action_row)
{
    ao486_session_t *s = (ao486_session_t *)session;
    return ao486_osd_handle_action(s, action_row);
}

static int ao486_osd_back_cb(void *session)
{
    ao486_session_t *s = (ao486_session_t *)session;
    return ao486_osd_handle_back(s);
}

static void ao486_osd_scroll_cb(void *session, int direction)
{
    ao486_session_t *s = (ao486_session_t *)session;
    ao486_osd_handle_scroll(s, direction);
}

static int ao486_mount_media_cb(void *session, const char *slot, int fd)
{
    ao486_session_t *s = (ao486_session_t *)session;
    return cmd_queue_push_mount(&s->cmd_q, slot, fd);
}

static void ao486_apply_config_cb(void *session, const char *key, const char *value)
{
    ao486_session_t *s = (ao486_session_t *)session;
    if (cmd_queue_push_config(&s->cmd_q, key, value) != 0)
        fprintf(stderr, "ao486: config queue full, dropped %s=%s\n", key, value);
}

static const session_visible_t *ao486_get_visible_cb(void *session)
{
    ao486_session_t *s = (ao486_session_t *)session;
    return &s->visible;
}

// ---------------------------------------------------------------
// Backend vtable (exported)
// ---------------------------------------------------------------
session_backend_t ao486_backend = {
    .name                 = "ao486",
    .needs_service_thread = 1,
    .owns_keyboard_evdev  = 1,
    // ao486 legacy OSD register map (0x400+) — new cores use the common
    // ABI at 0x100+. This is a compatibility shim, not the long-term model.
    .osd_ctrl_off         = 0x400,
    .osd_status_off       = 0x404,
    .osd_trigger_off      = 0x408,
    .osd_cfg0_off         = 0x410,
    .osd_cfg1_off         = 0x414,
    .osd_tile_off         = 0x1000,
    .init                 = ao486_init,
    .start                = ao486_start,
    .poll                 = ao486_poll,
    .stop                 = ao486_stop,
    .destroy              = ao486_destroy,
    .osd_enter            = ao486_osd_enter_cb,
    .osd_action           = ao486_osd_action_cb,
    .osd_back             = ao486_osd_back_cb,
    .osd_scroll           = ao486_osd_scroll_cb,
    .mount_media          = ao486_mount_media_cb,
    .apply_config         = ao486_apply_config_cb,
    .get_visible          = ao486_get_visible_cb,
    .save_state           = NULL,
    .load_state           = NULL,
};
