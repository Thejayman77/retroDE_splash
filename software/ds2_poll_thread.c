// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
// ============================================================================
// ds2_poll_thread.c — DS2 Wired Controller Poll Thread
// ============================================================================
// Reads DS2_STATUS and DS2_BUTTONS bridge registers at ~1 kHz via
// osd_input_read_ds2_regs() (bridge-lifecycle safe). Feeds into osd_input
// as OSD_INPUT_SRC_DS2_WIRED. Negligible CPU cost — just two 32-bit reads
// and a conditional function call per iteration.
// ============================================================================

#define _GNU_SOURCE
#include <stdio.h>
#include <pthread.h>
#include <time.h>
#include <errno.h>

#include "ds2_poll_thread.h"
#include "osd_input.h"
#include "input_common.h"

static pthread_t ds2_thread;
static volatile int ds2_running = 0;

static void *ds2_poll_loop(void *arg)
{
    (void)arg;

    struct timespec ts;
    ts.tv_sec  = 0;
    ts.tv_nsec = 1000000;  // 1ms = 1 kHz

    printf("ds2_poll: thread started (1 kHz)\n");

    while (ds2_running) {
        uint32_t status = 0, buttons = 0;

        if (osd_input_read_ds2_regs(&status, &buttons)) {
            int connected = status & 0x1;
            int error     = (status >> 1) & 0x1;

            if (connected && !error) {
                osd_input_update_ds2(buttons);
            } else {
                osd_input_disconnect_ds2();
            }
        }
        // else: bridge unmapped (core switch in progress), skip

        clock_nanosleep(CLOCK_MONOTONIC, 0, &ts, NULL);
    }

    // Clean disconnect on thread exit
    osd_input_disconnect_ds2();
    printf("ds2_poll: thread stopped\n");
    return NULL;
}

int ds2_poll_thread_start(void)
{
    if (ds2_running) return 0;  // already running

    ds2_running = 1;
    int ret = pthread_create(&ds2_thread, NULL, ds2_poll_loop, NULL);
    if (ret != 0) {
        fprintf(stderr, "ds2_poll: pthread_create failed: %d\n", ret);
        ds2_running = 0;
        return -1;
    }
    return 0;
}

void ds2_poll_thread_stop(void)
{
    if (!ds2_running) return;

    ds2_running = 0;
    pthread_join(ds2_thread, NULL);
}
