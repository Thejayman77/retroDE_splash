// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
// ============================================================================
// ds2_poll_thread.h — DS2 Wired Controller Poll Thread
// ============================================================================
// Lightweight pthread that reads DS2 bridge registers at ~1 kHz and feeds
// button state into osd_input as OSD_INPUT_SRC_DS2_WIRED. Uses
// osd_input_read_ds2_regs() for bridge-lifecycle-safe register access.
// ============================================================================

#ifndef DS2_POLL_THREAD_H
#define DS2_POLL_THREAD_H

// Start the DS2 poll thread. Call after osd_input_init().
// Returns 0 on success, -1 on error.
int ds2_poll_thread_start(void);

// Signal the DS2 poll thread to stop and join it.
void ds2_poll_thread_stop(void);

#endif // DS2_POLL_THREAD_H
