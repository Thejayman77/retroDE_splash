// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
// ============================================================================
// NES ROM Loader — Parse iNES file and write-through to FPGA SDRAM
// ============================================================================
// Usage: sudo ./nes_loader <game.nes> [--reset] [--stop] [--info] [--status] [--save] [--no-monitor]
//
// After ROM load, stays resident by default to poll OSD_TRIGGER for menu actions
// (Reset Core, Save/Load SRAM, Exit). Use --no-monitor to load and exit immediately
// (OSD navigation still works but action selections are silently ignored).
// Build: aarch64-linux-gnu-gcc -O2 -static -o nes_loader software/nes_loader.c
//
// Parses iNES/NES 2.0 header, writes config registers and ROM data directly
// to the nes_hps_bridge AXI4 slave. ROM bytes are pushed via explicit volatile
// uint32_t stores — the bridge serializes each 4-byte write into 4 × 1-byte
// SDRAM port 2 writes. No OCM staging, no DMA.
//
// Bridge Address Map (2MB, hps2fpga @ 0x40000000) — ABI v1.0:
//   0x000 - 0x00F: Identity (CORE_ID, ABI_VERSION, CORE_STATUS, CORE_CAPS)
//   0x010 - 0x014: Control (CORE_CTRL, CORE_PULSE)
//   0x020 - 0x03F: Core-specific config (NES: mapper_flags, masks, sys_audio)
//   0x040 - 0x044: Input (INPUT_P1, INPUT_P2)
//   0x060 - 0x064: Video status (VIDEO_STATUS, HDMI_DIAG)
//   0x080 - 0x084: Save status (SAVE_STATUS, SAVE_SEQ)
//   0x100 - 0x11F: OSD registers
//   0x200 - 0x21F: Savestate registers
//   0x300 - 0x33F: Diagnostics (16 x 32-bit)
//   0x1000 - 0x17FF: Tile RAM (2KB)
//   0x80000 - 0x8FFFF: Save BRAM (64KB)
//   0x100000+: ROM staging (PRG + CHR)
// ============================================================================

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <signal.h>
#include <time.h>

#include "input_common.h"

// Memory barrier: ensure all prior stores are visible to the interconnect
#define dmb()  __asm__ volatile("dmb oshst" ::: "memory")

static volatile int g_mon_running = 1;
static void sighandler_monitor(int sig) {
    (void)sig;
    g_mon_running = 0;
}

// ---------------------------------------------------------------
// Savestate globals (set during ROM load, used by save/load functions)
// ---------------------------------------------------------------
#define CORE_BUILD_ID  1   // bump when savestate register layout changes
#define SS_FORMAT_VER  1
#define SS_MAGIC       "RDS\x01"
#define SS_MAX_SLOTS   4

static uint8_t  g_rom_sha256[32];       // SHA-256 of PRG+CHR
static int      g_mapper;
static uint32_t g_prg_bytes;
static uint32_t g_chr_bytes;
static int      g_save_size;
static uint64_t g_mapper_flags;

typedef enum { MENU_MAIN, MENU_SAVESTATES } menu_ctx_t;

// Savestate file header (80 bytes)
typedef struct __attribute__((packed)) {
    uint8_t  magic[4];          // "RDS\x01"
    uint32_t format_version;    // 1
    uint32_t payload_size;      // bytes
    uint32_t payload_crc32;
    uint8_t  rom_sha256[32];
    uint32_t mapper_number;
    uint32_t prg_size;
    uint32_t chr_size;
    uint32_t save_bram_size;
    uint64_t mapper_flags;
    uint32_t core_build_id;
    uint32_t reserved;
} ss_header_t;

// ---------------------------------------------------------------
// CRC32 (table-based, IEEE 802.3 polynomial)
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

static uint32_t crc32_calc(const uint8_t *data, size_t len)
{
    if (!crc32_ready) crc32_init();
    uint32_t crc = 0xFFFFFFFF;
    for (size_t i = 0; i < len; i++)
        crc = crc32_table[(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFF;
}

// ---------------------------------------------------------------
// SHA-256 (minimal, public domain)
// ---------------------------------------------------------------
static const uint32_t sha256_k[64] = {
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
    0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
    0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
    0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
    0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
    0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
};

#define RR(x,n) (((x)>>(n))|((x)<<(32-(n))))
#define CH(x,y,z) (((x)&(y))^(~(x)&(z)))
#define MAJ(x,y,z) (((x)&(y))^((x)&(z))^((y)&(z)))
#define EP0(x) (RR(x,2)^RR(x,13)^RR(x,22))
#define EP1(x) (RR(x,6)^RR(x,11)^RR(x,25))
#define SIG0(x) (RR(x,7)^RR(x,18)^((x)>>3))
#define SIG1(x) (RR(x,17)^RR(x,19)^((x)>>10))

static void sha256_transform(uint32_t state[8], const uint8_t block[64])
{
    uint32_t w[64], a, b, c, d, e, f, g, h, t1, t2;
    for (int i = 0; i < 16; i++)
        w[i] = ((uint32_t)block[i*4]<<24) | ((uint32_t)block[i*4+1]<<16) |
               ((uint32_t)block[i*4+2]<<8) | block[i*4+3];
    for (int i = 16; i < 64; i++)
        w[i] = SIG1(w[i-2]) + w[i-7] + SIG0(w[i-15]) + w[i-16];
    a=state[0]; b=state[1]; c=state[2]; d=state[3];
    e=state[4]; f=state[5]; g=state[6]; h=state[7];
    for (int i = 0; i < 64; i++) {
        t1 = h + EP1(e) + CH(e,f,g) + sha256_k[i] + w[i];
        t2 = EP0(a) + MAJ(a,b,c);
        h=g; g=f; f=e; e=d+t1; d=c; c=b; b=a; a=t1+t2;
    }
    state[0]+=a; state[1]+=b; state[2]+=c; state[3]+=d;
    state[4]+=e; state[5]+=f; state[6]+=g; state[7]+=h;
}

static void sha256_hash(const uint8_t *data, size_t len, uint8_t hash[32])
{
    uint32_t state[8] = {
        0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,
        0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19
    };
    uint8_t block[64];
    size_t i;
    for (i = 0; i + 64 <= len; i += 64)
        sha256_transform(state, data + i);
    size_t rem = len - i;
    memset(block, 0, 64);
    memcpy(block, data + i, rem);
    block[rem] = 0x80;
    if (rem >= 56) {
        sha256_transform(state, block);
        memset(block, 0, 64);
    }
    uint64_t bits = (uint64_t)len * 8;
    for (int j = 0; j < 8; j++)
        block[56 + j] = (uint8_t)(bits >> (56 - j * 8));
    sha256_transform(state, block);
    for (int j = 0; j < 8; j++) {
        hash[j*4]   = (uint8_t)(state[j] >> 24);
        hash[j*4+1] = (uint8_t)(state[j] >> 16);
        hash[j*4+2] = (uint8_t)(state[j] >> 8);
        hash[j*4+3] = (uint8_t)(state[j]);
    }
}

// ---------------------------------------------------------------
// Savestate path helpers
// ---------------------------------------------------------------
static char *derive_ss_path(const char *rom_path, int slot)
{
    size_t len = strlen(rom_path);
    char *path = (char *)malloc(len + 8);
    if (!path) return NULL;
    strcpy(path, rom_path);
    char *dot = strrchr(path, '.');
    char *slash = strrchr(path, '/');
    if (dot && (!slash || dot > slash))
        sprintf(dot, ".ss%d", slot);
    else
        sprintf(path + len, ".ss%d", slot);
    return path;
}

// ---------------------------------------------------------------
// save_state — Trigger hardware save, drain FIFO, write file
// ---------------------------------------------------------------
static int save_state(volatile uint8_t *base, const char *rom_path, int slot)
{
    volatile uint32_t *ss_cmd    = (volatile uint32_t *)(base + SS_CMD_OFF);
    volatile uint32_t *ss_status = (volatile uint32_t *)(base + SS_STATUS_OFF_SS);
    volatile uint32_t *ss_lo     = (volatile uint32_t *)(base + SS_DATA_LO_OFF);
    volatile uint32_t *ss_hi     = (volatile uint32_t *)(base + SS_DATA_HI_OFF);
    volatile uint32_t *ss_total  = (volatile uint32_t *)(base + SS_TOTAL_OFF);

    uint32_t st = *ss_status;
    if (!(st & SS_STATUS_MAPPER_SS)) {
        printf("[SS] Mapper does not support savestates\n");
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

    // Trigger save
    *ss_cmd = 0x01;
    dmb();

    // Drain save FIFO into payload buffer
    uint32_t idx = 0;
    int timeout_ms = 5000;
    struct timespec t_start;
    clock_gettime(CLOCK_MONOTONIC, &t_start);

    while (idx < total_words) {
        st = *ss_status;

        if (!(st & SS_STATUS_SAVE_EMPTY)) {
            // FIFO has data — drain available entries
            int usedw = (st >> SS_SAVE_USEDW_SHIFT) & 0xFF;
            // When FIFO is full, 8-bit usedw wraps to 0; use full flag
            if (usedw == 0 && (st & SS_STATUS_SAVE_FULL))
                usedw = 256;
            if (usedw == 0) usedw = 1;  // empty flag clear → at least 1 entry
            int batch = usedw;
            if (idx + (uint32_t)batch > total_words)
                batch = (int)(total_words - idx);
            for (int i = 0; i < batch; i++) {
                uint32_t lo = *ss_lo;  // pops FIFO + R_SS_WAIT
                uint32_t hi = *ss_hi;  // returns latched upper 32
                memcpy(payload + idx * 8, &lo, 4);
                memcpy(payload + idx * 8 + 4, &hi, 4);
                idx++;
            }
        } else if (st & SS_STATUS_DONE) {
            break;  // done and FIFO empty
        }

        // Timeout check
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

    // Fail hard if drain came up short
    if (idx < total_words) {
        fprintf(stderr, "[SS] Short drain: got %u/%u words — not saving file\n",
                idx, total_words);
        free(payload);
        return -1;
    }

    printf("[SS] Drained %u words\n", idx);

    // DEBUG: Show last word before rotation (should be STATESIZE header)
    {
        uint32_t last_lo, last_hi;
        memcpy(&last_lo, payload + (total_words - 1) * 8, 4);
        memcpy(&last_hi, payload + (total_words - 1) * 8 + 4, 4);
        printf("[SS-DBG] Last word (pre-rotate): lo=0x%08X hi=0x%08X\n", last_lo, last_hi);
        // Also show first few words for reference
        uint32_t w0_lo, w0_hi, w1_lo, w1_hi;
        memcpy(&w0_lo, payload, 4);
        memcpy(&w0_hi, payload + 4, 4);
        memcpy(&w1_lo, payload + 8, 4);
        memcpy(&w1_hi, payload + 12, 4);
        printf("[SS-DBG] Word[0] (pre-rotate): lo=0x%08X hi=0x%08X\n", w0_lo, w0_hi);
        printf("[SS-DBG] Word[1] (pre-rotate): lo=0x%08X hi=0x%08X\n", w1_lo, w1_hi);
    }

    // Reorder: VHDL saves as [registers, memory, header_word] but loads as
    // [header_word, registers, memory]. Rotate last word to front so the
    // file is stored in load order (FIFO is sequential, not random-access).
    {
        uint8_t hdr_word[8];
        memcpy(hdr_word, payload + (total_words - 1) * 8, 8);
        memmove(payload + 8, payload, (total_words - 1) * 8);
        memcpy(payload, hdr_word, 8);
    }

    // DEBUG: Show first word after rotation (should now be header)
    {
        uint32_t r0_lo, r0_hi;
        memcpy(&r0_lo, payload, 4);
        memcpy(&r0_hi, payload + 4, 4);
        printf("[SS-DBG] Word[0] (post-rotate): lo=0x%08X hi=0x%08X (expect hi=0x%08X)\n",
               r0_lo, r0_hi, 331776);
    }

    // Build header
    ss_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    memcpy(hdr.magic, SS_MAGIC, 4);
    hdr.format_version = SS_FORMAT_VER;
    hdr.payload_size   = (uint32_t)payload_bytes;
    hdr.payload_crc32  = crc32_calc(payload, payload_bytes);
    memcpy(hdr.rom_sha256, g_rom_sha256, 32);
    hdr.mapper_number  = (uint32_t)g_mapper;
    hdr.prg_size       = g_prg_bytes;
    hdr.chr_size       = g_chr_bytes;
    hdr.save_bram_size = (uint32_t)g_save_size;
    hdr.mapper_flags   = g_mapper_flags;
    hdr.core_build_id  = CORE_BUILD_ID;

    // Write file (temp + rename for atomicity)
    char *ss_path = derive_ss_path(rom_path, slot);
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
// load_state — Read file, validate, push to FIFO, trigger load
// ---------------------------------------------------------------
static int load_state(volatile uint8_t *base, const char *rom_path, int slot)
{
    volatile uint32_t *ss_cmd    = (volatile uint32_t *)(base + SS_CMD_OFF);
    volatile uint32_t *ss_status = (volatile uint32_t *)(base + SS_STATUS_OFF_SS);
    volatile uint32_t *ss_lo     = (volatile uint32_t *)(base + SS_DATA_LO_OFF);
    volatile uint32_t *ss_hi     = (volatile uint32_t *)(base + SS_DATA_HI_OFF);
    volatile uint32_t *ss_total  = (volatile uint32_t *)(base + SS_TOTAL_OFF);

    char *ss_path = derive_ss_path(rom_path, slot);
    if (!ss_path) return -1;

    FILE *fp = fopen(ss_path, "rb");
    if (!fp) {
        printf("[SS] Slot %d empty: %s\n", slot, ss_path);
        free(ss_path);
        return -1;
    }

    // Read header
    ss_header_t hdr;
    if (fread(&hdr, 1, sizeof(hdr), fp) != sizeof(hdr)) {
        fprintf(stderr, "[SS] Truncated header in %s\n", ss_path);
        fclose(fp); free(ss_path);
        return -1;
    }

    // Validate magic + version
    if (memcmp(hdr.magic, SS_MAGIC, 4) != 0 || hdr.format_version != SS_FORMAT_VER) {
        fprintf(stderr, "[SS] Invalid magic/version in %s\n", ss_path);
        fclose(fp); free(ss_path);
        return -1;
    }

    // Validate ROM hash
    if (memcmp(hdr.rom_sha256, g_rom_sha256, 32) != 0) {
        fprintf(stderr, "[SS] ROM hash mismatch — savestate is for a different game\n");
        fclose(fp); free(ss_path);
        return -1;
    }

    // Validate core build ID
    if (hdr.core_build_id != CORE_BUILD_ID) {
        fprintf(stderr, "[SS] Core build ID mismatch (file=%u, running=%u)\n",
                hdr.core_build_id, CORE_BUILD_ID);
        fclose(fp); free(ss_path);
        return -1;
    }

    // Read payload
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

    // Validate CRC32
    uint32_t crc = crc32_calc(payload, hdr.payload_size);
    if (crc != hdr.payload_crc32) {
        fprintf(stderr, "[SS] CRC32 mismatch (file=%08X, calc=%08X)\n",
                hdr.payload_crc32, crc);
        free(payload); free(ss_path);
        return -1;
    }

    // Check hardware ready
    uint32_t st = *ss_status;
    if (st & SS_STATUS_BUSY) {
        fprintf(stderr, "[SS] Hardware busy\n");
        free(payload); free(ss_path);
        return -1;
    }

    // Validate payload size: must be 8-byte aligned and match hardware expectation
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

    // Trigger load (clears load FIFO via ss_load_fifo_sclr)
    *ss_cmd = 0x02;
    dmb();

    // Push payload to load FIFO
    uint32_t idx = 0;
    int timeout_ms = 5000;
    struct timespec t_start;
    clock_gettime(CLOCK_MONOTONIC, &t_start);

    while (idx < total_words) {
        st = *ss_status;

        // Use FIFO full flag — don't trust 8-bit usedw alone
        if (!(st & SS_STATUS_LOAD_FULL)) {
            int load_usedw = (st >> SS_LOAD_USEDW_SHIFT) & 0xFF;
            // When full flag clear but usedw=0, FIFO may have wrapped — use flag
            int space = 256 - load_usedw;
            if (space > 16) space -= 16;  // headroom
            else space = 1;
            int batch = space;
            if (idx + (uint32_t)batch > total_words)
                batch = (int)(total_words - idx);
            for (int i = 0; i < batch; i++) {
                uint32_t lo, hi;
                memcpy(&lo, payload + idx * 8, 4);
                memcpy(&hi, payload + idx * 8 + 4, 4);
                *ss_lo = lo;   // latch lower 32
                *ss_hi = hi;   // auto-push {hi, lo} to load FIFO
                idx++;
            }
            dmb();
        }

        // Timeout check
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        long elapsed = (now.tv_sec - t_start.tv_sec) * 1000 +
                       (now.tv_nsec - t_start.tv_nsec) / 1000000;
        if (elapsed > timeout_ms) {
            st = *ss_status;
            fprintf(stderr, "[SS] Load timeout (%u/%u words pushed) SS_STATUS=0x%08X "
                    "(busy=%d done=%d load_usedw=%d load_full=%d)\n",
                    idx, total_words, st,
                    !!(st & SS_STATUS_BUSY), !!(st & SS_STATUS_DONE),
                    (st >> SS_LOAD_USEDW_SHIFT) & 0xFF,
                    !!(st & SS_STATUS_LOAD_FULL));
            free(payload); free(ss_path);
            return -1;
        }
    }

    free(payload);

    // Wait for hardware to finish processing
    for (int w = 0; w < 500; w++) {
        st = *ss_status;
        if (st & SS_STATUS_DONE) break;
        usleep(1000);
    }

    if (!(st & SS_STATUS_DONE)) {
        fprintf(stderr, "[SS] Load did not complete SS_STATUS=0x%08X (busy=%d load_usedw=%d)\n",
                st, !!(st & SS_STATUS_BUSY), (st >> SS_LOAD_USEDW_SHIFT) & 0xFF);
        free(ss_path);
        return -1;
    }

    printf("[SS] Loaded slot %d OK\n", slot);

    // ---------------------------------------------------------------
    // VERIFY: disabled — data path proven correct (all 165473 words match).
    // Re-enable for future debugging if needed.
    // ---------------------------------------------------------------
#if 0
    {
        // Re-read payload from file for comparison
        FILE *vfp = fopen(ss_path, "rb");
        if (vfp) {
            ss_header_t vhdr;
            fread(&vhdr, 1, sizeof(vhdr), vfp);
            uint8_t *orig = (uint8_t *)malloc(vhdr.payload_size);
            if (orig && fread(orig, 1, vhdr.payload_size, vfp) == vhdr.payload_size) {
                fclose(vfp);

                // Wait for FSM idle
                usleep(5000);
                st = *ss_status;
                if (st & SS_STATUS_BUSY) {
                    printf("[SS-VERIFY] FSM still busy, skipping verify\n");
                } else {
                    // Trigger save
                    *ss_cmd = 0x01;
                    dmb();

                    uint32_t vtotal = vhdr.payload_size / 8;
                    uint8_t *vbuf = (uint8_t *)malloc(vhdr.payload_size);
                    uint32_t vidx = 0;

                    if (vbuf) {
                        struct timespec vt0;
                        clock_gettime(CLOCK_MONOTONIC, &vt0);
                        while (vidx < vtotal) {
                            st = *ss_status;
                            if (!(st & SS_STATUS_SAVE_EMPTY)) {
                                int usedw = (st >> SS_SAVE_USEDW_SHIFT) & 0xFF;
                                if (usedw == 0 && (st & SS_STATUS_SAVE_FULL)) usedw = 256;
                                if (usedw == 0) usedw = 1;
                                int batch = usedw;
                                if (vidx + (uint32_t)batch > vtotal) batch = (int)(vtotal - vidx);
                                for (int i = 0; i < batch; i++) {
                                    uint32_t vlo = *ss_lo;
                                    uint32_t vhi = *ss_hi;
                                    memcpy(vbuf + vidx * 8, &vlo, 4);
                                    memcpy(vbuf + vidx * 8 + 4, &vhi, 4);
                                    vidx++;
                                }
                            } else if (st & SS_STATUS_DONE) {
                                break;
                            }
                            struct timespec vnow;
                            clock_gettime(CLOCK_MONOTONIC, &vnow);
                            long ve = (vnow.tv_sec - vt0.tv_sec) * 1000 +
                                      (vnow.tv_nsec - vt0.tv_nsec) / 1000000;
                            if (ve > 5000) { printf("[SS-VERIFY] drain timeout\n"); break; }
                        }

                        if (vidx == vtotal) {
                            // Verify save also has header as last word; rotate it
                            uint8_t vhdr_word[8];
                            memcpy(vhdr_word, vbuf + (vtotal - 1) * 8, 8);
                            memmove(vbuf + 8, vbuf, (vtotal - 1) * 8);
                            memcpy(vbuf, vhdr_word, 8);

                            // Compare: report first 20 mismatches with word index
                            int mismatches = 0;
                            for (uint32_t wi = 0; wi < vtotal && mismatches < 20; wi++) {
                                if (memcmp(orig + wi * 8, vbuf + wi * 8, 8) != 0) {
                                    uint32_t o_lo, o_hi, v_lo, v_hi;
                                    memcpy(&o_lo, orig + wi * 8, 4);
                                    memcpy(&o_hi, orig + wi * 8 + 4, 4);
                                    memcpy(&v_lo, vbuf + wi * 8, 4);
                                    memcpy(&v_hi, vbuf + wi * 8 + 4, 4);
                                    // Classify word index
                                    const char *region = "?";
                                    if (wi == 0) region = "HEADER";
                                    else if (wi <= 64) region = "INTERNAL";
                                    else if (wi <= 96) region = "OAM";
                                    else if (wi <= 1120) region = "MAPRAM";
                                    else if (wi <= 132192) region = "CHR";
                                    else if (wi <= 132448) region = "CIRAM";
                                    else if (wi <= 132704) region = "WRAM";
                                    else region = "CARTRAM";
                                    printf("[SS-VERIFY] MISMATCH word %u (%s): "
                                           "loaded={%08X,%08X} readback={%08X,%08X}\n",
                                           wi, region, o_hi, o_lo, v_hi, v_lo);
                                    mismatches++;
                                }
                            }
                            if (mismatches == 0)
                                printf("[SS-VERIFY] All %u words match — load is correct\n", vtotal);
                            else
                                printf("[SS-VERIFY] %d mismatches found (showing first 20)\n", mismatches);
                        } else {
                            printf("[SS-VERIFY] Short drain: %u/%u\n", vidx, vtotal);
                        }
                        free(vbuf);
                    }
                }
                free(orig);
            } else {
                if (orig) free(orig);
                fclose(vfp);
            }
        }
    }
#endif

    free(ss_path);
    return 0;
}

// ---------------------------------------------------------------
// OSD menu drawing helpers
// ---------------------------------------------------------------
static void osd_set_cursor_range(void *map, int first_row, int last_row)
{
    volatile uint32_t *cfg1 = (volatile uint32_t *)((uint8_t *)map + OSD_CFG1_OFF);
    uint32_t val = *cfg1;
    val = (val & 0xFFFF0000) | ((uint32_t)(last_row & 0x1F) << 8) | (first_row & 0x1F);
    *cfg1 = val;
}

static void draw_main_menu(void *base, const char *rom_path, int has_ss)
{
    int osd_cols_val = 40;
    int osd_rows_val = 16;

    osd_clear(LGRAY, BLUE, 0);
    osd_box(0, 0, osd_rows_val - 1, osd_cols_val - 1, LCYAN, BLUE);

    char title[38];
    const char *bn = strrchr(rom_path, '/');
    bn = bn ? bn + 1 : rom_path;
    snprintf(title, sizeof(title), "RetroDE - %s", bn);
    osd_puts(1, 2, title, YELLOW, BLUE, 0);

    for (int c = 1; c < osd_cols_val - 1; c++)
        osd_putchar(2, c, BOX_H, LCYAN, BLUE, 0);

    osd_puts(3,  3, "Resume",        LGRAY, BLUE, 0);
    osd_puts(4,  3, "Reset Core",    LGRAY, BLUE, 0);
    osd_puts(5,  3, "Save SRAM",     LGRAY, BLUE, 0);
    osd_puts(6,  3, "Load SRAM",     LGRAY, BLUE, 0);
    if (has_ss)
        osd_puts(7, 3, "Save States >", LGRAY, BLUE, 0);
    else
        osd_puts(7, 3, "Save States   (n/a)", DGRAY, BLUE, 0);
    osd_puts(8,  3, "Diagnostics",   LGRAY, BLUE, 0);
    osd_puts(9,  3, "Exit Game",     LGRAY, BLUE, 0);

    for (int c = 1; c < osd_cols_val - 1; c++)
        osd_putchar(osd_rows_val - 2, c, BOX_H, LCYAN, BLUE, 0);
    osd_puts(osd_rows_val - 3, 2, "SELECT+START / LOGO: Toggle Menu", DGRAY, BLUE, 0);

    osd_set_cursor_range(base, 3, 9);
}

static void draw_savestate_menu(void *base, const char *rom_path)
{
    int osd_cols_val = 40;
    int osd_rows_val = 16;

    osd_clear(LGRAY, BLUE, 0);
    osd_box(0, 0, osd_rows_val - 1, osd_cols_val - 1, LCYAN, BLUE);

    osd_puts(1, 2, "Save States", YELLOW, BLUE, 0);

    for (int c = 1; c < osd_cols_val - 1; c++)
        osd_putchar(2, c, BOX_H, LCYAN, BLUE, 0);

    osd_puts(3, 3, "<< Back", LGRAY, BLUE, 0);

    // Show slot status (file exists + modification time)
    for (int s = 0; s < SS_MAX_SLOTS; s++) {
        char label[36];
        char *ss_path = derive_ss_path(rom_path, s);
        struct stat st;
        if (ss_path && stat(ss_path, &st) == 0) {
            struct tm *tm = localtime(&st.st_mtime);
            char ts[16];
            strftime(ts, sizeof(ts), "%m/%d %H:%M", tm);
            snprintf(label, sizeof(label), "Save Slot %d  [%s]", s, ts);
            osd_puts(4 + s, 3, label, LGRAY, BLUE, 0);
            snprintf(label, sizeof(label), "Load Slot %d  [%s]", s, ts);
            osd_puts(8 + s, 3, label, LGRAY, BLUE, 0);
        } else {
            snprintf(label, sizeof(label), "Save Slot %d  [empty]", s);
            osd_puts(4 + s, 3, label, LGRAY, BLUE, 0);
            snprintf(label, sizeof(label), "Load Slot %d  [empty]", s);
            osd_puts(8 + s, 3, label, DGRAY, BLUE, 0);
        }
        free(ss_path);
    }

    for (int c = 1; c < osd_cols_val - 1; c++)
        osd_putchar(osd_rows_val - 2, c, BOX_H, LCYAN, BLUE, 0);

    osd_set_cursor_range(base, 3, 11);
}

// HPS2FPGA_BASE defined in input_common.h
#define BRIDGE_SPAN          0x200000        // 2MB bridge window

// ABI v1.0 offsets
#define NES_CONFIG_OFF       0x00020         // Core-specific config (0x020–0x03C)
#define NES_DIAG_OFF         0x00300         // Diagnostics (0x300–0x33F)
#define NES_SAVE_OFF         0x080000        // Save BRAM data window (64KB)
#define NES_PRG_OFF          0x100000        // PRG ROM window (512KB)
#define NES_CHR_OFF          0x180000        // CHR ROM window (512KB)
#define PRG_WINDOW_MAX       (512U * 1024U)  // 512KB max PRG
#define CHR_WINDOW_MAX       (512U * 1024U)  // 512KB max CHR
#define SAVE_MAX             65536           // 64KB max save BRAM (hardware backing)

// iNES header (16 bytes)
typedef struct {
    uint8_t magic[4];       // "NES\x1A"
    uint8_t prg_pages;      // PRG ROM size in 16KB units
    uint8_t chr_pages;      // CHR ROM size in 8KB units
    uint8_t flags6;         // Mapper lower nibble, mirroring, battery, trainer
    uint8_t flags7;         // Mapper upper nibble, NES 2.0 identifier
    uint8_t flags8;         // PRG RAM size (iNES 1.0) or mapper/submapper (NES 2.0)
    uint8_t flags9;         // TV system (iNES 1.0) or upper CHR/PRG (NES 2.0)
    uint8_t flags10;        // TV system, PRG RAM
    uint8_t padding[5];     // Zero-filled
} ines_header_t;

static int is_nes20(const ines_header_t *hdr)
{
    return (hdr->flags7 & 0x0C) == 0x08;
}

static int get_mapper(const ines_header_t *hdr)
{
    int mapper = (hdr->flags6 >> 4) | (hdr->flags7 & 0xF0);
    if (is_nes20(hdr))
        mapper |= ((hdr->flags8 & 0x0F) << 8);
    return mapper;
}

// Get save RAM size in bytes from iNES header (0 = no save RAM).
// NES 2.0: flags10[7:4] shift-count for PRG-NVRAM; 0 = no NVRAM.
// iNES 1.0: flags8 × 8KB (0 = default 8KB when battery flag set).
// Capped at SAVE_MAX (64KB hardware backing).
static int get_save_size(const ines_header_t *hdr)
{
    int has_battery = (hdr->flags6 >> 1) & 1;
    if (!has_battery) return 0;

    if (is_nes20(hdr)) {
        int nvram_shift = (hdr->flags10 >> 4) & 0x0F;
        if (nvram_shift == 0) return 0;     // NES 2.0: nibble 0 = no NVRAM
        int size = 64 << nvram_shift;
        return (size > SAVE_MAX) ? SAVE_MAX : size;
    } else {
        int pages = hdr->flags8;
        if (pages == 0) pages = 1;  // iNES 1.0: 0 = 8KB default
        int size = pages * 8192;
        return (size > SAVE_MAX) ? SAVE_MAX : size;
    }
}

// Build mapper_flags[63:0] matching MiSTer NES core format.
// prg_pages_eff / chr_pages_eff are effective iNES-unit page counts
// (16KB for PRG, 8KB for CHR), already accounting for NES 2.0 extensions.
static uint64_t build_mapper_flags(const ines_header_t *hdr,
                                   int prg_pages_eff, int chr_pages_eff)
{
    uint64_t flags = 0;

    int mapper = get_mapper(hdr);
    int mirroring = hdr->flags6 & 1;
    int has_battery = (hdr->flags6 >> 1) & 1;
    int four_screen = (hdr->flags6 >> 3) & 1;
    int has_chr_ram = (chr_pages_eff == 0) ? 1 : 0;
    int nes20 = is_nes20(hdr);

    // Size exponents: ceil(log2(pages)) — used by some mappers for bank sizing
    int prg_exp = 0;
    if (prg_pages_eff > 1) {
        int temp = prg_pages_eff - 1;
        while (temp > 0) { prg_exp++; temp >>= 1; }
    }

    int chr_exp = 0;
    if (chr_pages_eff > 1) {
        int temp = chr_pages_eff - 1;
        while (temp > 0) { chr_exp++; temp >>= 1; }
    }

    // [7:0]   mapper number
    flags |= (mapper & 0xFF);
    // [10:8]  prg_size exponent
    flags |= ((uint64_t)(prg_exp & 7) << 8);
    // [13:11] chr_size exponent
    flags |= ((uint64_t)(chr_exp & 7) << 11);
    // [14]    mirroring (0=H, 1=V)
    flags |= ((uint64_t)mirroring << 14);
    // [15]    has_chr_ram
    flags |= ((uint64_t)has_chr_ram << 15);
    // [16]    four_screen
    flags |= ((uint64_t)four_screen << 16);
    // [20:17] mapper[11:8] (NES 2.0 extends mapper to 12 bits)
    // [24:21] submapper (NES 2.0 only, from header byte 8 upper nibble)
    if (nes20) {
        flags |= ((uint64_t)((mapper >> 8) & 0x0F) << 17);
        int submapper = (hdr->flags8 >> 4) & 0x0F;
        flags |= ((uint64_t)submapper << 21);
    }
    // [25]    has_saves (battery)
    flags |= ((uint64_t)has_battery << 25);

    if (nes20) {
        // [29:26] prgram size (shift-count encoding, decoded by cart.sv)
        flags |= ((uint64_t)(hdr->flags10 & 0x0F) << 26);
        // [34:31] prg_nvram size
        flags |= ((uint64_t)((hdr->flags10 >> 4) & 0x0F) << 31);
        // [35]    is_nes20
        flags |= ((uint64_t)1 << 35);
    }

    return flags;
}

// Page mask for cart.sv: next_power_of_2(num_2kb_pages) - 1
// cart.sv masks prg_aout[20:11] and chr_aout[19:11] in 2KB page units.
// Input: number of 2KB pages (NOT iNES page count!)
static uint32_t compute_page_mask(int num_2k_pages)
{
    if (num_2k_pages <= 1) return 0;
    uint32_t mask = 1;
    while (mask < (uint32_t)num_2k_pages) mask <<= 1;
    return mask - 1;
}

// Push ROM data to bridge via explicit volatile uint32_t stores.
// Each store becomes a single-beat AXI4 write that the bridge serializes
// into 4 × 1-byte SDRAM writes.
static void push_rom_data(volatile uint8_t *base, uint32_t window_off,
                          const uint8_t *buf, uint32_t len)
{
    volatile uint32_t *dst = (volatile uint32_t *)(base + window_off);
    uint32_t words = (len + 3) / 4;
    for (uint32_t i = 0; i < words; i++) {
        uint32_t word = 0;
        uint32_t remaining = len - i * 4;
        uint32_t chunk = (remaining >= 4) ? 4 : remaining;
        memcpy(&word, buf + i * 4, chunk);
        dst[i] = word;
    }
}

// Derive .srm path from ROM path (replace extension with .srm)
static char *derive_srm_path(const char *rom_path)
{
    size_t len = strlen(rom_path);
    char *srm = (char *)malloc(len + 5);  // worst case: no ext + ".srm\0"
    if (!srm) return NULL;
    strcpy(srm, rom_path);

    char *dot = strrchr(srm, '.');
    char *slash = strrchr(srm, '/');
    if (dot && (!slash || dot > slash))
        strcpy(dot, ".srm");
    else
        strcat(srm, ".srm");
    return srm;
}

// Load .srm file into save BRAM window (call with nes_reset=1 or core paused)
static int load_srm(volatile uint8_t *base, const char *srm_path, int save_size)
{
    FILE *fp = fopen(srm_path, "rb");
    if (!fp) return -1;  // file doesn't exist

    uint8_t buf[SAVE_MAX];
    memset(buf, 0, save_size);
    size_t n = fread(buf, 1, save_size, fp);
    fclose(fp);

    if (n == 0) return -1;

    // Diagnostic: dump first 32 bytes being loaded
    printf("[LOAD-DIAG] Loading %d bytes from %s (file had %zu). First 32:", save_size, srm_path, n);
    for (int i = 0; i < 32 && i < save_size; i++)
        printf(" %02X", buf[i]);
    printf("\n");

    volatile uint32_t *dst = (volatile uint32_t *)(base + NES_SAVE_OFF);
    for (uint32_t i = 0; i < (uint32_t)save_size / 4; i++) {
        uint32_t word;
        memcpy(&word, buf + i * 4, 4);
        dst[i] = word;
    }
    dmb();

    // Readback verification: re-read first 8 words and compare
    volatile uint32_t *vrfy = (volatile uint32_t *)(base + NES_SAVE_OFF);
    int mismatch = 0;
    for (uint32_t i = 0; i < 8; i++) {
        uint32_t expected, actual;
        memcpy(&expected, buf + i * 4, 4);
        actual = vrfy[i];
        if (actual != expected) {
            printf("[LOAD-DIAG] MISMATCH word %u: wrote 0x%08X, read 0x%08X\n", i, expected, actual);
            mismatch++;
        }
    }
    if (!mismatch)
        printf("[LOAD-DIAG] Readback OK (first 32 bytes verified)\n");

    return (int)n;
}

// Zero the save BRAM window (prevent stale data from previous title)
static void zero_save_bram(volatile uint8_t *base, int size)
{
    volatile uint32_t *dst = (volatile uint32_t *)(base + NES_SAVE_OFF);
    for (uint32_t i = 0; i < (uint32_t)size / 4; i++)
        dst[i] = 0;
    dmb();
}

// Read the save write sequence counter (increments on every core SRAM write).
static uint32_t read_save_seq(volatile uint8_t *base)
{
    volatile uint32_t *reg = (volatile uint32_t *)(base + SAVE_SEQ_OFF);
    return *reg;
}

// Save BRAM to .srm file — no core pause, seq-based consistency check.
// Reads BRAM while core runs. Compares save_write_seq before/after to detect
// torn snapshots. Retries up to 5 times if a write occurred during the read.
// Uses temp file + fsync + rename for crash safety.
static int save_srm(volatile uint8_t *base, const char *srm_path, int save_size)
{
    volatile uint32_t *osd_ctrl_reg = (volatile uint32_t *)(base + OSD_CTRL_OFF);
    uint8_t buf[SAVE_MAX];
    volatile uint32_t *src = (volatile uint32_t *)(base + NES_SAVE_OFF);
    int consistent = 0;

    for (int attempt = 0; attempt < 5; attempt++) {
        uint32_t seq0 = read_save_seq(base);
        dmb();

        // Read BRAM (core still running — dual-port M20K handles concurrent access)
        for (uint32_t i = 0; i < (uint32_t)save_size / 4; i++) {
            uint32_t word = src[i];
            memcpy(buf + i * 4, &word, 4);
        }

        dmb();
        uint32_t seq1 = read_save_seq(base);

        if (seq0 == seq1) {
            consistent = 1;
            break;
        }
        // SRAM write occurred during read — retry
        printf("[SAVE] Seq mismatch (%u→%u), retry %d/5\n", seq0, seq1, attempt + 1);
        usleep(1000);  // brief pause before retry
    }

    if (!consistent) {
        fprintf(stderr, "[SAVE] Failed to get consistent snapshot after 5 retries — skipping\n");
        return -1;  // don't write torn data or clear dirty flag; autosave will retry
    }

    // Diagnostic: count non-zero bytes and dump first 32 bytes
    int nonzero = 0;
    for (int i = 0; i < save_size; i++)
        if (buf[i]) nonzero++;
    printf("[SAVE-DIAG] %d/%d bytes non-zero. First 32:", nonzero, save_size);
    for (int i = 0; i < 32 && i < save_size; i++)
        printf(" %02X", buf[i]);
    printf("\n");

    // Write to temp file, fsync, then rename for atomicity
    char tmp_path[512];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", srm_path);

    int fd_srm = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd_srm < 0) {
        perror("open .srm.tmp for write");
        return -1;
    }

    ssize_t n = write(fd_srm, buf, save_size);
    if (n != save_size) {
        perror("write .srm.tmp");
        close(fd_srm);
        unlink(tmp_path);
        return -1;
    }

    fsync(fd_srm);
    close(fd_srm);

    if (rename(tmp_path, srm_path) != 0) {
        perror("rename .srm.tmp -> .srm");
        unlink(tmp_path);
        return -1;
    }

    // File write succeeded — now clear dirty flag via CORE_PULSE
    volatile uint32_t *pulse_reg = (volatile uint32_t *)(base + CORE_PULSE_OFF);
    *pulse_reg = CORE_PULSE_DIRTY_CLR;
    dmb();

    return 0;
}

static void osd_force_close(volatile uint8_t *base)
{
    volatile uint32_t *osd_ctrl_reg = (volatile uint32_t *)(base + OSD_CTRL_OFF);
    uint32_t cur = *osd_ctrl_reg;
    *osd_ctrl_reg = cur | OSD_CTRL_FORCE_CLOSE;
    dmb();
}

int main(int argc, char *argv[])
{
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <game.nes> [--reset] [--stop] [--info] [--status] [--save] [--no-monitor]\n", argv[0]);
        return 1;
    }

    int info_only = 0;
    int reset_only = 0;
    int stop_only = 0;
    int status_only = 0;
    int save_only = 0;
    int monitor_mode = 1;
    const char *rom_path = NULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--info") == 0)
            info_only = 1;
        else if (strcmp(argv[i], "--reset") == 0)
            reset_only = 1;
        else if (strcmp(argv[i], "--stop") == 0)
            stop_only = 1;
        else if (strcmp(argv[i], "--status") == 0)
            status_only = 1;
        else if (strcmp(argv[i], "--save") == 0)
            save_only = 1;
        else if (strcmp(argv[i], "--no-monitor") == 0)
            monitor_mode = 0;
        else
            rom_path = argv[i];
    }

    // Map bridge
    int fd = open("/dev/mem", O_RDWR | O_SYNC);
    if (fd < 0) {
        perror("open /dev/mem");
        return 1;
    }

    volatile uint8_t *base = (volatile uint8_t *)mmap(NULL, BRIDGE_SPAN,
        PROT_READ | PROT_WRITE, MAP_SHARED, fd, HPS2FPGA_BASE);
    if (base == MAP_FAILED) {
        perror("mmap");
        close(fd);
        return 1;
    }

    // ABI v1.0 register pointers
    volatile uint32_t *core_ctrl  = (volatile uint32_t *)(base + CORE_CTRL_OFF);
    volatile uint32_t *core_pulse = (volatile uint32_t *)(base + CORE_PULSE_OFF);
    volatile uint32_t *cfg = (volatile uint32_t *)(base + NES_CONFIG_OFF);
    volatile uint32_t *diag = (volatile uint32_t *)(base + NES_DIAG_OFF);
    volatile uint32_t *core_status_reg = (volatile uint32_t *)(base + CORE_STATUS_OFF);

    // Handle --status (read ABI identity + diagnostics)
    if (status_only) {
        uint32_t id = *(volatile uint32_t *)(base + CORE_ID_OFF);
        uint32_t ver = *(volatile uint32_t *)(base + ABI_VERSION_OFF);
        uint32_t cs = *core_status_reg;
        printf("CORE_ID:    0x%08X (%.4s)\n", id, (char *)&id);
        printf("ABI_VERSION: 0x%04X\n", ver & 0xFFFF);
        printf("CORE_STATUS: 0x%08X\n", cs);
        printf("  core_ready:  %d\n", (cs >> 0) & 1);
        printf("  core_paused: %d\n", (cs >> 1) & 1);
        printf("  rom_loaded:  %d\n", (cs >> 2) & 1);
        printf("  osd_active:  %d\n", (cs >> 3) & 1);
        printf("Stall cycles (last frame): %u\n", diag[0]);
        munmap((void *)base, BRIDGE_SPAN);
        close(fd);
        return 0;
    }

    // Handle --reset (pulse reset bit in CORE_CTRL)
    if (reset_only) {
        uint32_t val = *core_ctrl;
        *core_ctrl = val | CORE_CTRL_RESET;   // set reset
        dmb();
        usleep(1000);
        *core_ctrl = val & ~CORE_CTRL_RESET;  // clear reset
        dmb();
        printf("NES reset pulse sent.\n");
        munmap((void *)base, BRIDGE_SPAN);
        close(fd);
        return 0;
    }

    // Handle --stop (hold reset + clear rom_loaded)
    if (stop_only) {
        *core_ctrl = CORE_CTRL_RESET;  // reset=1, rom_loaded=0
        dmb();
        usleep(1000);

        uint32_t cs = *core_status_reg;
        printf("NES stopped.\n");
        printf("CORE_STATUS: 0x%08X\n", cs);
        printf("  core_ready:  %d\n", (cs >> 0) & 1);
        printf("  core_paused: %d\n", (cs >> 1) & 1);
        printf("  rom_loaded:  %d\n", (cs >> 2) & 1);

        munmap((void *)base, BRIDGE_SPAN);
        close(fd);
        return 0;
    }

    // Handle --save (read save BRAM and write to .srm file)
    if (save_only) {
        if (!rom_path) {
            fprintf(stderr, "Error: --save requires ROM path to derive .srm filename\n");
            munmap((void *)base, BRIDGE_SPAN);
            close(fd);
            return 1;
        }

        // Parse header to check battery flag
        FILE *hdr_fp = fopen(rom_path, "rb");
        if (!hdr_fp) {
            perror("fopen ROM");
            munmap((void *)base, BRIDGE_SPAN);
            close(fd);
            return 1;
        }
        ines_header_t save_hdr;
        if (fread(&save_hdr, 1, sizeof(save_hdr), hdr_fp) != sizeof(save_hdr) ||
            memcmp(save_hdr.magic, "NES\x1A", 4) != 0) {
            fprintf(stderr, "Error: invalid iNES file\n");
            fclose(hdr_fp);
            munmap((void *)base, BRIDGE_SPAN);
            close(fd);
            return 1;
        }
        fclose(hdr_fp);

        int battery = (save_hdr.flags6 >> 1) & 1;
        if (!battery) {
            printf("ROM has no battery flag — nothing to save.\n");
            munmap((void *)base, BRIDGE_SPAN);
            close(fd);
            return 0;
        }

        char *srm_path = derive_srm_path(rom_path);
        if (!srm_path) {
            fprintf(stderr, "Error: failed to allocate .srm path\n");
            munmap((void *)base, BRIDGE_SPAN);
            close(fd);
            return 1;
        }

        int ss = get_save_size(&save_hdr);
        if (ss == 0) ss = 8192;  // fallback for battery ROMs
        printf("Saving SRAM to %s (%d bytes)...\n", srm_path, ss);
        int rc = save_srm(base, srm_path, ss);
        if (rc == 0)
            printf("Save complete (%d bytes).\n", ss);
        else
            fprintf(stderr, "Save failed!\n");

        free(srm_path);
        munmap((void *)base, BRIDGE_SPAN);
        close(fd);
        return (rc == 0) ? 0 : 1;
    }

    if (!rom_path) {
        fprintf(stderr, "Error: no ROM file specified\n");
        munmap((void *)base, BRIDGE_SPAN);
        close(fd);
        return 1;
    }

    // Open ROM file
    FILE *rom_fp = fopen(rom_path, "rb");
    if (!rom_fp) {
        perror("fopen ROM");
        munmap((void *)base, BRIDGE_SPAN);
        close(fd);
        return 1;
    }

    // Read and validate iNES header
    ines_header_t hdr;
    if (fread(&hdr, 1, sizeof(hdr), rom_fp) != sizeof(hdr)) {
        fprintf(stderr, "Error: couldn't read iNES header\n");
        fclose(rom_fp);
        munmap((void *)base, BRIDGE_SPAN);
        close(fd);
        return 1;
    }

    if (memcmp(hdr.magic, "NES\x1A", 4) != 0) {
        fprintf(stderr, "Error: not a valid iNES file (bad magic)\n");
        fclose(rom_fp);
        munmap((void *)base, BRIDGE_SPAN);
        close(fd);
        return 1;
    }

    int mapper = get_mapper(&hdr);
    int has_trainer = (hdr.flags6 >> 2) & 1;
    int mirroring = hdr.flags6 & 1;
    int four_screen = (hdr.flags6 >> 3) & 1;
    int has_battery = (hdr.flags6 >> 1) & 1;
    int save_size = get_save_size(&hdr);

    // Compute PRG/CHR sizes — NES 2.0 extends beyond the 8-bit page fields
    uint32_t prg_bytes, chr_bytes;
    if (is_nes20(&hdr)) {
        int prg_msb = hdr.flags9 & 0x0F;
        int chr_msb = (hdr.flags9 >> 4) & 0x0F;
        if (prg_msb == 0x0F) {
            unsigned e = hdr.prg_pages >> 2;
            unsigned m = (hdr.prg_pages & 3) * 2 + 1;
            if (e >= 31) {
                fprintf(stderr, "Error: PRG exponent %u out of range (corrupt NES 2.0 header?)\n", e);
                fclose(rom_fp); munmap((void *)base, BRIDGE_SPAN); close(fd); return 1;
            }
            prg_bytes = (1U << e) * m;
        } else {
            prg_bytes = ((prg_msb << 8) | hdr.prg_pages) * 16384U;
        }
        if (chr_msb == 0x0F) {
            unsigned e = hdr.chr_pages >> 2;
            unsigned m = (hdr.chr_pages & 3) * 2 + 1;
            if (e >= 31) {
                fprintf(stderr, "Error: CHR exponent %u out of range (corrupt NES 2.0 header?)\n", e);
                fclose(rom_fp); munmap((void *)base, BRIDGE_SPAN); close(fd); return 1;
            }
            chr_bytes = (1U << e) * m;
        } else {
            chr_bytes = ((chr_msb << 8) | hdr.chr_pages) * 8192U;
        }
    } else {
        prg_bytes = hdr.prg_pages * 16384U;
        chr_bytes = hdr.chr_pages * 8192U;
    }

    // Effective page counts for mapper flags (iNES units: 16KB PRG, 8KB CHR)
    int prg_pages_eff = (prg_bytes > 0) ? (prg_bytes + 16383) / 16384 : 0;
    int chr_pages_eff = (chr_bytes > 0) ? (chr_bytes + 8191) / 8192 : 0;

    // NES 2.0 misc ROM detection (byte 14 bits [1:0] = misc area count)
    uint32_t misc_bytes = 0;
    if (is_nes20(&hdr)) {
        int misc_areas = hdr.padding[3] & 0x03;
        if (misc_areas > 0) {
            long saved_pos = ftell(rom_fp);
            fseek(rom_fp, 0, SEEK_END);
            long file_size = ftell(rom_fp);
            fseek(rom_fp, saved_pos, SEEK_SET);
            long header_and_trainer = 16 + (has_trainer ? 512 : 0);
            long known_data = header_and_trainer + prg_bytes + chr_bytes;
            if (file_size > known_data) {
                misc_bytes = (uint32_t)(file_size - known_data);
            }
        }
    }

    printf("ROM: %s\n", rom_path);
    printf("Format: %s\n", is_nes20(&hdr) ? "NES 2.0" : "iNES 1.0");
    printf("Mapper: %d\n", mapper);
    printf("PRG ROM: %u KB (%d x 16KB pages)\n", prg_bytes / 1024, prg_pages_eff);
    printf("CHR ROM: %u KB (%d x 8KB pages)%s\n", chr_bytes / 1024, chr_pages_eff,
           chr_pages_eff == 0 ? " [CHR RAM]" : "");
    printf("Mirroring: %s%s\n",
           four_screen ? "4-screen" : (mirroring ? "Vertical" : "Horizontal"),
           has_battery ? " + Battery" : "");
    printf("Save BRAM: %s, save_size=%d bytes\n",
           has_battery ? "battery" : "none", save_size);
    if (has_trainer) printf("Trainer: yes (512 bytes)\n");
    if (misc_bytes > 0) printf("Misc ROM: %u bytes\n", misc_bytes);

    // Check ROM fits within bridge windows
    if (prg_bytes > PRG_WINDOW_MAX) {
        fprintf(stderr, "Error: PRG %uKB exceeds 512KB bridge window\n", prg_bytes / 1024);
        fclose(rom_fp);
        munmap((void *)base, BRIDGE_SPAN);
        close(fd);
        return 1;
    }
    if (chr_bytes > CHR_WINDOW_MAX) {
        fprintf(stderr, "Error: CHR %uKB exceeds 512KB bridge window\n", chr_bytes / 1024);
        fclose(rom_fp);
        munmap((void *)base, BRIDGE_SPAN);
        close(fd);
        return 1;
    }

    if (info_only) {
        fclose(rom_fp);
        munmap((void *)base, BRIDGE_SPAN);
        close(fd);
        return 0;
    }

    // Skip trainer if present
    if (has_trainer) {
        fseek(rom_fp, 512, SEEK_CUR);
    }

    // Read ROM data into heap buffers (NOT directly into MMIO)
    uint8_t *prg_buf = NULL;
    uint8_t *chr_buf = NULL;

    if (prg_bytes > 0) {
        prg_buf = (uint8_t *)malloc(prg_bytes);
        if (!prg_buf) {
            fprintf(stderr, "Error: failed to allocate %u bytes for PRG buffer\n", prg_bytes);
            fclose(rom_fp); munmap((void *)base, BRIDGE_SPAN); close(fd); return 1;
        }
        size_t n = fread(prg_buf, 1, prg_bytes, rom_fp);
        if (n != prg_bytes) {
            fprintf(stderr, "Error: PRG read %zu bytes, expected %u (truncated ROM?)\n", n, prg_bytes);
            free(prg_buf); fclose(rom_fp); munmap((void *)base, BRIDGE_SPAN); close(fd); return 1;
        }
    }

    if (chr_bytes > 0) {
        chr_buf = (uint8_t *)malloc(chr_bytes);
        if (!chr_buf) {
            fprintf(stderr, "Error: failed to allocate %u bytes for CHR buffer\n", chr_bytes);
            free(prg_buf); fclose(rom_fp); munmap((void *)base, BRIDGE_SPAN); close(fd); return 1;
        }
        size_t n = fread(chr_buf, 1, chr_bytes, rom_fp);
        if (n != chr_bytes) {
            fprintf(stderr, "Error: CHR read %zu bytes, expected %u (truncated ROM?)\n", n, chr_bytes);
            free(chr_buf); free(prg_buf); fclose(rom_fp);
            munmap((void *)base, BRIDGE_SPAN); close(fd); return 1;
        }
    }

    fclose(rom_fp);

    // ========================================================================
    // Reset sequence (must match nes_core_wrapper_sdram.sv expectations)
    // ========================================================================

    // Step 1: Assert reset, clear rom_loaded → unlocks ROM writes in bridge
    //         Rising edge of reset while !nes_dma_done triggers WRAM clear
    //         in nes_core_wrapper_sdram.sv (line 165). WRAM clear takes ~100 us.
    printf("Asserting NES reset...\n");
    *core_ctrl = CORE_CTRL_RESET;  // reset=1, rom_loaded=0
    dmb();
    usleep(1000);     // 1ms — plenty for WRAM clear (~100 us for 2KB)

    // Step 2: Write core-specific config registers (0x020–0x03C)
    uint64_t mapper_flags = build_mapper_flags(&hdr, prg_pages_eff, chr_pages_eff);
    uint32_t prg_mask = compute_page_mask((prg_bytes + 2047) / 2048);
    uint32_t chr_mask = (chr_bytes > 0) ? compute_page_mask((chr_bytes + 2047) / 2048)
                                        : compute_page_mask(4);  // CHR RAM: 8KB = 4 pages

    cfg[0] = (uint32_t)(mapper_flags & 0xFFFFFFFF);   // 0x020: mapper_flags[31:0]
    cfg[1] = (uint32_t)(mapper_flags >> 32);           // 0x024: mapper_flags[63:32]
    cfg[2] = prg_bytes;                                 // 0x028: prg_size
    cfg[3] = chr_bytes;                                 // 0x02C: chr_size
    cfg[4] = prg_mask;                                  // 0x030: prg_mask
    cfg[5] = chr_mask;                                  // 0x034: chr_mask
    cfg[6] = misc_bytes;                                // 0x038: misc_size
    dmb();

    printf("Config written: mapper=%d, flags=0x%016llX\n", mapper,
           (unsigned long long)mapper_flags);
    printf("  prg_mask=0x%X, chr_mask=0x%X\n", prg_mask, chr_mask);

    // Step 3: Push ROM data via volatile uint32_t stores → SDRAM
    if (prg_bytes > 0) {
        printf("Writing PRG ROM (%u KB) to SDRAM...\n", prg_bytes / 1024);
        push_rom_data(base, NES_PRG_OFF, prg_buf, prg_bytes);
        dmb();
    }

    if (chr_bytes > 0) {
        printf("Writing CHR ROM (%u KB) to SDRAM...\n", chr_bytes / 1024);
        push_rom_data(base, NES_CHR_OFF, chr_buf, chr_bytes);
        dmb();
    } else {
        printf("CHR RAM mode - no CHR ROM to write.\n");
    }

    // Compute SHA-256 of PRG+CHR for savestate ROM identity
    {
        size_t hash_len = prg_bytes + chr_bytes;
        uint8_t *hash_buf = (uint8_t *)malloc(hash_len > 0 ? hash_len : 1);
        if (hash_buf) {
            if (prg_bytes > 0) memcpy(hash_buf, prg_buf, prg_bytes);
            if (chr_bytes > 0) memcpy(hash_buf + prg_bytes, chr_buf, chr_bytes);
            sha256_hash(hash_buf, hash_len, g_rom_sha256);
            free(hash_buf);
            printf("ROM SHA-256: ");
            for (int i = 0; i < 32; i++) printf("%02x", g_rom_sha256[i]);
            printf("\n");
        }
    }
    // Store globals for savestate functions
    g_mapper = mapper;
    g_prg_bytes = prg_bytes;
    g_chr_bytes = chr_bytes;
    g_save_size = save_size;
    g_mapper_flags = mapper_flags;

    free(prg_buf);
    free(chr_buf);

    // Step 4: Assert rom_loaded (nes_dma_done goes high in wrapper)
    //         nes_reset still asserted — no WRAM clear re-trigger since nes_dma_done=1
    int has_ext_audio = 0;
    switch (mapper) {
        case 24: case 26:   // VRC6
        case 85:            // VRC7 (OPLL)
        case 19:            // Namco 163
        case 69:            // Sunsoft 5B (FME-7)
        case 20:            // FDS
        case 5:             // MMC5
            has_ext_audio = 1;
            break;
    }

    // Write sys_type + audio to core-specific config (0x03C)
    uint32_t sys_audio = 0;
    sys_audio |= (0 << 2);   // sys_type = NTSC
    sys_audio |= (1 << 4);   // int_audio = enabled
    if (has_ext_audio)
        sys_audio |= (1 << 5);   // ext_audio = enabled only for expansion mappers
    cfg[7] = sys_audio;       // 0x03C: SYS_AUDIO
    dmb();

    // Set CORE_CTRL: reset=1 (still held) + rom_loaded=1
    *core_ctrl = CORE_CTRL_RESET | CORE_CTRL_ROM_LOADED;
    dmb();
    usleep(100);  // let rom_loaded propagate

    // Step 4b: Zero save BRAM (prevent stale data), then load .srm if battery game
    zero_save_bram(base, SAVE_MAX);
    if (has_battery && save_size > 0) {
        char *srm_path = derive_srm_path(rom_path);
        if (srm_path) {
            int srm_loaded = load_srm(base, srm_path, save_size);
            if (srm_loaded > 0)
                printf("Loaded save: %s (%d bytes, save_size=%d)\n", srm_path, srm_loaded, save_size);
            else
                printf("No .srm found — save BRAM zeroed.\n");
            free(srm_path);
        }
    }

    // Step 4c: Write OSD menu content to tile RAM (while nes_reset still held)
    {
        int osd_cols_val = 40;
        int osd_rows_val = 16;
        int x_chars = (80 - osd_cols_val) / 2;  // 20
        int y_chars = (45 - osd_rows_val) / 2;  // 14

        uint8_t hi_attr = ATTR(WHITE, CYAN, 0);
        uint8_t norm_attr = ATTR(LGRAY, BLUE, 0);

        osd_setup((void *)base, osd_cols_val, osd_rows_val, x_chars, y_chars,
                  3, 9, hi_attr, norm_attr);

        // Check mapper savestate support
        volatile uint32_t *ss_st = (volatile uint32_t *)(base + SS_STATUS_OFF_SS);
        int has_ss = (*ss_st & SS_STATUS_MAPPER_SS) ? 1 : 0;

        draw_main_menu((void *)base, rom_path, has_ss);

        osd_enable((void *)base, 1, 1);
        dmb();
        printf("OSD menu written (%dx%d, mapper_has_ss=%d).\n",
               osd_cols_val, osd_rows_val, has_ss);
    }

    // Step 5: Release reset → core starts executing, ROM writes now locked
    *core_ctrl = CORE_CTRL_ROM_LOADED;  // reset=0, rom_loaded=1
    dmb();

    printf("\nROM loaded and core released.\n");
    printf("  CORE_CTRL: 0x%X (rom_loaded=1)\n", *core_ctrl);
    printf("  SYS_AUDIO: 0x%X (NTSC, int_audio=1, ext_audio=%d)\n",
           sys_audio, has_ext_audio);

    // Read back status for verification
    usleep(1000);  // let core start
    uint32_t cs = *core_status_reg;
    printf("\nCORE_STATUS: 0x%08X\n", cs);
    printf("  core_ready:  %d\n", (cs >> 0) & 1);
    printf("  core_paused: %d\n", (cs >> 1) & 1);
    printf("  rom_loaded:  %d\n", (cs >> 2) & 1);
    printf("  osd_active:  %d\n", (cs >> 3) & 1);

    // --monitor: poll OSD_TRIGGER for menu actions
    if (monitor_mode) {
        g_mon_running = 1;
        signal(SIGINT, sighandler_monitor);
        signal(SIGTERM, sighandler_monitor);

        int menu_first = 3;
        menu_ctx_t menu_ctx = MENU_MAIN;
        char *srm_path = has_battery ? derive_srm_path(rom_path) : NULL;

        // Check mapper savestate support (re-read after core release)
        volatile uint32_t *ss_st_reg = (volatile uint32_t *)(base + SS_STATUS_OFF_SS);
        int has_ss = (*ss_st_reg & SS_STATUS_MAPPER_SS) ? 1 : 0;

        // Redraw menu with correct has_ss (initial draw was before core release)
        draw_main_menu((void *)base, rom_path, has_ss);

        // Auto-save state: trigger on dirty + quiescence (no SRAM writes for 2s)
        uint32_t last_save_seq = read_save_seq(base);
        struct timespec last_write_time;
        clock_gettime(CLOCK_MONOTONIC, &last_write_time);

        printf("\nMonitor mode active. Polling OSD triggers (Ctrl+C to quit).\n");
        if (srm_path)
            printf("Auto-save enabled for battery game: %s\n", srm_path);
        printf("Mapper savestate support: %s\n", has_ss ? "yes" : "no");

        while (g_mon_running) {
            volatile uint32_t *trig_reg = (volatile uint32_t *)(base + OSD_TRIGGER_OFF);
            uint32_t trig = *trig_reg;

            // ----------------------------------------------------------
            // A button (OSD_TRIG_ACTION) = select/confirm current row
            // ----------------------------------------------------------
            if (trig & OSD_TRIG_ACTION) {
                int action_row = (trig >> OSD_TRIG_ROW_SHIFT) & 0x1F;
                int offset = action_row - menu_first;

                if (menu_ctx == MENU_MAIN) {
                    switch (offset) {
                        case 0:  // Resume
                            printf("[OSD] Resume\n");
                            osd_force_close(base);
                            break;
                        case 1:  // Reset Core
                        {
                            printf("[OSD] Reset Core\n");
                            uint32_t val = *core_ctrl;
                            *core_ctrl = val | CORE_CTRL_RESET;
                            dmb();
                            usleep(1000);
                            *core_ctrl = val & ~CORE_CTRL_RESET;
                            dmb();
                            osd_force_close(base);
                            break;
                        }
                        case 2:  // Save SRAM
                            if (srm_path && save_size > 0) {
                                printf("[OSD] Save SRAM to %s\n", srm_path);
                                if (save_srm(base, srm_path, save_size) == 0)
                                    printf("[OSD] Save OK\n");
                                else
                                    printf("[OSD] Save FAILED\n");
                            } else {
                                printf("[OSD] No battery — skip save\n");
                            }
                            break;
                        case 3:  // Load SRAM
                            if (srm_path) {
                                printf("[OSD] Load SRAM from %s\n", srm_path);
                                volatile uint32_t *osd_cr = (volatile uint32_t *)(base + OSD_CTRL_OFF);
                                volatile uint32_t *osd_sr = (volatile uint32_t *)(base + OSD_STATUS_OFF);
                                uint32_t prev_oc = *osd_cr;
                                *osd_cr = prev_oc | OSD_CTRL_SAVE_PAUSE;
                                dmb();
                                int lp = 0;
                                for (int w = 0; w < 2000; w++) {
                                    if (*core_status_reg & CORE_STATUS_PAUSED) { lp = 1; break; }
                                    usleep(10);
                                }
                                if (!lp) {
                                    printf("[OSD] Load SRAM: core did not pause\n");
                                    *osd_cr = prev_oc;
                                    dmb();
                                } else {
                                    int n = load_srm(base, srm_path, save_size);
                                    *osd_cr = prev_oc & ~OSD_CTRL_SAVE_PAUSE;
                                    dmb();
                                    if (n > 0)
                                        printf("[OSD] Loaded %d bytes\n", n);
                                    else
                                        printf("[OSD] No .srm file found\n");
                                }
                            }
                            break;
                        case 4:  // Save States >
                            if (has_ss) {
                                printf("[OSD] Entering Save States submenu\n");
                                menu_ctx = MENU_SAVESTATES;
                                draw_savestate_menu((void *)base, rom_path);
                            } else {
                                printf("[OSD] Mapper does not support savestates\n");
                            }
                            break;
                        case 5:  // Diagnostics
                            printf("[OSD] Diagnostics (stub)\n");
                            break;
                        case 6:  // Exit Game
                            if (srm_path && save_size > 0) {
                                printf("[OSD] Auto-saving SRAM before exit...\n");
                                if (save_srm(base, srm_path, save_size) == 0)
                                    printf("[OSD] Save OK\n");
                                else
                                    printf("[OSD] Save FAILED\n");
                            }
                            printf("[OSD] Exit Game\n");
                            *core_ctrl = CORE_CTRL_RESET;  // reset=1, rom_loaded=0
                            dmb();
                            osd_enable((void *)base, 0, 0);
                            g_mon_running = 0;
                            break;
                    }
                } else if (menu_ctx == MENU_SAVESTATES) {
                    if (offset == 0) {
                        // << Back — return to main menu, OSD stays open
                        printf("[OSD] Back to main menu\n");
                        menu_ctx = MENU_MAIN;
                        draw_main_menu((void *)base, rom_path, has_ss);
                    } else if (offset >= 1 && offset <= 4) {
                        // Save Slot 0-3
                        int slot = offset - 1;
                        printf("[OSD] Save state slot %d\n", slot);
                        if (save_state(base, rom_path, slot) == 0) {
                            printf("[OSD] Save state OK\n");
                            draw_savestate_menu((void *)base, rom_path);  // refresh timestamps
                        } else {
                            printf("[OSD] Save state FAILED\n");
                        }
                    } else if (offset >= 5 && offset <= 8) {
                        // Load Slot 0-3
                        int slot = offset - 5;
                        printf("[OSD] Load state slot %d\n", slot);
                        if (load_state(base, rom_path, slot) == 0) {
                            printf("[OSD] Load state OK\n");
                            osd_force_close(base);
                        } else {
                            printf("[OSD] Load state FAILED\n");
                        }
                    }
                }
            }

            // ----------------------------------------------------------
            // B button (OSD_TRIG_BACK) = navigate back
            // Main menu: B does nothing.
            // Savestate submenu: B returns to main menu.
            // ----------------------------------------------------------
            if (trig & OSD_TRIG_BACK) {
                if (menu_ctx == MENU_SAVESTATES) {
                    printf("[OSD] B: back to main menu\n");
                    menu_ctx = MENU_MAIN;
                    draw_main_menu((void *)base, rom_path, has_ss);
                }
                // Main menu: B is intentionally ignored
            }

            // W1C: clear any pending triggers (action and/or back)
            if (trig & (OSD_TRIG_ACTION | OSD_TRIG_BACK)) {
                *trig_reg = trig;
                dmb();
            }

            // Detect OSD close (combo toggle or force_close) while in submenu
            // → reset context so next open shows main menu
            if (menu_ctx == MENU_SAVESTATES) {
                volatile uint32_t *osd_st = (volatile uint32_t *)(base + OSD_STATUS_OFF);
                if (!(*osd_st & OSD_STATUS_ACTIVE)) {
                    menu_ctx = MENU_MAIN;
                    draw_main_menu((void *)base, rom_path, has_ss);
                }
            }

            // Auto-save: dirty + quiescence (no SRAM writes for 2 seconds)
            if (srm_path && save_size > 0) {
                struct timespec now;
                clock_gettime(CLOCK_MONOTONIC, &now);

                uint32_t cur_seq = read_save_seq(base);
                if (cur_seq != last_save_seq) {
                    last_save_seq = cur_seq;
                    last_write_time = now;
                }

                volatile uint32_t *save_st = (volatile uint32_t *)(base + SAVE_STATUS_OFF);
                long quiet_ms = (now.tv_sec - last_write_time.tv_sec) * 1000
                              + (now.tv_nsec - last_write_time.tv_nsec) / 1000000;
                if ((*save_st & 1) && quiet_ms >= 2000) {  // bit 0 = save_dirty
                    printf("[AUTO] Quiescent save (seq=%u, quiet %ldms)...\n", cur_seq, quiet_ms);
                    if (save_srm(base, srm_path, save_size) == 0)
                        printf("[AUTO] Save OK\n");
                    else
                        printf("[AUTO] Save FAILED\n");
                }
            }

            usleep(16000);  // ~60 Hz poll
        }

        // Deferred auto-save on shutdown
        if (srm_path) {
            printf("[SHUTDOWN] Auto-saving SRAM...\n");
            if (save_srm(base, srm_path, save_size) == 0)
                printf("[SHUTDOWN] Save OK: %s\n", srm_path);
            else
                printf("[SHUTDOWN] Save FAILED\n");
            free(srm_path);
        }
        printf("Monitor exited.\n");
    } else {
        printf("\n[OSD] Monitor mode disabled (--no-monitor).\n");
        printf("[OSD] Menu can open/close, but action rows are not handled by HPS.\n");
        printf("[OSD] Run without --no-monitor for OSD actions (save/load/reset/exit).\n");
    }

    munmap((void *)base, BRIDGE_SPAN);
    close(fd);
    return 0;
}
