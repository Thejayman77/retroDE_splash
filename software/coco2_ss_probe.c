// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
// ============================================================================
// coco2_ss_probe.c — CoCo2 screenshot-based SDRAM stability probe
// ============================================================================
// Repeatedly samples a set of (x, y) pixel coordinates via the CoCo2 bridge's
// screenshot port (0x080 write, 0x084 read) and reports whether the captured
// pixel values are stable across frames or drifting.
//
// Purpose: answer the binary question "is the SDRAM framebuffer content
// itself unstable on a static image, or is the corruption happening
// downstream of SDRAM (in the read-side line buffers / output stage)?"
//
// The CoCo2 write side and read side have already been confirmed clean via
// coco2_fb_diag's diagnostic counters:
//   - wr_lines steady at 192/frame, drops=0, blocked_max=0
//   - px_last/min/max locked at 512
//   - miss=0 (every active pixel found a matching read buffer)
//   - coll=0 (no read-while-refill hazards on the linebuf BRAMs)
//
// Despite all that, the display on a static BASIC prompt still shimmers.
// This tool targets the one major piece of the pipeline that NONE of those
// counters observe: the SDRAM framebuffer contents themselves.
//
// The screenshot port reads from SDRAM via port p2, which is a completely
// different path from the scanout read port p1, so this tool is a direct
// probe of "what is physically stored in the framebuffer."
//
// Build: aarch64-linux-gnu-gcc -O2 -static -o coco2_ss_probe software/coco2_ss_probe.c
// Run:   ./coco2_ss_probe                    (defaults: 5 samples, ~1s each)
//        ./coco2_ss_probe --samples 20 --x 320 --y 96
//        ./coco2_ss_probe --sweep              (walks a small grid of points)
// ============================================================================

#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <time.h>
#include <sys/mman.h>
#include <signal.h>

#define HPS2FPGA_BASE       0x40000000
#define BRIDGE_SPAN         0x200000

#define OFF_CORE_CTRL       0x010
#define OFF_FRAME_CNT       0x304
#define OFF_SS_COORD        0x080
#define OFF_SS_DATA         0x084

// CORE_CTRL bit 2 = frame_freeze (MUST be 0 for this probe — we want bank
// swaps to keep happening so each sample sees the currently-displayed bank)
#define CORE_CTRL_FRAME_FREEZE (1u << 2)

// ss_data layout: bits [23:0] = RGB888 pixel, bit [24] = ss_valid
#define SS_VALID_BIT        (1u << 24)

static volatile int g_running = 1;
static void on_sigint(int s) { (void)s; g_running = 0; }

// Write ss coord and poll until ss_valid rises. Returns the 24-bit RGB value,
// or 0xFFFFFFFF on timeout.
static uint32_t read_ss_pixel(volatile uint8_t *base, uint16_t x, uint8_t y)
{
    volatile uint32_t *coord = (volatile uint32_t *)(base + OFF_SS_COORD);
    volatile uint32_t *data  = (volatile uint32_t *)(base + OFF_SS_DATA);

    // Coord layout: {14'd0, y[7:0], x[9:0]}
    uint32_t coord_val = ((uint32_t)y << 10) | (x & 0x3FF);
    *coord = coord_val;
    __sync_synchronize();

    // Poll ss_valid with a 100us budget. The round-trip is typically a
    // handful of sdram_clk cycles (~tens of ns).
    for (int i = 0; i < 1000; i++) {
        uint32_t d = *data;
        if (d & SS_VALID_BIT)
            return d & 0x00FFFFFF;
        // no sleep — busy-poll
    }
    return 0xFFFFFFFF;
}

// Force a fresh sample at (x, y) by first writing a different coord, then
// the desired one. The screenshot FSM only re-triggers when (x, y, bank)
// changes, so back-to-back reads at the same coord return cached data.
static uint32_t read_ss_pixel_fresh(volatile uint8_t *base, uint16_t x, uint8_t y)
{
    // Scratch coord: toggle one bit so the FSM sees a "new" request.
    (void)read_ss_pixel(base, x ^ 1, y);
    return read_ss_pixel(base, x, y);
}

static uint32_t read_frame_cnt(volatile uint8_t *base)
{
    return *(volatile uint32_t *)(base + OFF_FRAME_CNT);
}

static void run_single_point(volatile uint8_t *base, uint16_t x, uint8_t y, int samples)
{
    printf("Sampling pixel (x=%u, y=%u) %d times...\n", x, y, samples);
    printf("  iter  frame       rgb      delta_from_first\n");
    printf("  ----  --------    ------   ----------------\n");

    uint32_t first = 0;
    int distinct = 0;
    uint32_t seen[16];
    int seen_cnt = 0;

    for (int i = 0; i < samples && g_running; i++) {
        uint32_t frame = read_frame_cnt(base);
        uint32_t rgb   = read_ss_pixel_fresh(base, x, y);

        if (rgb == 0xFFFFFFFF) {
            printf("  %4d  %8u    TIMEOUT\n", i, frame);
            fflush(stdout);
            continue;
        }

        if (i == 0) first = rgb;
        uint32_t delta = rgb ^ first;

        // Track distinct values (up to 16)
        int found = 0;
        for (int j = 0; j < seen_cnt; j++) {
            if (seen[j] == rgb) { found = 1; break; }
        }
        if (!found && seen_cnt < 16) {
            seen[seen_cnt++] = rgb;
            distinct++;
        }

        printf("  %4d  %8u    %06X    %06X %s\n",
               i, frame, rgb, delta, delta ? "<-- CHANGED" : "");
        fflush(stdout);

        // Small delay between iterations so we span multiple frames
        struct timespec ts = { .tv_sec = 0, .tv_nsec = 50000000L };  // 50 ms
        nanosleep(&ts, NULL);
    }

    printf("\n  distinct values seen: %d / %d samples\n", distinct, samples);
    if (distinct == 1) {
        printf("  → STABLE: SDRAM content at this pixel is rock-solid.\n");
    } else {
        printf("  → UNSTABLE: SDRAM content at this pixel drifts across frames.\n");
        printf("    observed values:\n");
        for (int j = 0; j < seen_cnt; j++) {
            printf("      %06X\n", seen[j]);
        }
    }
}

static void run_sweep(volatile uint8_t *base)
{
    // Sample a small grid across the framebuffer. FB is 640 wide × 192 tall
    // (ACTIVE_W=512 with 64-pixel LEFT_PAD borders). We pick points INSIDE
    // the active region.
    const uint16_t xs[] = { 80, 160, 240, 320, 400, 480, 560 };
    const uint8_t  ys[] = {  16,  48,  96, 144, 176 };
    const int      nx   = sizeof(xs) / sizeof(xs[0]);
    const int      ny   = sizeof(ys) / sizeof(ys[0]);
    const int      samples = 8;

    printf("Sweep mode: %d points × %d samples each, checking for stability.\n\n", nx * ny, samples);
    printf("  x    y    sample0   changes  distinct   verdict\n");
    printf("  ---  ---  -------   -------  --------   -------\n");

    int total_unstable = 0;

    for (int iy = 0; iy < ny && g_running; iy++) {
        for (int ix = 0; ix < nx && g_running; ix++) {
            uint16_t x = xs[ix];
            uint8_t  y = ys[iy];

            uint32_t first = read_ss_pixel_fresh(base, x, y);
            if (first == 0xFFFFFFFF) {
                printf("  %3u  %3u  TIMEOUT\n", x, y);
                continue;
            }

            int changes = 0;
            uint32_t seen[8];
            int seen_cnt = 1;
            seen[0] = first;

            for (int s = 1; s < samples; s++) {
                struct timespec ts = { .tv_sec = 0, .tv_nsec = 25000000L };  // 25 ms
                nanosleep(&ts, NULL);
                uint32_t rgb = read_ss_pixel_fresh(base, x, y);
                if (rgb == 0xFFFFFFFF) continue;
                if (rgb != first) changes++;

                int found = 0;
                for (int j = 0; j < seen_cnt; j++)
                    if (seen[j] == rgb) { found = 1; break; }
                if (!found && seen_cnt < 8) seen[seen_cnt++] = rgb;
            }

            const char *verdict = (changes == 0) ? "STABLE" : "UNSTABLE";
            if (changes > 0) total_unstable++;

            printf("  %3u  %3u  %06X     %3d     %4d      %s\n",
                   x, y, first, changes, seen_cnt, verdict);
            fflush(stdout);
        }
    }

    printf("\n  summary: %d / %d points unstable\n", total_unstable, nx * ny);
    if (total_unstable == 0) {
        printf("  → SDRAM framebuffer content is STABLE everywhere sampled.\n");
        printf("    The flicker is NOT from SDRAM corruption — it's downstream\n");
        printf("    (read-side linebuf BRAMs, output stage, or HDMI encoding).\n");
    } else {
        printf("  → SDRAM framebuffer content DRIFTS at %d points.\n", total_unstable);
        printf("    The flicker is from upstream of SDRAM (core output, staging BRAM,\n");
        printf("    or p0 drain) — the data IS actually being written wrong.\n");
    }
}

int main(int argc, char **argv)
{
    int samples = 20;
    uint16_t x = 320;  // middle of framebuffer horizontally
    uint8_t  y = 96;   // middle vertically
    int do_sweep = 0;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--samples") && i + 1 < argc)
            samples = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--x") && i + 1 < argc)
            x = (uint16_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--y") && i + 1 < argc)
            y = (uint8_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--sweep"))
            do_sweep = 1;
        else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            printf("usage: %s [--x X] [--y Y] [--samples N] [--sweep]\n", argv[0]);
            printf("  --x X         pixel column to sample (default 320)\n");
            printf("  --y Y         pixel row to sample (default 96)\n");
            printf("  --samples N   number of samples (default 20)\n");
            printf("  --sweep       sample a grid of points instead of one\n");
            return 0;
        }
    }

    signal(SIGINT, on_sigint);

    int fd = open("/dev/mem", O_RDWR | O_SYNC);
    if (fd < 0) { perror("open /dev/mem"); return 1; }

    void *map = mmap(NULL, BRIDGE_SPAN, PROT_READ | PROT_WRITE, MAP_SHARED,
                     fd, HPS2FPGA_BASE);
    if (map == MAP_FAILED) { perror("mmap"); close(fd); return 1; }

    volatile uint8_t *base = (volatile uint8_t *)map;

    // Sanity check: make sure frame_freeze is NOT set. If it is, we'd be
    // reading the same frozen frame over and over, which defeats the probe.
    volatile uint32_t *core_ctrl = (volatile uint32_t *)(base + OFF_CORE_CTRL);
    uint32_t ctrl = *core_ctrl;
    if (ctrl & CORE_CTRL_FRAME_FREEZE) {
        printf("WARNING: frame_freeze is active (CORE_CTRL=0x%08X).\n", ctrl);
        printf("         This probe requires frame_freeze=0 to observe real frame-to-frame stability.\n");
        printf("         Clearing it now.\n");
        *core_ctrl = ctrl & ~CORE_CTRL_FRAME_FREEZE;
        __sync_synchronize();
    }

    printf("coco2_ss_probe: press Ctrl-C to stop.\n\n");

    if (do_sweep)
        run_sweep(base);
    else
        run_single_point(base, x, y, samples);

    munmap(map, BRIDGE_SPAN);
    close(fd);
    return 0;
}
