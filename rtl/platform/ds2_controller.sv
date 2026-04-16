// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
// ============================================================================
// ds2_controller.sv — PlayStation 2 (DualShock 2) Wired Controller Interface
// ============================================================================
// SPI master that polls a DS2 controller via GPIO pins and exposes the
// decoded button state as a RetroDE joy bitmap.
//
// Independent implementation of the documented PS2/DualShock 2 protocol
// (see https://store.curiousinventor.com/guides/PS2/ and
// https://gamesx.com/controldata/psxcont/psxcont.htm). Validated against
// reliability observations from nand2mario/snestang (125 kHz wire rate,
// single-clock-domain FSM). No code is derived from snestang.
//
// Design summary:
//   - 125 kHz SPI clock (reliable across all DS2 controllers/adapters)
//   - Single always_ff block for all state + SPI clock + edge handling
//   - ~60 Hz polling rate
//   - Digital mode (5-byte transaction)
//
// SPI Mode 3: CPOL=1 (idle high), CPHA=1 (data changes on falling, sampled on rising)
// DS2 protocol: CMD driven on falling edge, DATA sampled on rising edge, LSB first.
//
// Analog mode init (2026-04):
//   Real DualShock 2 pads, clones, and adapters all disagree on which
//   config flow they honor. We try a ladder of four increasingly
//   stripped-down init variants, picking the strongest first and only
//   falling back when P_VERIFY shows the pad didn't enter analog mode.
//
//     variant  |  SET_MODE lock byte  |  Send $4D rumble map?
//     ---------+----------------------+-----------------------
//        0     |        $03           |         yes            (full Sony flow)
//        1     |        $00           |         yes
//        2     |        $03           |         no
//        3     |        $00           |         no             (cheap-pad fallback)
//
//   Base phase sequence:
//     P_ENTER_CFG   $01 $43 $00 $01 $00              enter config
//     P_QUERY       $01 $45 $00 $00*6               query mode
//     P_SET_MODE    $01 $44 $00 $01 <lock>           analog on [+ lock]
//     P_MAP_RUMBLE  $01 $4D $00 $00 $01 $FF*4        (variants 0/1 only)
//     P_EXIT_CFG    $01 $43 $00 $00 $5A $5A $5A $5A $5A
//     P_VERIFY      $01 $42 ...                      first real poll
//     P_POLL        $01 $42 ...                      steady state
//
//   We do NOT dive into config mode immediately on reset. The controller
//   first has to answer a normal $42 poll in either digital ($41/$42) or
//   analog ($73/$79) mode. Only after a real digital poll do we begin the
//   analog-config ladder. This matches the older proven controller more
//   closely and avoids marooning some pads in $F3 config mode at power-up.
//
//   Per variant we allow VARIANT_MAX_ATTEMPTS retries before advancing
//   to the next variant. After EXIT_CFG we also give the pad two normal
//   polls to settle into its new mode before declaring that variant a
//   failure; some controllers don't report $73/$79 until the second poll
//   after leaving config mode. After all four variants fail we fall back
//   to steady-state P_POLL; the HPS D-pad-to-analog fallback takes over
//   from there so digital-only pads still drive games like Downland.
//
//   Buttons and analog sticks decode from any POLL-mode response
//   (ID top nibble != $F). Config-mode responses ($Fx) carry config
//   data in rx_buf[3..4], not the button bitmap, so we skip decode on
//   those to avoid spraying phantom presses during init.
//
// Part of the RetroDE platform shell — instantiated in every core top-level.
// ============================================================================

module ds2_controller #(
    parameter int CLK_HZ = 85_909_080
)(
    input  logic        clk,
    input  logic        reset_n,

    output logic        ds2_clk,
    output logic        ds2_cmd,
    input  logic        ds2_data,
    output logic        ds2_attn,

    output logic [31:0] ds2_buttons,
    // Packed analog axes matching the dragoncoco DAC wiring layout:
    //   [7:0]   = P1 Y (left-stick Y)
    //   [15:8]  = P1 X (left-stick X)
    //   [23:16] = P2 Y (right-stick Y)
    //   [31:24] = P2 X (right-stick X)
    // The CoCo's joystick DAC reads X from bits [15:8] and Y from [7:0]
    // of each 16-bit half (see dragoncoco.sv dpad overrides). All bytes
    // are 0x80 when sticks are centred (DS2 native — no Y inversion).
    // Bytes are held at 0x80 until the controller reports an analog-mode
    // ID (0x73 / 0x79); digital-mode controllers keep them centred so
    // the bridge never sees garbage from a stale rx_buf.
    output logic [31:0] ds2_analog,
    output logic        ds2_connected,
    output logic        ds2_error,
    output logic [31:0] ds2_rx_dbg0,    // {rx3,rx2,rx1,rx0}
    output logic [31:0] ds2_rx_dbg1,    // {rx7,rx6,rx5,rx4}
    output logic [7:0]  ds2_rx_dbg2,    // rx8

    // Raw protocol ID byte from the last accepted poll response. Lets
    // the HPS (or a diagnostic tool) read back whether the controller
    // reported digital ($41), analog ($73), or pressure ($79) mode.
    // Latches 0 until the first valid response arrives.
    output logic [7:0]  ds2_id,

    // Diagnostics for init-FSM progress.
    output logic [2:0]  ds2_cmd_phase_dbg,
    output logic [3:0]  ds2_init_retry_dbg,
    output logic [1:0]  ds2_init_variant_dbg
);

// =========================================================================
// Input synchronizer — ds2_data is async external input
// =========================================================================
(* dont_merge, preserve *) logic [1:0] ds2_data_sync;
always_ff @(posedge clk or negedge reset_n) begin
    if (!reset_n)
        ds2_data_sync <= 2'b11;
    else
        ds2_data_sync <= {ds2_data_sync[0], ds2_data};
end
wire data_in = ds2_data_sync[1];

// =========================================================================
// Half-period tick at 125 kHz → 4us per half-period
// =========================================================================
localparam int HALF_PERIOD = CLK_HZ / 250_000;
localparam int POLL_TICKS  = CLK_HZ / 60;
localparam int CLK_DIV_W   = (HALF_PERIOD > 1) ? $clog2(HALF_PERIOD) : 1;
localparam int POLL_W      = (POLL_TICKS  > 1) ? $clog2(POLL_TICKS)  : 1;
localparam logic [CLK_DIV_W-1:0] HALF_PERIOD_LAST = HALF_PERIOD - 1;
localparam logic [POLL_W-1:0]    POLL_TICKS_LAST  = POLL_TICKS - 1;

logic [CLK_DIV_W-1:0] clk_div;
logic                            tick;  // one sys_clk pulse per half-period

always_ff @(posedge clk or negedge reset_n) begin
    if (!reset_n) begin
        clk_div <= '0;
        tick    <= 1'b0;
    end else begin
        tick <= 1'b0;
        if (clk_div == HALF_PERIOD_LAST) begin
            clk_div <= '0;
            tick    <= 1'b1;
        end else begin
            clk_div <= clk_div + 1;
        end
    end
end

// =========================================================================
// Transaction state machine
// =========================================================================
// All SPI pin driving, phase tracking, and data shifting happen in ONE
// always_ff block. No cross-block observation issues.

typedef enum logic [2:0] {
    ST_IDLE,
    ST_SETUP,       // ATTN low, wait before first byte
    ST_CLK_FALL,    // drive CMD, pull clock low
    ST_CLK_RISE,    // raise clock high
    ST_SAMPLE,      // sample DATA after clock-high hold
    ST_BYTE_GAP,    // inter-byte pause (one tick)
    ST_RELEASE,     // deassert ATTN
    ST_PROCESS      // decode results
} state_t;

state_t state;
logic [2:0]  bit_cnt;
logic [3:0]  byte_idx;
logic [7:0]  tx_shift;
logic [7:0]  rx_shift;
logic [7:0]  rx_buf [0:8];
logic [3:0]  wait_cnt;
logic [POLL_W-1:0] poll_cnt;

// Init phase sequencer. See header for state-by-state protocol.
localparam logic [2:0] P_ENTER_CFG   = 3'd0;
localparam logic [2:0] P_QUERY       = 3'd1;
localparam logic [2:0] P_SET_MODE    = 3'd2;
localparam logic [2:0] P_MAP_RUMBLE  = 3'd3;
localparam logic [2:0] P_EXIT_CFG    = 3'd4;
localparam logic [2:0] P_VERIFY      = 3'd5;
localparam logic [2:0] P_POLL        = 3'd6;

localparam logic [1:0] VARIANT_LAST_IDX    = 2'd3;  // last recipe index (4 total)
localparam logic [1:0] VARIANT_MAX_ATTEMPT = 2'd1;  // 2 tries per recipe (0,1)

logic [2:0] cmd_phase;
logic [3:0] init_retry;        // global attempt count (telemetry)
logic [1:0] init_variant;      // 0..3; see header table
logic [1:0] variant_attempt;   // attempts within the current variant
logic       verify_grace;      // allow one extra post-exit poll before failure
logic       init_exhausted;    // all variants failed; stay in digital fallback

assign ds2_cmd_phase_dbg    = cmd_phase;
assign ds2_init_retry_dbg   = init_retry;
assign ds2_init_variant_dbg = init_variant;

// Skip 0x4D for variants 2 and 3 (high bit = skip rumble map)
wire skip_rumble_map = init_variant[1];

// The older proven controller does short 5-byte polls in digital/unknown
// mode and long 9-byte polls once the pad identifies as analog-ish. Keeping
// early polls short avoids over-talking some digital-mode pads/adapters.
function automatic logic [3:0] tx_last_byte(input logic [2:0] phase,
                                            input logic [7:0] last_id);
    if (phase == P_VERIFY || phase == P_POLL) begin
        case (last_id)
            8'h23, 8'h53, 8'h73, 8'h79, 8'hE3, 8'hF3: return 4'd8;
            default:                                   return 4'd4;
        endcase
    end
    return 4'd8;
endfunction

// 9-byte TX script indexed by (phase, idx). Sending nine bytes for every
// transaction keeps the bit/byte counters uniform; unused trailing bytes
// are padding and the controller ignores them.
function automatic logic [7:0] tx_data(input logic [2:0] phase,
                                        input logic [3:0] idx);
    case (phase)
    P_ENTER_CFG: begin  // $01 $43 $00 $01 $00 ...
        case (idx)
            4'd0:    return 8'h01;
            4'd1:    return 8'h43;
            4'd3:    return 8'h01;
            default: return 8'h00;
        endcase
    end
    P_QUERY: begin      // $01 $45 $00 $00 $00 $00 $00 $00 $00
        case (idx)
            4'd0:    return 8'h01;
            4'd1:    return 8'h45;
            default: return 8'h00;
        endcase
    end
    P_SET_MODE: begin   // $01 $44 $00 $01 <lock> ...
        // Lock byte (idx 4) chosen per init_variant: $03 = lock mode
        // (full Sony flow, prevents the analog/digital toggle button
        // from taking effect), $00 = no lock. Some cheap pads NAK the
        // lock form and we retry with $00.
        case (idx)
            4'd0:    return 8'h01;
            4'd1:    return 8'h44;
            4'd3:    return 8'h01;
            4'd4:    return init_variant[0] ? 8'h00 : 8'h03;
            default: return 8'h00;
        endcase
    end
    P_MAP_RUMBLE: begin // $01 $4D $00 $00 $01 $FF $FF $FF $FF
        // Standard actuator map — byte 4 = small rumble motor source,
        // byte 5..8 = unused (source = $FF / none). Variants 2/3 skip
        // this phase entirely via the transition logic below.
        case (idx)
            4'd0:    return 8'h01;
            4'd1:    return 8'h4D;
            4'd4:    return 8'h01;
            4'd5:    return 8'hFF;
            4'd6:    return 8'hFF;
            4'd7:    return 8'hFF;
            4'd8:    return 8'hFF;
            default: return 8'h00;
        endcase
    end
    P_EXIT_CFG: begin   // $01 $43 $00 $00 $5A $5A $5A $5A $5A
        case (idx)
            4'd0:    return 8'h01;
            4'd1:    return 8'h43;
            4'd2:    return 8'h00;
            4'd3:    return 8'h00;
            default: return 8'h5A;
        endcase
    end
    default: begin      // P_VERIFY / P_POLL — normal poll $01 $42 ...
        case (idx)
            4'd0:    return 8'h01;
            4'd1:    return 8'h42;
            default: return 8'h00;
        endcase
    end
    endcase
endfunction

always_ff @(posedge clk or negedge reset_n) begin
    if (!reset_n) begin
        state     <= ST_IDLE;
        ds2_clk   <= 1'b1;
        ds2_cmd   <= 1'b1;
        ds2_attn  <= 1'b1;
        bit_cnt   <= 3'd0;
        byte_idx  <= 4'd0;
        tx_shift  <= 8'hFF;
        rx_shift  <= 8'hFF;
        wait_cnt  <= 4'd0;
        poll_cnt  <= '0;
        // cmd_phase is driven from the decode block below — keep it out
        // of this block to avoid multiple-driver synthesis errors.
        for (int i = 0; i < 9; i++) rx_buf[i] <= 8'hFF;
    end else begin
        case (state)

        ST_IDLE: begin
            ds2_clk  <= 1'b1;
            ds2_cmd  <= 1'b1;
            ds2_attn <= 1'b1;
            if (poll_cnt >= POLL_TICKS_LAST) begin
                poll_cnt <= '0;
                wait_cnt <= 4'd0;
                state    <= ST_SETUP;
            end else begin
                poll_cnt <= poll_cnt + 1;
            end
        end

        // Assert ATTN, wait ~32us (8 ticks) for controller to wake
        ST_SETUP: begin
            ds2_attn <= 1'b0;
            ds2_clk  <= 1'b1;
            if (tick) begin
                if (wait_cnt >= 4'd7) begin
                    byte_idx <= 4'd0;
                    bit_cnt  <= 3'd0;
                    tx_shift <= tx_data(cmd_phase, 4'd0);
                    rx_shift <= 8'h00;
                    state    <= ST_CLK_FALL;
                end else begin
                    wait_cnt <= wait_cnt + 4'd1;
                end
            end
        end

        // Falling edge: drive CMD bit (LSB first), clock goes low
        ST_CLK_FALL: begin
            if (tick) begin
                ds2_clk <= 1'b0;
                ds2_cmd <= tx_shift[0];
                state   <= ST_CLK_RISE;
            end
        end

        // Rising edge: clock goes high. Sampling happens one tick later so
        // the controller has time to drive DATA after the active edge.
        ST_CLK_RISE: begin
            if (tick) begin
                ds2_clk <= 1'b1;
                state   <= ST_SAMPLE;
            end
        end

        // Sample DATA bit (LSB first) after a full high half-cell.
        ST_SAMPLE: begin
            if (tick) begin
                rx_shift <= {data_in, rx_shift[7:1]};
                tx_shift <= {1'b1, tx_shift[7:1]};

                if (bit_cnt == 3'd7) begin
                    // Byte complete
                    rx_buf[byte_idx] <= {data_in, rx_shift[7:1]};

                    if (byte_idx == tx_last_byte(cmd_phase, ds2_id)) begin
                        // Transaction done (9 bytes read)
                        wait_cnt <= 4'd0;
                        state    <= ST_RELEASE;
                    end else begin
                        // Next byte after a gap
                        byte_idx <= byte_idx + 4'd1;
                        bit_cnt  <= 3'd0;
                        tx_shift <= tx_data(cmd_phase, byte_idx + 4'd1);
                        rx_shift <= 8'h00;
                        state    <= ST_BYTE_GAP;
                    end
                end else begin
                    bit_cnt <= bit_cnt + 3'd1;
                    state   <= ST_CLK_FALL;
                end
            end
        end

        // One-tick gap between bytes (~8us at 125 kHz)
        ST_BYTE_GAP: begin
            if (tick)
                state <= ST_CLK_FALL;
        end

        // Deassert ATTN, brief hold
        ST_RELEASE: begin
            ds2_attn <= 1'b1;
            ds2_clk  <= 1'b1;
            ds2_cmd  <= 1'b1;
            if (tick) begin
                if (wait_cnt >= 4'd3)
                    state <= ST_PROCESS;
                else
                    wait_cnt <= wait_cnt + 4'd1;
            end
        end

        ST_PROCESS: begin
            state <= ST_IDLE;
        end

        default: state <= ST_IDLE;
        endcase
    end
end

// =========================================================================
// Result decode + init sequencer with validation
// =========================================================================
// ID byte (rx_buf[1]) codes:
//   $F3        configuration-mode response (top nibble $F while in cfg)
//   $41 / $42  digital mode, 2 button bytes
//   $73        analog red-LED mode, 2 buttons + 4 analog bytes
//   $79        analog + pressure mode, same stick layout
//   $FF        no controller present / bus floating
logic [1:0] no_controller_cnt;

wire in_cfg_response = (rx_buf[1][7:4] == 4'hF);
wire analog_mode     = (rx_buf[1] == 8'h73) || (rx_buf[1] == 8'h79);

always_ff @(posedge clk or negedge reset_n) begin
    if (!reset_n) begin
        ds2_buttons       <= 32'd0;
        ds2_analog        <= {8'h80, 8'h80, 8'h80, 8'h80};
        ds2_connected     <= 1'b0;
        ds2_error         <= 1'b0;
        ds2_rx_dbg0       <= 32'hFFFFFFFF;
        ds2_rx_dbg1       <= 32'hFFFFFFFF;
        ds2_rx_dbg2       <= 8'hFF;
        no_controller_cnt <= 2'd0;
        cmd_phase         <= P_POLL;
        init_retry        <= 4'd0;
        init_variant      <= 2'd0;
        variant_attempt   <= 2'd0;
        verify_grace      <= 1'b0;
        init_exhausted    <= 1'b0;
        ds2_id            <= 8'h00;
    end else if (state == ST_PROCESS) begin
        if (rx_buf[1] == 8'hFF || rx_buf[2] != 8'h5A) begin
            // No response / malformed response
            if (no_controller_cnt < 2'd3)
                no_controller_cnt <= no_controller_cnt + 2'd1;
            if (no_controller_cnt >= 2'd2) begin
                ds2_connected   <= 1'b0;
                ds2_buttons     <= 32'd0;
                ds2_analog      <= {8'h80, 8'h80, 8'h80, 8'h80};
                ds2_error       <= (rx_buf[1] != 8'hFF);
                ds2_rx_dbg0     <= {rx_buf[3], rx_buf[2], rx_buf[1], rx_buf[0]};
                ds2_rx_dbg1     <= {rx_buf[7], rx_buf[6], rx_buf[5], rx_buf[4]};
                ds2_rx_dbg2     <= rx_buf[8];
                cmd_phase       <= P_POLL;
                init_retry      <= 4'd0;
                init_variant    <= 2'd0;   // reconnect → start from full flow
                variant_attempt <= 2'd0;
                verify_grace    <= 1'b0;
                init_exhausted  <= 1'b0;
            end
        end else begin
            no_controller_cnt <= 2'd0;
            ds2_connected     <= 1'b1;
            ds2_error         <= 1'b0;
            ds2_rx_dbg0       <= {rx_buf[3], rx_buf[2], rx_buf[1], rx_buf[0]};
            ds2_rx_dbg1       <= {rx_buf[7], rx_buf[6], rx_buf[5], rx_buf[4]};
            ds2_rx_dbg2       <= rx_buf[8];
            ds2_id            <= rx_buf[1];

            // Decode buttons + analog whenever the controller responded
            // with a poll-mode ID (top nibble != $F). Config-mode
            // responses ($Fx) carry config data in bytes 3..4, not the
            // button bitmap, so we must NOT decode those — but we still
            // want digital buttons during P_VERIFY (which sends $42 and
            // gets back $41/$73) and after the FSM settles, even if it
            // never reaches the analog $73 ID.
            if (!in_cfg_response) begin
                ds2_buttons <= {
                    20'd0,
                    ~rx_buf[4][3],    // bit 11: R1 -> R
                    ~rx_buf[4][2],    // bit 10: L1 -> L
                    ~rx_buf[4][5],    // bit 9:  Circle -> A
                    ~rx_buf[4][4],    // bit 8:  Triangle -> X
                    ~rx_buf[4][6],    // bit 7:  Cross -> B
                    ~rx_buf[4][7],    // bit 6:  Square -> Y
                    ~rx_buf[3][0],    // bit 5:  Select -> SELECT
                    ~rx_buf[3][3],    // bit 4:  Start -> START
                    ~rx_buf[3][4],    // bit 3:  D-Up -> UP
                    ~rx_buf[3][6],    // bit 2:  D-Down -> DOWN
                    ~rx_buf[3][7],    // bit 1:  D-Left -> LEFT
                    ~rx_buf[3][5]     // bit 0:  D-Right -> RIGHT
                };

                if (analog_mode) begin
                    // Pack for dragoncoco DAC {X[15:8], Y[7:0]}:
                    //   [7:0]   = LY, [15:8]  = LX
                    //   [23:16] = RY, [31:24] = RX
                    ds2_analog <= {rx_buf[5], rx_buf[6],
                                   rx_buf[7], rx_buf[8]};
                end else begin
                    ds2_analog <= {8'h80, 8'h80, 8'h80, 8'h80};
                end
            end

            // Phase transition with validation.
            case (cmd_phase)
            P_ENTER_CFG: begin
                // Current response is still last-mode; config applies
                // starting with the NEXT transaction. Advance blindly.
                cmd_phase <= P_QUERY;
                init_exhausted <= 1'b0;
            end
            P_QUERY: begin
                // Must now be in config mode ($Fx). Any other ID means
                // the enter-config command didn't take — retry.
                if (in_cfg_response)
                    cmd_phase <= P_SET_MODE;
                else
                    cmd_phase <= P_POLL;
                verify_grace <= 1'b0;
            end
            P_SET_MODE: begin
                if (in_cfg_response)
                    // Variants 0/1 send rumble map; 2/3 skip straight to exit.
                    cmd_phase <= skip_rumble_map ? P_EXIT_CFG : P_MAP_RUMBLE;
                else
                    cmd_phase <= P_POLL;
                verify_grace <= 1'b0;
            end
            P_MAP_RUMBLE: begin
                if (in_cfg_response)
                    cmd_phase <= P_EXIT_CFG;
                else
                    cmd_phase <= P_POLL;
                verify_grace <= 1'b0;
            end
            P_EXIT_CFG: begin
                // Last response still carries config ID; next poll will
                // reveal whether the mode switch stuck. Some pads need
                // one extra 0x42 poll after leaving config before they
                // begin reporting $73/$79, so give them one grace poll.
                cmd_phase    <= P_VERIFY;
                verify_grace <= 1'b1;
            end
            P_VERIFY: begin
                if (analog_mode) begin
                    // This variant worked. Lock it in.
                    cmd_phase       <= P_POLL;
                    init_retry      <= 4'd0;
                    variant_attempt <= 2'd0;
                    verify_grace    <= 1'b0;
                    init_exhausted  <= 1'b0;
                end else if (init_exhausted) begin
                    // We are only trying to escape config mode, not keep
                    // climbing the full ladder forever.
                    cmd_phase    <= P_POLL;
                    verify_grace <= 1'b0;
                end else if (verify_grace) begin
                    verify_grace <= 1'b0;
                    cmd_phase    <= P_VERIFY;
                end else if (variant_attempt < VARIANT_MAX_ATTEMPT) begin
                    // Retry same variant (attempts 0 and 1 = 2 total).
                    variant_attempt <= variant_attempt + 2'd1;
                    init_retry      <= init_retry + 4'd1;
                    cmd_phase       <= P_ENTER_CFG;
                    verify_grace    <= 1'b0;
                end else if (init_variant < VARIANT_LAST_IDX) begin
                    // Advance to next variant, reset variant retries.
                    init_variant    <= init_variant + 2'd1;
                    variant_attempt <= 2'd0;
                    init_retry      <= init_retry + 4'd1;
                    cmd_phase       <= P_ENTER_CFG;
                    verify_grace    <= 1'b0;
                end else begin
                    // All variants exhausted. Drop back to steady-state
                    // polling and let software fallback handle digital
                    // mode. If the pad is still stuck in $F3, P_POLL will
                    // keep trying to send EXIT_CFG until it drops out.
                    cmd_phase      <= P_POLL;
                    verify_grace   <= 1'b0;
                    init_exhausted <= 1'b1;
                end
            end
            P_POLL: begin
                // Steady state.
                //  - If the pad is marooned in config mode, always try to
                //    send EXIT_CFG again so buttons can at least recover.
                //  - If we have a normal digital response and have not yet
                //    exhausted the ladder, start analog bring-up from here.
                if (in_cfg_response) begin
                    cmd_phase    <= P_EXIT_CFG;
                    verify_grace <= 1'b0;
                end else if (!analog_mode && !init_exhausted) begin
                    cmd_phase       <= P_ENTER_CFG;
                    variant_attempt <= 2'd0;
                    verify_grace    <= 1'b0;
                end
            end
            default: cmd_phase <= P_POLL;
            endcase
        end
    end
end

endmodule
