// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
// ds2_test.c — Quick standalone test for DS2 wired controller bridge registers
// Compile: gcc -o ds2_test ds2_test.c
// Run:     sudo ./ds2_test

#include <stdio.h>
#include <stdint.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <signal.h>

#define HPS2FPGA_BASE  0x40000000
#define BRIDGE_SPAN    0x1000
#define DS2_STATUS_OFF  0x0F0
#define DS2_BUTTONS_OFF 0x0F4
#define DS2_ANALOG_OFF  0x0F8
#define DS2_RXDBG1_OFF  0x0FC
#define DS2_RXDBG0_OFF  0x100
#define DS2_RXDBG2_OFF  0x104

static volatile int running = 1;
static void sigint_handler(int sig) { (void)sig; running = 0; }

int main(void)
{
    signal(SIGINT, sigint_handler);

    int fd = open("/dev/mem", O_RDWR | O_SYNC);
    if (fd < 0) { perror("open /dev/mem"); return 1; }

    void *ptr = mmap(NULL, BRIDGE_SPAN, PROT_READ | PROT_WRITE, MAP_SHARED,
                     fd, HPS2FPGA_BASE);
    if (ptr == MAP_FAILED) { perror("mmap"); close(fd); return 1; }

    volatile uint8_t *base = (volatile uint8_t *)ptr;
    volatile uint32_t *ds2_status  = (volatile uint32_t *)(base + DS2_STATUS_OFF);
    volatile uint32_t *ds2_buttons = (volatile uint32_t *)(base + DS2_BUTTONS_OFF);
    volatile uint32_t *ds2_analog  = (volatile uint32_t *)(base + DS2_ANALOG_OFF);
    volatile uint32_t *ds2_rxdbg1  = (volatile uint32_t *)(base + DS2_RXDBG1_OFF);
    volatile uint32_t *ds2_rxdbg0  = (volatile uint32_t *)(base + DS2_RXDBG0_OFF);
    volatile uint32_t *ds2_rxdbg2  = (volatile uint32_t *)(base + DS2_RXDBG2_OFF);

    printf("DS2 Wired Controller Test (Ctrl+C to exit)\n");
    printf("Reading bridge registers at 0x%X / 0x%X / 0x%X / 0x%X / 0x%X / 0x%X\n\n",
           HPS2FPGA_BASE + DS2_STATUS_OFF,
           HPS2FPGA_BASE + DS2_BUTTONS_OFF,
           HPS2FPGA_BASE + DS2_ANALOG_OFF,
           HPS2FPGA_BASE + DS2_RXDBG1_OFF,
           HPS2FPGA_BASE + DS2_RXDBG0_OFF,
           HPS2FPGA_BASE + DS2_RXDBG2_OFF);

    while (running) {
        uint32_t status  = *ds2_status;
        uint32_t buttons = *ds2_buttons;
        uint32_t analog  = *ds2_analog;
        uint32_t rxdbg1  = *ds2_rxdbg1;
        uint32_t rxdbg0  = *ds2_rxdbg0;
        uint32_t rxdbg2  = *ds2_rxdbg2;

        int     connected = status & 1;
        int     error     = (status >> 1) & 1;
        int     variant   = (status >> 4)  & 0x3;
        int     phase     = (status >> 8)  & 0x7;
        int     retry     = (status >> 12) & 0xF;
        uint8_t id        = (uint8_t)(status >> 24);
        const char *mode =
            (id == 0x41 || id == 0x42) ? "DIGITAL" :
            (id == 0x73)               ? "ANALOG"  :
            (id == 0x79)               ? "ANALOG+PRESSURE" :
            (id == 0xF3)               ? "CONFIG"  :
            (id == 0x00)               ? "init"    : "?";
        const char *phase_name =
            (phase == 0) ? "ENTER_CFG" :
            (phase == 1) ? "QUERY"     :
            (phase == 2) ? "SET_MODE"  :
            (phase == 3) ? "MAP_RUMBLE":
            (phase == 4) ? "EXIT_CFG"  :
            (phase == 5) ? "VERIFY"    :
            (phase == 6) ? "POLL"      : "?";

        uint8_t ly = (analog >>  0) & 0xFF;
        uint8_t lx = (analog >>  8) & 0xFF;
        uint8_t ry = (analog >> 16) & 0xFF;
        uint8_t rx = (analog >> 24) & 0xFF;
        uint8_t rx0 = (rxdbg0 >>  0) & 0xFF;
        uint8_t rx1 = (rxdbg0 >>  8) & 0xFF;
        uint8_t rx2 = (rxdbg0 >> 16) & 0xFF;
        uint8_t rx3 = (rxdbg0 >> 24) & 0xFF;
        uint8_t rx4 = (rxdbg1 >>  0) & 0xFF;
        uint8_t rx5 = (rxdbg1 >>  8) & 0xFF;
        uint8_t rx6 = (rxdbg1 >> 16) & 0xFF;
        uint8_t rx7 = (rxdbg1 >> 24) & 0xFF;
        uint8_t rx8 =  rxdbg2        & 0xFF;

        printf("\r[%s%s] ID=%02X(%-7s) V=%d PH=%-9s RTRY=%-2d  BTN=%04X  "
               "L=(%3d,%3d) R=(%3d,%3d) RX=%02X %02X %02X %02X %02X %02X %02X %02X %02X ",
               connected ? "CONN" : "none",
               error ? " ERR" : "",
               id, mode,
               variant, phase_name, retry,
               buttons,
               lx, ly, rx, ry,
               rx0, rx1, rx2, rx3, rx4, rx5, rx6, rx7, rx8);

        if (connected) {
            printf(" R%d L%d D%d U%d  St%d Se%d  Y%d B%d X%d A%d  L1%d R1%d",
                   (buttons >> 0)  & 1,
                   (buttons >> 1)  & 1,
                   (buttons >> 2)  & 1,
                   (buttons >> 3)  & 1,
                   (buttons >> 4)  & 1,
                   (buttons >> 5)  & 1,
                   (buttons >> 6)  & 1,
                   (buttons >> 7)  & 1,
                   (buttons >> 8)  & 1,
                   (buttons >> 9)  & 1,
                   (buttons >> 10) & 1,
                   (buttons >> 11) & 1);
        }

        fflush(stdout);
        usleep(50000);  // 50ms refresh
    }

    printf("\n");
    munmap(ptr, BRIDGE_SPAN);
    close(fd);
    return 0;
}
