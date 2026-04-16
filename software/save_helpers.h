// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
// ============================================================================
// save_helpers.h — Shared SRAM + Savestate File I/O Helpers
// ============================================================================
// Extracted from coremgr.c for use by both coremgr and rom_simple_backend.
// All functions take explicit parameters — no globals.
// ============================================================================

#ifndef SAVE_HELPERS_H
#define SAVE_HELPERS_H

#include <stdint.h>
#include <stddef.h>

#include "core_adapter.h"   // rom_info_t, core_adapter_t

// ---------------------------------------------------------------
// Constants
// ---------------------------------------------------------------
#define SAVE_BRAM_OFF     0x080000        // ABI v1.0: Save BRAM data window (64KB)
#define SAVE_BRAM_MAX     65536           // 64KB max save BRAM (hardware backing)

#define SS_FORMAT_VER     1
#define SS_MAGIC          "RDS\x01"

// ---------------------------------------------------------------
// Savestate file header (on-disk format)
// ---------------------------------------------------------------
typedef struct __attribute__((packed)) {
    uint8_t  magic[4];          // "RDS\x01"
    uint32_t format_version;    // 1
    uint32_t payload_size;      // bytes
    uint32_t payload_crc32;
    uint8_t  rom_sha256[32];
    uint32_t core_u32_0;        // NES: mapper_number
    uint32_t core_u32_1;        // NES: prg_size
    uint32_t core_u32_2;        // NES: chr_size
    uint32_t core_u32_3;        // NES: save_bram_size
    uint64_t core_u64;          // NES: mapper_flags
    uint32_t core_build_id;
    uint32_t reserved;
} ss_header_t;

// ---------------------------------------------------------------
// CRC32
// ---------------------------------------------------------------
uint32_t save_crc32(const uint8_t *data, size_t len);

// ---------------------------------------------------------------
// Path helpers
// ---------------------------------------------------------------

// Replace ROM file extension with a new one. Caller must free() result.
char *save_derive_path_ext(const char *rom_path, const char *ext);

// ROM path → .srm (or adapter-specified save extension). Caller must free().
char *save_derive_srm_path(const char *rom_path, const char *save_ext);

// ROM path → .ss{slot}. Caller must free().
char *save_derive_ss_path(const char *rom_path, int slot);

// ---------------------------------------------------------------
// SRAM file I/O
// ---------------------------------------------------------------

// Load .srm file into bridge save BRAM window. Returns bytes loaded, or -1.
int save_load_srm(volatile uint8_t *base, const char *srm_path, int save_size);

// Save bridge save BRAM contents to .srm file (atomic write via .tmp rename).
// Uses sequence counter for consistency check. Clears dirty flag on success.
// Returns 0 on success, -1 on failure.
int save_save_srm(volatile uint8_t *base, const char *srm_path, int save_size);

// Zero the save BRAM window.
void save_zero_bram(volatile uint8_t *base, int size);

// Read the save write-sequence counter.
uint32_t save_read_seq(volatile uint8_t *base);

// ---------------------------------------------------------------
// Savestate file I/O (FIFO streaming)
// ---------------------------------------------------------------

// Save state: trigger hardware save → drain FIFO → write to file.
// Returns 0 on success, -1 on failure.
int save_save_state(volatile uint8_t *base, const char *rom_path, int slot,
                    const rom_info_t *info, const core_adapter_t *adapter);

// Load state: read file → validate → push FIFO → trigger hardware load.
// Returns 0 on success, -1 on failure.
int save_load_state(volatile uint8_t *base, const char *rom_path, int slot,
                    const rom_info_t *info, const core_adapter_t *adapter);

// Check if a savestate slot file exists. Returns 1 if exists, 0 if not.
int save_ss_slot_exists(const char *rom_path, int slot);

// Get the modification timestamp of a savestate slot file.
// Returns 0 on success (fills *mtime), -1 if slot doesn't exist.
int save_ss_slot_mtime(const char *rom_path, int slot, time_t *mtime);

#endif // SAVE_HELPERS_H
