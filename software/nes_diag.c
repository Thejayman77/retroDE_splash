// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
// nes_diag.c — Read NES diagnostic registers via ABI v1.0
//
// Reads identity (0x000), video/HDMI status (0x060-0x064), OSD (0x100),
// and diagnostics block (0x300+) from nes_hps_bridge at hps2fpga.
//
// Usage: sudo ./nes_diag [--loop]
//   --loop: continuously read and display (1 Hz refresh)
//
// Build: aarch64-linux-gnu-gcc -O2 -static -o nes_diag software/nes_diag.c

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <stdint.h>
#include <signal.h>
#include <stdbool.h>

#define HPS2FPGA_BASE   0x40000000UL
#define DIAG_OFFSET     0x300       // ABI v1.0: diagnostics block
#define IDENTITY_OFFSET 0x000       // ABI v1.0: identity block
#define CORE_STATUS_OFF 0x008       // ABI v1.0: CORE_STATUS
#define VIDEO_STATUS_OFF 0x060      // ABI v1.0: video status
#define HDMI_DIAG_OFF   0x064       // ABI v1.0: HDMI diagnostics
#define MAP_SIZE        0x1000      // 4KB is plenty

static bool loop_screen_active;

static void restore_terminal(void)
{
    if (!loop_screen_active)
        return;

    // Restore cursor and leave alternate screen buffer.
    printf("\033[?25h\033[?1049l");
    fflush(stdout);
    loop_screen_active = false;
}

static void handle_signal(int sig)
{
    restore_terminal();
    _exit(128 + sig);
}

static void decode_and_print(void *map)
{
    // ABI v1.0 identity
    volatile uint32_t *id_base = (volatile uint32_t *)((char *)map + IDENTITY_OFFSET);
    uint32_t core_id   = id_base[0];
    uint32_t abi_ver   = id_base[1];
    uint32_t core_st   = id_base[2];
    uint32_t core_caps = id_base[3];

    printf("=== RetroDE Diagnostics — ABI v1.0 ===\n");
    printf("CORE_ID:     0x%08X (%.4s)\n", core_id, (char *)&core_id);
    printf("ABI_VERSION: 0x%04X\n", abi_ver & 0xFFFF);
    printf("CORE_STATUS: 0x%08X  ready=%d paused=%d rom=%d osd=%d\n",
           core_st, core_st & 1, (core_st >> 1) & 1, (core_st >> 2) & 1, (core_st >> 3) & 1);
    printf("CORE_CAPS:   0x%08X  save=%d ss=%d 2p=%d slots=%d osd=%dx%d\n",
           core_caps, core_caps & 1, (core_caps >> 1) & 1, (core_caps >> 2) & 1,
           (core_caps >> 4) & 0xF, (core_caps >> 8) & 0xFF, (core_caps >> 16) & 0x1F);
    printf("\n");

    // Video status (0x060)
    volatile uint32_t *vid = (volatile uint32_t *)((char *)map + VIDEO_STATUS_OFF);
    volatile uint32_t *hdmi = (volatile uint32_t *)((char *)map + HDMI_DIAG_OFF);
    uint32_t vs = *vid;
    uint32_t hd = *hdmi;

    printf("--- Video/HDMI Status ---\n");
    printf("  hdmi_ready:        %s\n", (vs & 1) ? "YES" : "no");
    printf("  pixel_pll_locked:  %s\n", (vs >> 1) & 1 ? "YES" : "no");
    printf("  video_recover_busy: %s\n", (vs >> 2) & 1 ? "BUSY" : "idle");
    printf("  hdmi_int_level:    %s\n", (hd & 1) ? "HIGH (idle)" : "LOW (active!)");
    printf("  hdmi_int_ever_low: %s\n", (hd >> 1) & 1 ? "YES" : "no");
    int hdmi_int_falls = (hd >> 8) & 0xFF;
    printf("  hdmi_int_falls:    %d%s\n", hdmi_int_falls,
           hdmi_int_falls == 255 ? " (saturated)" : "");
    printf("\n");

    // Diagnostics block (0x300+)
    volatile uint32_t *diag = (volatile uint32_t *)((char *)map + DIAG_OFFSET);
    uint32_t total_stall = diag[0];
    uint32_t cpu_wr_stall = diag[3];
    uint32_t cpu_deadline = diag[4];
    uint32_t ppu_stall    = diag[5];
    uint32_t cpu_late_info = diag[6];
    uint32_t ppu_deadline  = diag[7];
    uint32_t ppu_late_info = diag[8];

    uint16_t total_stall16 = (uint16_t)(total_stall & 0xFFFF);
    double frame_cycles = 1429472.0;
    double speed_pct = (total_stall16 == 0) ? 100.0
                     : 100.0 * frame_cycles / (frame_cycles + total_stall16);

    printf("--- TDM SDRAM Performance (per frame, @ 0x300) ---\n");
    printf("  Total stall/frame:    %u cycles (%.2f ms) -> %.1f%% speed\n",
           total_stall16, total_stall16 / 85909.0, speed_pct);
    printf("\n");

    uint16_t cpu_dl  = (uint16_t)(cpu_deadline & 0xFFFF);
    uint16_t cpu_lw  = (uint16_t)(cpu_late_info & 0xFFFF);
    uint16_t ppu_dl  = (uint16_t)(ppu_deadline & 0xFFFF);
    uint16_t ppu_lw  = (uint16_t)(ppu_late_info & 0xFFFF);

    printf("--- TDM Stall Breakdown (per frame) ---\n");
    printf("  CPU deadline stalls:  %u cycles\n", cpu_dl);
    printf("  CPU late warnings:    %u events (ack at div_cpu >= 11)\n", cpu_lw);
    printf("  PPU deadline stalls:  %u cycles\n", ppu_dl);
    printf("  PPU late warnings:    %u events (ack at div_ppu >= 3)\n", ppu_lw);
    printf("\n");

    // OSD registers (0x100-0x114)
    volatile uint32_t *osd_base = (volatile uint32_t *)((char *)map + 0x100);
    uint32_t osd_ctrl    = osd_base[0];
    uint32_t osd_status  = osd_base[1];
    uint32_t osd_trigger = osd_base[2];
    uint32_t osd_cfg0    = osd_base[4];
    uint32_t osd_cfg1    = osd_base[5];

    printf("--- OSD Registers ---\n");
    printf("  OSD_CTRL    (0x100): 0x%08X  enable=%d force_open=%d force_close=%d input_lock=%d save_pause=%d\n",
           osd_ctrl, osd_ctrl & 1, (osd_ctrl >> 2) & 1, (osd_ctrl >> 3) & 1,
           (osd_ctrl >> 4) & 1, (osd_ctrl >> 5) & 1);
    printf("  OSD_STATUS  (0x104): 0x%08X  active=%d cursor_row=%u\n",
           osd_status, osd_status & 1, (osd_status >> 8) & 0x1F);
    printf("  OSD_TRIGGER (0x108): 0x%08X  pending=%d action_row=%u\n",
           osd_trigger, (osd_trigger >> 4) & 1, (osd_trigger >> 8) & 0x1F);
    printf("  OSD_CFG0    (0x110): 0x%08X  cols=%u rows=%u origin=(%u,%u)\n",
           osd_cfg0, osd_cfg0 & 0x3F, (osd_cfg0 >> 8) & 0x1F,
           (osd_cfg0 >> 16) & 0xFF, (osd_cfg0 >> 24) & 0xFF);
    printf("  OSD_CFG1    (0x114): 0x%08X  first_row=%u last_row=%u hi_attr=0x%02X norm_attr=0x%02X\n",
           osd_cfg1, osd_cfg1 & 0x1F, (osd_cfg1 >> 8) & 0x1F,
           (osd_cfg1 >> 16) & 0xFF, (osd_cfg1 >> 24) & 0xFF);
    printf("\n");

    // Diagnostic verdicts
    printf("VERDICT:\n");
    if (!(core_st & 1))
        printf("  - NES core not ready\n");

    if (total_stall16 == 0) {
        printf("  >>> ZERO stalls — perfect TDM scheduling\n");
    } else {
        if (cpu_dl > 0)
            printf("  - CPU deadline stall: %u cy — data not ready at cpu_ce\n", cpu_dl);
        if (ppu_dl > 0)
            printf("  - PPU deadline stall: %u cy — data not ready at ppu_ce\n", ppu_dl);
        if (cpu_lw > 100)
            printf("  - CPU late warnings FREQUENT (%u) — tight timing margin\n", cpu_lw);
        if (ppu_lw > 100)
            printf("  - PPU late warnings FREQUENT (%u) — tight timing margin\n", ppu_lw);

        int32_t write_stall = (int32_t)total_stall16 - cpu_dl - ppu_dl;
        if (write_stall > 0)
            printf("  - Write stalls (inferred): %d cy\n", write_stall);
        else if (write_stall < 0)
            printf("  - Stall overlap: %d cy (CPU+PPU deadline coincidence)\n", -write_stall);

        printf("  Speed: %.1f%%\n", speed_pct);
    }
}

int main(int argc, char *argv[])
{
    int loop = 0;
    if (argc > 1 && strcmp(argv[1], "--loop") == 0)
        loop = 1;

    if (loop && isatty(STDOUT_FILENO)) {
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = handle_signal;
        sigaction(SIGINT, &sa, NULL);
        sigaction(SIGTERM, &sa, NULL);

        atexit(restore_terminal);
        // Use the alternate screen buffer so updates don't touch scrollback.
        printf("\033[?1049h\033[H\033[2J\033[?25l");
        fflush(stdout);
        loop_screen_active = true;
    }

    int fd = open("/dev/mem", O_RDONLY | O_SYNC);
    if (fd < 0) {
        perror("open /dev/mem (need sudo)");
        return 1;
    }

    void *map = mmap(NULL, MAP_SIZE, PROT_READ, MAP_SHARED, fd,
                     HPS2FPGA_BASE);
    if (map == MAP_FAILED) {
        perror("mmap");
        close(fd);
        return 1;
    }

    do {
        if (loop)
            printf("\033[H");
        decode_and_print(map);
        if (loop) {
            printf("\033[J");
            fflush(stdout);
            sleep(1);
        }
    } while (loop);

    munmap(map, MAP_SIZE);
    close(fd);
    return 0;
}
