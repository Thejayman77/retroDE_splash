// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
// ============================================================================
// save_helpers.c — Shared SRAM + Savestate File I/O Helpers
// ============================================================================
// Extracted from coremgr.c for use by both coremgr and rom_simple_backend.
// ============================================================================

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <time.h>
#include <sys/stat.h>

#include "save_helpers.h"
#include "bridge_common.h"
#include "input_common.h"

// ---------------------------------------------------------------
// CRC32 (standard Ethernet polynomial, table-driven)
// ---------------------------------------------------------------
static uint32_t crc32_table[256];
static int crc32_ready = 0;

static void crc32_init(void)
{
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int j = 0; j < 8; j++)
            c = (c >> 1) ^ ((c & 1) ? 0xEDB88320u : 0);
        crc32_table[i] = c;
    }
    crc32_ready = 1;
}

uint32_t save_crc32(const uint8_t *data, size_t len)
{
    if (!crc32_ready) crc32_init();
    uint32_t crc = 0xFFFFFFFF;
    for (size_t i = 0; i < len; i++)
        crc = crc32_table[(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFF;
}

// ---------------------------------------------------------------
// Path helpers
// ---------------------------------------------------------------

char *save_derive_path_ext(const char *rom_path, const char *ext)
{
    size_t len = strlen(rom_path);
    size_t ext_len = strlen(ext);
    char *path = (char *)malloc(len + ext_len + 2);
    if (!path) return NULL;
    strcpy(path, rom_path);
    char *dot = strrchr(path, '.');
    char *slash = strrchr(path, '/');
    if (dot && (!slash || dot > slash))
        strcpy(dot, ext);
    else
        strcat(path, ext);
    return path;
}

char *save_derive_srm_path(const char *rom_path, const char *save_ext)
{
    const char *ext = save_ext ? save_ext : ".srm";
    return save_derive_path_ext(rom_path, ext);
}

char *save_derive_ss_path(const char *rom_path, int slot)
{
    char ext[8];
    snprintf(ext, sizeof(ext), ".ss%d", slot);
    return save_derive_path_ext(rom_path, ext);
}

// ---------------------------------------------------------------
// SRAM file I/O
// ---------------------------------------------------------------

int save_load_srm(volatile uint8_t *base, const char *srm_path, int save_size)
{
    FILE *fp = fopen(srm_path, "rb");
    if (!fp) return -1;

    uint8_t buf[SAVE_BRAM_MAX];
    memset(buf, 0, save_size);
    size_t n = fread(buf, 1, save_size, fp);
    fclose(fp);

    if (n == 0) return -1;

    printf("[SRAM] Loading %d bytes from %s (file had %zu)\n", save_size, srm_path, n);

    volatile uint32_t *dst = (volatile uint32_t *)(base + SAVE_BRAM_OFF);
    for (uint32_t i = 0; i < (uint32_t)save_size / 4; i++) {
        uint32_t word;
        memcpy(&word, buf + i * 4, 4);
        dst[i] = word;
    }
    dmb();

    return (int)n;
}

int save_save_srm(volatile uint8_t *base, const char *srm_path, int save_size)
{
    uint8_t buf[SAVE_BRAM_MAX];
    volatile uint32_t *src = (volatile uint32_t *)(base + SAVE_BRAM_OFF);
    int consistent = 0;

    for (int attempt = 0; attempt < 5; attempt++) {
        uint32_t seq0 = save_read_seq(base);
        dmb();

        for (uint32_t i = 0; i < (uint32_t)save_size / 4; i++) {
            uint32_t word = src[i];
            memcpy(buf + i * 4, &word, 4);
        }

        dmb();
        uint32_t seq1 = save_read_seq(base);

        if (seq0 == seq1) {
            consistent = 1;
            break;
        }
        printf("[SRAM] Seq mismatch (%u->%u), retry %d/5\n", seq0, seq1, attempt + 1);
        usleep(1000);
    }

    if (!consistent) {
        fprintf(stderr, "[SRAM] Failed to get consistent snapshot after 5 retries\n");
        return -1;
    }

    char tmp_path[512];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", srm_path);

    int fd_srm = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd_srm < 0) {
        perror("[SRAM] open .tmp for write");
        return -1;
    }

    ssize_t n = write(fd_srm, buf, save_size);
    if (n != save_size) {
        perror("[SRAM] write .tmp");
        close(fd_srm);
        unlink(tmp_path);
        return -1;
    }

    fsync(fd_srm);
    close(fd_srm);

    if (rename(tmp_path, srm_path) != 0) {
        perror("[SRAM] rename .tmp -> final");
        unlink(tmp_path);
        return -1;
    }

    volatile uint32_t *pulse_reg = (volatile uint32_t *)(base + CORE_PULSE_OFF);
    *pulse_reg = CORE_PULSE_DIRTY_CLR;
    dmb();

    return 0;
}

void save_zero_bram(volatile uint8_t *base, int size)
{
    volatile uint32_t *dst = (volatile uint32_t *)(base + SAVE_BRAM_OFF);
    for (uint32_t i = 0; i < (uint32_t)size / 4; i++)
        dst[i] = 0;
    dmb();
}

uint32_t save_read_seq(volatile uint8_t *base)
{
    volatile uint32_t *reg = (volatile uint32_t *)(base + SAVE_SEQ_OFF);
    return *reg;
}

// ---------------------------------------------------------------
// Savestate: direct-BRAM transport helpers
// ---------------------------------------------------------------
// For cores that advertise CORE_CAPS_SS_TRANSPORT_BRAM (e.g. Atari 2600),
// the state lives in a small direct-mapped BRAM window instead of a FIFO.
// The payload length is reported in BYTES via SS_PAYLOAD_LEN_OFF (= SS_TOTAL_OFF),
// and software reads/writes the 32-bit words at SS_BRAM_OFF (little-endian).
// ---------------------------------------------------------------

// Max direct-BRAM payload — fits the 0x300..0xCFF window = 2560 bytes
#define SS_BRAM_DIRECT_MAX 2560

// Wait for the save/load command to complete.
// SS_STATUS DONE is latched on command completion; cleared on read.
// Returns 0 on success, -1 on timeout.
static int ss_wait_done_bram(volatile uint32_t *ss_status, int max_poll_ms)
{
    // Phase 1: wait for BUSY to assert (command accepted by FSM)
    int waited = 0;
    while (waited < max_poll_ms) {
        uint32_t st = *ss_status;
        if (st & SS_STATUS_BUSY) break;
        usleep(100);  // 0.1 ms
        waited++;
    }
    if (waited >= max_poll_ms) return -1;

    // Phase 2: wait for BUSY to deassert AND DONE to assert
    waited = 0;
    while (waited < max_poll_ms * 10) {
        uint32_t st = *ss_status;
        if (!(st & SS_STATUS_BUSY) && (st & SS_STATUS_DONE))
            return 0;
        usleep(100);
        waited++;
    }
    return -1;
}

// Read `size` bytes from the SS_BRAM_OFF window into `payload`.
// Use explicit volatile 32-bit reads (memcpy is NOT safe on MMIO).
static void ss_read_bram_window(volatile uint8_t *base, uint8_t *payload, uint32_t size)
{
    volatile uint32_t *bram = (volatile uint32_t *)(base + SS_BRAM_OFF);
    uint32_t words = (size + 3) / 4;
    for (uint32_t i = 0; i < words; i++) {
        uint32_t w = bram[i];
        uint32_t off = i * 4;
        if (off + 0 < size) payload[off + 0] = (uint8_t)(w >>  0);
        if (off + 1 < size) payload[off + 1] = (uint8_t)(w >>  8);
        if (off + 2 < size) payload[off + 2] = (uint8_t)(w >> 16);
        if (off + 3 < size) payload[off + 3] = (uint8_t)(w >> 24);
    }
}

// Write `size` bytes from `payload` into the SS_BRAM_OFF window.
static void ss_write_bram_window(volatile uint8_t *base, const uint8_t *payload, uint32_t size)
{
    volatile uint32_t *bram = (volatile uint32_t *)(base + SS_BRAM_OFF);
    uint32_t words = (size + 3) / 4;
    for (uint32_t i = 0; i < words; i++) {
        uint32_t off = i * 4;
        uint32_t w = 0;
        if (off + 0 < size) w |= ((uint32_t)payload[off + 0]) <<  0;
        if (off + 1 < size) w |= ((uint32_t)payload[off + 1]) <<  8;
        if (off + 2 < size) w |= ((uint32_t)payload[off + 2]) << 16;
        if (off + 3 < size) w |= ((uint32_t)payload[off + 3]) << 24;
        bram[i] = w;
    }
}

// Direct-BRAM save path — used when CORE_CAPS bit 21 is set.
static int save_save_state_bram(volatile uint8_t *base, const char *rom_path, int slot,
                                 const rom_info_t *info, const core_adapter_t *adapter)
{
    volatile uint32_t *ss_cmd    = (volatile uint32_t *)(base + SS_CMD_OFF);
    volatile uint32_t *ss_status = (volatile uint32_t *)(base + SS_STATUS_OFF_SS);
    volatile uint32_t *ss_len    = (volatile uint32_t *)(base + SS_PAYLOAD_LEN_OFF);

    // Clear stale DONE latch
    (void)*ss_status;

    uint32_t payload_bytes = (*ss_len) & 0xFFFF;  // length in bytes
    if (payload_bytes == 0 || payload_bytes > SS_BRAM_DIRECT_MAX) {
        fprintf(stderr, "[SS] Direct-BRAM: invalid payload length %u\n", payload_bytes);
        return -1;
    }

    uint8_t *payload = (uint8_t *)malloc(payload_bytes);
    if (!payload) {
        fprintf(stderr, "[SS] Failed to allocate %u bytes\n", payload_bytes);
        return -1;
    }

    printf("[SS] Save slot %d (direct BRAM): %u bytes...\n", slot, payload_bytes);

    // 1) Trigger save — FSM freezes core, walks state ports, fills BRAM
    *ss_cmd = 0x01;
    dmb();

    // 2) Wait for DONE
    if (ss_wait_done_bram(ss_status, 1000) != 0) {
        fprintf(stderr, "[SS] Direct-BRAM save timeout\n");
        free(payload);
        return -1;
    }

    // 3) Read BRAM window into payload
    ss_read_bram_window(base, payload, payload_bytes);

    // 4) Build file header + write file (same on-disk format as FIFO path)
    ss_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    memcpy(hdr.magic, SS_MAGIC, 4);
    hdr.format_version = SS_FORMAT_VER;
    hdr.payload_size   = payload_bytes;
    hdr.payload_crc32  = save_crc32(payload, payload_bytes);
    memcpy(hdr.rom_sha256, info->rom_sha256, 32);
    hdr.core_u32_0     = info->ss_meta_u32[0];
    hdr.core_u32_1     = info->ss_meta_u32[1];
    hdr.core_u32_2     = info->ss_meta_u32[2];
    hdr.core_u32_3     = info->ss_meta_u32[3];
    hdr.core_u64       = info->ss_meta_u64;
    hdr.core_build_id  = adapter->core_build_id;

    char *ss_path = save_derive_ss_path(rom_path, slot);
    if (!ss_path) { free(payload); return -1; }

    char tmp_path[512];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", ss_path);

    int fd_ss = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd_ss < 0) {
        perror("[SS] open tmp");
        free(payload); free(ss_path);
        return -1;
    }

    ssize_t n = write(fd_ss, &hdr, sizeof(hdr));
    if (n != sizeof(hdr)) {
        perror("[SS] write header");
        close(fd_ss); unlink(tmp_path);
        free(payload); free(ss_path);
        return -1;
    }
    n = write(fd_ss, payload, payload_bytes);
    if (n != (ssize_t)payload_bytes) {
        perror("[SS] write payload");
        close(fd_ss); unlink(tmp_path);
        free(payload); free(ss_path);
        return -1;
    }

    fsync(fd_ss);
    close(fd_ss);
    free(payload);

    if (rename(tmp_path, ss_path) != 0) {
        perror("[SS] rename");
        unlink(tmp_path);
        free(ss_path);
        return -1;
    }

    printf("[SS] Saved slot %d: %s (CRC32=%08X)\n", slot, ss_path, hdr.payload_crc32);
    free(ss_path);
    return 0;
}

// ---------------------------------------------------------------
// Savestate: save (hardware → FIFO → file)
// ---------------------------------------------------------------

int save_save_state(volatile uint8_t *base, const char *rom_path, int slot,
                    const rom_info_t *info, const core_adapter_t *adapter)
{
    // Dispatch based on transport type in CORE_CAPS
    volatile uint32_t *caps_reg = (volatile uint32_t *)(base + CORE_CAPS_OFF);
    uint32_t caps = *caps_reg;
    if (caps & CORE_CAPS_SS_TRANSPORT_BRAM)
        return save_save_state_bram(base, rom_path, slot, info, adapter);

    volatile uint32_t *ss_cmd    = (volatile uint32_t *)(base + SS_CMD_OFF);
    volatile uint32_t *ss_status = (volatile uint32_t *)(base + SS_STATUS_OFF_SS);
    volatile uint32_t *ss_lo     = (volatile uint32_t *)(base + SS_DATA_LO_OFF);
    volatile uint32_t *ss_hi     = (volatile uint32_t *)(base + SS_DATA_HI_OFF);
    volatile uint32_t *ss_total  = (volatile uint32_t *)(base + SS_TOTAL_OFF);

    uint32_t st = *ss_status;
    if (!(st & SS_STATUS_MAPPER_SS)) {
        printf("[SS] Core does not support savestates\n");
        return -1;
    }
    if (st & SS_STATUS_BUSY) {
        printf("[SS] Savestate operation already in progress\n");
        return -1;
    }

    uint32_t total_words = *ss_total;
    size_t payload_bytes = (size_t)total_words * 8;
    uint8_t *payload = (uint8_t *)malloc(payload_bytes);
    if (!payload) {
        fprintf(stderr, "[SS] Failed to allocate %zu bytes for payload\n", payload_bytes);
        return -1;
    }

    printf("[SS] Save slot %d: triggering save (%u words = %zu bytes)...\n",
           slot, total_words, payload_bytes);

    *ss_cmd = 0x01;
    dmb();

    // Drain save FIFO
    uint32_t idx = 0;
    int timeout_ms = 5000;
    struct timespec t_start;
    clock_gettime(CLOCK_MONOTONIC, &t_start);

    while (idx < total_words) {
        st = *ss_status;

        if (!(st & SS_STATUS_SAVE_EMPTY)) {
            int usedw = (st >> SS_SAVE_USEDW_SHIFT) & 0xFF;
            if (usedw == 0 && (st & SS_STATUS_SAVE_FULL))
                usedw = 256;
            if (usedw == 0) usedw = 1;
            int batch = usedw;
            if (idx + (uint32_t)batch > total_words)
                batch = (int)(total_words - idx);
            for (int i = 0; i < batch; i++) {
                uint32_t lo = *ss_lo;
                uint32_t hi = *ss_hi;
                memcpy(payload + idx * 8, &lo, 4);
                memcpy(payload + idx * 8 + 4, &hi, 4);
                idx++;
            }
        } else if (st & SS_STATUS_DONE) {
            break;
        }

        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        long elapsed = (now.tv_sec - t_start.tv_sec) * 1000 +
                       (now.tv_nsec - t_start.tv_nsec) / 1000000;
        if (elapsed > timeout_ms) {
            fprintf(stderr, "[SS] Save timeout (%u/%u words drained)\n", idx, total_words);
            free(payload);
            return -1;
        }
    }

    if (idx < total_words) {
        fprintf(stderr, "[SS] Short drain: got %u/%u words\n", idx, total_words);
        free(payload);
        return -1;
    }

    printf("[SS] Drained %u words\n", idx);

    // Rotate: move last word (header) to front (load order)
    {
        uint8_t hdr_word[8];
        memcpy(hdr_word, payload + (total_words - 1) * 8, 8);
        memmove(payload + 8, payload, (total_words - 1) * 8);
        memcpy(payload, hdr_word, 8);
    }

    // Build file header
    ss_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    memcpy(hdr.magic, SS_MAGIC, 4);
    hdr.format_version = SS_FORMAT_VER;
    hdr.payload_size   = (uint32_t)payload_bytes;
    hdr.payload_crc32  = save_crc32(payload, payload_bytes);
    memcpy(hdr.rom_sha256, info->rom_sha256, 32);
    hdr.core_u32_0     = info->ss_meta_u32[0];
    hdr.core_u32_1     = info->ss_meta_u32[1];
    hdr.core_u32_2     = info->ss_meta_u32[2];
    hdr.core_u32_3     = info->ss_meta_u32[3];
    hdr.core_u64       = info->ss_meta_u64;
    hdr.core_build_id  = adapter->core_build_id;

    char *ss_path = save_derive_ss_path(rom_path, slot);
    if (!ss_path) { free(payload); return -1; }

    char tmp_path[512];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", ss_path);

    int fd_ss = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd_ss < 0) {
        perror("[SS] open tmp");
        free(payload); free(ss_path);
        return -1;
    }

    ssize_t n = write(fd_ss, &hdr, sizeof(hdr));
    if (n != sizeof(hdr)) { perror("[SS] write header"); goto fail_write; }
    n = write(fd_ss, payload, payload_bytes);
    if (n != (ssize_t)payload_bytes) { perror("[SS] write payload"); goto fail_write; }

    fsync(fd_ss);
    close(fd_ss);
    free(payload);

    if (rename(tmp_path, ss_path) != 0) {
        perror("[SS] rename");
        unlink(tmp_path);
        free(ss_path);
        return -1;
    }

    printf("[SS] Saved slot %d: %s (CRC32=%08X)\n", slot, ss_path, hdr.payload_crc32);
    free(ss_path);
    return 0;

fail_write:
    close(fd_ss);
    unlink(tmp_path);
    free(payload);
    free(ss_path);
    return -1;
}

// ---------------------------------------------------------------
// Savestate: direct-BRAM load
// ---------------------------------------------------------------

static int save_load_state_bram(volatile uint8_t *base, const char *rom_path, int slot,
                                 const rom_info_t *info, const core_adapter_t *adapter)
{
    volatile uint32_t *ss_cmd    = (volatile uint32_t *)(base + SS_CMD_OFF);
    volatile uint32_t *ss_status = (volatile uint32_t *)(base + SS_STATUS_OFF_SS);
    volatile uint32_t *ss_len    = (volatile uint32_t *)(base + SS_PAYLOAD_LEN_OFF);

    char *ss_path = save_derive_ss_path(rom_path, slot);
    if (!ss_path) return -1;

    FILE *fp = fopen(ss_path, "rb");
    if (!fp) {
        printf("[SS] Slot %d empty: %s\n", slot, ss_path);
        free(ss_path);
        return -1;
    }

    ss_header_t hdr;
    if (fread(&hdr, 1, sizeof(hdr), fp) != sizeof(hdr)) {
        fprintf(stderr, "[SS] Truncated header in %s\n", ss_path);
        fclose(fp); free(ss_path);
        return -1;
    }

    if (memcmp(hdr.magic, SS_MAGIC, 4) != 0 || hdr.format_version != SS_FORMAT_VER) {
        fprintf(stderr, "[SS] Invalid magic/version in %s\n", ss_path);
        fclose(fp); free(ss_path);
        return -1;
    }

    if (memcmp(hdr.rom_sha256, info->rom_sha256, 32) != 0) {
        fprintf(stderr, "[SS] ROM hash mismatch — savestate is for a different game\n");
        fclose(fp); free(ss_path);
        return -1;
    }

    if (hdr.core_build_id != adapter->core_build_id) {
        fprintf(stderr, "[SS] Core build ID mismatch (file=%u, running=%u)\n",
                hdr.core_build_id, adapter->core_build_id);
        fclose(fp); free(ss_path);
        return -1;
    }

    uint32_t hw_len = (*ss_len) & 0xFFFF;
    if (hdr.payload_size != hw_len) {
        fprintf(stderr, "[SS] Payload length mismatch (file=%u, hw=%u)\n",
                hdr.payload_size, hw_len);
        fclose(fp); free(ss_path);
        return -1;
    }

    uint8_t *payload = (uint8_t *)malloc(hdr.payload_size);
    if (!payload) {
        fprintf(stderr, "[SS] Failed to allocate %u bytes\n", hdr.payload_size);
        fclose(fp); free(ss_path);
        return -1;
    }
    if (fread(payload, 1, hdr.payload_size, fp) != hdr.payload_size) {
        fprintf(stderr, "[SS] Truncated payload in %s\n", ss_path);
        free(payload); fclose(fp); free(ss_path);
        return -1;
    }
    fclose(fp);

    uint32_t crc = save_crc32(payload, hdr.payload_size);
    if (crc != hdr.payload_crc32) {
        fprintf(stderr, "[SS] CRC32 mismatch (file=%08X, calc=%08X)\n",
                hdr.payload_crc32, crc);
        free(payload); free(ss_path);
        return -1;
    }

    uint32_t st = *ss_status;
    if (st & SS_STATUS_BUSY) {
        fprintf(stderr, "[SS] Hardware busy\n");
        free(payload); free(ss_path);
        return -1;
    }

    printf("[SS] Loading slot %d (direct BRAM): %u bytes...\n", slot, hdr.payload_size);

    // 1) Push payload into BRAM window
    ss_write_bram_window(base, payload, hdr.payload_size);
    dmb();

    // 2) Clear stale DONE
    (void)*ss_status;

    // 3) Trigger load — FSM freezes, unpacks BRAM, pulses ss_load
    *ss_cmd = 0x02;
    dmb();

    // 4) Wait for DONE
    if (ss_wait_done_bram(ss_status, 1000) != 0) {
        fprintf(stderr, "[SS] Direct-BRAM load timeout\n");
        free(payload); free(ss_path);
        return -1;
    }

    printf("[SS] Loaded slot %d OK\n", slot);
    free(payload);
    free(ss_path);
    return 0;
}

// ---------------------------------------------------------------
// Savestate: load (file → FIFO → hardware)
// ---------------------------------------------------------------

int save_load_state(volatile uint8_t *base, const char *rom_path, int slot,
                    const rom_info_t *info, const core_adapter_t *adapter)
{
    // Dispatch based on transport type
    volatile uint32_t *caps_reg = (volatile uint32_t *)(base + CORE_CAPS_OFF);
    uint32_t caps = *caps_reg;
    if (caps & CORE_CAPS_SS_TRANSPORT_BRAM)
        return save_load_state_bram(base, rom_path, slot, info, adapter);

    volatile uint32_t *ss_cmd    = (volatile uint32_t *)(base + SS_CMD_OFF);
    volatile uint32_t *ss_status = (volatile uint32_t *)(base + SS_STATUS_OFF_SS);
    volatile uint32_t *ss_lo     = (volatile uint32_t *)(base + SS_DATA_LO_OFF);
    volatile uint32_t *ss_hi     = (volatile uint32_t *)(base + SS_DATA_HI_OFF);
    volatile uint32_t *ss_total  = (volatile uint32_t *)(base + SS_TOTAL_OFF);

    char *ss_path = save_derive_ss_path(rom_path, slot);
    if (!ss_path) return -1;

    FILE *fp = fopen(ss_path, "rb");
    if (!fp) {
        printf("[SS] Slot %d empty: %s\n", slot, ss_path);
        free(ss_path);
        return -1;
    }

    ss_header_t hdr;
    if (fread(&hdr, 1, sizeof(hdr), fp) != sizeof(hdr)) {
        fprintf(stderr, "[SS] Truncated header in %s\n", ss_path);
        fclose(fp); free(ss_path);
        return -1;
    }

    if (memcmp(hdr.magic, SS_MAGIC, 4) != 0 || hdr.format_version != SS_FORMAT_VER) {
        fprintf(stderr, "[SS] Invalid magic/version in %s\n", ss_path);
        fclose(fp); free(ss_path);
        return -1;
    }

    if (memcmp(hdr.rom_sha256, info->rom_sha256, 32) != 0) {
        fprintf(stderr, "[SS] ROM hash mismatch — savestate is for a different game\n");
        fclose(fp); free(ss_path);
        return -1;
    }

    if (hdr.core_build_id != adapter->core_build_id) {
        fprintf(stderr, "[SS] Core build ID mismatch (file=%u, running=%u)\n",
                hdr.core_build_id, adapter->core_build_id);
        fclose(fp); free(ss_path);
        return -1;
    }

    uint8_t *payload = (uint8_t *)malloc(hdr.payload_size);
    if (!payload) {
        fprintf(stderr, "[SS] Failed to allocate %u bytes\n", hdr.payload_size);
        fclose(fp); free(ss_path);
        return -1;
    }
    if (fread(payload, 1, hdr.payload_size, fp) != hdr.payload_size) {
        fprintf(stderr, "[SS] Truncated payload in %s\n", ss_path);
        free(payload); fclose(fp); free(ss_path);
        return -1;
    }
    fclose(fp);

    uint32_t crc = save_crc32(payload, hdr.payload_size);
    if (crc != hdr.payload_crc32) {
        fprintf(stderr, "[SS] CRC32 mismatch (file=%08X, calc=%08X)\n",
                hdr.payload_crc32, crc);
        free(payload); free(ss_path);
        return -1;
    }

    uint32_t st = *ss_status;
    if (st & SS_STATUS_BUSY) {
        fprintf(stderr, "[SS] Hardware busy\n");
        free(payload); free(ss_path);
        return -1;
    }

    if (hdr.payload_size % 8 != 0) {
        fprintf(stderr, "[SS] Payload size %u not 8-byte aligned\n", hdr.payload_size);
        free(payload); free(ss_path);
        return -1;
    }
    uint32_t total_words = hdr.payload_size / 8;
    uint32_t hw_total = *ss_total;
    if (total_words != hw_total) {
        fprintf(stderr, "[SS] Payload word count mismatch (file=%u, hw=%u)\n",
                total_words, hw_total);
        free(payload); free(ss_path);
        return -1;
    }

    printf("[SS] Loading slot %d: %s (%u words)...\n", slot, ss_path, total_words);

    *ss_cmd = 0x02;
    dmb();

    uint32_t idx = 0;
    int timeout_ms = 5000;
    struct timespec t_start;
    clock_gettime(CLOCK_MONOTONIC, &t_start);

    while (idx < total_words) {
        st = *ss_status;

        if (!(st & SS_STATUS_LOAD_FULL)) {
            int load_usedw = (st >> SS_LOAD_USEDW_SHIFT) & 0xFF;
            int space = 256 - load_usedw;
            if (space > 16) space -= 16;
            else space = 1;
            int batch = space;
            if (idx + (uint32_t)batch > total_words)
                batch = (int)(total_words - idx);
            for (int i = 0; i < batch; i++) {
                uint32_t lo, hi;
                memcpy(&lo, payload + idx * 8, 4);
                memcpy(&hi, payload + idx * 8 + 4, 4);
                *ss_lo = lo;
                *ss_hi = hi;
                idx++;
            }
            dmb();
        }

        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        long elapsed = (now.tv_sec - t_start.tv_sec) * 1000 +
                       (now.tv_nsec - t_start.tv_nsec) / 1000000;
        if (elapsed > timeout_ms) {
            st = *ss_status;
            fprintf(stderr, "[SS] Load timeout (%u/%u words pushed) SS_STATUS=0x%08X\n",
                    idx, total_words, st);
            free(payload); free(ss_path);
            return -1;
        }
    }

    free(payload);

    for (int w = 0; w < 500; w++) {
        st = *ss_status;
        if (st & SS_STATUS_DONE) break;
        usleep(1000);
    }

    if (!(st & SS_STATUS_DONE)) {
        fprintf(stderr, "[SS] Load did not complete SS_STATUS=0x%08X\n", st);
        free(ss_path);
        return -1;
    }

    printf("[SS] Loaded slot %d OK\n", slot);
    free(ss_path);
    return 0;
}

// ---------------------------------------------------------------
// Savestate slot queries
// ---------------------------------------------------------------

int save_ss_slot_exists(const char *rom_path, int slot)
{
    char *path = save_derive_ss_path(rom_path, slot);
    if (!path) return 0;
    struct stat st;
    int exists = (stat(path, &st) == 0);
    free(path);
    return exists;
}

int save_ss_slot_mtime(const char *rom_path, int slot, time_t *mtime)
{
    char *path = save_derive_ss_path(rom_path, slot);
    if (!path) return -1;
    struct stat st;
    if (stat(path, &st) != 0) {
        free(path);
        return -1;
    }
    *mtime = st.st_mtime;
    free(path);
    return 0;
}
