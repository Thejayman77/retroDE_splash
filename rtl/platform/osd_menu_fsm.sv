// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
// ============================================================================
// OSD Menu FSM — FPGA-Autonomous OSD Navigation Controller
// ============================================================================
// Detects Select+Start combo hold (~0.75s) to toggle OSD visibility.
// When OSD is active, provides D-pad cursor navigation with auto-repeat
// and A/B button action pulses.
//
// All logic runs on sys_clk. No CDC needed for joypad input
// (bridge_joy0_buttons is already in sys_clk domain).
//
// CLK_FREQ_HZ parameter allows reuse across cores with different system clocks:
//   NES: 85_909_091 Hz    GB: 67_108_864 Hz
//
// Button mapping (from input_common.h RetroDE bitmap):
//   Bit 0=RIGHT, 1=LEFT, 2=DOWN, 3=UP, 4=START, 5=SELECT, 7=B, 9=A, 16=OSD
// ============================================================================

module osd_menu_fsm #(
    parameter CLK_FREQ_HZ = 85_909_091
)(
    input  logic        clk,             // sys_clk
    input  logic        reset_n,

    // Joypad input (raw from bridge, sys_clk domain)
    input  logic [31:0] joy0_buttons,

    // OSD config (from bridge registers)
    input  logic        osd_enable,      // master on/off
    input  logic        force_open,      // HPS debug: force OSD visible
    input  logic        force_close,     // HPS debug: force OSD hidden
    input  logic [4:0]  menu_first_row,  // first selectable row
    input  logic [4:0]  menu_last_row,   // last selectable row

    // Outputs
    output logic        osd_active,      // OSD currently visible
    output logic [4:0]  cursor_row,      // current cursor position

    // Action triggers (active-high single-cycle pulses)
    output logic        act_select,      // user pressed A on current row
    output logic        act_back,        // user pressed B (back/navigate)
    output logic        act_scroll_down, // cursor tried to move past last row
    output logic        act_scroll_up,   // cursor tried to move past first row
    output logic        act_open         // OSD just became visible (rising edge)
);

// ---------------------------------------------------------------
// Button aliases
// ---------------------------------------------------------------
wire btn_up     = joy0_buttons[3];
wire btn_down   = joy0_buttons[2];
wire btn_a      = joy0_buttons[9];
wire btn_b      = joy0_buttons[7];
wire btn_start  = joy0_buttons[4];
wire btn_select = joy0_buttons[5];
wire btn_osd    = joy0_buttons[16];

// ---------------------------------------------------------------
// Edge detection for navigation buttons
// ---------------------------------------------------------------
logic [31:0] prev_buttons;
always_ff @(posedge clk or negedge reset_n) begin
    if (!reset_n)
        prev_buttons <= 32'd0;
    else
        prev_buttons <= joy0_buttons;
end

wire rise_up   = btn_up   & ~prev_buttons[3];
wire rise_down = btn_down & ~prev_buttons[2];
wire rise_a    = btn_a    & ~prev_buttons[9];
wire rise_b    = btn_b    & ~prev_buttons[7];

// ---------------------------------------------------------------
// Toggle detect: (Select+Start) OR OSD button hold for ~0.45s
// ---------------------------------------------------------------
// Hold time ~0.45s, cooldown ~0.25s (derived from CLK_FREQ_HZ)
localparam COMBO_THRESHOLD = 26'(CLK_FREQ_HZ * 45 / 100);
localparam COOLDOWN_CYCLES = 26'(CLK_FREQ_HZ / 4);

logic [25:0] combo_cnt;
logic [25:0] cooldown_cnt;
logic        combo_fired;

wire combo_held = ((btn_start & btn_select) | btn_osd) & osd_enable;

always_ff @(posedge clk or negedge reset_n) begin
    if (!reset_n) begin
        combo_cnt    <= 26'd0;
        cooldown_cnt <= 26'd0;
        combo_fired  <= 1'b0;
    end else begin
        // Cooldown timer
        if (cooldown_cnt != 26'd0) begin
            cooldown_cnt <= cooldown_cnt - 26'd1;
            combo_cnt    <= 26'd0;
            combo_fired  <= 1'b0;
        end else if (combo_held && !combo_fired) begin
            if (combo_cnt >= COMBO_THRESHOLD) begin
                combo_fired  <= 1'b1;
                cooldown_cnt <= COOLDOWN_CYCLES;
            end else begin
                combo_cnt <= combo_cnt + 26'd1;
            end
        end else if (!combo_held) begin
            combo_cnt   <= 26'd0;
            combo_fired <= 1'b0;
        end
    end
end

// ---------------------------------------------------------------
// OSD active state (single driver)
// ---------------------------------------------------------------
// Only force_close (from HPS) and combo toggle can change osd_active.
// No button press auto-closes — Resume/Exit are software-driven via force_close.
always_ff @(posedge clk or negedge reset_n) begin
    if (!reset_n) begin
        osd_active <= 1'b0;
    end else begin
        if (force_close)
            osd_active <= 1'b0;
        else if (force_open)
            osd_active <= 1'b1;
        else if (combo_fired && cooldown_cnt == COOLDOWN_CYCLES)
            // Toggle on the cycle combo_fired goes high (cooldown just loaded)
            osd_active <= ~osd_active;
    end
end

// ---------------------------------------------------------------
// OSD open pulse — single-cycle on osd_active rising edge
// ---------------------------------------------------------------
logic osd_active_prev;
always_ff @(posedge clk or negedge reset_n) begin
    if (!reset_n)
        osd_active_prev <= 1'b0;
    else
        osd_active_prev <= osd_active;
end
assign act_open = osd_active & ~osd_active_prev;

// ---------------------------------------------------------------
// Auto-repeat for D-pad: initial delay ~0.4s, repeat at ~8 Hz
// ---------------------------------------------------------------
// Two-phase counter: count up to REPEAT_INITIAL for first fire,
// then reload a sub-counter at REPEAT_PERIOD for subsequent fires.
// 26-bit counters: derived from CLK_FREQ_HZ for portability
localparam [25:0] REPEAT_INITIAL = 26'(CLK_FREQ_HZ * 2 / 5);  // 0.4s
localparam [25:0] REPEAT_PERIOD  = 26'(CLK_FREQ_HZ / 8);      // 8 Hz

logic [25:0] up_cnt, down_cnt;
logic        up_phase2, down_phase2;  // 0=initial delay, 1=repeating
logic        repeat_up_fire, repeat_down_fire;

always_ff @(posedge clk or negedge reset_n) begin
    if (!reset_n) begin
        up_cnt          <= 26'd0;
        up_phase2       <= 1'b0;
        repeat_up_fire  <= 1'b0;
        down_cnt        <= 26'd0;
        down_phase2     <= 1'b0;
        repeat_down_fire <= 1'b0;
    end else begin
        repeat_up_fire   <= 1'b0;
        repeat_down_fire <= 1'b0;

        // Up auto-repeat
        if (!btn_up || !osd_active) begin
            up_cnt    <= 26'd0;
            up_phase2 <= 1'b0;
        end else if (!up_phase2) begin
            if (up_cnt >= REPEAT_INITIAL) begin
                repeat_up_fire <= 1'b1;
                up_phase2      <= 1'b1;
                up_cnt         <= 26'd0;
            end else begin
                up_cnt <= up_cnt + 26'd1;
            end
        end else begin
            if (up_cnt >= REPEAT_PERIOD) begin
                repeat_up_fire <= 1'b1;
                up_cnt         <= 26'd0;
            end else begin
                up_cnt <= up_cnt + 26'd1;
            end
        end

        // Down auto-repeat
        if (!btn_down || !osd_active) begin
            down_cnt    <= 26'd0;
            down_phase2 <= 1'b0;
        end else if (!down_phase2) begin
            if (down_cnt >= REPEAT_INITIAL) begin
                repeat_down_fire <= 1'b1;
                down_phase2      <= 1'b1;
                down_cnt         <= 26'd0;
            end else begin
                down_cnt <= down_cnt + 26'd1;
            end
        end else begin
            if (down_cnt >= REPEAT_PERIOD) begin
                repeat_down_fire <= 1'b1;
                down_cnt         <= 26'd0;
            end else begin
                down_cnt <= down_cnt + 26'd1;
            end
        end
    end
end

// ---------------------------------------------------------------
// Cursor navigation + action pulses
// ---------------------------------------------------------------
// Track previous range to detect submenu transitions
logic [4:0] prev_first_row, prev_last_row;

always_ff @(posedge clk or negedge reset_n) begin
    if (!reset_n) begin
        cursor_row      <= 5'd0;
        act_select      <= 1'b0;
        act_back        <= 1'b0;
        act_scroll_down <= 1'b0;
        act_scroll_up   <= 1'b0;
        prev_first_row  <= 5'd0;
        prev_last_row   <= 5'd0;
    end else begin
        act_select      <= 1'b0;
        act_back        <= 1'b0;
        act_scroll_down <= 1'b0;
        act_scroll_up   <= 1'b0;
        prev_first_row  <= menu_first_row;
        prev_last_row   <= menu_last_row;

        if (!osd_active) begin
            // Reset cursor to first selectable row when OSD closes
            cursor_row <= menu_first_row;
        end else if (menu_first_row != prev_first_row || menu_last_row != prev_last_row) begin
            // Snap cursor to first row when range changes (submenu transition)
            cursor_row <= menu_first_row;
        end else begin
            // D-pad navigation (edge + auto-repeat)
            if (rise_up || repeat_up_fire) begin
                if (cursor_row > menu_first_row)
                    cursor_row <= cursor_row - 5'd1;
                else
                    act_scroll_up <= 1'b1;  // at top edge, request scroll
            end

            if (rise_down || repeat_down_fire) begin
                if (cursor_row < menu_last_row)
                    cursor_row <= cursor_row + 5'd1;
                else
                    act_scroll_down <= 1'b1;  // at bottom edge, request scroll
            end

            // A button: select current row (trigger to HPS)
            if (rise_a)
                act_select <= 1'b1;

            // B button: back/navigate (trigger to HPS, does NOT close OSD)
            if (rise_b)
                act_back <= 1'b1;
        end
    end
end

endmodule
