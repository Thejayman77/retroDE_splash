// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
// ============================================================================
// retro_run.c — RetroDE libretro Frontend
// ============================================================================
// Loads any libretro core (.so) and runs it through the RetroDE FPGA
// pipeline: OCM framebuffer (320x240 RGB565) + audio ring buffer + input.
//
// Build (on HPS):  gcc -O2 -o retro_run retro_run.c -ldl -lm
// Cross:  aarch64-linux-gnu-gcc -O2 -o retro_run retro_run.c -ldl -lm
//
// Usage: sudo ./retro_run <core.so> <rom_file>
//   Ensure input_daemon is running for controller input.
//   Set SW[0]=1 for framebuffer display on HDMI.
//
// Getting cores (on HPS):
//   git clone https://github.com/libretro/FCEUmm && cd FCEUmm
//   make -f Makefile.libretro          # builds fceumm_libretro.so
//
//   git clone https://github.com/libretro/nestopia && cd nestopia
//   make -f Makefile.libretro          # builds nestopia_libretro.so
// ============================================================================

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>
#include <stdbool.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <signal.h>
#include <time.h>
#include <math.h>

// ---------------------------------------------------------------
// Memory barriers (ARM64)
// ---------------------------------------------------------------
#ifdef __aarch64__
#define DMB_OSHST() __asm__ volatile("dmb oshst" ::: "memory")
#define DMB_OSHLD() __asm__ volatile("dmb oshld" ::: "memory")
#else
#define DMB_OSHST() __asm__ volatile("" ::: "memory")
#define DMB_OSHLD() __asm__ volatile("" ::: "memory")
#endif

// ---------------------------------------------------------------
// OCM Hardware (Agilex 5 hps2fpga bridge)
// ---------------------------------------------------------------
#define HPS2FPGA_BASE      0x40000000
#define OCM_MAP_SIZE        (256 * 1024)

#define FB_OFF              0x00000
#define FB_WIDTH            320
#define FB_HEIGHT           240

#define VSYNC_OFF           0x25800   // FPGA writes frame counter here each vsync
#define INPUT_OFF           0x32000
#define AUDIO_CTRL_OFF      0x32800
#define AUDIO_RING_OFF      0x33000
#define RING_SAMPLES        8192
#define RING_MASK           (RING_SAMPLES - 1)
#define TARGET_SAMPLE_RATE  48000
#define PREFILL             (RING_SAMPLES / 2)

// ---------------------------------------------------------------
// SNES-style button bitmap (matches input_daemon / input_common.h)
// ---------------------------------------------------------------
#define JOY_RIGHT   (1u << 0)
#define JOY_LEFT    (1u << 1)
#define JOY_DOWN    (1u << 2)
#define JOY_UP      (1u << 3)
#define JOY_START   (1u << 4)
#define JOY_SELECT  (1u << 5)
#define JOY_Y       (1u << 6)
#define JOY_B       (1u << 7)
#define JOY_X       (1u << 8)
#define JOY_A       (1u << 9)
#define JOY_L       (1u << 10)
#define JOY_R       (1u << 11)

typedef struct __attribute__((packed)) {
    uint32_t joy0_buttons;
    uint32_t joy1_buttons;
    int8_t   joy0_ax, joy0_ay, joy1_ax, joy1_ay;
    uint8_t  input_flags;
    uint8_t  seq_num;
    uint16_t reserved;
    uint32_t key_state[4];
} input_block_t;

typedef struct {
    volatile uint32_t ctrl;   // [15:0]=write_ptr, [16]=enable
    volatile uint32_t rsvd[3];
} audio_ctrl_t;

// ---------------------------------------------------------------
// Minimal libretro API subset (avoids needing full libretro.h)
// ---------------------------------------------------------------
#define RETRO_API_VERSION 1

#define RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY   9
#define RETRO_ENVIRONMENT_SET_PIXEL_FORMAT      10
#define RETRO_ENVIRONMENT_GET_VARIABLE          15
#define RETRO_ENVIRONMENT_SET_VARIABLES         16
#define RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE   17
#define RETRO_ENVIRONMENT_GET_LOG_INTERFACE     27
#define RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY    31
#define RETRO_ENVIRONMENT_SET_GEOMETRY          37
#define RETRO_ENVIRONMENT_GET_INPUT_BITMASKS    (52 | 0x10000)

#define RETRO_PIXEL_FORMAT_0RGB1555  0
#define RETRO_PIXEL_FORMAT_XRGB8888  1
#define RETRO_PIXEL_FORMAT_RGB565    2

#define RETRO_DEVICE_JOYPAD  1
enum {
    RETRO_JOYPAD_B, RETRO_JOYPAD_Y, RETRO_JOYPAD_SELECT, RETRO_JOYPAD_START,
    RETRO_JOYPAD_UP, RETRO_JOYPAD_DOWN, RETRO_JOYPAD_LEFT, RETRO_JOYPAD_RIGHT,
    RETRO_JOYPAD_A, RETRO_JOYPAD_X, RETRO_JOYPAD_L, RETRO_JOYPAD_R,
    RETRO_JOYPAD_COUNT
};
#define RETRO_DEVICE_ID_JOYPAD_MASK 256

#define RETRO_MEMORY_SAVE_RAM 0

struct retro_game_info { const char *path; const void *data; size_t size; const char *meta; };
struct retro_game_geometry { unsigned base_width, base_height, max_width, max_height; float aspect_ratio; };
struct retro_system_timing { double fps, sample_rate; };
struct retro_system_av_info { struct retro_game_geometry geometry; struct retro_system_timing timing; };
struct retro_system_info { const char *library_name, *library_version, *valid_extensions; bool need_fullpath, block_extract; };
struct retro_variable { const char *key, *value; };
enum retro_log_level { RETRO_LOG_DEBUG, RETRO_LOG_INFO, RETRO_LOG_WARN, RETRO_LOG_ERROR };
typedef void (*retro_log_printf_t)(enum retro_log_level, const char *, ...);
struct retro_log_callback { retro_log_printf_t log; };

typedef bool (*retro_environment_t)(unsigned, void *);
typedef void (*retro_video_refresh_t)(const void *, unsigned, unsigned, size_t);
typedef void (*retro_audio_sample_t)(int16_t, int16_t);
typedef size_t (*retro_audio_sample_batch_t)(const int16_t *, size_t);
typedef void (*retro_input_poll_t)(void);
typedef int16_t (*retro_input_state_t)(unsigned, unsigned, unsigned, unsigned);

// ---------------------------------------------------------------
// Core function pointer table
// ---------------------------------------------------------------
static struct {
    void *handle;
    void     (*init)(void);
    void     (*deinit)(void);
    unsigned (*api_version)(void);
    void     (*get_system_info)(struct retro_system_info *);
    void     (*get_system_av_info)(struct retro_system_av_info *);
    void     (*set_environment)(retro_environment_t);
    void     (*set_video_refresh)(retro_video_refresh_t);
    void     (*set_audio_sample)(retro_audio_sample_t);
    void     (*set_audio_sample_batch)(retro_audio_sample_batch_t);
    void     (*set_input_poll)(retro_input_poll_t);
    void     (*set_input_state)(retro_input_state_t);
    void     (*set_controller_port_device)(unsigned, unsigned);
    bool     (*load_game)(const struct retro_game_info *);
    void     (*unload_game)(void);
    void     (*run)(void);
    void    *(*get_memory_data)(unsigned);
    size_t   (*get_memory_size)(unsigned);
} core;

// ---------------------------------------------------------------
// Global state
// ---------------------------------------------------------------
static volatile uint8_t  *ocm_base;
static volatile uint16_t *fb;
static volatile uint32_t *audio_ring;
static volatile audio_ctrl_t *audio_ctrl;
static volatile input_block_t *input_blk;
static volatile uint32_t *vsync_cnt;     // FPGA frame counter (increments on vsync)

static volatile int running = 1;
static int pixel_format = RETRO_PIXEL_FORMAT_0RGB1555;

// Audio
static uint16_t audio_write_ptr;
static double   resample_ratio;    // core_rate / target_rate
static double   resample_phase;
static int16_t  resample_prev_l, resample_prev_r;
static int      audio_active;
static struct timespec audio_start;
static uint64_t audio_samples_written;

// Input (read from OCM each frame)
static uint32_t pad_state[2];

// Frame pacing
static struct timespec frame_start;
static uint64_t frame_count;
static double target_fps;

// Shadow framebuffer (fast cached RAM — format-convert here, then bulk-copy to OCM)
static uint16_t shadow_fb[FB_WIDTH * FB_HEIGHT];

// Paths
static char system_dir[4096], save_dir[4096], save_path[4096];

// ---------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------
static void sighandler(int sig) { (void)sig; running = 0; }

static void ring_write_sample(int16_t left, int16_t right) {
    audio_ring[audio_write_ptr] = ((uint32_t)(uint16_t)right << 16) | (uint16_t)left;
    audio_write_ptr = (audio_write_ptr + 1) & RING_MASK;
}

static void ring_flush(void) {
    DMB_OSHST();
    audio_ctrl->ctrl = (1u << 16) | audio_write_ptr;
}

static void ring_prefill(void) {
    for (int i = 0; i < PREFILL; i++) audio_ring[i] = 0;
    DMB_OSHST();
    audio_write_ptr = (uint16_t)PREFILL;
    audio_ctrl->ctrl = (1u << 16) | audio_write_ptr;
}

static uint64_t audio_target_samples(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    uint64_t now_ns  = (uint64_t)now.tv_sec * 1000000000ULL + now.tv_nsec;
    uint64_t start_ns = (uint64_t)audio_start.tv_sec * 1000000000ULL + audio_start.tv_nsec;
    return PREFILL + ((now_ns - start_ns) * TARGET_SAMPLE_RATE) / 1000000000ULL;
}

static uint32_t dbg_last_pad;  // track changes for debug

static void poll_input(void) {
    // Seqlock read: input_daemon writes odd seq (begin), data, even seq (end).
    // We check for even seq, read data, verify seq unchanged.
    // On failure after 4 tries, keep previous pad_state (no input dropout).
    for (int tries = 0; tries < 4; tries++) {
        uint8_t seq0 = input_blk->seq_num;
        if (seq0 & 1) continue;
        DMB_OSHLD();
        uint32_t j0 = input_blk->joy0_buttons;
        uint32_t j1 = input_blk->joy1_buttons;
        DMB_OSHLD();
        if (seq0 == input_blk->seq_num) {
            pad_state[0] = j0;
            pad_state[1] = j1;
            if (j0 != dbg_last_pad) {
                fprintf(stderr, "[INPUT] pad0=0x%08X\n", j0);
                dbg_last_pad = j0;
            }
            return;
        }
    }
}

// Libretro button ID → JOY bitmap bitmask
// Multiple bits = accept any (e.g., Start accepts JOY_START or JOY_X because
// Arduino gamepads send BTN_NORTH for Start, which maps to JOY_X in evdev)
static const uint32_t retro_to_joy[RETRO_JOYPAD_COUNT] = {
    [RETRO_JOYPAD_B]      = JOY_B,                [RETRO_JOYPAD_Y]      = JOY_Y,
    [RETRO_JOYPAD_SELECT] = JOY_SELECT,            [RETRO_JOYPAD_START]  = JOY_START | JOY_X,
    [RETRO_JOYPAD_UP]     = JOY_UP,                [RETRO_JOYPAD_DOWN]   = JOY_DOWN,
    [RETRO_JOYPAD_LEFT]   = JOY_LEFT,              [RETRO_JOYPAD_RIGHT]  = JOY_RIGHT,
    [RETRO_JOYPAD_A]      = JOY_A,                 [RETRO_JOYPAD_X]      = JOY_X | JOY_START,
    [RETRO_JOYPAD_L]      = JOY_L,                 [RETRO_JOYPAD_R]      = JOY_R,
};

// ---------------------------------------------------------------
// Libretro callbacks
// ---------------------------------------------------------------

static void core_log(enum retro_log_level level, const char *fmt, ...) {
    (void)level;
    va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap);
}

static bool core_environment(unsigned cmd, void *data) {
    switch (cmd) {
    case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT:
        pixel_format = *(const unsigned *)data;
        return true;
    case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY:
        *(const char **)data = system_dir;
        return true;
    case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY:
        *(const char **)data = save_dir;
        return true;
    case RETRO_ENVIRONMENT_GET_LOG_INTERFACE:
        ((struct retro_log_callback *)data)->log = core_log;
        return true;
    case RETRO_ENVIRONMENT_GET_VARIABLE:
        if (data) ((struct retro_variable *)data)->value = NULL;
        return false;
    case RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE:
        if (data) *(bool *)data = false;
        return true;
    case RETRO_ENVIRONMENT_GET_INPUT_BITMASKS:
        if (data) *(bool *)data = true;
        return true;
    default:
        return false;
    }
}

static void core_video_refresh(const void *data, unsigned width, unsigned height, size_t pitch) {
    if (!data) return;  // duplicate frame signal

    // Center core output within 320x240, clip if larger
    unsigned copy_w = (width  < FB_WIDTH)  ? width  : FB_WIDTH;
    unsigned copy_h = (height < FB_HEIGHT) ? height : FB_HEIGHT;
    int x_off = (int)(FB_WIDTH  - copy_w) / 2;
    int y_off = (int)(FB_HEIGHT - copy_h) / 2;
    unsigned src_x = (width  > FB_WIDTH)  ? (width  - FB_WIDTH)  / 2 : 0;
    unsigned src_y = (height > FB_HEIGHT) ? (height - FB_HEIGHT) / 2 : 0;

    // Phase 1: Convert into shadow_fb (fast cached RAM)
    for (unsigned y = 0; y < copy_h; y++) {
        const uint8_t *src_row = (const uint8_t *)data + (src_y + y) * pitch;
        uint16_t *dst = &shadow_fb[(y_off + y) * FB_WIDTH + x_off];

        if (pixel_format == RETRO_PIXEL_FORMAT_RGB565) {
            memcpy(dst, (const uint16_t *)src_row + src_x, copy_w * 2);

        } else if (pixel_format == RETRO_PIXEL_FORMAT_XRGB8888) {
            const uint32_t *src = (const uint32_t *)src_row + src_x;
            for (unsigned x = 0; x < copy_w; x++) {
                uint32_t c = src[x];
                dst[x] = ((c >> 8) & 0xF800) | ((c >> 5) & 0x07E0) | ((c >> 3) & 0x001F);
            }

        } else { // RETRO_PIXEL_FORMAT_0RGB1555
            const uint16_t *src = (const uint16_t *)src_row + src_x;
            for (unsigned x = 0; x < copy_w; x++) {
                uint16_t c = src[x];
                uint16_t r5 = (c >> 10) & 0x1F;
                uint16_t g5 = (c >> 5)  & 0x1F;
                uint16_t b5 = c & 0x1F;
                dst[x] = (r5 << 11) | (((g5 << 1) | (g5 >> 4)) << 5) | b5;
            }
        }
    }

    // Phase 2: Wait for vsync, then bulk-copy to OCM
    // The FPGA writes a frame counter to OCM 0x25800 on each vsync.
    // By starting the copy right after vsync, we write top-down faster
    // than the display scans (28µs vs 67µs per source line), staying
    // ahead of the beam — no tearing.
    {
        uint32_t last_vs = *vsync_cnt;
        for (int i = 0; i < 1000000 && *vsync_cnt == last_vs; i++) ;
    }

    const uint64_t *src64 = (const uint64_t *)shadow_fb;
    volatile uint64_t *dst64 = (volatile uint64_t *)fb;
    for (int i = 0; i < FB_WIDTH * FB_HEIGHT / 4; i++)
        dst64[i] = src64[i];

    // Frame pacing — vsync wait provides the primary ~60fps lock.
    // This secondary pacing catches edge cases (core faster than display).
    frame_count++;
    uint64_t target_ns = (uint64_t)((double)frame_count * 1e9 / target_fps);
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    uint64_t elapsed = ((uint64_t)now.tv_sec * 1000000000ULL + now.tv_nsec) -
                       ((uint64_t)frame_start.tv_sec * 1000000000ULL + frame_start.tv_nsec);
    if (elapsed < target_ns) {
        struct timespec req = { 0, (long)(target_ns - elapsed) };
        nanosleep(&req, NULL);
    }
}

static void core_audio_sample(int16_t left, int16_t right) {
    if (!audio_active) return;
    uint64_t target = audio_target_samples();
    if (target > audio_samples_written) {
        ring_write_sample(left, right);
        audio_samples_written++;
        ring_flush();
    }
}

static size_t core_audio_sample_batch(const int16_t *data, size_t frames) {
    if (!audio_active || frames == 0) return frames;

    // Resample from core sample rate to 48kHz via linear interpolation
    int16_t out_l[4096], out_r[4096];
    int out_count = 0;

    while (resample_phase < (double)(frames - 1) && out_count < 4096) {
        int idx = (int)floor(resample_phase);
        double frac = resample_phase - (double)idx;

        int16_t l0 = (idx >= 0) ? data[idx * 2]     : resample_prev_l;
        int16_t r0 = (idx >= 0) ? data[idx * 2 + 1] : resample_prev_r;
        int16_t l1 = data[(idx + 1) * 2];
        int16_t r1 = data[(idx + 1) * 2 + 1];

        out_l[out_count] = (int16_t)((double)l0 + ((double)(l1 - l0)) * frac);
        out_r[out_count] = (int16_t)((double)r0 + ((double)(r1 - r0)) * frac);
        out_count++;
        resample_phase += resample_ratio;
    }

    resample_phase -= (double)frames;
    if (frames > 0) {
        resample_prev_l = data[(frames - 1) * 2];
        resample_prev_r = data[(frames - 1) * 2 + 1];
    }

    // Wall-clock pacing: write only what the ring buffer needs
    if (out_count > 0) {
        uint64_t target = audio_target_samples();
        int to_write = 0;
        if (target > audio_samples_written) {
            uint64_t behind = target - audio_samples_written;
            to_write = ((int)behind > out_count) ? out_count : (int)behind;
        }
        for (int i = 0; i < to_write; i++)
            ring_write_sample(out_l[i], out_r[i]);
        if (to_write > 0) {
            audio_samples_written += to_write;
            ring_flush();
        }
    }
    return frames;
}

static void core_input_poll(void) { poll_input(); }

static int16_t core_input_state(unsigned port, unsigned device, unsigned index, unsigned id) {
    (void)index;
    if (device != RETRO_DEVICE_JOYPAD || port > 1) return 0;

    // Bitmask mode: return all buttons in one call
    if (id == RETRO_DEVICE_ID_JOYPAD_MASK) {
        int16_t mask = 0;
        for (int i = 0; i < RETRO_JOYPAD_COUNT; i++)
            if (pad_state[port] & retro_to_joy[i]) mask |= (1 << i);
        return mask;
    }

    if (id >= RETRO_JOYPAD_COUNT) return 0;
    return (pad_state[port] & retro_to_joy[id]) ? 1 : 0;
}

// ---------------------------------------------------------------
// SRAM save/load
// ---------------------------------------------------------------
static void load_sram(void) {
    size_t sz = core.get_memory_size(RETRO_MEMORY_SAVE_RAM);
    void *mem = core.get_memory_data(RETRO_MEMORY_SAVE_RAM);
    if (!mem || !sz) return;
    FILE *f = fopen(save_path, "rb");
    if (f) { fread(mem, 1, sz, f); fclose(f);
             fprintf(stderr, "SRAM loaded: %s (%zu bytes)\n", save_path, sz); }
}

static void save_sram(void) {
    size_t sz = core.get_memory_size(RETRO_MEMORY_SAVE_RAM);
    void *mem = core.get_memory_data(RETRO_MEMORY_SAVE_RAM);
    if (!mem || !sz) return;
    FILE *f = fopen(save_path, "wb");
    if (f) { fwrite(mem, 1, sz, f); fclose(f);
             fprintf(stderr, "SRAM saved: %s (%zu bytes)\n", save_path, sz); }
}

// ---------------------------------------------------------------
// Load core (.so via dlopen)
// ---------------------------------------------------------------
#define LOAD_SYM(field, name) do { \
    *(void **)(&core.field) = dlsym(core.handle, "retro_" name); \
    if (!core.field) { fprintf(stderr, "Missing symbol: retro_%s\n", name); return -1; } \
} while(0)

static int load_core(const char *path) {
    core.handle = dlopen(path, RTLD_LAZY);
    if (!core.handle) { fprintf(stderr, "dlopen: %s\n", dlerror()); return -1; }

    LOAD_SYM(init,                   "init");
    LOAD_SYM(deinit,                 "deinit");
    LOAD_SYM(api_version,            "api_version");
    LOAD_SYM(get_system_info,        "get_system_info");
    LOAD_SYM(get_system_av_info,     "get_system_av_info");
    LOAD_SYM(set_environment,        "set_environment");
    LOAD_SYM(set_video_refresh,      "set_video_refresh");
    LOAD_SYM(set_audio_sample,       "set_audio_sample");
    LOAD_SYM(set_audio_sample_batch, "set_audio_sample_batch");
    LOAD_SYM(set_input_poll,         "set_input_poll");
    LOAD_SYM(set_input_state,        "set_input_state");
    LOAD_SYM(set_controller_port_device, "set_controller_port_device");
    LOAD_SYM(load_game,             "load_game");
    LOAD_SYM(unload_game,           "unload_game");
    LOAD_SYM(run,                   "run");
    LOAD_SYM(get_memory_data,       "get_memory_data");
    LOAD_SYM(get_memory_size,       "get_memory_size");
    return 0;
}

// ---------------------------------------------------------------
// main
// ---------------------------------------------------------------
int main(int argc, char *argv[]) {
    if (argc < 3) {
        fprintf(stderr,
            "Usage: %s <core.so> <rom_file>\n"
            "\n"
            "RetroDE libretro frontend. Runs any libretro core through the\n"
            "FPGA video/audio pipeline.\n"
            "\n"
            "  Ensure input_daemon is running for controller input.\n"
            "  Set SW[0]=1 for framebuffer display on HDMI.\n"
            "\n"
            "Example cores (build on HPS from source):\n"
            "  FCEUmm (NES):   make -f Makefile.libretro\n"
            "  Nestopia (NES): make -f Makefile.libretro\n"
            "  Snes9x (SNES):  make -f Makefile.libretro\n"
            "  Gambatte (GB):  make -f Makefile.libretro\n",
            argv[0]);
        return 1;
    }

    const char *core_path = argv[1];
    const char *rom_path  = argv[2];

    // Paths: system/save dirs = same as ROM
    strncpy(system_dir, rom_path, sizeof(system_dir) - 1);
    char *sep = strrchr(system_dir, '/');
    if (sep) *sep = '\0'; else strcpy(system_dir, ".");
    strncpy(save_dir, system_dir, sizeof(save_dir));

    // Save path: rom with .srm extension
    strncpy(save_path, rom_path, sizeof(save_path) - 1);
    char *dot = strrchr(save_path, '.');
    if (dot) strcpy(dot, ".srm"); else strcat(save_path, ".srm");

    // Load core
    if (load_core(core_path) < 0) return 1;

    struct retro_system_info sys_info = {0};
    core.get_system_info(&sys_info);
    printf("Core: %s %s (extensions: %s)\n",
           sys_info.library_name, sys_info.library_version, sys_info.valid_extensions);

    // Open /dev/mem for OCM
    int fd = open("/dev/mem", O_RDWR | O_SYNC);
    if (fd < 0) { perror("open /dev/mem"); return 1; }

    ocm_base = (volatile uint8_t *)mmap(NULL, OCM_MAP_SIZE, PROT_READ | PROT_WRITE,
                                         MAP_SHARED, fd, HPS2FPGA_BASE);
    if (ocm_base == MAP_FAILED) { perror("mmap"); close(fd); return 1; }

    fb         = (volatile uint16_t *)(ocm_base + FB_OFF);
    vsync_cnt  = (volatile uint32_t *)(ocm_base + VSYNC_OFF);
    audio_ring = (volatile uint32_t *)(ocm_base + AUDIO_RING_OFF);
    audio_ctrl = (volatile audio_ctrl_t *)(ocm_base + AUDIO_CTRL_OFF);
    input_blk  = (volatile input_block_t *)(ocm_base + INPUT_OFF);

    // Clear framebuffers (shadow first, then bulk-copy to OCM)
    memset(shadow_fb, 0, sizeof(shadow_fb));
    { const uint64_t *s64 = (const uint64_t *)shadow_fb;
      volatile uint64_t *d64 = (volatile uint64_t *)fb;
      for (int i = 0; i < FB_WIDTH * FB_HEIGHT / 4; i++) d64[i] = s64[i]; }

    // Set callbacks before init (some cores call environment during init)
    core.set_environment(core_environment);
    core.set_video_refresh(core_video_refresh);
    core.set_audio_sample(core_audio_sample);
    core.set_audio_sample_batch(core_audio_sample_batch);
    core.set_input_poll(core_input_poll);
    core.set_input_state(core_input_state);

    core.init();

    // Load ROM
    struct retro_game_info game = {0};
    game.path = rom_path;
    void *rom_buf = NULL;

    if (!sys_info.need_fullpath) {
        FILE *f = fopen(rom_path, "rb");
        if (!f) { perror(rom_path); return 1; }
        fseek(f, 0, SEEK_END);
        game.size = ftell(f);
        fseek(f, 0, SEEK_SET);
        rom_buf = malloc(game.size);
        fread(rom_buf, 1, game.size, f);
        fclose(f);
        game.data = rom_buf;
    }

    if (!core.load_game(&game)) {
        fprintf(stderr, "Failed to load: %s\n", rom_path);
        if (rom_buf) free(rom_buf);
        return 1;
    }
    if (rom_buf) free(rom_buf);

    // Get AV info
    struct retro_system_av_info av_info;
    core.get_system_av_info(&av_info);
    target_fps = av_info.timing.fps;
    double core_rate = av_info.timing.sample_rate;

    printf("Video: %ux%u @ %.2f fps\n",
           av_info.geometry.base_width, av_info.geometry.base_height, target_fps);
    printf("Audio: %.0f Hz -> %d Hz (resample ratio %.4f)\n",
           core_rate, TARGET_SAMPLE_RATE, core_rate / TARGET_SAMPLE_RATE);

    // Controller ports
    core.set_controller_port_device(0, RETRO_DEVICE_JOYPAD);
    core.set_controller_port_device(1, RETRO_DEVICE_JOYPAD);

    // Init audio
    resample_ratio = core_rate / (double)TARGET_SAMPLE_RATE;
    resample_phase = 0.0;
    resample_prev_l = resample_prev_r = 0;
    ring_prefill();
    audio_active = 1;
    clock_gettime(CLOCK_MONOTONIC, &audio_start);
    audio_samples_written = PREFILL;

    // Frame pacing
    frame_count = 0;
    clock_gettime(CLOCK_MONOTONIC, &frame_start);

    load_sram();

    signal(SIGINT, sighandler);
    signal(SIGTERM, sighandler);

    printf("Running %s. Ctrl+C to stop.\n", rom_path);

    while (running)
        core.run();

    // Cleanup
    save_sram();
    printf("\nShutting down...\n");
    audio_ctrl->ctrl = 0;
    DMB_OSHST();
    memset(shadow_fb, 0, sizeof(shadow_fb));
    { const uint64_t *s64 = (const uint64_t *)shadow_fb;
      volatile uint64_t *d64 = (volatile uint64_t *)fb;
      for (int i = 0; i < FB_WIDTH * FB_HEIGHT / 4; i++) d64[i] = s64[i]; }

    core.unload_game();
    core.deinit();
    dlclose(core.handle);
    munmap((void *)ocm_base, OCM_MAP_SIZE);
    close(fd);
    printf("Done.\n");
    return 0;
}
