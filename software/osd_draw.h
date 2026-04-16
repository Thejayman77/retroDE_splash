// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
// ============================================================================
// osd_draw.h — Shared OSD Tile-Drawing Helpers
// ============================================================================
// Generic tile-drawing primitives used by ao486_osd.c, retrodesd.c supervisor
// menu, and (eventually) splash_backend.c.
//
// Before this module existed, ao486_osd.c and retrodesd.c each had their own
// copies of osd_putchar / osd_clear / osd_puts / osd_box / osd_hline with
// identical logic. Splash was about to create a third copy. Extracted during
// Phase A of the splash rebuild.
//
// Usage:
//   osd_draw_ctx_t ctx = {
//       .tile32 = (volatile uint32_t *)(bridge + OSD_TILE_OFF),
//       .shadow = my_shadow_buffer,  // caller owns, 1024 uint32_t words
//       .cols   = 40,
//       .rows   = 16,
//   };
//   osd_draw_clear(&ctx, CGA_LGRAY, CGA_BLUE, 0);
//   osd_draw_box(&ctx, 0, 0, 15, 39, CGA_LGRAY, CGA_BLUE);
//   osd_draw_puts(&ctx, 1, 2, "Hello", CGA_WHITE, CGA_BLUE, 0);
//
// The shadow buffer is required because bridge tile RAM is write-only from
// HPS (reads return garbage). All read-modify-write ops (putchar touching
// only one nibble of a packed 2-cell word) happen against the shadow; the
// hardware write is a straight mirror.
// ============================================================================

#ifndef OSD_DRAW_H
#define OSD_DRAW_H

#include <stdint.h>

// ---------------------------------------------------------------
// CGA color indices (matches input_common.h and ao486_backend.h)
// ---------------------------------------------------------------
// Re-declared here so callers only need to include osd_draw.h, not the
// whole ao486 or input header stack.
#ifndef OSD_DRAW_COLORS_DEFINED
#define OSD_DRAW_COLORS_DEFINED
#define OSD_BLACK    0
#define OSD_BLUE     1
#define OSD_GREEN    2
#define OSD_CYAN     3
#define OSD_RED      4
#define OSD_MAGENTA  5
#define OSD_BROWN    6
#define OSD_LGRAY    7
#define OSD_DGRAY    8
#define OSD_LBLUE    9
#define OSD_LGREEN   10
#define OSD_LCYAN    11
#define OSD_LRED     12
#define OSD_LMAGENTA 13
#define OSD_YELLOW   14
#define OSD_WHITE    15
#endif

// ---------------------------------------------------------------
// Box-drawing glyphs (CP437 double-line + tee pieces for dividers)
// ---------------------------------------------------------------
#ifndef OSD_DRAW_GLYPHS_DEFINED
#define OSD_DRAW_GLYPHS_DEFINED
#define OSD_DBOX_TL 0xC9
#define OSD_DBOX_TR 0xBB
#define OSD_DBOX_BL 0xC8
#define OSD_DBOX_BR 0xBC
#define OSD_DBOX_H  0xCD
#define OSD_DBOX_V  0xBA
#define OSD_DBOX_LT 0xCC  // left-tee  (for horizontal divider rows)
#define OSD_DBOX_RT 0xB9  // right-tee (for horizontal divider rows)
#endif

// ---------------------------------------------------------------
// Draw context — caller populates once, passes to every call
// ---------------------------------------------------------------
// tile32:  points at the bridge's tile RAM window (OSD_TILE_OFF).
// shadow:  caller-owned buffer of 1024 uint32_t words (2048 cells × 2 cells
//          per word). Must persist for the lifetime of the context.
// cols/rows: the logical OSD grid in character cells. The tile RAM stride
//          is hardcoded at 64 cells/row in the FPGA (matching the hardware
//          cell index formula), regardless of this logical size.
typedef struct {
    volatile uint32_t *tile32;
    uint32_t          *shadow;
    int                cols;
    int                rows;
} osd_draw_ctx_t;

// ---------------------------------------------------------------
// Cell-level primitives
// ---------------------------------------------------------------
// Writes one character cell. Out-of-range row/col is silently ignored
// (matches pre-extraction ao486_osd.c and retrodesd.c behavior).
// transp=1 makes the background transparent (OSD overlay composites against
// the core video underneath); transp=0 uses a solid bg color.
void osd_draw_putchar(osd_draw_ctx_t *ctx, int row, int col, int ch,
                       uint8_t fg, uint8_t bg, int transp);

// Fills the entire 1024-word shadow + tile RAM with the given attribute.
// Does NOT respect cols/rows — always clears the full 2048-cell window.
// (Matches pre-extraction behavior: callers assume full clear, not
// bounding-box clear.)
void osd_draw_clear(osd_draw_ctx_t *ctx, uint8_t fg, uint8_t bg, int transp);

// Writes a null-terminated string at (row, col), clipped to ctx->cols.
void osd_draw_puts(osd_draw_ctx_t *ctx, int row, int col, const char *str,
                    uint8_t fg, uint8_t bg, int transp);

// ---------------------------------------------------------------
// Box-drawing primitives
// ---------------------------------------------------------------
// Draws a double-line box with corners at (r1,c1) and (r2,c2) inclusive.
// Interior is NOT filled — use osd_draw_clear() first if you want a
// filled background.
void osd_draw_box(osd_draw_ctx_t *ctx, int r1, int c1, int r2, int c2,
                   uint8_t fg, uint8_t bg);

// Draws a horizontal divider row with left-tee and right-tee end pieces,
// intended to slice an existing box into sections.
void osd_draw_hline(osd_draw_ctx_t *ctx, int row, int c1, int c2,
                     uint8_t fg, uint8_t bg);

#endif // OSD_DRAW_H
