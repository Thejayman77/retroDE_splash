// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
// splash_test.c — quick smoke test for the splash core RBF
// Writes OSD registers via mmap to verify the full pipeline.
// Build: aarch64-linux-gnu-gcc -O2 -static -o splash_test splash_test.c
// Usage: sudo ./splash_test

#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#define HPS2FPGA_BASE  0x40000000
#define MAP_SIZE       0x200000

#define CORE_ID_OFF    0x000
#define ABI_VER_OFF    0x004
#define CORE_STATUS_OFF 0x008
#define OSD_CTRL_OFF   0x100
#define OSD_CFG0_OFF   0x110
#define OSD_CFG1_OFF   0x114
#define OSD_TILE_OFF   0x1000
#define BG_COLOR_OFF   0x020

static volatile uint32_t *reg32(void *base, uint32_t off) {
    return (volatile uint32_t *)((uint8_t *)base + off);
}

static void tile_putchar(void *base, int row, int col, uint8_t ch,
                          uint8_t fg, uint8_t bg)
{
    int cell_idx = row * 64 + col;
    int word_off = (cell_idx / 2) * 4;
    uint16_t cell = ((uint16_t)(((bg & 7) << 4) | (fg & 0xF)) << 8) | ch;

    volatile uint32_t *word = reg32(base, OSD_TILE_OFF + word_off);
    uint32_t val = *word;
    if (cell_idx & 1)
        val = (val & 0x0000FFFF) | ((uint32_t)cell << 16);
    else
        val = (val & 0xFFFF0000) | cell;
    *word = val;
}

static void tile_puts(void *base, int row, int col, const char *str,
                       uint8_t fg, uint8_t bg)
{
    while (*str) {
        tile_putchar(base, row, col++, *str++, fg, bg);
    }
}

static void tile_clear(void *base, uint8_t fg, uint8_t bg)
{
    uint16_t cell = ((uint16_t)(((bg & 7) << 4) | (fg & 0xF)) << 8) | ' ';
    uint32_t pair = ((uint32_t)cell << 16) | cell;
    for (int i = 0; i < 1024; i++)
        *reg32(base, OSD_TILE_OFF + i * 4) = pair;
}

int main(void)
{
    int fd = open("/dev/mem", O_RDWR | O_SYNC);
    if (fd < 0) { perror("open /dev/mem"); return 1; }

    void *base = mmap(NULL, MAP_SIZE, PROT_READ | PROT_WRITE,
                       MAP_SHARED, fd, HPS2FPGA_BASE);
    if (base == MAP_FAILED) { perror("mmap"); close(fd); return 1; }

    // Read identity
    uint32_t core_id = *reg32(base, CORE_ID_OFF);
    uint32_t abi_ver = *reg32(base, ABI_VER_OFF);
    uint32_t status  = *reg32(base, CORE_STATUS_OFF);
    printf("CORE_ID:     0x%08X (%c%c%c%c)\n", core_id,
           (core_id >> 24) & 0xFF, (core_id >> 16) & 0xFF,
           (core_id >> 8) & 0xFF, core_id & 0xFF);
    printf("ABI_VERSION: 0x%08X\n", abi_ver);
    printf("CORE_STATUS: 0x%08X\n", status);

    // Configure OSD for 1080p, scale=3 (enc=1)
    // cols=40, rows=16, scale_enc=1 in bits[7:6], x_chars and y_chars for centering
    int scale = 3;
    int cell = 8 * scale;  // 24
    int cols = 40, rows = 16;
    int x_chars = (1920 - cols * cell) / (2 * cell);  // 23
    int y_chars = (1080 - rows * cell) / (2 * cell);  // 14

    uint32_t cfg0 = ((uint32_t)(y_chars & 0xFF) << 24) |
                    ((uint32_t)(x_chars & 0xFF) << 16) |
                    ((uint32_t)(rows & 0x1F) << 8) |
                    ((uint32_t)((scale - 2) & 0x3) << 6) |
                    (cols & 0x3F);

    // normal=white-on-blue(0x1F), highlight=white-on-cyan(0x3F)
    // first_row=3, last_row=3
    uint32_t cfg1 = (0x1Fu << 24) | (0x3Fu << 16) | (3u << 8) | 3u;

    printf("Writing OSD_CFG0=0x%08X OSD_CFG1=0x%08X\n", cfg0, cfg1);
    *reg32(base, OSD_CFG0_OFF) = cfg0;
    *reg32(base, OSD_CFG1_OFF) = cfg1;

    // Clear tile RAM (white on blue)
    printf("Clearing tile RAM...\n");
    tile_clear(base, 15, 1);

    // Draw a title
    tile_puts(base, 1, 10, "RetroDE Splash Test", 14, 1);
    tile_puts(base, 3, 4, "If you can read this,", 15, 1);
    tile_puts(base, 4, 4, "the pipeline works!", 10, 1);

    // Enable OSD: enable(bit0) + input_lock(bit4) + force_open(bit2)
    printf("Enabling OSD (force_open)...\n");
    *reg32(base, OSD_CTRL_OFF) = 0x15;

    printf("Done. You should see the OSD on screen.\n");
    printf("Press Enter to exit and close OSD...\n");
    getchar();

    // Disable OSD
    *reg32(base, OSD_CTRL_OFF) = 0x00;

    munmap(base, MAP_SIZE);
    close(fd);
    return 0;
}
