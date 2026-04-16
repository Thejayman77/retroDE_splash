// ============================================================================
// glitchless_clkmux.sv — 4:1 glitchless clock mux using Agilex 5 primitives
// ============================================================================
//
// Derived from Intel's altera_gtr_clock_mux.v (Quartus 25.3.1), extended
// from the original 2:1 to a 4:1 mux. Uses tennm_clk_gate (Agilex 5
// hardware clock gate) and altera_std_synchronizer (Intel standard 2-stage
// synchronizer).
//
// The 2:1 cross-check pattern is Intel's; the 4:1 generalization (per-channel
// AND of all-other-channels' delayed sync outputs) is retroDE work.
//
// Original Intel file is distributed by Intel/Altera as part of Quartus
// under terms permitting reuse in user designs targeting Intel/Altera
// FPGAs; this derivative inherits those terms.
//
// SPDX-License-Identifier: MIT-0
// SPDX-FileCopyrightText: Portions Copyright (C) Intel Corporation
// SPDX-FileCopyrightText: 4:1 generalization Copyright (c) 2025-2026 retroDE contributors
//
// Pattern per channel:
//   1. Decode sel to one-hot
//   2. AND with negation of all OTHER channels' delayed sync outputs (mutual exclusion)
//   3. Synchronize through altera_std_synchronizer (depth=2) clocked by that channel
//   4. Register sync output one more cycle as delayed feedback for cross-check
//   5. Gate clock through tennm_clk_gate (negative latch, sector enable)
//   6. Output = OR of all gated clocks
//
// During transition, exactly one clock gates off before the other gates on.
// Brief dead period is safe because downstream logic is held in reset.

module glitchless_clkmux (
    input  logic       reset_n,    // async reset (active low)
    input  logic [1:0] sel,        // clock select (quasi-static, changes only during reset)
    input  logic       clk0,       // 90 MHz
    input  logic       clk1,       // 56.25 MHz
    input  logic       clk2,       // 30 MHz
    input  logic       clk3,       // 15 MHz
    output logic       clk_out     // selected clock
);

// ---- One-hot decode ----
wire sel_0 = (sel == 2'd0);
wire sel_1 = (sel == 2'd1);
wire sel_2 = (sel == 2'd2);
wire sel_3 = (sel == 2'd3);

// ---- Per-channel enable with cross-check ----
// Each channel's select is AND'd with the negation of all OTHER channels'
// delayed sync outputs, ensuring mutual exclusion during transitions.
wire en0_in = sel_0 & ~dly1 & ~dly2 & ~dly3;
wire en1_in = sel_1 & ~dly0 & ~dly2 & ~dly3;
wire en2_in = sel_2 & ~dly0 & ~dly1 & ~dly3;
wire en3_in = sel_3 & ~dly0 & ~dly1 & ~dly2;

// ---- Synchronizer outputs ----
wire sync0, sync1, sync2, sync3;

// ---- Delayed sync for cross-check feedback ----
(* preserve *) reg dly0, dly1, dly2, dly3;

always @(posedge clk0 or negedge reset_n)
    if (!reset_n) dly0 <= 1'b0;
    else          dly0 <= sync0;

always @(posedge clk1 or negedge reset_n)
    if (!reset_n) dly1 <= 1'b0;
    else          dly1 <= sync1;

always @(posedge clk2 or negedge reset_n)
    if (!reset_n) dly2 <= 1'b0;
    else          dly2 <= sync2;

always @(posedge clk3 or negedge reset_n)
    if (!reset_n) dly3 <= 1'b0;
    else          dly3 <= sync3;

// ---- Synchronizers (Intel standard, depth=2) ----
// Suppress D103: AND before synchronizer input is safe (sel is quasi-static)
altera_std_synchronizer #(.depth(2))
u_sync0 /* synthesis ALTERA_ATTRIBUTE = "SUPPRESS_DA_RULE_INTERNAL=\"D103\"" */ (
    .clk(clk0), .reset_n(reset_n), .din(en0_in), .dout(sync0)
);

altera_std_synchronizer #(.depth(2))
u_sync1 /* synthesis ALTERA_ATTRIBUTE = "SUPPRESS_DA_RULE_INTERNAL=\"D103\"" */ (
    .clk(clk1), .reset_n(reset_n), .din(en1_in), .dout(sync1)
);

altera_std_synchronizer #(.depth(2))
u_sync2 /* synthesis ALTERA_ATTRIBUTE = "SUPPRESS_DA_RULE_INTERNAL=\"D103\"" */ (
    .clk(clk2), .reset_n(reset_n), .din(en2_in), .dout(sync2)
);

altera_std_synchronizer #(.depth(2))
u_sync3 /* synthesis ALTERA_ATTRIBUTE = "SUPPRESS_DA_RULE_INTERNAL=\"D103\"" */ (
    .clk(clk3), .reset_n(reset_n), .din(en3_in), .dout(sync3)
);

// ---- Clock gates (Agilex 5 hardware primitive) ----
// Suppress C104: outclk is a generated clock
wire gated0, gated1, gated2, gated3;

tennm_clk_gate #(
    .ena_register_mode("negative latch"),
    .enable_type("sector")
) u_gate0 (
    .enable(sync0), .inclk(clk0), .outclk(gated0)
);

tennm_clk_gate #(
    .ena_register_mode("negative latch"),
    .enable_type("sector")
) u_gate1 (
    .enable(sync1), .inclk(clk1), .outclk(gated1)
);

tennm_clk_gate #(
    .ena_register_mode("negative latch"),
    .enable_type("sector")
) u_gate2 (
    .enable(sync2), .inclk(clk2), .outclk(gated2)
);

tennm_clk_gate #(
    .ena_register_mode("negative latch"),
    .enable_type("sector")
) u_gate3 (
    .enable(sync3), .inclk(clk3), .outclk(gated3)
);

// ---- Output: OR of gated clocks ----
// Suppress C104: this is a generated clock output
assign clk_out /* synthesis ALTERA_ATTRIBUTE = "SUPPRESS_DA_RULE_INTERNAL=\"C104\"" */
    = gated0 | gated1 | gated2 | gated3;

endmodule
