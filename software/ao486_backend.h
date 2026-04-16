// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
// ============================================================================
// ao486_backend.h — ao486 Backend Internal Header
// ============================================================================
// Defines ao486_session_t and all cross-file function prototypes.
// Included by ao486_backend.c, ao486_ide_service.c, ao486_fdd_service.c,
// ao486_cdrom_service.c, ao486_cmos.c, ao486_bios_load.c, ao486_osd.c.
//
// This is an INTERNAL header — not part of the public retrodesd API.
// External code only sees session_backend_t ao486_backend (from ao486_backend.c).
// ============================================================================

#ifndef AO486_BACKEND_H
#define AO486_BACKEND_H

#include "ao486_defs.h"
#include "session_backend.h"
#include "cmd_queue.h"

// ---------------------------------------------------------------
// OSD constants
// ---------------------------------------------------------------
#define CGA_BLACK   0
#define CGA_BLUE    1
#define CGA_GREEN   2
#define CGA_CYAN    3
#define CGA_RED     4
#define CGA_MAGENTA 5
#define CGA_BROWN   6
#define CGA_LGRAY   7
#define CGA_DGRAY   8
#define CGA_LBLUE   9
#define CGA_LGREEN  10
#define CGA_LCYAN   11
#define CGA_LRED    12
#define CGA_LMAGENTA 13
#define CGA_YELLOW  14
#define CGA_WHITE   15

#define ATTR(fg, bg, transp) \
    (uint8_t)(((transp) << 7) | (((bg) & 7) << 4) | ((fg) & 0xF))
#define CELL(ch, fg, bg, transp) \
    (uint16_t)((ATTR(fg, bg, transp) << 8) | (uint8_t)(ch))

// Box-drawing (CP437)
#define DBOX_TL   0xC9
#define DBOX_TR   0xBB
#define DBOX_BL   0xC8
#define DBOX_BR   0xBC
#define DBOX_H    0xCD
#define DBOX_V    0xBA
#define DBOX_LT   0xCC
#define DBOX_RT   0xB9

#define OSD_FIRST_ROW   3
#define OSD_LAST_ROW    14
#define OSD_MENU_COUNT  12
#define OSD_LABEL_WIDTH 14
#define OSD_SCALE_ENC(s) ((s) - 2)

#define MAX_FILES       128
#define MAX_FNAME_LEN   256
#define BROWSER_VISIBLE 8

// ---------------------------------------------------------------
// Keyboard / gamepad constants
// ---------------------------------------------------------------
#define MAX_KEYBOARD_DEVS 8
#define MAX_KEYBOARD_INFO 128

typedef struct {
    uint8_t code;
    uint8_t extended;
} ps2_map_t;

// ---------------------------------------------------------------
// Boot order options
// ---------------------------------------------------------------
#define NUM_BOOT_COMBOS 5
extern const struct boot_combo {
    unsigned first;
    unsigned second;
    const char *label;
} boot_combos[NUM_BOOT_COMBOS];

// CPU speed options
#define NUM_CPU_SPEEDS 4
extern const struct cpu_speed_opt {
    int index;
    const char *label;
} cpu_speed_options[NUM_CPU_SPEEDS];

// Video output options
#define NUM_VIDEO_MODES 2
extern const struct video_mode_opt {
    int index;
    const char *label;
} video_output_options[NUM_VIDEO_MODES];

// ---------------------------------------------------------------
// ao486 session state — ALL mutable state lives here
// ---------------------------------------------------------------
typedef struct ao486_session {
    volatile uint8_t *base;
    const core_entry_t *manifest;

    // ---- Service-thread-owned state ----
    // Only poll() and functions called from poll() touch these.

    struct ide_drive   ide0;
    struct ide_drive   ide1;
    struct floppy_drive fdd_a;
    struct floppy_drive fdd_b;
    struct cdrom_drive cdrom;

    struct xfer_state       xfer;         // IDE primary transfer state
    struct cdrom_xfer_state cdrom_xfer;   // CD-ROM read continuation
    int                     cdrom_state;  // enum cdrom_state_e

    int verbose;  // per-command logging

    // Keyboard state (service thread)
    ps2_map_t ps2_keymap[256];
    int  keyboard_fds[MAX_KEYBOARD_DEVS];
    int  keyboard_grabbed[MAX_KEYBOARD_DEVS];
    int  keyboard_has_leds[MAX_KEYBOARD_DEVS];
    char keyboard_group[MAX_KEYBOARD_DEVS][MAX_KEYBOARD_INFO];
    char keyboard_name[MAX_KEYBOARD_DEVS][MAX_KEYBOARD_INFO];
    int  keyboard_count;
    int  keyboard_ready;

    // Keyboard-driven OSD intent bitmap (service thread).
    // Post-Phase-A: no longer written to the bridge directly. Feeds
    // osd_input_update_local(OSD_INPUT_SRC_KEYBOARD, joy0_raw) once
    // per pump cycle when any bit changes. Gamepad reading moved
    // out of ao486 entirely — see input_daemon for the sole producer.
    uint32_t joy0_raw;

    // ---- Command queue (main → service) ----
    cmd_queue_t cmd_q;

    // ---- Shared-visible state (service writes atomically, main reads) ----
    session_visible_t visible;

    // ---- Main-thread-owned state (OSD) ----

    int osd_state;  // AO486_OSD_*
    int browser_target;
    int boot_order;
    int cpu_speed;
    int video_output;
    int file_scroll;
    int video_pending;

    char floppy_a_path[512];
    char floppy_b_path[512];
    char ide0_path[512];
    char ide1_path[512];
    char cdrom_path[512];
    char floppy_dir[512];
    char browse_dir[512];

    char files[MAX_FILES][MAX_FNAME_LEN];
    int  file_is_dir[MAX_FILES];
    int  file_count;

    // OSD tile access
    volatile uint32_t *tile32;
    uint32_t tile_shadow[1024];
    int osd_cols;
    int osd_rows;

    // CD-ROM sector read buffer (used by SEND_DATA state)
    uint8_t cd_sector_buf[2048];

    // Deferred CDROM reinit: set after an abort fence, cleared after one poll cycle
    int cdrom_reinit_pending;

    // Reset release deferred to first poll()
    int reset_pending;

} ao486_session_t;

// OSD state machine values
enum {
    AO486_OSD_MAIN = 0,
    AO486_OSD_FILE_BROWSER,
    AO486_OSD_VIDEO_SELECT,
    AO486_OSD_VIDEO_CONFIRM,
};

// Menu item indices (match row offsets from OSD_FIRST_ROW)
enum {
    MENU_REBOOT = 0,
    MENU_FLOPPY_A,
    MENU_FLOPPY_B,
    MENU_IDE_HDD0,
    MENU_IDE_HDD1,
    MENU_CDROM,
    MENU_BOOT_ORDER,
    MENU_CPU_SPEED,
    MENU_VIDEO_OUTPUT,
    MENU_DATETIME,
    MENU_SAVE_CONFIG,
    MENU_CORE_SELECT  // transfer OSD to supervisor (core selection menu)
};

// ---------------------------------------------------------------
// ao486_bios_load.c
// ---------------------------------------------------------------
int ao486_load_file_to_lpddr4b(volatile uint8_t *base, uint32_t target_addr,
                                const char *filepath, uint32_t max_size,
                                uint32_t *out_size);
int ao486_load_bios(ao486_session_t *s);

// ---------------------------------------------------------------
// ao486_cmos.c
// ---------------------------------------------------------------
void ao486_build_identify(struct ide_drive *drv);
void ao486_build_atapi_identify(struct cdrom_drive *drv);
int  ao486_open_ide_image(const char *path, struct ide_drive *drv);
int  ao486_open_floppy_image(const char *path, struct floppy_drive *drv);
int  ao486_open_cdrom_image(const char *path, struct cdrom_drive *drv);
void ao486_configure_floppy_drive(volatile uint8_t *base,
                                   const struct floppy_drive *drv, int drive_idx);
void ao486_init_cmos_hdd(volatile uint8_t *base, const struct ide_drive *drv0,
                          const struct ide_drive *drv1);
void ao486_init_cmos_memory(volatile uint8_t *base);
void ao486_init_cmos_floppy(volatile uint8_t *base,
                             const struct floppy_drive *drv_a,
                             const struct floppy_drive *drv_b);
void ao486_set_rtc_from_system(volatile uint8_t *base);
void ao486_apply_boot_order(volatile uint8_t *base, int boot_order);
void ao486_init_drives_and_cmos(ao486_session_t *s);

// ---------------------------------------------------------------
// ao486_ide_service.c
// ---------------------------------------------------------------
void ao486_ide_handle_new_command(ao486_session_t *s);
void ao486_ide_handle_data_xfer(ao486_session_t *s);
void ao486_ide_handle_reset(ao486_session_t *s);

// ---------------------------------------------------------------
// ao486_fdd_service.c
// ---------------------------------------------------------------
void ao486_fdd_handle_request(ao486_session_t *s);

// ---------------------------------------------------------------
// ao486_cdrom_service.c
// ---------------------------------------------------------------
void ao486_cdrom_init_secondary(ao486_session_t *s);
void ao486_cdrom_handle_new_command(ao486_session_t *s);
void ao486_cdrom_handle_data_xfer(ao486_session_t *s);
void ao486_cdrom_handle_reset(ao486_session_t *s);

// ---------------------------------------------------------------
// ao486_osd.c
// ---------------------------------------------------------------
void ao486_osd_init(ao486_session_t *s);
void ao486_osd_draw_main_menu(ao486_session_t *s);
svr_request_t ao486_osd_handle_action(ao486_session_t *s, int action_row);
int  ao486_osd_handle_back(ao486_session_t *s);
void ao486_osd_handle_scroll(ao486_session_t *s, int direction);
void ao486_osd_load_config(ao486_session_t *s);
void ao486_osd_save_config(ao486_session_t *s);

// ---------------------------------------------------------------
// ao486_keyboard.c
// ---------------------------------------------------------------
// Post-Phase-A: only keyboard functions remain. Gamepad reading has been
// removed from ao486 entirely — input_daemon is the sole gamepad producer
// system-wide (see docs/phase_a_audit.md).
void ao486_init_ps2_keymap(ao486_session_t *s);
void ao486_keyboard_open_devices(ao486_session_t *s);
void ao486_keyboard_close_devices(ao486_session_t *s);
void ao486_keyboard_pump_events(ao486_session_t *s);

#endif // AO486_BACKEND_H
