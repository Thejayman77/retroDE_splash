// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
// ============================================================================
// bridge_common.h — RetroDE HPS-FPGA Bridge Utilities
// ============================================================================
// Shared helpers for mapping the HPS2FPGA bridge window, reading identity
// registers, and validating ABI compatibility. Used by retrodesd and
// standalone per-core loaders.
//
// Register offset definitions live in input_common.h (ABI v1.0).
// This file adds mmap/munmap wrappers and validation logic.
// ============================================================================

#ifndef BRIDGE_COMMON_H
#define BRIDGE_COMMON_H

#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <time.h>
#include <sys/mman.h>

#include "input_common.h"

// ---------------------------------------------------------------
// Bridge mapping
// ---------------------------------------------------------------
// Full 2MB span for cores that need large windows (ROM staging, save BRAM)
#define BRIDGE_SPAN_FULL  0x200000

// Memory barrier (ARM DMB for store ordering to FPGA bridge)
#define dmb()  __asm__ volatile("dmb oshst" ::: "memory")

// Map the HPS2FPGA bridge. Returns base pointer, or NULL on failure.
// Caller must store the fd for later munmap via bridge_unmap().
static inline volatile uint8_t *bridge_map(int *fd_out, size_t span)
{
    int fd = open("/dev/mem", O_RDWR | O_SYNC);
    if (fd < 0) {
        perror("bridge_map: open /dev/mem");
        return NULL;
    }

    void *ptr = mmap(NULL, span, PROT_READ | PROT_WRITE, MAP_SHARED,
                     fd, HPS2FPGA_BASE);
    if (ptr == MAP_FAILED) {
        perror("bridge_map: mmap");
        close(fd);
        return NULL;
    }

    *fd_out = fd;
    return (volatile uint8_t *)ptr;
}

// Unmap the bridge.
static inline void bridge_unmap(volatile uint8_t *base, int fd, size_t span)
{
    if (base)
        munmap((void *)base, span);
    if (fd >= 0)
        close(fd);
}

// ---------------------------------------------------------------
// ABI identity and validation
// ---------------------------------------------------------------
typedef struct {
    uint32_t core_id;
    uint32_t abi_version;
    uint32_t core_status;
    uint32_t core_caps;
} bridge_identity_t;

// Read identity registers from the bridge.
static inline bridge_identity_t bridge_read_identity(volatile uint8_t *base)
{
    bridge_identity_t id;
    id.core_id     = *(volatile uint32_t *)(base + CORE_ID_OFF);
    id.abi_version = *(volatile uint32_t *)(base + ABI_VERSION_OFF);
    id.core_status = *(volatile uint32_t *)(base + CORE_STATUS_OFF);
    id.core_caps   = *(volatile uint32_t *)(base + CORE_CAPS_OFF);
    return id;
}

// Print identity to stdout.
static inline void bridge_print_identity(const bridge_identity_t *id)
{
    printf("  CORE_ID:     0x%08X\n", id->core_id);
    printf("  ABI_VERSION: 0x%08X\n", id->abi_version);
    printf("  CORE_STATUS: 0x%08X\n", id->core_status);
    printf("  CORE_CAPS:   0x%08X\n", id->core_caps);
}

// Wait for core to signal CORE_STATUS_READY after fabric load.
// Polls CORE_STATUS[0] with a timeout.
// Returns 0 on ready, -1 on timeout.
static inline int bridge_wait_ready(volatile uint8_t *base, int timeout_ms)
{
    struct timespec ts = { .tv_sec = 0, .tv_nsec = 1000000 };  // 1ms
    for (int i = 0; i < timeout_ms; i++) {
        uint32_t status = *(volatile uint32_t *)(base + CORE_STATUS_OFF);
        if (status & CORE_STATUS_READY)
            return 0;
        nanosleep(&ts, NULL);
    }
    fprintf(stderr, "bridge_wait_ready: timeout after %d ms\n", timeout_ms);
    return -1;
}

// Validate that the loaded core matches expectations.
// expected_id: 0 means skip ID check (accept any core).
// min_abi: minimum ABI version required.
// Returns 0 on success, -1 on mismatch.
static inline int bridge_validate(volatile uint8_t *base,
                                   uint32_t expected_id, uint32_t min_abi)
{
    bridge_identity_t id = bridge_read_identity(base);

    if (expected_id != 0 && id.core_id != expected_id) {
        printf("bridge_validate: CORE_ID mismatch: expected 0x%08X, got 0x%08X\n",
               expected_id, id.core_id);
        return -1;
    }

    if (id.abi_version < min_abi) {
        printf("bridge_validate: ABI_VERSION too old: need >= 0x%08X, got 0x%08X\n",
               min_abi, id.abi_version);
        return -1;
    }

    return 0;
}

// ---------------------------------------------------------------
// CORE_CTRL helpers
// ---------------------------------------------------------------
#define CORE_CTRL_RESET      (1u << 0)
#define CORE_CTRL_ROM_LOADED (1u << 1)
#define CORE_CTRL_PAUSE      (1u << 2)

static inline void bridge_set_reset(volatile uint8_t *base, int assert)
{
    volatile uint32_t *ctrl = (volatile uint32_t *)(base + CORE_CTRL_OFF);
    uint32_t val = *ctrl;
    if (assert)
        *ctrl = val | CORE_CTRL_RESET;
    else
        *ctrl = val & ~CORE_CTRL_RESET;
    dmb();
}

static inline void bridge_set_rom_loaded(volatile uint8_t *base, int loaded)
{
    volatile uint32_t *ctrl = (volatile uint32_t *)(base + CORE_CTRL_OFF);
    uint32_t val = *ctrl;
    if (loaded)
        *ctrl = val | CORE_CTRL_ROM_LOADED;
    else
        *ctrl = val & ~CORE_CTRL_ROM_LOADED;
    dmb();
}

// ---------------------------------------------------------------
// CORE_CAPS parsing
// ---------------------------------------------------------------
typedef struct {
    int has_save;       // [0]
    int has_savestates; // [1]
    int two_player;     // [2]
    int analog;         // [3]
    int ss_slots;       // [7:4]
    int osd_cols;       // [15:8]
    int osd_rows;       // [20:16]
} core_caps_t;

static inline core_caps_t bridge_parse_caps(uint32_t raw)
{
    core_caps_t caps;
    caps.has_save       = (raw >> 0) & 1;
    caps.has_savestates = (raw >> 1) & 1;
    caps.two_player     = (raw >> 2) & 1;
    caps.analog         = (raw >> 3) & 1;
    caps.ss_slots       = (raw >> 4) & 0xF;
    caps.osd_cols       = (raw >> 8) & 0xFF;
    caps.osd_rows       = (raw >> 16) & 0x1F;
    return caps;
}

#endif // BRIDGE_COMMON_H
