// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
// ============================================================================
// retrodesd — RetroDE System Daemon
// ============================================================================
// Persistent supervisor that owns FPGA fabric lifecycle, OSD frontend,
// and delegates core-specific work to session backends.
//
// Usage: sudo ./retrodesd [--manifest=/path/to/manifest.cfg]
//                          [--core=<core_id>]
//                          [--no-daemon]
//
// Default manifest: /home/terasic/cores/manifest.cfg
// Default core: last-used from /home/terasic/retrode.state, or first in manifest
// ============================================================================

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <pthread.h>
#include <errno.h>

#include "bridge_common.h"
#include "fabric_mgr.h"
#include "session_backend.h"
#include "cmd_queue.h"
#include "core_adapter.h"
#include "osd_input.h"
#include "osd_draw.h"
#include "input_thread.h"
#include "ds2_poll_thread.h"

// ---------------------------------------------------------------
// Defaults
// ---------------------------------------------------------------
#define DEFAULT_MANIFEST  "/home/terasic/cores/manifest.cfg"
#define STATE_FILE        "/home/terasic/retrode.state"
#define MAX_CORES         16

// OSD bits — define only what input_common.h doesn't already provide.
#ifndef OSD_CTRL_ENABLE
#define OSD_CTRL_ENABLE      (1u << 0)
#endif
#ifndef OSD_CTRL_INPUT_LOCK
#define OSD_CTRL_INPUT_LOCK  (1u << 4)
#endif
#ifndef OSD_CTRL_FORCE_OPEN
#define OSD_CTRL_FORCE_OPEN  (1u << 2)
#endif
#ifndef OSD_CTRL_FORCE_CLOSE
#define OSD_CTRL_FORCE_CLOSE (1u << 3)
#endif
#ifndef OSD_TRIG_ACTION
#define OSD_TRIG_ACTION      (1u << 4)
#endif
#ifndef OSD_TRIG_BACK
#define OSD_TRIG_BACK        (1u << 5)
#endif
#ifndef OSD_TRIG_SCROLL_DOWN
#define OSD_TRIG_SCROLL_DOWN (1u << 6)
#endif
#ifndef OSD_TRIG_SCROLL_UP
#define OSD_TRIG_SCROLL_UP   (1u << 7)
#endif
#ifndef OSD_TRIG_ROW_MASK
#define OSD_TRIG_ROW_MASK    0x1F00u
#define OSD_TRIG_ROW_SHIFT   8
#endif
#ifndef OSD_TRIG_OPEN
#define OSD_TRIG_OPEN        (1u << 16)
#endif

// ---------------------------------------------------------------
// Backend registry
// ---------------------------------------------------------------
session_backend_t *g_backends[MAX_BACKENDS];
int g_num_backends = 0;

// Forward declarations — backends register themselves
extern session_backend_t ao486_backend;
extern session_backend_t rom_simple_backend;
extern session_backend_t splash_backend;
extern session_backend_t coco2_backend;

// ---------------------------------------------------------------
// Adapter registry (used by rom_simple_backend for ROM parsing)
// Defined here, declared extern in core_adapter.h.
// ---------------------------------------------------------------
core_adapter_t *g_adapters[MAX_ADAPTERS];
int g_num_adapters = 0;

extern core_adapter_t nes_adapter;
extern core_adapter_t a2600_adapter;
extern core_adapter_t gb_adapter;

static void register_backends(void)
{
    // Session backends
    g_backends[g_num_backends++] = &ao486_backend;
    g_backends[g_num_backends++] = &rom_simple_backend;
    g_backends[g_num_backends++] = &splash_backend;
    g_backends[g_num_backends++] = &coco2_backend;

    // ROM adapters (for rom_simple_backend's ROM parsing)
    g_adapters[g_num_adapters++] = &nes_adapter;
    g_adapters[g_num_adapters++] = &a2600_adapter;
    g_adapters[g_num_adapters++] = &gb_adapter;
}

// ---------------------------------------------------------------
// Core manifest (simple parser — full JSON parser is overkill)
// ---------------------------------------------------------------
static core_entry_t g_cores[MAX_CORES];
static int g_num_cores = 0;

// Minimal manifest parser: reads a simplified key=value format.
// Full JSON parsing can be added later; for now use a simple format:
//
// [ao486]
// name=ao486 (x86 PC)
// rbf=/home/terasic/cores/retroDE_ao486.core.rbf
// backend=ao486
// config=/home/terasic/ao486.cfg
// bios.0=bios:/home/terasic/bios/boot0.rom
// bios.1=vgabios:/home/terasic/bios/boot1_vbe.rom
// media=ide,floppy,cdrom
//
// [nes]
// name=NES
// rbf=/home/terasic/cores/retroDE_nes.core.rbf
// backend=rom_simple
// extensions=.nes
// media=rom

// Trim leading/trailing whitespace in-place, return trimmed pointer
static char *trim(char *s)
{
    while (*s == ' ' || *s == '\t') s++;
    int len = (int)strlen(s);
    while (len > 0 && (s[len-1] == ' ' || s[len-1] == '\t'))
        s[--len] = '\0';
    return s;
}

static int parse_manifest(const char *path)
{
    FILE *fp = fopen(path, "r");
    if (!fp) {
        fprintf(stderr, "retrodesd: cannot open manifest: %s\n", path);
        return -1;
    }

    core_entry_t *cur = NULL;
    char line[1024];

    while (fgets(line, sizeof(line), fp)) {
        // Trim
        int len = (int)strlen(line);
        while (len > 0 && (line[len-1] == '\n' || line[len-1] == '\r' || line[len-1] == ' '))
            line[--len] = '\0';
        // Skip empty/comment
        if (len == 0 || line[0] == '#')
            continue;

        // Section header: [core_id]
        if (line[0] == '[') {
            char *end = strchr(line, ']');
            if (!end) continue;
            *end = '\0';
            if (g_num_cores >= MAX_CORES) {
                fprintf(stderr, "retrodesd: too many cores (max %d) in %s\n", MAX_CORES, path);
                fclose(fp);
                return -1;
            }
            cur = &g_cores[g_num_cores++];
            memset(cur, 0, sizeof(*cur));
            strncpy(cur->id, line + 1, sizeof(cur->id) - 1);
            continue;
        }

        if (!cur) continue;

        // key=value
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        char *key = trim(line);
        char *val = trim(eq + 1);

        if (strcmp(key, "name") == 0) {
            strncpy(cur->name, val, sizeof(cur->name) - 1);
        } else if (strcmp(key, "rbf") == 0) {
            strncpy(cur->rbf, val, sizeof(cur->rbf) - 1);
        } else if (strcmp(key, "backend") == 0) {
            strncpy(cur->backend, val, sizeof(cur->backend) - 1);
        } else if (strcmp(key, "config") == 0) {
            strncpy(cur->config, val, sizeof(cur->config) - 1);
        } else if (strcmp(key, "rom_dir") == 0) {
            strncpy(cur->rom_dir, val, sizeof(cur->rom_dir) - 1);
        } else if (strcmp(key, "core_id") == 0) {
            cur->expected_core_id = (uint32_t)strtoul(val, NULL, 0);
        } else if (strcmp(key, "min_abi") == 0) {
            cur->min_abi_version = (uint32_t)strtoul(val, NULL, 0);
        } else if (strcmp(key, "media") == 0) {
            // Comma-separated: ide, floppy, cdrom
            char *tok = strtok(val, ",");
            while (tok && cur->num_media < MAX_MEDIA_TYPES) {
                strncpy(cur->media[cur->num_media], trim(tok), 31);
                cur->num_media++;
                tok = strtok(NULL, ",");
            }
        } else if (strcmp(key, "extensions") == 0) {
            char *tok = strtok(val, ",");
            while (tok && cur->num_extensions < MAX_EXTENSIONS) {
                strncpy(cur->extensions[cur->num_extensions], trim(tok), 15);
                cur->num_extensions++;
                tok = strtok(NULL, ",");
            }
        } else if (strncmp(key, "bios.", 5) == 0) {
            // bios.0=slot:path
            if (cur->num_bios < MAX_BIOS_SLOTS) {
                char *colon = strchr(val, ':');
                if (colon) {
                    *colon = '\0';
                    strncpy(cur->bios[cur->num_bios].slot, val, 31);
                    strncpy(cur->bios[cur->num_bios].file, colon + 1, 511);
                    cur->num_bios++;
                }
            }
        }
    }

    fclose(fp);

    // Validate required fields and prune invalid entries
    int valid = 0;
    for (int i = 0; i < g_num_cores; i++) {
        core_entry_t *c = &g_cores[i];
        if (!c->id[0] || !c->rbf[0] || !c->backend[0]) {
            fprintf(stderr, "retrodesd: core entry %d missing id/rbf/backend — skipping\n", i);
            continue;
        }
        if (!c->name[0])
            strncpy(c->name, c->id, sizeof(c->name) - 1);
        if (valid != i)
            g_cores[valid] = g_cores[i];
        valid++;
    }
    g_num_cores = valid;

    printf("retrodesd: loaded %d cores from %s\n", g_num_cores, path);
    return 0;
}

// Find core entry by ID
static core_entry_t *find_core(const char *id)
{
    for (int i = 0; i < g_num_cores; i++) {
        if (strcmp(g_cores[i].id, id) == 0)
            return &g_cores[i];
    }
    return NULL;
}

// ---------------------------------------------------------------
// State persistence (last-used core)
// ---------------------------------------------------------------
static void save_state(const char *core_id)
{
    FILE *fp = fopen(STATE_FILE, "w");
    if (fp) {
        fprintf(fp, "%s\n", core_id);
        fclose(fp);
    }
}

static void load_state(char *core_id, int maxlen)
{
    core_id[0] = '\0';
    FILE *fp = fopen(STATE_FILE, "r");
    if (fp) {
        if (fgets(core_id, maxlen, fp)) {
            int len = (int)strlen(core_id);
            while (len > 0 && (core_id[len-1] == '\n' || core_id[len-1] == '\r'))
                core_id[--len] = '\0';
        }
        fclose(fp);
    }
}

// ---------------------------------------------------------------
// Service thread wrapper
// ---------------------------------------------------------------
typedef struct {
    session_backend_t *backend;
    void              *session;
    _Atomic(int)       running;     // 1=run, 0=stop
    _Atomic(int)       poll_error;  // non-zero if poll() returned error
} service_ctx_t;

static void *service_thread_fn(void *arg)
{
    service_ctx_t *ctx = (service_ctx_t *)arg;
    printf("retrodesd: service thread started\n");

    while (atomic_load_explicit(&ctx->running, memory_order_acquire)) {
        int rc = ctx->backend->poll(ctx->session);
        if (rc < 0) {
            fprintf(stderr, "retrodesd: backend poll() returned error %d\n", rc);
            atomic_store_explicit(&ctx->poll_error, rc, memory_order_release);
            break;
        }
    }

    printf("retrodesd: service thread exiting\n");
    return NULL;
}

// ---------------------------------------------------------------
// Supervisor state
// ---------------------------------------------------------------
static volatile sig_atomic_t g_running = 1;

static void sighandler(int sig)
{
    (void)sig;
    g_running = 0;
}

// ---------------------------------------------------------------
// Supervisor menu (drawn over the active backend's OSD canvas)
// ---------------------------------------------------------------
// Uses the active backend's OSD register descriptor so it works
// regardless of which core is loaded underneath. Supervisor mode
// lives entirely in retrodesd — backends never touch osd_owner.

#define SUP_FIRST_ROW   3
#define SUP_COLS        40
#define SUP_ROWS        16  // match ao486's osd_rows (OSD_LAST_ROW=14 + border)

// Supervisor tile shadow buffer — OSD tile RAM is write-only from HPS
// (reads return garbage), so we maintain a local shadow and do all
// read-modify-write against it, then mirror writes to the hardware.
static uint32_t g_sup_tile_shadow[1024];

// Supervisor menu state
typedef enum {
    SUP_STATE_LIST = 0,     // core list display
    SUP_STATE_CONFIRM,      // confirming core switch
} supervisor_state_t;

static supervisor_state_t g_sup_state = SUP_STATE_LIST;
static char g_sup_pending_id[64] = {0};
static char g_sup_pending_name[128] = {0};

// ---- Low-level OSD tile helpers (wrappers over shared osd_draw.c) ----
// Post-Phase-A: the supervisor menu uses the same osd_draw primitives as
// ao486_osd.c and (eventually) splash. These wrappers build a draw ctx
// from the active backend's tile_off + the supervisor's shadow buffer
// and delegate. Behavior is byte-identical to the pre-extraction copies.
static inline osd_draw_ctx_t sup_draw_ctx(volatile uint8_t *bridge,
                                           session_backend_t *be)
{
    osd_draw_ctx_t ctx = {
        .tile32 = (volatile uint32_t *)(bridge + be->osd_tile_off),
        .shadow = g_sup_tile_shadow,
        .cols   = SUP_COLS,
        .rows   = SUP_ROWS,
    };
    return ctx;
}

static void sup_putchar(volatile uint8_t *bridge, session_backend_t *be,
                         int row, int col, int ch, uint8_t fg, uint8_t bg)
{
    osd_draw_ctx_t ctx = sup_draw_ctx(bridge, be);
    osd_draw_putchar(&ctx, row, col, ch, fg, bg, 0);
}

static void sup_clear(volatile uint8_t *bridge, session_backend_t *be,
                      uint8_t fg, uint8_t bg)
{
    osd_draw_ctx_t ctx = sup_draw_ctx(bridge, be);
    osd_draw_clear(&ctx, fg, bg, 0);
}

static void sup_puts(volatile uint8_t *bridge, session_backend_t *be,
                      int row, int col, const char *str, uint8_t fg, uint8_t bg)
{
    osd_draw_ctx_t ctx = sup_draw_ctx(bridge, be);
    osd_draw_puts(&ctx, row, col, str, fg, bg, 0);
}

static void sup_box(volatile uint8_t *bridge, session_backend_t *be,
                     int r1, int c1, int r2, int c2, uint8_t fg, uint8_t bg)
{
    osd_draw_ctx_t ctx = sup_draw_ctx(bridge, be);
    osd_draw_box(&ctx, r1, c1, r2, c2, fg, bg);
}

static void sup_hline(volatile uint8_t *bridge, session_backend_t *be,
                       int row, int c1, int c2, uint8_t fg, uint8_t bg)
{
    osd_draw_ctx_t ctx = sup_draw_ctx(bridge, be);
    osd_draw_hline(&ctx, row, c1, c2, fg, bg);
}

// ---- Draw the core selection menu ----
static void supervisor_draw_menu(volatile uint8_t *bridge, session_backend_t *be,
                                  core_entry_t *active_core)
{
    sup_clear(bridge, be, 15, 1);  // white on blue
    sup_box(bridge, be, 0, 0, SUP_ROWS - 1, SUP_COLS - 1, 7, 1);
    sup_hline(bridge, be, 2, 0, SUP_COLS - 1, 7, 1);

    const char *title = "RetroDE - Core Selection";
    int tcol = (SUP_COLS - (int)strlen(title)) / 2;
    if (tcol < 2) tcol = 2;
    sup_puts(bridge, be, 1, tcol, title, 14, 1);  // yellow on blue

    // Draw core list starting at SUP_FIRST_ROW
    int max_display = SUP_ROWS - SUP_FIRST_ROW - 2;
    int count = g_num_cores < max_display ? g_num_cores : max_display;

    for (int i = 0; i < count; i++) {
        core_entry_t *c = &g_cores[i];
        int row = SUP_FIRST_ROW + i;
        for (int col = 1; col < SUP_COLS - 1; col++)
            sup_putchar(bridge, be, row, col, ' ', 15, 1);

        // Active core marker
        if (active_core && strcmp(active_core->id, c->id) == 0)
            sup_putchar(bridge, be, row, 2, 0x10, 10, 1);  // green arrow

        sup_puts(bridge, be, row, 4, c->name[0] ? c->name : c->id, 15, 1);

        if (active_core && strcmp(active_core->id, c->id) == 0) {
            int namelen = (int)strlen(c->name[0] ? c->name : c->id);
            sup_puts(bridge, be, row, 4 + namelen + 1, "(active)", 8, 1);
        }
    }

    // Footer hint — "B: back" only makes sense if there's a real core
    // behind the supervisor. For splash (supervisor_first_boot), B in the
    // list is a no-op, so don't hint at it.
    if (be->supervisor_first_boot)
        sup_puts(bridge, be, SUP_ROWS - 2, 2, "A: select", 7, 1);
    else
        sup_puts(bridge, be, SUP_ROWS - 2, 2, "A: select   B: back to core", 7, 1);

    // Configure FSM row range for supervisor cursor
    volatile uint32_t *cfg1 = (volatile uint32_t *)(bridge + be->osd_cfg1_off);
    int last = SUP_FIRST_ROW + count - 1;
    *cfg1 = ((uint32_t)((0 & 7) << 4 | 15) << 24) |     // normal: white on blue
            ((uint32_t)((3 & 7) << 4 | 15) << 16) |     // highlight: white on cyan
            ((uint32_t)(last & 0x1F) << 8) |
            (SUP_FIRST_ROW & 0x1F);
}

// ---- Draw the confirmation dialog for a pending core switch ----
static void supervisor_draw_confirm(volatile uint8_t *bridge, session_backend_t *be)
{
    sup_clear(bridge, be, 15, 1);
    sup_box(bridge, be, 0, 0, SUP_ROWS - 1, SUP_COLS - 1, 7, 1);
    sup_hline(bridge, be, 2, 0, SUP_COLS - 1, 7, 1);

    const char *title = "Confirm Core Switch";
    int tcol = (SUP_COLS - (int)strlen(title)) / 2;
    if (tcol < 2) tcol = 2;
    sup_puts(bridge, be, 1, tcol, title, 14, 1);

    char msg[80];
    snprintf(msg, sizeof(msg), "Switch to %s?",
             g_sup_pending_name[0] ? g_sup_pending_name : g_sup_pending_id);
    int mcol = (SUP_COLS - (int)strlen(msg)) / 2;
    if (mcol < 2) mcol = 2;
    sup_puts(bridge, be, 5, mcol, msg, 15, 1);

    // Selectable rows: 8 (Yes) and 9 (No)
    for (int c = 1; c < SUP_COLS - 1; c++) {
        sup_putchar(bridge, be, 8, c, ' ', 15, 1);
        sup_putchar(bridge, be, 9, c, ' ', 15, 1);
    }
    sup_puts(bridge, be, 8, 4, "Yes - switch now", 10, 1);   // green
    sup_puts(bridge, be, 9, 4, "No  - cancel",     12, 1);   // red

    // Configure FSM range for Yes/No rows
    volatile uint32_t *cfg1 = (volatile uint32_t *)(bridge + be->osd_cfg1_off);
    *cfg1 = ((uint32_t)((0 & 7) << 4 | 15) << 24) |    // normal
            ((uint32_t)((3 & 7) << 4 | 15) << 16) |    // highlight
            ((uint32_t)(9 & 0x1F) << 8) |
            (8 & 0x1F);
}

// ---- Handle A press in supervisor menu ----
// Returns supervisor request or SVR_NONE if handled internally
static svr_request_t supervisor_handle_action(volatile uint8_t *bridge,
                                               session_backend_t *be,
                                               core_entry_t *active_core,
                                               int action_row)
{
    if (g_sup_state == SUP_STATE_LIST) {
        int idx = action_row - SUP_FIRST_ROW;
        if (idx < 0 || idx >= g_num_cores)
            return SVR_REQUEST_NONE;

        // If selecting the currently running core, do nothing (use Reboot
        // menu item on the core itself to reload)
        if (active_core && strcmp(active_core->id, g_cores[idx].id) == 0)
            return SVR_REQUEST_NONE;

        // Different core selected — show confirmation
        strncpy(g_sup_pending_id, g_cores[idx].id, sizeof(g_sup_pending_id) - 1);
        g_sup_pending_id[sizeof(g_sup_pending_id) - 1] = '\0';
        strncpy(g_sup_pending_name, g_cores[idx].name, sizeof(g_sup_pending_name) - 1);
        g_sup_pending_name[sizeof(g_sup_pending_name) - 1] = '\0';
        g_sup_state = SUP_STATE_CONFIRM;
        supervisor_draw_confirm(bridge, be);
        return SVR_REQUEST_NONE;
    }

    if (g_sup_state == SUP_STATE_CONFIRM) {
        if (action_row == 8) {
            // Yes — issue switch request
            svr_request_t req;
            req.type = SVR_SWITCH_CORE;
            strncpy(req.target_core_id, g_sup_pending_id,
                    sizeof(req.target_core_id) - 1);
            req.target_core_id[sizeof(req.target_core_id) - 1] = '\0';
            g_sup_state = SUP_STATE_LIST;
            return req;
        } else {
            // No — back to list
            g_sup_state = SUP_STATE_LIST;
            supervisor_draw_menu(bridge, be, active_core);
            return SVR_REQUEST_NONE;
        }
    }

    return SVR_REQUEST_NONE;
}

// ---------------------------------------------------------------
// Main
// ---------------------------------------------------------------
int main(int argc, char *argv[])
{
    // Unbuffered output for real-time logging
    setbuf(stdout, NULL);
    setbuf(stderr, NULL);

    const char *manifest_path = DEFAULT_MANIFEST;
    const char *initial_core_id = NULL;

    // Parse args
    for (int i = 1; i < argc; i++) {
        if (strncmp(argv[i], "--manifest=", 11) == 0) {
            manifest_path = argv[i] + 11;
        } else if (strncmp(argv[i], "--core=", 7) == 0) {
            initial_core_id = argv[i] + 7;
        } else if (strcmp(argv[i], "--help") == 0) {
            printf("Usage: %s [--manifest=PATH] [--core=ID] [--no-daemon]\n", argv[0]);
            return 0;
        }
    }

    signal(SIGINT, sighandler);
    signal(SIGTERM, sighandler);

    // Register backends
    register_backends();

    // Load manifest
    if (parse_manifest(manifest_path) != 0)
        return 1;
    if (g_num_cores == 0) {
        fprintf(stderr, "retrodesd: no cores defined in manifest\n");
        return 1;
    }

    // Determine which core to load.
    // Priority: --core= arg > state file > "splash" (first boot)
    char last_core[64] = "";
    if (initial_core_id) {
        strncpy(last_core, initial_core_id, sizeof(last_core) - 1);
    } else {
        load_state(last_core, sizeof(last_core));
    }

    // First-boot detection: if no --core= and no state file (or state file
    // contains "splash" from a defensive write), load the splash core so
    // the user gets the supervisor menu immediately.
    if (!last_core[0] || strcmp(last_core, "splash") == 0) {
        core_entry_t *splash = find_core("splash");
        if (splash) {
            printf("retrodesd: first boot — loading splash core\n");
            strncpy(last_core, "splash", sizeof(last_core) - 1);
        }
    }

    core_entry_t *core = find_core(last_core);
    if (!core) {
        printf("retrodesd: core '%s' not found, using first: '%s'\n",
               last_core, g_cores[0].id);
        core = &g_cores[0];
    }

    session_backend_t *configured_backend = find_backend(core->backend);
    if (!configured_backend) {
        fprintf(stderr, "retrodesd: no backend '%s' for core '%s'\n",
                core->backend, core->id);
        return 1;
    }

    // ---- Core lifecycle ----

    volatile uint8_t *bridge = NULL;
    int bridge_fd = -1;
    session_backend_t *backend = NULL;
    void *session = NULL;
    service_ctx_t svc_ctx = { 0 };
    pthread_t svc_thread;
    int svc_thread_active = 0;
    osd_owner_t osd_owner = OSD_OWNER_BACKEND;  // start with backend menu

    // Load and start the core
    printf("retrodesd: loading core '%s' (%s)\n", core->id, core->name);

    if (fabric_load(core->rbf) != 0) {
        fprintf(stderr, "retrodesd: fabric load failed\n");
        return 1;
    }

    bridge = bridge_map(&bridge_fd, BRIDGE_SPAN_FULL);
    if (!bridge) {
        fprintf(stderr, "retrodesd: bridge map failed\n");
        fabric_unload();
        return 1;
    }

    // Initialize the sole input-register owner. Creates /run/retrodesd/,
    // binds the socket, spawns the listener thread. Non-fatal if the
    // socket bind fails (e.g. /run not writable in a container) — we
    // continue with local-only input feeds.
    //
    // We don't yet know which backend is about to be bound (find_backend
    // happens below), so pass 0 for osd_status_off now and update via
    // osd_input_rebind() once the backend is selected. Until that rebind,
    // debounce runs in gameplay mode (safe default).
    if (osd_input_init(bridge, 0) != 0) {
        fprintf(stderr, "retrodesd: warning — osd_input_init failed\n");
    }

    // Start the input thread (evdev gamepad + optional keyboard reading).
    // Keyboard-derived OSD input is disabled for backends that own
    // keyboard evdev directly (e.g. ao486, CoCo2).
    input_thread_set_keyboard_osd_enabled(!configured_backend->owns_keyboard_evdev);

    // Start the input thread (evdev gamepad + keyboard reading).
    // Runs inside retrodesd — no separate input_daemon process needed.
    if (input_thread_start() != 0) {
        fprintf(stderr, "retrodesd: warning — input thread failed to start; "
                        "gamepad/keyboard input will be unavailable\n");
    }

    // Start the DS2 wired controller poll thread (reads FPGA bridge at 1 kHz).
    if (ds2_poll_thread_start() != 0) {
        fprintf(stderr, "retrodesd: warning — DS2 poll thread failed to start; "
                        "wired controller will be unavailable\n");
    }

    // Wait for core ready (non-fatal — not all cores assert this bit before
    // ROM load; backends that need stricter readiness do their own check in
    // start(), e.g. ao486's EMIF calibration wait)
    if (bridge_wait_ready(bridge, 2000) != 0)
        fprintf(stderr, "retrodesd: warning — CORE_STATUS_READY not set, continuing\n");

    // Validate identity against manifest
    bridge_identity_t ident = bridge_read_identity(bridge);
    printf("retrodesd: bridge identity:\n");
    bridge_print_identity(&ident);

    if (bridge_validate(bridge, core->expected_core_id, core->min_abi_version) != 0) {
        fprintf(stderr, "retrodesd: fabric identity mismatch for core '%s'\n", core->id);
        bridge_unmap(bridge, bridge_fd, BRIDGE_SPAN_FULL);
        fabric_unload();
        return 1;
    }

    backend = configured_backend;
    if (!backend) {
        fprintf(stderr, "retrodesd: no backend '%s' for core '%s'\n",
                core->backend, core->id);
        bridge_unmap(bridge, bridge_fd, BRIDGE_SPAN_FULL);
        fabric_unload();
        return 1;
    }

    // Now that we know which backend is bound, tell osd_input where the
    // active core's OSD_STATUS register lives so the debounce gate can
    // detect OSD-open state correctly (common ABI 0x104 vs legacy 0x404).
    osd_input_rebind(bridge, backend->osd_status_off);

    session = backend->init(bridge, core);
    if (!session) {
        fprintf(stderr, "retrodesd: backend init failed\n");
        bridge_unmap(bridge, bridge_fd, BRIDGE_SPAN_FULL);
        fabric_unload();
        return 1;
    }

    if (backend->start(session) != 0) {
        fprintf(stderr, "retrodesd: backend start failed\n");
        backend->destroy(session);
        bridge_unmap(bridge, bridge_fd, BRIDGE_SPAN_FULL);
        fabric_unload();
        return 1;
    }

    // Persist last-used core — but never persist "splash" (it's not a
    // real core the user "chose"; it's the first-boot fallback).
    if (!backend->supervisor_first_boot)
        save_state(core->id);

    // Enter OSD. Supervisor-first backends (splash) skip the backend's
    // own OSD and go straight to the supervisor core-selection menu.
    if (backend->supervisor_first_boot) {
        osd_owner = OSD_OWNER_SUPERVISOR;
        g_sup_state = SUP_STATE_LIST;
        supervisor_draw_menu(bridge, backend, core);
        printf("retrodesd: supervisor-first boot — showing core selection\n");
    } else {
        osd_owner = OSD_OWNER_BACKEND;
        if (backend->osd_enter)
            backend->osd_enter(session);
    }

    // Start service thread if needed (poll() releases reset on first iteration)
    if (backend->needs_service_thread) {
        svc_ctx.backend = backend;
        svc_ctx.session = session;
        atomic_store(&svc_ctx.running, 1);
        atomic_store(&svc_ctx.poll_error, 0);
        if (pthread_create(&svc_thread, NULL, service_thread_fn, &svc_ctx) != 0) {
            fprintf(stderr, "retrodesd: cannot create service thread: %s\n", strerror(errno));
            backend->stop(session);
            backend->destroy(session);
            bridge_unmap(bridge, bridge_fd, BRIDGE_SPAN_FULL);
            fabric_unload();
            return 1;
        }
        svc_thread_active = 1;
    }

    // ---- Main loop ----
    printf("retrodesd: entering main loop (core=%s)\n", core->id);

    svr_request_t pending_svr = SVR_REQUEST_NONE;

    while (g_running) {
        // If not using service thread, poll inline
        if (!backend->needs_service_thread && backend->poll) {
            int rc = backend->poll(session);
            if (rc < 0) {
                fprintf(stderr, "retrodesd: inline poll() error %d — reloading\n", rc);
                pending_svr.type = SVR_RELOAD_CORE;
            }
        }

        // Skip OSD processing if a supervisor action is already pending
        // (session may be in a broken state)
        if (pending_svr.type != SVR_NONE)
            goto handle_svr;

        // Poll OSD triggers using the active backend's register descriptor
        uint32_t trig_off = backend->osd_trigger_off ? backend->osd_trigger_off
                                                     : OSD_TRIGGER_OFF;
        volatile uint32_t *trigger = (volatile uint32_t *)(bridge + trig_off);
        uint32_t trig = *trigger;

        if (trig & OSD_TRIG_ACTION) {
            int row = (trig & OSD_TRIG_ROW_MASK) >> OSD_TRIG_ROW_SHIFT;
            *trigger = OSD_TRIG_ACTION;  // W1C

            if (osd_owner == OSD_OWNER_BACKEND && backend->osd_action) {
                svr_request_t req = backend->osd_action(session, row);
                if (req.type == SVR_ENTER_SUPERVISOR) {
                    // Backend requested supervisor menu — retrodesd takes OSD
                    osd_owner = OSD_OWNER_SUPERVISOR;
                    g_sup_state = SUP_STATE_LIST;  // always start at list
                    supervisor_draw_menu(bridge, backend, core);
                } else if (req.type != SVR_NONE) {
                    pending_svr = req;
                }
            } else if (osd_owner == OSD_OWNER_SUPERVISOR) {
                svr_request_t req = supervisor_handle_action(bridge, backend, core, row);
                if (req.type != SVR_NONE)
                    pending_svr = req;
            }
        }

        if (trig & OSD_TRIG_BACK) {
            *trigger = OSD_TRIG_BACK;  // W1C

            if (osd_owner == OSD_OWNER_BACKEND && backend->osd_back) {
                backend->osd_back(session);
                // Backend manages its own sub-menu stack internally.
                // Supervisor entry only happens via SVR_ENTER_SUPERVISOR.
            } else if (osd_owner == OSD_OWNER_SUPERVISOR) {
                if (g_sup_state == SUP_STATE_CONFIRM) {
                    // Back from confirm dialog → core list
                    g_sup_state = SUP_STATE_LIST;
                    supervisor_draw_menu(bridge, backend, core);
                } else if (!backend->supervisor_first_boot) {
                    // Back from list → backend OSD (only for real cores).
                    // For splash (supervisor_first_boot), B in the list is
                    // a no-op — there's no meaningful backend to return to.
                    osd_owner = OSD_OWNER_BACKEND;
                    if (backend->osd_enter)
                        backend->osd_enter(session);
                }
            }
        }

        if (trig & OSD_TRIG_SCROLL_DOWN) {
            *trigger = OSD_TRIG_SCROLL_DOWN;
            if (osd_owner == OSD_OWNER_BACKEND && backend->osd_scroll)
                backend->osd_scroll(session, +1);
        }

        if (trig & OSD_TRIG_SCROLL_UP) {
            *trigger = OSD_TRIG_SCROLL_UP;
            if (osd_owner == OSD_OWNER_BACKEND && backend->osd_scroll)
                backend->osd_scroll(session, -1);
        }

        if (trig & OSD_TRIG_OPEN) {
            *trigger = OSD_TRIG_OPEN;  // W1C
            if (osd_owner == OSD_OWNER_BACKEND && backend->osd_enter)
                backend->osd_enter(session);
        }

        // ---- Handle supervisor requests ----
handle_svr:
        if (pending_svr.type == SVR_RELOAD_CORE) {
            printf("retrodesd: reloading core '%s'\n", core->id);

            // Stop service thread
            if (svc_thread_active) {
                atomic_store(&svc_ctx.running, 0);
                pthread_join(svc_thread, NULL);
                svc_thread_active = 0;
            }

            backend->stop(session);
            backend->destroy(session);
            session = NULL;

            // Detach osd_input from the bridge BEFORE unmapping so the
            // listener thread doesn't write to a stale pointer during
            // the fabric-load window (which takes seconds).
            osd_input_rebind(NULL, 0);

            // Remap bridge
            bridge_unmap(bridge, bridge_fd, BRIDGE_SPAN_FULL);
            bridge = NULL;

            if (fabric_load(core->rbf) != 0) {
                fprintf(stderr, "retrodesd: reload fabric failed — exiting\n");
                g_running = 0;
                break;
            }

            bridge = bridge_map(&bridge_fd, BRIDGE_SPAN_FULL);
            if (!bridge) {
                fprintf(stderr, "retrodesd: reload bridge map failed — exiting\n");
                g_running = 0;
                break;
            }

            input_thread_set_keyboard_osd_enabled(!backend->owns_keyboard_evdev);

            // Reattach osd_input to the new bridge and clear stale state.
            osd_input_rebind(bridge, backend->osd_status_off);
            osd_input_reset_all();

            // Wait for core ready after reload (non-fatal)
            if (bridge_wait_ready(bridge, 2000) != 0)
                fprintf(stderr, "retrodesd: reload — warning, CORE_STATUS_READY not set\n");

            // Revalidate against manifest
            ident = bridge_read_identity(bridge);
            bridge_print_identity(&ident);
            if (bridge_validate(bridge, core->expected_core_id, core->min_abi_version) != 0) {
                fprintf(stderr, "retrodesd: reload — fabric identity mismatch\n");
                bridge_unmap(bridge, bridge_fd, BRIDGE_SPAN_FULL);
                bridge = NULL;
                fabric_unload();
                g_running = 0;
                break;
            }

            session = backend->init(bridge, core);
            if (!session || backend->start(session) != 0) {
                fprintf(stderr, "retrodesd: reload start failed — exiting\n");
                if (session) { backend->destroy(session); session = NULL; }
                bridge_unmap(bridge, bridge_fd, BRIDGE_SPAN_FULL);
                bridge = NULL;
                fabric_unload();
                g_running = 0;
                break;
            }

            // OSD enter BEFORE service thread (so state is ready before poll releases reset)
            osd_owner = OSD_OWNER_BACKEND;
            if (backend->osd_enter)
                backend->osd_enter(session);

            // Restart service thread
            if (backend->needs_service_thread) {
                svc_ctx.backend = backend;
                svc_ctx.session = session;
                atomic_store(&svc_ctx.running, 1);
                atomic_store(&svc_ctx.poll_error, 0);
                if (pthread_create(&svc_thread, NULL, service_thread_fn, &svc_ctx) != 0) {
                    fprintf(stderr, "retrodesd: reload — service thread failed\n");
                    backend->stop(session);
                    backend->destroy(session);
                    session = NULL;
                    bridge_unmap(bridge, bridge_fd, BRIDGE_SPAN_FULL);
                    bridge = NULL;
                    fabric_unload();
                    g_running = 0;
                    break;
                }
                svc_thread_active = 1;
            }

            pending_svr = SVR_REQUEST_NONE;
        }

        else if (pending_svr.type == SVR_SWITCH_CORE) {
            core_entry_t *new_core = find_core(pending_svr.target_core_id);
            if (!new_core) {
                fprintf(stderr, "retrodesd: unknown core '%s'\n",
                        pending_svr.target_core_id);
                pending_svr = SVR_REQUEST_NONE;
                continue;
            }

            printf("retrodesd: switching to core '%s' (%s)\n",
                   new_core->id, new_core->name);

            // Stop current
            if (svc_thread_active) {
                atomic_store(&svc_ctx.running, 0);
                pthread_join(svc_thread, NULL);
                svc_thread_active = 0;
            }
            backend->stop(session);
            backend->destroy(session);
            session = NULL;

            // Detach osd_input from the bridge BEFORE unmapping so the
            // listener thread doesn't write to a stale pointer during
            // the fabric-load window.
            osd_input_rebind(NULL, 0);

            bridge_unmap(bridge, bridge_fd, BRIDGE_SPAN_FULL);
            bridge = NULL;

            // Load new
            if (fabric_load(new_core->rbf) != 0) {
                fprintf(stderr, "retrodesd: switch fabric failed — exiting\n");
                g_running = 0;
                break;
            }

            bridge = bridge_map(&bridge_fd, BRIDGE_SPAN_FULL);
            if (!bridge) {
                fprintf(stderr, "retrodesd: switch bridge map failed — exiting\n");
                g_running = 0;
                break;
            }

            session_backend_t *new_backend = find_backend(new_core->backend);
            if (!new_backend) {
                fprintf(stderr, "retrodesd: no backend for '%s' — exiting\n", new_core->id);
                bridge_unmap(bridge, bridge_fd, BRIDGE_SPAN_FULL);
                bridge = NULL;
                fabric_unload();
                g_running = 0;
                break;
            }
            input_thread_set_keyboard_osd_enabled(!new_backend->owns_keyboard_evdev);

            // Redirect input owner + clear stale source state. At this
            // point in the switch path, `backend` still points at the OLD
            // backend (the new one isn't selected until after validation
            // below). Use the new_core's backend lookup result instead.
            // Temporarily rebind with status_off=0 to gate debounce into
            // a safe default; the real backend-specific rebind happens
            // after find_backend() succeeds further down.
            osd_input_rebind(bridge, 0);
            osd_input_reset_all();

            if (bridge_wait_ready(bridge, 2000) != 0)
                fprintf(stderr, "retrodesd: switch — warning, CORE_STATUS_READY not set\n");

            ident = bridge_read_identity(bridge);
            bridge_print_identity(&ident);
            if (bridge_validate(bridge, new_core->expected_core_id, new_core->min_abi_version) != 0) {
                fprintf(stderr, "retrodesd: switch — fabric identity mismatch for '%s'\n", new_core->id);
                bridge_unmap(bridge, bridge_fd, BRIDGE_SPAN_FULL);
                bridge = NULL;
                fabric_unload();
                g_running = 0;
                break;
            }

            core = new_core;
            backend = new_backend;

            // Update osd_input with the new backend's OSD_STATUS offset so
            // the debounce gate targets the correct register for this core.
            osd_input_rebind(bridge, backend->osd_status_off);

            session = backend->init(bridge, core);
            if (!session || backend->start(session) != 0) {
                fprintf(stderr, "retrodesd: switch start failed — exiting\n");
                if (session) { backend->destroy(session); session = NULL; }
                bridge_unmap(bridge, bridge_fd, BRIDGE_SPAN_FULL);
                bridge = NULL;
                fabric_unload();
                g_running = 0;
                break;
            }

            // Persist last-used core (skip for splash — same logic as initial load)
            if (!backend->supervisor_first_boot)
                save_state(core->id);

            // OSD enter BEFORE service thread. Supervisor-first backends
            // go straight to the supervisor menu (same as initial load).
            if (backend->supervisor_first_boot) {
                osd_owner = OSD_OWNER_SUPERVISOR;
                g_sup_state = SUP_STATE_LIST;
                supervisor_draw_menu(bridge, backend, core);
            } else {
                osd_owner = OSD_OWNER_BACKEND;
                if (backend->osd_enter)
                    backend->osd_enter(session);
            }

            if (backend->needs_service_thread) {
                svc_ctx.backend = backend;
                svc_ctx.session = session;
                atomic_store(&svc_ctx.running, 1);
                atomic_store(&svc_ctx.poll_error, 0);
                if (pthread_create(&svc_thread, NULL, service_thread_fn, &svc_ctx) != 0) {
                    fprintf(stderr, "retrodesd: switch — service thread failed\n");
                    backend->stop(session);
                    backend->destroy(session);
                    session = NULL;
                    bridge_unmap(bridge, bridge_fd, BRIDGE_SPAN_FULL);
                    bridge = NULL;
                    fabric_unload();
                    g_running = 0;
                    break;
                }
                svc_thread_active = 1;
            }

            pending_svr = SVR_REQUEST_NONE;
        }

        else if (pending_svr.type == SVR_SHUTDOWN) {
            printf("retrodesd: shutdown requested\n");
            g_running = 0;
        }

        // Check for service thread errors (don't stomp an existing request)
        if (svc_thread_active && pending_svr.type == SVR_NONE &&
            atomic_load_explicit(&svc_ctx.poll_error, memory_order_acquire) != 0) {
            fprintf(stderr, "retrodesd: service thread reported poll error — reloading\n");
            pending_svr.type = SVR_RELOAD_CORE;
        }

        // Small sleep to avoid busy-spinning the main thread
        // (service thread has its own tight loop on backend->poll)
        usleep(1000);  // 1ms — responsive enough for OSD, not wasteful
    }

    // ---- Cleanup ----
    printf("retrodesd: shutting down\n");

    if (svc_thread_active) {
        atomic_store(&svc_ctx.running, 0);
        pthread_join(svc_thread, NULL);
    }

    if (session) {
        backend->stop(session);
        backend->destroy(session);
    }

    // Stop input threads first, then the merge owner, then unmap.
    ds2_poll_thread_stop();
    input_thread_stop();
    osd_input_shutdown();

    if (bridge)
        bridge_unmap(bridge, bridge_fd, BRIDGE_SPAN_FULL);

    fabric_unload();
    printf("retrodesd: done\n");
    return 0;
}
