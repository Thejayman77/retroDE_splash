`timescale 1ns/1ps

module i2c_controller_protocol_tb;
    localparam [23:0] FRAME = 24'h72_98_03;

    reg        clk;
    reg        clk_en;
    reg        clk_phase;
    reg        go;
    reg        reset_n;
    reg [23:0] i2c_data;

    tri1       sda;
    wire       scl;
    wire       transfer_end;
    wire       ack_error;
    wire [5:0] debug_phase;
    wire       debug_sdo;

    reg        scl_d;
    reg        monitor_en;
    reg        saw_start_phase;
    reg        saw_stop_phase;
    reg [23:0] captured_bits;
    integer    captured_count;
    integer    ack_slot_count;

    wire ack_drive_low =
        (debug_phase == 6'd11) ||
        (debug_phase == 6'd20) ||
        (debug_phase == 6'd29);

    assign sda = ack_drive_low ? 1'b0 : 1'bz;

    I2C_Controller dut (
        .CLK        (clk),
        .CLK_EN     (clk_en),
        .CLK_PHASE  (clk_phase),
        .I2C_SCLK   (scl),
        .I2C_SDAT   (sda),
        .I2C_DATA   (i2c_data),
        .GO         (go),
        .END        (transfer_end),
        .W_R        (1'b0),
        .ACK        (ack_error),
        .RESET      (reset_n),
        .SD_COUNTER (debug_phase),
        .SDO        (debug_sdo)
    );

    initial begin
        clk             = 1'b0;
        clk_en          = 1'b1;
        clk_phase       = 1'b0;
        go              = 1'b0;
        reset_n         = 1'b0;
        i2c_data        = FRAME;
        scl_d           = 1'b1;
        monitor_en      = 1'b0;
        saw_start_phase = 1'b0;
        saw_stop_phase  = 1'b0;
        captured_bits   = 24'd0;
        captured_count  = 0;
        ack_slot_count  = 0;
    end

    always #10 clk = ~clk;

    always @(*) begin
        clk_phase = clk;
    end

    always @(posedge clk) begin
        if (monitor_en && debug_phase == 6'd1)
            saw_start_phase <= 1'b1;
        if (monitor_en && debug_phase == 6'd31)
            saw_stop_phase <= 1'b1;
    end

    always @(scl) begin
        if (monitor_en && !scl_d && scl) begin
            if ((debug_phase >= 6'd3  && debug_phase <= 6'd10) ||
                (debug_phase >= 6'd12 && debug_phase <= 6'd19) ||
                (debug_phase >= 6'd21 && debug_phase <= 6'd28)) begin
                captured_bits  = {captured_bits[22:0], sda};
                captured_count = captured_count + 1;
            end
            else if (debug_phase == 6'd11 || debug_phase == 6'd20 || debug_phase == 6'd29) begin
                ack_slot_count = ack_slot_count + 1;
            end
        end
        scl_d = scl;
    end

    initial begin
        #35;
        reset_n = 1'b1;
        #25;
        go = 1'b1;
        monitor_en = 1'b1;

        wait (transfer_end === 1'b1);
        #40;

        if (!saw_start_phase) begin
            $display("FAIL: START phase was never observed");
            $finish(1);
        end

        if (!saw_stop_phase) begin
            $display("FAIL: STOP phase was never observed");
            $finish(1);
        end

        if (captured_count != 24) begin
            $display("FAIL: expected 24 captured data bits, saw %0d", captured_count);
            $finish(1);
        end

        if (captured_bits != FRAME) begin
            $display("FAIL: expected frame %h, got %h", FRAME, captured_bits);
            $finish(1);
        end

        if (ack_slot_count != 3) begin
            $display("FAIL: expected 3 ACK slots, saw %0d", ack_slot_count);
            $finish(1);
        end

        if (ack_error !== 1'b0) begin
            $display("FAIL: expected ACK=0, got %b", ack_error);
            $finish(1);
        end

        if (debug_sdo !== 1'b1) begin
            $display("FAIL: expected released SDA at DONE, got %b", debug_sdo);
            $finish(1);
        end

        go = 1'b0;
        monitor_en = 1'b0;
        @(posedge clk);
        @(posedge clk);

        if (debug_phase != 6'd0) begin
            $display("FAIL: expected return to IDLE, phase=%0d", debug_phase);
            $finish(1);
        end

        $display("PASS");
        $finish;
    end
endmodule
