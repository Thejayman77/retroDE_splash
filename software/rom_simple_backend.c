// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
#define _GNU_SOURCE
// ============================================================================
// rom_simple_backend.c — Generic ROM-Based Session Backend for retrodesd
// ============================================================================
// Handles simple load-and-go cores (NES, Game Boy, Atari 2600, etc.)
// that load a ROM into the bridge staging window and run.
//
// Threading: needs_service_thread = 0 (inline poll, no real-time servicing)
// OSD: ROM file browser + in-game menu (Core Select, Reset, SRAM save/load)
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
#include <dirent.h>
#include <time.h>
#include <sys/stat.h>

#include "session_backend.h"
#include "bridge_common.h"
#include "core_adapter.h"
#include "osd_draw.h"
#include "input_common.h"
#include "save_helpers.h"

// ---------------------------------------------------------------
// Constants
// ---------------------------------------------------------------
#define ROM_OSD_COLS       40
#define ROM_OSD_ROWS       16
#define ROM_OSD_FIRST_ROW  3      // first selectable row (below title + divider)
#define BROWSER_VISIBLE    (ROM_OSD_ROWS - 5)  // rows 3..11 = 9 visible entries
#define MAX_FILES          256
#define MAX_FNAME_LEN      256
#define DEFAULT_ROM_DIR    "/home/terasic/roms"

// ---------------------------------------------------------------
// OSD states
// ---------------------------------------------------------------
typedef enum {
    ROM_OSD_BROWSER,        // file browser
    ROM_OSD_MAIN_MENU,      // main menu (ROM loaded or not)
    ROM_OSD_SAVE_SELECT,    // save state slot picker
    ROM_OSD_SAVE_CONFIRM,   // confirm overwrite of occupied save slot
    ROM_OSD_LOAD_SELECT,    // load state slot picker
    ROM_OSD_VIDEO,          // video settings submenu
    ROM_OSD_INPUT,          // input settings submenu
    ROM_OSD_BUTTON_TEST,    // live button state display
} rom_osd_state_t;

// Max savestate slots (display limit — actual count from CORE_CAPS)
#define SS_DISPLAY_MAX  8

// ---------------------------------------------------------------
// Menu row indices — ROM loaded variant
// Fixed items occupy rows 3..8. Adapter-injected items start at row 9.
// Unload/Power shift down by the adapter item count.
// ---------------------------------------------------------------
#define MENU_RL_LOAD_ROM     3
#define MENU_RL_SAVE_STATE   4
#define MENU_RL_LOAD_STATE   5
#define MENU_RL_VIDEO        6
#define MENU_RL_INPUT        7
#define MENU_RL_RESET        8
#define MENU_RL_ADAPTER_BASE 9   // first adapter-injected item row
// MENU_RL_UNLOAD_ROM and MENU_RL_POWER are computed dynamically
#define MENU_RL_FIRST        MENU_RL_LOAD_ROM

// ---------------------------------------------------------------
// Menu row indices — no ROM variant
// ---------------------------------------------------------------
#define MENU_NR_LOAD_ROM     3
#define MENU_NR_VIDEO        4
#define MENU_NR_INPUT        5
#define MENU_NR_POWER        6
#define MENU_NR_FIRST        MENU_NR_LOAD_ROM
#define MENU_NR_LAST         MENU_NR_POWER

// ---------------------------------------------------------------
// Video settings submenu row indices (dynamic based on adapter)
// ---------------------------------------------------------------
#define VMENU_BASE           3   // first video setting row

// ---------------------------------------------------------------
// Input settings submenu row indices
// ---------------------------------------------------------------
#define IMENU_BTN_TEST       3
#define IMENU_FIRST          IMENU_BTN_TEST
#define IMENU_LAST           IMENU_BTN_TEST

// ---------------------------------------------------------------
// ROM simple session state
// ---------------------------------------------------------------
typedef struct {
    volatile uint8_t *base;
    const core_entry_t *manifest;
    core_adapter_t *adapter;
    rom_info_t rom_info;
    int rom_loaded;
    char rom_path[512];         // path to currently loaded ROM

    // OSD tile state
    volatile uint32_t *tile32;
    uint32_t tile_shadow[1024];
    int osd_cols, osd_rows;

    // OSD menu state
    rom_osd_state_t osd_state;

    // Core capabilities (read from CORE_CAPS at init)
    int cap_has_save;           // CORE_CAPS[0]: has battery/save RAM
    int cap_has_ss;             // CORE_CAPS[1]: savestate capable
    int cap_ss_slots;           // CORE_CAPS[7:4]: max savestate slots

    // Settings state (persisted across OSD open/close)
    int sys_type;               // 0=NTSC, 1=PAL, 2=Dendy

    // Adapter-injected menu items
    menu_item_t adapter_items[MAX_ADAPTER_MENU_ITEMS];
    int         adapter_item_count;

    // Adapter-provided video settings (replaces generic video submenu)
    video_setting_t video_settings[MAX_ADAPTER_VIDEO_ITEMS];
    int             video_setting_count;

    // Pending slot for save-overwrite confirm dialog
    int pending_save_slot;

    // File browser state
    char browse_dir[512];
    char files[MAX_FILES][MAX_FNAME_LEN];
    int  file_is_dir[MAX_FILES];
    int  file_count;
    int  file_scroll;

    // Shared visible (minimal for ROM cores)
    session_visible_t visible;
} rom_session_t;

// ---------------------------------------------------------------
// File browser helpers
// ---------------------------------------------------------------
static int file_ext_match(const char *name, const char *ext)
{
    int nlen = (int)strlen(name);
    int elen = (int)strlen(ext);
    if (nlen < elen) return 0;
    return strcasecmp(name + nlen - elen, ext) == 0;
}

static int scan_directory(rom_session_t *s)
{
    DIR *d = opendir(s->browse_dir);
    if (!d) {
        printf("rom_simple: cannot open '%s'\n", s->browse_dir);
        return 0;
    }

    s->file_count = 0;

    // First entry: back to main menu
    snprintf(s->files[0], MAX_FNAME_LEN, "<< Main Menu");
    s->file_is_dir[0] = 2;  // sentinel: 2 = special "back to menu" entry
    s->file_count = 1;

    // ".." unless at filesystem root
    if (strcmp(s->browse_dir, "/") != 0) {
        snprintf(s->files[s->file_count], MAX_FNAME_LEN, "..");
        s->file_is_dir[s->file_count] = 1;
        s->file_count++;
    }

    // Collect dirs and files into temp arrays for sorting
    char dirs[MAX_FILES][MAX_FNAME_LEN];
    char reg_files[MAX_FILES][MAX_FNAME_LEN];
    int dir_count = 0, reg_count = 0;

    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.') continue;  // skip hidden + . and ..
        if (ent->d_type == DT_DIR) {
            if (dir_count < MAX_FILES)
                snprintf(dirs[dir_count++], MAX_FNAME_LEN, "%s", ent->d_name);
        } else {
            // Match against this core's extensions
            int match = 0;
            for (int i = 0; i < s->manifest->num_extensions; i++) {
                if (file_ext_match(ent->d_name, s->manifest->extensions[i])) {
                    match = 1;
                    break;
                }
            }
            if (match && reg_count < MAX_FILES)
                snprintf(reg_files[reg_count++], MAX_FNAME_LEN, "%s", ent->d_name);
        }
    }
    closedir(d);

    // Sort directories alphabetically
    for (int i = 0; i < dir_count - 1; i++)
        for (int j = i + 1; j < dir_count; j++)
            if (strcasecmp(dirs[i], dirs[j]) > 0) {
                char tmp[MAX_FNAME_LEN];
                memcpy(tmp, dirs[i], MAX_FNAME_LEN);
                memcpy(dirs[i], dirs[j], MAX_FNAME_LEN);
                memcpy(dirs[j], tmp, MAX_FNAME_LEN);
            }

    // Sort files alphabetically
    for (int i = 0; i < reg_count - 1; i++)
        for (int j = i + 1; j < reg_count; j++)
            if (strcasecmp(reg_files[i], reg_files[j]) > 0) {
                char tmp[MAX_FNAME_LEN];
                memcpy(tmp, reg_files[i], MAX_FNAME_LEN);
                memcpy(reg_files[i], reg_files[j], MAX_FNAME_LEN);
                memcpy(reg_files[j], tmp, MAX_FNAME_LEN);
            }

    // Append sorted dirs, then sorted files
    for (int i = 0; i < dir_count && s->file_count < MAX_FILES; i++) {
        snprintf(s->files[s->file_count], MAX_FNAME_LEN, "%s", dirs[i]);
        s->file_is_dir[s->file_count] = 1;
        s->file_count++;
    }
    for (int i = 0; i < reg_count && s->file_count < MAX_FILES; i++) {
        snprintf(s->files[s->file_count], MAX_FNAME_LEN, "%s", reg_files[i]);
        s->file_is_dir[s->file_count] = 0;
        s->file_count++;
    }

    return s->file_count;
}

// ---------------------------------------------------------------
// Savestate support check (CORE_CAPS + runtime SS_STATUS)
// ---------------------------------------------------------------
static int rom_ss_available(rom_session_t *s)
{
    if (!s->cap_has_ss || s->cap_ss_slots == 0)
        return 0;
    volatile uint32_t *ss_st = (volatile uint32_t *)(s->base + SS_STATUS_OFF_SS);
    return (*ss_st & SS_STATUS_MAPPER_SS) ? 1 : 0;
}

// ---------------------------------------------------------------
// OSD drawing helpers
// ---------------------------------------------------------------
static osd_draw_ctx_t rom_draw_ctx(rom_session_t *s)
{
    return (osd_draw_ctx_t){
        .tile32 = s->tile32,
        .shadow = s->tile_shadow,
        .cols   = s->osd_cols,
        .rows   = s->osd_rows,
    };
}

static void rom_update_fsm_range(rom_session_t *s, int first_row, int last_row)
{
    volatile uint32_t *cfg1 = (volatile uint32_t *)(s->base + OSD_CFG1_OFF);
    uint8_t normal_attr    = ((OSD_BLUE & 7) << 4) | OSD_WHITE;
    uint8_t highlight_attr = ((OSD_CYAN & 7) << 4) | OSD_WHITE;
    *cfg1 = ((uint32_t)normal_attr << 24) |
            ((uint32_t)highlight_attr << 16) |
            ((uint32_t)(last_row & 0x1F) << 8) |
            (first_row & 0x1F);
}

static void rom_draw_file_browser(rom_session_t *s)
{
    osd_draw_ctx_t ctx = rom_draw_ctx(s);
    uint8_t fg = OSD_WHITE, bg = OSD_BLUE;

    osd_draw_clear(&ctx, fg, bg, 0);
    osd_draw_box(&ctx, 0, 0, ROM_OSD_ROWS - 1, ROM_OSD_COLS - 1,
                  OSD_LGRAY, bg);
    osd_draw_hline(&ctx, 2, 0, ROM_OSD_COLS - 1, OSD_LGRAY, bg);

    // Title
    const char *title = s->adapter ? s->adapter->name : "ROM";
    char title_buf[48];
    snprintf(title_buf, sizeof(title_buf), "%s - Select ROM", title);
    int tcol = (ROM_OSD_COLS - (int)strlen(title_buf)) / 2;
    if (tcol < 2) tcol = 2;
    osd_draw_puts(&ctx, 1, tcol, title_buf, OSD_YELLOW, bg, 0);

    // Show current path (truncated to fit right side of title bar)
    int path_max = ROM_OSD_COLS - 4;
    const char *dir = s->browse_dir;
    int dlen = (int)strlen(dir);
    if (dlen > path_max) dir = dir + dlen - path_max;

    if (s->file_count == 0) {
        osd_draw_puts(&ctx, ROM_OSD_FIRST_ROW, 2, "(empty directory)",
                       OSD_LRED, bg, 0);
    } else {
        int visible = BROWSER_VISIBLE;
        int w = ROM_OSD_COLS - 2;  // content width inside box

        for (int i = 0; i < visible && (i + s->file_scroll) < s->file_count; i++) {
            int fi = i + s->file_scroll;
            int row = ROM_OSD_FIRST_ROW + i;

            // Clear the row interior
            for (int c = 1; c < ROM_OSD_COLS - 1; c++)
                osd_draw_putchar(&ctx, row, c, ' ', fg, bg, 0);

            char display[64];
            uint8_t entry_fg;
            if (s->file_is_dir[fi] == 2) {
                // Special "Main Menu" entry
                snprintf(display, sizeof(display), "%.*s", w - 2, s->files[fi]);
                entry_fg = OSD_LCYAN;
            } else if (s->file_is_dir[fi]) {
                snprintf(display, sizeof(display), "[%.*s]", w - 4, s->files[fi]);
                entry_fg = OSD_YELLOW;
            } else {
                snprintf(display, sizeof(display), "%.*s", w - 2, s->files[fi]);
                entry_fg = fg;
            }
            osd_draw_puts(&ctx, row, 2, display, entry_fg, bg, 0);
        }

        // Scroll indicators (CP437 up/down arrows)
        if (s->file_scroll > 0)
            osd_draw_putchar(&ctx, ROM_OSD_FIRST_ROW, ROM_OSD_COLS - 2,
                              0x18, OSD_YELLOW, bg, 0);
        if (s->file_scroll + visible < s->file_count)
            osd_draw_putchar(&ctx, ROM_OSD_FIRST_ROW + visible - 1,
                              ROM_OSD_COLS - 2, 0x19, OSD_YELLOW, bg, 0);
    }

    // Footer
    osd_draw_puts(&ctx, ROM_OSD_ROWS - 2, 2,
                   "A: select   B: back", OSD_LGRAY, bg, 0);

    // Position indicator: N-M of T (or N of T if only one visible)
    if (s->file_count > 0) {
        int first = s->file_scroll + 1;
        int last  = s->file_scroll + BROWSER_VISIBLE;
        if (last > s->file_count) last = s->file_count;
        char pos[20];
        if (first == last)
            snprintf(pos, sizeof(pos), "%d of %d", first, s->file_count);
        else
            snprintf(pos, sizeof(pos), "%d-%d of %d", first, last, s->file_count);
        int plen = (int)strlen(pos);
        int pcol = ROM_OSD_COLS - 2 - plen;
        if (pcol < 22) pcol = 22;
        osd_draw_puts(&ctx, ROM_OSD_ROWS - 2, pcol, pos, OSD_LGRAY, bg, 0);
    }
}

// Draw a menu item with optional right-aligned value or submenu arrow
static void rom_draw_item(osd_draw_ctx_t *ctx, int row, const char *label,
                          const char *value, uint8_t fg, uint8_t bg)
{
    osd_draw_puts(ctx, row, 2, label, fg, bg, 0);
    if (value) {
        int vlen = (int)strlen(value);
        int col = ROM_OSD_COLS - 2 - vlen;
        if (col < 20) col = 20;
        osd_draw_puts(ctx, row, col, value, OSD_LCYAN, bg, 0);
    }
}

static void rom_draw_menu_frame(osd_draw_ctx_t *ctx, const char *title,
                                const char *footer, uint8_t fg, uint8_t bg)
{
    osd_draw_clear(ctx, fg, bg, 0);
    osd_draw_box(ctx, 0, 0, ROM_OSD_ROWS - 1, ROM_OSD_COLS - 1, OSD_LGRAY, bg);
    osd_draw_hline(ctx, 2, 0, ROM_OSD_COLS - 1, OSD_LGRAY, bg);

    int max_title = ROM_OSD_COLS - 4;
    int tlen = (int)strlen(title);
    if (tlen > max_title) tlen = max_title;
    int tcol = (ROM_OSD_COLS - tlen) / 2;
    if (tcol < 2) tcol = 2;
    char tbuf[48];
    snprintf(tbuf, sizeof(tbuf), "%.*s", max_title, title);
    osd_draw_puts(ctx, 1, tcol, tbuf, OSD_YELLOW, bg, 0);

    if (footer)
        osd_draw_puts(ctx, ROM_OSD_ROWS - 2, 2, footer, OSD_LGRAY, bg, 0);
}

static void rom_draw_menu(rom_session_t *s)
{
    osd_draw_ctx_t ctx = rom_draw_ctx(s);
    uint8_t fg = OSD_WHITE, bg = OSD_BLUE;

    if (s->rom_loaded) {
        // ROM loaded — full menu
        const char *name = s->rom_info.display_name;
        if (!name[0]) name = "RetroDE";
        rom_draw_menu_frame(&ctx, name, "A: select   B: close OSD", fg, bg);

        rom_draw_item(&ctx, MENU_RL_LOAD_ROM,    "Load ROM",       NULL,  fg, bg);
        int ss_ok = rom_ss_available(s);
        rom_draw_item(&ctx, MENU_RL_SAVE_STATE,  "Save State",
                      ss_ok ? "\x10" : "--", ss_ok ? fg : OSD_DGRAY, bg);
        rom_draw_item(&ctx, MENU_RL_LOAD_STATE,  "Load State",
                      ss_ok ? "\x10" : "--", ss_ok ? fg : OSD_DGRAY, bg);
        rom_draw_item(&ctx, MENU_RL_VIDEO,       "Video Settings", "\x10", fg, bg);
        rom_draw_item(&ctx, MENU_RL_INPUT,       "Input Settings", "\x10", fg, bg);
        rom_draw_item(&ctx, MENU_RL_RESET,       "Reset",          NULL,  fg, bg);
        // Adapter-injected items (e.g., Atari Game Reset / Game Select)
        for (int i = 0; i < s->adapter_item_count; i++)
            rom_draw_item(&ctx, MENU_RL_ADAPTER_BASE + i,
                          s->adapter_items[i].label, NULL,
                          s->adapter_items[i].enabled ? fg : OSD_DGRAY, bg);
        int rl_unload = MENU_RL_ADAPTER_BASE + s->adapter_item_count;
        int rl_power  = rl_unload + 1;
        rom_draw_item(&ctx, rl_unload,  "Unload ROM",     NULL,  fg, bg);
        rom_draw_item(&ctx, rl_power,   "Power Off",      NULL,  fg, bg);
    } else {
        // No ROM — limited menu
        const char *core_name = s->adapter ? s->adapter->name : "Core";
        char title[48];
        snprintf(title, sizeof(title), "%s Core", core_name);
        rom_draw_menu_frame(&ctx, title, "A: select   B: loader", fg, bg);

        rom_draw_item(&ctx, MENU_NR_LOAD_ROM,    "Load ROM",       NULL,  fg, bg);
        rom_draw_item(&ctx, MENU_NR_VIDEO,       "Video Settings", "\x10", fg, bg);
        rom_draw_item(&ctx, MENU_NR_INPUT,       "Input Settings", "\x10", fg, bg);
        rom_draw_item(&ctx, MENU_NR_POWER,       "Power Off",      NULL,  fg, bg);
    }
}

static const char *sys_type_labels[] = { "NTSC", "PAL", "Dendy" };
#define SYS_TYPE_COUNT 3

static void rom_draw_ss_menu(rom_session_t *s, const char *title)
{
    osd_draw_ctx_t ctx = rom_draw_ctx(s);
    uint8_t fg = OSD_WHITE, bg = OSD_BLUE;

    rom_draw_menu_frame(&ctx, title,
        s->osd_state == ROM_OSD_SAVE_SELECT ? "A: save   B: back"
                                            : "A: load   B: back",
        fg, bg);

    int slots = s->cap_ss_slots;
    for (int i = 0; i < slots; i++) {
        int row = ROM_OSD_FIRST_ROW + i;
        char label[48];

        time_t mtime;
        if (save_ss_slot_mtime(s->rom_path, i, &mtime) == 0) {
            struct tm *tm = localtime(&mtime);
            char ts[32];
            strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M", tm);
            snprintf(label, sizeof(label), "Slot %d     %s", i + 1, ts);
        } else {
            snprintf(label, sizeof(label), "Slot %d     [Empty]", i + 1);
        }

        rom_draw_item(&ctx, row, label, NULL, fg, bg);
    }
}

static void rom_draw_video_menu(rom_session_t *s)
{
    osd_draw_ctx_t ctx = rom_draw_ctx(s);
    uint8_t fg = OSD_WHITE, bg = OSD_BLUE;

    rom_draw_menu_frame(&ctx, "Video Settings", "A: cycle value   B: back", fg, bg);

    if (s->video_setting_count > 0) {
        // Adapter-provided video settings
        for (int i = 0; i < s->video_setting_count; i++) {
            video_setting_t *vs = &s->video_settings[i];
            char val_buf[24];
            snprintf(val_buf, sizeof(val_buf), "[%s]",
                     vs->values[vs->current]);
            rom_draw_item(&ctx, VMENU_BASE + i, vs->label, val_buf, fg, bg);
        }
    } else {
        // Generic fallback (NES): System Type is live; Scanlines and
        // Aspect Ratio are placeholders until the RTL support lands.
        // Cursor range is capped at System Type in rom_enter_video().
        char val_buf[16];
        snprintf(val_buf, sizeof(val_buf), "[%s]", sys_type_labels[s->sys_type]);
        rom_draw_item(&ctx, VMENU_BASE,     "System Type",  val_buf, fg, bg);
        rom_draw_item(&ctx, VMENU_BASE + 1, "Scanlines",    "[--]",  OSD_DGRAY, bg);
        rom_draw_item(&ctx, VMENU_BASE + 2, "Aspect Ratio", "[--]",  OSD_DGRAY, bg);
    }
}

static void rom_draw_input_menu(rom_session_t *s)
{
    osd_draw_ctx_t ctx = rom_draw_ctx(s);
    uint8_t fg = OSD_WHITE, bg = OSD_BLUE;

    rom_draw_menu_frame(&ctx, "Input Settings", "A: select   B: back", fg, bg);

    rom_draw_item(&ctx, IMENU_BTN_TEST, "Button Test", "\x10", fg, bg);
}

static void rom_draw_button_test(rom_session_t *s)
{
    osd_draw_ctx_t ctx = rom_draw_ctx(s);
    uint8_t fg = OSD_WHITE, bg = OSD_BLUE;

    rom_draw_menu_frame(&ctx, "Button Test", "B: back", fg, bg);

    // Read live button state from bridge
    volatile uint32_t *joy_reg = (volatile uint32_t *)(s->base + 0x040);
    uint32_t btns = *joy_reg;

    // Button bit positions (SNES-style from input_common.h)
    int right  = (btns >> 0) & 1;
    int left   = (btns >> 1) & 1;
    int down   = (btns >> 2) & 1;
    int up     = (btns >> 3) & 1;
    int start  = (btns >> 4) & 1;
    int sel    = (btns >> 5) & 1;
    int b_btn  = (btns >> 7) & 1;
    int a_btn  = (btns >> 9) & 1;

    uint8_t on = OSD_LGREEN, off = OSD_DGRAY;

    // D-pad
    osd_draw_puts(&ctx, 5,  8, "U", up    ? on : off, bg, 0);
    osd_draw_puts(&ctx, 6,  6, "L", left  ? on : off, bg, 0);
    osd_draw_puts(&ctx, 6, 10, "R", right ? on : off, bg, 0);
    osd_draw_puts(&ctx, 7,  8, "D", down  ? on : off, bg, 0);

    // Buttons
    osd_draw_puts(&ctx, 6, 20, "Sel",   sel   ? on : off, bg, 0);
    osd_draw_puts(&ctx, 6, 25, "Start", start ? on : off, bg, 0);
    osd_draw_puts(&ctx, 5, 33, "B",     b_btn ? on : off, bg, 0);
    osd_draw_puts(&ctx, 5, 36, "A",     a_btn ? on : off, bg, 0);

    // Raw hex for debugging
    char hex[16];
    snprintf(hex, sizeof(hex), "Raw: %08X", btns);
    osd_draw_puts(&ctx, 10, 2, hex, OSD_LGRAY, bg, 0);
}

// ---------------------------------------------------------------
// ROM loading — push parsed ROM data to bridge
// ---------------------------------------------------------------
static void push_rom_region(volatile uint8_t *base, const rom_region_t *rgn)
{
    volatile uint32_t *dst = (volatile uint32_t *)(base + rgn->bridge_offset);
    uint32_t words = (rgn->size + 3) / 4;

    for (uint32_t i = 0; i < words; i++) {
        uint32_t word = 0;
        uint32_t remaining = rgn->size - i * 4;
        uint32_t chunk = (remaining >= 4) ? 4 : remaining;
        memcpy(&word, rgn->data + i * 4, chunk);
        dst[i] = word;
    }
    dmb();
}

static int rom_load_file(rom_session_t *s, const char *path)
{
    // Free previous ROM data if any
    if (s->rom_loaded && s->adapter) {
        s->adapter->free_info(&s->rom_info);
        s->rom_loaded = 0;
    }

    // Parse ROM
    memset(&s->rom_info, 0, sizeof(s->rom_info));
    if (s->adapter->parse_rom(path, &s->rom_info) != 0) {
        fprintf(stderr, "rom_simple: failed to parse '%s'\n", path);
        return -1;
    }

    printf("rom_simple: loading '%s' (%s)\n", path, s->rom_info.display_name);
    if (s->adapter->print_info)
        s->adapter->print_info(&s->rom_info);

    // Step 1: Assert reset, clear rom_loaded
    // Rising edge of reset triggers WRAM clear in NES wrapper (~100us for 2KB)
    volatile uint32_t *ctrl = (volatile uint32_t *)(s->base + CORE_CTRL_OFF);
    *ctrl = CORE_CTRL_RESET;
    dmb();
    usleep(1000);  // 1ms — plenty for WRAM clear

    // Step 2: Write config registers (0x020 + n*4)
    for (int i = 0; i < s->rom_info.num_config; i++) {
        volatile uint32_t *reg = (volatile uint32_t *)(s->base + 0x020 + i * 4);
        *reg = s->rom_info.config[i];
    }
    dmb();

    // Step 3: Push ROM regions to bridge SDRAM windows
    for (int i = 0; i < s->rom_info.num_regions; i++) {
        rom_region_t *rgn = &s->rom_info.regions[i];
        printf("rom_simple:   pushing %s (%u bytes @ bridge 0x%06X)\n",
               rgn->label, rgn->size, rgn->bridge_offset);
        push_rom_region(s->base, rgn);
    }

    // Step 4: Assert rom_loaded while KEEPING reset held.
    // The core wrapper (nes_core_wrapper_sdram.sv) needs rom_loaded stable
    // before reset release — nes_dma_done goes high when rom_loaded=1,
    // which prevents WRAM clear re-trigger on reset falling edge.
    *ctrl = CORE_CTRL_RESET | CORE_CTRL_ROM_LOADED;
    dmb();
    usleep(100);  // let rom_loaded propagate

    // Step 4b: Zero save BRAM (prevent stale data from corrupting games
    // with battery save). 64KB at bridge offset 0x80000.
    {
        volatile uint32_t *save = (volatile uint32_t *)(s->base + 0x80000);
        for (uint32_t i = 0; i < 65536 / 4; i++)
            save[i] = 0;
        dmb();
    }

    // Step 5: Release reset (rom_loaded stays asserted)
    *ctrl = CORE_CTRL_ROM_LOADED;
    dmb();

    snprintf(s->rom_path, sizeof(s->rom_path), "%s", path);
    s->rom_loaded = 1;

    // Readback for diagnostics
    uint32_t status = *(volatile uint32_t *)(s->base + CORE_STATUS_OFF);
    uint32_t ctrl_rb = *ctrl;
    printf("rom_simple: ROM loaded, reset released\n");
    printf("rom_simple:   CORE_CTRL=0x%X  CORE_STATUS=0x%X (ready=%d, rom=%d)\n",
           ctrl_rb, status,
           (status & CORE_STATUS_READY) ? 1 : 0,
           (status & CORE_STATUS_ROM_LOADED) ? 1 : 0);
    return 0;
}

// ---------------------------------------------------------------
// OSD close — pulse force_close to dismiss, then clear it
// ---------------------------------------------------------------
static void rom_osd_close(rom_session_t *s)
{
    // Wait for the A and B buttons to be released before closing the OSD.
    // This prevents the button press that triggered the menu action from
    // leaking into gameplay as a fire/jump input on the first resumed frame.
    volatile uint32_t *raw = (volatile uint32_t *)(s->base + JOY0_RAW_OFF);
    for (int i = 0; i < 500; i++) {  // max ~500ms wait
        uint32_t buttons = *raw;
        int a_held = (buttons >> 9) & 1;  // bit 9 = A
        int b_held = (buttons >> 7) & 1;  // bit 7 = B
        if (!a_held && !b_held)
            break;
        usleep(1000);
    }

    volatile uint32_t *ctrl = (volatile uint32_t *)(s->base + OSD_CTRL_OFF);
    // Set force_close (wins over force_open in FSM priority)
    *ctrl = OSD_CTRL_ENABLE | OSD_CTRL_FORCE_CLOSE;
    dmb();
    usleep(1000);
    // Clear force_close so combo toggle works again
    *ctrl = OSD_CTRL_ENABLE;
    dmb();
}

// ---------------------------------------------------------------
// OSD setup (called on osd_enter)
// ---------------------------------------------------------------
static void rom_osd_setup(rom_session_t *s)
{
    s->osd_cols = ROM_OSD_COLS;
    s->osd_rows = ROM_OSD_ROWS;
    s->tile32 = (volatile uint32_t *)(s->base + OSD_TILE_OFF);

    int scale = 2;
    int cell = 8 * scale;
    int h_active = 1280;
    int v_active = 720;
    int x_chars = (h_active - ROM_OSD_COLS * cell) / (2 * cell);
    int y_chars = (v_active - ROM_OSD_ROWS * cell) / (2 * cell);

    volatile uint32_t *cfg0 = (volatile uint32_t *)(s->base + OSD_CFG0_OFF);
    *cfg0 = ((uint32_t)(y_chars & 0xFF) << 24) |
            ((uint32_t)(x_chars & 0xFF) << 16) |
            ((uint32_t)(ROM_OSD_ROWS & 0x1F) << 8) |
            (ROM_OSD_COLS & 0x3F);

    volatile uint32_t *ctrl = (volatile uint32_t *)(s->base + OSD_CTRL_OFF);
    if (s->rom_loaded) {
        // ROM already loaded (re-entering OSD mid-game): just enable + input_lock.
        // The FSM will open via the Start+Select combo that triggered osd_enter.
        *ctrl = OSD_CTRL_ENABLE | OSD_CTRL_INPUT_LOCK;
    } else {
        // No ROM loaded: force OSD visible. The user MUST select a ROM before
        // gameplay can start. Hold force_open so the OSD can't be dismissed
        // (no game behind it — just a blank screen).
        *ctrl = OSD_CTRL_ENABLE | OSD_CTRL_INPUT_LOCK | OSD_CTRL_FORCE_OPEN;
    }
    dmb();
}

// ---------------------------------------------------------------
// Enter file browser
// ---------------------------------------------------------------
static void rom_enter_browser(rom_session_t *s)
{
    s->osd_state = ROM_OSD_BROWSER;
    s->file_scroll = 0;
    printf("rom_simple: ENTER_BROWSER (state now=%d)\n", s->osd_state);

    // Resolve browse_dir to an absolute path
    char *resolved = realpath(s->browse_dir, NULL);
    if (resolved) {
        snprintf(s->browse_dir, sizeof(s->browse_dir), "%s", resolved);
        free(resolved);
    }

    scan_directory(s);

    int last = ROM_OSD_FIRST_ROW +
               (s->file_count < BROWSER_VISIBLE ? s->file_count : BROWSER_VISIBLE) - 1;
    if (last < ROM_OSD_FIRST_ROW) last = ROM_OSD_FIRST_ROW;

    rom_update_fsm_range(s, ROM_OSD_FIRST_ROW, last);
    rom_draw_file_browser(s);
}

// Enter main menu
static void rom_enter_menu(rom_session_t *s)
{
    s->osd_state = ROM_OSD_MAIN_MENU;
    if (s->rom_loaded) {
        int rl_last = MENU_RL_ADAPTER_BASE + s->adapter_item_count + 1; // +1 for Power
        rom_update_fsm_range(s, MENU_RL_FIRST, rl_last);
    } else
        rom_update_fsm_range(s, MENU_NR_FIRST, MENU_NR_LAST);
    rom_draw_menu(s);
}

// Enter save state slot picker
static void rom_enter_save_select(rom_session_t *s)
{
    s->osd_state = ROM_OSD_SAVE_SELECT;
    int last = ROM_OSD_FIRST_ROW + s->cap_ss_slots - 1;
    rom_update_fsm_range(s, ROM_OSD_FIRST_ROW, last);
    rom_draw_ss_menu(s, "Save State");
}

// Draw overwrite-confirm dialog for an occupied save slot
static void rom_draw_save_confirm(rom_session_t *s)
{
    osd_draw_ctx_t ctx = rom_draw_ctx(s);
    uint8_t fg = OSD_WHITE, bg = OSD_BLUE;

    rom_draw_menu_frame(&ctx, "Overwrite Save?",
                        "A: overwrite   B: cancel", fg, bg);

    char line[40];
    snprintf(line, sizeof(line), "Slot %d is not empty.",
             s->pending_save_slot + 1);
    osd_draw_puts(&ctx, 5, 2, line, OSD_YELLOW, bg, 0);
    osd_draw_puts(&ctx, 7, 2, "Press A to overwrite,", fg, bg, 0);
    osd_draw_puts(&ctx, 8, 2, "B to cancel.",          fg, bg, 0);
}

// Enter overwrite-confirm state (cursor disabled; A/B are the only inputs)
static void rom_enter_save_confirm(rom_session_t *s, int slot)
{
    s->pending_save_slot = slot;
    s->osd_state = ROM_OSD_SAVE_CONFIRM;
    rom_update_fsm_range(s, 0, 0);
    rom_draw_save_confirm(s);
}

// Write the pending (or directly-requested) save slot and report status.
// Caller must ensure we're on a picker screen so the status message fits.
static void rom_perform_save(rom_session_t *s, int slot)
{
    printf("rom_simple: saving state to slot %d\n", slot);
    osd_draw_ctx_t ctx = rom_draw_ctx(s);
    osd_draw_puts(&ctx, ROM_OSD_ROWS - 2, 2,
                  "Saving...               ", OSD_YELLOW, OSD_BLUE, 0);
    int rc = save_save_state(s->base, s->rom_path, slot,
                             &s->rom_info, s->adapter);
    if (rc == 0) {
        rom_draw_ss_menu(s, "Save State");  // refresh timestamps
    } else {
        osd_draw_puts(&ctx, ROM_OSD_ROWS - 2, 2,
                      "Save failed!            ", OSD_LRED, OSD_BLUE, 0);
    }
}

// Enter load state slot picker
static void rom_enter_load_select(rom_session_t *s)
{
    s->osd_state = ROM_OSD_LOAD_SELECT;
    int last = ROM_OSD_FIRST_ROW + s->cap_ss_slots - 1;
    rom_update_fsm_range(s, ROM_OSD_FIRST_ROW, last);
    rom_draw_ss_menu(s, "Load State");
}

// Enter video settings submenu
static void rom_enter_video(rom_session_t *s)
{
    s->osd_state = ROM_OSD_VIDEO;
    int count = s->video_setting_count > 0 ? s->video_setting_count : 1;
    rom_update_fsm_range(s, VMENU_BASE, VMENU_BASE + count - 1);
    rom_draw_video_menu(s);
}

// Enter input settings submenu
static void rom_enter_input(rom_session_t *s)
{
    s->osd_state = ROM_OSD_INPUT;
    rom_update_fsm_range(s, IMENU_FIRST, IMENU_LAST);
    rom_draw_input_menu(s);
}

// Enter button test screen
static void rom_enter_button_test(rom_session_t *s)
{
    s->osd_state = ROM_OSD_BUTTON_TEST;
    rom_update_fsm_range(s, 0, 0);  // no selectable rows
    rom_draw_button_test(s);
}

// ---------------------------------------------------------------
// Backend vtable implementation
// ---------------------------------------------------------------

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
        fprintf(stderr, "rom_simple: no adapter found for core '%s'\n", entry->id);
        free(s);
        return NULL;
    }
    printf("rom_simple: bound adapter '%s' for core '%s'\n",
           s->adapter->name, entry->id);

    // Set initial browse directory from manifest rom_dir field or default
    if (entry->rom_dir[0]) {
        snprintf(s->browse_dir, sizeof(s->browse_dir), "%s", entry->rom_dir);
    } else {
        snprintf(s->browse_dir, sizeof(s->browse_dir), "%s", DEFAULT_ROM_DIR);
    }

    // Ensure browse dir exists (fall back to /home/terasic if not)
    struct stat st;
    if (stat(s->browse_dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
        printf("rom_simple: browse dir '%s' not found, falling back to /home/terasic\n",
               s->browse_dir);
        snprintf(s->browse_dir, sizeof(s->browse_dir), "/home/terasic");
    }

    // Parse CORE_CAPS
    uint32_t caps = *(volatile uint32_t *)(base + CORE_CAPS_OFF);
    s->cap_has_save = (caps >> 0) & 1;
    s->cap_has_ss   = (caps >> 1) & 1;
    s->cap_ss_slots = (caps >> 4) & 0xF;
    if (s->cap_ss_slots > SS_DISPLAY_MAX)
        s->cap_ss_slots = SS_DISPLAY_MAX;
    printf("rom_simple: CORE_CAPS=0x%08X save=%d ss=%d ss_slots=%d\n",
           caps, s->cap_has_save, s->cap_has_ss, s->cap_ss_slots);

    // Query adapter-injected menu items
    s->adapter_item_count = 0;
    if (s->adapter->get_menu_items) {
        s->adapter_item_count = s->adapter->get_menu_items(
            &s->rom_info, s->adapter_items, MAX_ADAPTER_MENU_ITEMS);
        printf("rom_simple: adapter provides %d menu items\n", s->adapter_item_count);
    }

    // Query adapter-provided video settings
    s->video_setting_count = 0;
    if (s->adapter->get_video_settings) {
        s->video_setting_count = s->adapter->get_video_settings(
            s->video_settings, MAX_ADAPTER_VIDEO_ITEMS);
        printf("rom_simple: adapter provides %d video settings\n", s->video_setting_count);
    }

    return s;
}

static int rom_start(void *session)
{
    rom_session_t *s = (rom_session_t *)session;

    // Hold reset while waiting for ROM
    bridge_set_reset(s->base, 1);

    printf("rom_simple: core started (held in reset, waiting for ROM)\n");
    return 0;
}

static int rom_poll(void *session)
{
    rom_session_t *s = (rom_session_t *)session;

    // Live-update button test screen
    if (s->osd_state == ROM_OSD_BUTTON_TEST) {
        rom_draw_button_test(s);
    }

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

static void rom_osd_enter(void *session)
{
    rom_session_t *s = (rom_session_t *)session;
    printf("rom_simple: OSD_ENTER called (current state=%d, rom_loaded=%d)\n",
           s->osd_state, s->rom_loaded);
    rom_osd_setup(s);
    rom_enter_menu(s);
}

static svr_request_t rom_osd_action(void *session, int action_row)
{
    rom_session_t *s = (rom_session_t *)session;

    printf("rom_simple: ACTION row=%d state=%d rom_loaded=%d\n",
           action_row, s->osd_state, s->rom_loaded);

    if (s->osd_state == ROM_OSD_BROWSER) {
        // Map the OSD row to a file index
        int file_idx = (action_row - ROM_OSD_FIRST_ROW) + s->file_scroll;
        if (file_idx < 0 || file_idx >= s->file_count)
            return SVR_REQUEST_NONE;

        // Special "Main Menu" entry
        if (s->file_is_dir[file_idx] == 2) {
            rom_enter_menu(s);
            return SVR_REQUEST_NONE;
        }

        // Directory: navigate into it
        if (s->file_is_dir[file_idx]) {
            if (strcmp(s->files[file_idx], "..") == 0) {
                char *sl = strrchr(s->browse_dir, '/');
                if (sl && sl != s->browse_dir) *sl = '\0';
                else snprintf(s->browse_dir, sizeof(s->browse_dir), "/");
            } else {
                size_t cur_len = strlen(s->browse_dir);
                // Append /name in-place (safe: browse_dir is 512)
                int trailing_slash = (cur_len > 0 && s->browse_dir[cur_len - 1] == '/');
                snprintf(s->browse_dir + cur_len, sizeof(s->browse_dir) - cur_len,
                         "%s%s", trailing_slash ? "" : "/", s->files[file_idx]);
            }
            s->file_scroll = 0;

            // Resolve to canonical path
            char *resolved = realpath(s->browse_dir, NULL);
            if (resolved) {
                snprintf(s->browse_dir, sizeof(s->browse_dir), "%s", resolved);
                free(resolved);
            }

            scan_directory(s);

            int last = ROM_OSD_FIRST_ROW +
                       (s->file_count < BROWSER_VISIBLE ? s->file_count : BROWSER_VISIBLE) - 1;
            if (last < ROM_OSD_FIRST_ROW) last = ROM_OSD_FIRST_ROW;
            rom_update_fsm_range(s, ROM_OSD_FIRST_ROW, last);
            rom_draw_file_browser(s);
            return SVR_REQUEST_NONE;
        }

        // File: load the ROM
        char full_path[768];
        snprintf(full_path, sizeof(full_path), "%s/%s",
                 s->browse_dir, s->files[file_idx]);

        if (rom_load_file(s, full_path) != 0) {
            // Draw error on browser — stay in browser state
            osd_draw_ctx_t ctx = rom_draw_ctx(s);
            osd_draw_puts(&ctx, ROM_OSD_ROWS - 2, 2,
                           "Error loading ROM!      ", OSD_LRED, OSD_BLUE, 0);
            return SVR_REQUEST_NONE;
        }

        // ROM loaded — close OSD, set state for next open
        s->osd_state = ROM_OSD_MAIN_MENU;
        rom_osd_close(s);
        printf("rom_simple: OSD closed, game running\n");
        return SVR_REQUEST_NONE;
    }

    // Main menu — ROM loaded variant
    if (s->osd_state == ROM_OSD_MAIN_MENU && s->rom_loaded) {
        int rl_unload = MENU_RL_ADAPTER_BASE + s->adapter_item_count;
        int rl_power  = rl_unload + 1;

        if (action_row == MENU_RL_LOAD_ROM) {
            rom_enter_browser(s);
            return SVR_REQUEST_NONE;
        } else if (action_row == MENU_RL_SAVE_STATE) {
            if (rom_ss_available(s))
                rom_enter_save_select(s);
            return SVR_REQUEST_NONE;
        } else if (action_row == MENU_RL_LOAD_STATE) {
            if (rom_ss_available(s))
                rom_enter_load_select(s);
            return SVR_REQUEST_NONE;
        } else if (action_row == MENU_RL_VIDEO) {
            rom_enter_video(s);
            return SVR_REQUEST_NONE;
        } else if (action_row == MENU_RL_INPUT) {
            rom_enter_input(s);
            return SVR_REQUEST_NONE;
        } else if (action_row == MENU_RL_RESET) {
            bridge_set_reset(s->base, 1);
            usleep(1000);
            bridge_set_reset(s->base, 0);
            printf("rom_simple: core reset\n");
            rom_osd_close(s);
            return SVR_REQUEST_NONE;
        } else if (action_row >= MENU_RL_ADAPTER_BASE &&
                   action_row < MENU_RL_ADAPTER_BASE + s->adapter_item_count) {
            // Adapter-injected action (e.g., Atari Game Reset / Game Select)
            int idx = action_row - MENU_RL_ADAPTER_BASE;
            int should_close = s->adapter_items[idx].close_osd;
            if (should_close) {
                // Close OSD first (waits for button release, unpauses core),
                // THEN fire the action so the core is running when the pulse hits.
                rom_osd_close(s);
            }
            if (s->adapter_items[idx].enabled && s->adapter_items[idx].action) {
                menu_action_ctx_t mctx = {
                    .base     = s->base,
                    .rom_path = s->rom_path,
                    .info     = &s->rom_info,
                    .adapter  = s->adapter,
                    .core_caps = *(volatile uint32_t *)(s->base + CORE_CAPS_OFF),
                };
                s->adapter_items[idx].action(&mctx);
            }
            return SVR_REQUEST_NONE;
        } else if (action_row == rl_unload) {
            // Unload: reset core, clear rom_loaded (blanks video), free ROM data
            bridge_set_reset(s->base, 1);
            bridge_set_rom_loaded(s->base, 0);
            if (s->adapter)
                s->adapter->free_info(&s->rom_info);
            s->rom_loaded = 0;
            s->rom_path[0] = '\0';
            printf("rom_simple: ROM unloaded\n");
            rom_enter_menu(s);
            return SVR_REQUEST_NONE;
        } else if (action_row == rl_power) {
            return (svr_request_t){ .type = SVR_ENTER_SUPERVISOR };
        }
    }

    // Main menu — no ROM variant
    if (s->osd_state == ROM_OSD_MAIN_MENU && !s->rom_loaded) {
        switch (action_row) {
        case MENU_NR_LOAD_ROM:
            rom_enter_browser(s);
            return SVR_REQUEST_NONE;
        case MENU_NR_VIDEO:
            rom_enter_video(s);
            return SVR_REQUEST_NONE;
        case MENU_NR_INPUT:
            rom_enter_input(s);
            return SVR_REQUEST_NONE;
        case MENU_NR_POWER:
            return (svr_request_t){ .type = SVR_ENTER_SUPERVISOR };
        }
    }

    // Save state slot picker
    if (s->osd_state == ROM_OSD_SAVE_SELECT) {
        int slot = action_row - ROM_OSD_FIRST_ROW;
        if (slot >= 0 && slot < s->cap_ss_slots) {
            if (save_ss_slot_exists(s->rom_path, slot)) {
                rom_enter_save_confirm(s, slot);
            } else {
                rom_perform_save(s, slot);
            }
        }
        return SVR_REQUEST_NONE;
    }

    // Overwrite confirm dialog — A commits the save, B cancels (handled in back-nav)
    if (s->osd_state == ROM_OSD_SAVE_CONFIRM) {
        int slot = s->pending_save_slot;
        s->osd_state = ROM_OSD_SAVE_SELECT;
        int last = ROM_OSD_FIRST_ROW + s->cap_ss_slots - 1;
        rom_update_fsm_range(s, ROM_OSD_FIRST_ROW, last);
        rom_perform_save(s, slot);
        return SVR_REQUEST_NONE;
    }

    // Load state slot picker
    if (s->osd_state == ROM_OSD_LOAD_SELECT) {
        int slot = action_row - ROM_OSD_FIRST_ROW;
        if (slot >= 0 && slot < s->cap_ss_slots) {
            if (!save_ss_slot_exists(s->rom_path, slot)) {
                osd_draw_ctx_t ctx = rom_draw_ctx(s);
                osd_draw_puts(&ctx, ROM_OSD_ROWS - 2, 2,
                              "Slot is empty           ", OSD_LRED, OSD_BLUE, 0);
                return SVR_REQUEST_NONE;
            }
            printf("rom_simple: loading state from slot %d\n", slot);
            osd_draw_ctx_t ctx = rom_draw_ctx(s);
            osd_draw_puts(&ctx, ROM_OSD_ROWS - 2, 2,
                          "Loading...              ", OSD_YELLOW, OSD_BLUE, 0);
            int rc = save_load_state(s->base, s->rom_path, slot,
                                     &s->rom_info, s->adapter);
            if (rc == 0) {
                rom_osd_close(s);
                printf("rom_simple: state loaded, resuming\n");
            } else {
                osd_draw_puts(&ctx, ROM_OSD_ROWS - 2, 2,
                              "Load failed!            ", OSD_LRED, OSD_BLUE, 0);
            }
        }
        return SVR_REQUEST_NONE;
    }

    // Video settings submenu
    if (s->osd_state == ROM_OSD_VIDEO) {
        int idx = action_row - VMENU_BASE;
        if (s->video_setting_count > 0 && idx >= 0 && idx < s->video_setting_count) {
            // Adapter-provided video setting — cycle value
            video_setting_t *vs = &s->video_settings[idx];
            vs->current = (vs->current + 1) % vs->num_values;
            if (vs->apply) {
                menu_action_ctx_t mctx = {
                    .base     = s->base,
                    .rom_path = s->rom_path,
                    .info     = &s->rom_info,
                    .adapter  = s->adapter,
                    .core_caps = *(volatile uint32_t *)(s->base + CORE_CAPS_OFF),
                };
                vs->apply(&mctx, vs->current);
            }
            rom_draw_video_menu(s);
        } else if (s->video_setting_count == 0 && idx == 0) {
            // Generic fallback: NES System Type
            s->sys_type = (s->sys_type + 1) % SYS_TYPE_COUNT;
            volatile uint32_t *sys_audio = (volatile uint32_t *)(s->base + 0x03C);
            uint32_t val = *sys_audio;
            val = (val & ~(0x3 << 2)) | ((s->sys_type & 0x3) << 2);
            *sys_audio = val;
            printf("rom_simple: sys_type changed to %s\n", sys_type_labels[s->sys_type]);
            rom_draw_video_menu(s);
        }
        return SVR_REQUEST_NONE;
    }

    // Input settings submenu
    if (s->osd_state == ROM_OSD_INPUT) {
        if (action_row == IMENU_BTN_TEST) {
            rom_enter_button_test(s);
        }
        return SVR_REQUEST_NONE;
    }

    return SVR_REQUEST_NONE;
}

static int rom_osd_back(void *session)
{
    rom_session_t *s = (rom_session_t *)session;

    if (s->osd_state == ROM_OSD_BROWSER) {
        if (s->rom_loaded) {
            // ROM loaded: B in browser → back to main menu
            rom_enter_menu(s);
            return 0;
        }
        // No ROM loaded: B in browser → back to main menu (not supervisor)
        rom_enter_menu(s);
        return 0;
    }

    if (s->osd_state == ROM_OSD_MAIN_MENU) {
        if (s->rom_loaded) {
            // B in main menu → close OSD (back to game)
            rom_osd_close(s);
            return 0;
        }
        // No ROM, B in main menu → release to supervisor
        return 1;
    }

    // B in overwrite-confirm → cancel, back to save slot picker
    if (s->osd_state == ROM_OSD_SAVE_CONFIRM) {
        rom_enter_save_select(s);
        return 0;
    }

    // B in any submenu → back to main menu
    if (s->osd_state == ROM_OSD_SAVE_SELECT ||
        s->osd_state == ROM_OSD_LOAD_SELECT ||
        s->osd_state == ROM_OSD_VIDEO ||
        s->osd_state == ROM_OSD_INPUT ||
        s->osd_state == ROM_OSD_BUTTON_TEST) {
        rom_enter_menu(s);
        return 0;
    }

    return 1;
}

static void rom_osd_scroll(void *session, int direction)
{
    rom_session_t *s = (rom_session_t *)session;

    if (s->osd_state != ROM_OSD_BROWSER) return;

    if (direction > 0) {
        if (s->file_scroll + BROWSER_VISIBLE < s->file_count) {
            s->file_scroll++;
            rom_draw_file_browser(s);
        }
    } else {
        if (s->file_scroll > 0) {
            s->file_scroll--;
            rom_draw_file_browser(s);
        }
    }
}

static int rom_mount_media(void *session, const char *slot, int fd)
{
    (void)session; (void)slot; (void)fd;
    return -1;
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
