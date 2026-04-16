// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
// osd_test.c — Quick OSD diagnostic tool for RetroDE bridge-based OSD
//
// Tests the OSD render path by toggling force_open in OSD_CTRL, bypassing
// combo detection entirely. Also reads back joypad register to verify buttons.
//
// Usage: sudo ./osd_test <command>
//   open        — set force_open (OSD should appear on screen)
//   close       — clear force_open (OSD should disappear)
//   status      — read OSD_STATUS and OSD_CTRL
//   joy         — poll joypad register at 10 Hz (press Start+Select to verify)
//   recover     — trigger video recovery (re-init pixel pipeline + ADV7513)
//   hdmi-status — read HDMI INT diagnostic fields from bridge status
//   hdmi-clear  — clear FPGA-side HDMI INT counters (RMW on control reg bit 6)
//
// Build: aarch64-linux-gnu-gcc -O2 -static -o osd_test software/osd_test.c

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <stdint.h>

#define HPS2FPGA_BASE   0x40000000UL
#define MAP_SIZE        0x2000

#define OSD_CTRL_OFF    0x100
#define OSD_STATUS_OFF  0x104
#define OSD_TRIGGER_OFF 0x108
#define OSD_CFG0_OFF    0x110
#define OSD_CFG1_OFF    0x114
#define JOY0_OFF        0x48
#define JOY1_OFF        0x4C
#define CONTROL_OFF     0x18
#define STATUS_OFF      0x20

static void print_hdmi_status(uint32_t s)
{
    int int_level = (s >> 7) & 1;
    int int_ever  = (s >> 8) & 1;
    int int_falls = (s >> 9) & 0xFF;

    printf("  hdmi_int_level:    %s\n", int_level ? "HIGH (idle)" : "LOW (active!)");
    printf("  hdmi_int_ever_low: %s\n", int_ever ? "YES" : "no");
    printf("  hdmi_int_falls:    %d%s\n", int_falls,
           int_falls == 255 ? " (saturated)" : "");
}

static void print_status(void *map)
{
    uint32_t ctrl   = *(volatile uint32_t *)((uint8_t *)map + OSD_CTRL_OFF);
    uint32_t status = *(volatile uint32_t *)((uint8_t *)map + OSD_STATUS_OFF);
    uint32_t trig   = *(volatile uint32_t *)((uint8_t *)map + OSD_TRIGGER_OFF);
    uint32_t cfg0   = *(volatile uint32_t *)((uint8_t *)map + OSD_CFG0_OFF);
    uint32_t cfg1   = *(volatile uint32_t *)((uint8_t *)map + OSD_CFG1_OFF);

    printf("--- OSD Registers ---\n");
    printf("  OSD_CTRL    (0x100): 0x%08X  enable=%d force_open=%d force_close=%d input_lock=%d save_pause=%d\n",
           ctrl, ctrl & 1, (ctrl >> 2) & 1, (ctrl >> 3) & 1, (ctrl >> 4) & 1, (ctrl >> 5) & 1);
    printf("  OSD_STATUS  (0x104): 0x%08X  active=%d action_pending=%d cursor_row=%u corepaused=%d save_dirty=%d\n",
           status, status & 1, (status >> 2) & 1,
           (status >> 8) & 0x1F, (status >> 13) & 1, (status >> 14) & 1);
    printf("  OSD_TRIGGER (0x108): 0x%08X  pending=%d action_row=%u\n",
           trig, (trig >> 4) & 1, (trig >> 8) & 0x1F);
    printf("  OSD_CFG0    (0x110): 0x%08X  cols=%u rows=%u origin=(%u,%u)\n",
           cfg0, cfg0 & 0x3F, (cfg0 >> 8) & 0x1F, (cfg0 >> 16) & 0xFF, (cfg0 >> 24) & 0xFF);
    printf("  OSD_CFG1    (0x114): 0x%08X  first=%u last=%u hi_attr=0x%02X norm_attr=0x%02X\n",
           cfg1, cfg1 & 0x1F, (cfg1 >> 8) & 0x1F, (cfg1 >> 16) & 0xFF, (cfg1 >> 24) & 0xFF);

    printf("\n--- HDMI INT Diagnostics ---\n");
    uint32_t bs = *(volatile uint32_t *)((uint8_t *)map + STATUS_OFF);
    printf("  Bridge STATUS (0x20): 0x%08X\n", bs);
    print_hdmi_status(bs);
}

static void cmd_open(void *map)
{
    volatile uint32_t *ctrl = (volatile uint32_t *)((uint8_t *)map + OSD_CTRL_OFF);
    uint32_t val = *ctrl;
    printf("Before: OSD_CTRL = 0x%08X\n", val);
    val |= (1u << 2);  // set force_open (bit 2)
    *ctrl = val;
    usleep(50000);  // 50ms settle
    printf("After:  OSD_CTRL = 0x%08X  (force_open set)\n", *ctrl);
    printf("\n");
    print_status(map);
    printf("\nCheck your TV — OSD should be visible now.\n");
}

static void cmd_close(void *map)
{
    volatile uint32_t *ctrl = (volatile uint32_t *)((uint8_t *)map + OSD_CTRL_OFF);
    uint32_t val = *ctrl;
    printf("Before: OSD_CTRL = 0x%08X\n", val);

    // Set force_close (bit 3) to close OSD, clear force_open (bit 2)
    val = (val & ~(1u << 2)) | (1u << 3);
    *ctrl = val;
    usleep(50000);

    // Clear force_close back to normal
    val &= ~(1u << 3);
    *ctrl = val;
    usleep(50000);

    printf("After:  OSD_CTRL = 0x%08X\n", *ctrl);
    printf("\n");
    print_status(map);
    printf("\nOSD should be closed now. Check TV.\n");
}

static void cmd_joy(void *map)
{
    printf("Polling joypad at 10 Hz. Press Start+Select to verify combo.\n");
    printf("Ctrl+C to stop.\n\n");
    for (;;) {
        uint32_t joy0   = *(volatile uint32_t *)((uint8_t *)map + JOY0_OFF);
        uint32_t status = *(volatile uint32_t *)((uint8_t *)map + OSD_STATUS_OFF);

        int right  = (joy0 >> 0) & 1;
        int left   = (joy0 >> 1) & 1;
        int down   = (joy0 >> 2) & 1;
        int up     = (joy0 >> 3) & 1;
        int start  = (joy0 >> 4) & 1;
        int select = (joy0 >> 5) & 1;
        int b_btn  = (joy0 >> 7) & 1;
        int a_btn  = (joy0 >> 9) & 1;

        printf("\rJOY0=0x%08X  U=%d D=%d L=%d R=%d St=%d Se=%d A=%d B=%d  [%s]  active=%d  ",
               joy0, up, down, left, right, start, select, a_btn, b_btn,
               (start && select) ? "COMBO!" : "------",
               status & 1);
        fflush(stdout);
        usleep(100000);  // 100ms
    }
}

static void cmd_recover(void *map)
{
    volatile uint32_t *ctrl = (volatile uint32_t *)((uint8_t *)map + CONTROL_OFF);
    volatile uint32_t *stat = (volatile uint32_t *)((uint8_t *)map + STATUS_OFF);

    uint32_t s = *stat;
    printf("Before: STATUS=0x%08X  recover_busy=%d hdmi_ready=%d pll_locked=%d\n",
           s, (s >> 4) & 1, (s >> 5) & 1, (s >> 6) & 1);
    print_hdmi_status(s);

    // Write bit 7 to reg_control (self-clearing in FPGA)
    // RMW: preserve existing control bits, OR in bit 7
    uint32_t val = *ctrl;
    printf("CONTROL=0x%08X — writing bit 7 (video_recover)\n", val);
    *ctrl = val | (1u << 7);

    // Wait for stretcher to start (~immediate)
    usleep(1000);  // 1ms
    s = *stat;
    printf("During: STATUS=0x%08X  recover_busy=%d hdmi_ready=%d pll_locked=%d\n",
           s, (s >> 4) & 1, (s >> 5) & 1, (s >> 6) & 1);

    // Wait for recovery to complete (~1ms stretcher + ~50ms I2C re-init)
    printf("Waiting for recovery...\n");
    for (int i = 0; i < 100; i++) {
        usleep(10000);  // 10ms
        s = *stat;
        int busy = (s >> 4) & 1;
        int ready = (s >> 5) & 1;
        int locked = (s >> 6) & 1;
        if (!busy && ready && locked) {
            printf("Done:   STATUS=0x%08X  recover_busy=%d hdmi_ready=%d pll_locked=%d  (%d ms)\n",
                   s, busy, ready, locked, (i + 1) * 10);
            print_hdmi_status(s);
            printf("\nVideo recovery complete. Check TV.\n");
            return;
        }
    }

    s = *stat;
    printf("Timeout: STATUS=0x%08X  recover_busy=%d hdmi_ready=%d pll_locked=%d\n",
           s, (s >> 4) & 1, (s >> 5) & 1, (s >> 6) & 1);
    print_hdmi_status(s);
    printf("\nRecovery may not have completed. Check TV.\n");
}

static void cmd_hdmi_status(void *map)
{
    uint32_t s = *(volatile uint32_t *)((uint8_t *)map + STATUS_OFF);
    printf("Bridge STATUS (0x20): 0x%08X\n", s);
    printf("  recover_busy=%d  hdmi_ready=%d  pll_locked=%d\n",
           (s >> 4) & 1, (s >> 5) & 1, (s >> 6) & 1);
    print_hdmi_status(s);
}

static void cmd_hdmi_clear(void *map)
{
    volatile uint32_t *ctrl = (volatile uint32_t *)((uint8_t *)map + CONTROL_OFF);
    volatile uint32_t *stat = (volatile uint32_t *)((uint8_t *)map + STATUS_OFF);

    uint32_t s = *stat;
    printf("Before: ");
    print_hdmi_status(s);

    // RMW: read current control, OR in bit 6 (hdmi_diag_clear), write back
    uint32_t val = *ctrl;
    *ctrl = val | (1u << 6);

    usleep(1000);  // 1ms settle
    s = *stat;
    printf("After:  ");
    print_hdmi_status(s);
}

int main(int argc, char *argv[])
{
    if (argc < 2) {
        printf("Usage: sudo %s <command>\n", argv[0]);
        printf("  open        — set force_open (OSD should appear)\n");
        printf("  close       — clear force_open\n");
        printf("  status      — read all OSD + HDMI registers\n");
        printf("  joy         — poll joypad register (verify Start+Select)\n");
        printf("  recover     — trigger video recovery (pixel + HDMI re-init)\n");
        printf("  hdmi-status — read HDMI INT diagnostic fields\n");
        printf("  hdmi-clear  — clear FPGA-side HDMI INT counters\n");
        return 1;
    }

    int needs_write = (strcmp(argv[1], "open") == 0 || strcmp(argv[1], "close") == 0 ||
                       strcmp(argv[1], "recover") == 0 || strcmp(argv[1], "hdmi-clear") == 0);
    int flags = needs_write ? (O_RDWR | O_SYNC) : (O_RDONLY | O_SYNC);

    int fd = open("/dev/mem", flags);
    if (fd < 0) {
        perror("open /dev/mem (need sudo)");
        return 1;
    }

    int prot = needs_write ? (PROT_READ | PROT_WRITE) : PROT_READ;
    void *map = mmap(NULL, MAP_SIZE, prot, MAP_SHARED, fd, HPS2FPGA_BASE);
    if (map == MAP_FAILED) {
        perror("mmap");
        close(fd);
        return 1;
    }

    if (strcmp(argv[1], "open") == 0)
        cmd_open(map);
    else if (strcmp(argv[1], "close") == 0)
        cmd_close(map);
    else if (strcmp(argv[1], "status") == 0)
        print_status(map);
    else if (strcmp(argv[1], "joy") == 0)
        cmd_joy(map);
    else if (strcmp(argv[1], "recover") == 0)
        cmd_recover(map);
    else if (strcmp(argv[1], "hdmi-status") == 0)
        cmd_hdmi_status(map);
    else if (strcmp(argv[1], "hdmi-clear") == 0)
        cmd_hdmi_clear(map);
    else
        printf("Unknown command: %s\n", argv[1]);

    munmap(map, MAP_SIZE);
    close(fd);
    return 0;
}
