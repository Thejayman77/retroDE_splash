// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
// ============================================================================
// osd_draw.c — Shared OSD Tile-Drawing Helpers (implementation)
// ============================================================================
// See osd_draw.h for design notes. This file is a pure mechanical extraction
// of the identical logic that previously lived in ao486_osd.c (lines 30-89 of
// the pre-extraction version) and retrodesd.c (lines 346-407, sup_* helpers).
// Behavior is byte-identical to both pre-extraction copies.
// ============================================================================

#include "osd_draw.h"

// Attribute byte: [7]=transparent_bg, [6:4]=bg(0-7), [3:0]=fg(0-15)
// 16-bit cell: [15:8]=attr, [7:0]=char_code
static inline uint16_t osd_draw_cell(int ch, uint8_t fg, uint8_t bg, int transp)
{
    uint8_t attr = (uint8_t)(((transp & 1) << 7) | ((bg & 7) << 4) | (fg & 0xF));
    return (uint16_t)(((uint16_t)attr << 8) | (uint8_t)ch);
}

void osd_draw_putchar(osd_draw_ctx_t *ctx, int row, int col, int ch,
                       uint8_t fg, uint8_t bg, int transp)
{
    if (!ctx || !ctx->shadow || !ctx->tile32) return;
    if (row < 0 || row >= ctx->rows || col < 0 || col >= ctx->cols) return;

    // Hardware stride is fixed at 64 cells/row regardless of logical cols.
    int cell_idx = row * 64 + col;
    int word_idx = cell_idx >> 1;
    uint32_t val = ctx->shadow[word_idx];
    uint16_t cell = osd_draw_cell(ch, fg, bg, transp);
    if (cell_idx & 1)
        val = (val & 0x0000FFFF) | ((uint32_t)cell << 16);
    else
        val = (val & 0xFFFF0000) | cell;
    ctx->shadow[word_idx] = val;
    ctx->tile32[word_idx] = val;
}

void osd_draw_clear(osd_draw_ctx_t *ctx, uint8_t fg, uint8_t bg, int transp)
{
    if (!ctx || !ctx->shadow || !ctx->tile32) return;
    uint16_t cell = osd_draw_cell(' ', fg, bg, transp);
    uint32_t pair = ((uint32_t)cell << 16) | cell;
    for (int i = 0; i < 1024; i++) {
        ctx->shadow[i] = pair;
        ctx->tile32[i] = pair;
    }
}

void osd_draw_puts(osd_draw_ctx_t *ctx, int row, int col, const char *str,
                    uint8_t fg, uint8_t bg, int transp)
{
    if (!ctx || !str) return;
    while (*str && col < ctx->cols) {
        osd_draw_putchar(ctx, row, col, (unsigned char)*str, fg, bg, transp);
        str++;
        col++;
    }
}

void osd_draw_box(osd_draw_ctx_t *ctx, int r1, int c1, int r2, int c2,
                   uint8_t fg, uint8_t bg)
{
    if (!ctx) return;
    osd_draw_putchar(ctx, r1, c1, OSD_DBOX_TL, fg, bg, 0);
    osd_draw_putchar(ctx, r1, c2, OSD_DBOX_TR, fg, bg, 0);
    osd_draw_putchar(ctx, r2, c1, OSD_DBOX_BL, fg, bg, 0);
    osd_draw_putchar(ctx, r2, c2, OSD_DBOX_BR, fg, bg, 0);
    for (int c = c1 + 1; c < c2; c++) {
        osd_draw_putchar(ctx, r1, c, OSD_DBOX_H, fg, bg, 0);
        osd_draw_putchar(ctx, r2, c, OSD_DBOX_H, fg, bg, 0);
    }
    for (int r = r1 + 1; r < r2; r++) {
        osd_draw_putchar(ctx, r, c1, OSD_DBOX_V, fg, bg, 0);
        osd_draw_putchar(ctx, r, c2, OSD_DBOX_V, fg, bg, 0);
    }
}

void osd_draw_hline(osd_draw_ctx_t *ctx, int row, int c1, int c2,
                     uint8_t fg, uint8_t bg)
{
    if (!ctx) return;
    osd_draw_putchar(ctx, row, c1, OSD_DBOX_LT, fg, bg, 0);
    osd_draw_putchar(ctx, row, c2, OSD_DBOX_RT, fg, bg, 0);
    for (int c = c1 + 1; c < c2; c++)
        osd_draw_putchar(ctx, row, c, OSD_DBOX_H, fg, bg, 0);
}
