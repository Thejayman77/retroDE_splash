// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
// ============================================================================
// core_adapter.h — Per-core adapter interface for RetroDE Core Manager
// ============================================================================
// Each emulation core (NES, GB, etc.) provides a core_adapter_t with callbacks
// for ROM parsing, config generation, and metadata. The generic coremgr uses
// this vtable for all core-specific logic.
// ============================================================================

#ifndef CORE_ADAPTER_H
#define CORE_ADAPTER_H

#include <stdint.h>
#include <stddef.h>
#include <strings.h>

// Maximum ROM regions a core can stage (PRG, CHR, etc.)
#define MAX_ROM_REGIONS  4

// Maximum core-specific config registers (0x020–0x03C = 8 words)
#define MAX_CONFIG_REGS  8

// Maximum savestate slots (default, overridden by CORE_CAPS at runtime)
#define SS_MAX_SLOTS     4

// Maximum adapter-injected menu items
#define MAX_ADAPTER_MENU_ITEMS  4

// Forward declarations for menu hook
struct core_adapter_s;
struct rom_info_s;

// ---------------------------------------------------------------
// Menu action context — passed to adapter menu callbacks
// ---------------------------------------------------------------
typedef struct {
    volatile uint8_t    *base;       // bridge base pointer
    const char          *rom_path;   // current ROM file path
    struct rom_info_s   *info;       // parsed ROM info
    struct core_adapter_s *adapter;  // active adapter
    uint32_t             core_caps;  // CORE_CAPS register value
} menu_action_ctx_t;

// ---------------------------------------------------------------
// Adapter-provided menu item (injected into main OSD menu)
// ---------------------------------------------------------------
typedef struct {
    const char *label;               // display text (max ~34 chars)
    int         enabled;             // 1=selectable, 0=grayed out
    int         close_osd;           // 1=close OSD after action, 0=stay open
    void      (*action)(menu_action_ctx_t *ctx);  // callback on select
} menu_item_t;

// ---------------------------------------------------------------
// Adapter-provided video setting (used in Video Settings submenu)
// ---------------------------------------------------------------
#define MAX_ADAPTER_VIDEO_ITEMS 8
#define VIDEO_SETTING_MAX_VALS  8    // max discrete values per setting

typedef struct {
    const char *label;                               // setting name (e.g., "Scale")
    const char *values[VIDEO_SETTING_MAX_VALS];      // value labels (e.g., "Integer", "Fit", "Full")
    int         num_values;                          // how many valid entries in values[]
    int         current;                             // current selection index
    void      (*apply)(menu_action_ctx_t *ctx, int val); // write new value to bridge
} video_setting_t;

// ---------------------------------------------------------------
// ROM region — one contiguous block to push to a bridge window
// ---------------------------------------------------------------
typedef struct {
    uint32_t bridge_offset;  // offset within bridge (e.g., 0x100000 for PRG)
    uint8_t *data;           // heap-allocated ROM data (freed by free_info)
    uint32_t size;           // bytes
    const char *label;       // display name (e.g., "PRG ROM", "CHR ROM")
} rom_region_t;

// ---------------------------------------------------------------
// ROM info — filled by adapter's parse_rom(), used by coremgr
// ---------------------------------------------------------------
typedef struct rom_info_s {
    // Display
    char display_name[256];     // game title (from filename or header)

    // Core-specific config registers (written to 0x020 + n*4)
    uint32_t config[MAX_CONFIG_REGS];
    int      num_config;        // how many config words to write

    // ROM regions to push to bridge SDRAM windows
    rom_region_t regions[MAX_ROM_REGIONS];
    int          num_regions;

    // Save RAM
    uint32_t save_size;         // battery-backed save size in bytes (0 = none)
    int      has_battery;       // ROM declares battery backup

    // ROM identity hash (for savestate validation)
    uint8_t  rom_sha256[32];

    // Savestate file metadata (core fills, coremgr stores in ss_header)
    // These map to ss_header_t fields for backward compat.
    uint32_t ss_meta_u32[4];    // NES: [0]=mapper, [1]=prg_size, [2]=chr_size, [3]=save_size
    uint64_t ss_meta_u64;       // NES: mapper_flags

    // Adapter-private storage (opaque to coremgr)
    uint8_t  private_data[256];
} rom_info_t;

// ---------------------------------------------------------------
// Core adapter vtable
// ---------------------------------------------------------------
typedef struct core_adapter_s {
    const char *name;           // "NES", "GB", etc.
    const char **file_exts;     // NULL-terminated list of extensions (e.g., {".nes", NULL})
    const char *save_ext;       // ".srm" (save file extension, NULL = no saves)
    uint32_t    core_build_id;  // bump when savestate register layout changes

    // Parse ROM file, fill rom_info. Returns 0 on success, -1 on error.
    // Allocates region data on heap (freed by free_info).
    int  (*parse_rom)(const char *path, rom_info_t *info);

    // Print ROM details to stdout (--info mode).
    void (*print_info)(const rom_info_t *info);

    // Quick save-size check without full ROM parse (for --save mode).
    // Returns save size in bytes, 0 if no battery, -1 on error.
    int  (*get_save_size_from_header)(const char *path);

    // Free heap data in rom_info (region buffers, etc.).
    void (*free_info)(rom_info_t *info);

    // Optional: core-specific menu items injected into main OSD menu.
    // Returns item count (0..max). NULL pointer = no items.
    int  (*get_menu_items)(const rom_info_t *info, menu_item_t items[], int max);

    // Optional: core-specific video settings (replaces generic video submenu).
    // Returns setting count (0..max). NULL pointer = use generic submenu.
    int  (*get_video_settings)(video_setting_t settings[], int max);
} core_adapter_t;

// ---------------------------------------------------------------
// Adapter registry — adapters register themselves here
// ---------------------------------------------------------------
#define MAX_ADAPTERS 8

extern core_adapter_t *g_adapters[];
extern int g_num_adapters;

// Find adapter by ROM file extension. Returns NULL if no match.
static inline core_adapter_t *find_adapter(const char *path)
{
    const char *dot = NULL;
    for (const char *p = path; *p; p++)
        if (*p == '.') dot = p;
    if (!dot) return NULL;

    for (int i = 0; i < g_num_adapters; i++) {
        const char **exts = g_adapters[i]->file_exts;
        if (!exts) continue;
        for (int j = 0; exts[j]; j++) {
            if (strcasecmp(dot, exts[j]) == 0)
                return g_adapters[i];
        }
    }
    return NULL;
}

#endif // CORE_ADAPTER_H
