// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
// ============================================================================
// session_backend.h — RetroDE Session Backend Interface
// ============================================================================
// Defines the vtable that each core backend (ao486, rom_simple, etc.)
// implements. retrodesd uses this interface to manage core lifecycle,
// service polling, and OSD delegation.
//
// Threading contract:
//   - Lifecycle (init/start/stop/destroy): called from main thread only,
//     while service thread is NOT running.
//   - poll(): called from service thread (if needs_service_thread=1)
//     or main thread (if needs_service_thread=0). Must be non-blocking.
//   - OSD callbacks (osd_*): called from main thread only.
//   - mount_media/apply_config: called from main thread. Implementation
//     must be thread-safe (enqueue to service thread via cmd_queue).
//
// State ownership:
//   - Service-owned: bridge regs, open fds, DMA buffers. Only poll() touches.
//   - Shared-visible: atomic snapshot fields for OSD display. Service writes,
//     main reads. See session_visible_t.
//   - OSD-owned: menu state, file browser, config values. Only main thread.
// ============================================================================

#ifndef SESSION_BACKEND_H
#define SESSION_BACKEND_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdatomic.h>

// ---------------------------------------------------------------
// Core manifest entry (parsed from manifest.cfg by retrodesd)
// ---------------------------------------------------------------
#define MAX_BIOS_SLOTS  4
#define MAX_MEDIA_TYPES 8
#define MAX_EXTENSIONS  8

typedef struct {
    char slot[32];
    char file[512];
} bios_entry_t;

typedef struct {
    char id[64];
    char name[128];
    char rbf[512];
    char backend[64];
    char config[512];               // path to per-core config file, or empty
    char rom_dir[512];              // ROM browse directory (rom_simple cores), or empty
    uint32_t expected_core_id;      // expected CORE_ID register value (0=skip check)
    uint32_t min_abi_version;       // minimum ABI_VERSION required (0=skip check)
    char media[MAX_MEDIA_TYPES][32]; // "ide", "floppy", "cdrom", "rom", etc.
    int  num_media;
    char extensions[MAX_EXTENSIONS][16]; // ".nes", ".gb", etc. (rom_simple)
    int  num_extensions;
    bios_entry_t bios[MAX_BIOS_SLOTS];
    int  num_bios;
} core_entry_t;

// ---------------------------------------------------------------
// Supervisor requests (backend → retrodesd)
// ---------------------------------------------------------------
typedef enum {
    SVR_NONE = 0,
    SVR_RELOAD_CORE,        // reload same core (full RBF + restart)
    SVR_SWITCH_CORE,        // switch to a different core (by id)
    SVR_SHUTDOWN,           // system shutdown
    SVR_ENTER_SUPERVISOR,   // transfer OSD ownership to supervisor menu
} svr_request_type_t;

typedef struct {
    svr_request_type_t type;
    char target_core_id[64];  // for SVR_SWITCH_CORE
} svr_request_t;

#define SVR_REQUEST_NONE ((svr_request_t){ .type = SVR_NONE })

// ---------------------------------------------------------------
// OSD ownership — who currently controls the OSD display
// ---------------------------------------------------------------
typedef enum {
    OSD_OWNER_SUPERVISOR,   // retrodesd top-level menu
    OSD_OWNER_BACKEND,      // core-specific menu
} osd_owner_t;

// ---------------------------------------------------------------
// Shared-visible session state (service thread → main thread)
// ---------------------------------------------------------------
// Service thread writes these atomically. Main thread reads for OSD.
// Path strings are written by main thread BEFORE enqueueing mount
// commands, so they are safe to read from main thread at any time.
typedef struct {
    _Atomic(int) ide0_present;
    _Atomic(int) ide1_present;
    _Atomic(int) fdd_a_present;
    _Atomic(int) fdd_b_present;
    _Atomic(int) cdrom_present;
    _Atomic(uint32_t) error_flags;

    // Media paths — written by main thread only (before mount enqueue)
    char ide0_path[512];
    char ide1_path[512];
    char fdd_a_path[512];
    char fdd_b_path[512];
    char cdrom_path[512];
} session_visible_t;

// ---------------------------------------------------------------
// Menu item (for backend-provided OSD items)
// ---------------------------------------------------------------
#define MAX_MENU_LABEL 48

typedef struct {
    char label[MAX_MENU_LABEL];
    int  enabled;       // 1=selectable, 0=grayed out
    int  item_id;       // backend-defined identifier
} osd_menu_item_t;

// ---------------------------------------------------------------
// Session backend vtable
// ---------------------------------------------------------------
typedef struct session_backend_s {
    const char *name;   // "ao486", "rom_simple", "splash", etc.

    // Whether this backend needs a dedicated service thread for poll().
    // 0 = poll() runs inline on main thread (simple ROM cores).
    // 1 = retrodesd spawns a service thread calling poll() in a loop.
    int needs_service_thread;

    // Whether retrodesd should boot directly into the supervisor menu
    // instead of the backend's own OSD. Set only by the splash backend.
    // When set: retrodesd initializes osd_owner=OSD_OWNER_SUPERVISOR,
    // draws the supervisor core-selection menu immediately, skips
    // backend->osd_enter(), and does NOT persist this core to state file.
    int supervisor_first_boot;

    // Whether this backend owns keyboard evdev directly.
    // When set, the global input thread must NOT enumerate keyboard
    // devices or publish keyboard-derived OSD bits in parallel.
    // Use for backends that translate keyboard events themselves
    // (e.g. PS/2-emulating cores such as ao486 and CoCo2).
    int owns_keyboard_evdev;

    // ---- OSD register descriptor ----
    // All OSD register offsets relative to the bridge base. The common ABI
    // (used by splash, NES, GB, Atari2600, and all new cores) puts OSD at
    // 0x100+. The ao486 core is a legacy outlier that uses 0x400+ due to
    // historical reasons — NEW CORES MUST use the common ABI.
    //
    // retrodesd uses this descriptor for every OSD register access so
    // there are no "if ao486" special-cases scattered throughout the code.
    uint32_t osd_ctrl_off;
    uint32_t osd_status_off;
    uint32_t osd_trigger_off;
    uint32_t osd_cfg0_off;
    uint32_t osd_cfg1_off;
    uint32_t osd_tile_off;

    // ---- Lifecycle (main thread only, service thread not running) ----

    // Initialize backend state. Called after fabric load + bridge mmap.
    // base: mmap'd bridge pointer.  entry: core's manifest entry.
    // Returns opaque session handle, NULL on error.
    void *(*init)(volatile uint8_t *base, const core_entry_t *entry);

    // Start the core. Load BIOS/ROM, configure hardware, release reset.
    // Called once after init(). Returns 0 on success.
    int (*start)(void *session);

    // Service poll — called in a tight loop.
    // If needs_service_thread=1: runs on dedicated service thread.
    // If needs_service_thread=0: runs on main thread between OSD polls.
    //
    // MUST be non-blocking. Only touch bridge regs + pre-opened fds.
    // No filesystem open/close, no OSD, no malloc.
    // Returns 0 normally, negative on fatal error.
    int (*poll)(void *session);

    // Stop the core. Flush state, close files, assert reset.
    // Called after service thread has been joined.
    void (*stop)(void *session);

    // Destroy session. Free all resources.
    void (*destroy)(void *session);

    // ---- OSD Integration (main thread only) ----

    // Backend takes OSD ownership. Draw the core-specific menu.
    // Called when user navigates into the core's menu section.
    void (*osd_enter)(void *session);

    // Handle an OSD action (A button) while backend owns the OSD.
    // action_row: selected row in the OSD grid.
    // Returns supervisor request (SVR_NONE if handled internally).
    svr_request_t (*osd_action)(void *session, int action_row);

    // Handle OSD back (B button) while backend owns the OSD.
    // Returns 1 if backend releases OSD to supervisor, 0 if handled.
    int (*osd_back)(void *session);

    // Handle OSD scroll while backend owns the OSD.
    // direction: +1 = down, -1 = up.
    void (*osd_scroll)(void *session, int direction);

    // ---- Cross-thread commands (main thread → service thread) ----
    // Called from main thread. Implementation enqueues to service thread.

    // Mount media. fd is a pre-opened file descriptor (main thread opened it).
    // fd=-1 means eject. slot: "ide0", "ide1", "fdd_a", "fdd_b", "cdrom".
    // Returns 0 if fd accepted (enqueued), -1 if queue full (caller must close fd).
    int (*mount_media)(void *session, const char *slot, int fd);

    // Apply a config change. key/value are string pairs.
    void (*apply_config)(void *session, const char *key, const char *value);

    // ---- Shared-visible state ----

    // Get pointer to the session's shared-visible state struct.
    // Main thread reads this for OSD display. NULL if not applicable.
    const session_visible_t *(*get_visible)(void *session);

    // ---- Optional ----

    // Save/load persistent state (SRAM, config).
    // NULL pointer means not supported.
    int (*save_state)(void *session, const char *path);
    int (*load_state)(void *session, const char *path);

} session_backend_t;

// ---------------------------------------------------------------
// Backend registry
// ---------------------------------------------------------------
#define MAX_BACKENDS 8

extern session_backend_t *g_backends[];
extern int g_num_backends;

// Find backend by name. Returns NULL if not found.
static inline session_backend_t *find_backend(const char *name)
{
    for (int i = 0; i < g_num_backends; i++) {
        if (strcmp(g_backends[i]->name, name) == 0)
            return g_backends[i];
    }
    return NULL;
}

#endif // SESSION_BACKEND_H
