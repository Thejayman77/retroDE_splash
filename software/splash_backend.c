// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
// ============================================================================
// splash_backend.c — Splash/Main Menu Session Backend for retrodesd
// ============================================================================
// Minimal backend for the splash core. The splash core exists solely to
// provide HDMI output + an OSD canvas for retrodesd's supervisor menu.
// It has no CPU, no ROM, no game logic — the supervisor menu IS the UI.
//
// Key behavior:
//   - supervisor_first_boot = 1: retrodesd boots directly into the
//     supervisor core-selection menu instead of this backend's OSD.
//   - osd_enter draws a minimal "RetroDE" title with "Core Select..."
//     as the only menu item, but in practice this is never shown during
//     first boot (supervisor takes over immediately). It's visible if
//     the user presses B from the supervisor list to "return to core."
//   - osd_action on "Core Select..." returns SVR_ENTER_SUPERVISOR.
//   - osd_back returns 0 (don't release to supervisor — splash IS the
//     supervisor's home, there's nowhere "behind" it to go).
//   - No service thread, no poll, no media, no config.
// ============================================================================

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>

#include "session_backend.h"
#include "bridge_common.h"
#include "osd_draw.h"
#include "input_common.h"

// ---------------------------------------------------------------
// Session state
// ---------------------------------------------------------------
typedef struct {
    volatile uint8_t *base;
    const core_entry_t *manifest;

    // OSD tile access
    volatile uint32_t *tile32;
    uint32_t tile_shadow[1024];
    int osd_cols, osd_rows;
} splash_session_t;

#define SPLASH_OSD_COLS       40
#define SPLASH_OSD_ROWS       16
#define SPLASH_OSD_FIRST_ROW  3
#define SPLASH_OSD_LAST_ROW   3   // only one selectable item

// ---------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------

static void *splash_init(volatile uint8_t *base, const core_entry_t *entry)
{
    splash_session_t *s = calloc(1, sizeof(*s));
    if (!s) return NULL;

    s->base     = base;
    s->manifest = entry;
    s->tile32   = (volatile uint32_t *)(base + OSD_TILE_OFF);
    s->osd_cols = SPLASH_OSD_COLS;
    s->osd_rows = SPLASH_OSD_ROWS;

    printf("splash: session initialized\n");
    return s;
}

static int splash_start(void *session)
{
    splash_session_t *s = (splash_session_t *)session;

    // Configure OSD for 1080p default (scale=3, centered)
    int scale = 3;
    int cell = 8 * scale;
    int x_chars = (1920 - SPLASH_OSD_COLS * cell) / (2 * cell);
    int y_chars = (1080 - SPLASH_OSD_ROWS * cell) / (2 * cell);

    volatile uint32_t *cfg0 = (volatile uint32_t *)(s->base + OSD_CFG0_OFF);
    volatile uint32_t *cfg1 = (volatile uint32_t *)(s->base + OSD_CFG1_OFF);

    *cfg0 = ((uint32_t)(y_chars & 0xFF) << 24) |
            ((uint32_t)(x_chars & 0xFF) << 16) |
            ((uint32_t)(SPLASH_OSD_ROWS & 0x1F) << 8) |
            ((uint32_t)((scale - 2) & 0x3) << 6) |
            (SPLASH_OSD_COLS & 0x3F);
    *cfg1 = ((uint32_t)(((1 & 7) << 4) | 15) << 24) |     // normal: white on blue
            ((uint32_t)(((3 & 7) << 4) | 15) << 16) |     // highlight: white on cyan
            ((uint32_t)(SPLASH_OSD_LAST_ROW & 0x1F) << 8) |
            (SPLASH_OSD_FIRST_ROW & 0x1F);

    // Enable OSD + input_lock + force_open
    volatile uint32_t *ctrl = (volatile uint32_t *)(s->base + OSD_CTRL_OFF);
    *ctrl = OSD_CTRL_ENABLE | OSD_CTRL_INPUT_LOCK | OSD_CTRL_FORCE_OPEN;

    printf("splash: core started (OSD force-open, supervisor-first)\n");
    return 0;
}

static int splash_poll(void *session)
{
    (void)session;
    return 0;  // no-op
}

static void splash_stop(void *session)
{
    splash_session_t *s = (splash_session_t *)session;
    // Disable OSD before teardown
    volatile uint32_t *ctrl = (volatile uint32_t *)(s->base + OSD_CTRL_OFF);
    *ctrl = 0;
    printf("splash: core stopped\n");
}

static void splash_destroy(void *session)
{
    free(session);
}

// ---------------------------------------------------------------
// OSD callbacks
// ---------------------------------------------------------------
// In practice, osd_enter is called when the user presses B from the
// supervisor list to "return to core." For splash, we draw a minimal
// screen since there's no game to show — just the title and a single
// "Core Select..." item to get back to the supervisor.

static void splash_osd_enter(void *session)
{
    splash_session_t *s = (splash_session_t *)session;

    osd_draw_ctx_t ctx = {
        .tile32 = s->tile32,
        .shadow = s->tile_shadow,
        .cols   = s->osd_cols,
        .rows   = s->osd_rows,
    };

    osd_draw_clear(&ctx, OSD_WHITE, OSD_BLUE, 0);
    osd_draw_box(&ctx, 0, 0, SPLASH_OSD_ROWS - 1, SPLASH_OSD_COLS - 1,
                  OSD_LGRAY, OSD_BLUE);
    osd_draw_hline(&ctx, 2, 0, SPLASH_OSD_COLS - 1, OSD_LGRAY, OSD_BLUE);

    const char *title = "RetroDE";
    int tcol = (SPLASH_OSD_COLS - (int)strlen(title)) / 2;
    if (tcol < 2) tcol = 2;
    osd_draw_puts(&ctx, 1, tcol, title, OSD_YELLOW, OSD_BLUE, 0);

    osd_draw_puts(&ctx, SPLASH_OSD_FIRST_ROW, 2, "Core Select...",
                   OSD_WHITE, OSD_BLUE, 0);

    // No "B: back" hint — there's nowhere behind splash to go
    osd_draw_puts(&ctx, SPLASH_OSD_ROWS - 2, 2, "A: select",
                   OSD_LGRAY, OSD_BLUE, 0);

    printf("splash: OSD enter\n");
}

static svr_request_t splash_osd_action(void *session, int action_row)
{
    (void)session;

    if (action_row == SPLASH_OSD_FIRST_ROW)
        return (svr_request_t){ .type = SVR_ENTER_SUPERVISOR };

    return SVR_REQUEST_NONE;
}

static int splash_osd_back(void *session)
{
    (void)session;
    // Don't release to supervisor — splash's backend OSD is already the
    // "home" screen. Pressing B here is a no-op. The supervisor menu is
    // entered via "Core Select..." (A button), not via B.
    return 0;
}

static void splash_osd_scroll(void *session, int direction)
{
    (void)session; (void)direction;
}

static int splash_mount_media(void *session, const char *slot, int fd)
{
    (void)session; (void)slot; (void)fd;
    return -1;
}

static void splash_apply_config(void *session, const char *key, const char *value)
{
    (void)session; (void)key; (void)value;
}

static const session_visible_t *splash_get_visible(void *session)
{
    (void)session;
    return NULL;
}

// ---------------------------------------------------------------
// Backend vtable
// ---------------------------------------------------------------
session_backend_t splash_backend = {
    .name                 = "splash",
    .needs_service_thread = 0,
    .supervisor_first_boot = 1,
    // Common ABI OSD register map (0x100+)
    .osd_ctrl_off         = 0x100,
    .osd_status_off       = 0x104,
    .osd_trigger_off      = 0x108,
    .osd_cfg0_off         = 0x110,
    .osd_cfg1_off         = 0x114,
    .osd_tile_off         = 0x1000,
    .init                 = splash_init,
    .start                = splash_start,
    .poll                 = splash_poll,
    .stop                 = splash_stop,
    .destroy              = splash_destroy,
    .osd_enter            = splash_osd_enter,
    .osd_action           = splash_osd_action,
    .osd_back             = splash_osd_back,
    .osd_scroll           = splash_osd_scroll,
    .mount_media          = splash_mount_media,
    .apply_config         = splash_apply_config,
    .get_visible          = splash_get_visible,
    .save_state           = NULL,
    .load_state           = NULL,
};
