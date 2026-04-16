// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
#define _GNU_SOURCE
// ============================================================================
// ao486_osd.c — OSD Menu System for ao486 Backend
// ============================================================================
// Main-thread OSD rendering, menu navigation, file browser, config save/load.
// All state via ao486_session_t *s — no globals.
// ============================================================================

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <time.h>
#include <errno.h>
#include <sys/stat.h>

#include "ao486_backend.h"
#include "osd_draw.h"

// Config path comes from s->manifest->config at runtime.
// Fallback if not set in manifest.
#define CONFIG_FILE_DEFAULT "/home/terasic/ao486.cfg"
#define CONFIG_PATH(s) ((s)->manifest && (s)->manifest->config[0] ? (s)->manifest->config : CONFIG_FILE_DEFAULT)

// ---------------------------------------------------------------
// OSD tile helpers — thin wrappers over osd_draw.c
// ---------------------------------------------------------------
// Post-Phase-A: the actual tile-drawing primitives live in osd_draw.c and
// are shared with retrodesd's supervisor menu and (eventually) splash.
// These wrappers exist so the many call sites in this file can keep their
// `(s, row, col, ...)` signatures unchanged — no body changes below this
// section. Each wrapper packs ao486_session_t fields into an on-stack
// osd_draw_ctx_t and delegates.
static inline osd_draw_ctx_t ao486_draw_ctx(ao486_session_t *s)
{
    osd_draw_ctx_t ctx = {
        .tile32 = s->tile32,
        .shadow = s->tile_shadow,
        .cols   = s->osd_cols,
        .rows   = s->osd_rows,
    };
    return ctx;
}

static void osd_putchar(ao486_session_t *s, int row, int col, int ch,
                         uint8_t fg, uint8_t bg, int transp)
{
    osd_draw_ctx_t ctx = ao486_draw_ctx(s);
    osd_draw_putchar(&ctx, row, col, ch, fg, bg, transp);
}

static void osd_clear(ao486_session_t *s, uint8_t fg, uint8_t bg, int transp)
{
    osd_draw_ctx_t ctx = ao486_draw_ctx(s);
    osd_draw_clear(&ctx, fg, bg, transp);
}

static void osd_puts(ao486_session_t *s, int row, int col, const char *str,
                      uint8_t fg, uint8_t bg, int transp)
{
    osd_draw_ctx_t ctx = ao486_draw_ctx(s);
    osd_draw_puts(&ctx, row, col, str, fg, bg, transp);
}

static void osd_box(ao486_session_t *s, int r1, int c1, int r2, int c2,
                     uint8_t fg, uint8_t bg)
{
    osd_draw_ctx_t ctx = ao486_draw_ctx(s);
    osd_draw_box(&ctx, r1, c1, r2, c2, fg, bg);
}

static void osd_hline(ao486_session_t *s, int row, int c1, int c2,
                       uint8_t fg, uint8_t bg)
{
    osd_draw_ctx_t ctx = ao486_draw_ctx(s);
    osd_draw_hline(&ctx, row, c1, c2, fg, bg);
}

static const char *basename_ptr(const char *path)
{
    const char *p = strrchr(path, '/');
    return p ? p + 1 : path;
}

// ---------------------------------------------------------------
// OSD dimensions (per resolution)
// ---------------------------------------------------------------
static void osd_get_dimensions(int video_mode, int *cols, int *rows,
                                int *x_chars, int *y_chars, int *scale)
{
    int h_active, v_active, cell;
    switch (video_mode) {
    case 0:  h_active = 1280; v_active = 720;  *scale = 2; break;
    default: h_active = 1920; v_active = 1080; *scale = 3; break;
    }
    cell = 8 * (*scale);
    *cols = 40;
    *rows = OSD_LAST_ROW + 1 + 1;
    *x_chars = (h_active - *cols * cell) / (2 * cell);
    *y_chars = (v_active - *rows * cell) / (2 * cell);
}

// ---------------------------------------------------------------
// OSD setup (write config registers)
// ---------------------------------------------------------------
static void osd_setup(ao486_session_t *s, int cols, int rows,
                       int x_chars, int y_chars, int scale,
                       int first_row, int last_row,
                       uint8_t highlight_attr, uint8_t normal_attr)
{
    s->tile32 = (volatile uint32_t *)(s->base + OSD_TILE_OFF);
    s->osd_cols = cols;
    s->osd_rows = rows;

    volatile uint32_t *cfg0 = (volatile uint32_t *)(s->base + OSD_CFG0_OFF);
    volatile uint32_t *cfg1 = (volatile uint32_t *)(s->base + OSD_CFG1_OFF);

    *cfg0 = ((uint32_t)(y_chars & 0xFF) << 24) |
            ((uint32_t)(x_chars & 0xFF) << 16) |
            ((uint32_t)(rows & 0x1F) << 8) |
            ((uint32_t)(OSD_SCALE_ENC(scale) & 0x3) << 6) |
            (cols & 0x3F);
    *cfg1 = ((uint32_t)(normal_attr) << 24) |
            ((uint32_t)(highlight_attr) << 16) |
            ((uint32_t)(last_row & 0x1F) << 8) |
            (first_row & 0x1F);
}

static void osd_enable(ao486_session_t *s, int enable)
{
    volatile uint32_t *ctrl = (volatile uint32_t *)(s->base + OSD_CTRL_OFF);
    *ctrl = enable ? (0x01 | 0x10) : 0;  // ENABLE | INPUT_LOCK
}

// ---------------------------------------------------------------
// Draw menu item
// ---------------------------------------------------------------
static void osd_draw_menu_item(ao486_session_t *s, int row, int col,
                                const char *label, const char *value,
                                uint8_t label_fg, uint8_t bg, int width)
{
    for (int c = col; c < col + width; c++)
        osd_putchar(s, row, c, ' ', label_fg, bg, 0);
    osd_puts(s, row, col + 2, label, label_fg, bg, 0);

    if (value && value[0]) {
        int val_col = col + 2 + OSD_LABEL_WIDTH;
        int avail = width - 2 - OSD_LABEL_WIDTH - 1;
        if (avail > 0) {
            uint8_t val_fg = CGA_LCYAN;
            if (strcmp(value, "(none)") == 0) val_fg = CGA_DGRAY;
            int vlen = (int)strlen(value);
            if (vlen > avail) {
                char trunc[64];
                snprintf(trunc, sizeof(trunc), "..%s", value + vlen - (avail - 2));
                osd_puts(s, row, val_col, trunc, val_fg, bg, 0);
            } else {
                osd_puts(s, row, val_col, value, val_fg, bg, 0);
            }
        }
    }
}

// ---------------------------------------------------------------
// Draw main menu
// ---------------------------------------------------------------
void ao486_osd_draw_main_menu(ao486_session_t *s)
{
    uint8_t fg = CGA_WHITE, bg = CGA_BLUE;
    uint8_t border_fg = CGA_LGRAY, action_fg = CGA_YELLOW;
    int w = s->osd_cols - 2;

    osd_clear(s, fg, bg, 0);
    osd_box(s, 0, 0, s->osd_rows - 1, s->osd_cols - 1, border_fg, bg);
    osd_hline(s, 2, 0, s->osd_cols - 1, border_fg, bg);

    const char *title = "ao486 Configuration";
    int tcol = (s->osd_cols - (int)strlen(title)) / 2;
    if (tcol < 2) tcol = 2;
    osd_puts(s, 1, tcol, title, CGA_YELLOW, bg, 0);

    osd_draw_menu_item(s, 3, 1, "Reboot", NULL, action_fg, bg, w);
    osd_draw_menu_item(s, 4, 1, "Floppy A:", s->floppy_a_path[0] ? basename_ptr(s->floppy_a_path) : "(none)", fg, bg, w);
    osd_draw_menu_item(s, 5, 1, "Floppy B:", s->floppy_b_path[0] ? basename_ptr(s->floppy_b_path) : "(none)", fg, bg, w);
    osd_draw_menu_item(s, 6, 1, "IDE HDD 0:", s->ide0_path[0] ? basename_ptr(s->ide0_path) : "(none)", fg, bg, w);
    osd_draw_menu_item(s, 7, 1, "IDE HDD 1:", s->ide1_path[0] ? basename_ptr(s->ide1_path) : "(none)", fg, bg, w);
    osd_draw_menu_item(s, 8, 1, "CD-ROM:", s->cdrom_path[0] ? basename_ptr(s->cdrom_path) : "(none)", fg, bg, w);
    osd_draw_menu_item(s, 9, 1, "Boot Order:", boot_combos[s->boot_order].label, fg, bg, w);
    osd_draw_menu_item(s, 10, 1, "CPU Speed:", cpu_speed_options[s->cpu_speed].label, fg, bg, w);
    osd_draw_menu_item(s, 11, 1, "Video:", video_output_options[s->video_output].label, fg, bg, w);

    {
        time_t t = time(NULL);
        struct tm *tm = localtime(&t);
        char dtbuf[32];
        snprintf(dtbuf, sizeof(dtbuf), "%04d-%02d-%02d %02d:%02d",
                 tm->tm_year + 1900, tm->tm_mon + 1, tm->tm_mday,
                 tm->tm_hour, tm->tm_min);
        osd_draw_menu_item(s, 12, 1, "Date/Time:", dtbuf, fg, bg, w);
    }

    osd_draw_menu_item(s, 13, 1, "Save Config", NULL, action_fg, bg, w);
    osd_draw_menu_item(s, 14, 1, "Core Select...", NULL, action_fg, bg, w);
}

// ---------------------------------------------------------------
// OSD init
// ---------------------------------------------------------------
void ao486_osd_init(ao486_session_t *s)
{
    int cols, rows, x_chars, y_chars, scale;
    osd_get_dimensions(s->video_output, &cols, &rows, &x_chars, &y_chars, &scale);
    osd_setup(s, cols, rows, x_chars, y_chars, scale,
              OSD_FIRST_ROW, OSD_LAST_ROW,
              ATTR(CGA_WHITE, CGA_CYAN, 0),
              ATTR(CGA_WHITE, CGA_BLUE, 0));
    osd_enable(s, 1);
}

// ---------------------------------------------------------------
// Config save/load
// ---------------------------------------------------------------
void ao486_osd_save_config(ao486_session_t *s)
{
    FILE *fp = fopen(CONFIG_PATH(s), "w");
    if (!fp) {
        fprintf(stderr, "ao486: cannot save config: %s\n", strerror(errno));
        return;
    }
    fprintf(fp, "floppy_a=%s\n", s->floppy_a_path);
    fprintf(fp, "floppy_b=%s\n", s->floppy_b_path);
    fprintf(fp, "ide0=%s\n", s->ide0_path);
    fprintf(fp, "ide1=%s\n", s->ide1_path);
    fprintf(fp, "cdrom=%s\n", s->cdrom_path);
    fprintf(fp, "boot_order=%d\n", s->boot_order);
    fprintf(fp, "cpu_speed=%d\n", s->cpu_speed);
    fprintf(fp, "video_output=%d\n", s->video_output);
    fclose(fp);
    printf("ao486: config saved to %s\n", CONFIG_PATH(s));
}

void ao486_osd_load_config(ao486_session_t *s)
{
    FILE *fp = fopen(CONFIG_PATH(s), "r");
    if (!fp) return;

    char line[1024];
    while (fgets(line, sizeof(line), fp)) {
        int len = (int)strlen(line);
        while (len > 0 && (line[len-1] == '\n' || line[len-1] == '\r'))
            line[--len] = '\0';

        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        char *val = eq + 1;

        if (strcmp(line, "floppy_a") == 0)
            snprintf(s->floppy_a_path, sizeof(s->floppy_a_path), "%s", val);
        else if (strcmp(line, "floppy_b") == 0)
            snprintf(s->floppy_b_path, sizeof(s->floppy_b_path), "%s", val);
        else if (strcmp(line, "ide0") == 0)
            snprintf(s->ide0_path, sizeof(s->ide0_path), "%s", val);
        else if (strcmp(line, "ide1") == 0)
            snprintf(s->ide1_path, sizeof(s->ide1_path), "%s", val);
        else if (strcmp(line, "cdrom") == 0)
            snprintf(s->cdrom_path, sizeof(s->cdrom_path), "%s", val);
        else if (strcmp(line, "boot_order") == 0) {
            int v = atoi(val);
            s->boot_order = (v >= 0 && v < NUM_BOOT_COMBOS) ? v : 0;
        } else if (strcmp(line, "cpu_speed") == 0) {
            int v = atoi(val);
            s->cpu_speed = (v >= 0 && v < NUM_CPU_SPEEDS) ? v : 0;
        } else if (strcmp(line, "video_output") == 0) {
            int v = atoi(val);
            s->video_output = (v >= 0 && v < NUM_VIDEO_MODES) ? v : 0;
        }
    }
    fclose(fp);

    // Derive floppy_dir from floppy_a_path, ide0_path, or default
    if (!s->floppy_dir[0]) {
        const char *src = s->floppy_a_path[0] ? s->floppy_a_path :
                          (s->ide0_path[0] ? s->ide0_path : NULL);
        if (src) {
            // realpath() needs PATH_MAX buffer (4096 on Linux), NOT 512
            char *resolved = realpath(src, NULL);  // NULL → malloc'd result
            if (resolved) {
                snprintf(s->floppy_dir, sizeof(s->floppy_dir), "%s", resolved);
                free(resolved);
            } else {
                snprintf(s->floppy_dir, sizeof(s->floppy_dir), "%s", src);
            }
            char *sl = strrchr(s->floppy_dir, '/');
            if (sl && sl != s->floppy_dir) *sl = '\0';
        } else {
            snprintf(s->floppy_dir, sizeof(s->floppy_dir), "/home/terasic");
        }
    }

    printf("ao486: config loaded from %s (browse root: %s)\n",
           CONFIG_PATH(s), s->floppy_dir);
}

// ---------------------------------------------------------------
// File browser
// ---------------------------------------------------------------
static int file_ext_match(const char *name, const char *ext)
{
    int nlen = (int)strlen(name);
    int elen = (int)strlen(ext);
    if (nlen < elen) return 0;
    return strcasecmp(name + nlen - elen, ext) == 0;
}

static int scan_directory(ao486_session_t *s, const char *dir_path,
                           const char **exts, int num_exts)
{
    DIR *d = opendir(dir_path);
    if (!d) {
        printf("ao486: cannot open '%s'\n", dir_path);
        return 0;
    }

    // realpath() needs PATH_MAX buffer. Use NULL to get a malloc'd result.
    char *resolved = realpath(dir_path, NULL);
    if (resolved) {
        snprintf(s->browse_dir, sizeof(s->browse_dir), "%s", resolved);
        free(resolved);
    } else {
        snprintf(s->browse_dir, sizeof(s->browse_dir), "%s", dir_path);
    }

    s->file_count = 0;

    // ".." unless at filesystem root
    if (strcmp(s->browse_dir, "/") != 0) {
        snprintf(s->files[0], MAX_FNAME_LEN, "..");
        s->file_is_dir[0] = 1;
        s->file_count = 1;
    }

    // <none> for eject
    snprintf(s->files[s->file_count], MAX_FNAME_LEN, "<none>");
    s->file_is_dir[s->file_count] = 0;
    s->file_count++;

    char dirs[MAX_FILES][MAX_FNAME_LEN];
    char files[MAX_FILES][MAX_FNAME_LEN];
    int dir_count = 0, file_count = 0;

    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        if (ent->d_type == DT_DIR) {
            if (dir_count < MAX_FILES)
                snprintf(dirs[dir_count++], MAX_FNAME_LEN, "%s", ent->d_name);
        } else {
            int match = 0;
            for (int i = 0; i < num_exts; i++)
                if (file_ext_match(ent->d_name, exts[i])) { match = 1; break; }
            if (match && file_count < MAX_FILES)
                snprintf(files[file_count++], MAX_FNAME_LEN, "%s", ent->d_name);
        }
    }
    closedir(d);

    // Sort
    for (int i = 0; i < dir_count - 1; i++)
        for (int j = i + 1; j < dir_count; j++)
            if (strcasecmp(dirs[i], dirs[j]) > 0) {
                char tmp[MAX_FNAME_LEN];
                memcpy(tmp, dirs[i], MAX_FNAME_LEN);
                memcpy(dirs[i], dirs[j], MAX_FNAME_LEN);
                memcpy(dirs[j], tmp, MAX_FNAME_LEN);
            }
    for (int i = 0; i < file_count - 1; i++)
        for (int j = i + 1; j < file_count; j++)
            if (strcasecmp(files[i], files[j]) > 0) {
                char tmp[MAX_FNAME_LEN];
                memcpy(tmp, files[i], MAX_FNAME_LEN);
                memcpy(files[i], files[j], MAX_FNAME_LEN);
                memcpy(files[j], tmp, MAX_FNAME_LEN);
            }

    for (int i = 0; i < dir_count && s->file_count < MAX_FILES; i++) {
        snprintf(s->files[s->file_count], MAX_FNAME_LEN, "%s", dirs[i]);
        s->file_is_dir[s->file_count] = 1;
        s->file_count++;
    }
    for (int i = 0; i < file_count && s->file_count < MAX_FILES; i++) {
        snprintf(s->files[s->file_count], MAX_FNAME_LEN, "%s", files[i]);
        s->file_is_dir[s->file_count] = 0;
        s->file_count++;
    }

    return s->file_count;
}

static void get_exts_for_target(int target, const char ***exts, int *num)
{
    static const char *floppy_exts[] = { ".img", ".ima" };
    static const char *hdd_exts[]    = { ".img", ".hdd", ".vhd" };
    static const char *cdrom_exts[]  = { ".iso", ".img" };
    if (target == MENU_FLOPPY_A || target == MENU_FLOPPY_B) {
        *exts = floppy_exts; *num = 2;
    } else if (target == MENU_CDROM) {
        *exts = cdrom_exts; *num = 2;
    } else {
        *exts = hdd_exts; *num = 3;
    }
}

static void osd_draw_file_browser(ao486_session_t *s)
{
    uint8_t fg = CGA_LGRAY, bg = CGA_BLUE;
    int w = s->osd_cols - 2;

    osd_clear(s, fg, bg, 0);
    osd_box(s, 0, 0, s->osd_rows - 1, s->osd_cols - 1, CGA_WHITE, bg);
    osd_hline(s, 2, 0, s->osd_cols - 1, CGA_WHITE, bg);

    const char *title = "Select Image";
    if (s->browser_target == MENU_FLOPPY_A) title = "Select Floppy A";
    else if (s->browser_target == MENU_FLOPPY_B) title = "Select Floppy B";
    else if (s->browser_target == MENU_IDE_HDD0) title = "Select IDE HDD 0";
    else if (s->browser_target == MENU_IDE_HDD1) title = "Select IDE HDD 1";
    else if (s->browser_target == MENU_CDROM) title = "Select CD-ROM";
    osd_puts(s, 1, 2, title, CGA_YELLOW, bg, 0);

    // Show current path (truncated) right of title
    int maxw = s->osd_cols - 4 - (int)strlen(title);
    if (maxw > 4) {
        const char *dir = s->browse_dir;
        int dlen = (int)strlen(dir);
        if (dlen > maxw) dir = dir + dlen - maxw;
        osd_puts(s, 1, s->osd_cols - 2 - (int)strlen(dir), dir, CGA_LGRAY, bg, 0);
    }

    int visible = BROWSER_VISIBLE;
    if (s->file_count == 0) {
        osd_puts(s, 3, 2, "(empty directory)", CGA_LRED, bg, 0);
        return;
    }

    for (int i = 0; i < visible && (i + s->file_scroll) < s->file_count; i++) {
        int fi = i + s->file_scroll;
        char display[64];
        if (s->file_is_dir[fi])
            snprintf(display, sizeof(display), "[%.*s]", w - 4, s->files[fi]);
        else
            snprintf(display, sizeof(display), "%.*s", w - 2, s->files[fi]);
        for (int c = 1; c < s->osd_cols - 1; c++)
            osd_putchar(s, 3 + i, c, ' ', fg, bg, 0);
        uint8_t entry_fg = s->file_is_dir[fi] ? CGA_YELLOW :
                           (strcmp(s->files[fi], "<none>") == 0) ? CGA_LRED : fg;
        osd_puts(s, 3 + i, 2, display, entry_fg, bg, 0);
    }

    if (s->file_scroll > 0)
        osd_putchar(s, 3, s->osd_cols - 2, 0x18, CGA_YELLOW, bg, 0);
    if (s->file_scroll + visible < s->file_count)
        osd_putchar(s, 10, s->osd_cols - 2, 0x19, CGA_YELLOW, bg, 0);
}

static void osd_update_fsm_range(ao486_session_t *s, int first_row, int last_row,
                                  uint8_t highlight, uint8_t normal)
{
    volatile uint32_t *cfg1 = (volatile uint32_t *)(s->base + OSD_CFG1_OFF);
    *cfg1 = ((uint32_t)normal << 24) |
            ((uint32_t)highlight << 16) |
            ((uint32_t)(last_row & 0x1F) << 8) |
            (first_row & 0x1F);
}

static void osd_enter_file_browser(ao486_session_t *s, int target_item,
                                    const char *search_dir)
{
    s->osd_state = AO486_OSD_FILE_BROWSER;
    s->browser_target = target_item;
    s->file_scroll = 0;

    const char **exts;
    int num_exts;
    get_exts_for_target(target_item, &exts, &num_exts);
    scan_directory(s, search_dir, exts, num_exts);

    int last = OSD_FIRST_ROW + (s->file_count < BROWSER_VISIBLE ? s->file_count : BROWSER_VISIBLE) - 1;
    if (last < OSD_FIRST_ROW) last = OSD_FIRST_ROW;

    osd_update_fsm_range(s, OSD_FIRST_ROW, last,
                         ATTR(CGA_WHITE, CGA_CYAN, 0),
                         ATTR(CGA_LGRAY, CGA_BLUE, 0));
    osd_draw_file_browser(s);
}

static void osd_return_to_main(ao486_session_t *s)
{
    s->osd_state = AO486_OSD_MAIN;
    osd_update_fsm_range(s, OSD_FIRST_ROW, OSD_LAST_ROW,
                         ATTR(CGA_WHITE, CGA_CYAN, 0),
                         ATTR(CGA_WHITE, CGA_BLUE, 0));
    ao486_osd_draw_main_menu(s);
}

// ---------------------------------------------------------------
// Video resolution submenu
// ---------------------------------------------------------------
static void osd_draw_video_select(ao486_session_t *s)
{
    uint8_t fg = CGA_WHITE, bg = CGA_BLUE;
    uint8_t border_fg = CGA_LGRAY;

    osd_clear(s, fg, bg, 0);
    osd_box(s, 0, 0, s->osd_rows - 1, s->osd_cols - 1, border_fg, bg);
    osd_hline(s, 2, 0, s->osd_cols - 1, border_fg, bg);

    const char *title = "Video Output";
    int tcol = (s->osd_cols - (int)strlen(title)) / 2;
    if (tcol < 2) tcol = 2;
    osd_puts(s, 1, tcol, title, CGA_YELLOW, bg, 0);

    for (int i = 0; i < NUM_VIDEO_MODES; i++) {
        int row = OSD_FIRST_ROW + i;
        for (int c = 1; c < s->osd_cols - 1; c++)
            osd_putchar(s, row, c, ' ', fg, bg, 0);
        if (i == s->video_output)
            osd_putchar(s, row, 2, 0x10, CGA_LGREEN, bg, 0);
        osd_puts(s, row, 4, video_output_options[i].label, fg, bg, 0);
        if (i == s->video_output)
            osd_puts(s, row, 4 + (int)strlen(video_output_options[i].label) + 1,
                     "(current)", CGA_DGRAY, bg, 0);
    }
}

static void osd_enter_video_select(ao486_session_t *s)
{
    s->osd_state = AO486_OSD_VIDEO_SELECT;
    int last = OSD_FIRST_ROW + NUM_VIDEO_MODES - 1;
    osd_update_fsm_range(s, OSD_FIRST_ROW, last,
                         ATTR(CGA_WHITE, CGA_CYAN, 0),
                         ATTR(CGA_WHITE, CGA_BLUE, 0));
    osd_draw_video_select(s);
}

static void osd_draw_video_confirm(ao486_session_t *s)
{
    uint8_t fg = CGA_WHITE, bg = CGA_BLUE;
    uint8_t border_fg = CGA_LGRAY;

    osd_clear(s, fg, bg, 0);
    osd_box(s, 0, 0, s->osd_rows - 1, s->osd_cols - 1, border_fg, bg);
    osd_hline(s, 2, 0, s->osd_cols - 1, border_fg, bg);

    const char *title = "Confirm Resolution";
    int tcol = (s->osd_cols - (int)strlen(title)) / 2;
    if (tcol < 2) tcol = 2;
    osd_puts(s, 1, tcol, title, CGA_YELLOW, bg, 0);

    char msg[64];
    snprintf(msg, sizeof(msg), "Switch to %s?", video_output_options[s->video_pending].label);
    int mcol = (s->osd_cols - (int)strlen(msg)) / 2;
    if (mcol < 2) mcol = 2;
    osd_puts(s, 5, mcol, msg, CGA_WHITE, bg, 0);

    for (int c = 1; c < s->osd_cols - 1; c++) {
        osd_putchar(s, 8, c, ' ', fg, bg, 0);
        osd_putchar(s, 9, c, ' ', fg, bg, 0);
    }
    osd_puts(s, 8, 4, "Yes - switch now", CGA_LGREEN, bg, 0);
    osd_puts(s, 9, 4, "No  - keep current", CGA_LRED, bg, 0);
}

static void osd_enter_video_confirm(ao486_session_t *s, int pending_mode)
{
    s->video_pending = pending_mode;
    s->osd_state = AO486_OSD_VIDEO_CONFIRM;
    osd_update_fsm_range(s, 8, 9,
                         ATTR(CGA_WHITE, CGA_CYAN, 0),
                         ATTR(CGA_WHITE, CGA_BLUE, 0));
    osd_draw_video_confirm(s);
}

// ---------------------------------------------------------------
// Helper: derive browse directory for a given slot
// ---------------------------------------------------------------
static void derive_browse_dir(ao486_session_t *s, int target, char *out, size_t outlen)
{
    const char *src = NULL;
    if (target == MENU_FLOPPY_A) src = s->floppy_a_path;
    else if (target == MENU_FLOPPY_B) src = s->floppy_b_path;
    else if (target == MENU_IDE_HDD0) src = s->ide0_path;
    else if (target == MENU_IDE_HDD1) src = s->ide1_path;
    else if (target == MENU_CDROM) src = s->cdrom_path;

    if (src && src[0]) {
        snprintf(out, outlen, "%s", src);
        char *sl = strrchr(out, '/');
        if (sl && sl != out) *sl = '\0';
        else if (s->floppy_dir[0]) snprintf(out, outlen, "%s", s->floppy_dir);
        else snprintf(out, outlen, "/home/terasic");
    } else if (s->floppy_dir[0]) {
        snprintf(out, outlen, "%s", s->floppy_dir);
    } else {
        snprintf(out, outlen, "/home/terasic");
    }
}

// ---------------------------------------------------------------
// OSD action handler (main thread)
// ---------------------------------------------------------------
svr_request_t ao486_osd_handle_action(ao486_session_t *s, int action_row)
{
    // ---- Video mode selection submenu ----
    if (s->osd_state == AO486_OSD_VIDEO_SELECT) {
        int selected = action_row - OSD_FIRST_ROW;
        if (selected < 0 || selected >= NUM_VIDEO_MODES) {
            osd_return_to_main(s);
            return SVR_REQUEST_NONE;
        }
        if (selected == s->video_output) {
            osd_return_to_main(s);
            return SVR_REQUEST_NONE;
        }
        osd_enter_video_confirm(s, selected);
        return SVR_REQUEST_NONE;
    }

    // ---- Video confirmation dialog ----
    if (s->osd_state == AO486_OSD_VIDEO_CONFIRM) {
        if (action_row == 8) {
            // Yes — apply
            s->video_output = s->video_pending;
            *(volatile uint32_t *)(s->base + VIDEO_MODE_OFF) =
                (uint32_t)(s->video_output & 0x3);
            usleep(200000);
            ao486_osd_init(s);  // reposition OSD for new resolution
        }
        osd_return_to_main(s);
        return SVR_REQUEST_NONE;
    }

    // ---- File browser ----
    if (s->osd_state == AO486_OSD_FILE_BROWSER) {
        int file_idx = (action_row - OSD_FIRST_ROW) + s->file_scroll;
        if (file_idx < 0 || file_idx >= s->file_count) {
            osd_return_to_main(s);
            return SVR_REQUEST_NONE;
        }

        // Directory: navigate in
        if (s->file_is_dir[file_idx]) {
            char new_dir[768];
            if (strcmp(s->files[file_idx], "..") == 0) {
                snprintf(new_dir, sizeof(new_dir), "%s", s->browse_dir);
                char *sl = strrchr(new_dir, '/');
                if (sl && sl != new_dir) *sl = '\0';
                else snprintf(new_dir, sizeof(new_dir), "/");
            } else {
                snprintf(new_dir, sizeof(new_dir), "%s/%s",
                         s->browse_dir, s->files[file_idx]);
            }
            const char **exts;
            int num_exts;
            get_exts_for_target(s->browser_target, &exts, &num_exts);
            s->file_scroll = 0;
            scan_directory(s, new_dir, exts, num_exts);

            int last = OSD_FIRST_ROW + (s->file_count < BROWSER_VISIBLE ? s->file_count : BROWSER_VISIBLE) - 1;
            if (last < OSD_FIRST_ROW) last = OSD_FIRST_ROW;
            osd_update_fsm_range(s, OSD_FIRST_ROW, last,
                                 ATTR(CGA_WHITE, CGA_CYAN, 0),
                                 ATTR(CGA_LGRAY, CGA_BLUE, 0));
            osd_draw_file_browser(s);
            return SVR_REQUEST_NONE;
        }

        // <none>: eject
        if (strcmp(s->files[file_idx], "<none>") == 0) {
            switch (s->browser_target) {
            case MENU_FLOPPY_A:
                s->floppy_a_path[0] = '\0';
                cmd_queue_push_eject(&s->cmd_q, "fdd_a");  // eject via queue
                break;
            case MENU_FLOPPY_B:
                s->floppy_b_path[0] = '\0';
                cmd_queue_push_eject(&s->cmd_q, "fdd_b");
                break;
            case MENU_IDE_HDD0:
                s->ide0_path[0] = '\0';
                printf("ao486: IDE HDD 0 ejected (takes effect on reboot)\n");
                break;
            case MENU_IDE_HDD1:
                s->ide1_path[0] = '\0';
                printf("ao486: IDE HDD 1 ejected (takes effect on reboot)\n");
                break;
            case MENU_CDROM:
                s->cdrom_path[0] = '\0';
                cmd_queue_push_eject(&s->cmd_q, "cdrom");
                break;
            }
            osd_return_to_main(s);
            return SVR_REQUEST_NONE;
        }

        // File selected — store path and notify
        char full_path[768];
        snprintf(full_path, sizeof(full_path), "%s/%s",
                 s->browse_dir, s->files[file_idx]);

        switch (s->browser_target) {
        case MENU_FLOPPY_A:
            snprintf(s->floppy_a_path, sizeof(s->floppy_a_path), "%s", full_path);
            // Hot-mount floppy A
            {
                int fd = open(full_path, O_RDWR);
                if (fd < 0) fd = open(full_path, O_RDONLY);
                if (fd >= 0 && cmd_queue_push_mount(&s->cmd_q, "fdd_a", fd) != 0)
                    close(fd);
            }
            break;
        case MENU_FLOPPY_B:
            snprintf(s->floppy_b_path, sizeof(s->floppy_b_path), "%s", full_path);
            {
                int fd = open(full_path, O_RDWR);
                if (fd < 0) fd = open(full_path, O_RDONLY);
                if (fd >= 0 && cmd_queue_push_mount(&s->cmd_q, "fdd_b", fd) != 0)
                    close(fd);
            }
            break;
        case MENU_IDE_HDD0:
            snprintf(s->ide0_path, sizeof(s->ide0_path), "%s", full_path);
            printf("ao486: IDE HDD 0 set to '%s' (requires reboot)\n", full_path);
            break;
        case MENU_IDE_HDD1:
            snprintf(s->ide1_path, sizeof(s->ide1_path), "%s", full_path);
            printf("ao486: IDE HDD 1 set to '%s' (requires reboot)\n", full_path);
            break;
        case MENU_CDROM:
            snprintf(s->cdrom_path, sizeof(s->cdrom_path), "%s", full_path);
            {
                int fd = open(full_path, O_RDONLY);
                if (fd >= 0 && cmd_queue_push_mount(&s->cmd_q, "cdrom", fd) != 0)
                    close(fd);
            }
            break;
        }
        osd_return_to_main(s);
        return SVR_REQUEST_NONE;
    }

    // ---- Main menu ----
    int item = action_row - OSD_FIRST_ROW;

    switch (item) {
    case MENU_REBOOT: {
        svr_request_t req = { .type = SVR_RELOAD_CORE };
        return req;
    }

    case MENU_FLOPPY_A:
    case MENU_FLOPPY_B:
    case MENU_IDE_HDD0:
    case MENU_IDE_HDD1:
    case MENU_CDROM: {
        char dir[512];
        derive_browse_dir(s, item, dir, sizeof(dir));
        osd_enter_file_browser(s, item, dir);
        break;
    }

    case MENU_BOOT_ORDER:
        s->boot_order = (s->boot_order + 1) % NUM_BOOT_COMBOS;
        ao486_apply_boot_order(s->base, s->boot_order);
        ao486_osd_draw_main_menu(s);
        break;

    case MENU_CPU_SPEED:
        s->cpu_speed = (s->cpu_speed + 1) % NUM_CPU_SPEEDS;
        printf("ao486: CPU speed set to %s (applied on reboot)\n",
               cpu_speed_options[s->cpu_speed].label);
        ao486_osd_draw_main_menu(s);
        break;

    case MENU_VIDEO_OUTPUT:
        osd_enter_video_select(s);
        break;

    case MENU_DATETIME:
        ao486_set_rtc_from_system(s->base);
        ao486_osd_draw_main_menu(s);
        break;

    case MENU_SAVE_CONFIG:
        ao486_osd_save_config(s);
        osd_puts(s, 13, 2, "Config saved!", CGA_LGREEN, CGA_BLUE, 0);
        break;

    case MENU_CORE_SELECT: {
        // Transfer OSD ownership to supervisor (retrodesd draws the core list)
        svr_request_t req = { .type = SVR_ENTER_SUPERVISOR };
        return req;
    }
    }

    return SVR_REQUEST_NONE;
}

// ---------------------------------------------------------------
// OSD back handler
// ---------------------------------------------------------------
int ao486_osd_handle_back(ao486_session_t *s)
{
    if (s->osd_state != AO486_OSD_MAIN) {
        osd_return_to_main(s);
        return 0;  // handled internally
    }
    return 1;  // release to supervisor
}

// ---------------------------------------------------------------
// OSD scroll handler (file browser)
// ---------------------------------------------------------------
void ao486_osd_handle_scroll(ao486_session_t *s, int direction)
{
    if (s->osd_state != AO486_OSD_FILE_BROWSER) return;

    if (direction > 0) {
        if (s->file_scroll + BROWSER_VISIBLE < s->file_count) {
            s->file_scroll++;
            osd_draw_file_browser(s);
        }
    } else {
        if (s->file_scroll > 0) {
            s->file_scroll--;
            osd_draw_file_browser(s);
        }
    }
}
