// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
// ============================================================================
// I2S Transmitter — Standard I2S Audio Output
// ============================================================================
// Generates SCLK, LRCLK, and serial I2S data from a 12.288 MHz master clock.
//
// Clock structure:
//   MCLK   = 12.288 MHz (input)
//   SCLK   = MCLK / 4  = 3.072 MHz (bit clock)
//   LRCLK  = SCLK / 64 = 48 kHz    (word select: 0=left, 1=right)
//   Frame  = 64 SCLK = 32 per channel (16 data + 16 padding)
//
// Standard I2S format:
//   - MSB-first, 16-bit audio
//   - 1-bit delay after LRCLK transition before MSB
//   - Data transitions on SCLK falling edge
//   - Receiver samples on SCLK rising edge
//
// 256 MCLK ticks per audio frame = 48 kHz sample rate
// ============================================================================

module i2s_tx (
    input  logic        mclk,           // 12.288 MHz audio master clock
    input  logic        reset_n,

    // Audio sample inputs (active on sample_tick)
    input  logic [15:0] left_sample,
    input  logic [15:0] right_sample,

    // I2S outputs
    output logic        sclk,           // 3.072 MHz bit clock
    output logic        lrclk,          // 48 kHz word select (0=left, 1=right)
    output logic        i2s_data,       // serial data, MSB-first

    // Sample request
    output logic        sample_tick     // 1-cycle pulse at 48 kHz
);

// ---------------------------------------------------------------
// Master counter: 256 MCLK ticks = 1 audio frame @ 48 kHz
//   [1:0]  = MCLK sub-divider (SCLK = MCLK / 4 = 3.072 MHz)
//   [6:2]  = bit slot within half-frame (0-31)
//   [7]    = channel (0 = left, 1 = right)
// ---------------------------------------------------------------

logic [7:0] mclk_cnt;

// Shift register for serial output
logic [15:0] shift_reg;

// Convenience signals
wire [4:0] bit_slot = mclk_cnt[6:2];
wire       channel  = mclk_cnt[7];

always_ff @(posedge mclk or negedge reset_n) begin
    if (!reset_n) begin
        mclk_cnt    <= 8'd0;
        sclk        <= 1'b1;
        lrclk       <= 1'b0;
        i2s_data    <= 1'b0;
        shift_reg   <= 16'd0;
        sample_tick <= 1'b0;
    end else begin
        mclk_cnt <= mclk_cnt + 1'b1;

        // Sample tick: request new audio data near end of frame
        // Fires at cnt=255 so audio_test has 1 MCLK cycle to prepare
        // before shift_reg loads at cnt=1 (bit_slot 0)
        sample_tick <= (mclk_cnt == 8'd255);

        // --------------------------------------------------
        // SCLK: toggle every 2 MCLK → period = 4 MCLK
        //   Falls at cnt[1:0] = 01 (registered, updates this edge)
        //   Rises at cnt[1:0] = 11
        // --------------------------------------------------
        case (mclk_cnt[1:0])
            2'b01: sclk <= 1'b0;    // falling edge
            2'b11: sclk <= 1'b1;    // rising edge
            default: ;              // hold
        endcase

        // --------------------------------------------------
        // LRCLK and DATA: update on SCLK falling edge
        // --------------------------------------------------
        if (mclk_cnt[1:0] == 2'b01) begin
            // LRCLK follows channel bit — transitions align with SCLK fall
            lrclk <= channel;

            case (bit_slot)
                5'd0: begin
                    // I2S 1-bit delay slot: output zero, load shift register
                    i2s_data <= 1'b0;
                    if (!channel)
                        shift_reg <= left_sample;
                    else
                        shift_reg <= right_sample;
                end

                5'd1: begin
                    // MSB (bit 15)
                    i2s_data  <= shift_reg[15];
                    shift_reg <= {shift_reg[14:0], 1'b0};
                end

                default: begin
                    if (bit_slot <= 5'd16) begin
                        // Data bits 14 down to 0
                        i2s_data  <= shift_reg[15];
                        shift_reg <= {shift_reg[14:0], 1'b0};
                    end else begin
                        // Padding zeros (bit_slot 17-31)
                        i2s_data <= 1'b0;
                    end
                end
            endcase
        end
    end
end

endmodule
