// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
// ============================================================================
// fabric_mgr.h — FPGA Fabric Load/Unload Manager
// ============================================================================
// C wrapper for loading FPGA cores via device tree overlay + FPGA manager.
// Replaces shell script invocation with direct sysfs access.
// ============================================================================

#ifndef FABRIC_MGR_H
#define FABRIC_MGR_H

// Load an FPGA core RBF.
// 1. Unloads any existing overlay
// 2. Copies RBF to /lib/firmware/
// 3. Creates and applies device tree overlay
// 4. Verifies FPGA manager state
// Returns 0 on success, -1 on failure (error printed to stderr).
int fabric_load(const char *rbf_path);

// Unload the current fabric overlay.
// Returns 0 on success, -1 on failure.
int fabric_unload(void);

// Query current FPGA manager state.
// Returns static string ("operating", "powered off", etc.) or "unknown".
const char *fabric_status(void);

#endif // FABRIC_MGR_H
