// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
// ============================================================================
// fb_test — HPS Framebuffer Test for RetroDE Phase 3
// ============================================================================
// Writes test patterns to OCM via hps2fpga bridge.
// Framebuffer: 320x240 @ RGB565, base at hps2fpga bridge offset 0x0.
//
// Compile on HPS:  gcc -O2 -o fb_test fb_test.c
// Run:             sudo ./fb_test <pattern>
//
// Patterns: red, green, blue, white, black, gradient, bars, checker
// ============================================================================

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <stdint.h>

// hps2fpga bridge physical base address (Agilex 5)
// Per Intel Agilex 5 memory map: hps2fpga starts at 0x40000000
// Verify with: cat /proc/iomem | grep hps2fpga
#define HPS2FPGA_BASE  0x40000000
#define OCM_OFFSET     0x0          // OCM s1 at offset 0 from bridge
#define FB_BASE        (HPS2FPGA_BASE + OCM_OFFSET)

#define FB_WIDTH       320
#define FB_HEIGHT      240
#define FB_SIZE        (FB_WIDTH * FB_HEIGHT * 2)  // 153,600 bytes
#define MAP_SIZE       (256 * 1024)                // 256KB OCM

// RGB888 to RGB565 macro
#define RGB565(r, g, b) ((uint16_t)( \
    (((r) >> 3) << 11) | \
    (((g) >> 2) << 5)  | \
    (((b) >> 3))       \
))

static void fill_solid(volatile uint16_t *fb, uint16_t color)
{
    for (int i = 0; i < FB_WIDTH * FB_HEIGHT; i++)
        fb[i] = color;
}

static void fill_gradient(volatile uint16_t *fb)
{
    for (int y = 0; y < FB_HEIGHT; y++) {
        for (int x = 0; x < FB_WIDTH; x++) {
            uint8_t r = (x * 255) / (FB_WIDTH - 1);
            uint8_t g = (y * 255) / (FB_HEIGHT - 1);
            uint8_t b = 128;
            fb[y * FB_WIDTH + x] = RGB565(r, g, b);
        }
    }
}

static void fill_bars(volatile uint16_t *fb)
{
    // 8 vertical color bars (similar to SMPTE but simpler)
    static const uint16_t colors[8] = {
        RGB565(255, 255, 255),  // white
        RGB565(255, 255, 0),    // yellow
        RGB565(0, 255, 255),    // cyan
        RGB565(0, 255, 0),      // green
        RGB565(255, 0, 255),    // magenta
        RGB565(255, 0, 0),      // red
        RGB565(0, 0, 255),      // blue
        RGB565(0, 0, 0),        // black
    };

    int bar_width = FB_WIDTH / 8;

    for (int y = 0; y < FB_HEIGHT; y++) {
        for (int x = 0; x < FB_WIDTH; x++) {
            int bar = x / bar_width;
            if (bar > 7) bar = 7;
            fb[y * FB_WIDTH + x] = colors[bar];
        }
    }
}

static void fill_checker(volatile uint16_t *fb)
{
    // 8x8 pixel checkerboard
    for (int y = 0; y < FB_HEIGHT; y++) {
        for (int x = 0; x < FB_WIDTH; x++) {
            int check = ((x >> 3) ^ (y >> 3)) & 1;
            fb[y * FB_WIDTH + x] = check ? RGB565(255, 255, 255) : RGB565(0, 0, 0);
        }
    }
}

int main(int argc, char *argv[])
{
    if (argc < 2) {
        printf("Usage: %s <pattern>\n", argv[0]);
        printf("Patterns: red, green, blue, white, black, gradient, bars, checker\n");
        printf("\nhps2fpga base: 0x%08X\n", HPS2FPGA_BASE);
        printf("Framebuffer:   %dx%d RGB565 (%d bytes)\n",
               FB_WIDTH, FB_HEIGHT, FB_SIZE);
        return 1;
    }

    int fd = open("/dev/mem", O_RDWR | O_SYNC);
    if (fd < 0) {
        perror("open /dev/mem (try sudo)");
        return 1;
    }

    void *map = mmap(NULL, MAP_SIZE, PROT_READ | PROT_WRITE,
                     MAP_SHARED, fd, FB_BASE);
    if (map == MAP_FAILED) {
        perror("mmap");
        close(fd);
        return 1;
    }

    volatile uint16_t *fb = (volatile uint16_t *)map;

    const char *pat = argv[1];

    if (strcmp(pat, "red") == 0)
        fill_solid(fb, RGB565(255, 0, 0));
    else if (strcmp(pat, "green") == 0)
        fill_solid(fb, RGB565(0, 255, 0));
    else if (strcmp(pat, "blue") == 0)
        fill_solid(fb, RGB565(0, 0, 255));
    else if (strcmp(pat, "white") == 0)
        fill_solid(fb, RGB565(255, 255, 255));
    else if (strcmp(pat, "black") == 0)
        fill_solid(fb, RGB565(0, 0, 0));
    else if (strcmp(pat, "gradient") == 0)
        fill_gradient(fb);
    else if (strcmp(pat, "bars") == 0)
        fill_bars(fb);
    else if (strcmp(pat, "checker") == 0)
        fill_checker(fb);
    else {
        printf("Unknown pattern: %s\n", pat);
        munmap(map, MAP_SIZE);
        close(fd);
        return 1;
    }

    printf("Wrote '%s' pattern to framebuffer at 0x%08X\n", pat, FB_BASE);
    printf("Set SW[0]=1 to display framebuffer on HDMI\n");

    munmap(map, MAP_SIZE);
    close(fd);
    return 0;
}
