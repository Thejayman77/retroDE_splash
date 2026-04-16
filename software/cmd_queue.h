// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
// ============================================================================
// cmd_queue.h — Lock-free SPSC Command Queue
// ============================================================================
// Single-producer (main thread) / single-consumer (service thread) ring
// buffer using C11 atomics with acquire/release ordering.
//
// Used by retrodesd to send commands (mount media, apply config, shutdown)
// from the main thread to a backend's service thread without blocking.
//
// Overflow: if the queue is full, the command is dropped and
// overflow_count is incremented. Main thread should check this
// periodically and log a warning.
// ============================================================================

#ifndef CMD_QUEUE_H
#define CMD_QUEUE_H

#include <stdint.h>
#include <stdatomic.h>
#include <string.h>

// Queue size must be power of 2
#define CMD_QUEUE_SIZE 16
#define CMD_QUEUE_MASK (CMD_QUEUE_SIZE - 1)

// ---------------------------------------------------------------
// Command types
// ---------------------------------------------------------------
typedef enum {
    CMD_NOP = 0,
    CMD_MOUNT_MEDIA,     // slot + fd (main thread pre-opened)
    CMD_EJECT_MEDIA,     // slot (service thread closes fd)
    CMD_APPLY_CONFIG,    // key + value strings
    CMD_SHUTDOWN,        // service thread should exit poll loop
} cmd_type_t;

// ---------------------------------------------------------------
// Command entry
// ---------------------------------------------------------------
typedef struct {
    cmd_type_t type;
    char       slot[32];     // media slot name ("ide0", "fdd_a", etc.)
    char       key[64];      // config key (for CMD_APPLY_CONFIG)
    char       value[512];   // config value or path (informational)
    int        fd;           // file descriptor (for CMD_MOUNT_MEDIA)
} cmd_entry_t;

// ---------------------------------------------------------------
// Queue structure
// ---------------------------------------------------------------
typedef struct {
    cmd_entry_t entries[CMD_QUEUE_SIZE];
    _Atomic(int) head;            // next write position (main thread)
    _Atomic(int) tail;            // next read position (service thread)
    _Atomic(int) overflow_count;  // commands dropped due to full queue
} cmd_queue_t;

// ---------------------------------------------------------------
// Initialize queue (call once before use)
// ---------------------------------------------------------------
static inline void cmd_queue_init(cmd_queue_t *q)
{
    memset(q->entries, 0, sizeof(q->entries));
    atomic_store(&q->head, 0);
    atomic_store(&q->tail, 0);
    atomic_store(&q->overflow_count, 0);
}

// ---------------------------------------------------------------
// Enqueue (producer / main thread)
// Returns 0 on success, -1 if queue full (command dropped).
// ---------------------------------------------------------------
static inline int cmd_queue_push(cmd_queue_t *q, const cmd_entry_t *cmd)
{
    int h = atomic_load_explicit(&q->head, memory_order_relaxed);
    int next = (h + 1) & CMD_QUEUE_MASK;

    if (next == atomic_load_explicit(&q->tail, memory_order_acquire)) {
        // Queue full — drop command
        atomic_fetch_add_explicit(&q->overflow_count, 1, memory_order_relaxed);
        return -1;
    }

    q->entries[h] = *cmd;
    atomic_store_explicit(&q->head, next, memory_order_release);
    return 0;
}

// ---------------------------------------------------------------
// Dequeue (consumer / service thread)
// Returns 1 if a command was dequeued into *cmd, 0 if empty.
// ---------------------------------------------------------------
static inline int cmd_queue_pop(cmd_queue_t *q, cmd_entry_t *cmd)
{
    int t = atomic_load_explicit(&q->tail, memory_order_relaxed);

    if (t == atomic_load_explicit(&q->head, memory_order_acquire))
        return 0;  // empty

    *cmd = q->entries[t];
    atomic_store_explicit(&q->tail, (t + 1) & CMD_QUEUE_MASK, memory_order_release);
    return 1;
}

// ---------------------------------------------------------------
// Check and reset overflow count (main thread, for logging)
// ---------------------------------------------------------------
static inline int cmd_queue_check_overflow(cmd_queue_t *q)
{
    return atomic_exchange_explicit(&q->overflow_count, 0, memory_order_relaxed);
}

// ---------------------------------------------------------------
// Convenience: push a simple command with no extra fields
// ---------------------------------------------------------------
static inline int cmd_queue_push_simple(cmd_queue_t *q, cmd_type_t type)
{
    cmd_entry_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.type = type;
    return cmd_queue_push(q, &cmd);
}

// ---------------------------------------------------------------
// Convenience: push a mount command
// ---------------------------------------------------------------
static inline int cmd_queue_push_mount(cmd_queue_t *q, const char *slot, int fd)
{
    cmd_entry_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.type = CMD_MOUNT_MEDIA;
    strncpy(cmd.slot, slot, sizeof(cmd.slot) - 1);
    cmd.fd = fd;
    return cmd_queue_push(q, &cmd);
}

// ---------------------------------------------------------------
// Convenience: push an eject command
// ---------------------------------------------------------------
static inline int cmd_queue_push_eject(cmd_queue_t *q, const char *slot)
{
    cmd_entry_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.type = CMD_EJECT_MEDIA;
    strncpy(cmd.slot, slot, sizeof(cmd.slot) - 1);
    cmd.fd = -1;
    return cmd_queue_push(q, &cmd);
}

// ---------------------------------------------------------------
// Convenience: push a config command
// ---------------------------------------------------------------
static inline int cmd_queue_push_config(cmd_queue_t *q,
                                         const char *key, const char *value)
{
    cmd_entry_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.type = CMD_APPLY_CONFIG;
    strncpy(cmd.key, key, sizeof(cmd.key) - 1);
    strncpy(cmd.value, value, sizeof(cmd.value) - 1);
    return cmd_queue_push(q, &cmd);
}

#endif // CMD_QUEUE_H
