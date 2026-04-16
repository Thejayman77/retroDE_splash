// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
// ============================================================================
// OSD Font ROM — CP437 8×8 Character Bitmaps
// ============================================================================
// 256 characters × 8 rows = 2048 bytes, loaded from cp437_8x8.mem.
// Each byte is one row of a character glyph (MSB = leftmost pixel).
//
// Address: {char_code[7:0], row[2:0]} = 11 bits
// Data:    8 pixels per row, MSB-first
// Latency: 1 clock cycle (registered output)
// ============================================================================

module osd_font_rom (
    input  logic        clk,
    input  logic [10:0] addr,       // {char_code[7:0], row[2:0]}
    output logic [7:0]  data        // 8 pixels, MSB = leftmost
);

    (* ramstyle = "no_rw_check" *)
    reg [7:0] rom [0:2047];

    initial $readmemh("rtl/platform/cp437_8x8.mem", rom);

    always_ff @(posedge clk)
        data <= rom[addr];

endmodule
