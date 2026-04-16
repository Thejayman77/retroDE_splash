// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
// ============================================================================
// ao486_service.h — ao486 Service API
// ============================================================================
// Thin API exposing the key ao486 service functions for use by both
// the standalone ao486_loader (main) and the retrodesd ao486_backend.
//
// These functions are implemented in ao486_loader.c. When building for
// retrodesd, ao486_backend.c calls them via this header. The original
// ao486_loader.c main() is excluded via #ifndef AO486_BACKEND_BUILD.
//
// This avoids duplicating ~3500 lines of IDE/FDD/CDROM/CMOS service code.
// ============================================================================

#ifndef AO486_SERVICE_H
#define AO486_SERVICE_H

#include <stdint.h>
#include <stdio.h>
#include "ao486_defs.h"

// ---------------------------------------------------------------
// BIOS loading
// ---------------------------------------------------------------
int ao486_load_file_to_lpddr4b(volatile uint8_t *base, uint32_t target_addr,
                                const char *filepath, uint32_t max_size,
                                uint32_t *out_size);

// ---------------------------------------------------------------
// Drive initialization
// ---------------------------------------------------------------
int ao486_open_ide_image(const char *path, struct ide_drive *drv);
int ao486_open_floppy_image(const char *path, struct floppy_drive *drv);
int ao486_open_cdrom_image(const char *path, struct cdrom_drive *drv);
void ao486_configure_floppy_drive(volatile uint8_t *base,
                                   const struct floppy_drive *drv, int drive_idx);

// ---------------------------------------------------------------
// CMOS/RTC initialization
// ---------------------------------------------------------------
void ao486_init_cmos_hdd(volatile uint8_t *base, const struct ide_drive *drv0,
                          const struct ide_drive *drv1);
void ao486_init_cmos_memory(volatile uint8_t *base);
void ao486_init_cmos_floppy(volatile uint8_t *base,
                             const struct floppy_drive *drv_a,
                             const struct floppy_drive *drv_b);
void ao486_set_rtc_from_system(volatile uint8_t *base);
void ao486_apply_boot_order(volatile uint8_t *base, int boot_order);

// ---------------------------------------------------------------
// IDE/FDD/CDROM service (single poll iteration)
// ---------------------------------------------------------------

// IDE primary channel — poll once for requests
// Returns: 1 if a request was handled, 0 if idle
int ao486_ide_poll_primary(volatile uint8_t *base,
                            struct ide_drive *drv0, struct ide_drive *drv1);

// IDE secondary channel (CDROM) — poll once
int ao486_ide_poll_secondary(volatile uint8_t *base, struct cdrom_drive *cdrom,
                              int *cdrom_state);

// Floppy — poll once
int ao486_fdd_poll(volatile uint8_t *base,
                    struct floppy_drive *fdd_a, struct floppy_drive *fdd_b);

// CD-ROM secondary channel init
void ao486_cdrom_init_secondary(volatile uint8_t *base, struct cdrom_drive *cd);

// ---------------------------------------------------------------
// Keyboard (post-Phase-A: gamepad handling removed — see
// ao486_backend.h for the canonical session-based prototypes;
// this header is a vestigial scaffold from an earlier refactor
// and is not currently #included anywhere).
// ---------------------------------------------------------------
void ao486_keyboard_open_devices(void);
void ao486_keyboard_close_devices(void);
void ao486_keyboard_pump_events(volatile uint8_t *base);

#endif // AO486_SERVICE_H
