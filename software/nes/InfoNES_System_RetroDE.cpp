// ============================================================================
// InfoNES_System_RetroDE.cpp — RetroDE Platform Backend for InfoNES
// ============================================================================
// Implements all 13 InfoNES HAL functions + main() for the RetroDE platform.
//
// Video:  NES 256x224 centered in 320x240 RGB565 OCM framebuffer
// Audio:  5-channel mix → resample 44100→48000 → OCM ring buffer
// Input:  Read SNES-style bitmap from OCM input block (written by input_daemon)
//
// Compile: (from software/nes/)
//   aarch64-linux-gnu-g++ -O2 -I. -Iinfones -Wno-write-strings -Wno-narrowing \
//       -static InfoNES_System_RetroDE.cpp infones/InfoNES.cpp \
//       infones/InfoNES_Mapper.cpp infones/InfoNES_pAPU.cpp infones/K6502.cpp \
//       -lm -o nes_emulator
//
// Run:  sudo ./nes_emulator /path/to/game.nes
//       (ensure input_daemon is running, SW[0]=1 for framebuffer)
// ============================================================================

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <signal.h>
#include <time.h>
#include <math.h>

#include "infones/InfoNES.h"
#include "infones/InfoNES_System.h"
#include "infones/InfoNES_pAPU.h"

// ---------------------------------------------------------------
// Memory barrier — ARM64 specific, no-op on other architectures
// ---------------------------------------------------------------
#ifdef __aarch64__
#define DMB_OSHST() __asm__ volatile("dmb oshst" ::: "memory")
#define DMB_OSHLD() __asm__ volatile("dmb oshld" ::: "memory")
#else
#define DMB_OSHST() __asm__ volatile("" ::: "memory")
#define DMB_OSHLD() __asm__ volatile("" ::: "memory")
#endif

// ---------------------------------------------------------------
// OCM Hardware Addresses (Agilex 5 hps2fpga bridge)
// ---------------------------------------------------------------
#define HPS2FPGA_BASE    0x40000000
#define MAP_SIZE         (256 * 1024)       // 256KB OCM

#define FB_OFF           0x00000            // Framebuffer: 320x240 RGB565
#define FB_WIDTH         320
#define FB_HEIGHT        240
#define FB_STRIDE        (FB_WIDTH * 2)     // bytes per row

#define INPUT_OFF        0x32000            // Input state block (32 bytes)

#define AUDIO_CTRL_OFF   0x32800            // Audio control block
#define AUDIO_RING_OFF   0x33000            // Audio ring buffer
#define RING_SAMPLES     8192
#define RING_MASK        (RING_SAMPLES - 1)
#define SAMPLE_RATE      48000
#define PREFILL          (RING_SAMPLES / 2)

// ---------------------------------------------------------------
// NES display centering within 320x240 framebuffer
// ---------------------------------------------------------------
#define NES_W            NES_DISP_WIDTH     // 256
#define NES_H            NES_DISP_HEIGHT    // 240
#define NES_VISIBLE_TOP  8                  // skip top overscan
#define NES_VISIBLE_BOT  8                  // skip bottom overscan
#define NES_VISIBLE_H    (NES_H - NES_VISIBLE_TOP - NES_VISIBLE_BOT)  // 224

#define FB_X_OFFSET      ((FB_WIDTH - NES_W) / 2)              // 32
#define FB_Y_OFFSET      ((FB_HEIGHT - NES_VISIBLE_H) / 2)     // 8

// ---------------------------------------------------------------
// SNES-style input bitmap (from input_common.h)
// ---------------------------------------------------------------
#define JOY_RIGHT        (1u << 0)
#define JOY_LEFT         (1u << 1)
#define JOY_DOWN         (1u << 2)
#define JOY_UP           (1u << 3)
#define JOY_START        (1u << 4)
#define JOY_SELECT       (1u << 5)
#define JOY_Y            (1u << 6)
#define JOY_B            (1u << 7)
#define JOY_X            (1u << 8)
#define JOY_A            (1u << 9)

// ---------------------------------------------------------------
// Audio control block layout
// ---------------------------------------------------------------
typedef struct {
    volatile uint32_t ctrl;     // [15:0]=write_ptr, [16]=enable
    volatile uint32_t rsvd[3];
} audio_ctrl_t;

typedef struct __attribute__((packed)) {
    uint32_t joy0_buttons;
    uint32_t joy1_buttons;
    int8_t   joy0_ax;
    int8_t   joy0_ay;
    int8_t   joy1_ax;
    int8_t   joy1_ay;
    uint8_t  input_flags;
    uint8_t  seq_num;
    uint16_t reserved;
    uint32_t key_state[4];
} input_block_t;

// ---------------------------------------------------------------
// Global state
// ---------------------------------------------------------------
static volatile uint8_t  *ocm_base;
static volatile uint16_t *fb;
static volatile uint32_t *audio_ring;
static volatile audio_ctrl_t *audio_ctrl;
static volatile input_block_t *input_blk;

static volatile int running = 1;

// ROM path (set from argv)
char szRomName[4096];
char szSaveName[4096];
int  nSRAM_SaveFlag;

// Audio resampling state
static uint16_t audio_write_ptr;
static double   resample_phase;
static int16_t  prev_sample;
static int      audio_active;
static int      audio_src_rate;         // source sample rate from InfoNES
static struct timespec audio_start;
static uint64_t audio_samples_written;
static uint64_t audio_samples_dropped;

// NES nonlinear mixer lookup tables (NESdev wiki formulas)
// pulse_out = 95.52 / (8128.0/n + 100)  where n = pulse1 + pulse2 (0-30)
// tnd_out   = 163.67 / (24329.0/n + 100) where n = 3*tri + 2*noise + dpcm (0-202)
static int16_t nes_pulse_lut[31];
static int16_t nes_tnd_lut[203];

// DC-blocking filter state (removes DC shift when channels toggle on/off)
static double dc_prev_x, dc_prev_y;

// Frame pacing state
static struct timespec frame_start;
static uint64_t frame_count;

// ---------------------------------------------------------------
// NES Palette in RGB565 format
// ---------------------------------------------------------------
// RGB888 values from standard NES palette (same as InfoNES SDL backend)
static const uint8_t NesPaletteRGB[64][3] = {
    {112,112,112}, { 32, 24,136}, {  0,  0,168}, { 64,  0,152},
    {136,  0,112}, {168,  0, 16}, {160,  0,  0}, {120,  8,  0},
    { 64, 40,  0}, {  0, 64,  0}, {  0, 80,  0}, {  0, 56, 16},
    { 24, 56, 88}, {  0,  0,  0}, {  0,  0,  0}, {  0,  0,  0},
    {184,184,184}, {  0,112,232}, { 32, 56,232}, {128,  0,240},
    {184,  0,184}, {224,  0, 88}, {216, 40,  0}, {200, 72,  8},
    {136,112,  0}, {  0,144,  0}, {  0,168,  0}, {  0,144, 56},
    {  0,128,136}, {  0,  0,  0}, {  0,  0,  0}, {  0,  0,  0},
    {248,248,248}, { 56,184,248}, { 88,144,248}, { 64,136,248},
    {240,120,248}, {248,112,176}, {248,112, 96}, {248,152, 56},
    {240,184, 56}, {128,208, 16}, { 72,216, 72}, { 88,248,152},
    {  0,232,216}, {  0,  0,  0}, {  0,  0,  0}, {  0,  0,  0},
    {248,248,248}, {168,224,248}, {192,208,248}, {208,200,248},
    {248,192,248}, {248,192,216}, {248,184,176}, {248,216,168},
    {248,224,160}, {224,248,160}, {168,240,184}, {176,248,200},
    {152,248,240}, {  0,  0,  0}, {  0,  0,  0}, {  0,  0,  0},
};

// The InfoNES core uses bit 15 of WorkFrame pixels as a sprite priority
// flag (see K6502_rw.h: PalTable[idx] = NesPalette[color] | 0x8000).
// So NesPalette must use xRGB555 format (bit 15 = 0) to avoid collision.
// LoadFrame converts xRGB555 → RGB565 during the blit.
WORD NesPalette[64];

static void init_palette(void)
{
    for (int i = 0; i < 64; i++) {
        uint16_t r5 = NesPaletteRGB[i][0] >> 3;
        uint16_t g5 = NesPaletteRGB[i][1] >> 3;
        uint16_t b5 = NesPaletteRGB[i][2] >> 3;
        NesPalette[i] = (r5 << 10) | (g5 << 5) | b5;  // xRGB555
    }
}

// ---------------------------------------------------------------
// Signal handler
// ---------------------------------------------------------------
static void sighandler(int sig)
{
    (void)sig;
    running = 0;
}

// ---------------------------------------------------------------
// Audio ring buffer helpers (same pattern as audio_play.c)
// TODO: No read-pointer feedback from FPGA — blind write only.
// Ring depth (8192 = ~170ms @ 48kHz) absorbs jitter between NES
// 60.098fps and HDMI 60.000fps, but long-run drift or stalls can
// overrun. A future RTL change to export FPGA read_ptr would allow
// occupancy-based flow control here.
// ---------------------------------------------------------------
static void ring_write_samples(int16_t *samples, int nsamples)
{
    for (int i = 0; i < nsamples; i++) {
        int16_t left  = samples[i * 2];
        int16_t right = samples[i * 2 + 1];
        audio_ring[audio_write_ptr] = ((uint32_t)(uint16_t)right << 16) | (uint16_t)left;
        audio_write_ptr = (audio_write_ptr + 1) & RING_MASK;
    }
    // Memory barrier before updating write_ptr
    DMB_OSHST();
    audio_ctrl->ctrl = (1u << 16) | audio_write_ptr;
}

static void ring_prefill(void)
{
    for (int i = 0; i < PREFILL; i++)
        audio_ring[i] = 0;
    DMB_OSHST();
    audio_write_ptr = (uint16_t)PREFILL;
    audio_ctrl->ctrl = (1u << 16) | audio_write_ptr;
}

// Returns the number of samples that should have been consumed by now
// (including prefill), based on CLOCK_MONOTONIC wall-clock time.
static uint64_t audio_target_samples(const struct timespec *start)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    uint64_t now_ns = (uint64_t)now.tv_sec * 1000000000ULL + (uint64_t)now.tv_nsec;
    uint64_t start_ns = (uint64_t)start->tv_sec * 1000000000ULL + (uint64_t)start->tv_nsec;
    uint64_t elapsed_ns = now_ns - start_ns;
    return PREFILL + (elapsed_ns * SAMPLE_RATE) / 1000000000ULL;
}

// ---------------------------------------------------------------
// SRAM Load/Save (compressed format, same as SDL backend)
// ---------------------------------------------------------------
int LoadSRAM()
{
    FILE *fp;
    unsigned char pSrcBuf[SRAM_SIZE];
    unsigned char chData, chTag;
    int nRunLen, nDecoded, nDecLen, nIdx;

    nSRAM_SaveFlag = 0;
    if (!ROM_SRAM) return 0;
    nSRAM_SaveFlag = 1;

    strcpy(szSaveName, szRomName);
    strcpy(strrchr(szSaveName, '.') + 1, "srm");

    fp = fopen(szSaveName, "rb");
    if (fp == NULL) return -1;

    fread(pSrcBuf, SRAM_SIZE, 1, fp);
    fclose(fp);

    nDecoded = 0;
    nDecLen = 0;
    chTag = pSrcBuf[nDecoded++];

    while (nDecLen < 8192) {
        chData = pSrcBuf[nDecoded++];
        if (chData == chTag) {
            chData = pSrcBuf[nDecoded++];
            nRunLen = pSrcBuf[nDecoded++];
            for (nIdx = 0; nIdx < nRunLen + 1; ++nIdx)
                SRAM[nDecLen++] = chData;
        } else {
            SRAM[nDecLen++] = chData;
        }
    }
    return 0;
}

int SaveSRAM()
{
    FILE *fp;
    int nUsedTable[256];
    unsigned char chData, chPrevData, chTag;
    int nIdx, nEncoded, nEncLen, nRunLen;
    unsigned char pDstBuf[SRAM_SIZE];

    if (!nSRAM_SaveFlag) return 0;

    memset(nUsedTable, 0, sizeof nUsedTable);
    for (nIdx = 0; nIdx < SRAM_SIZE; ++nIdx)
        ++nUsedTable[SRAM[nIdx]];
    for (nIdx = 1, chTag = 0; nIdx < 256; ++nIdx)
        if (nUsedTable[nIdx] < nUsedTable[chTag]) chTag = nIdx;

    nEncoded = 0; nEncLen = 0; nRunLen = 1;
    pDstBuf[nEncLen++] = chTag;
    chPrevData = SRAM[nEncoded++];

    while (nEncoded < SRAM_SIZE && nEncLen < SRAM_SIZE - 133) {
        chData = SRAM[nEncoded++];
        if (chPrevData == chData && nRunLen < 256)
            ++nRunLen;
        else {
            if (nRunLen >= 4 || chPrevData == chTag) {
                pDstBuf[nEncLen++] = chTag;
                pDstBuf[nEncLen++] = chPrevData;
                pDstBuf[nEncLen++] = nRunLen - 1;
            } else {
                for (nIdx = 0; nIdx < nRunLen; ++nIdx)
                    pDstBuf[nEncLen++] = chPrevData;
            }
            chPrevData = chData;
            nRunLen = 1;
        }
    }
    if (nRunLen >= 4 || chPrevData == chTag) {
        pDstBuf[nEncLen++] = chTag;
        pDstBuf[nEncLen++] = chPrevData;
        pDstBuf[nEncLen++] = nRunLen - 1;
    } else {
        for (nIdx = 0; nIdx < nRunLen; ++nIdx)
            pDstBuf[nEncLen++] = chPrevData;
    }

    fp = fopen(szSaveName, "wb");
    if (fp == NULL) return -1;
    fwrite(pDstBuf, nEncLen, 1, fp);
    fclose(fp);
    return 0;
}

// =================================================================
// InfoNES HAL Functions
// =================================================================

// ---------------------------------------------------------------
// InfoNES_Menu — Called each frame; return -1 to quit
// ---------------------------------------------------------------
int InfoNES_Menu()
{
    if (!running) return -1;
    return 0;
}

// ---------------------------------------------------------------
// InfoNES_ReadRom — Load ROM from filesystem
// ---------------------------------------------------------------
int InfoNES_ReadRom(const char *pszFileName)
{
    FILE *fp = fopen(pszFileName, "rb");
    if (fp == NULL) {
        fprintf(stderr, "Cannot open ROM: %s\n", pszFileName);
        return -1;
    }

    fread(&NesHeader, sizeof(NesHeader), 1, fp);
    if (memcmp(NesHeader.byID, "NES\x1a", 4) != 0) {
        fprintf(stderr, "Not a valid NES ROM: %s\n", pszFileName);
        fclose(fp);
        return -1;
    }

    memset(SRAM, 0, SRAM_SIZE);

    if (NesHeader.byInfo1 & 4)
        fread(&SRAM[0x1000], 512, 1, fp);

    ROM = (BYTE *)malloc(NesHeader.byRomSize * 0x4000);
    fread(ROM, 0x4000, NesHeader.byRomSize, fp);

    if (NesHeader.byVRomSize > 0) {
        VROM = (BYTE *)malloc(NesHeader.byVRomSize * 0x2000);
        fread(VROM, 0x2000, NesHeader.byVRomSize, fp);
    }

    fclose(fp);

    printf("ROM: %s\n", pszFileName);
    printf("  PRG: %d x 16KB, CHR: %d x 8KB, Mapper: %d\n",
           NesHeader.byRomSize, NesHeader.byVRomSize,
           (NesHeader.byInfo1 >> 4) | (NesHeader.byInfo2 & 0xF0));
    return 0;
}

// ---------------------------------------------------------------
// InfoNES_ReleaseRom — Free ROM memory
// ---------------------------------------------------------------
void InfoNES_ReleaseRom()
{
    if (ROM)  { free(ROM);  ROM  = NULL; }
    if (VROM) { free(VROM); VROM = NULL; }
}

// ---------------------------------------------------------------
// InfoNES_LoadFrame — Blit WorkFrame to OCM framebuffer
// ---------------------------------------------------------------
void InfoNES_LoadFrame()
{
    // Blit NES visible area (lines 8..231) centered in 320x240 framebuffer.
    // WorkFrame pixels are xRGB555 (bit 15 = sprite priority flag, not color).
    // Convert to RGB565 during blit: strip bit 15, shift R+G up by 1.
    // Uses 64-bit writes (4 pixels per bus transaction) to reduce device
    // memory round-trips by 4x (O_SYNC makes each write a full bus round-trip).
    for (int y = NES_VISIBLE_TOP; y < NES_H - NES_VISIBLE_BOT; y++) {
        int fb_y = (y - NES_VISIBLE_TOP) + FB_Y_OFFSET;
        uint64_t *src64 = (uint64_t *)&WorkFrame[y * NES_W];
        volatile uint64_t *dst64 = (volatile uint64_t *)&fb[fb_y * FB_WIDTH + FB_X_OFFSET];
        for (int x = 0; x < NES_W / 4; x++) {
            uint64_t p  = src64[x] & 0x7FFF7FFF7FFF7FFFULL;  // strip priority flags
            uint64_t rg = p & 0x7FE07FE07FE07FE0ULL;         // R5+G5 fields
            uint64_t b  = p & 0x001F001F001F001FULL;          // B5 field
            uint64_t gm = (p >> 4) & 0x0020002000200020ULL;   // g5 MSB → bit 5
            dst64[x] = (rg << 1) | gm | b;   // xRGB555 → RGB565 (green bit-replicated)
        }
    }

    // Frame pacing — target 60 fps (called once per rendered frame)
    frame_count++;
    uint64_t target_ns = (frame_count * 1000000000ULL) / 60;

    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    uint64_t now_ns   = (uint64_t)now.tv_sec   * 1000000000ULL + (uint64_t)now.tv_nsec;
    uint64_t start_ns = (uint64_t)frame_start.tv_sec * 1000000000ULL + (uint64_t)frame_start.tv_nsec;
    uint64_t elapsed_ns = now_ns - start_ns;

    if (elapsed_ns < target_ns) {
        uint64_t sleep_ns = target_ns - elapsed_ns;
        struct timespec req;
        req.tv_sec  = 0;
        req.tv_nsec = (long)(sleep_ns % 1000000000ULL);
        nanosleep(&req, NULL);
    }

    // FPS counter (print every 120 frames)
    static struct timespec fps_start;
    static uint64_t fps_frame;
    if (frame_count == 1) { fps_start = frame_start; fps_frame = 0; }
    if ((frame_count % 120) == 0) {
        uint64_t fps_ns = now_ns - ((uint64_t)fps_start.tv_sec * 1000000000ULL + fps_start.tv_nsec);
        fprintf(stderr, "FPS: %.1f\n", (double)(frame_count - fps_frame) * 1e9 / (double)fps_ns);
        clock_gettime(CLOCK_MONOTONIC, &fps_start);
        fps_frame = frame_count;
    }
}

// ---------------------------------------------------------------
// InfoNES_PadState — Read input from OCM, map to NES pad bits
// ---------------------------------------------------------------
// NES pad bits: A(0), B(1), Sel(2), Start(3), Up(4), Down(5), Left(6), Right(7)
void InfoNES_PadState(DWORD *pdwPad1, DWORD *pdwPad2, DWORD *pdwSystem)
{
    uint32_t joy0 = 0, joy1 = 0;
    static uint32_t last_joy0 = 0, last_joy1 = 0;

    // Seqlock snapshot: reject odd/in-flight or changed sequence reads.
    int got = 0;
    for (int tries = 0; tries < 4; tries++) {
        uint8_t seq0 = input_blk->seq_num;
        if (seq0 & 1) continue;
        DMB_OSHLD();
        uint32_t j0 = input_blk->joy0_buttons;
        uint32_t j1 = input_blk->joy1_buttons;
        DMB_OSHLD();
        uint8_t seq1 = input_blk->seq_num;
        if (seq0 == seq1 && !(seq1 & 1)) {
            joy0 = j0;
            joy1 = j1;
            last_joy0 = j0;
            last_joy1 = j1;
            got = 1;
            break;
        }
    }
    if (!got) {
        joy0 = last_joy0;
        joy1 = last_joy1;
    }

    // NES has only A, B, Select, Start — no X/Y/L/R.
    // Arduino gamepad sends Start as BTN_NORTH → JOY_X (bit 8),
    // not BTN_START → JOY_START (bit 4). Map both JOY_START and
    // JOY_X to NES Start, and both JOY_SELECT and JOY_Y to NES Select.
    DWORD pad1 = 0;
    if (joy0 & JOY_A)      pad1 |= (1 << 0);   // A
    if (joy0 & JOY_B)      pad1 |= (1 << 1);   // B
    if (joy0 & JOY_SELECT) pad1 |= (1 << 2);   // Select
    if (joy0 & JOY_Y)      pad1 |= (1 << 2);   // Y → Select (NES has no Y)
    if (joy0 & JOY_START)  pad1 |= (1 << 3);   // Start
    if (joy0 & JOY_X)      pad1 |= (1 << 3);   // X → Start (Arduino Start=JOY_X)
    if (joy0 & JOY_UP)     pad1 |= (1 << 4);
    if (joy0 & JOY_DOWN)   pad1 |= (1 << 5);
    if (joy0 & JOY_LEFT)   pad1 |= (1 << 6);
    if (joy0 & JOY_RIGHT)  pad1 |= (1 << 7);

    DWORD pad2 = 0;
    if (joy1 & JOY_A)      pad2 |= (1 << 0);
    if (joy1 & JOY_B)      pad2 |= (1 << 1);
    if (joy1 & JOY_SELECT) pad2 |= (1 << 2);
    if (joy1 & JOY_Y)      pad2 |= (1 << 2);
    if (joy1 & JOY_START)  pad2 |= (1 << 3);
    if (joy1 & JOY_X)      pad2 |= (1 << 3);
    if (joy1 & JOY_UP)     pad2 |= (1 << 4);
    if (joy1 & JOY_DOWN)   pad2 |= (1 << 5);
    if (joy1 & JOY_LEFT)   pad2 |= (1 << 6);
    if (joy1 & JOY_RIGHT)  pad2 |= (1 << 7);

    *pdwPad1 = pad1;
    *pdwPad2 = pad2;
    *pdwSystem = running ? 0 : PAD_SYS_QUIT;
}

// ---------------------------------------------------------------
// InfoNES_MemoryCopy / MemorySet
// ---------------------------------------------------------------
void *InfoNES_MemoryCopy(void *dest, const void *src, int count)
{
    return memcpy(dest, src, count);
}

void *InfoNES_MemorySet(void *dest, int c, int count)
{
    return memset(dest, c, count);
}

// ---------------------------------------------------------------
// InfoNES_DebugPrint / MessageBox
// ---------------------------------------------------------------
void InfoNES_DebugPrint(char *pszMsg)
{
    fprintf(stderr, "[NES] %s", pszMsg);
}

void InfoNES_MessageBox(char *pszMsg, ...)
{
    va_list args;
    va_start(args, pszMsg);
    vfprintf(stderr, pszMsg, args);
    va_end(args);
    fprintf(stderr, "\n");
}

// ---------------------------------------------------------------
// InfoNES_Wait — Called per-scanline (262x/frame), must be no-op.
// Frame pacing is done in InfoNES_LoadFrame() instead.
// ---------------------------------------------------------------
void InfoNES_Wait()
{
}

// ---------------------------------------------------------------
// InfoNES_SoundInit / SoundOpen / SoundClose
// ---------------------------------------------------------------
void InfoNES_SoundInit(void)
{
    // Build NES nonlinear mixer lookup tables (NESdev wiki formulas)
    // These model the actual resistor-ladder DACs in the NES hardware.
    // Scale factor 28000 keeps max combined output (~28000) well within
    // int16_t range after DC-blocking, avoiding transient clipping.
    nes_pulse_lut[0] = 0;
    for (int i = 1; i <= 30; i++)
        nes_pulse_lut[i] = (int16_t)(95.52 / (8128.0 / i + 100.0) * 28000.0);

    nes_tnd_lut[0] = 0;
    for (int i = 1; i <= 202; i++)
        nes_tnd_lut[i] = (int16_t)(163.67 / (24329.0 / i + 100.0) * 28000.0);

    // Reset DC-blocking filter
    dc_prev_x = dc_prev_y = 0.0;
}

int InfoNES_SoundOpen(int samples_per_sync, int sample_rate)
{
    fprintf(stderr, "DBG: SoundOpen(%d, %d)\n", samples_per_sync, sample_rate);
    printf("Audio: %d Hz source, %d samples/frame, resampling to %d Hz\n",
           sample_rate, samples_per_sync, SAMPLE_RATE);

    audio_src_rate = sample_rate;

    // Prefill ring buffer with silence
    ring_prefill();

    // Init resampling state
    resample_phase = 0.0;
    prev_sample = 0;
    audio_active = 1;
    clock_gettime(CLOCK_MONOTONIC, &audio_start);
    audio_samples_written = PREFILL;
    audio_samples_dropped = 0;

    return 1;   // success
}

void InfoNES_SoundClose(void)
{
    audio_active = 0;
    audio_ctrl->ctrl = 0;
    DMB_OSHST();
}

// ---------------------------------------------------------------
// InfoNES_SoundOutput — Mix + resample + write to ring buffer
// ---------------------------------------------------------------
void InfoNES_SoundOutput(int samples, BYTE *wave1, BYTE *wave2,
                         BYTE *wave3, BYTE *wave4, BYTE *wave5)
{
    if (!audio_active || samples <= 0) return;

    static int sound_call_count = 0;
    if (sound_call_count++ < 3)
        fprintf(stderr, "DBG: SoundOutput #%d, samples=%d\n", sound_call_count, samples);

    // Step 1: Mix using NES nonlinear mixer LUTs (NESdev wiki formulas).
    // The LUTs model the real NES resistor-ladder DAC characteristics,
    // producing correct relative volumes and timbres between channels.
    //
    // InfoNES wave buffer ranges (from pAPU):
    //   pulse1/2: 0-30 (duty_bit * volume, may exceed 15 with envelope bug)
    //   triangle: 0-255 (pre-scaled via triangle_50[] LUT)
    //   noise:    0-15  (raw volume / envelope)
    //   dpcm:     0-127 (delta counter * 2 + bit)
    //
    // NES DAC expects: pulse 0-15 each, triangle 0-15, noise 0-15, dpcm 0-127.
    // We clamp/rescale to match.
    int16_t input_mono[2048];
    if (samples > 2048) samples = 2048;

    for (int i = 0; i < samples; i++) {
        // Clamp each pulse to NES DAC range (0-15) before summing.
        int p1 = wave1[i]; if (p1 > 15) p1 = 15;
        int p2 = wave2[i]; if (p2 > 15) p2 = 15;
        int pulse_sum = p1 + p2;  // 0-30, matches nes_pulse_lut[] range

        // Triangle: rescale 0-255 → 0-15 (NES DAC range)
        int tri = wave3[i] >> 4;  // 0-15

        int noise = wave4[i] & 0x0f;   // already 0-15
        int dpcm  = wave5[i] & 0x7f;   // already 0-127

        // TND index: 3*tri + 2*noise + dpcm, max = 45+30+127 = 202
        int tnd_idx = 3 * tri + 2 * noise + dpcm;
        if (tnd_idx > 202) tnd_idx = 202;

        // Nonlinear mix (peaks at ~28000, well within int16_t range)
        double raw = (double)nes_pulse_lut[pulse_sum] + (double)nes_tnd_lut[tnd_idx];

        // DC-blocking high-pass filter (removes DC shift when channels
        // toggle on/off — equivalent to real NES AC coupling capacitor)
        // y[n] = x[n] - x[n-1] + α * y[n-1], α=0.998 (~14 Hz cutoff @ 44.1kHz)
        double y = raw - dc_prev_x + 0.998 * dc_prev_y;
        dc_prev_x = raw;
        dc_prev_y = y;

        int s = (int)y;
        if (s > 32000) s = 32000;
        if (s < -32000) s = -32000;
        input_mono[i] = (int16_t)s;
    }

    // Step 2: Resample from source rate (44100) to 48000 Hz
    // Linear interpolation with fractional phase accumulator.
    // CRITICAL: use floor() not (int) cast for idx — (int)(-0.3) = 0
    // (truncates toward zero) but floor(-0.3) = -1 (correct).
    // Wrong truncation creates negative frac → extrapolation → chirps/bleeps.
    double ratio = (double)audio_src_rate / (double)SAMPLE_RATE;
    int16_t out_buf[2048 * 2];      // stereo output (L, R pairs)
    int out_count = 0;

    while (resample_phase < (double)(samples - 1) && out_count < 2048) {
        int idx = (int)floor(resample_phase);
        double frac = resample_phase - (double)idx;

        int16_t s0 = (idx >= 0) ? input_mono[idx] : prev_sample;
        int16_t s1 = input_mono[idx + 1];
        int16_t out = (int16_t)((double)s0 + ((double)s1 - (double)s0) * frac);

        // Mono → stereo (same on both channels)
        out_buf[out_count * 2]     = out;
        out_buf[out_count * 2 + 1] = out;
        out_count++;

        resample_phase += ratio;
    }

    // Carry fractional phase to next call
    resample_phase -= (double)samples;
    if (samples > 0)
        prev_sample = input_mono[samples - 1];

    // Step 3: Monotonic-clock pacing to avoid overrunning the blind ring
    // buffer when emulator timing briefly runs ahead of real-time.
    if (out_count > 0) {
        uint64_t target = audio_target_samples(&audio_start);
        int to_write = 0;
        if (target > audio_samples_written) {
            uint64_t behind = target - audio_samples_written;
            to_write = (behind > (uint64_t)out_count) ? out_count : (int)behind;
        }

        if (to_write > 0) {
            ring_write_samples(out_buf, to_write);
            audio_samples_written += (uint64_t)to_write;
        }
        if (to_write < out_count)
            audio_samples_dropped += (uint64_t)(out_count - to_write);

        static uint64_t last_stat_ns = 0;
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        uint64_t now_ns = (uint64_t)now.tv_sec * 1000000000ULL + (uint64_t)now.tv_nsec;
        if (now_ns - last_stat_ns >= 5000000000ULL) {
            fprintf(stderr, "DBG: audio written=%llu dropped=%llu target=%llu\n",
                    (unsigned long long)audio_samples_written,
                    (unsigned long long)audio_samples_dropped,
                    (unsigned long long)target);
            last_stat_ns = now_ns;
        }
    }
}

// =================================================================
// main()
// =================================================================
int main(int argc, char *argv[])
{
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <rom.nes>\n", argv[0]);
        fprintf(stderr, "NES emulator for RetroDE.\n");
        fprintf(stderr, "  Ensure input_daemon is running for controller input.\n");
        fprintf(stderr, "  Set SW[0]=1 for framebuffer display.\n");
        return 1;
    }

    strncpy(szRomName, argv[1], sizeof(szRomName) - 1);
    szRomName[sizeof(szRomName) - 1] = '\0';

    // Open /dev/mem for OCM access
    int fd = open("/dev/mem", O_RDWR | O_SYNC);
    if (fd < 0) {
        perror("open /dev/mem");
        return 1;
    }

    ocm_base = (volatile uint8_t *)mmap(NULL, MAP_SIZE, PROT_READ | PROT_WRITE,
                                         MAP_SHARED, fd, HPS2FPGA_BASE);
    if (ocm_base == MAP_FAILED) {
        perror("mmap");
        close(fd);
        return 1;
    }

    fb         = (volatile uint16_t *)(ocm_base + FB_OFF);
    audio_ring = (volatile uint32_t *)(ocm_base + AUDIO_RING_OFF);
    audio_ctrl = (volatile audio_ctrl_t *)(ocm_base + AUDIO_CTRL_OFF);
    input_blk  = (volatile input_block_t *)(ocm_base + INPUT_OFF);

    fprintf(stderr, "DBG: mmap OK, ocm_base=%p fb=%p ring=%p ctrl=%p input=%p\n",
            ocm_base, fb, audio_ring, audio_ctrl, input_blk);

    // Clear framebuffer to black using 64-bit writes for speed
    // (memset uses NEON which is illegal on ARM64 Device memory from O_SYNC mmap)
    {
        volatile uint64_t *fb64 = (volatile uint64_t *)fb;
        for (int i = 0; i < FB_WIDTH * FB_HEIGHT / 4; i++)
            fb64[i] = 0;
    }

    // Initialize RGB565 palette
    init_palette();

    // Initialize frame pacing
    frame_count = 0;
    clock_gettime(CLOCK_MONOTONIC, &frame_start);

    // Signal handlers for clean shutdown
    signal(SIGINT, sighandler);
    signal(SIGTERM, sighandler);

    printf("RetroDE NES Emulator\n");
    printf("Loading: %s\n", szRomName);

    fprintf(stderr, "DBG: loading ROM...\n");
    // Load ROM
    if (InfoNES_Load(szRomName) != 0) {
        fprintf(stderr, "Failed to load ROM: %s\n", szRomName);
        munmap((void *)ocm_base, MAP_SIZE);
        close(fd);
        return 1;
    }

    fprintf(stderr, "DBG: ROM loaded OK\n");

    // Load SRAM if available
    LoadSRAM();

    fprintf(stderr, "DBG: entering main loop...\n");
    // Run emulator main loop (returns when InfoNES_Menu returns -1)
    InfoNES_Main();

    // Save SRAM
    SaveSRAM();

    // Cleanup
    printf("\nShutting down...\n");
    audio_ctrl->ctrl = 0;
    DMB_OSHST();
    {
        volatile uint64_t *fb64 = (volatile uint64_t *)fb;
        for (int i = 0; i < FB_WIDTH * FB_HEIGHT / 4; i++)
            fb64[i] = 0;
    }

    munmap((void *)ocm_base, MAP_SIZE);
    close(fd);
    return 0;
}
