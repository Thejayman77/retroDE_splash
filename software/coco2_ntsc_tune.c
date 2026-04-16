// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
// ============================================================================
// coco2_ntsc_tune.c — CoCo2 NTSC Artifact Tuning Tool
// ============================================================================
// Live-adjusts the NTSC artifact simulation parameters via the bridge
// register at 0x034. No recompile needed — changes take effect immediately.
//
// Build: aarch64-linux-gnu-gcc -O2 -static -o coco2_ntsc_tune software/coco2_ntsc_tune.c
//
// Usage:
//   ./coco2_ntsc_tune                            # show current values
//   ./coco2_ntsc_tune phase 1                    # set active-start phase (0-3)
//   ./coco2_ntsc_tune parity 1                   # enable line parity
//   ./coco2_ntsc_tune u 160                      # set U-axis gain (blue)
//   ./coco2_ntsc_tune v 160                      # set V-axis gain (red/orange)
//   ./coco2_ntsc_tune black 20                   # set black floor
//   ./coco2_ntsc_tune all 1 0 128 27 128         # phase parity u_gain black v_gain
//
// Register layout (0x034):
//   [1:0]    active_phase_offset (0-3)
//   [2]      line_parity_enable  (0 or 1)
//   [10:3]   u_gain              (128=unity, scales U axis → blue channel)
//   [18:11]  black_floor         (0-255)
//   [26:19]  v_gain              (128=unity, scales V axis → red/orange channel)
//   [31:27]  reserved
// ============================================================================

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>

#define HPS2FPGA_BASE  0x40000000
#define BRIDGE_SPAN    0x200000
#define NTSC_TUNE_OFF  0x034

static uint32_t pack(int phase, int parity, int u_gain, int black, int v_gain)
{
    return ((uint32_t)(phase & 3))
         | ((uint32_t)(parity & 1) << 2)
         | ((uint32_t)(u_gain & 0xFF) << 3)
         | ((uint32_t)(black & 0xFF) << 11)
         | ((uint32_t)(v_gain & 0xFF) << 19);
}

static void unpack(uint32_t val, int *phase, int *parity, int *u_gain, int *black, int *v_gain)
{
    *phase  = val & 3;
    *parity = (val >> 2) & 1;
    *u_gain = (val >> 3) & 0xFF;
    *black  = (val >> 11) & 0xFF;
    *v_gain = (val >> 19) & 0xFF;
}

int main(int argc, char **argv)
{
    int fd = open("/dev/mem", O_RDWR | O_SYNC);
    if (fd < 0) { perror("open /dev/mem"); return 1; }

    void *map = mmap(NULL, BRIDGE_SPAN, PROT_READ | PROT_WRITE, MAP_SHARED,
                     fd, HPS2FPGA_BASE);
    if (map == MAP_FAILED) { perror("mmap"); close(fd); return 1; }

    volatile uint32_t *tune = (volatile uint32_t *)((uint8_t *)map + NTSC_TUNE_OFF);

    if (argc < 2) {
        uint32_t val = *tune;
        int phase, parity, u_gain, black, v_gain;
        unpack(val, &phase, &parity, &u_gain, &black, &v_gain);
        printf("NTSC Tune (0x034 = 0x%08X):\n", val);
        printf("  phase_offset:  %d  (0-3, shifts demod phase by 90 deg steps)\n", phase);
        printf("  parity_enable: %d  (0=off, 1=alternate 180 deg per line)\n", parity);
        printf("  u_gain:        %d  (128=unity, scales U axis -> blue channel)\n", u_gain);
        printf("  v_gain:        %d  (128=unity, scales V axis -> red/orange)\n", v_gain);
        printf("  black_floor:   %d  (RGB values below this -> 0)\n", black);
        printf("\nUsage:\n");
        printf("  %s phase N            set phase offset (0-3)\n", argv[0]);
        printf("  %s parity N           set parity enable (0-1)\n", argv[0]);
        printf("  %s u N                set U gain (0-255, 128=unity)\n", argv[0]);
        printf("  %s v N                set V gain (0-255, 128=unity)\n", argv[0]);
        printf("  %s black N            set black floor (0-255)\n", argv[0]);
        printf("  %s all P Y U B V      set all: phase parity u_gain black v_gain\n", argv[0]);
        munmap(map, BRIDGE_SPAN);
        close(fd);
        return 0;
    }

    uint32_t val = *tune;
    int phase, parity, u_gain, black, v_gain;
    unpack(val, &phase, &parity, &u_gain, &black, &v_gain);

    if (strcmp(argv[1], "phase") == 0 && argc >= 3) {
        phase = atoi(argv[2]) & 3;
    } else if (strcmp(argv[1], "parity") == 0 && argc >= 3) {
        parity = atoi(argv[2]) & 1;
    } else if (strcmp(argv[1], "u") == 0 && argc >= 3) {
        u_gain = atoi(argv[2]) & 0xFF;
    } else if (strcmp(argv[1], "v") == 0 && argc >= 3) {
        v_gain = atoi(argv[2]) & 0xFF;
    } else if (strcmp(argv[1], "chroma") == 0 && argc >= 3) {
        // Back-compat: old "chroma" command sets both U and V equally
        u_gain = atoi(argv[2]) & 0xFF;
        v_gain = u_gain;
    } else if (strcmp(argv[1], "black") == 0 && argc >= 3) {
        black = atoi(argv[2]) & 0xFF;
    } else if (strcmp(argv[1], "all") == 0 && argc >= 7) {
        phase  = atoi(argv[2]) & 3;
        parity = atoi(argv[3]) & 1;
        u_gain = atoi(argv[4]) & 0xFF;
        black  = atoi(argv[5]) & 0xFF;
        v_gain = atoi(argv[6]) & 0xFF;
    } else {
        fprintf(stderr, "Unknown command or wrong arg count: %s\n", argv[1]);
        munmap(map, BRIDGE_SPAN);
        close(fd);
        return 1;
    }

    uint32_t new_val = pack(phase, parity, u_gain, black, v_gain);
    *tune = new_val;
    __sync_synchronize();

    printf("Set NTSC tune: phase=%d parity=%d u_gain=%d v_gain=%d black=%d (0x%08X)\n",
           phase, parity, u_gain, v_gain, black, new_val);

    munmap(map, BRIDGE_SPAN);
    close(fd);
    return 0;
}
