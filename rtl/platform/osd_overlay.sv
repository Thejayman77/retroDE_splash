// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
// ============================================================================
// OSD Overlay — Character-Based On-Screen Display Renderer
// ============================================================================
// Renders a character-based OSD overlay on top of the video stream.
// Sits in the pixel_clk domain between the pixel mux and HDMI output register.
//
// Pipeline: 3 internal cycles to accommodate:
//   - 2-cycle char BRAM read (address_reg + output_reg on altsyncram)
//   - 1-cycle font ROM read
// Video passthrough is delayed 3 cycles to match.
//
// Scaling: configurable integer scale factor (2, 3, or 4) via osd_scale input.
// Uses running phase counters — no division in the pixel path.
// Each font pixel is repeated scale×scale screen pixels.
// Character cell = (8 * scale) × (8 * scale) screen pixels.
//
// Character cell format (16-bit from BRAM):
//   [15:8] = Attribute: [7]=transparent_bg, [6:4]=bg_color, [3:0]=fg_color
//   [7:0]  = Character code (CP437)
// ============================================================================

module osd_overlay (
    input  logic        clk,            // pixel_clk
    input  logic        reset_n,

    // Video input
    input  logic [11:0] pixel_x,
    input  logic [11:0] pixel_y,
    input  logic [7:0]  vid_r,
    input  logic [7:0]  vid_g,
    input  logic [7:0]  vid_b,
    input  logic        vid_de,
    input  logic        vid_hsync,
    input  logic        vid_vsync,

    // OSD configuration (CDC'd, stable for entire frame)
    input  logic        osd_enable,
    input  logic        osd_global_transparent_bg,
    input  logic [11:0] osd_x,          // top-left pixel X
    input  logic [11:0] osd_y,          // top-left pixel Y
    input  logic [5:0]  osd_cols,       // width in characters (1-63)
    input  logic [4:0]  osd_rows,       // height in characters (1-31)
    input  logic [2:0]  osd_scale,      // scale factor (2, 3, or 4)

    // Character BRAM read port (pixel_clk domain, 2-cycle latency)
    output logic [10:0] char_rd_addr,   // {row[4:0], col[5:0]}
    input  logic [15:0] char_rd_data,   // {attr[7:0], char_code[7:0]}

    // Font ROM read port (pixel_clk domain, 1-cycle latency)
    output logic [10:0] font_rd_addr,   // {char_code[7:0], row[2:0]}
    input  logic [7:0]  font_rd_data,   // 8 pixels, MSB = leftmost

    // Cursor highlight (CDC'd from menu FSM, stable per frame)
    input  logic [4:0]  cursor_row,
    input  logic [7:0]  cursor_attr,
    input  logic        cursor_enable,

    // Video output (3 cycles after input)
    output logic [7:0]  out_r,
    output logic [7:0]  out_g,
    output logic [7:0]  out_b,
    output logic        out_de,
    output logic        out_hsync,
    output logic        out_vsync
);

// ---------------------------------------------------------------
// CGA 16-color palette
// ---------------------------------------------------------------
function automatic [23:0] cga_palette(input [3:0] idx);
    case (idx)
        4'd0:  cga_palette = 24'h000000;
        4'd1:  cga_palette = 24'h0000AA;
        4'd2:  cga_palette = 24'h00AA00;
        4'd3:  cga_palette = 24'h00AAAA;
        4'd4:  cga_palette = 24'hAA0000;
        4'd5:  cga_palette = 24'hAA00AA;
        4'd6:  cga_palette = 24'hAA5500;
        4'd7:  cga_palette = 24'hAAAAAA;
        4'd8:  cga_palette = 24'h555555;
        4'd9:  cga_palette = 24'h5555FF;
        4'd10: cga_palette = 24'h55FF55;
        4'd11: cga_palette = 24'h55FFFF;
        4'd12: cga_palette = 24'hFF5555;
        4'd13: cga_palette = 24'hFF55FF;
        4'd14: cga_palette = 24'hFFFF55;
        4'd15: cga_palette = 24'hFFFFFF;
    endcase
endfunction

// ---------------------------------------------------------------
// Effective scale — clamp to 2..4
// ---------------------------------------------------------------
wire [2:0] scale = (osd_scale >= 3'd2 && osd_scale <= 3'd4) ? osd_scale : 3'd2;

// ---------------------------------------------------------------
// X/Y phase counters (registered, advance each pixel/line)
// ---------------------------------------------------------------
// These produce char_col, char_row, font_x, font_y without division.
//
// X counter: runs every pixel clock while inside the OSD X range.
//   x_sub:  0..scale-1  (sub-pixel repeat)
//   x_font: 0..7        (font pixel index)
//   x_col:  0..cols-1   (character column)
//
// Y counter: runs once per new scanline (when pixel_x == osd_x).
//   y_sub:  0..scale-1
//   y_font: 0..7
//   y_row:  0..rows-1

reg [1:0] x_sub;    // 0 to scale-1 (max 3)
reg [2:0] x_font;   // 0 to 7
reg [5:0] x_col;    // character column

reg [1:0] y_sub;
reg [2:0] y_font;
reg [4:0] y_row;

reg        in_osd_x;  // pixel_x is within OSD horizontal range
reg        in_osd_y;  // pixel_y is within OSD vertical range

// Detect edges
//
// at_osd_x_start MUST be gated with vid_de. Outside of active video,
// video_timing.sv forces pixel_x to 0 (see video_timing.sv:97), so
// without this gate a core that sets osd_x=0 would have
// (pixel_x == osd_x) asserted throughout every hblank/vblank — firing
// y_advance hundreds of times per scanline and ripping the Y counter
// through all rows before the first active pixel, producing a
// single-row OSD in the top-left corner. Gating with vid_de makes
// osd_x=0 a legal (though unusual) configuration by construction,
// instead of a silent landmine every future core would have to avoid.
wire at_osd_x_start = vid_de && (pixel_x == osd_x);
wire at_osd_y_start = (pixel_y == osd_y) && at_osd_x_start;
wire past_osd_x_end = (x_col >= osd_cols);

// Y counter advances when we hit the start of each new scanline within OSD
wire y_advance = in_osd_y && at_osd_x_start && !at_osd_y_start;

always_ff @(posedge clk or negedge reset_n) begin
    if (!reset_n) begin
        x_sub    <= '0;
        x_font   <= '0;
        x_col    <= '0;
        y_sub    <= '0;
        y_font   <= '0;
        y_row    <= '0;
        in_osd_x <= 1'b0;
        in_osd_y <= 1'b0;
    end else begin
        // ---- Y counter ----
        if (at_osd_y_start && osd_enable) begin
            // First pixel of OSD: reset Y
            y_sub    <= '0;
            y_font   <= '0;
            y_row    <= '0;
            in_osd_y <= 1'b1;
        end else if (y_advance) begin
            if (y_sub == scale - 2'd1) begin
                y_sub <= '0;
                if (y_font == 3'd7) begin
                    y_font <= '0;
                    if (y_row == osd_rows - 5'd1)
                        in_osd_y <= 1'b0;  // past last row
                    else
                        y_row <= y_row + 5'd1;
                end else begin
                    y_font <= y_font + 3'd1;
                end
            end else begin
                y_sub <= y_sub + 2'd1;
            end
        end

        // ---- X counter ----
        if (at_osd_x_start && in_osd_y && osd_enable) begin
            // Start of OSD scanline: reset X
            x_sub    <= '0;
            x_font   <= '0;
            x_col    <= '0;
            in_osd_x <= 1'b1;
        end else if (in_osd_x) begin
            if (past_osd_x_end) begin
                in_osd_x <= 1'b0;
            end else if (x_sub == scale - 2'd1) begin
                x_sub <= '0;
                if (x_font == 3'd7) begin
                    x_font <= '0;
                    x_col  <= x_col + 6'd1;
                end else begin
                    x_font <= x_font + 3'd1;
                end
            end else begin
                x_sub <= x_sub + 2'd1;
            end
        end
    end
end

// Combinational OSD hit (both X and Y active, not past end)
wire in_osd = in_osd_x && in_osd_y && !past_osd_x_end && osd_enable;

// Address char BRAM from counters
assign char_rd_addr = {y_row[4:0], x_col[5:0]};

// ---------------------------------------------------------------
// Pipeline registers: Stage 0 → Stage 1
// ---------------------------------------------------------------
logic       s1_in_osd;
logic [2:0] s1_font_x;
logic [2:0] s1_font_y;
logic [4:0] s1_char_row;
logic [5:0] s1_char_col;
logic [5:0] s1_osd_cols;
logic [7:0] s1_vid_r, s1_vid_g, s1_vid_b;
logic       s1_vid_de, s1_vid_hs, s1_vid_vs;

always_ff @(posedge clk or negedge reset_n) begin
    if (!reset_n) begin
        s1_in_osd    <= 1'b0;
        s1_font_x    <= '0;
        s1_font_y    <= '0;
        s1_char_row  <= '0;
        s1_char_col  <= '0;
        s1_osd_cols  <= '0;
        s1_vid_r     <= '0;
        s1_vid_g     <= '0;
        s1_vid_b     <= '0;
        s1_vid_de    <= 1'b0;
        s1_vid_hs    <= 1'b1;
        s1_vid_vs    <= 1'b1;
    end else begin
        s1_in_osd    <= in_osd;
        s1_font_x    <= x_font;
        s1_font_y    <= y_font;
        s1_char_row  <= y_row;
        s1_char_col  <= x_col;
        s1_osd_cols  <= osd_cols;
        s1_vid_r     <= vid_r;
        s1_vid_g     <= vid_g;
        s1_vid_b     <= vid_b;
        s1_vid_de    <= vid_de;
        s1_vid_hs    <= vid_hsync;
        s1_vid_vs    <= vid_vsync;
    end
end

// ---------------------------------------------------------------
// Pipeline registers: Stage 1 → Stage 2
// ---------------------------------------------------------------
logic       s2_in_osd;
logic [2:0] s2_font_x;
logic [2:0] s2_font_y;
logic [4:0] s2_char_row;
logic [5:0] s2_char_col;
logic [5:0] s2_osd_cols;
logic [7:0] s2_vid_r, s2_vid_g, s2_vid_b;
logic       s2_vid_de, s2_vid_hs, s2_vid_vs;

always_ff @(posedge clk or negedge reset_n) begin
    if (!reset_n) begin
        s2_in_osd    <= 1'b0;
        s2_font_x    <= '0;
        s2_font_y    <= '0;
        s2_char_row  <= '0;
        s2_char_col  <= '0;
        s2_osd_cols  <= '0;
        s2_vid_r     <= '0;
        s2_vid_g     <= '0;
        s2_vid_b     <= '0;
        s2_vid_de    <= 1'b0;
        s2_vid_hs    <= 1'b1;
        s2_vid_vs    <= 1'b1;
    end else begin
        s2_in_osd    <= s1_in_osd;
        s2_font_x    <= s1_font_x;
        s2_font_y    <= s1_font_y;
        s2_char_row  <= s1_char_row;
        s2_char_col  <= s1_char_col;
        s2_osd_cols  <= s1_osd_cols;
        s2_vid_r     <= s1_vid_r;
        s2_vid_g     <= s1_vid_g;
        s2_vid_b     <= s1_vid_b;
        s2_vid_de    <= s1_vid_de;
        s2_vid_hs    <= s1_vid_hs;
        s2_vid_vs    <= s1_vid_vs;
    end
end

// ---------------------------------------------------------------
// Stage 2: Char BRAM data valid → address font ROM
// ---------------------------------------------------------------
wire [7:0] char_code = char_rd_data[7:0];
wire [7:0] attr      = char_rd_data[15:8];

assign font_rd_addr = {char_code, s2_font_y};

// ---------------------------------------------------------------
// Pipeline registers: Stage 2 → Stage 3
// ---------------------------------------------------------------
logic       s3_in_osd;
logic [2:0] s3_font_x;
logic [7:0] s3_attr;
logic [4:0] s3_char_row;
logic [5:0] s3_char_col;
logic [5:0] s3_osd_cols;
logic [7:0] s3_vid_r, s3_vid_g, s3_vid_b;
logic       s3_vid_de, s3_vid_hs, s3_vid_vs;

always_ff @(posedge clk or negedge reset_n) begin
    if (!reset_n) begin
        s3_in_osd    <= 1'b0;
        s3_font_x    <= '0;
        s3_attr      <= '0;
        s3_char_row  <= '0;
        s3_char_col  <= '0;
        s3_osd_cols  <= '0;
        s3_vid_r     <= '0;
        s3_vid_g     <= '0;
        s3_vid_b     <= '0;
        s3_vid_de    <= 1'b0;
        s3_vid_hs    <= 1'b1;
        s3_vid_vs    <= 1'b1;
    end else begin
        s3_in_osd    <= s2_in_osd;
        s3_font_x    <= s2_font_x;
        s3_attr      <= attr;
        s3_char_row  <= s2_char_row;
        s3_char_col  <= s2_char_col;
        s3_osd_cols  <= s2_osd_cols;
        s3_vid_r     <= s2_vid_r;
        s3_vid_g     <= s2_vid_g;
        s3_vid_b     <= s2_vid_b;
        s3_vid_de    <= s2_vid_de;
        s3_vid_hs    <= s2_vid_hs;
        s3_vid_vs    <= s2_vid_vs;
    end
end

// ---------------------------------------------------------------
// Stage 3: Font ROM data available → blend output
// ---------------------------------------------------------------

wire font_pixel = font_rd_data[3'd7 - s3_font_x];

// Cursor highlight: interior cells only
wire cursor_hit = cursor_enable
                  && (s3_char_row == cursor_row)
                  && (s3_char_col > 6'd0)
                  && (s3_char_col < s3_osd_cols - 6'd1);
wire [7:0] eff_attr = cursor_hit ? cursor_attr : s3_attr;

wire        transp_bg  = eff_attr[7] | osd_global_transparent_bg;
wire [2:0]  bg_idx     = eff_attr[6:4];
wire [3:0]  fg_idx     = eff_attr[3:0];

wire [23:0] fg_color = cga_palette(fg_idx);
wire [23:0] bg_color = cga_palette({1'b0, bg_idx});

always_comb begin
    if (s3_in_osd && font_pixel) begin
        out_r = fg_color[23:16];
        out_g = fg_color[15:8];
        out_b = fg_color[7:0];
    end else if (s3_in_osd && !font_pixel && !transp_bg) begin
        out_r = bg_color[23:16];
        out_g = bg_color[15:8];
        out_b = bg_color[7:0];
    end else begin
        out_r = s3_vid_r;
        out_g = s3_vid_g;
        out_b = s3_vid_b;
    end
end

assign out_de    = s3_vid_de;
assign out_hsync = s3_vid_hs;
assign out_vsync = s3_vid_vs;

endmodule
