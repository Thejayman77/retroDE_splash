// ============================================================================
// coremgr — RetroDE Core Manager
// ============================================================================
// Generic supervisor that loads ROMs, manages save/load, and monitors OSD
// triggers. Core-specific logic (ROM parsing, config generation) is delegated
// to per-core adapters via the core_adapter_t vtable.
//
// Usage: sudo ./coremgr <game.rom> [--reset] [--stop] [--info] [--status]
//                                  [--save] [--no-monitor]
//
// Build: aarch64-linux-gnu-gcc -O2 -static -o coremgr
//        software/coremgr.c software/nes_adapter.c
//        software/a2600_adapter.c software/gb_adapter.c
// ============================================================================

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <strings.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <signal.h>
#include <time.h>

#include "input_common.h"
#include "core_adapter.h"

// ---------------------------------------------------------------
// Adapter registry
// ---------------------------------------------------------------
extern core_adapter_t nes_adapter;
extern core_adapter_t a2600_adapter;
extern core_adapter_t gb_adapter;

core_adapter_t *g_adapters[MAX_ADAPTERS];
int g_num_adapters = 0;

static void register_adapters(void)
{
    g_adapters[g_num_adapters++] = &nes_adapter;
    g_adapters[g_num_adapters++] = &a2600_adapter;
    g_adapters[g_num_adapters++] = &gb_adapter;
}

// ---------------------------------------------------------------
// Globals
// ---------------------------------------------------------------
#define BRIDGE_SPAN       0x200000        // 2MB bridge window
#define SAVE_BRAM_OFF     0x080000        // ABI v1.0: Save BRAM data window (64KB)
#define SAVE_BRAM_MAX     65536           // 64KB max save BRAM (hardware backing)
#define CONFIG_BASE_OFF   0x00020         // ABI v1.0: Core-specific config base (0x020–0x03C)

#define dmb()  __asm__ volatile("dmb oshst" ::: "memory")

static volatile int g_mon_running = 1;
static void sighandler_monitor(int sig) {
    (void)sig;
    g_mon_running = 0;
}

// Current ROM info and adapter (set during ROM load, used by save/load)
static rom_info_t     g_rom_info;
static core_adapter_t *g_adapter;

// CORE_CAPS parsed fields (read from bridge at startup)
static uint32_t g_core_caps_raw;    // raw register value
static int      g_cap_has_save;     // CORE_CAPS[0]
static int      g_cap_has_ss;       // CORE_CAPS[1]
static int      g_cap_2player;      // CORE_CAPS[2]
static int      g_cap_analog;       // CORE_CAPS[3]
static int      g_cap_ss_slots;     // CORE_CAPS[7:4]  max savestate slots
static int      g_cap_osd_cols;     // CORE_CAPS[15:8]  OSD tile columns
static int      g_cap_osd_rows;     // CORE_CAPS[20:16] OSD tile rows

static void parse_core_caps(volatile uint8_t *base)
{
    g_core_caps_raw = *(volatile uint32_t *)(base + CORE_CAPS_OFF);
    g_cap_has_save  = (g_core_caps_raw >> 0) & 1;
    g_cap_has_ss    = (g_core_caps_raw >> 1) & 1;
    g_cap_2player   = (g_core_caps_raw >> 2) & 1;
    g_cap_analog    = (g_core_caps_raw >> 3) & 1;
    g_cap_ss_slots  = (g_core_caps_raw >> 4) & 0xF;
    g_cap_osd_cols  = (g_core_caps_raw >> 8) & 0xFF;
    g_cap_osd_rows  = (g_core_caps_raw >> 16) & 0x1F;

    printf("CORE_CAPS:   0x%08X\n", g_core_caps_raw);
    printf("  save_ram=%d savestates=%d 2player=%d analog=%d\n",
           g_cap_has_save, g_cap_has_ss, g_cap_2player, g_cap_analog);
    printf("  ss_slots=%d osd_cols=%d osd_rows=%d\n",
           g_cap_ss_slots, g_cap_osd_cols, g_cap_osd_rows);
}

// ---------------------------------------------------------------
// Dynamic menu model
// ---------------------------------------------------------------
typedef enum {
    ACT_RESUME,
    ACT_RESET,
    ACT_SAVE_SRAM,
    ACT_LOAD_SRAM,
    ACT_SAVESTATES,
    ACT_DIAG,
    ACT_EXIT,
    ACT_ADAPTER,      // adapter-provided action
} osd_action_t;

typedef struct {
    const char    *label;
    int            enabled;
    osd_action_t   action_type;
    void         (*adapter_action)(menu_action_ctx_t *ctx);
} osd_item_t;

#define MAX_MENU_ITEMS 16
static osd_item_t g_menu[MAX_MENU_ITEMS];
static int g_menu_count;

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

// Compute SHA-256 over all ROM regions (for savestate validation)
static void compute_rom_hash(rom_info_t *info)
{
    size_t total = 0;
    for (int i = 0; i < info->num_regions; i++)
        total += info->regions[i].size;

    uint8_t *buf = (uint8_t *)malloc(total > 0 ? total : 1);
    if (!buf) return;

    size_t off = 0;
    for (int i = 0; i < info->num_regions; i++) {
        if (info->regions[i].size > 0) {
            memcpy(buf + off, info->regions[i].data, info->regions[i].size);
            off += info->regions[i].size;
        }
    }

    sha256_hash(buf, total, info->rom_sha256);
    free(buf);
}

// ---------------------------------------------------------------
// Savestate file header (80 bytes, backward-compatible with NES)
// ---------------------------------------------------------------
#define SS_FORMAT_VER  1
#define SS_MAGIC       "RDS\x01"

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
// Path helpers
// ---------------------------------------------------------------
static char *derive_path_ext(const char *rom_path, const char *ext)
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

static char *derive_save_path(const char *rom_path)
{
    const char *ext = g_adapter->save_ext ? g_adapter->save_ext : ".srm";
    return derive_path_ext(rom_path, ext);
}

static char *derive_ss_path(const char *rom_path, int slot)
{
    char ext[8];
    snprintf(ext, sizeof(ext), ".ss%d", slot);
    return derive_path_ext(rom_path, ext);
}

// ---------------------------------------------------------------
// Save BRAM helpers (generic — any core with ABI v1.0 save window)
// ---------------------------------------------------------------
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

static int load_srm(volatile uint8_t *base, const char *srm_path, int save_size)
{
    FILE *fp = fopen(srm_path, "rb");
    if (!fp) return -1;

    uint8_t buf[SAVE_BRAM_MAX];
    memset(buf, 0, save_size);
    size_t n = fread(buf, 1, save_size, fp);
    fclose(fp);

    if (n == 0) return -1;

    printf("[LOAD-DIAG] Loading %d bytes from %s (file had %zu). First 32:", save_size, srm_path, n);
    for (int i = 0; i < 32 && i < save_size; i++)
        printf(" %02X", buf[i]);
    printf("\n");

    volatile uint32_t *dst = (volatile uint32_t *)(base + SAVE_BRAM_OFF);
    for (uint32_t i = 0; i < (uint32_t)save_size / 4; i++) {
        uint32_t word;
        memcpy(&word, buf + i * 4, 4);
        dst[i] = word;
    }
    dmb();

    // Readback verification
    volatile uint32_t *vrfy = (volatile uint32_t *)(base + SAVE_BRAM_OFF);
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

static void zero_save_bram(volatile uint8_t *base, int size)
{
    volatile uint32_t *dst = (volatile uint32_t *)(base + SAVE_BRAM_OFF);
    for (uint32_t i = 0; i < (uint32_t)size / 4; i++)
        dst[i] = 0;
    dmb();
}

static uint32_t read_save_seq(volatile uint8_t *base)
{
    volatile uint32_t *reg = (volatile uint32_t *)(base + SAVE_SEQ_OFF);
    return *reg;
}

static int save_srm(volatile uint8_t *base, const char *srm_path, int save_size)
{
    uint8_t buf[SAVE_BRAM_MAX];
    volatile uint32_t *src = (volatile uint32_t *)(base + SAVE_BRAM_OFF);
    int consistent = 0;

    for (int attempt = 0; attempt < 5; attempt++) {
        uint32_t seq0 = read_save_seq(base);
        dmb();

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
        printf("[SAVE] Seq mismatch (%u->%u), retry %d/5\n", seq0, seq1, attempt + 1);
        usleep(1000);
    }

    if (!consistent) {
        fprintf(stderr, "[SAVE] Failed to get consistent snapshot after 5 retries\n");
        return -1;
    }

    int nonzero = 0;
    for (int i = 0; i < save_size; i++)
        if (buf[i]) nonzero++;
    printf("[SAVE-DIAG] %d/%d bytes non-zero. First 32:", nonzero, save_size);
    for (int i = 0; i < 32 && i < save_size; i++)
        printf(" %02X", buf[i]);
    printf("\n");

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

    volatile uint32_t *pulse_reg = (volatile uint32_t *)(base + CORE_PULSE_OFF);
    *pulse_reg = CORE_PULSE_DIRTY_CLR;
    dmb();

    return 0;
}

// ---------------------------------------------------------------
// Savestate save/load (generic FIFO streaming)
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
    hdr.payload_crc32  = crc32_calc(payload, payload_bytes);
    memcpy(hdr.rom_sha256, g_rom_info.rom_sha256, 32);
    hdr.core_u32_0     = g_rom_info.ss_meta_u32[0];
    hdr.core_u32_1     = g_rom_info.ss_meta_u32[1];
    hdr.core_u32_2     = g_rom_info.ss_meta_u32[2];
    hdr.core_u32_3     = g_rom_info.ss_meta_u32[3];
    hdr.core_u64       = g_rom_info.ss_meta_u64;
    hdr.core_build_id  = g_adapter->core_build_id;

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

    if (memcmp(hdr.rom_sha256, g_rom_info.rom_sha256, 32) != 0) {
        fprintf(stderr, "[SS] ROM hash mismatch — savestate is for a different game\n");
        fclose(fp); free(ss_path);
        return -1;
    }

    if (hdr.core_build_id != g_adapter->core_build_id) {
        fprintf(stderr, "[SS] Core build ID mismatch (file=%u, running=%u)\n",
                hdr.core_build_id, g_adapter->core_build_id);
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

    uint32_t crc = crc32_calc(payload, hdr.payload_size);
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
// OSD menu drawing (generic — same menu for all cores)
// ---------------------------------------------------------------
static void osd_set_cursor_range(void *map, int first_row, int last_row)
{
    volatile uint32_t *cfg1 = (volatile uint32_t *)((uint8_t *)map + OSD_CFG1_OFF);
    uint32_t val = *cfg1;
    val = (val & 0xFFFF0000) | ((uint32_t)(last_row & 0x1F) << 8) | (first_row & 0x1F);
    *cfg1 = val;
}

static void osd_force_close(volatile uint8_t *base)
{
    volatile uint32_t *osd_ctrl_reg = (volatile uint32_t *)(base + OSD_CTRL_OFF);
    uint32_t cur = *osd_ctrl_reg;
    *osd_ctrl_reg = cur | OSD_CTRL_FORCE_CLOSE;
    dmb();
}

typedef enum { MENU_MAIN, MENU_SAVESTATES } menu_ctx_t;

// Policy-owned menu layout (not auto-derived from CORE_CAPS geometry)
#define OSD_COLS 40
#define OSD_ROWS 16

// First selectable row in the OSD grid (row 0=title, 1=divider, 2=reserved)
#define MENU_FIRST_ROW 3

// Build the dynamic main menu based on capabilities and ROM info.
// has_ss_runtime = SS_STATUS[3] (runtime mapper support), distinct from CORE_CAPS[1].
static void build_main_menu(int has_ss_runtime)
{
    g_menu_count = 0;

    // Always: Resume, Reset Core
    g_menu[g_menu_count++] = (osd_item_t){
        "Resume", 1, ACT_RESUME, NULL };
    g_menu[g_menu_count++] = (osd_item_t){
        "Reset Core", 1, ACT_RESET, NULL };

    // Save/Load SRAM: gated by CORE_CAPS[0] AND rom_info.has_battery
    if (g_cap_has_save && g_rom_info.has_battery) {
        g_menu[g_menu_count++] = (osd_item_t){
            "Save SRAM", 1, ACT_SAVE_SRAM, NULL };
        g_menu[g_menu_count++] = (osd_item_t){
            "Load SRAM", 1, ACT_LOAD_SRAM, NULL };
    }

    // Adapter-injected items
    if (g_adapter && g_adapter->get_menu_items) {
        menu_item_t adapter_items[MAX_ADAPTER_MENU_ITEMS];
        int n = g_adapter->get_menu_items(&g_rom_info, adapter_items,
                                          MAX_ADAPTER_MENU_ITEMS);
        for (int i = 0; i < n && g_menu_count < MAX_MENU_ITEMS - 2; i++) {
            g_menu[g_menu_count++] = (osd_item_t){
                adapter_items[i].label,
                adapter_items[i].enabled,
                ACT_ADAPTER,
                adapter_items[i].action,
            };
        }
    }

    // Save States: gated by CORE_CAPS[1] AND runtime SS_STATUS_MAPPER_SS
    if (g_cap_has_ss && has_ss_runtime) {
        g_menu[g_menu_count++] = (osd_item_t){
            "Save States >", 1, ACT_SAVESTATES, NULL };
    } else if (g_cap_has_ss) {
        g_menu[g_menu_count++] = (osd_item_t){
            "Save States   (n/a)", 0, ACT_SAVESTATES, NULL };
    }

    // Always: Diagnostics, Exit Game
    g_menu[g_menu_count++] = (osd_item_t){
        "Diagnostics", 1, ACT_DIAG, NULL };
    g_menu[g_menu_count++] = (osd_item_t){
        "Exit Game", 1, ACT_EXIT, NULL };
}

static void draw_main_menu(void *base, const char *rom_path)
{
    osd_clear(LGRAY, BLUE, 0);
    osd_box(0, 0, OSD_ROWS - 1, OSD_COLS - 1, LCYAN, BLUE);

    char title[38];
    const char *bn = strrchr(rom_path, '/');
    bn = bn ? bn + 1 : rom_path;
    snprintf(title, sizeof(title), "RetroDE [%s] %s",
             g_adapter ? g_adapter->name : "???", bn);
    osd_puts(1, 2, title, YELLOW, BLUE, 0);

    for (int c = 1; c < OSD_COLS - 1; c++)
        osd_putchar(2, c, BOX_H, LCYAN, BLUE, 0);

    for (int i = 0; i < g_menu_count; i++) {
        int row = MENU_FIRST_ROW + i;
        uint8_t fg = g_menu[i].enabled ? LGRAY : DGRAY;
        osd_puts(row, 3, g_menu[i].label, fg, BLUE, 0);
    }

    for (int c = 1; c < OSD_COLS - 1; c++)
        osd_putchar(OSD_ROWS - 2, c, BOX_H, LCYAN, BLUE, 0);
    osd_puts(OSD_ROWS - 3, 2, "SELECT+START / LOGO: Toggle Menu", DGRAY, BLUE, 0);

    int last_row = MENU_FIRST_ROW + g_menu_count - 1;
    osd_set_cursor_range(base, MENU_FIRST_ROW, last_row);
}

static void draw_savestate_menu(void *base, const char *rom_path)
{
    int slots = g_cap_ss_slots;
    if (slots <= 0) slots = SS_MAX_SLOTS;  // fallback

    // Clamp to fit OSD grid: need 1 (Back) + 2*slots rows in [MENU_FIRST_ROW .. OSD_ROWS-3]
    int max_slots = (OSD_ROWS - 2 - MENU_FIRST_ROW - 1) / 2;
    if (slots > max_slots) slots = max_slots;

    osd_clear(LGRAY, BLUE, 0);
    osd_box(0, 0, OSD_ROWS - 1, OSD_COLS - 1, LCYAN, BLUE);

    osd_puts(1, 2, "Save States", YELLOW, BLUE, 0);

    for (int c = 1; c < OSD_COLS - 1; c++)
        osd_putchar(2, c, BOX_H, LCYAN, BLUE, 0);

    osd_puts(MENU_FIRST_ROW, 3, "<< Back", LGRAY, BLUE, 0);

    int save_base = MENU_FIRST_ROW + 1;
    int load_base = save_base + slots;

    for (int s = 0; s < slots; s++) {
        char label[48];
        char *ss_path = derive_ss_path(rom_path, s);
        struct stat st;
        if (ss_path && stat(ss_path, &st) == 0) {
            struct tm *tm = localtime(&st.st_mtime);
            char ts[16];
            strftime(ts, sizeof(ts), "%m/%d %H:%M", tm);
            snprintf(label, sizeof(label), "Save Slot %d  [%s]", s, ts);
            osd_puts(save_base + s, 3, label, LGRAY, BLUE, 0);
            snprintf(label, sizeof(label), "Load Slot %d  [%s]", s, ts);
            osd_puts(load_base + s, 3, label, LGRAY, BLUE, 0);
        } else {
            snprintf(label, sizeof(label), "Save Slot %d  [empty]", s);
            osd_puts(save_base + s, 3, label, LGRAY, BLUE, 0);
            snprintf(label, sizeof(label), "Load Slot %d  [empty]", s);
            osd_puts(load_base + s, 3, label, DGRAY, BLUE, 0);
        }
        free(ss_path);
    }

    for (int c = 1; c < OSD_COLS - 1; c++)
        osd_putchar(OSD_ROWS - 2, c, BOX_H, LCYAN, BLUE, 0);

    int last_row = load_base + slots - 1;
    osd_set_cursor_range(base, MENU_FIRST_ROW, last_row);
}

// ---------------------------------------------------------------
// Monitor loop — poll OSD triggers, handle actions, auto-save
// ---------------------------------------------------------------
static void handle_main_action(volatile uint8_t *base, const char *rom_path,
                               osd_action_t act,
                               void (*adapter_action)(menu_action_ctx_t *),
                               char *srm_path, int save_size,
                               menu_ctx_t *menu_ctx, int has_ss_runtime)
{
    volatile uint32_t *core_ctrl = (volatile uint32_t *)(base + CORE_CTRL_OFF);
    volatile uint32_t *core_status_reg = (volatile uint32_t *)(base + CORE_STATUS_OFF);

    switch (act) {
        case ACT_RESUME:
            printf("[OSD] Resume\n");
            osd_force_close(base);
            break;

        case ACT_RESET:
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

        case ACT_SAVE_SRAM:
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

        case ACT_LOAD_SRAM:
            if (srm_path) {
                printf("[OSD] Load SRAM from %s\n", srm_path);
                volatile uint32_t *osd_cr = (volatile uint32_t *)(base + OSD_CTRL_OFF);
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

        case ACT_SAVESTATES:
            if (has_ss_runtime) {
                printf("[OSD] Entering Save States submenu\n");
                *menu_ctx = MENU_SAVESTATES;
                draw_savestate_menu((void *)base, rom_path);
            } else {
                printf("[OSD] Core does not support savestates\n");
            }
            break;

        case ACT_DIAG:
            printf("[OSD] Diagnostics (stub)\n");
            break;

        case ACT_EXIT:
            if (srm_path && save_size > 0) {
                printf("[OSD] Auto-saving SRAM before exit...\n");
                if (save_srm(base, srm_path, save_size) == 0)
                    printf("[OSD] Save OK\n");
                else
                    printf("[OSD] Save FAILED\n");
            }
            printf("[OSD] Exit Game\n");
            *core_ctrl = CORE_CTRL_RESET;
            dmb();
            osd_enable((void *)base, 0, 0);
            g_mon_running = 0;
            break;

        case ACT_ADAPTER:
            if (adapter_action) {
                menu_action_ctx_t ctx = {
                    .base      = base,
                    .rom_path  = rom_path,
                    .info      = &g_rom_info,
                    .adapter   = g_adapter,
                    .core_caps = g_core_caps_raw,
                };
                adapter_action(&ctx);
            }
            break;
    }
}

static void monitor_loop(volatile uint8_t *base, const char *rom_path,
                         int save_size, int has_battery)
{
    g_mon_running = 1;
    signal(SIGINT, sighandler_monitor);
    signal(SIGTERM, sighandler_monitor);

    menu_ctx_t menu_ctx = MENU_MAIN;
    char *srm_path = has_battery ? derive_save_path(rom_path) : NULL;

    // Check runtime savestate support (SS_STATUS[3], distinct from CORE_CAPS[1])
    volatile uint32_t *ss_st_reg = (volatile uint32_t *)(base + SS_STATUS_OFF_SS);
    int has_ss_runtime = (*ss_st_reg & SS_STATUS_MAPPER_SS) ? 1 : 0;

    // Build and draw dynamic menu
    build_main_menu(has_ss_runtime);
    draw_main_menu((void *)base, rom_path);

    // Auto-save state
    uint32_t last_save_seq = read_save_seq(base);
    struct timespec last_write_time;
    clock_gettime(CLOCK_MONOTONIC, &last_write_time);

    int slots = g_cap_ss_slots;
    if (slots <= 0) slots = SS_MAX_SLOTS;
    int max_slots = (OSD_ROWS - 2 - MENU_FIRST_ROW - 1) / 2;
    if (slots > max_slots) slots = max_slots;

    printf("\nMonitor mode active. Polling OSD triggers (Ctrl+C to quit).\n");
    if (srm_path)
        printf("Auto-save enabled for battery game: %s\n", srm_path);
    printf("Savestate support: %s (CORE_CAPS[1]=%d, SS_STATUS[3]=%d)\n",
           has_ss_runtime ? "yes" : "no", g_cap_has_ss, has_ss_runtime);

    while (g_mon_running) {
        volatile uint32_t *trig_reg = (volatile uint32_t *)(base + OSD_TRIGGER_OFF);
        uint32_t trig = *trig_reg;

        // A button = select/confirm
        if (trig & OSD_TRIG_ACTION) {
            int action_row = (trig >> OSD_TRIG_ROW_SHIFT) & 0x1F;
            int offset = action_row - MENU_FIRST_ROW;

            if (menu_ctx == MENU_MAIN) {
                if (offset >= 0 && offset < g_menu_count) {
                    osd_item_t *item = &g_menu[offset];
                    if (item->enabled) {
                        handle_main_action(base, rom_path, item->action_type,
                                           item->adapter_action,
                                           srm_path, save_size,
                                           &menu_ctx, has_ss_runtime);
                    }
                }
            } else if (menu_ctx == MENU_SAVESTATES) {
                if (offset == 0) {
                    // << Back
                    printf("[OSD] Back to main menu\n");
                    menu_ctx = MENU_MAIN;
                    draw_main_menu((void *)base, rom_path);
                } else if (offset >= 1 && offset <= slots) {
                    int slot = offset - 1;
                    printf("[OSD] Save state slot %d\n", slot);
                    if (save_state(base, rom_path, slot) == 0) {
                        printf("[OSD] Save state OK\n");
                        draw_savestate_menu((void *)base, rom_path);
                    } else {
                        printf("[OSD] Save state FAILED\n");
                    }
                } else if (offset >= slots + 1 && offset <= slots * 2) {
                    int slot = offset - slots - 1;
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

        // B button = navigate back
        if (trig & OSD_TRIG_BACK) {
            if (menu_ctx == MENU_SAVESTATES) {
                printf("[OSD] B: back to main menu\n");
                menu_ctx = MENU_MAIN;
                draw_main_menu((void *)base, rom_path);
            }
        }

        // W1C: clear pending triggers
        if (trig & (OSD_TRIG_ACTION | OSD_TRIG_BACK)) {
            *trig_reg = trig;
            dmb();
        }

        // Detect OSD close while in submenu — snap back to main
        if (menu_ctx == MENU_SAVESTATES) {
            volatile uint32_t *osd_st = (volatile uint32_t *)(base + OSD_STATUS_OFF);
            if (!(*osd_st & OSD_STATUS_ACTIVE)) {
                menu_ctx = MENU_MAIN;
                draw_main_menu((void *)base, rom_path);
            }
        }

        // Auto-save: dirty + quiescence (2 seconds)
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
            if ((*save_st & 1) && quiet_ms >= 2000) {
                printf("[AUTO] Quiescent save (seq=%u, quiet %ldms)...\n", cur_seq, quiet_ms);
                if (save_srm(base, srm_path, save_size) == 0)
                    printf("[AUTO] Save OK\n");
                else
                    printf("[AUTO] Save FAILED\n");
            }
        }

        usleep(16000);  // ~60 Hz poll
    }

    // Shutdown auto-save
    if (srm_path) {
        printf("[SHUTDOWN] Auto-saving SRAM...\n");
        if (save_srm(base, srm_path, save_size) == 0)
            printf("[SHUTDOWN] Save OK: %s\n", srm_path);
        else
            printf("[SHUTDOWN] Save FAILED\n");
        free(srm_path);
    }
    printf("Monitor exited.\n");
}

// ---------------------------------------------------------------
// main
// ---------------------------------------------------------------
int main(int argc, char *argv[])
{
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <game.rom> [--reset] [--stop] [--info] [--status] [--save] [--no-monitor]\n", argv[0]);
        return 1;
    }

    register_adapters();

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

    // ABI register pointers
    volatile uint32_t *core_ctrl  = (volatile uint32_t *)(base + CORE_CTRL_OFF);
    volatile uint32_t *core_status_reg = (volatile uint32_t *)(base + CORE_STATUS_OFF);

    // Handle --status (ABI identity + diagnostics)
    if (status_only) {
        uint32_t id = *(volatile uint32_t *)(base + CORE_ID_OFF);
        uint32_t ver = *(volatile uint32_t *)(base + ABI_VERSION_OFF);
        uint32_t cs = *core_status_reg;
        volatile uint32_t *diag = (volatile uint32_t *)(base + 0x300);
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

    // Handle --reset
    if (reset_only) {
        uint32_t val = *core_ctrl;
        *core_ctrl = val | CORE_CTRL_RESET;
        dmb();
        usleep(1000);
        *core_ctrl = val & ~CORE_CTRL_RESET;
        dmb();
        printf("Core reset pulse sent.\n");
        munmap((void *)base, BRIDGE_SPAN);
        close(fd);
        return 0;
    }

    // Handle --stop
    if (stop_only) {
        *core_ctrl = CORE_CTRL_RESET;
        dmb();
        usleep(1000);
        uint32_t cs = *core_status_reg;
        printf("Core stopped.\n");
        printf("CORE_STATUS: 0x%08X\n", cs);
        printf("  core_ready:  %d\n", (cs >> 0) & 1);
        printf("  core_paused: %d\n", (cs >> 1) & 1);
        printf("  rom_loaded:  %d\n", (cs >> 2) & 1);
        munmap((void *)base, BRIDGE_SPAN);
        close(fd);
        return 0;
    }

    if (!rom_path) {
        fprintf(stderr, "Error: no ROM file specified\n");
        munmap((void *)base, BRIDGE_SPAN);
        close(fd);
        return 1;
    }

    // Find adapter for this ROM
    g_adapter = find_adapter(rom_path);
    if (!g_adapter) {
        fprintf(stderr, "Error: no adapter found for '%s'\n", rom_path);
        fprintf(stderr, "Supported formats:");
        for (int i = 0; i < g_num_adapters; i++) {
            fprintf(stderr, " %s (", g_adapters[i]->name);
            const char **exts = g_adapters[i]->file_exts;
            for (int j = 0; exts && exts[j]; j++)
                fprintf(stderr, "%s%s", j ? "," : "", exts[j]);
            fprintf(stderr, ")");
        }
        fprintf(stderr, "\n");
        munmap((void *)base, BRIDGE_SPAN);
        close(fd);
        return 1;
    }

    printf("Core adapter: %s\n", g_adapter->name);

    // Handle --save (quick save-size check + dump BRAM)
    if (save_only) {
        int ss = g_adapter->get_save_size_from_header(rom_path);
        if (ss <= 0) {
            printf("ROM has no battery flag — nothing to save.\n");
            munmap((void *)base, BRIDGE_SPAN);
            close(fd);
            return (ss == 0) ? 0 : 1;
        }

        char *srm_path = derive_save_path(rom_path);
        if (!srm_path) {
            fprintf(stderr, "Error: failed to allocate .srm path\n");
            munmap((void *)base, BRIDGE_SPAN);
            close(fd);
            return 1;
        }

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

    // Parse ROM via adapter
    if (g_adapter->parse_rom(rom_path, &g_rom_info) != 0) {
        fprintf(stderr, "Error: failed to parse ROM\n");
        munmap((void *)base, BRIDGE_SPAN);
        close(fd);
        return 1;
    }

    // Print info
    g_adapter->print_info(&g_rom_info);

    if (info_only) {
        g_adapter->free_info(&g_rom_info);
        munmap((void *)base, BRIDGE_SPAN);
        close(fd);
        return 0;
    }

    // ========================================================================
    // Reset sequence (generic for any ABI v1.0 core)
    // ========================================================================

    // Step 1: Assert reset, clear rom_loaded
    printf("Asserting core reset...\n");
    *core_ctrl = CORE_CTRL_RESET;
    dmb();
    usleep(1000);

    // Step 2: Write core-specific config registers (0x020–0x03C)
    volatile uint32_t *cfg = (volatile uint32_t *)(base + CONFIG_BASE_OFF);
    for (int i = 0; i < g_rom_info.num_config; i++)
        cfg[i] = g_rom_info.config[i];
    dmb();

    printf("Config written (%d registers)\n", g_rom_info.num_config);

    // Step 3: Push ROM data to bridge SDRAM windows
    for (int i = 0; i < g_rom_info.num_regions; i++) {
        rom_region_t *r = &g_rom_info.regions[i];
        printf("Writing %s (%u KB) to SDRAM @ 0x%X...\n",
               r->label, r->size / 1024, r->bridge_offset);
        push_rom_data(base, r->bridge_offset, r->data, r->size);
        dmb();
    }

    // Compute ROM hash for savestate validation
    compute_rom_hash(&g_rom_info);
    printf("ROM SHA-256: ");
    for (int i = 0; i < 32; i++) printf("%02x", g_rom_info.rom_sha256[i]);
    printf("\n");

    // Free region buffers (data now in SDRAM)
    g_adapter->free_info(&g_rom_info);

    // Step 4: Set rom_loaded (reset still held)
    *core_ctrl = CORE_CTRL_RESET | CORE_CTRL_ROM_LOADED;
    dmb();
    usleep(100);

    // Step 4b: Zero save BRAM, load .srm if battery game
    zero_save_bram(base, SAVE_BRAM_MAX);
    if (g_rom_info.has_battery && g_rom_info.save_size > 0) {
        char *srm_path = derive_save_path(rom_path);
        if (srm_path) {
            int srm_loaded = load_srm(base, srm_path, (int)g_rom_info.save_size);
            if (srm_loaded > 0)
                printf("Loaded save: %s (%d bytes)\n", srm_path, srm_loaded);
            else
                printf("No .srm found — save BRAM zeroed.\n");
            free(srm_path);
        }
    }

    // Read CORE_CAPS (capability discovery)
    parse_core_caps(base);

    // Step 4c: Write OSD menu content
    {
        int x_chars = (80 - OSD_COLS) / 2;
        int y_chars = (45 - OSD_ROWS) / 2;

        uint8_t hi_attr = ATTR(WHITE, CYAN, 0);
        uint8_t norm_attr = ATTR(LGRAY, BLUE, 0);

        osd_setup((void *)base, OSD_COLS, OSD_ROWS, x_chars, y_chars,
                  MENU_FIRST_ROW, MENU_FIRST_ROW, hi_attr, norm_attr);

        // Build dynamic menu (gated by CORE_CAPS + runtime SS_STATUS)
        volatile uint32_t *ss_st = (volatile uint32_t *)(base + SS_STATUS_OFF_SS);
        int has_ss_runtime = (*ss_st & SS_STATUS_MAPPER_SS) ? 1 : 0;
        build_main_menu(has_ss_runtime);
        draw_main_menu((void *)base, rom_path);

        osd_enable((void *)base, 1, 1);
        dmb();
        printf("OSD menu written (%dx%d, %d items).\n", OSD_COLS, OSD_ROWS, g_menu_count);
    }

    // Step 5: Release reset
    *core_ctrl = CORE_CTRL_ROM_LOADED;
    dmb();

    printf("\nROM loaded and core released.\n");

    // Read back status
    usleep(1000);
    uint32_t cs = *core_status_reg;
    printf("CORE_STATUS: 0x%08X\n", cs);
    printf("  core_ready:  %d\n", (cs >> 0) & 1);
    printf("  core_paused: %d\n", (cs >> 1) & 1);
    printf("  rom_loaded:  %d\n", (cs >> 2) & 1);
    printf("  osd_active:  %d\n", (cs >> 3) & 1);

    // Monitor loop
    if (monitor_mode) {
        monitor_loop(base, rom_path, (int)g_rom_info.save_size, g_rom_info.has_battery);
    } else {
        printf("\n[OSD] Monitor mode disabled (--no-monitor).\n");
    }

    munmap((void *)base, BRIDGE_SPAN);
    close(fd);
    return 0;
}
