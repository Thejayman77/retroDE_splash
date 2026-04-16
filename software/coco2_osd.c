// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
// ============================================================================
// coco2_osd.c — CoCo2 OSD menu + config persistence
// ============================================================================
// Main menu (BASIC or cart), video settings submenu, cart file browser,
// and the persisted settings file at /home/terasic/cores/coco2.cfg.
//
// Modelled on ao486_osd.c but much simpler — no IDE/FDD/CD/CMOS/boot-order,
// no video resolution switching, just cart + 4 video settings.
// ============================================================================

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>
#include <errno.h>

#include "coco2_backend.h"
#include "osd_draw.h"
#include "bridge_common.h"

// ---------------------------------------------------------------
// CGA palette indices (subset — full list in ao486_backend.h)
// ---------------------------------------------------------------
#define CGA_BLACK    0
#define CGA_BLUE     1
#define CGA_CYAN     3
#define CGA_RED      4
#define CGA_BROWN    6
#define CGA_LGRAY    7
#define CGA_DGRAY    8
#define CGA_LGREEN   10
#define CGA_LCYAN    11
#define CGA_LRED     12
#define CGA_YELLOW   14
#define CGA_WHITE    15

#define ATTR(fg, bg)  (uint8_t)(((bg) & 7) << 4 | ((fg) & 0xF))

// ---------------------------------------------------------------
// Menu row constants (main menu)
// ---------------------------------------------------------------
// Row layout inside the OSD grid (rows 0..15 for 40x16 OSD):
//   0    top border
//   1    title "CoCo2"
//   2    divider
//   3..  menu items (see below)
//   14   bottom margin
//   15   bottom border
//
// Main menu rows (depend on cart loaded state):
//   BASIC mode (no cart):   3=Load Cart  4=Video  5=Reset  6=Power Off
//   Cart mode:              3=Eject Cart 4=Load Cart 5=Video 6=Reset 7=Power Off
//
// Video settings submenu:
//   3=Artifact Phase  4=Artifact Enable  5=Overscan  6=Scale Mode  7=Back
//
// Browser:
//   3..11 = file entries (BROWSER_VISIBLE=9 rows)
//   12    = (empty)
//   13    = scroll indicator
#define ROW_MAIN_LOAD_OR_EJECT  3
#define ROW_BASIC_VIDEO         4
#define ROW_BASIC_NTSC          5
#define ROW_BASIC_RESET         6
#define ROW_BASIC_POWER         7

#define ROW_CART_LOAD           4
#define ROW_CART_VIDEO          5
#define ROW_CART_NTSC           6
#define ROW_CART_RESET          7
#define ROW_CART_POWER          8

#define ROW_VIDEO_ARTIFACT_PH   3
#define ROW_VIDEO_ARTIFACT_EN   4
#define ROW_VIDEO_OVERSCAN      5
#define ROW_VIDEO_SCALE         6
#define ROW_VIDEO_BACK          7

#define ROW_NTSC_PHASE          3
#define ROW_NTSC_PARITY         4
#define ROW_NTSC_U_GAIN         5
#define ROW_NTSC_V_GAIN         6
#define ROW_NTSC_BLACK          7
#define ROW_NTSC_RESET          8
#define ROW_NTSC_BACK           9

// Step sizes used by NTSC_EDIT up/down handling. Coarse enough that a
// single autorepeat cycle crosses the range in a few seconds; fine
// enough to land on distinct visual thresholds.
#define NTSC_GAIN_STEP          4
#define NTSC_BLACK_STEP         2

#define ROW_BROWSER_FIRST       3
#define ROW_BROWSER_LAST        11

// ---------------------------------------------------------------
// Helpers — wrap osd_draw_* with a session-scoped context
// ---------------------------------------------------------------
static inline osd_draw_ctx_t coco2_draw_ctx(coco2_session_t *s)
{
    osd_draw_ctx_t ctx = {
        .tile32 = s->tile32,
        .shadow = s->tile_shadow,
        .cols   = s->osd_cols,
        .rows   = s->osd_rows,
    };
    return ctx;
}

// NOTE: these wrappers use coco2_ prefix to avoid colliding with the
// static osd_clear/osd_puts/osd_putchar/osd_box helpers already defined
// in input_common.h (pulled in transitively via bridge_common.h).
static void coco2_osd_clear(coco2_session_t *s, uint8_t fg, uint8_t bg)
{
    osd_draw_ctx_t ctx = coco2_draw_ctx(s);
    osd_draw_clear(&ctx, fg, bg, 0);
}

static void coco2_osd_puts(coco2_session_t *s, int row, int col, const char *str,
                            uint8_t fg, uint8_t bg)
{
    osd_draw_ctx_t ctx = coco2_draw_ctx(s);
    osd_draw_puts(&ctx, row, col, str, fg, bg, 0);
}

static void coco2_osd_putchar(coco2_session_t *s, int row, int col, int ch,
                               uint8_t fg, uint8_t bg)
{
    osd_draw_ctx_t ctx = coco2_draw_ctx(s);
    osd_draw_putchar(&ctx, row, col, ch, fg, bg, 0);
}

static void coco2_osd_box(coco2_session_t *s, int r1, int c1, int r2, int c2,
                           uint8_t fg, uint8_t bg)
{
    osd_draw_ctx_t ctx = coco2_draw_ctx(s);
    osd_draw_box(&ctx, r1, c1, r2, c2, fg, bg);
}

static void coco2_osd_hline(coco2_session_t *s, int row, int c1, int c2,
                             uint8_t fg, uint8_t bg)
{
    osd_draw_ctx_t ctx = coco2_draw_ctx(s);
    osd_draw_hline(&ctx, row, c1, c2, fg, bg);
}

// Update the FSM's cursor clamp range (CFG1[4:0]=first_row, [12:8]=last_row).
// Called every time the active menu's row set changes (state transition OR
// browser file-count change) so osd_menu_fsm.sv stops clamping the cursor
// against the stale "initial" range and the cursor can't scroll past the
// last populated entry.
// Attribute bytes in the upper half of CFG1 are preserved — we only rewrite
// the range fields here. The attrs were set once by coco2_osd_apply_regs().
static void coco2_osd_set_fsm_range(coco2_session_t *s, int first_row, int last_row)
{
    volatile uint32_t *cfg1 = (volatile uint32_t *)(s->base + COCO2_OSD_CFG1_OFF);
    uint32_t v = *cfg1;
    v &= 0xFFFF0000u;                                  // preserve attrs
    v |= ((uint32_t)(last_row  & 0x1F) << 8)
       |  (uint32_t)(first_row & 0x1F);
    *cfg1 = v;
    dmb();
}

static const char *basename_ptr(const char *path)
{
    const char *p = strrchr(path, '/');
    return p ? p + 1 : path;
}

// ---------------------------------------------------------------
// OSD register re-apply — CFG0, CFG1, CTRL from static geometry
// ---------------------------------------------------------------
// Shared between coco2_osd_init() (one-shot at start) and
// coco2_osd_enter_cb() (every OSD open). Re-seeding on every enter
// is cheap insurance: if the bridge was ever re-reset without the
// backend being restarted, the hardware registers would fall back
// to whatever the bridge's reset defaults are. The CoCo2 bridge
// seeds sane geometry in its reset block (see coco2_hps_bridge.sv),
// but we still want the backend to be authoritative for CFG values.
void coco2_osd_apply_regs(coco2_session_t *s)
{
    volatile uint32_t *cfg0 = (volatile uint32_t *)(s->base + COCO2_OSD_CFG0_OFF);
    volatile uint32_t *cfg1 = (volatile uint32_t *)(s->base + COCO2_OSD_CFG1_OFF);
    volatile uint32_t *ctrl = (volatile uint32_t *)(s->base + COCO2_OSD_CTRL_OFF);

    // CFG0 layout: [31:24]=origin_y_chars, [23:16]=origin_x_chars,
    //              [12:8]=rows, [5:0]=cols
    // NOTE: bits [7:6] are reserved — the CoCo2 top-level hardcodes
    // osd_scale=3'd2 and does not wire these bits. Do not pack a
    // scale_enc field here; it would create silent contract drift.
    *cfg0 = ((uint32_t)(COCO2_OSD_ORIGIN_Y_CHARS & 0xFF) << 24) |
            ((uint32_t)(COCO2_OSD_ORIGIN_X_CHARS & 0xFF) << 16) |
            ((uint32_t)(COCO2_OSD_ROWS & 0x1F) << 8) |
            (COCO2_OSD_COLS & 0x3F);

    // CFG1 layout: [31:24]=normal_attr, [23:16]=cursor_attr,
    //              [12:8]=last_row, [4:0]=first_row
    *cfg1 = ((uint32_t)COCO2_OSD_ATTR_NORMAL << 24) |
            ((uint32_t)COCO2_OSD_ATTR_CURSOR << 16) |
            ((uint32_t)(COCO2_OSD_LAST_ROW & 0x1F) << 8) |
            (COCO2_OSD_FIRST_ROW & 0x1F);

    // Enable OSD + input lock
    *ctrl = COCO2_OSD_CTRL_ENABLE | COCO2_OSD_CTRL_INPUT_LOCK;
    dmb();
}

// ---------------------------------------------------------------
// OSD init — sets up tile pointer, CFG0/CFG1 and paints main menu
// ---------------------------------------------------------------
void coco2_osd_init(coco2_session_t *s)
{
    s->tile32 = (volatile uint32_t *)(s->base + COCO2_OSD_TILE_OFF);
    s->osd_cols = COCO2_OSD_COLS;
    s->osd_rows = COCO2_OSD_ROWS;

    coco2_osd_apply_regs(s);

    s->osd_state = COCO2_OSD_MAIN;
    coco2_osd_draw_main_menu(s);
}

// ---------------------------------------------------------------
// Draw common title bar
// ---------------------------------------------------------------
static void draw_title(coco2_session_t *s, const char *title)
{
    uint8_t fg = CGA_WHITE, bg = CGA_BLUE, border = CGA_LGRAY;

    coco2_osd_clear(s, fg, bg);
    coco2_osd_box(s, 0, 0, s->osd_rows - 1, s->osd_cols - 1, border, bg);
    coco2_osd_hline(s, 2, 0, s->osd_cols - 1, border, bg);

    int title_len = (int)strlen(title);
    int title_col = (s->osd_cols - title_len) / 2;
    coco2_osd_puts(s, 1, title_col, title, CGA_YELLOW, bg);
}

// ---------------------------------------------------------------
// Main menu
// ---------------------------------------------------------------
void coco2_osd_draw_main_menu(coco2_session_t *s)
{
    draw_title(s, "CoCo2");

    uint8_t bg = CGA_BLUE;
    int cart_loaded = (s->core_state == COCO2_CORE_RUNNING_CART);

    // Clamp cursor to populated rows only. Cart mode has 5 entries (3..7);
    // BASIC mode has 4 entries (3..6). Without this, the FSM's
    // menu_last_row defaults to 14 and the cursor highlight marches through
    // empty rows.
    coco2_osd_set_fsm_range(s, ROW_MAIN_LOAD_OR_EJECT,
                            cart_loaded ? ROW_CART_POWER : ROW_BASIC_POWER);

    if (cart_loaded) {
        // Show cart name on row 3 as "Eject Cart: foo.ccc"
        char eject_line[48];
        snprintf(eject_line, sizeof(eject_line), "Eject: %s",
                 basename_ptr(s->current_cart));
        // Truncate if too long
        if ((int)strlen(eject_line) > s->osd_cols - 4)
            eject_line[s->osd_cols - 4] = '\0';
        coco2_osd_puts(s, ROW_MAIN_LOAD_OR_EJECT, 2, eject_line, CGA_WHITE, bg);

        coco2_osd_puts(s, ROW_CART_LOAD,  2, "Load Cart...",  CGA_WHITE,  bg);
        coco2_osd_puts(s, ROW_CART_VIDEO, 2, "Video Settings", CGA_WHITE, bg);
        coco2_osd_puts(s, ROW_CART_NTSC,  2, "NTSC Tuning...", CGA_WHITE, bg);
        coco2_osd_puts(s, ROW_CART_RESET, 2, "Reset",         CGA_WHITE,  bg);
        coco2_osd_puts(s, ROW_CART_POWER, 2, "Power Off",     CGA_LRED,   bg);
    } else {
        coco2_osd_puts(s, ROW_MAIN_LOAD_OR_EJECT, 2, "Load Cart...",    CGA_WHITE, bg);
        coco2_osd_puts(s, ROW_BASIC_VIDEO,        2, "Video Settings",  CGA_WHITE, bg);
        coco2_osd_puts(s, ROW_BASIC_NTSC,         2, "NTSC Tuning...",  CGA_WHITE, bg);
        coco2_osd_puts(s, ROW_BASIC_RESET,        2, "Reset",           CGA_WHITE, bg);
        coco2_osd_puts(s, ROW_BASIC_POWER,        2, "Power Off",       CGA_LRED,  bg);

        if (s->last_cart[0] != '\0') {
            char hint[48];
            snprintf(hint, sizeof(hint), "Last: %s",
                     basename_ptr(s->last_cart));
            if ((int)strlen(hint) > s->osd_cols - 4)
                hint[s->osd_cols - 4] = '\0';
            coco2_osd_puts(s, s->osd_rows - 2, 2, hint, CGA_DGRAY, bg);
        }
    }
}

// ---------------------------------------------------------------
// Video settings submenu
// ---------------------------------------------------------------
static const char *scale_name(int mode)
{
    switch (mode) {
    case 0:  return "Integer";
    case 1:  return "Fit";
    case 2:  return "Full";
    default: return "?";
    }
}

void coco2_osd_draw_video_menu(coco2_session_t *s)
{
    draw_title(s, "Video Settings");

    // Video menu has 5 entries: ARTIFACT_PH(3), ARTIFACT_EN(4),
    // OVERSCAN(5), SCALE(6), BACK(7).
    coco2_osd_set_fsm_range(s, ROW_VIDEO_ARTIFACT_PH, ROW_VIDEO_BACK);

    uint8_t bg = CGA_BLUE, fg = CGA_WHITE, val = CGA_LCYAN;
    char buf[48];

    snprintf(buf, sizeof(buf), "Artifact Phase:  %s",
             s->cfg_artifact_phase ? "Reverse" : "Normal");
    coco2_osd_puts(s, ROW_VIDEO_ARTIFACT_PH, 2, buf, fg, bg);

    snprintf(buf, sizeof(buf), "Artifact Enable: %s",
             s->cfg_artifact_enable ? "On" : "Off");
    coco2_osd_puts(s, ROW_VIDEO_ARTIFACT_EN, 2, buf, fg, bg);

    snprintf(buf, sizeof(buf), "Overscan:        %s",
             s->cfg_overscan ? "Visible" : "Hidden");
    coco2_osd_puts(s, ROW_VIDEO_OVERSCAN, 2, buf, fg, bg);

    snprintf(buf, sizeof(buf), "Scale Mode:      %s",
             scale_name(s->cfg_scale_mode));
    coco2_osd_puts(s, ROW_VIDEO_SCALE, 2, buf, fg, bg);

    coco2_osd_puts(s, ROW_VIDEO_BACK, 2, "Back", CGA_YELLOW, bg);

    (void)val;
}

// ---------------------------------------------------------------
// NTSC tuning submenu
// ---------------------------------------------------------------
// Two display flavours, same rows, distinguished by cursor behaviour:
//   COCO2_OSD_NTSC      — cursor scrolls between rows; A enters edit mode.
//   COCO2_OSD_NTSC_EDIT — cursor is locked to ntsc_edit_row; UP/DOWN in the
//                         FSM become SCROLL_UP/SCROLL_DOWN edge pulses
//                         (because first==last), which coco2_osd_handle_scroll
//                         routes to the per-row adjuster for live preview.
// In edit mode the active row is rendered with a highlight colour so the
// user can tell at a glance which mode they're in.
void coco2_osd_draw_ntsc_menu(coco2_session_t *s)
{
    draw_title(s, "NTSC Tuning");

    int editing = (s->osd_state == COCO2_OSD_NTSC_EDIT);
    if (editing) {
        coco2_osd_set_fsm_range(s, s->ntsc_edit_row, s->ntsc_edit_row);
    } else {
        coco2_osd_set_fsm_range(s, ROW_NTSC_PHASE, ROW_NTSC_BACK);
    }

    uint8_t bg = CGA_BLUE;
    uint8_t fg = CGA_WHITE;
    uint8_t edit_fg = CGA_LGREEN;
    char buf[48];

    int r;

    r = ROW_NTSC_PHASE;
    snprintf(buf, sizeof(buf), "Phase Offset:   %d", s->cfg_ntsc_phase);
    coco2_osd_puts(s, r, 2, buf,
                   (editing && s->ntsc_edit_row == r) ? edit_fg : fg, bg);

    r = ROW_NTSC_PARITY;
    snprintf(buf, sizeof(buf), "Line Parity:    %s",
             s->cfg_ntsc_parity ? "On" : "Off");
    coco2_osd_puts(s, r, 2, buf,
                   (editing && s->ntsc_edit_row == r) ? edit_fg : fg, bg);

    r = ROW_NTSC_U_GAIN;
    snprintf(buf, sizeof(buf), "U Gain (blue):  %3d", s->cfg_ntsc_u_gain);
    coco2_osd_puts(s, r, 2, buf,
                   (editing && s->ntsc_edit_row == r) ? edit_fg : fg, bg);

    r = ROW_NTSC_V_GAIN;
    snprintf(buf, sizeof(buf), "V Gain (red):   %3d", s->cfg_ntsc_v_gain);
    coco2_osd_puts(s, r, 2, buf,
                   (editing && s->ntsc_edit_row == r) ? edit_fg : fg, bg);

    r = ROW_NTSC_BLACK;
    snprintf(buf, sizeof(buf), "Black Floor:    %3d", s->cfg_ntsc_black_floor);
    coco2_osd_puts(s, r, 2, buf,
                   (editing && s->ntsc_edit_row == r) ? edit_fg : fg, bg);

    coco2_osd_puts(s, ROW_NTSC_RESET, 2, "Reset to Defaults", fg, bg);
    coco2_osd_puts(s, ROW_NTSC_BACK,  2, "Back",              CGA_YELLOW, bg);
}

// Apply one step of adjustment to the currently-edited row. Direction
// is -1 (UP/decrement) or +1 (DOWN/increment). Wrap-around keeps the
// user on the menu without having to scroll all the way back.
static void coco2_osd_ntsc_adjust(coco2_session_t *s, int direction)
{
    int step = (direction > 0) ? +1 : -1;

    switch (s->ntsc_edit_row) {
    case ROW_NTSC_PHASE:
        s->cfg_ntsc_phase = (s->cfg_ntsc_phase + 4 + step) & 0x3;
        break;
    case ROW_NTSC_PARITY:
        s->cfg_ntsc_parity ^= 1;
        break;
    case ROW_NTSC_U_GAIN: {
        int v = s->cfg_ntsc_u_gain + step * NTSC_GAIN_STEP;
        if (v < 0)   v = 0;
        if (v > 255) v = 255;
        s->cfg_ntsc_u_gain = v;
        break;
    }
    case ROW_NTSC_V_GAIN: {
        int v = s->cfg_ntsc_v_gain + step * NTSC_GAIN_STEP;
        if (v < 0)   v = 0;
        if (v > 255) v = 255;
        s->cfg_ntsc_v_gain = v;
        break;
    }
    case ROW_NTSC_BLACK: {
        int v = s->cfg_ntsc_black_floor + step * NTSC_BLACK_STEP;
        if (v < 0)   v = 0;
        if (v > 255) v = 255;
        s->cfg_ntsc_black_floor = v;
        break;
    }
    default:
        return;
    }

    coco2_apply_ntsc_tune(s);
    coco2_osd_draw_ntsc_menu(s);
}

static void coco2_osd_ntsc_reset_defaults(coco2_session_t *s)
{
    s->cfg_ntsc_phase       = COCO2_DEFAULT_NTSC_PHASE;
    s->cfg_ntsc_parity      = COCO2_DEFAULT_NTSC_PARITY;
    s->cfg_ntsc_u_gain      = COCO2_DEFAULT_NTSC_U_GAIN;
    s->cfg_ntsc_v_gain      = COCO2_DEFAULT_NTSC_V_GAIN;
    s->cfg_ntsc_black_floor = COCO2_DEFAULT_NTSC_BLACK;
    coco2_apply_ntsc_tune(s);
}

// ---------------------------------------------------------------
// File browser
// ---------------------------------------------------------------
static int has_cart_extension(const char *name)
{
    const char *dot = strrchr(name, '.');
    if (!dot) return 0;
    if (strcasecmp(dot, ".ccc") == 0) return 1;
    if (strcasecmp(dot, ".rom") == 0) return 1;
    return 0;
}

static int browser_cmp(const void *a, const void *b)
{
    // Directories first, then files, both alphabetically.
    // We encode the bit in the first char of a dup — cheap but ugly.
    const char *sa = (const char *)a;
    const char *sb = (const char *)b;
    return strcasecmp(sa, sb);
}

static void scan_browse_dir(coco2_session_t *s)
{
    s->file_count = 0;

    DIR *dir = opendir(s->browse_dir);
    if (!dir) {
        fprintf(stderr, "coco2: opendir('%s') failed: %s\n",
                s->browse_dir, strerror(errno));
        return;
    }

    // Add ".." entry unless we're at the rom_dir root
    if (strcmp(s->browse_dir, s->rom_dir) != 0 &&
        s->file_count < COCO2_MAX_FILES) {
        strncpy(s->files[s->file_count], "..",
                COCO2_MAX_FNAME_LEN - 1);
        s->file_is_dir[s->file_count] = 1;
        s->file_count++;
    }

    struct dirent *ent;
    // Two passes: directories first, then files.
    for (int pass = 0; pass < 2; pass++) {
        rewinddir(dir);
        while ((ent = readdir(dir)) != NULL && s->file_count < COCO2_MAX_FILES) {
            if (ent->d_name[0] == '.') continue;  // hidden + . + ..

            char full[1024];
            snprintf(full, sizeof(full), "%s/%s", s->browse_dir, ent->d_name);

            struct stat st;
            if (stat(full, &st) != 0) continue;

            int is_dir = S_ISDIR(st.st_mode);
            if (pass == 0 && !is_dir) continue;
            if (pass == 1 &&  is_dir) continue;
            if (!is_dir && !has_cart_extension(ent->d_name)) continue;

            strncpy(s->files[s->file_count], ent->d_name,
                    COCO2_MAX_FNAME_LEN - 1);
            s->files[s->file_count][COCO2_MAX_FNAME_LEN - 1] = '\0';
            s->file_is_dir[s->file_count] = is_dir;
            s->file_count++;
        }

        // Sort each pass independently
        // Simple bubble sort — file_count is small enough
        int start = (pass == 0) ? 0 : 0;  // keeping both passes re-sorted
        (void)start;
    }
    closedir(dir);

    // Sort files alphabetically (within each pass — directories stay
    // grouped at the top because pass 0 added them first).
    int dirs_end = 0;
    while (dirs_end < s->file_count && s->file_is_dir[dirs_end]) dirs_end++;
    qsort(s->files[0], dirs_end, sizeof(s->files[0]), browser_cmp);
    qsort(s->files[dirs_end], s->file_count - dirs_end,
          sizeof(s->files[0]), browser_cmp);

    s->file_scroll = 0;
}

void coco2_osd_draw_browser(coco2_session_t *s)
{
    draw_title(s, "Load Cart");

    uint8_t bg = CGA_BLUE;

    if (s->file_count == 0) {
        // Empty dir: no selectable rows. Clamp the cursor to ROW_BROWSER_FIRST
        // on both ends so it can't scroll anywhere (B still works via act_back).
        coco2_osd_set_fsm_range(s, ROW_BROWSER_FIRST, ROW_BROWSER_FIRST);
        coco2_osd_puts(s, 4, 2, "(no cart ROMs in this dir)", CGA_DGRAY, bg);
        coco2_osd_puts(s, 6, 2, s->browse_dir,                CGA_DGRAY, bg);
        return;
    }

    int visible = ROW_BROWSER_LAST - ROW_BROWSER_FIRST + 1;

    // Clamp last_row to the actual number of populated rows on screen.
    // When file_count < visible, only the first file_count rows are drawn;
    // when file_count >= visible, all `visible` rows are filled (scroll via
    // act_scroll_down/up events at the edges).
    int populated = (s->file_count < visible) ? s->file_count : visible;
    coco2_osd_set_fsm_range(s, ROW_BROWSER_FIRST,
                            ROW_BROWSER_FIRST + populated - 1);
    for (int i = 0; i < visible; i++) {
        int idx = s->file_scroll + i;
        if (idx >= s->file_count) break;

        char line[48];
        if (s->file_is_dir[idx]) {
            snprintf(line, sizeof(line), "[%s]", s->files[idx]);
        } else {
            snprintf(line, sizeof(line), "%s", s->files[idx]);
        }
        if ((int)strlen(line) > s->osd_cols - 4)
            line[s->osd_cols - 4] = '\0';

        uint8_t fg = s->file_is_dir[idx] ? CGA_YELLOW : CGA_WHITE;
        coco2_osd_puts(s, ROW_BROWSER_FIRST + i, 2, line, fg, bg);
    }

    // Scroll indicator on the last row
    if (s->file_count > visible) {
        char hint[32];
        snprintf(hint, sizeof(hint), "%d/%d",
                 s->file_scroll + 1, s->file_count);
        coco2_osd_puts(s, s->osd_rows - 2, 2, hint, CGA_DGRAY, bg);
    }
}

// ---------------------------------------------------------------
// Scroll handler
// ---------------------------------------------------------------
void coco2_osd_handle_scroll(coco2_session_t *s, int direction)
{
    if (s->osd_state == COCO2_OSD_BROWSER) {
        int visible = ROW_BROWSER_LAST - ROW_BROWSER_FIRST + 1;
        if (s->file_count <= visible) return;

        if (direction > 0) {
            if (s->file_scroll + visible < s->file_count)
                s->file_scroll++;
        } else {
            if (s->file_scroll > 0)
                s->file_scroll--;
        }
        coco2_osd_draw_browser(s);
        return;
    }

    // In NTSC_EDIT the FSM range is collapsed to a single row, which
    // makes every UP/DOWN press produce a SCROLL_UP/SCROLL_DOWN trigger
    // that lands here. That's how we get value-adjust input without an
    // RTL-side LEFT/RIGHT path.
    if (s->osd_state == COCO2_OSD_NTSC_EDIT) {
        coco2_osd_ntsc_adjust(s, direction);
        return;
    }
}

// ---------------------------------------------------------------
// Action handler — called on A-button press at a given row
// ---------------------------------------------------------------
svr_request_t coco2_osd_handle_action(coco2_session_t *s, int action_row)
{
    svr_request_t noop = SVR_REQUEST_NONE;
    int cart_loaded = (s->core_state == COCO2_CORE_RUNNING_CART);

    switch (s->osd_state) {
    case COCO2_OSD_MAIN:
        if (cart_loaded) {
            switch (action_row) {
            case ROW_MAIN_LOAD_OR_EJECT:  // Eject
                coco2_cart_eject(s);
                coco2_osd_draw_main_menu(s);
                return noop;
            case ROW_CART_LOAD:
                s->osd_state = COCO2_OSD_BROWSER;
                strncpy(s->browse_dir, s->rom_dir, sizeof(s->browse_dir) - 1);
                scan_browse_dir(s);
                coco2_osd_draw_browser(s);
                return noop;
            case ROW_CART_VIDEO:
                s->osd_state = COCO2_OSD_VIDEO;
                coco2_osd_draw_video_menu(s);
                return noop;
            case ROW_CART_NTSC:
                s->osd_state = COCO2_OSD_NTSC;
                coco2_osd_draw_ntsc_menu(s);
                return noop;
            case ROW_CART_RESET: {
                // Re-run boot sequence with current cart (or bare BASIC)
                const char *cart = (s->current_cart[0] != '\0')
                                   ? s->current_cart : NULL;
                coco2_cart_load(s, cart);
                return noop;
            }
            case ROW_CART_POWER: {
                svr_request_t req = { .type = SVR_ENTER_SUPERVISOR };
                return req;
            }
            }
        } else {
            switch (action_row) {
            case ROW_MAIN_LOAD_OR_EJECT:  // Load Cart...
                s->osd_state = COCO2_OSD_BROWSER;
                strncpy(s->browse_dir, s->rom_dir, sizeof(s->browse_dir) - 1);
                scan_browse_dir(s);
                coco2_osd_draw_browser(s);
                return noop;
            case ROW_BASIC_VIDEO:
                s->osd_state = COCO2_OSD_VIDEO;
                coco2_osd_draw_video_menu(s);
                return noop;
            case ROW_BASIC_NTSC:
                s->osd_state = COCO2_OSD_NTSC;
                coco2_osd_draw_ntsc_menu(s);
                return noop;
            case ROW_BASIC_RESET:
                coco2_cart_load(s, NULL);
                return noop;
            case ROW_BASIC_POWER: {
                svr_request_t req = { .type = SVR_ENTER_SUPERVISOR };
                return req;
            }
            }
        }
        break;

    case COCO2_OSD_VIDEO:
        switch (action_row) {
        case ROW_VIDEO_ARTIFACT_PH:
            s->cfg_artifact_phase ^= 1;
            coco2_apply_machine_cfg(s);
            coco2_osd_save_config(s);
            coco2_osd_draw_video_menu(s);
            return noop;
        case ROW_VIDEO_ARTIFACT_EN:
            s->cfg_artifact_enable ^= 1;
            coco2_apply_machine_cfg(s);
            coco2_osd_save_config(s);
            coco2_osd_draw_video_menu(s);
            return noop;
        case ROW_VIDEO_OVERSCAN:
            s->cfg_overscan ^= 1;
            coco2_apply_machine_cfg(s);
            coco2_osd_save_config(s);
            coco2_osd_draw_video_menu(s);
            return noop;
        case ROW_VIDEO_SCALE:
            s->cfg_scale_mode = (s->cfg_scale_mode + 1) % 3;
            coco2_apply_machine_cfg(s);
            coco2_osd_save_config(s);
            coco2_osd_draw_video_menu(s);
            return noop;
        case ROW_VIDEO_BACK:
            s->osd_state = COCO2_OSD_MAIN;
            coco2_osd_draw_main_menu(s);
            return noop;
        }
        break;

    case COCO2_OSD_NTSC:
        switch (action_row) {
        case ROW_NTSC_PHASE:
        case ROW_NTSC_PARITY:
        case ROW_NTSC_U_GAIN:
        case ROW_NTSC_V_GAIN:
        case ROW_NTSC_BLACK:
            s->osd_state     = COCO2_OSD_NTSC_EDIT;
            s->ntsc_edit_row = action_row;
            coco2_osd_draw_ntsc_menu(s);
            return noop;
        case ROW_NTSC_RESET:
            coco2_osd_ntsc_reset_defaults(s);
            coco2_osd_save_config(s);
            coco2_osd_draw_ntsc_menu(s);
            return noop;
        case ROW_NTSC_BACK:
            coco2_osd_save_config(s);
            s->osd_state = COCO2_OSD_MAIN;
            coco2_osd_draw_main_menu(s);
            return noop;
        }
        break;

    case COCO2_OSD_NTSC_EDIT:
        // A press in edit mode = commit + leave edit. Value is already
        // applied live by coco2_osd_ntsc_adjust().
        s->osd_state = COCO2_OSD_NTSC;
        coco2_osd_save_config(s);
        coco2_osd_draw_ntsc_menu(s);
        return noop;

    case COCO2_OSD_BROWSER: {
        int idx = s->file_scroll + (action_row - ROW_BROWSER_FIRST);
        if (idx < 0 || idx >= s->file_count)
            return noop;

        if (s->file_is_dir[idx]) {
            // Navigate into / up
            if (strcmp(s->files[idx], "..") == 0) {
                char *slash = strrchr(s->browse_dir, '/');
                if (slash && slash != s->browse_dir) *slash = '\0';
            } else {
                size_t used = strlen(s->browse_dir);
                snprintf(s->browse_dir + used, sizeof(s->browse_dir) - used,
                         "/%s", s->files[idx]);
            }
            scan_browse_dir(s);
            coco2_osd_draw_browser(s);
        } else {
            char full[1024];
            snprintf(full, sizeof(full), "%s/%s",
                     s->browse_dir, s->files[idx]);
            if (coco2_cart_load(s, full) == 0) {
                coco2_osd_save_config(s);  // last_cart updated
                s->osd_state = COCO2_OSD_MAIN;
                coco2_osd_draw_main_menu(s);

                // Close the OSD so the game is visible.
                //
                // FORCE_CLOSE is LEVEL-triggered in osd_menu_fsm.sv — if
                // we leave bit 3 set, the FSM holds osd_active=0 forever
                // and every subsequent F12/combo press is ignored. We
                // must PULSE force_close: set it, wait a beat, clear it.
                // Mirror rom_simple_backend.c:rom_osd_close() exactly.
                //
                // Also wait for A-button release before closing — the A
                // press that just selected this cart would otherwise leak
                // into the cart's first input frame.
                volatile uint32_t *raw =
                    (volatile uint32_t *)(s->base + JOY0_RAW_OFF);
                for (int i = 0; i < 500; i++) {
                    uint32_t btn = *raw;
                    int a_held = (btn >> 9) & 1;
                    int b_held = (btn >> 7) & 1;
                    if (!a_held && !b_held) break;
                    usleep(1000);
                }

                volatile uint32_t *ctrl =
                    (volatile uint32_t *)(s->base + COCO2_OSD_CTRL_OFF);
                *ctrl = COCO2_OSD_CTRL_ENABLE | COCO2_OSD_CTRL_INPUT_LOCK
                      | COCO2_OSD_CTRL_FORCE_CLOSE;
                dmb();
                usleep(1000);
                *ctrl = COCO2_OSD_CTRL_ENABLE | COCO2_OSD_CTRL_INPUT_LOCK;
                dmb();
            }
        }
        return noop;
    }
    }

    return noop;
}

// ---------------------------------------------------------------
// Back handler — B button
// ---------------------------------------------------------------
int coco2_osd_handle_back(coco2_session_t *s)
{
    switch (s->osd_state) {
    case COCO2_OSD_MAIN:
        // At the top level — release OSD to supervisor
        return 1;
    case COCO2_OSD_VIDEO:
        s->osd_state = COCO2_OSD_MAIN;
        coco2_osd_draw_main_menu(s);
        return 0;
    case COCO2_OSD_NTSC:
        coco2_osd_save_config(s);
        s->osd_state = COCO2_OSD_MAIN;
        coco2_osd_draw_main_menu(s);
        return 0;
    case COCO2_OSD_NTSC_EDIT:
        // B exits edit mode back to NTSC row navigation. Values already
        // applied live; persistence happens when the user backs all the
        // way out of the NTSC submenu.
        s->osd_state = COCO2_OSD_NTSC;
        coco2_osd_draw_ntsc_menu(s);
        return 0;
    case COCO2_OSD_BROWSER:
        s->osd_state = COCO2_OSD_MAIN;
        coco2_osd_draw_main_menu(s);
        return 0;
    }
    return 0;
}

// ---------------------------------------------------------------
// Config file I/O
// ---------------------------------------------------------------
void coco2_osd_load_config(coco2_session_t *s)
{
    // Defaults first
    s->cfg_artifact_phase  = COCO2_DEFAULT_ARTIFACT_PHASE;
    s->cfg_artifact_enable = COCO2_DEFAULT_ARTIFACT_ENABLE;
    s->cfg_overscan        = COCO2_DEFAULT_OVERSCAN;
    s->cfg_scale_mode      = COCO2_DEFAULT_SCALE_MODE;
    s->cfg_ntsc_phase        = COCO2_DEFAULT_NTSC_PHASE;
    s->cfg_ntsc_parity       = COCO2_DEFAULT_NTSC_PARITY;
    s->cfg_ntsc_u_gain       = COCO2_DEFAULT_NTSC_U_GAIN;
    s->cfg_ntsc_v_gain       = COCO2_DEFAULT_NTSC_V_GAIN;
    s->cfg_ntsc_black_floor  = COCO2_DEFAULT_NTSC_BLACK;
    s->ntsc_edit_row         = 0;
    s->last_cart[0]        = '\0';

    FILE *fp = fopen(COCO2_CONFIG_PATH, "r");
    if (!fp) {
        printf("coco2: no config file at %s, using defaults\n",
               COCO2_CONFIG_PATH);
        return;
    }

    char line[1024];
    while (fgets(line, sizeof(line), fp)) {
        // Trim
        int len = (int)strlen(line);
        while (len > 0 && (line[len-1] == '\n' || line[len-1] == '\r'
                        || line[len-1] == ' ' || line[len-1] == '\t'))
            line[--len] = '\0';
        if (len == 0 || line[0] == '#') continue;

        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        const char *key = line;
        const char *val = eq + 1;

        if      (strcmp(key, "artifact_phase")  == 0) s->cfg_artifact_phase  = atoi(val);
        else if (strcmp(key, "artifact_enable") == 0) s->cfg_artifact_enable = atoi(val);
        else if (strcmp(key, "overscan")        == 0) s->cfg_overscan        = atoi(val);
        else if (strcmp(key, "scale_mode")      == 0) {
            int m = atoi(val);
            if (m < 0 || m > 2) m = 0;
            s->cfg_scale_mode = m;
        }
        else if (strcmp(key, "ntsc_phase") == 0) {
            int v = atoi(val);
            s->cfg_ntsc_phase = v & 0x3;
        }
        else if (strcmp(key, "ntsc_parity") == 0) {
            s->cfg_ntsc_parity = atoi(val) ? 1 : 0;
        }
        else if (strcmp(key, "ntsc_u_gain") == 0) {
            int v = atoi(val);
            if (v < 0) v = 0; if (v > 255) v = 255;
            s->cfg_ntsc_u_gain = v;
        }
        else if (strcmp(key, "ntsc_v_gain") == 0) {
            int v = atoi(val);
            if (v < 0) v = 0; if (v > 255) v = 255;
            s->cfg_ntsc_v_gain = v;
        }
        else if (strcmp(key, "ntsc_black_floor") == 0) {
            int v = atoi(val);
            if (v < 0) v = 0; if (v > 255) v = 255;
            s->cfg_ntsc_black_floor = v;
        }
        else if (strcmp(key, "last_cart") == 0) {
            strncpy(s->last_cart, val, sizeof(s->last_cart) - 1);
            s->last_cart[sizeof(s->last_cart) - 1] = '\0';
        }
    }
    fclose(fp);

    printf("coco2: loaded config: artifact=%s (%s phase) overscan=%s scale=%s\n",
           s->cfg_artifact_enable ? "on" : "off",
           s->cfg_artifact_phase ? "reverse" : "normal",
           s->cfg_overscan ? "visible" : "hidden",
           scale_name(s->cfg_scale_mode));
}

void coco2_osd_save_config(coco2_session_t *s)
{
    FILE *fp = fopen(COCO2_CONFIG_PATH, "w");
    if (!fp) {
        fprintf(stderr, "coco2: cannot write %s: %s\n",
                COCO2_CONFIG_PATH, strerror(errno));
        return;
    }

    fprintf(fp, "# CoCo2 persistent settings (written by retrodesd)\n");
    fprintf(fp, "artifact_phase=%d\n",  s->cfg_artifact_phase);
    fprintf(fp, "artifact_enable=%d\n", s->cfg_artifact_enable);
    fprintf(fp, "overscan=%d\n",        s->cfg_overscan);
    fprintf(fp, "scale_mode=%d\n",      s->cfg_scale_mode);
    fprintf(fp, "ntsc_phase=%d\n",       s->cfg_ntsc_phase);
    fprintf(fp, "ntsc_parity=%d\n",      s->cfg_ntsc_parity);
    fprintf(fp, "ntsc_u_gain=%d\n",      s->cfg_ntsc_u_gain);
    fprintf(fp, "ntsc_v_gain=%d\n",      s->cfg_ntsc_v_gain);
    fprintf(fp, "ntsc_black_floor=%d\n", s->cfg_ntsc_black_floor);
    // last_cart is metadata only — never auto-loaded on boot, but the OSD
    // uses it to show a "last loaded" hint on the main menu.
    fprintf(fp, "last_cart=%s\n",       s->last_cart);
    fclose(fp);
}
