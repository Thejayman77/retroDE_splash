// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
// ============================================================================
// splash_hps_bridge — AXI4 Slave for the RetroDE Splash/Menu Core
// ============================================================================
// Common ABI v1.0 bridge for the splash core. Modeled on nes_hps_bridge.sv
// with all NES-specific features stripped (no ROM staging, no save BRAM, no
// savestates, no mapper config). Adds splash-specific background color
// register at 0x020.
//
// ABI v1.0 register map:
//   0x000-0x00F  Identity      (CORE_ID, ABI_VERSION, CORE_STATUS, CORE_CAPS)
//   0x010-0x014  Control       (CORE_CTRL, CORE_PULSE)
//   0x020-0x03F  Splash config (BG_COLOR at 0x020, VIDEO_MODE at 0x024)
//   0x040-0x04F  Input         (INPUT_P1, INPUT_P2, INPUT_P1_RAW)
//   0x060-0x07F  Video/HDMI    (VIDEO_STATUS, HDMI_DIAG)
//   0x0F0-0x0F4  DS2 wired     (DS2_STATUS, DS2_BUTTONS — read-only platform regs)
//   0x100-0x11F  OSD           (OSD_CTRL, OSD_STATUS, OSD_TRIGGER, -, OSD_CFG0, OSD_CFG1)
//   0x1000-0x1FFF Tile RAM     (2048 × 16-bit cells, packed 2-per-word)
//
// AXI4 subset: single-beat only (awlen=0, arlen=0), 4-byte aligned,
// 128-bit bus with byte-lane selection via awaddr[3:2].
// ============================================================================

module splash_hps_bridge (
    input  logic         clk,           // sys_clk (148.5 MHz)
    input  logic         reset_n,
    input  logic         h2f_reset,     // HPS-driven fabric reset (active high)

    // AXI4 slave — write address channel
    input  logic [3:0]   s_axi_awid,
    input  logic [37:0]  s_axi_awaddr,
    input  logic [7:0]   s_axi_awlen,
    input  logic [2:0]   s_axi_awsize,
    input  logic [1:0]   s_axi_awburst,
    input  logic         s_axi_awlock,
    input  logic [3:0]   s_axi_awcache,
    input  logic [2:0]   s_axi_awprot,
    input  logic         s_axi_awvalid,
    output logic         s_axi_awready,

    // AXI4 slave — write data channel
    input  logic [127:0] s_axi_wdata,
    input  logic [15:0]  s_axi_wstrb,
    input  logic         s_axi_wlast,
    input  logic         s_axi_wvalid,
    output logic         s_axi_wready,

    // AXI4 slave — write response channel
    output logic [3:0]   s_axi_bid,
    output logic [1:0]   s_axi_bresp,
    output logic         s_axi_bvalid,
    input  logic         s_axi_bready,

    // AXI4 slave — read address channel
    input  logic [3:0]   s_axi_arid,
    input  logic [37:0]  s_axi_araddr,
    input  logic [7:0]   s_axi_arlen,
    input  logic [2:0]   s_axi_arsize,
    input  logic [1:0]   s_axi_arburst,
    input  logic         s_axi_arlock,
    input  logic [3:0]   s_axi_arcache,
    input  logic [2:0]   s_axi_arprot,
    input  logic         s_axi_arvalid,
    output logic         s_axi_arready,

    // AXI4 slave — read data channel
    output logic [3:0]   s_axi_rid,
    output logic [127:0] s_axi_rdata,
    output logic [1:0]   s_axi_rresp,
    output logic         s_axi_rlast,
    output logic         s_axi_rvalid,
    input  logic         s_axi_rready,

    // Core control
    output logic         core_reset,

    // Splash config
    output logic [23:0]  bg_color,          // 0x020: background RGB
    output logic [1:0]   video_mode_req,    // 0x024: video mode request

    // Joypad outputs
    output logic [31:0]  joy0_buttons,      // INPUT_P1 (remapped, for core)
    output logic [31:0]  joy1_buttons,      // INPUT_P2
    output logic [31:0]  joy0_osd_buttons,  // INPUT_P1_RAW (un-remapped, for OSD FSM)

    // OSD config outputs
    output logic [31:0]  osd_ctrl,
    output logic [31:0]  osd_cfg0,
    output logic [31:0]  osd_cfg1,

    // OSD status inputs (from menu FSM)
    input  logic         osd_active,
    input  logic [4:0]   osd_cursor_row,

    // OSD trigger inputs (from menu FSM)
    input  logic         osd_set_trigger,
    input  logic         osd_back_trigger,
    input  logic [4:0]   osd_trigger_row,

    // OSD scroll triggers (from menu FSM)
    input  logic         osd_scroll_down_trigger,
    input  logic         osd_scroll_up_trigger,

    // Tile RAM write port
    output logic [10:0]  tile_wr_addr,
    output logic [15:0]  tile_wr_data,
    output logic         tile_wr_en,

    // Tile RAM read port (for bridge readback)
    output logic [10:0]  tile_rd_addr,
    input  logic [15:0]  tile_rd_data,

    // Video status inputs (CDC'd to sys_clk)
    input  logic         hdmi_ready_sync,
    input  logic         pll_locked_sync,
    input  logic         video_recover_busy,

    // HDMI INT diagnostics
    input  logic         hdmi_int_sync,
    input  logic [7:0]   hdmi_int_fall_count,
    input  logic         hdmi_int_ever_low,

    // Pulse outputs
    output logic         video_recover_pulse,
    output logic         hdmi_diag_clear,

    // DS2 wired controller (read-only platform registers at 0x0F0/0x104)
    input  logic [31:0]  ds2_buttons,
    input  logic [31:0]  ds2_analog,
    input  logic         ds2_connected,
    input  logic         ds2_error,
    input  logic [31:0]  ds2_rx_dbg0,
    input  logic [31:0]  ds2_rx_dbg1,
    input  logic [7:0]   ds2_rx_dbg2,
    input  logic [7:0]   ds2_id,
    input  logic [2:0]   ds2_cmd_phase,
    input  logic [3:0]   ds2_init_retry,
    input  logic [1:0]   ds2_init_variant
);

    // ====================================================================
    // Register file
    // ====================================================================

    // --- Control (0x010-0x014) ---
    logic [31:0] reg_core_ctrl;
    assign core_reset = reg_core_ctrl[0];

    // --- Splash config (0x020-0x03F) ---
    logic [31:0] reg_bg_color;
    logic [31:0] reg_video_mode;

    // Background color with luminance clamping (done in hardware so manual
    // register pokes can't make the UI unreadable). Max luminance = 180/255.
    // L = 0.299*R + 0.587*G + 0.114*B (scaled to 8-bit: 77*R + 150*G + 29*B) >> 8
    // If L > 180, scale all channels: ch = ch * 180 / L
    wire [7:0] bg_r_raw = reg_bg_color[23:16];
    wire [7:0] bg_g_raw = reg_bg_color[15:8];
    wire [7:0] bg_b_raw = reg_bg_color[7:0];
    wire [15:0] bg_lum = 16'(bg_r_raw) * 16'd77 + 16'(bg_g_raw) * 16'd150 + 16'(bg_b_raw) * 16'd29;
    wire [7:0] bg_lum_8 = bg_lum[15:8];
    wire bg_too_bright = (bg_lum_8 > 8'd180);
    // Scale: ch_out = ch_raw * 180 / bg_lum_8 (integer approx)
    wire [15:0] scaled_r = bg_too_bright ? (16'(bg_r_raw) * 16'd180 / 16'(bg_lum_8)) : 16'(bg_r_raw);
    wire [15:0] scaled_g = bg_too_bright ? (16'(bg_g_raw) * 16'd180 / 16'(bg_lum_8)) : 16'(bg_g_raw);
    wire [15:0] scaled_b = bg_too_bright ? (16'(bg_b_raw) * 16'd180 / 16'(bg_lum_8)) : 16'(bg_b_raw);
    assign bg_color = {scaled_r[7:0], scaled_g[7:0], scaled_b[7:0]};

    assign video_mode_req = reg_video_mode[1:0];

    // --- Input (0x040-0x04C) ---
    logic [31:0] reg_joy0_buttons;
    logic [31:0] reg_joy1_buttons;
    logic [31:0] reg_joy0_raw;
    assign joy0_buttons     = reg_joy0_buttons;
    assign joy1_buttons     = reg_joy1_buttons;
    assign joy0_osd_buttons = reg_joy0_raw;

    // --- OSD (0x100-0x114) ---
    logic [31:0] reg_osd_ctrl;
    logic [31:0] reg_osd_trigger;
    logic [31:0] reg_osd_cfg0;
    logic [31:0] reg_osd_cfg1;
    assign osd_ctrl = reg_osd_ctrl;
    assign osd_cfg0 = reg_osd_cfg0;
    assign osd_cfg1 = reg_osd_cfg1;

    // ====================================================================
    // Address decode helpers
    // ====================================================================
    function logic is_identity_addr(input logic [20:0] addr);
        return (addr[20:4] == 17'd0) && (addr[1:0] == 2'b00);
    endfunction

    function logic is_command_addr(input logic [20:0] addr);
        return (addr[20:5] == 16'd0) && addr[4] && (addr[1:0] == 2'b00);
    endfunction

    function logic is_config_addr(input logic [20:0] addr);
        return (addr[20:6] == 15'd0) && addr[5] && (addr[1:0] == 2'b00);
    endfunction

    function logic is_input_addr(input logic [20:0] addr);
        return (addr[20:7] == 14'd0) && addr[6] && !addr[5] && (addr[1:0] == 2'b00);
    endfunction

    function logic is_video_status_addr(input logic [20:0] addr);
        return (addr[20:7] == 14'd0) && addr[6] && addr[5] && (addr[1:0] == 2'b00);
    endfunction

    function logic is_osd_reg_addr(input logic [20:0] addr);
        return (addr[20:9] == 12'd0) && addr[8] && (addr[7:5] == 3'd0) && (addr[1:0] == 2'b00);
    endfunction

    function logic is_ds2_addr(input logic [20:0] addr);
        // 0x0F0-0x104: DS2 status/buttons/analog/raw-rx debug, aligned
        return (addr[20:9] == 12'd0) &&
               (((addr[8:4] == 5'h0F) || (addr[8:4] == 5'h10)) &&
                (addr[1:0] == 2'b00));
    endfunction

    function logic is_tile_addr(input logic [20:0] addr);
        return (addr[20:13] == 8'd0) && (addr[12] == 1'b1) && (addr[1:0] == 2'b00);
    endfunction

    // ====================================================================
    // Byte lane helpers (128-bit bus, 32-bit register access)
    // ====================================================================
    function logic [15:0] expected_wstrb_for_lane(input logic [1:0] lane);
        case (lane)
            2'b00: return 16'h000F;
            2'b01: return 16'h00F0;
            2'b10: return 16'h0F00;
            default: return 16'hF000;
        endcase
    endfunction

    function logic [31:0] extract_wdata(input logic [127:0] wdata, input logic [1:0] lane);
        case (lane)
            2'b00: return wdata[31:0];
            2'b01: return wdata[63:32];
            2'b10: return wdata[95:64];
            default: return wdata[127:96];
        endcase
    endfunction

    // ====================================================================
    // Write FSM
    // ====================================================================
    typedef enum logic [2:0] {
        W_IDLE,
        W_WAIT_W,
        W_PROCESS,
        W_TILE_PUSH,
        W_TILE_WAIT,
        W_BRESP
    } w_state_t;

    w_state_t w_state;

    logic [3:0]   aw_id_r;
    logic [20:0]  aw_addr_r;
    logic [1:0]   aw_lane_r;
    logic [31:0]  w_data_r;
    logic         w_valid_write;
    logic [1:0]   push_cnt;
    logic         aw_latched;
    logic         aw_unsupported_r;

    wire aw_unsupported = (s_axi_awlen != 8'd0) || (s_axi_awsize != 3'b010)
                        || (s_axi_awburst != 2'b01);

    // AXI handshake: accept AW in IDLE or WAIT_W, accept W in IDLE or WAIT_W
    assign s_axi_awready = (w_state == W_IDLE) ||
                           (w_state == W_WAIT_W && !aw_latched);
    assign s_axi_wready  = (w_state == W_IDLE && s_axi_awvalid) ||
                           (w_state == W_WAIT_W);

    // Tile RAM write port — active during TILE_PUSH and TILE_WAIT
    // Two cycles: PUSH writes low cell (push_cnt=0), WAIT writes high cell (push_cnt=1).
    always_comb begin
        tile_wr_en   = 1'b0;
        tile_wr_addr = 11'd0;
        tile_wr_data = 16'd0;
        if (w_state == W_TILE_PUSH || w_state == W_TILE_WAIT) begin
            tile_wr_addr = {aw_addr_r[11:2], push_cnt[0]};
            tile_wr_data = push_cnt[0] ? w_data_r[31:16] : w_data_r[15:0];
            tile_wr_en   = 1'b1;  // assert in BOTH states
        end
    end

    always_ff @(posedge clk or negedge reset_n) begin
        if (!reset_n) begin
            w_state          <= W_IDLE;
            aw_id_r          <= 4'd0;
            aw_addr_r        <= 21'd0;
            aw_lane_r        <= 2'd0;
            w_data_r         <= 32'd0;
            w_valid_write    <= 1'b0;
            push_cnt         <= 2'd0;
            aw_latched       <= 1'b0;
            aw_unsupported_r <= 1'b0;

            reg_core_ctrl    <= 32'd0;
            reg_bg_color     <= 32'h001428;   // default: dark navy
            reg_video_mode   <= 32'd1;        // default: 1080p (mode 1)
            reg_joy0_buttons <= 32'd0;
            reg_joy1_buttons <= 32'd0;
            reg_joy0_raw     <= 32'd0;
            reg_osd_ctrl     <= 32'h00000011; // enable + input_lock
            reg_osd_trigger  <= 32'd0;
            reg_osd_cfg0     <= 32'd0;
            reg_osd_cfg1     <= 32'd0;

            video_recover_pulse <= 1'b0;
            hdmi_diag_clear     <= 1'b0;
        end else if (h2f_reset) begin
            w_state          <= W_IDLE;
            aw_latched       <= 1'b0;
            reg_joy0_buttons <= 32'd0;
            reg_joy1_buttons <= 32'd0;
            reg_joy0_raw     <= 32'd0;
            video_recover_pulse <= 1'b0;
            hdmi_diag_clear     <= 1'b0;
        end else begin
            // Clear single-cycle pulses
            video_recover_pulse <= 1'b0;
            hdmi_diag_clear     <= 1'b0;

            case (w_state)
                W_IDLE: begin
                    aw_latched <= 1'b0;
                    if (s_axi_awvalid && s_axi_wvalid) begin
                        aw_id_r   <= s_axi_awid;
                        aw_addr_r <= s_axi_awaddr[20:0];
                        aw_lane_r <= s_axi_awaddr[3:2];
                        if (aw_unsupported) begin
                            w_valid_write <= 1'b0;
                        end else if (s_axi_wstrb == expected_wstrb_for_lane(s_axi_awaddr[3:2])) begin
                            w_data_r      <= extract_wdata(s_axi_wdata, s_axi_awaddr[3:2]);
                            w_valid_write <= 1'b1;
                        end else begin
                            w_valid_write <= 1'b0;
                        end
                        w_state <= W_PROCESS;
                    end else if (s_axi_awvalid) begin
                        aw_id_r          <= s_axi_awid;
                        aw_addr_r        <= s_axi_awaddr[20:0];
                        aw_lane_r        <= s_axi_awaddr[3:2];
                        aw_latched       <= 1'b1;
                        aw_unsupported_r <= aw_unsupported;
                        w_state          <= W_WAIT_W;
                    end
                end

                W_WAIT_W: begin
                    if (s_axi_wvalid) begin
                        if (aw_unsupported_r) begin
                            w_valid_write <= 1'b0;
                        end else if (s_axi_wstrb == expected_wstrb_for_lane(aw_lane_r)) begin
                            w_data_r      <= extract_wdata(s_axi_wdata, aw_lane_r);
                            w_valid_write <= 1'b1;
                        end else begin
                            w_valid_write <= 1'b0;
                        end
                        w_state <= W_PROCESS;
                    end
                end

                W_PROCESS: begin
                    if (!w_valid_write) begin
                        w_state <= W_BRESP;
                    end else if (is_command_addr(aw_addr_r)) begin
                        case (aw_addr_r[3:2])
                            2'd0: reg_core_ctrl <= w_data_r;
                            2'd1: begin  // CORE_PULSE
                                if (w_data_r[2]) video_recover_pulse <= 1'b1;
                                if (w_data_r[3]) hdmi_diag_clear     <= 1'b1;
                            end
                            default: ;
                        endcase
                        w_state <= W_BRESP;
                    end else if (is_config_addr(aw_addr_r)) begin
                        case (aw_addr_r[4:2])
                            3'd0: reg_bg_color   <= w_data_r;   // 0x020
                            3'd1: reg_video_mode <= w_data_r;   // 0x024
                            default: ;
                        endcase
                        w_state <= W_BRESP;
                    end else if (is_input_addr(aw_addr_r)) begin
                        case (aw_addr_r[3:2])
                            2'd0: reg_joy0_buttons <= w_data_r;
                            2'd1: reg_joy1_buttons <= w_data_r;
                            2'd2: reg_joy0_raw     <= w_data_r;
                            default: ;
                        endcase
                        w_state <= W_BRESP;
                    end else if (is_osd_reg_addr(aw_addr_r)) begin
                        case (aw_addr_r[4:2])
                            3'd0: reg_osd_ctrl    <= w_data_r;
                            3'd1: begin end  // OSD_STATUS read-only
                            3'd2: reg_osd_trigger <= reg_osd_trigger & ~w_data_r;  // W1C
                            3'd4: reg_osd_cfg0    <= w_data_r;
                            3'd5: reg_osd_cfg1    <= w_data_r;
                            default: ;
                        endcase
                        w_state <= W_BRESP;
                    end else if (is_tile_addr(aw_addr_r)) begin
                        push_cnt <= 2'd0;
                        w_state  <= W_TILE_PUSH;
                    end else begin
                        w_state <= W_BRESP;
                    end
                end

                W_TILE_PUSH: begin
                    // Write low cell, advance to high cell
                    push_cnt <= 2'd1;
                    w_state  <= W_TILE_WAIT;
                end

                W_TILE_WAIT: begin
                    // Write high cell, done
                    w_state <= W_BRESP;
                end

                W_BRESP: begin
                    if (s_axi_bready || !s_axi_bvalid) begin
                        w_state <= W_IDLE;
                    end
                end

                default: w_state <= W_IDLE;
            endcase

            // OSD trigger set from menu FSM — runs every cycle, AFTER W1C
            // in the case statement so set dominates clear when both happen
            // on the same cycle (matches NES bridge's proven pattern).
            if (osd_set_trigger) begin
                reg_osd_trigger[4]    <= 1'b1;   // action_pending
                reg_osd_trigger[12:8] <= osd_trigger_row;
            end
            if (osd_back_trigger)
                reg_osd_trigger[5]    <= 1'b1;   // back_pending
            if (osd_scroll_down_trigger)
                reg_osd_trigger[6]    <= 1'b1;   // scroll_down_pending
            if (osd_scroll_up_trigger)
                reg_osd_trigger[7]    <= 1'b1;   // scroll_up_pending

            // force_close self-clear (1 cycle after HPS writes it)
            if (reg_osd_ctrl[3])
                reg_osd_ctrl[3] <= 1'b0;
        end
    end

    // Write response
    assign s_axi_bid   = aw_id_r;
    assign s_axi_bresp = 2'b00;  // OKAY
    assign s_axi_bvalid = (w_state == W_BRESP);

    // ====================================================================
    // Read FSM
    // ====================================================================
    typedef enum logic [2:0] {
        R_IDLE,
        R_TILE_READ,
        R_RESP
    } r_state_t;

    typedef enum logic [3:0] {
        RDT_DEFAULT,
        RDT_IDENTITY,
        RDT_COMMAND,
        RDT_CONFIG,
        RDT_INPUT,
        RDT_VIDEO_STATUS,
        RDT_OSD_REG,
        RDT_TILE,
        RDT_DS2
    } rd_type_t;

    r_state_t  r_state;
    rd_type_t  rd_type;
    logic [3:0]  ar_id_r;
    logic [20:0] ar_addr_r;
    logic [1:0]  ar_lane_r;
    logic [1:0]  tile_rd_cnt;
    logic [31:0] tile_rd_accum;

    assign s_axi_arready = (r_state == R_IDLE);

    // Tile RAM read address — driven combinationally during R_TILE_READ
    always_comb begin
        tile_rd_addr = 11'd0;
        if (r_state == R_TILE_READ) begin
            tile_rd_addr = {ar_addr_r[11:2], tile_rd_cnt[1]};
        end
    end

    always_ff @(posedge clk or negedge reset_n) begin
        if (!reset_n) begin
            r_state       <= R_IDLE;
            rd_type       <= RDT_DEFAULT;
            ar_id_r       <= 4'd0;
            ar_addr_r     <= 21'd0;
            ar_lane_r     <= 2'd0;
            tile_rd_cnt   <= 2'd0;
            tile_rd_accum <= 32'd0;
        end else begin
            case (r_state)
                R_IDLE: begin
                    if (s_axi_arvalid) begin
                        ar_id_r   <= s_axi_arid;
                        ar_addr_r <= s_axi_araddr[20:0];
                        ar_lane_r <= s_axi_araddr[3:2];

                        if (is_identity_addr(s_axi_araddr[20:0]))
                            rd_type <= RDT_IDENTITY;
                        else if (is_command_addr(s_axi_araddr[20:0]))
                            rd_type <= RDT_COMMAND;
                        else if (is_config_addr(s_axi_araddr[20:0]))
                            rd_type <= RDT_CONFIG;
                        else if (is_input_addr(s_axi_araddr[20:0]))
                            rd_type <= RDT_INPUT;
                        else if (is_video_status_addr(s_axi_araddr[20:0]))
                            rd_type <= RDT_VIDEO_STATUS;
                        else if (is_osd_reg_addr(s_axi_araddr[20:0]))
                            rd_type <= RDT_OSD_REG;
                        else if (is_ds2_addr(s_axi_araddr[20:0]))
                            rd_type <= RDT_DS2;
                        else if (is_tile_addr(s_axi_araddr[20:0])) begin
                            rd_type     <= RDT_TILE;
                            tile_rd_cnt <= 2'd0;
                            r_state     <= R_TILE_READ;
                        end else
                            rd_type <= RDT_DEFAULT;

                        if (!is_tile_addr(s_axi_araddr[20:0]))
                            r_state <= R_RESP;
                    end
                end

                R_TILE_READ: begin
                    // Phased: cnt 0/1 = cell 0, cnt 2/3 = cell 1
                    if (tile_rd_cnt[0] == 1'b0) begin
                        tile_rd_cnt <= tile_rd_cnt + 2'd1;
                    end else begin
                        if (tile_rd_cnt == 2'd1)
                            tile_rd_accum[15:0]  <= tile_rd_data;
                        else
                            tile_rd_accum[31:16] <= tile_rd_data;
                        if (tile_rd_cnt == 2'd3)
                            r_state <= R_RESP;
                        else
                            tile_rd_cnt <= tile_rd_cnt + 2'd1;
                    end
                end

                R_RESP: begin
                    if (s_axi_rready) begin
                        r_state <= R_IDLE;
                    end
                end

                default: r_state <= R_IDLE;
            endcase
        end
    end

    // Read data mux
    logic [31:0] read_data_32;
    always_comb begin
        read_data_32 = 32'd0;
        case (rd_type)
            RDT_DEFAULT: read_data_32 = 32'd0;

            RDT_TILE: read_data_32 = tile_rd_accum;

            RDT_IDENTITY: begin
                case (ar_addr_r[3:2])
                    2'd0: read_data_32 = 32'h53504C41;          // CORE_ID = "SPLA"
                    2'd1: read_data_32 = 32'h00000100;          // ABI_VERSION = v1.0
                    2'd2: read_data_32 = {28'd0,
                                          osd_active,            // bit 3
                                          1'b0,                  // bit 2: rom_loaded (N/A)
                                          1'b0,                  // bit 1: paused (N/A)
                                          1'b1};                 // bit 0: core_ready (always)
                    2'd3: read_data_32 = {11'd0,                 // CORE_CAPS
                                          5'd16,                 // OSD tile rows
                                          8'd40,                 // OSD tile columns
                                          4'd0, 4'd0};          // no saves/savestates
                    default: read_data_32 = 32'd0;
                endcase
            end

            RDT_COMMAND: begin
                case (ar_addr_r[3:2])
                    2'd0: read_data_32 = reg_core_ctrl;
                    default: read_data_32 = 32'd0;
                endcase
            end

            RDT_CONFIG: begin
                case (ar_addr_r[4:2])
                    3'd0: read_data_32 = reg_bg_color;
                    3'd1: read_data_32 = reg_video_mode;
                    default: read_data_32 = 32'd0;
                endcase
            end

            RDT_INPUT: begin
                case (ar_addr_r[3:2])
                    2'd0: read_data_32 = reg_joy0_buttons;
                    2'd1: read_data_32 = reg_joy1_buttons;
                    2'd2: read_data_32 = reg_joy0_raw;
                    default: read_data_32 = 32'd0;
                endcase
            end

            RDT_VIDEO_STATUS: begin
                case (ar_addr_r[3:2])
                    2'd0: read_data_32 = {29'd0,
                                          video_recover_busy,
                                          pll_locked_sync,
                                          hdmi_ready_sync};
                    2'd1: read_data_32 = {16'd0,
                                          hdmi_int_fall_count,
                                          6'd0,
                                          hdmi_int_ever_low,
                                          hdmi_int_sync};
                    default: read_data_32 = 32'd0;
                endcase
            end

            RDT_OSD_REG: begin
                case (ar_addr_r[4:2])
                    3'd0: read_data_32 = reg_osd_ctrl;
                    3'd1: read_data_32 = {19'd0, osd_cursor_row, 7'd0, osd_active};
                    3'd2: read_data_32 = reg_osd_trigger;
                    3'd3: read_data_32 = 32'd0;
                    3'd4: read_data_32 = reg_osd_cfg0;
                    3'd5: read_data_32 = reg_osd_cfg1;
                    default: read_data_32 = 32'd0;
                endcase
            end

            // DS2 wired controller
            //   0x0F0 status, 0x0F4 buttons, 0x0F8 analog
            //   0x0FC raw rx[3:0], 0x100 raw rx[7:4], 0x104 raw rx[8]
            RDT_DS2: begin
                case (ar_addr_r[4:2])
                    3'b000: read_data_32 = ds2_rx_dbg0;           // 0x100
                    3'b001: read_data_32 = {24'd0, ds2_rx_dbg2};  // 0x104
                    3'b100: read_data_32 = {ds2_id,               // 0x0F0 [31:24]
                                           8'd0,
                                           ds2_init_retry,       // [15:12]
                                           1'b0,
                                           ds2_cmd_phase,        // [10:8]
                                           2'd0,
                                           ds2_init_variant,     // [5:4]
                                           2'd0,
                                           ds2_error,            // [1]
                                           ds2_connected};       // [0]
                    3'b101: read_data_32 = ds2_buttons;           // 0x0F4
                    3'b110: read_data_32 = ds2_analog;            // 0x0F8
                    3'b111: read_data_32 = ds2_rx_dbg1;           // 0x0FC
                    default: read_data_32 = 32'd0;
                endcase
            end

            default: read_data_32 = 32'd0;
        endcase
    end

    // Place read data in the correct 128-bit lane
    logic [127:0] rdata_128;
    always_comb begin
        rdata_128 = 128'd0;
        case (ar_lane_r)
            2'b00: rdata_128[31:0]    = read_data_32;
            2'b01: rdata_128[63:32]   = read_data_32;
            2'b10: rdata_128[95:64]   = read_data_32;
            2'b11: rdata_128[127:96]  = read_data_32;
        endcase
    end

    assign s_axi_rid   = ar_id_r;
    assign s_axi_rdata  = rdata_128;
    assign s_axi_rresp  = 2'b00;  // OKAY
    assign s_axi_rlast  = 1'b1;   // always single-beat
    assign s_axi_rvalid = (r_state == R_RESP);

endmodule
