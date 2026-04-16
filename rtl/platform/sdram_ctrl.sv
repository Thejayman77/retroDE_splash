// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
// ============================================================================
// SDRAM Controller — Multi-port for DE25-Nano SDRAM (single chip, 64MB)
// ============================================================================
// Targets: IS42VM16320G-6BLI (ISSI Mobile SDR SDRAM, 512Mbit, 1.8V, 166MHz max CL=3)
// Board has 2 chips (128MB total), but this controller uses chip 1 only (64MB).
// Init/LMR commands target both chips (CS_n=2'b00) so both are in known state,
// but all normal reads/writes use CS_n=2'b01 (chip 1 selected, chip 0 deselected).
// 64MB is sufficient for NES (needs ~1MB).
//
// Features:
//   - 3 request ports with PPU-first priority (p1 > p0 > p2)
//   - CAS latency 2, BL=1 default, row-open (lazy close) policy
//   - Auto-refresh every ~7.5µs
//   - Full init sequence (200µs + precharge + 8× refresh + LMR)
//   - Ports 0/1: 32-bit return (16-bit word in lower half for BL=1)
//   - Port 2: 8-bit byte return (for DMA/HPS verify, byte-selected from burst)
//
// Port address format (26-bit byte address, single chip = 64MB):
//   [25:24] = bank[1:0]
//   [23:11] = row[12:0]   (8192 rows per bank)
//   [10:1]  = col[9:0]    (1024 columns per row)
//   [0]     = byte_sel     (low/high byte of 16-bit word)
//
// NES memory layout:
//   Bank 0: PRG ROM + Work RAM (CPU)
//   Bank 1: CHR ROM + CIRAM (PPU)
//
// Row-open (lazy close) policy:
//   BL=1 (default): single 16-bit word per access, no burst alignment needed.
//     Row hit read:   IDLE → READ → CL → ack = 5 cycles
//     Row miss read:  IDLE → PRE → tRP → ACT → tRCD → READ → CL = 9 cycles
//     No row read:    IDLE → ACT → tRCD → READ → CL = 7 cycles
//     Row hit write:  IDLE → preload → WRITE → tWR → ack = 5 cycles
//   BL=2 (optional): 2 consecutive 16-bit words returned as 32-bit dword.
//     Add 1 cycle to each read path for beat 1 capture.
// ============================================================================

module sdram_ctrl #(
    parameter CAS_LATENCY    = 2,
    parameter INIT_CYCLES    = 17180,     // 200µs at 85.909MHz
    parameter REFRESH_CYCLES = 645,       // 7.5µs at 85.909MHz (< 7.8µs spec)
    parameter BURST_LEN      = 1          // 1 or 2 (compile-time A/B switch)
)(
    input  logic        clk,              // 85.909 MHz (4× NTSC master)
    input  logic        reset_n,
    output logic        init_done,

    // BIST results (valid after init_done)
    output logic        bist_pass,        // SDRAM write-read verify passed
    output logic        bist_done,        // BIST sequence completed
    output logic [15:0] bist_readback,    // Raw 16-bit word read back from SDRAM
    output logic [3:0]  bist_fail_idx,    // First failing test (0=all passed, 1-12=test+1)

    // Port 0: CPU reads/writes (highest priority)
    // Returns full 16-bit SDRAM word on reads (bridge does byte selection + word cache)
    input  logic [25:0] p0_addr,
    input  logic        p0_req,
    input  logic        p0_wr,
    input  logic [7:0]  p0_wdata,
    output logic [31:0] p0_rdata,
    output logic        p0_ack,

    // Port 1: PPU reads/writes
    // Returns full 16-bit SDRAM word on reads (bridge does byte selection + word cache)
    input  logic [25:0] p1_addr,
    input  logic        p1_req,
    input  logic        p1_wr,
    input  logic [7:0]  p1_wdata,
    output logic [31:0] p1_rdata,
    output logic        p1_ack,

    // Port 2: DMA writes + verify read (lowest priority)
    // Returns byte-selected 8-bit value on reads (no word cache needed for DMA)
    input  logic [25:0] p2_addr,
    input  logic        p2_req,
    input  logic        p2_wr,
    input  logic [7:0]  p2_wdata,
    output logic [7:0]  p2_rdata,
    output logic        p2_ack,

    // Instrumentation outputs (active-high, directly usable by bridge)
    output logic        refresh_active,   // high during refresh cycle (pre+cmd+wait)
    output logic        p0_row_hit_pulse, // 1-cycle pulse: p0 read serviced via row hit
    output logic        p0_row_miss_pulse,// 1-cycle pulse: p0 read serviced via row miss or no-row
    output logic        p1_row_hit_pulse, // 1-cycle pulse: p1 read serviced via row hit
    output logic        p1_row_miss_pulse,// 1-cycle pulse: p1 read serviced via row miss or no-row

    // SDRAM physical interface
    output logic [12:0] SDRAM_A,
    output logic [1:0]  SDRAM_BA,
    output logic        SDRAM_CKE,
    output logic [1:0]  SDRAM_CS_n,
    output logic        SDRAM_RAS_n,
    output logic        SDRAM_CAS_n,
    output logic        SDRAM_WE_n,
    inout  wire  [15:0] SDRAM_DQ,
    output logic        SDRAM_LDQM,
    output logic        SDRAM_UDQM
);

// ---------------------------------------------------------------
// SDRAM commands {RAS_n, CAS_n, WE_n}
// ---------------------------------------------------------------
localparam [2:0] CMD_NOP       = 3'b111;
localparam [2:0] CMD_ACTIVATE  = 3'b011;
localparam [2:0] CMD_READ      = 3'b101;
localparam [2:0] CMD_WRITE     = 3'b100;
localparam [2:0] CMD_PRECHARGE = 3'b010;
localparam [2:0] CMD_REFRESH   = 3'b001;
localparam [2:0] CMD_LMR       = 3'b000;

// ---------------------------------------------------------------
// Mode Register: BL=1 or BL=2, sequential, CL=2or3, standard, programmed
// ---------------------------------------------------------------
localparam [2:0] BL_BITS = (BURST_LEN == 2) ? 3'b001 : 3'b000;
localparam [12:0] MODE_REG = {3'b000, 1'b0, 2'b00,
    (CAS_LATENCY == 2 ? 3'b010 : 3'b011), 1'b0, BL_BITS};

// ---------------------------------------------------------------
// Timing (cycles at 85.909 MHz, 11.64ns period)
// ---------------------------------------------------------------
localparam T_RCD = 2;    // row-to-column delay (23.3ns >= 15ns spec)
localparam T_RP  = 2;    // precharge time (23.3ns >= 15ns spec)
localparam T_RFC = 7;    // refresh cycle (81.5ns >= 63ns spec)
localparam T_MRD = 2;    // mode register delay (23.3ns >= 14ns spec)
localparam T_WR  = 2;    // write recovery (23.3ns >= 14ns spec)

// ---------------------------------------------------------------
// State machine
// ---------------------------------------------------------------
typedef enum logic [3:0] {
    S_RESET,
    S_INIT_WAIT,
    S_INIT_PRE,
    S_INIT_REF,
    S_INIT_LMR,
    S_BIST,           // Built-in self-test (write+read verify after init)
    S_IDLE,
    S_ACTIVATE,
    S_RCD_WAIT,
    S_READ,
    S_READ_WAIT,
    S_WRITE,
    S_WRITE_WAIT,
    S_READ_BEAT2,      // capture beat 1 of BL=2 read burst
    S_PRECHARGE_WAIT,  // wait tRP after explicit precharge on row miss
    S_REFRESH
} state_t;           // 16 states, fits in 4 bits exactly

state_t state;

// ---------------------------------------------------------------
// Internal registers
// ---------------------------------------------------------------
reg [15:0] init_counter;
reg [3:0]  wait_counter;
reg [3:0]  refresh_count;
reg [9:0]  refresh_timer;
reg        refresh_needed;

reg [25:0] active_addr;
reg        active_wr;
reg [7:0]  active_wdata;
reg [1:0]  active_port;

// ---------------------------------------------------------------
// Address decomposition (26-bit byte address)
// ---------------------------------------------------------------
wire        byte_sel = active_addr[0];
wire [9:0]  col      = active_addr[10:1];
wire [12:0] row      = active_addr[23:11];
wire [1:0]  bank     = active_addr[25:24];
wire [9:0]  col_aligned = {col[9:1], 1'b0};  // even column for BL=2 reads

// Row-open tracking: 4 banks × (13-bit row + valid bit)
reg        row_open [0:3];
reg [12:0] row_addr [0:3];

// Combinational row-hit detection (from latched active_addr)
// Uses always_comb to avoid Agilex 5 nested ternary synthesis bug
reg row_is_hit, row_is_miss, row_is_empty;

always_comb begin
    if (row_open[bank]) begin
        if (row_addr[bank] == row) begin
            row_is_hit   = 1'b1;
            row_is_miss  = 1'b0;
            row_is_empty = 1'b0;
        end else begin
            row_is_hit   = 1'b0;
            row_is_miss  = 1'b1;
            row_is_empty = 1'b0;
        end
    end else begin
        row_is_hit   = 1'b0;
        row_is_miss  = 1'b0;
        row_is_empty = 1'b1;
    end
end

// BIST control registers
reg [3:0]  bist_step;           // sub-state within each BIST operation (0-10)
reg [3:0]  bist_test_idx;       // current test entry (0-11)
reg        bist_is_read;        // 0=write operation, 1=read operation

reg [15:0] rdata_lo;           // holds beat 0 data during BL=2 read

// ---------------------------------------------------------------
// Instrumentation: refresh_active, p0 row-hit/miss pulses
// ---------------------------------------------------------------
// refresh_active: registered flag, set when refresh precharge starts,
// cleared when S_IDLE wait_counter reaches 0 (tRFC done).
// Covers: precharge-all → S_REFRESH cmd → S_IDLE tRFC cooldown.
reg refresh_active_r;
assign refresh_active = refresh_active_r;

// p0 row hit/miss: registered 1-cycle pulses, set in S_ACTIVATE for p0 reads
reg p0_row_hit_r, p0_row_miss_r;
assign p0_row_hit_pulse  = p0_row_hit_r;
assign p0_row_miss_pulse = p0_row_miss_r;
reg p1_row_hit_r, p1_row_miss_r;
assign p1_row_hit_pulse  = p1_row_hit_r;
assign p1_row_miss_pulse = p1_row_miss_r;

// ---------------------------------------------------------------
// DQ tristate
// ---------------------------------------------------------------
reg [15:0] dq_out;
reg        dq_oe;

assign SDRAM_DQ = dq_oe ? dq_out : 16'hZZZZ;

// ---------------------------------------------------------------
// Refresh timer (separate always block, only SETS refresh_needed)
// ---------------------------------------------------------------
// refresh_defer_count: counts elapsed clock cycles while refresh_needed is high
// but not yet issued (true wall-clock bound, not per-idle-opportunity).
// Hard cap at REFRESH_DEFER_MAX forces refresh through regardless of pending
// requests, preventing SDRAM spec violation under sustained traffic.
localparam REFRESH_DEFER_MAX = 6'd50;  // 50 clk = ~0.58µs at 85.909 MHz
reg [5:0] refresh_defer_count;
wire      refresh_defer_force = refresh_needed && (refresh_defer_count >= REFRESH_DEFER_MAX);

always_ff @(posedge clk or negedge reset_n) begin
    if (!reset_n) begin
        refresh_timer       <= '0;
        refresh_needed      <= 1'b0;
        refresh_defer_count <= 6'd0;
    end else if (init_done) begin
        if (refresh_timer >= REFRESH_CYCLES) begin
            refresh_timer  <= '0;
            refresh_needed <= 1'b1;
        end else begin
            refresh_timer <= refresh_timer + 1'b1;
        end
        // Count every clock cycle while refresh is deferred (wall-clock bound)
        if (refresh_needed && refresh_defer_count != 6'd63)
            refresh_defer_count <= refresh_defer_count + 6'd1;
        // Clear when REFRESH command is issued (S_REFRESH, wait done)
        if (state == S_REFRESH && wait_counter == 4'd0) begin
            refresh_needed      <= 1'b0;
            refresh_defer_count <= 6'd0;
        end
    end
end

// ---------------------------------------------------------------
// BIST test table — 12 entries
// ---------------------------------------------------------------
// Tests 0-7: Cross-location (write ALL, then read ALL back).
//   Detects bank/row/col address decode bugs. If all banks map to
//   the same physical bank, the last write overwrites earlier ones
//   and the readback of tests 0-2 fails.
// Tests 8-11: Stuck-bit patterns at one address (write-read each).
//   Detects stuck-at-0, stuck-at-1, and adjacent-bit crosstalk.
reg [1:0]  bist_tgt_bank;
reg [12:0] bist_tgt_row;
reg [9:0]  bist_tgt_col;
reg [15:0] bist_tgt_pattern;

always_comb begin
    case (bist_test_idx)
        //                  bank    row             col             pattern
        4'd0:  begin bist_tgt_bank = 2'd0; bist_tgt_row = 13'd0;    bist_tgt_col = 10'd0;    bist_tgt_pattern = 16'h0A0A; end
        4'd1:  begin bist_tgt_bank = 2'd1; bist_tgt_row = 13'd0;    bist_tgt_col = 10'd0;    bist_tgt_pattern = 16'h1B1B; end
        4'd2:  begin bist_tgt_bank = 2'd2; bist_tgt_row = 13'd0;    bist_tgt_col = 10'd0;    bist_tgt_pattern = 16'h2C2C; end
        4'd3:  begin bist_tgt_bank = 2'd3; bist_tgt_row = 13'd0;    bist_tgt_col = 10'd0;    bist_tgt_pattern = 16'h3D3D; end
        4'd4:  begin bist_tgt_bank = 2'd0; bist_tgt_row = 13'd4095; bist_tgt_col = 10'd0;    bist_tgt_pattern = 16'h4E4E; end
        4'd5:  begin bist_tgt_bank = 2'd0; bist_tgt_row = 13'd8191; bist_tgt_col = 10'd0;    bist_tgt_pattern = 16'h5F5F; end
        4'd6:  begin bist_tgt_bank = 2'd0; bist_tgt_row = 13'd0;    bist_tgt_col = 10'd512;  bist_tgt_pattern = 16'h6060; end
        4'd7:  begin bist_tgt_bank = 2'd0; bist_tgt_row = 13'd0;    bist_tgt_col = 10'd1023; bist_tgt_pattern = 16'h7171; end
        4'd8:  begin bist_tgt_bank = 2'd0; bist_tgt_row = 13'd0;    bist_tgt_col = 10'd0;    bist_tgt_pattern = 16'h0000; end
        4'd9:  begin bist_tgt_bank = 2'd0; bist_tgt_row = 13'd0;    bist_tgt_col = 10'd0;    bist_tgt_pattern = 16'hFFFF; end
        4'd10: begin bist_tgt_bank = 2'd0; bist_tgt_row = 13'd0;    bist_tgt_col = 10'd0;    bist_tgt_pattern = 16'h5555; end
        4'd11: begin bist_tgt_bank = 2'd0; bist_tgt_row = 13'd0;    bist_tgt_col = 10'd0;    bist_tgt_pattern = 16'hAAAA; end
        default: begin bist_tgt_bank = 2'd0; bist_tgt_row = 13'd0; bist_tgt_col = 10'd0; bist_tgt_pattern = 16'h0000; end
    endcase
end

// ---------------------------------------------------------------
// Port arbitration (PPU-first: p1 > p0 > p2)
// ---------------------------------------------------------------
reg [1:0] arb_port;
reg       arb_valid;

always_comb begin
    if (p1_req)      begin arb_port = 2'd1; arb_valid = 1'b1; end
    else if (p0_req) begin arb_port = 2'd0; arb_valid = 1'b1; end
    else if (p2_req) begin arb_port = 2'd2; arb_valid = 1'b1; end
    else             begin arb_port = 2'd0; arb_valid = 1'b0; end
end

// ---------------------------------------------------------------
// Main state machine
// ---------------------------------------------------------------
always_ff @(posedge clk or negedge reset_n) begin
    if (!reset_n) begin
        state         <= S_RESET;
        init_done     <= 1'b0;
        init_counter  <= '0;
        wait_counter  <= '0;
        refresh_count <= '0;
        SDRAM_A       <= '0;
        SDRAM_BA      <= '0;
        SDRAM_CKE     <= 1'b0;
        SDRAM_CS_n    <= 2'b11;
        SDRAM_RAS_n   <= 1'b1;
        SDRAM_CAS_n   <= 1'b1;
        SDRAM_WE_n    <= 1'b1;
        SDRAM_LDQM    <= 1'b1;
        SDRAM_UDQM    <= 1'b1;
        dq_oe         <= 1'b0;
        dq_out        <= '0;
        active_addr   <= '0;
        active_wr     <= 1'b0;
        active_wdata  <= '0;
        active_port   <= '0;
        row_open[0] <= 1'b0; row_open[1] <= 1'b0;
        row_open[2] <= 1'b0; row_open[3] <= 1'b0;
        row_addr[0] <= 13'd0; row_addr[1] <= 13'd0;
        row_addr[2] <= 13'd0; row_addr[3] <= 13'd0;
        bist_step     <= '0;
        bist_test_idx <= '0;
        bist_is_read  <= 1'b0;
        bist_pass     <= 1'b0;
        bist_done     <= 1'b0;
        bist_readback <= '0;
        bist_fail_idx <= '0;
        p0_ack        <= 1'b0;
        p1_ack        <= 1'b0;
        p2_ack        <= 1'b0;
        p0_rdata      <= '0;
        p1_rdata      <= '0;
        p2_rdata      <= '0;
        rdata_lo      <= '0;
        p0_row_hit_r      <= 1'b0;
        p0_row_miss_r     <= 1'b0;
        p1_row_hit_r      <= 1'b0;
        p1_row_miss_r     <= 1'b0;
        refresh_active_r  <= 1'b0;
    end else begin
        // Defaults each cycle: NOP, chip 1 only, acks clear
        // CS_n = 2'b01: chip 1 selected (CS_n[1]=0), chip 0 deselected (CS_n[0]=1)
        // Matches Terasic SDRAM_Test_RTL default (golden_top.v line 228).
        // Both chips share the same DQ bus — selecting both causes bus contention on reads.
        // Init commands (precharge/refresh/LMR) explicitly use 2'b00 to init both chips.
        {SDRAM_RAS_n, SDRAM_CAS_n, SDRAM_WE_n} <= CMD_NOP;
        SDRAM_CS_n <= 2'b01;
        dq_oe      <= 1'b0;
        p0_ack     <= 1'b0;
        p1_ack     <= 1'b0;
        p2_ack     <= 1'b0;
        p0_row_hit_r  <= 1'b0;
        p0_row_miss_r <= 1'b0;
        p1_row_hit_r  <= 1'b0;
        p1_row_miss_r <= 1'b0;

        case (state)
            // ===== Initialization =====

            S_RESET: begin
                SDRAM_CKE  <= 1'b1;
                SDRAM_CS_n <= 2'b11;   // deselect during power-up
                init_counter <= '0;
                state <= S_INIT_WAIT;
            end

            S_INIT_WAIT: begin
                SDRAM_CS_n <= 2'b11;
                init_counter <= init_counter + 1'b1;
                if (init_counter >= INIT_CYCLES) begin
                    // Precharge all banks
                    {SDRAM_RAS_n, SDRAM_CAS_n, SDRAM_WE_n} <= CMD_PRECHARGE;
                    SDRAM_CS_n  <= 2'b00;
                    SDRAM_A     <= '0;
                    SDRAM_A[10] <= 1'b1;    // all banks
                    wait_counter <= T_RP - 1;
                    state <= S_INIT_PRE;
                end
            end

            S_INIT_PRE: begin
                if (wait_counter != 0) begin
                    wait_counter <= wait_counter - 1'b1;
                end else begin
                    // First refresh
                    {SDRAM_RAS_n, SDRAM_CAS_n, SDRAM_WE_n} <= CMD_REFRESH;
                    SDRAM_CS_n    <= 2'b00;
                    refresh_count <= 3'd1;
                    wait_counter  <= T_RFC - 1;
                    state <= S_INIT_REF;
                end
            end

            S_INIT_REF: begin
                if (wait_counter != 0) begin
                    wait_counter <= wait_counter - 1'b1;
                end else if (refresh_count < 8) begin
                    // Next refresh
                    {SDRAM_RAS_n, SDRAM_CAS_n, SDRAM_WE_n} <= CMD_REFRESH;
                    SDRAM_CS_n    <= 2'b00;
                    refresh_count <= refresh_count + 1'b1;
                    wait_counter  <= T_RFC - 1;
                end else begin
                    // Load mode register
                    {SDRAM_RAS_n, SDRAM_CAS_n, SDRAM_WE_n} <= CMD_LMR;
                    SDRAM_CS_n <= 2'b00;
                    SDRAM_A    <= MODE_REG;
                    SDRAM_BA   <= 2'b00;
                    wait_counter <= T_MRD - 1;
                    state <= S_INIT_LMR;
                end
            end

            S_INIT_LMR: begin
                if (wait_counter != 0) begin
                    wait_counter <= wait_counter - 1'b1;
                end else begin
                    // Don't assert init_done yet — run BIST first
                    SDRAM_LDQM <= 1'b0;
                    SDRAM_UDQM <= 1'b0;
                    bist_step     <= 4'd0;
                    bist_test_idx <= 4'd0;
                    bist_is_read  <= 1'b0;
                    state <= S_BIST;
                end
            end

            // ===== Extended Built-in Self-Test (runs once after init) =====
            // 12-test comprehensive SDRAM verification:
            //   Tests 0-7: Write unique patterns to 8 locations (4 banks × row/col
            //              variations), then read ALL back — catches bank/row/col
            //              address decode bugs and cross-location retention failures.
            //   Tests 8-11: Stuck-bit patterns (0x0000, 0xFFFF, 0x5555, 0xAAAA)
            //              at one address, write-then-read each — catches stuck-at
            //              and adjacent-bit crosstalk faults.
            //
            // Sub-steps per operation:
            //   0: Precharge all banks
            //   1: Wait T_RP
            //   2: Activate target bank/row
            //   3: Wait T_RCD → write path (4) or read path (7)
            //   4: Pre-load DQ data (write only)
            //   5: CMD_WRITE (write only)
            //   6: Wait T_WR → advance (write only)
            //   7: CMD_READ (read only)
            //   8: Wait CAS latency (read only)
            //   9: Compare readback (read only)
            //  10: Advance to next test/phase
            //
            // BIST uses explicit precharge per step (A[10]=0 on read/write).
            // Normal ops also use A[10]=0 (row-open policy).
            // BL=2: BIST writes mask beat 1 (step 6), reads ignore beat 1.
            //
            // Total: ~24 operations × ~8 cycles = ~192 cycles = 1.9µs. Negligible.

            S_BIST: begin
                case (bist_step)
                    4'd0: begin
                        // Precharge all banks (chip 1 only — default CS_n)
                        {SDRAM_RAS_n, SDRAM_CAS_n, SDRAM_WE_n} <= CMD_PRECHARGE;
                        SDRAM_A     <= '0;
                        SDRAM_A[10] <= 1'b1;    // all banks
                        wait_counter <= T_RP - 1;
                        bist_step <= 4'd1;
                    end
                    4'd1: begin
                        // Wait T_RP
                        if (wait_counter != 0)
                            wait_counter <= wait_counter - 1'b1;
                        else
                            bist_step <= 4'd2;
                    end
                    4'd2: begin
                        // Activate target bank/row
                        {SDRAM_RAS_n, SDRAM_CAS_n, SDRAM_WE_n} <= CMD_ACTIVATE;
                        SDRAM_A  <= bist_tgt_row;
                        SDRAM_BA <= bist_tgt_bank;
                        wait_counter <= T_RCD - 1;
                        bist_step <= 4'd3;
                    end
                    4'd3: begin
                        // Wait T_RCD, then branch to write or read path
                        if (wait_counter != 0)
                            wait_counter <= wait_counter - 1'b1;
                        else
                            bist_step <= bist_is_read ? 4'd7 : 4'd4;
                    end

                    // --- Write path ---
                    4'd4: begin
                        // Pre-load write data (1 cycle before CMD_WRITE)
                        dq_oe  <= 1'b1;
                        dq_out <= bist_tgt_pattern;
                        bist_step <= 4'd5;
                    end
                    4'd5: begin
                        // CMD_WRITE to target column
                        {SDRAM_RAS_n, SDRAM_CAS_n, SDRAM_WE_n} <= CMD_WRITE;
                        SDRAM_A     <= {3'b000, bist_tgt_col};
                        SDRAM_A[10] <= 1'b0;        // no auto-precharge (BIST manages its own)
                        SDRAM_BA    <= bist_tgt_bank;
                        SDRAM_LDQM  <= 1'b0;        // unmask both bytes
                        SDRAM_UDQM  <= 1'b0;
                        dq_oe  <= 1'b1;
                        dq_out <= bist_tgt_pattern;
                        wait_counter <= (BURST_LEN == 2) ? T_WR : (T_WR - 1);
                        bist_step <= 4'd6;
                    end
                    4'd6: begin
                        // BL=2: mask beat 1; BL=1: just T_WR wait
                        if (BURST_LEN == 2) begin
                            SDRAM_LDQM <= 1'b1;
                            SDRAM_UDQM <= 1'b1;
                        end
                        if (wait_counter != 0)
                            wait_counter <= wait_counter - 1'b1;
                        else
                            bist_step <= 4'd10;     // → ADVANCE
                    end

                    // --- Read path ---
                    4'd7: begin
                        // CMD_READ from target column
                        {SDRAM_RAS_n, SDRAM_CAS_n, SDRAM_WE_n} <= CMD_READ;
                        SDRAM_A     <= {3'b000, bist_tgt_col};
                        SDRAM_A[10] <= 1'b0;        // no auto-precharge (BIST manages its own)
                        SDRAM_BA    <= bist_tgt_bank;
                        SDRAM_LDQM  <= 1'b0;
                        SDRAM_UDQM  <= 1'b0;
                        wait_counter <= CAS_LATENCY;  // same timing as normal reads
                        bist_step <= 4'd8;
                    end
                    4'd8: begin
                        // Wait CAS latency — capture beat 0 when counter reaches 0
                        // (aligned with S_READ_WAIT capture timing)
                        if (wait_counter != 0)
                            wait_counter <= wait_counter - 1'b1;
                        else begin
                            bist_readback <= SDRAM_DQ;  // capture beat 0
                            bist_step <= 4'd9;
                        end
                    end
                    4'd9: begin
                        // Compare captured readback (registered in step 8) with expected
                        if (bist_readback != bist_tgt_pattern) begin
                            // First failure recorded; subsequent failures don't overwrite
                            if (bist_fail_idx == 4'd0)
                                bist_fail_idx <= bist_test_idx + 4'd1;  // 1-based
                        end
                        bist_step <= 4'd10;
                    end

                    // --- Advance to next test ---
                    4'd10: begin
                        bist_step <= 4'd0;  // restart sub-FSM for next operation
                        if (bist_test_idx <= 4'd7) begin
                            // Group A (tests 0-7): write all, then read all
                            if (!bist_is_read) begin
                                // Write phase
                                if (bist_test_idx == 4'd7) begin
                                    // All 8 writes done → switch to read phase
                                    bist_test_idx <= 4'd0;
                                    bist_is_read  <= 1'b1;
                                end else begin
                                    bist_test_idx <= bist_test_idx + 4'd1;
                                end
                            end else begin
                                // Read phase
                                if (bist_test_idx == 4'd7) begin
                                    // All 8 reads done → switch to group B
                                    bist_test_idx <= 4'd8;
                                    bist_is_read  <= 1'b0;
                                end else begin
                                    bist_test_idx <= bist_test_idx + 4'd1;
                                end
                            end
                        end else begin
                            // Group B (tests 8-11): write then read each
                            if (!bist_is_read) begin
                                // Just wrote → read same test
                                bist_is_read <= 1'b1;
                            end else begin
                                // Just read → advance or finish
                                if (bist_test_idx == 4'd11) begin
                                    // ALL TESTS COMPLETE
                                    bist_done <= 1'b1;
                                    bist_pass <= (bist_fail_idx == 4'd0);
                                    init_done <= 1'b1;
                                    state <= S_IDLE;
                                end else begin
                                    bist_test_idx <= bist_test_idx + 4'd1;
                                    bist_is_read  <= 1'b0;
                                end
                            end
                        end
                    end

                    default: begin
                        init_done <= 1'b1;
                        state <= S_IDLE;
                    end
                endcase
            end

            // ===== Normal operation =====

            S_IDLE: begin
                if (wait_counter != 0) begin
                    wait_counter <= wait_counter - 1'b1;
                    if (wait_counter == 4'd1 && refresh_active_r)
                        refresh_active_r <= 1'b0;  // tRFC done
                end else if (refresh_needed && ((!p0_req && !p1_req) || refresh_defer_force)) begin
                    // Defer refresh while NES ports have pending requests,
                    // but force through after REFRESH_DEFER_MAX cycles (~0.6µs).
                    // Precharge all banks before refresh — required with row-open
                    // policy since rows may be left open. Invalidate tracking.
                    {SDRAM_RAS_n, SDRAM_CAS_n, SDRAM_WE_n} <= CMD_PRECHARGE;
                    SDRAM_A     <= '0;
                    SDRAM_A[10] <= 1'b1;
                    row_open[0] <= 1'b0; row_open[1] <= 1'b0;
                    row_open[2] <= 1'b0; row_open[3] <= 1'b0;
                    wait_counter <= T_RP - 1;
                    refresh_active_r <= 1'b1;   // stays high through tRFC
                    state <= S_REFRESH;
                end else if (arb_valid) begin
                    active_port <= arb_port;
                    case (arb_port)
                        2'd0: begin
                            active_addr  <= p0_addr;
                            active_wr    <= p0_wr;
                            active_wdata <= p0_wdata;
                        end
                        2'd1: begin
                            active_addr  <= p1_addr;
                            active_wr    <= p1_wr;
                            active_wdata <= p1_wdata;
                        end
                        2'd2: begin
                            active_addr  <= p2_addr;
                            active_wr    <= p2_wr;
                            active_wdata <= p2_wdata;
                        end
                        default: ;
                    endcase
                    state <= S_ACTIVATE;
                end
            end

            S_ACTIVATE: begin
                if (row_is_hit) begin
                    // === ROW HIT: skip ACTIVATE, issue READ/WRITE directly ===
                    if (active_wr) begin
                        // Row-hit WRITE: pre-load DQ, go to S_WRITE
                        dq_oe  <= 1'b1;
                        dq_out <= byte_sel ? {active_wdata, 8'h00}
                                           : {8'h00, active_wdata};
                        state <= S_WRITE;
                    end else begin
                        // Row-hit READ: issue CMD_READ immediately
                        {SDRAM_RAS_n, SDRAM_CAS_n, SDRAM_WE_n} <= CMD_READ;
                        SDRAM_A     <= (BURST_LEN == 2) ? {3'b000, col_aligned}
                                                        : {3'b000, col};
                        SDRAM_A[10] <= 1'b0;          // no auto-precharge
                        SDRAM_BA    <= bank;
                        SDRAM_LDQM  <= 1'b0;
                        SDRAM_UDQM  <= 1'b0;
                        wait_counter <= CAS_LATENCY;
                        if (active_port == 2'd0) p0_row_hit_r <= 1'b1;
                        if (active_port == 2'd1) p1_row_hit_r <= 1'b1;
                        state <= S_READ_WAIT;
                    end

                end else if (row_is_miss) begin
                    // === ROW MISS: precharge this bank, then activate new row ===
                    {SDRAM_RAS_n, SDRAM_CAS_n, SDRAM_WE_n} <= CMD_PRECHARGE;
                    SDRAM_A     <= 13'd0;
                    SDRAM_A[10] <= 1'b0;    // single-bank precharge
                    SDRAM_BA    <= bank;
                    row_open[bank] <= 1'b0;
                    wait_counter <= T_RP - 1;
                    if (active_port == 2'd0 && !active_wr) p0_row_miss_r <= 1'b1;
                    if (active_port == 2'd1 && !active_wr) p1_row_miss_r <= 1'b1;
                    state <= S_PRECHARGE_WAIT;

                end else begin
                    // === NO ROW OPEN: activate (same as old behavior) ===
                    {SDRAM_RAS_n, SDRAM_CAS_n, SDRAM_WE_n} <= CMD_ACTIVATE;
                    SDRAM_A  <= row;
                    SDRAM_BA <= bank;
                    row_open[bank] <= 1'b1;
                    row_addr[bank] <= row;
                    wait_counter <= T_RCD - 1;
                    if (active_port == 2'd0 && !active_wr) p0_row_miss_r <= 1'b1;
                    if (active_port == 2'd1 && !active_wr) p1_row_miss_r <= 1'b1;
                    state <= S_RCD_WAIT;
                end
            end

            S_RCD_WAIT: begin
                // Wait tRCD after activate, then issue read or write
                if (wait_counter != 0) begin
                    wait_counter <= wait_counter - 1'b1;
                end else begin
                    // Pre-load write data one cycle before CMD_WRITE for setup margin.
                    // Data on DQ pins for ~10ns before DRAM_CLK latches CMD_WRITE.
                    if (active_wr) begin
                        dq_oe  <= 1'b1;
                        dq_out <= byte_sel ? {active_wdata, 8'h00}
                                           : {8'h00, active_wdata};
                    end
                    state <= active_wr ? S_WRITE : S_READ;
                end
            end

            S_READ: begin
                {SDRAM_RAS_n, SDRAM_CAS_n, SDRAM_WE_n} <= CMD_READ;
                SDRAM_A     <= (BURST_LEN == 2) ? {3'b000, col_aligned}
                                                : {3'b000, col};
                SDRAM_A[10] <= 1'b0;        // no auto-precharge: row stays open
                SDRAM_BA    <= bank;
                SDRAM_LDQM  <= 1'b0;        // unmask both bytes
                SDRAM_UDQM  <= 1'b0;
                // CAS latency wait for BL=1 reads:
                //   T=0: S_READ posedge. cmd=CMD_READ loaded.
                //   DRAM_CLK (+2.5ns phase) latches READ at T+2.5ns.
                //   CL=2: data valid at T+31.18ns, Hi-Z at T+37.42ns.
                //   wc=2 (CL): sample at T+34.92ns — within valid window. ✓
                wait_counter <= CAS_LATENCY;
                state <= S_READ_WAIT;
            end

            S_READ_WAIT: begin
                if (wait_counter != 0) begin
                    wait_counter <= wait_counter - 1'b1;
                end else if (BURST_LEN == 2) begin
                    // BL=2 beat 0 data valid on DQ — capture and wait for beat 1
                    rdata_lo <= SDRAM_DQ;
                    state <= S_READ_BEAT2;
                end else begin
                    // BL=1: data valid now — ack immediately
                    case (active_port)
                        2'd0: begin
                            p0_rdata <= {16'd0, SDRAM_DQ};
                            p0_ack   <= 1'b1;
                        end
                        2'd1: begin
                            p1_rdata <= {16'd0, SDRAM_DQ};
                            p1_ack   <= 1'b1;
                        end
                        2'd2: begin
                            if (active_addr[0])
                                p2_rdata <= SDRAM_DQ[15:8];
                            else
                                p2_rdata <= SDRAM_DQ[7:0];
                            p2_ack <= 1'b1;
                        end
                        default: ;
                    endcase
                    wait_counter <= 4'd1;
                    state <= S_IDLE;
                end
            end

            S_READ_BEAT2: begin
                // BL=2 beat 1 data valid on DQ — combine with beat 0 and ack
                // Result: {beat1_word, beat0_word} = {upper 16, lower 16}
                case (active_port)
                    2'd0: begin
                        p0_rdata <= {SDRAM_DQ, rdata_lo};
                        p0_ack   <= 1'b1;
                    end
                    2'd1: begin
                        p1_rdata <= {SDRAM_DQ, rdata_lo};
                        p1_ack   <= 1'b1;
                    end
                    2'd2: begin
                        // DMA: select byte from 32-bit burst
                        // active_addr[1] = which word (beat), [0] = which byte
                        if (active_addr[1]) begin
                            if (active_addr[0])
                                p2_rdata <= SDRAM_DQ[15:8];
                            else
                                p2_rdata <= SDRAM_DQ[7:0];
                        end else begin
                            if (active_addr[0])
                                p2_rdata <= rdata_lo[15:8];
                            else
                                p2_rdata <= rdata_lo[7:0];
                        end
                        p2_ack <= 1'b1;
                    end
                    default: ;
                endcase
                // 1-cycle cooldown: gives bridge time to deassert req
                // before controller re-samples arbiter in S_IDLE.
                wait_counter <= 4'd1;
                state <= S_IDLE;
            end

            S_WRITE: begin
                // dq_out and dq_oe were pre-loaded in S_RCD_WAIT (row miss/empty)
                // or S_ACTIVATE (row hit). Re-assert to hold through CMD_WRITE.
                {SDRAM_RAS_n, SDRAM_CAS_n, SDRAM_WE_n} <= CMD_WRITE;
                SDRAM_A     <= {3'b000, col};
                SDRAM_A[10] <= 1'b0;        // no auto-precharge: row stays open
                SDRAM_BA    <= bank;
                SDRAM_LDQM  <= byte_sel;     // mask low byte if writing high
                SDRAM_UDQM  <= ~byte_sel;    // mask high byte if writing low
                dq_oe  <= 1'b1;
                dq_out <= byte_sel ? {active_wdata, 8'h00} : {8'h00, active_wdata};
                wait_counter <= (BURST_LEN == 2) ? T_WR : (T_WR - 1);
                state <= S_WRITE_WAIT;
            end

            S_WRITE_WAIT: begin
                // BL=2: mask both bytes every cycle (covers beat 1 + harmless after)
                if (BURST_LEN == 2) begin
                    SDRAM_LDQM <= 1'b1;
                    SDRAM_UDQM <= 1'b1;
                end
                if (wait_counter != 0) begin
                    wait_counter <= wait_counter - 1'b1;
                end else begin
                    case (active_port)
                        2'd0: p0_ack <= 1'b1;
                        2'd1: p1_ack <= 1'b1;
                        2'd2: p2_ack <= 1'b1;
                        default: ;
                    endcase
                    // Cooldown: 1 cycle for bridge req deassert (same as read path).
                    // With row-open policy, no tRC guard needed here — row stays open,
                    // and any row-miss path (10+ cycles) naturally satisfies tRC(min=60ns).
                    wait_counter <= 4'd1;
                    state <= S_IDLE;
                end
            end

            S_PRECHARGE_WAIT: begin
                if (wait_counter != 0) begin
                    wait_counter <= wait_counter - 1'b1;
                end else begin
                    // tRP done — activate the new row
                    {SDRAM_RAS_n, SDRAM_CAS_n, SDRAM_WE_n} <= CMD_ACTIVATE;
                    SDRAM_A  <= row;
                    SDRAM_BA <= bank;
                    row_open[bank] <= 1'b1;
                    row_addr[bank] <= row;
                    wait_counter <= T_RCD - 1;
                    state <= S_RCD_WAIT;
                end
            end

            S_REFRESH: begin
                if (wait_counter != 0) begin
                    wait_counter <= wait_counter - 1'b1;
                end else begin
                    // Issue refresh (precharge already done)
                    {SDRAM_RAS_n, SDRAM_CAS_n, SDRAM_WE_n} <= CMD_REFRESH;
                    wait_counter <= T_RFC - 1;
                    state <= S_IDLE;   // S_IDLE will count down T_RFC
                end
            end

            default: state <= S_RESET;
        endcase
    end
end

endmodule
