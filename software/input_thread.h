// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
// ============================================================================
// input_thread.h — Evdev Input Thread for retrodesd
// ============================================================================
// Reads USB gamepad and keyboard input via Linux evdev, feeds state directly
// into the osd_input merge owner via osd_input_update_local(). Runs as a
// pthread inside retrodesd — no separate process, no IPC.
//
// This replaces the standalone input_daemon process (Option B collapse).
// ============================================================================

#ifndef INPUT_THREAD_H
#define INPUT_THREAD_H

// Start the input thread. Call once from retrodesd main() after
// osd_input_init(). Returns 0 on success, -1 on error.
int input_thread_start(void);

// Enable or disable keyboard-driven OSD input in the global input thread.
// Backends that own keyboard evdev directly should disable this so there is
// exactly one keyboard reader in the process.
void input_thread_set_keyboard_osd_enabled(int enabled);

// Signal the input thread to stop and join it. Call from retrodesd
// shutdown path before osd_input_shutdown().
void input_thread_stop(void);

#endif // INPUT_THREAD_H
