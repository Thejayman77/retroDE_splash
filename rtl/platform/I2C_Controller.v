// ============================================================================
// I2C_Controller.v — Fixed-frame I2C master (3-byte write transactions)
// ============================================================================
//
// SPDX-License-Identifier: MIT
// Copyright (c) 2026 retroDE contributors
//
// Clean-room implementation, not derived from any GPL upstream. Released
// under the MIT license to allow reuse outside the retroDE project. The
// retroDE project as a whole is distributed under GPLv3 — see ../LICENSE
// for the combined-work terms. See ../LICENSES/MIT.txt for the full MIT
// text.
//
// ----------------------------------------------------------------------------
// Purpose
//   Simple I2C master that sends a fixed 24-bit frame per transaction:
//       I2C_DATA = { slave_addr[6:0], rw, reg_addr[7:0], data[7:0] }
//   Slave ACK is sampled after each of the three bytes. A STOP condition is
//   generated at the end of the frame.
//
// Timing contract (compatible with legacy I2C_HDMI_Config parent)
//   CLK       Fabric clock; state is registered on its rising edge.
//   CLK_EN    One-cycle pulse at the desired I2C bit rate (the parent feeds
//             one CLK_EN per SCL period). State only advances when CLK_EN
//             is asserted.
//   CLK_PHASE Square wave at the SCL rate. During actively clocked bit cells,
//             I2C_SCLK is driven as ~CLK_PHASE. Dedicated START/STOP hold
//             phases force SCL high or low for a full cell.
//   I2C_SDAT  Open-drain: driven low via 1'b0 or released to 1'bz. An
//             external or FPGA internal pull-up is required on this line.
//   I2C_SCLK  Actively driven (not open-drain). The DE25-Nano does not
//             appear to have a reliable pull-up on the HDMI I2C SCL net;
//             open-drain SCL left the bus silent. ADV7513-class HDMI TX
//             chips do not clock-stretch, so pure master drive is safe
//             and matches Terasic's reference behavior.
//
// Interface
//   Port list is preserved verbatim from the legacy module so this file is
//   a drop-in replacement. W_R is retained as a no-op input for source-
//   compatibility; direction is encoded in I2C_DATA[16] by convention.
//   SD_COUNTER and SDO are exposed for debug/observation only.
//
// Implementation note
//   This controller deliberately uses an explicit transaction phase counter
//   rather than a compact byte/bit FSM. The extra START-low and STOP-low
//   phases make the bus cadence closely match the long-proven DE25 behavior:
//   START hold (SCL high), one full low cell before the first clocked bit,
//   ACK sampled on the following byte phase, then a two-cell STOP sequence.
// ============================================================================

module I2C_Controller (
    input  wire        CLK,
    input  wire        CLK_EN,
    input  wire        CLK_PHASE,
    output wire        I2C_SCLK,
    inout  wire        I2C_SDAT,
    input  wire [23:0] I2C_DATA,
    input  wire        GO,
    output reg         END,
    input  wire        W_R,           // retained for interface compat; unused
    output wire        ACK,
    input  wire        RESET,
    output wire [5:0]  SD_COUNTER,    // debug: {state, byte_idx}
    output wire        SDO            // debug: current SDA drive value
);

    localparam [5:0] PH_IDLE       = 6'd0,
                     PH_START_HOLD = 6'd1,
                     PH_START_LOW  = 6'd2,
                     PH_B0_7       = 6'd3,
                     PH_B0_0       = 6'd10,
                     PH_ACK0       = 6'd11,
                     PH_B1_7       = 6'd12,
                     PH_B1_0       = 6'd19,
                     PH_ACK1       = 6'd20,
                     PH_B2_7       = 6'd21,
                     PH_B2_0       = 6'd28,
                     PH_ACK2       = 6'd29,
                     PH_STOP_LOW   = 6'd30,
                     PH_STOP_HIGH  = 6'd31,
                     PH_DONE       = 6'd32;

    reg  [5:0]  phase;
    reg  [23:0] frame_data;
    reg  [2:0]  ack_bits;
    reg         sda_release;

    wire phase_clocked =
        (phase >= PH_B0_7 && phase <= PH_ACK2);

    wire phase_drive_low =
        (phase == PH_START_HOLD) ||
        (phase == PH_START_LOW)  ||
        (phase == PH_STOP_LOW)   ||
        (phase == PH_STOP_HIGH);

    assign I2C_SCLK =
        (phase == PH_IDLE || phase == PH_START_HOLD || phase == PH_STOP_HIGH || phase == PH_DONE) ? 1'b1 :
        (phase == PH_START_LOW || phase == PH_STOP_LOW) ? 1'b0 :
                                                          ~CLK_PHASE;

    assign I2C_SDAT   = sda_release ? 1'bz : 1'b0;
    assign ACK        = |ack_bits;
    assign SDO        = sda_release;
    assign SD_COUNTER = phase;

    always @(posedge CLK or negedge RESET) begin
        if (!RESET) begin
            phase     <= PH_IDLE;
            frame_data <= 24'd0;
            ack_bits  <= 3'd0;
            sda_release <= 1'b1;
            END       <= 1'b0;
        end
        else if (CLK_EN) begin
            case (phase)
                PH_IDLE: begin
                    END <= 1'b0;
                    sda_release <= 1'b1;
                    if (GO) begin
                        frame_data <= I2C_DATA;
                        ack_bits   <= 3'd0;
                        sda_release <= 1'b0;
                        phase      <= PH_START_HOLD;
                    end
                end

                PH_START_HOLD: begin
                    sda_release <= 1'b0;
                    phase <= PH_START_LOW;
                end

                PH_START_LOW: begin
                    sda_release <= frame_data[23];
                    phase <= PH_B0_7;
                end

                PH_B0_7: begin sda_release <= frame_data[22]; phase <= 6'd4;  end
                6'd4   : begin sda_release <= frame_data[21]; phase <= 6'd5;  end
                6'd5   : begin sda_release <= frame_data[20]; phase <= 6'd6;  end
                6'd6   : begin sda_release <= frame_data[19]; phase <= 6'd7;  end
                6'd7   : begin sda_release <= frame_data[18]; phase <= 6'd8;  end
                6'd8   : begin sda_release <= frame_data[17]; phase <= 6'd9;  end
                6'd9   : begin sda_release <= frame_data[16]; phase <= PH_B0_0; end
                PH_B0_0: begin sda_release <= 1'b1;          phase <= PH_ACK0; end

                PH_ACK0: begin
                    ack_bits[0] <= I2C_SDAT;
                    sda_release <= frame_data[15];
                    phase       <= PH_B1_7;
                end

                PH_B1_7: begin sda_release <= frame_data[14]; phase <= 6'd13; end
                6'd13  : begin sda_release <= frame_data[13]; phase <= 6'd14; end
                6'd14  : begin sda_release <= frame_data[12]; phase <= 6'd15; end
                6'd15  : begin sda_release <= frame_data[11]; phase <= 6'd16; end
                6'd16  : begin sda_release <= frame_data[10]; phase <= 6'd17; end
                6'd17  : begin sda_release <= frame_data[9];  phase <= 6'd18; end
                6'd18  : begin sda_release <= frame_data[8];  phase <= PH_B1_0; end
                PH_B1_0: begin sda_release <= 1'b1;          phase <= PH_ACK1; end

                PH_ACK1: begin
                    ack_bits[1] <= I2C_SDAT;
                    sda_release <= frame_data[7];
                    phase       <= PH_B2_7;
                end

                PH_B2_7: begin sda_release <= frame_data[6]; phase <= 6'd22; end
                6'd22  : begin sda_release <= frame_data[5]; phase <= 6'd23; end
                6'd23  : begin sda_release <= frame_data[4]; phase <= 6'd24; end
                6'd24  : begin sda_release <= frame_data[3]; phase <= 6'd25; end
                6'd25  : begin sda_release <= frame_data[2]; phase <= 6'd26; end
                6'd26  : begin sda_release <= frame_data[1]; phase <= 6'd27; end
                6'd27  : begin sda_release <= frame_data[0]; phase <= PH_B2_0; end
                PH_B2_0: begin sda_release <= 1'b1;         phase <= PH_ACK2; end

                PH_ACK2: begin
                    ack_bits[2] <= I2C_SDAT;
                    sda_release <= 1'b0;
                    phase       <= PH_STOP_LOW;
                end

                PH_STOP_LOW: begin
                    sda_release <= 1'b0;
                    phase       <= PH_STOP_HIGH;
                end

                PH_STOP_HIGH: begin
                    sda_release <= 1'b1;
                    phase <= PH_DONE;
                end

                PH_DONE: begin
                    END <= 1'b1;
                    sda_release <= 1'b1;
                    if (!GO)
                        phase <= PH_IDLE;
                end

                default: phase <= PH_IDLE;
            endcase
        end
    end

endmodule
