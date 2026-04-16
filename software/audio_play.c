// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
// ============================================================================
// audio_play — HPS Audio Playback Test for RetroDE Phase 7
// ============================================================================
// Writes PCM audio samples to OCM ring buffer via hps2fpga bridge.
// FPGA audio_reader fetches samples at 48 kHz and sends to I2S/HDMI.
//
// Uses clock_gettime(CLOCK_MONOTONIC) for drift-free pacing — the HPS
// writes at exactly the wall-clock 48 kHz rate, matching the FPGA's
// crystal-derived consumption rate.  Blind usleep() consistently
// oversleeps by ~50-200µs per call, which causes cumulative underrun.
//
// Compile: aarch64-linux-gnu-gcc -O2 -static -o audio_play software/audio_play.c -lm
// Run:     sudo ./audio_play sine 440
//          sudo ./audio_play sweep
//          sudo ./audio_play wav file.wav
//          sudo ./audio_play off
// ============================================================================

#define _GNU_SOURCE

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <stdint.h>
#include <signal.h>
#include <math.h>
#include <time.h>

// hps2fpga bridge physical base (Agilex 5)
#define HPS2FPGA_BASE   0x40000000
#define MAP_SIZE         (256 * 1024)       // 256KB OCM

// Audio control block and ring buffer offsets within OCM
#define AUDIO_CTRL_OFF   0x32800
#define AUDIO_RING_OFF   0x33000

// Ring buffer parameters (must match RTL)
#define RING_SAMPLES     8192               // entries (power of 2)
#define RING_MASK        (RING_SAMPLES - 1)

// Audio parameters
#define SAMPLE_RATE      48000
#define CHUNK_SIZE       256                // samples per write batch
#define PREFILL          (RING_SAMPLES / 2) // initial silence buffer

// Control block layout (at AUDIO_CTRL_OFF, 16 bytes = 1 AXI beat)
// Word 0: [15:0] write_ptr, [16] audio_enable
// Words 1-3: reserved
typedef struct {
    volatile uint32_t ctrl;     // [15:0]=write_ptr, [16]=enable
    volatile uint32_t rsvd[3];
} audio_ctrl_t;

static volatile int running = 1;

static void sighandler(int sig)
{
    (void)sig;
    running = 0;
}

// ---------------------------------------------------------------
// Ring buffer write helpers
// ---------------------------------------------------------------

// Write a chunk of stereo samples to the ring buffer.
// Each entry is {right[15:0], left[15:0]} packed as uint32_t.
// Returns new write_ptr.
static uint16_t ring_write(volatile uint32_t *ring, volatile audio_ctrl_t *ctrl,
                           int16_t *samples, int nsamples, uint16_t write_ptr)
{
    for (int i = 0; i < nsamples; i++) {
        int16_t left  = samples[i * 2];
        int16_t right = samples[i * 2 + 1];
        ring[write_ptr] = ((uint32_t)(uint16_t)right << 16) | (uint16_t)left;
        write_ptr = (write_ptr + 1) & RING_MASK;
    }
    // Memory barrier before updating write_ptr
    __asm__ volatile("dmb oshst" ::: "memory");
    ctrl->ctrl = (1u << 16) | write_ptr;  // enable + write_ptr
    return write_ptr;
}

// Pre-fill ring buffer with silence, set write_ptr, enable
static uint16_t ring_prefill(volatile uint32_t *ring, volatile audio_ctrl_t *ctrl)
{
    for (int i = 0; i < PREFILL; i++)
        ring[i] = 0;
    __asm__ volatile("dmb oshst" ::: "memory");
    ctrl->ctrl = (1u << 16) | (uint16_t)PREFILL;
    return (uint16_t)PREFILL;
}

// ---------------------------------------------------------------
// Clock-based pacing
// ---------------------------------------------------------------
// Returns the number of samples that SHOULD have been written by now
// (including the prefill), based on wall-clock elapsed time.
// The FPGA consumes at a crystal-derived 48 kHz, and CLOCK_MONOTONIC
// tracks the same hardware time base, so these stay in sync.
static uint64_t target_samples(const struct timespec *start)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    // Convert both to absolute nanoseconds then subtract.
    // Avoids underflow when now.tv_nsec < start->tv_nsec across second boundaries.
    uint64_t now_ns   = (uint64_t)now.tv_sec   * 1000000000ULL + (uint64_t)now.tv_nsec;
    uint64_t start_ns = (uint64_t)start->tv_sec * 1000000000ULL + (uint64_t)start->tv_nsec;
    uint64_t elapsed_ns = now_ns - start_ns;
    return PREFILL + (elapsed_ns * SAMPLE_RATE) / 1000000000ULL;
}

// Wait until we're behind schedule (target > written), then return
// how many samples we should write (capped at CHUNK_SIZE).
// Returns 0 if !running (Ctrl+C).
static int pace_wait(uint64_t written, const struct timespec *start)
{
    while (running) {
        uint64_t target = target_samples(start);
        if (target > written) {
            int64_t behind = (int64_t)(target - written);
            return (behind > CHUNK_SIZE) ? CHUNK_SIZE : (int)behind;
        }
        usleep(500);  // ahead of schedule — yield, don't busy-wait
    }
    return 0;
}

// --- Sine wave generator ---
static void cmd_sine(volatile uint32_t *ring, volatile audio_ctrl_t *ctrl,
                     double freq)
{
    printf("Playing %.0f Hz sine wave (Ctrl+C to stop)\n", freq);

    uint16_t wp = ring_prefill(ring, ctrl);
    double phase = 0.0;
    double phase_inc = 2.0 * M_PI * freq / SAMPLE_RATE;
    int16_t buf[CHUNK_SIZE * 2];
    uint64_t written = PREFILL;

    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);

    while (running) {
        int to_write = pace_wait(written, &start);
        if (to_write <= 0) break;

        for (int i = 0; i < to_write; i++) {
            int16_t s = (int16_t)(sin(phase) * 24000.0);
            buf[i * 2]     = s;  // left
            buf[i * 2 + 1] = s;  // right
            phase += phase_inc;
            if (phase >= 2.0 * M_PI)
                phase -= 2.0 * M_PI;
        }
        wp = ring_write(ring, ctrl, buf, to_write, wp);
        written += to_write;
    }
}

// --- Frequency sweep generator ---
static void cmd_sweep(volatile uint32_t *ring, volatile audio_ctrl_t *ctrl)
{
    double freq_start = 200.0;
    double freq_end   = 4000.0;
    double duration   = 5.0;
    int total_samples = (int)(duration * SAMPLE_RATE);

    printf("Sweeping %.0f Hz -> %.0f Hz over %.0f seconds\n",
           freq_start, freq_end, duration);

    uint16_t wp = ring_prefill(ring, ctrl);
    double phase = 0.0;
    int sample_idx = 0;
    int16_t buf[CHUNK_SIZE * 2];
    uint64_t written = PREFILL;

    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);

    while (sample_idx < total_samples && running) {
        int to_write = pace_wait(written, &start);
        if (to_write <= 0) break;

        // Don't write past the end of the sweep
        int remaining = total_samples - sample_idx;
        if (to_write > remaining) to_write = remaining;

        for (int i = 0; i < to_write; i++) {
            double t = (double)sample_idx / total_samples;
            double freq = freq_start + (freq_end - freq_start) * t;
            double phase_inc = 2.0 * M_PI * freq / SAMPLE_RATE;
            int16_t s = (int16_t)(sin(phase) * 24000.0);
            buf[i * 2]     = s;
            buf[i * 2 + 1] = s;
            phase += phase_inc;
            if (phase >= 2.0 * M_PI)
                phase -= 2.0 * M_PI;
            sample_idx++;
        }
        wp = ring_write(ring, ctrl, buf, to_write, wp);
        written += to_write;
    }
    printf("Sweep complete\n");
}

// --- WAV file playback ---
static void cmd_wav(volatile uint32_t *ring, volatile audio_ctrl_t *ctrl,
                    const char *filename)
{
    FILE *f = fopen(filename, "rb");
    if (!f) {
        perror("fopen");
        return;
    }

    // Read WAV header (44 bytes for standard PCM)
    uint8_t hdr[44];
    if (fread(hdr, 1, 44, f) != 44) {
        fprintf(stderr, "Error: WAV header too short\n");
        fclose(f);
        return;
    }

    // Validate RIFF/WAVE
    if (memcmp(hdr, "RIFF", 4) != 0 || memcmp(hdr + 8, "WAVE", 4) != 0) {
        fprintf(stderr, "Error: not a WAV file\n");
        fclose(f);
        return;
    }

    uint16_t audio_fmt  = *(uint16_t *)(hdr + 20);
    uint16_t channels   = *(uint16_t *)(hdr + 22);
    uint32_t sample_rate = *(uint32_t *)(hdr + 24);
    uint16_t bits        = *(uint16_t *)(hdr + 34);
    uint32_t data_size   = *(uint32_t *)(hdr + 40);

    printf("WAV: %d Hz, %d-bit, %d ch, %u bytes data\n",
           sample_rate, bits, channels, data_size);

    if (audio_fmt != 1) {
        fprintf(stderr, "Error: not PCM format (fmt=%d)\n", audio_fmt);
        fclose(f);
        return;
    }
    if (bits != 16) {
        fprintf(stderr, "Error: only 16-bit supported (got %d)\n", bits);
        fclose(f);
        return;
    }
    if (sample_rate != SAMPLE_RATE) {
        fprintf(stderr, "Warning: WAV is %d Hz, our output is %d Hz (no resampling)\n",
                sample_rate, SAMPLE_RATE);
    }

    uint16_t wp = ring_prefill(ring, ctrl);
    int bytes_per_sample = channels * 2;  // 16-bit
    int16_t raw[CHUNK_SIZE * 2];          // max: stereo chunk
    int16_t buf[CHUNK_SIZE * 2];
    int samples_remaining = data_size / bytes_per_sample;
    uint64_t written = PREFILL;

    printf("Playing %s (%d samples, %.1f sec)\n", filename,
           samples_remaining, (double)samples_remaining / sample_rate);

    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);

    while (samples_remaining > 0 && running) {
        int to_write = pace_wait(written, &start);
        if (to_write <= 0) break;
        if (to_write > samples_remaining) to_write = samples_remaining;

        int bytes = to_write * bytes_per_sample;
        int got = fread(raw, 1, bytes, f);
        if (got <= 0) break;
        int actual = got / bytes_per_sample;

        // Convert to stereo if mono
        if (channels == 1) {
            for (int i = 0; i < actual; i++) {
                buf[i * 2]     = raw[i];
                buf[i * 2 + 1] = raw[i];
            }
        } else {
            memcpy(buf, raw, actual * 4);
        }

        wp = ring_write(ring, ctrl, buf, actual, wp);
        samples_remaining -= actual;
        written += actual;
    }

    printf("Playback complete\n");
    fclose(f);
}

// --- Disable audio ---
static void cmd_off(volatile audio_ctrl_t *ctrl)
{
    ctrl->ctrl = 0;  // enable=0, write_ptr=0
    __asm__ volatile("dmb oshst" ::: "memory");
    printf("Audio disabled\n");
}

static void usage(const char *prog)
{
    fprintf(stderr, "Usage: %s <command> [args]\n", prog);
    fprintf(stderr, "Commands:\n");
    fprintf(stderr, "  sine <freq>   - Play sine wave at <freq> Hz\n");
    fprintf(stderr, "  sweep         - Frequency sweep 200-4000 Hz over 5 sec\n");
    fprintf(stderr, "  wav <file>    - Play 16-bit PCM WAV file\n");
    fprintf(stderr, "  off           - Disable HPS audio\n");
}

int main(int argc, char *argv[])
{
    if (argc < 2) {
        usage(argv[0]);
        return 1;
    }

    // Open /dev/mem
    int fd = open("/dev/mem", O_RDWR | O_SYNC);
    if (fd < 0) {
        perror("open /dev/mem");
        return 1;
    }

    // Map entire OCM region (256KB at hps2fpga base)
    volatile uint8_t *base = mmap(NULL, MAP_SIZE, PROT_READ | PROT_WRITE,
                                  MAP_SHARED, fd, HPS2FPGA_BASE);
    if (base == MAP_FAILED) {
        perror("mmap");
        close(fd);
        return 1;
    }

    volatile audio_ctrl_t *ctrl = (volatile audio_ctrl_t *)(base + AUDIO_CTRL_OFF);
    volatile uint32_t *ring = (volatile uint32_t *)(base + AUDIO_RING_OFF);

    // Install signal handler for clean shutdown
    signal(SIGINT, sighandler);
    signal(SIGTERM, sighandler);

    if (strcmp(argv[1], "sine") == 0) {
        double freq = argc > 2 ? atof(argv[2]) : 440.0;
        if (freq < 20.0 || freq > 20000.0) {
            fprintf(stderr, "Frequency must be 20-20000 Hz\n");
        } else {
            cmd_sine(ring, ctrl, freq);
        }
    } else if (strcmp(argv[1], "sweep") == 0) {
        cmd_sweep(ring, ctrl);
    } else if (strcmp(argv[1], "wav") == 0) {
        if (argc < 3) {
            fprintf(stderr, "Usage: %s wav <file.wav>\n", argv[0]);
        } else {
            cmd_wav(ring, ctrl, argv[2]);
        }
    } else if (strcmp(argv[1], "off") == 0) {
        cmd_off(ctrl);
    } else {
        fprintf(stderr, "Unknown command: %s\n", argv[1]);
        usage(argv[0]);
    }

    // Disable audio on exit
    ctrl->ctrl = 0;
    __asm__ volatile("dmb oshst" ::: "memory");

    munmap((void *)base, MAP_SIZE);
    close(fd);
    return 0;
}
