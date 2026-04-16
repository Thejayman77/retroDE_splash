// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
// ============================================================================
// osd_input_proto.h — Wire Format for retrodesd ↔ input_daemon IPC
// ============================================================================
// retrodesd is the sole process that writes INPUT_P1, INPUT_P2, and
// INPUT_P1_RAW (bridge offsets 0x040/0x044/0x048). input_daemon reads evdev
// gamepads and forwards snapshots to retrodesd over a SOCK_SEQPACKET unix
// socket at OSD_INPUT_SOCK_PATH.
//
// This header is included by BOTH retrodesd's osd_input.c and by
// input_daemon.c. Keep it free of C-library dependencies beyond stdint.
//
// Protocol design:
//   - SOCK_SEQPACKET preserves message boundaries — no framing parser needed.
//   - Fixed-size messages — no length field, no partial reads.
//   - Snapshot semantics — every message carries the FULL current state of
//     the reporting source. Reconnects, dropped packets, and restarts are
//     recovered automatically by the next snapshot. Never ship deltas.
//   - Monotonic seq — receiver ignores out-of-order messages (defensive;
//     SOCK_SEQPACKET preserves ordering in practice).
//   - Versioned — future additions bump the version and stay
//     backwards-compatible by ignoring unknown message types.
// ============================================================================

#ifndef OSD_INPUT_PROTO_H
#define OSD_INPUT_PROTO_H

#include <stdint.h>

// ---------------------------------------------------------------
// Socket path + permissions
// ---------------------------------------------------------------
// retrodesd creates this socket on startup. input_daemon connects to it.
// Directory is /run/retrodesd/ (root-owned, 0700). Socket is 0600,
// root-only. If non-root clients become necessary in the future, loosen
// perms at that point — do not loosen preemptively.
#define OSD_INPUT_SOCK_DIR  "/run/retrodesd"
#define OSD_INPUT_SOCK_PATH "/run/retrodesd/input.sock"

// ---------------------------------------------------------------
// Protocol versioning
// ---------------------------------------------------------------
#define OSD_INPUT_PROTO_MAGIC   0x52444931u  /* 'RDI1' */
#define OSD_INPUT_PROTO_VERSION 1

// ---------------------------------------------------------------
// Message types
// ---------------------------------------------------------------
// Extend by appending new values. Never renumber existing ones.
enum {
    OSD_INPUT_MSG_HELLO        = 1,  // client → server: initial handshake
    OSD_INPUT_MSG_SNAPSHOT     = 2,  // client → server: full state of one source
    OSD_INPUT_MSG_HEARTBEAT    = 3,  // client → server: liveness (~2 Hz)
    OSD_INPUT_MSG_GOODBYE      = 4,  // client → server: graceful shutdown
    OSD_INPUT_MSG_ANALOG       = 5,  // client → server: analog stick state for
                                     //                  one source (CoCo2, etc.)
};

// ---------------------------------------------------------------
// Source identifiers (which input "lane" a snapshot describes)
// ---------------------------------------------------------------
// Must match osd_input_src_t in osd_input.h. Defined here separately so
// input_daemon doesn't need to include osd_input.h.
enum {
    OSD_INPUT_SRC_LOCAL_KBD      = 0,  // reserved for in-process keyboard
                                        // feeds (ao486_keyboard.c,
                                        // splash_backend.c). NOT sent over
                                        // the socket — local API only.
    OSD_INPUT_SRC_REMOTE_P1_GP   = 1,  // input_daemon's player 1 gamepad
    OSD_INPUT_SRC_REMOTE_P2_GP   = 2,  // input_daemon's player 2 gamepad
    OSD_INPUT_SRC_REMOTE_KBD     = 3,  // future: input_daemon keyboard
    OSD_INPUT_SRC__COUNT         = 4,
};

// ---------------------------------------------------------------
// Wire messages (fixed size, packed, little-endian host)
// ---------------------------------------------------------------
// Every message begins with this header. The receiver inspects `type`
// and casts to the matching structure below.
typedef struct {
    uint32_t magic;    // OSD_INPUT_PROTO_MAGIC
    uint16_t version;  // OSD_INPUT_PROTO_VERSION
    uint16_t type;     // OSD_INPUT_MSG_*
    uint64_t seq;      // sender's monotonic counter (optional, >=1)
} __attribute__((packed)) osd_input_msg_hdr_t;

// HELLO — sent once after connect. Lets retrodesd log which daemon
// connected and reject incompatible protocol versions.
typedef struct {
    osd_input_msg_hdr_t hdr;
    char     client_name[32];  // null-terminated, e.g. "input_daemon-1.0"
    uint32_t pid;              // sender's PID (for logging / diagnostics)
    uint32_t reserved;
} __attribute__((packed)) osd_input_msg_hello_t;

// SNAPSHOT — full state of ONE source. Send one of these every time
// buttons_remapped or buttons_raw changes. Receiver replaces its
// per-source state with this snapshot verbatim.
//
// buttons_remapped: goes into INPUT_P1 (0x040) for P1 or INPUT_P2 (0x044)
//                   for P2 — this is the shield-remapped, core-facing view.
// buttons_raw:      goes into INPUT_P1_RAW (0x048) via the merge layer,
//                   un-remapped, consumed by osd_menu_fsm for OSD nav.
//                   (Only meaningful for SRC_REMOTE_P1_GP today — P2's
//                   raw contribution is accepted but not currently
//                   written anywhere. Space reserved for future P2 OSD.)
typedef struct {
    osd_input_msg_hdr_t hdr;
    uint16_t src;              // OSD_INPUT_SRC_REMOTE_*
    uint16_t flags;            // bit 0 = source connected/present
    uint32_t buttons_remapped; // core-facing (post-shield-remap) state
    uint32_t buttons_raw;      // OSD-facing (un-remapped) state
} __attribute__((packed)) osd_input_msg_snapshot_t;

// HEARTBEAT — sent at ~2 Hz when nothing else has happened. Lets
// retrodesd detect a dead daemon via missing heartbeats, as a backup to
// socket EOF detection.
typedef struct {
    osd_input_msg_hdr_t hdr;
    uint32_t uptime_ms;        // sender's uptime for log correlation
    uint32_t reserved;
} __attribute__((packed)) osd_input_msg_heartbeat_t;

// GOODBYE — sent on graceful shutdown (SIGTERM handler).
typedef struct {
    osd_input_msg_hdr_t hdr;
    uint32_t reason;           // future: shutdown code
    uint32_t reserved;
} __attribute__((packed)) osd_input_msg_goodbye_t;

// ANALOG — full analog-stick state for ONE source. Sent whenever either axis
// changes outside a deadzone. Separate from SNAPSHOT so analog updates don't
// force a button-snapshot resend and vice versa. 8-bit per axis, 0-255 range,
// 128 = stick centered. Matches the CoCo2 hardware DAC comparator range
// directly; other cores can reinterpret the range as needed.
typedef struct {
    osd_input_msg_hdr_t hdr;
    uint16_t src;              // OSD_INPUT_SRC_REMOTE_*
    uint16_t flags;            // bit 0 = source connected/present
    uint8_t  analog_x;         // 0-255, 128 = center
    uint8_t  analog_y;         // 0-255, 128 = center
    uint16_t reserved;
} __attribute__((packed)) osd_input_msg_analog_t;

// Largest message size — used to size the receive buffer on the server side.
#define OSD_INPUT_MSG_MAX_SIZE 64

// Helper: initialize a header. Magic/version/type set, seq set by caller.
static inline void osd_input_proto_fill_hdr(osd_input_msg_hdr_t *hdr,
                                              uint16_t type, uint64_t seq)
{
    hdr->magic   = OSD_INPUT_PROTO_MAGIC;
    hdr->version = OSD_INPUT_PROTO_VERSION;
    hdr->type    = type;
    hdr->seq     = seq;
}

#endif // OSD_INPUT_PROTO_H
