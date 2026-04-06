# retrodesd — RetroDE System Daemon Design

## Overview

`retrodesd` is a persistent supervisor daemon that owns the full lifecycle of FPGA cores on the DE25 platform. It replaces the current ad-hoc flow of manually running `core_loader.sh` + per-core loaders.

## Architecture

```
┌──────────────────────────────────────────────────┐
│                   retrodesd                       │
│  (persistent daemon, owns FPGA + OSD + lifecycle) │
│                                                    │
│  Main thread:                                      │
│  ┌──────────┐  ┌───────────┐  ┌──────────┐       │
│  │ Core     │  │ OSD       │  │ Fabric   │       │
│  │ Registry │  │ Frontend  │  │ Manager  │       │
│  └──────────┘  └───────────┘  └──────────┘       │
│        │              │              │             │
│        └──────────────┼──────────────┘             │
│                       │                            │
│              ┌────────┴────────┐                   │
│              │ Session Backend │                   │
│              │ (per-core)      │                   │
│              └────────┬────────┘                   │
│                       │                            │
│  ┌────────────────────┼─────────────────────┐     │
│  │ Service thread     │ (ao486 + complex    │     │
│  │ (backend->poll)    │  cores only)        │     │
│  │ Isolated from OSD/ │                     │     │
│  │ filesystem work    │                     │     │
│  └────────────────────┴─────────────────────┘     │
└──────────────────────────────────────────────────┘
```

## Threading Model

**Main thread**: OSD rendering, input polling, OSD menu state machine, filesystem operations (file browser, config save/load), supervisor logic (core switch, reload).

**Service thread** (complex backends only): `backend->poll()` in a tight loop. Handles real-time device servicing (IDE register polling, floppy DMA, CD-ROM ATAPI). Only touches bridge registers and open file handles — no filesystem operations, no OSD.

**Simple ROM cores** (NES, GB, Atari): No service thread needed. `poll()` is a no-op or handles trivial state (save BRAM flush). Runs inline on the main thread.

**Synchronization**: 
- **Main→Service**: lockfree SPSC command queue (mount/eject media, apply config, shutdown)
- **Service→Main**: atomic snapshot fields in `session_visible_t` (present flags, error flags). No reverse queue — main thread reads atomic fields directly.
- OSD trigger registers polled by main thread only.

This isolates ao486's tight IDE/FDD timing requirements from OSD file browser stalls.

## Components

### 1. Core Registry (`/home/terasic/cores/manifest.json`)

```json
{
  "cores": [
    {
      "id": "ao486",
      "name": "ao486 (x86 PC)",
      "rbf": "/home/terasic/cores/retroDE_ao486.core.rbf",
      "backend": "ao486",
      "media": ["ide", "floppy", "cdrom"],
      "config": "/home/terasic/ao486.cfg",
      "bios": [
        {"slot": "bios", "file": "/home/terasic/bios/boot0.rom"},
        {"slot": "vgabios", "file": "/home/terasic/bios/boot1_vbe.rom"}
      ]
    },
    {
      "id": "nes",
      "name": "NES",
      "rbf": "/home/terasic/cores/retroDE_nes.core.rbf",
      "backend": "rom_simple",
      "media": ["rom"],
      "extensions": [".nes"],
      "config": null
    },
    {
      "id": "gb",
      "name": "Game Boy",
      "rbf": "/home/terasic/cores/retroDE_gb.core.rbf",
      "backend": "rom_simple",
      "media": ["rom"],
      "extensions": [".gb", ".gbc"],
      "config": null
    }
  ]
}
```

### 2. Session Backend API (`session_backend.h`)

```c
// ---- Supervisor requests (backend → retrodesd) ----
typedef enum {
    SVR_NONE = 0,
    SVR_RELOAD_CORE,       // reload same core (full RBF + restart)
    SVR_SWITCH_CORE,       // switch to a different core (by id)
    SVR_SHUTDOWN,          // system shutdown
} supervisor_request_t;

typedef struct {
    supervisor_request_t type;
    char                 target_core_id[64];  // for SVR_SWITCH_CORE
} svr_request_t;

// ---- OSD delegation ----
// Backend owns its entire menu subtree. retrodesd provides:
//   - Top-level items: "Core Select", "Reload Core", "System Settings"
//   - A "core menu" region where the backend renders its own content
//
// Backend communicates menu state via:
typedef enum {
    OSD_OWNER_SUPERVISOR,  // retrodesd owns the OSD (core select, etc.)
    OSD_OWNER_BACKEND,     // backend owns the OSD (core-specific menu)
} osd_owner_t;

// ---- Session backend vtable ----
typedef struct session_backend_s {
    const char *name;

    // ---- Lifecycle ----

    // Initialize backend state. Called after fabric load + bridge mmap.
    // Returns opaque session handle, NULL on error.
    void *(*init)(volatile uint8_t *base, const core_entry_t *manifest);

    // Start the core. Load BIOS/ROM, configure hardware, release reset.
    int (*start)(void *session);

    // Whether this backend needs a dedicated service thread for poll().
    // If 0, poll() runs inline on the main thread (simple ROM cores).
    // If 1, retrodesd spawns a service thread that calls poll() in a loop.
    int needs_service_thread;

    // Service poll — called in a tight loop (service thread if
    // needs_service_thread=1, main thread otherwise).
    // MUST be non-blocking. Only touch bridge regs + open file handles.
    // No filesystem ops, no OSD, no malloc.
    // Returns 0 normally, negative on fatal error.
    int (*poll)(void *session);

    // Stop the core. Flush state, close files, assert reset.
    void (*stop)(void *session);

    // Tear down. Free all resources.
    void (*destroy)(void *session);

    // ---- OSD Integration (called from main thread only) ----

    // Backend takes OSD ownership. Draw the core-specific menu.
    // Called when user navigates into the core's menu section.
    void (*osd_enter)(void *session);

    // Handle an OSD trigger (A button press) while backend owns the OSD.
    // action_row: the selected row in the OSD grid.
    // Returns: svr_request (SVR_NONE if handled internally).
    svr_request_t (*osd_action)(void *session, int action_row);

    // Handle OSD back (B button) while backend owns the OSD.
    // Returns: 1 if backend releases OSD back to supervisor, 0 if handled.
    int (*osd_back)(void *session);

    // Handle OSD scroll while backend owns the OSD.
    void (*osd_scroll)(void *session, int direction);

    // ---- Service thread commands (main thread → service thread) ----
    // These are called from the main thread; implementation must be
    // thread-safe (typically enqueue to a lockfree ring buffer that
    // poll() drains).

    // Mount a media device. Main thread opens the file and passes fd.
    // fd=-1 means eject. Backend enqueues internally to service thread.
    void (*mount_media)(void *session, const char *slot, int fd);

    // Apply a config change (e.g., CPU speed, boot order).
    void (*apply_config)(void *session, const char *key, const char *value);

    // ---- Optional ----
    int (*save_state)(void *session, const char *path);
    int (*load_state)(void *session, const char *path);

} session_backend_t;
```

### 3. Fabric Manager (`fabric_mgr.c`)

C implementation replacing `core_loader.sh`:

```c
// Load RBF via device tree overlay + FPGA manager sysfs.
// Stops any running backend first.
int fabric_load(const char *rbf_path);

// Unload current fabric overlay.
int fabric_unload(void);

// Query FPGA manager state.
const char *fabric_status(void);
```

**Hard rule after every `fabric_load()`:**
1. `munmap()` old bridge mapping
2. `fabric_load()` new RBF
3. `mmap()` fresh bridge
4. Read and validate `CORE_ID` + `ABI_VERSION` registers
5. Only then call `backend->init()`

### 4. OSD Ownership Model

The OSD hardware (tile RAM, menu FSM) is a single shared resource. Ownership passes between retrodesd and the active backend:

**Supervisor-owned** (default when OSD opens):
```
╔════════════ RetroDE ══════════════╗
║  ► ao486 (x86 PC)         [active]║
║    NES                             ║
║    Game Boy                        ║
╠════════════════════════════════════╣
║    Core Menu...                    ║
║    Reload Core                     ║
║    System Settings                 ║
║    Shutdown                        ║
╚════════════════════════════════════╝
```

User selects "Core Menu..." → ownership transfers to backend via `osd_enter()`.

**Backend-owned** (ao486 example):
```
╔════════ ao486 Configuration ══════╗
║  Reboot                            ║
║  Floppy A:      (none)             ║
║  IDE HDD 0:     smallHD.img        ║
║  ...                                ║
║  Save Config                       ║
╚════════════════════════════════════╝
```

B button → `osd_back()` returns 1 → ownership returns to supervisor.

Backend can also return `SVR_RELOAD_CORE` or `SVR_SWITCH_CORE` from `osd_action()` to request supervisor-level operations.

### 5. Command Queue (Main ↔ Service Thread)

SPSC (single-producer single-consumer) ring buffer using C11 atomics:

```c
#include <stdatomic.h>

#define CMD_QUEUE_SIZE 16  // must be power of 2

typedef enum {
    CMD_NOP = 0,
    CMD_MOUNT_MEDIA,     // slot + fd (main thread opens file, passes fd)
    CMD_EJECT_MEDIA,     // slot (service thread closes fd)
    CMD_APPLY_CONFIG,    // key + value
    CMD_SHUTDOWN,        // stop polling
} cmd_type_t;

typedef struct {
    cmd_type_t type;
    char slot[32];
    char value[512];
    int  fd;             // for CMD_MOUNT_MEDIA: pre-opened file descriptor
} cmd_entry_t;

typedef struct {
    cmd_entry_t entries[CMD_QUEUE_SIZE];
    _Atomic(int) head;   // written by producer (main thread), release
    _Atomic(int) tail;   // written by consumer (service thread), release
    _Atomic(int) overflow_count;  // incremented on drop, logged by main thread
} cmd_queue_t;

// Producer (main thread):
//   int h = atomic_load_explicit(&q->head, memory_order_relaxed);
//   int next = (h + 1) & (CMD_QUEUE_SIZE - 1);
//   if (next == atomic_load_explicit(&q->tail, memory_order_acquire)) {
//       atomic_fetch_add(&q->overflow_count, 1);
//       return -1;  // queue full, drop command
//   }
//   q->entries[h] = cmd;
//   atomic_store_explicit(&q->head, next, memory_order_release);
//
// Consumer (service thread):
//   int t = atomic_load_explicit(&q->tail, memory_order_relaxed);
//   if (t == atomic_load_explicit(&q->head, memory_order_acquire))
//       return;  // empty
//   cmd = q->entries[t];
//   atomic_store_explicit(&q->tail, (t + 1) & (CMD_QUEUE_SIZE - 1),
//                         memory_order_release);
```

Service thread drains queue at the top of each `poll()` iteration.

### 6. Media File Ownership

**Main thread** owns all filesystem operations: `open()`, `close()`, `opendir()`, `readdir()`, config file I/O. The service thread never opens or closes files.

Flow for mounting media:
1. Main thread: user selects image via file browser
2. Main thread: `fd = open(path, O_RDWR)` (or `O_RDONLY` for CD-ROM)
3. Main thread: enqueues `CMD_MOUNT_MEDIA { slot="ide0", fd=fd }`
4. Service thread: picks up command in `poll()`, swaps the active fd
5. Service thread: closes the OLD fd (if any) — this is the one exception
   to "service thread never does filesystem ops." Closing an fd is safe
   and non-blocking. Alternative: enqueue old fd back to main thread
   for closing, but that adds complexity for no benefit.

For eject:
1. Main thread: enqueues `CMD_EJECT_MEDIA { slot="ide0" }`
2. Service thread: closes fd, sets slot to empty

### 7. Session State Ownership

Session state is explicitly partitioned:

**Service-owned** (only service thread reads/writes):
- Bridge register access patterns
- Open file descriptors for mounted media
- DMA buffer positions, sector cache
- ATAPI state machine
- IDE/FDD command state

**Shared-visible** (service thread writes atomically, main thread reads):
```c
typedef struct {
    // Atomic snapshots for OSD display (updated by service thread)
    _Atomic(int) ide0_present;
    _Atomic(int) ide1_present;
    _Atomic(int) fdd_present;
    _Atomic(int) cdrom_present;
    char ide0_path[512];    // written only while service thread is paused
    char ide1_path[512];    // (during mount command processing)
    char cdrom_path[512];
    char fdd_a_path[512];
    char fdd_b_path[512];
    _Atomic(int) error_flags;
} session_visible_t;
```

Path strings are written by the main thread BEFORE enqueueing the mount command, and read by the main thread for OSD display. The service thread never reads or writes path strings — it only uses the fd.

**OSD-owned** (only main thread reads/writes):
- Menu state machine (OSD_STATE_MAIN, FILE_BROWSER, etc.)
- File browser state (directory listing, scroll position)
- Config values (boot order, CPU speed, video mode)
- Cursor position, highlight state

**Rule**: OSD callbacks NEVER directly mutate service-owned state. They enqueue commands. The service thread NEVER calls OSD functions or reads OSD state.

## ao486 Backend Extraction

Current `ao486_loader.c` (~5400 lines) splits into:

| Component | Destination |
|-----------|-------------|
| CLI arg parsing, one-shot commands | stays in `ao486_loader.c` (standalone debug tool) |
| Bridge mmap, register defs | shared `bridge_common.h` |
| IDE service loop | `ao486_backend.c: poll()` (service thread) |
| Floppy service | `ao486_backend.c: poll()` (service thread) |
| CD-ROM ATAPI service | `ao486_backend.c: poll()` (service thread) |
| OSD menu state machine | `ao486_backend.c: osd_enter/action/back()` (main thread) |
| OSD drawing (menu, file browser, confirm) | `ao486_backend.c` (main thread) |
| BIOS loading | `ao486_backend.c: start()` |
| Config file load/save | `ao486_backend.c: init() / save_state()` |
| CMOS, RTC, boot order | `ao486_backend.c: start()` |
| Keyboard/gamepad input | shared `input_common.h` (already exists) |

## Startup Flow

```
1. retrodesd starts (systemd service or manual invocation)
2. Parse /home/terasic/cores/manifest.json
3. Read last-used core ID from /home/terasic/retrode.state
4. fabric_load(core.rbf)
5. munmap/mmap bridge at 0x40000000
6. Validate CORE_ID + ABI_VERSION from bridge regs
7. backend = find_backend(core.backend)
8. session = backend->init(bridge, core_entry)
9. backend->start(session)
10. Start service thread: while (!shutdown) { backend->poll(session); }
11. Main loop:
    while (running) {
        poll_input();
        poll_osd_triggers();

        if (osd_owner == SUPERVISOR) {
            handle_supervisor_menu();
        } else {
            svr_req = backend->osd_action/back/scroll(session, ...);
            if (svr_req.type != SVR_NONE)
                enqueue supervisor action;
        }

        if (pending_reload) {
            signal service thread to stop;
            join service thread;
            backend->stop(session);
            backend->destroy(session);
            munmap(bridge);
            fabric_unload();
            fabric_load(same core.rbf);
            bridge = mmap(...);
            validate CORE_ID + ABI_VERSION;
            session = backend->init(bridge, core_entry);
            backend->start(session);
            start service thread;
        }

        if (pending_switch) {
            // same as reload but load different core + backend
        }
    }
12. Cleanup: stop service thread, backend->stop, destroy, munmap, fabric_unload
```

## Implementation Order

1. **`session_backend.h`** — vtable + types
2. **`bridge_common.h`** — shared register defs, mmap helpers, ABI validation
3. **`fabric_mgr.c`** — C fabric load/unload
4. **`cmd_queue.h`** — lockfree SPSC ring buffer
5. **`retrodesd.c`** — main daemon: registry, main loop, OSD supervisor menu, thread management
6. **`ao486_backend.c`** — extract from `ao486_loader.c`
7. **`rom_simple_backend.c`** — generic ROM core backend (wraps existing adapters)
8. **OSD top-level menu**: core select, reload, system settings
9. **systemd service unit** for retrodesd
10. **Integration test**: ao486 load → run → OSD reload → switch to NES → switch back
