#define _GNU_SOURCE
// ============================================================================
// rom_simple_backend.c — Generic ROM-Based Session Backend for retrodesd
// ============================================================================
// Handles simple load-and-go cores (NES, Game Boy, Atari 2600, etc.)
// that load a ROM into the bridge staging window and run.
//
// Threading: needs_service_thread = 0 (inline poll, no real-time servicing)
// OSD: ROM browser + save/load SRAM + savestates (if core supports them)
//
// Wraps the existing core_adapter_t vtable from core_adapter.h for
// ROM parsing and core-specific config, adding the session lifecycle
// that retrodesd requires.
// ============================================================================

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <fcntl.h>

#include "session_backend.h"
#include "bridge_common.h"
#include "core_adapter.h"
#include "osd_draw.h"
#include "input_common.h"    // for OSD_CTRL_OFF, OSD_CFG0_OFF, etc.

// ---------------------------------------------------------------
// ROM simple session state
// ---------------------------------------------------------------
typedef struct {
    volatile uint8_t *base;
    const core_entry_t *manifest;
    core_adapter_t *adapter;
    rom_info_t rom_info;
    int rom_loaded;

    // OSD state
    volatile uint32_t *tile32;
    uint32_t tile_shadow[1024];
    int osd_cols, osd_rows;

    // Shared visible (minimal for ROM cores)
    session_visible_t visible;
} rom_session_t;

// ---------------------------------------------------------------
// Backend vtable implementation
// ---------------------------------------------------------------

// Find adapter matching this core's extensions using the global registry
// (g_adapters[] populated by retrodesd's register_adapters)
static core_adapter_t *find_adapter_for_core(const core_entry_t *entry)
{
    for (int i = 0; i < g_num_adapters; i++) {
        const char **exts = g_adapters[i]->file_exts;
        if (!exts) continue;
        for (int j = 0; exts[j]; j++) {
            for (int k = 0; k < entry->num_extensions; k++) {
                if (strcasecmp(exts[j], entry->extensions[k]) == 0)
                    return g_adapters[i];
            }
        }
    }
    return NULL;
}

static void *rom_init(volatile uint8_t *base, const core_entry_t *entry)
{
    rom_session_t *s = calloc(1, sizeof(*s));
    if (!s) return NULL;

    s->base = base;
    s->manifest = entry;
    s->tile32 = (volatile uint32_t *)(base + OSD_TILE_OFF);

    // Bind adapter by matching extensions from manifest
    s->adapter = find_adapter_for_core(entry);
    if (!s->adapter) {
        fprintf(stderr, "rom_simple: no adapter found for core '%s' — cannot init\n",
                entry->id);
        free(s);
        return NULL;
    }
    printf("rom_simple: bound adapter '%s' for core '%s'\n",
           s->adapter->name, entry->id);

    return s;
}

static int rom_start(void *session)
{
    rom_session_t *s = (rom_session_t *)session;

    // Hold reset while waiting for ROM
    bridge_set_reset(s->base, 1);

    // ROM cores start in "waiting for ROM" state.
    // The user selects a ROM via the OSD file browser.
    // Reset is released after ROM is staged to bridge.
    printf("rom_simple: core started (held in reset, waiting for ROM)\n");

    return 0;
}

static int rom_poll(void *session)
{
    rom_session_t *s = (rom_session_t *)session;
    (void)s;

    // Simple ROM cores typically don't need polling.
    // Save BRAM dirty-check could go here.
    // For now, no-op.

    return 0;
}

static void rom_stop(void *session)
{
    rom_session_t *s = (rom_session_t *)session;
    bridge_set_reset(s->base, 1);

    if (s->adapter && s->rom_loaded)
        s->adapter->free_info(&s->rom_info);

    printf("rom_simple: core stopped\n");
}

static void rom_destroy(void *session)
{
    rom_session_t *s = (rom_session_t *)session;
    free(s);
}

// ---- OSD callbacks ----

// OSD dimensions — match ao486's layout for visual consistency across cores.
// Eventually this will host a ROM file browser, save/load, reset, etc.
// For now it draws a minimal menu with just "Core Select..." so the
// supervisor transition (the thing we actually need for Test 2) is testable.
#define ROM_OSD_COLS       40
#define ROM_OSD_ROWS       16
#define ROM_OSD_FIRST_ROW  3
#define ROM_OSD_LAST_ROW   3   // only one selectable item for now

static void rom_osd_setup(rom_session_t *s)
{
    s->osd_cols = ROM_OSD_COLS;
    s->osd_rows = ROM_OSD_ROWS;
    s->tile32 = (volatile uint32_t *)(s->base + OSD_TILE_OFF);

    // The ROM-simple cores (NES, GB, Atari2600) use the older osd_overlay
    // in retroDE/rtl/osd_overlay.sv which is hardcoded at 2x scale and
    // runs at 720p (74.25 MHz pixel clock). The position formula in that
    // overlay is: pixel_pos = origin_chars << 4 (i.e. origin_chars * 16,
    // which is origin_chars * 8_font_pixels * 2_scale). The OSD_CFG0 scale
    // bits (7:6) are ignored by this overlay version — we set them to 0
    // (scale=2 encoding) for documentation/consistency.
    //
    // ao486 uses a different overlay (retroDE_ao486/rtl/shared/osd_overlay.sv)
    // that supports configurable scale and handles its own centering
    // internally. When/if ROM-simple cores migrate to the configurable
    // overlay, this setup function should detect the core's resolution
    // (via a bridge register or manifest field) and set scale accordingly.
    int scale = 2;
    int cell = 8 * scale;  // 16px per character cell
    int h_active = 1280;
    int v_active = 720;
    int x_chars = (h_active - ROM_OSD_COLS * cell) / (2 * cell);
    int y_chars = (v_active - ROM_OSD_ROWS * cell) / (2 * cell);

    volatile uint32_t *cfg0 = (volatile uint32_t *)(s->base + OSD_CFG0_OFF);
    volatile uint32_t *cfg1 = (volatile uint32_t *)(s->base + OSD_CFG1_OFF);

    *cfg0 = ((uint32_t)(y_chars & 0xFF) << 24) |
            ((uint32_t)(x_chars & 0xFF) << 16) |
            ((uint32_t)(ROM_OSD_ROWS & 0x1F) << 8) |
            (ROM_OSD_COLS & 0x3F);
    *cfg1 = ((uint32_t)(((OSD_BLUE & 7) << 4) | OSD_WHITE) << 24) |   // normal: white on blue
            ((uint32_t)(((OSD_CYAN & 7) << 4) | OSD_WHITE) << 16) |   // highlight: white on cyan
            ((uint32_t)(ROM_OSD_LAST_ROW & 0x1F) << 8) |
            (ROM_OSD_FIRST_ROW & 0x1F);

    // Enable OSD + input lock + force open. The core is held in reset
    // with no ROM, so there's nothing behind the OSD — force it visible
    // immediately so the user sees the menu and can select a ROM or
    // switch cores. force_open is a latched bit (not self-clearing) so
    // the OSD stays visible until retrodesd explicitly clears it.
    volatile uint32_t *ctrl = (volatile uint32_t *)(s->base + OSD_CTRL_OFF);
    *ctrl = OSD_CTRL_ENABLE | OSD_CTRL_INPUT_LOCK | OSD_CTRL_FORCE_OPEN;
}

static void rom_osd_draw_main(rom_session_t *s)
{
    osd_draw_ctx_t ctx = {
        .tile32 = s->tile32,
        .shadow = s->tile_shadow,
        .cols   = s->osd_cols,
        .rows   = s->osd_rows,
    };

    osd_draw_clear(&ctx, OSD_WHITE, OSD_BLUE, 0);
    osd_draw_box(&ctx, 0, 0, ROM_OSD_ROWS - 1, ROM_OSD_COLS - 1,
                  OSD_LGRAY, OSD_BLUE);
    osd_draw_hline(&ctx, 2, 0, ROM_OSD_COLS - 1, OSD_LGRAY, OSD_BLUE);

    // Title — centered
    const char *title = "RetroDE";
    int tcol = (ROM_OSD_COLS - (int)strlen(title)) / 2;
    if (tcol < 2) tcol = 2;
    osd_draw_puts(&ctx, 1, tcol, title, OSD_YELLOW, OSD_BLUE, 0);

    // Single menu item for now: "Core Select..." — triggers supervisor
    osd_draw_puts(&ctx, ROM_OSD_FIRST_ROW, 2, "Core Select...",
                   OSD_WHITE, OSD_BLUE, 0);

    // Footer hint
    osd_draw_puts(&ctx, ROM_OSD_ROWS - 2, 2, "A: select   B: close OSD",
                   OSD_LGRAY, OSD_BLUE, 0);
}

static void rom_osd_enter(void *session)
{
    rom_session_t *s = (rom_session_t *)session;
    rom_osd_setup(s);
    rom_osd_draw_main(s);
    printf("rom_simple: OSD enter\n");
}

static svr_request_t rom_osd_action(void *session, int action_row)
{
    rom_session_t *s = (rom_session_t *)session;
    (void)s;

    // For now, the only selectable row is ROM_OSD_FIRST_ROW = "Core Select..."
    if (action_row == ROM_OSD_FIRST_ROW) {
        return (svr_request_t){ .type = SVR_ENTER_SUPERVISOR };
    }

    return SVR_REQUEST_NONE;
}

static int rom_osd_back(void *session)
{
    (void)session;
    return 1;  // release to supervisor
}

static void rom_osd_scroll(void *session, int direction)
{
    (void)session; (void)direction;
}

static int rom_mount_media(void *session, const char *slot, int fd)
{
    (void)session; (void)slot; (void)fd;
    return -1;  // ROM cores don't use mount_media
}

static void rom_apply_config(void *session, const char *key, const char *value)
{
    (void)session; (void)key; (void)value;
}

static const session_visible_t *rom_get_visible(void *session)
{
    rom_session_t *s = (rom_session_t *)session;
    return &s->visible;
}

// ---------------------------------------------------------------
// Backend vtable
// ---------------------------------------------------------------
session_backend_t rom_simple_backend = {
    .name                 = "rom_simple",
    .needs_service_thread = 0,
    // Common ABI OSD register map (0x100+) — used by all new cores
    .osd_ctrl_off         = 0x100,
    .osd_status_off       = 0x104,
    .osd_trigger_off      = 0x108,
    .osd_cfg0_off         = 0x110,
    .osd_cfg1_off         = 0x114,
    .osd_tile_off         = 0x1000,
    .init                 = rom_init,
    .start                = rom_start,
    .poll                 = rom_poll,
    .stop                 = rom_stop,
    .destroy              = rom_destroy,
    .osd_enter            = rom_osd_enter,
    .osd_action           = rom_osd_action,
    .osd_back             = rom_osd_back,
    .osd_scroll           = rom_osd_scroll,
    .mount_media          = rom_mount_media,
    .apply_config         = rom_apply_config,
    .get_visible          = rom_get_visible,
    .save_state           = NULL,
    .load_state           = NULL,
};
