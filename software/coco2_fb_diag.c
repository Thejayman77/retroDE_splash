// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
// ============================================================================
// coco2_fb_diag.c — CoCo2 Framebuffer Write-Side Diagnostics
// ============================================================================
// Reads the per-frame write-path diagnostics exposed by coco2_fb_reader.sv
// via the bridge at 0x324 / 0x328, and prints them in a live loop so you
// can watch them change (or fail to change) while the CoCo2 runs.
//
// Build: aarch64-linux-gnu-gcc -O2 -static -o coco2_fb_diag software/coco2_fb_diag.c
// Run (on HPS, with coco2 fabric loaded):  ./coco2_fb_diag
//
// Register layout (from coco2_fb_reader.sv:340-342, latched at vsync):
//   0x324 diag_fb_wr0: {2'b0, px_seen_max[9:0], px_seen_min[9:0], px_seen_last[9:0]}
//   0x328 diag_fb_wr1: {6'b0, px_blocked_max[9:0], line_drops[7:0], wr_lines[7:0]}
//
// Also reads:
//   0x304 diag_frame_cnt_local — bridge-domain vsync counter (sanity check that
//         the core is actually producing frames)
//   0x088/0x08C dbg_ntsc_0/1 — NTSC pipeline internal state
//
// Expected values on a static BASIC prompt (no motion, nothing should change):
//   wr_lines     : ~192 per frame (constant)
//   line_drops   : 0
//   blocked_max  : 0
//   px_seen_min  == px_seen_max == px_seen_last (all equal, and constant)
//
// ANY variance frame-to-frame on a static screen = flicker source located.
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

#define HPS2FPGA_BASE   0x40000000
#define BRIDGE_SPAN     0x200000

#define OFF_FRAME_CNT   0x304
#define OFF_NTSC_0      0x088
#define OFF_NTSC_1      0x08C
#define OFF_FB_WR0      0x324
#define OFF_FB_WR1      0x328

static volatile int g_running = 1;
static void on_sigint(int s) { (void)s; g_running = 0; }

static void decode_wr0(uint32_t v, uint16_t *last, uint16_t *min, uint16_t *max)
{
    *last = (v >>  0) & 0x3FF;
    *min  = (v >> 10) & 0x3FF;
    *max  = (v >> 20) & 0x3FF;
}

static void decode_wr1(uint32_t v, uint8_t *wr_lines, uint8_t *drops,
                        uint16_t *blocked_max, uint8_t *coll_cnt)
{
    *wr_lines     = (v >>  0) & 0xFF;
    *drops        = (v >>  8) & 0xFF;
    *blocked_max  = (v >> 16) & 0x3FF;
    // PROBE: top 6 bits carry the per-frame read-while-refill collision
    // counter (saturates at 63). 0 = no collision, nonzero = pixel_clk
    // scanout was reading from a linebuf the sdram_clk DMA was refilling.
    *coll_cnt     = (v >> 26) & 0x3F;
}

int main(int argc, char **argv)
{
    int loop_ms = 250;               // default: poll 4x/sec
    int total_s = 0;                  // 0 = forever
    int show_raw = 0;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--interval") && i + 1 < argc)
            loop_ms = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--duration") && i + 1 < argc)
            total_s = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--raw"))
            show_raw = 1;
        else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            printf("usage: %s [--interval ms] [--duration sec] [--raw]\n", argv[0]);
            printf("  --interval ms    poll interval (default 250)\n");
            printf("  --duration sec   stop after N seconds (0 = forever, default)\n");
            printf("  --raw            print raw 32-bit register hex alongside decoded fields\n");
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

    printf("coco2_fb_diag: polling every %d ms", loop_ms);
    if (total_s) printf(" for %d seconds", total_s);
    printf("\n");
    printf("press Ctrl-C to stop.\n\n");
    printf("  frame  wr_lines  drops  blocked_max  coll  px_last  px_min  px_max  | ntsc0     ntsc1\n");
    printf("  -----  --------  -----  -----------  ----  -------  ------  ------  | --------- ---------\n");

    uint32_t prev_frame = 0xFFFFFFFF;
    int samples = 0;
    struct timespec ts = { .tv_sec = loop_ms / 1000,
                           .tv_nsec = (loop_ms % 1000) * 1000000L };

    time_t t_start = time(NULL);

    while (g_running) {
        uint32_t frame   = *(volatile uint32_t *)(base + OFF_FRAME_CNT);
        uint32_t wr0     = *(volatile uint32_t *)(base + OFF_FB_WR0);
        uint32_t wr1     = *(volatile uint32_t *)(base + OFF_FB_WR1);
        uint32_t ntsc0   = *(volatile uint32_t *)(base + OFF_NTSC_0);
        uint32_t ntsc1   = *(volatile uint32_t *)(base + OFF_NTSC_1);

        uint16_t px_last, px_min, px_max, blocked_max;
        uint8_t  wr_lines, drops, coll_cnt;
        decode_wr0(wr0, &px_last, &px_min, &px_max);
        decode_wr1(wr1, &wr_lines, &drops, &blocked_max, &coll_cnt);

        if (frame != prev_frame) {
            printf("  %5u  %8u  %5u  %11u  %4u  %7u  %6u  %6u  | %08X  %08X",
                   frame, wr_lines, drops, blocked_max, coll_cnt,
                   px_last, px_min, px_max, ntsc0, ntsc1);
            if (show_raw)
                printf("   wr0=%08X wr1=%08X", wr0, wr1);
            printf("\n");
            fflush(stdout);
            prev_frame = frame;
            samples++;
        }

        if (total_s && (time(NULL) - t_start) >= total_s)
            break;

        nanosleep(&ts, NULL);
    }

    printf("\ncoco2_fb_diag: stopped after %d frame samples\n", samples);
    munmap(map, BRIDGE_SPAN);
    close(fd);
    return 0;
}
