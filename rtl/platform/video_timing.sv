// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
// ============================================================================
// RetroDE - Video Timing Generator
// ============================================================================
// Runtime-selectable video timing generator for HDMI output.
// Supports any CEA/VESA timing via registered input ports.
//
// Counter order: SYNC -> BACK_PORCH -> ACTIVE -> FRONT_PORCH
// Sync outputs are active LOW (matching ADV7513 expectations).
//
// On mode_changed pulse: counters reset to 0 for clean transition.
// ============================================================================

module video_timing (
    input  logic        clk,
    input  logic        reset_n,

    // Timing parameters (active, stable when mode_changed pulses)
    input  logic [11:0] h_active,       // e.g. 1280, 1920, 1600
    input  logic [11:0] h_front,
    input  logic [11:0] h_sync,
    input  logic [11:0] h_back,
    input  logic [11:0] v_active,       // e.g. 720, 1080, 1200
    input  logic [11:0] v_front,
    input  logic [11:0] v_sync,
    input  logic [11:0] v_back,
    input  logic        mode_changed,   // pulse: reset counters for clean mode switch

    output logic        hsync,
    output logic        vsync,
    output logic        de,
    output logic [11:0] pixel_x,
    output logic [11:0] pixel_y,
    output logic        frame_start
);

    // Derived totals and thresholds (registered for timing closure)
    logic [11:0] h_total_m1;    // H_TOTAL - 1
    logic [11:0] v_total_m1;    // V_TOTAL - 1
    logic [11:0] h_act_start;   // H_SYNC + H_BACK
    logic [11:0] h_act_end;     // H_SYNC + H_BACK + H_ACTIVE
    logic [11:0] v_act_start;   // V_SYNC + V_BACK
    logic [11:0] v_act_end;     // V_SYNC + V_BACK + V_ACTIVE

    always_ff @(posedge clk or negedge reset_n) begin
        if (!reset_n) begin
            h_total_m1  <= 12'd1649;  // 720p default
            v_total_m1  <= 12'd749;
            h_act_start <= 12'd260;   // 40 + 220
            h_act_end   <= 12'd1540;  // 40 + 220 + 1280
            v_act_start <= 12'd25;    // 5 + 20
            v_act_end   <= 12'd745;   // 5 + 20 + 720
        end else if (mode_changed) begin
            h_total_m1  <= h_sync + h_back + h_active + h_front - 12'd1;
            v_total_m1  <= v_sync + v_back + v_active + v_front - 12'd1;
            h_act_start <= h_sync + h_back;
            h_act_end   <= h_sync + h_back + h_active;
            v_act_start <= v_sync + v_back;
            v_act_end   <= v_sync + v_back + v_active;
        end
    end

    logic [11:0] h_count;
    logic [11:0] v_count;

    // Horizontal and vertical counters
    always_ff @(posedge clk or negedge reset_n) begin
        if (!reset_n) begin
            h_count <= '0;
            v_count <= '0;
        end else if (mode_changed) begin
            h_count <= '0;
            v_count <= '0;
        end else begin
            if (h_count == h_total_m1) begin
                h_count <= '0;
                if (v_count == v_total_m1)
                    v_count <= '0;
                else
                    v_count <= v_count + 1'd1;
            end else begin
                h_count <= h_count + 1'd1;
            end
        end
    end

    // Sync pulses - active LOW
    assign hsync = (h_count < h_sync) ? 1'b0 : 1'b1;
    assign vsync = (v_count < v_sync) ? 1'b0 : 1'b1;

    // Active video region
    wire h_act = (h_count >= h_act_start) && (h_count < h_act_end);
    wire v_act = (v_count >= v_act_start) && (v_count < v_act_end);

    assign de = h_act & v_act;

    // Pixel coordinates (0-based within active region)
    assign pixel_x = h_act ? (h_count - h_act_start) : '0;
    assign pixel_y = v_act ? (v_count - v_act_start) : '0;

    // Frame start pulse
    assign frame_start = (h_count == '0) && (v_count == '0);

endmodule
