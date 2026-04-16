// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
// ============================================================================
// RetroDE Splash Core — Top Level Module
// ============================================================================
// Minimal "main menu" core. Provides:
//   - 1080p/720p HDMI with selectable solid background color
//   - OSD overlay (tile RAM + font ROM + menu FSM + configurable-scale renderer)
//   - Silent audio path (I2S infrastructure ready for future sounds)
//   - Common ABI v1.0 HPS bridge for retrodesd integration
//   - No CPU, no DDR, no EMIF, no ROM staging, no game logic
//
// Derived from retroDE_ao486.sv by stripping all ao486-specific modules and
// keeping only the shared platform shell + video/OSD/audio pipeline.
// ============================================================================

module retroDE_splash (
    input              CLOCK0_50,
    input              CLOCK1_50,
    input              CLOCK2_50,

    input      [1:0]   KEY,
    input      [3:0]   SW,
    output     [7:0]   LED,

    output             HDMI_TX_CLK,
    output             HDMI_TX_HS,
    output             HDMI_TX_VS,
    output     [23:0]  HDMI_TX_D,
    output             HDMI_TX_DE,
    inout              HDMI_I2C_SCL,
    inout              HDMI_I2C_SDA,
    input              HDMI_TX_INT,
    output             HDMI_MCLK,
    output             HDMI_SCLK,
    output             HDMI_LRCLK,
    output             HDMI_I2S,

    input              LPDDR4A_REFCLK_p,
    output             LPDDR4A_CS_n,
    output     [5:0]   LPDDR4A_CA,
    output             LPDDR4A_CK,
    output             LPDDR4A_CKE,
    output             LPDDR4A_CK_n,
    inout      [3:0]   LPDDR4A_DM,
    inout      [31:0]  LPDDR4A_DQ,
    inout      [3:0]   LPDDR4A_DQS,
    inout      [3:0]   LPDDR4A_DQS_n,
    output             LPDDR4A_RESET_n,
    input              LPDDR4A_RZQ,

    input              HPS_CLK_25,
    output             HPS_ENET_MDC,
    inout              HPS_ENET_MDIO,
    input              HPS_ENET_RX_CLK,
    input              HPS_ENET_RX_CTL,
    input      [3:0]   HPS_ENET_RX_DATA,
    output             HPS_ENET_TX_CLK,
    output             HPS_ENET_TX_CTL,
    output     [3:0]   HPS_ENET_TX_DATA,
    inout              HPS_GSENSOR_I2C_EN,
    inout              HPS_GSENSOR_INT,
    inout              HPS_I2C_SCL,
    inout              HPS_I2C_SDA,
    inout              HPS_KEY,
    inout              HPS_LED,
    output             HPS_SD_CLK,
    inout              HPS_SD_CMD,
    inout      [3:0]   HPS_SD_DATA,
    input              HPS_UART_RX,
    output             HPS_UART_TX,
    input              HPS_USB_CLK,
    inout      [7:0]   HPS_USB_DATA,
    input              HPS_USB_DIR,
    input              HPS_USB_NXT,
    output             HPS_USB_STP,

    input              FAN_ALERT_n,

    // DS2 Wired Controller (GPIO 0 header, JP1)
    output             GPIO_0_DS2_CLK,
    output             GPIO_0_DS2_CMD,
    input              GPIO_0_DS2_DATA,
    output             GPIO_0_DS2_ATTN
);

// ============================================================================
// Reset and clocks
// ============================================================================

wire ninit_done;
wire reset_n = ~ninit_done;

wire sys_clk;          // fixed 148.5 MHz
wire sys_clk_720p;     // 74.25 MHz
wire vid_clk;          // muxed: 148.5 or 74.25 MHz
wire sys_pll_locked;

sys_pll u_sys_pll (
    .refclk   (CLOCK2_50),
    .outclk_0 (sys_clk),
    .outclk_1 (sys_clk_720p),
    .locked   (sys_pll_locked),
    .rst      (ninit_done)
);

// Glitchless 2:1 video clock mux (sel=0→1080p, sel=1→720p)
wire vid_clk_sel;
glitchless_clkmux u_vid_clkmux (
    .reset_n (~ninit_done),
    .sel     ({1'b0, vid_clk_sel}),
    .clk0    (sys_clk),
    .clk1    (sys_clk_720p),
    .clk2    (sys_clk),
    .clk3    (sys_clk),
    .clk_out (vid_clk)
);

wire audio_mclk;
wire audio_pll_locked;

audio_pll u_audio_pll (
    .refclk   (CLOCK2_50),
    .outclk_0 (audio_mclk),
    .locked   (audio_pll_locked),
    .rst      (ninit_done)
);

// Reset synchronizers — async assert, sync deassert
logic [1:0] sys_rst_sync;
always_ff @(posedge sys_clk or posedge ninit_done) begin
    if (ninit_done)
        sys_rst_sync <= 2'b00;
    else
        sys_rst_sync <= {sys_rst_sync[0], sys_pll_locked};
end
wire sys_reset_n = sys_rst_sync[1];

logic [1:0] vid_rst_sync;
always_ff @(posedge vid_clk or posedge ninit_done) begin
    if (ninit_done)
        vid_rst_sync <= 2'b00;
    else
        vid_rst_sync <= {vid_rst_sync[0], sys_pll_locked};
end
wire vid_reset_n = vid_rst_sync[1];

logic [1:0] aud_rst_sync;
always_ff @(posedge audio_mclk or posedge ninit_done) begin
    if (ninit_done)
        aud_rst_sync <= 2'b00;
    else
        aud_rst_sync <= {aud_rst_sync[0], audio_pll_locked};
end
wire audio_reset_n = aud_rst_sync[1];

logic [1:0] i2c_rst_sync;
always_ff @(posedge CLOCK2_50 or posedge ninit_done) begin
    if (ninit_done)
        i2c_rst_sync <= 2'b00;
    else
        i2c_rst_sync <= {i2c_rst_sync[0], 1'b1};
end
wire i2c_reset_n = i2c_rst_sync[1];

// CLOCK2_50 domain reset (for mode switch FSM)
reg [1:0] clk50_rst_sync = 2'b00;
wire      clk50_reset_n = clk50_rst_sync[1];
always_ff @(posedge CLOCK2_50 or negedge sys_pll_locked) begin
    if (!sys_pll_locked)
        clk50_rst_sync <= 2'b00;
    else
        clk50_rst_sync <= {clk50_rst_sync[0], 1'b1};
end

// ============================================================================
// HPS system (Platform Designer / qsys_top)
// ============================================================================

wire [2:0] fpga_led_pio;
wire [3:0] fpga_dipsw_pio;
wire [1:0] fpga_debounced_buttons;
wire [3:0] fpga_button_pio;

assign fpga_dipsw_pio  = SW;
assign fpga_button_pio = {2'b11, fpga_debounced_buttons};

wire         h2f_reset_reset;
wire [3:0]   h2f_axi_awid;
wire [37:0]  h2f_axi_awaddr;
wire [7:0]   h2f_axi_awlen;
wire [2:0]   h2f_axi_awsize;
wire [1:0]   h2f_axi_awburst;
wire         h2f_axi_awlock;
wire [3:0]   h2f_axi_awcache;
wire [2:0]   h2f_axi_awprot;
wire         h2f_axi_awvalid;
wire         h2f_axi_awready;
wire [127:0] h2f_axi_wdata;
wire [15:0]  h2f_axi_wstrb;
wire         h2f_axi_wlast;
wire         h2f_axi_wvalid;
wire         h2f_axi_wready;
wire [3:0]   h2f_axi_bid;
wire [1:0]   h2f_axi_bresp;
wire         h2f_axi_bvalid;
wire         h2f_axi_bready;
wire [3:0]   h2f_axi_arid;
wire [37:0]  h2f_axi_araddr;
wire [7:0]   h2f_axi_arlen;
wire [2:0]   h2f_axi_arsize;
wire [1:0]   h2f_axi_arburst;
wire         h2f_axi_arlock;
wire [3:0]   h2f_axi_arcache;
wire [2:0]   h2f_axi_arprot;
wire         h2f_axi_arvalid;
wire         h2f_axi_arready;
wire [3:0]   h2f_axi_rid;
wire [127:0] h2f_axi_rdata;
wire [1:0]   h2f_axi_rresp;
wire         h2f_axi_rlast;
wire         h2f_axi_rvalid;
wire         h2f_axi_rready;

// Terminate unused HPS F2SDRAM return channels locally so Quartus sees
// a fully connected bridge even when splash leaves the interface idle.
wire         h2f_warm_reset_req_unused;
wire         f2sdram_arready_unused;
wire         f2sdram_awready_unused;
wire [4:0]   f2sdram_bid_unused;
wire [1:0]   f2sdram_bresp_unused;
wire         f2sdram_bvalid_unused;
wire [255:0] f2sdram_rdata_unused;
wire [4:0]   f2sdram_rid_unused;
wire         f2sdram_rlast_unused;
wire [1:0]   f2sdram_rresp_unused;
wire         f2sdram_rvalid_unused;
wire         f2sdram_wready_unused;
wire [7:0]   f2sdram_buser_unused;
wire [7:0]   f2sdram_ruser_unused;
(* preserve *) logic f2sdram_sink_ff;

// Give the idle F2SDRAM return channels real fanout so Quartus does not treat
// the exported interface as floating when splash is not using it.
always_ff @(posedge CLOCK0_50 or negedge reset_n) begin
    if (!reset_n)
        f2sdram_sink_ff <= 1'b0;
    else
        f2sdram_sink_ff <= f2sdram_sink_ff ^
            ^{f2sdram_arready_unused,
              f2sdram_awready_unused,
              f2sdram_bid_unused,
              f2sdram_bresp_unused,
              f2sdram_bvalid_unused,
              f2sdram_rdata_unused,
              f2sdram_rid_unused,
              f2sdram_rlast_unused,
              f2sdram_rresp_unused,
              f2sdram_rvalid_unused,
              f2sdram_wready_unused,
              f2sdram_buser_unused,
              f2sdram_ruser_unused,
              h2f_warm_reset_req_unused};
end

qsys_top soc_inst (
    .clk_100_clk                               (sys_clk),
    .reset_reset_n                             (reset_n),
    .ninit_done_ninit_done                     (ninit_done),

    .led_pio_external_connection_in_port       (fpga_led_pio),
    .led_pio_external_connection_out_port      (fpga_led_pio),
    .dipsw_pio_external_connection_export      (fpga_dipsw_pio),
    .button_pio_external_connection_export     (fpga_button_pio),

    .hps_io_hps_osc_clk                        (HPS_CLK_25),
    .hps_io_emac0_tx_clk                       (HPS_ENET_TX_CLK),
    .hps_io_emac0_rx_clk                       (HPS_ENET_RX_CLK),
    .hps_io_emac0_tx_ctl                       (HPS_ENET_TX_CTL),
    .hps_io_emac0_rx_ctl                       (HPS_ENET_RX_CTL),
    .hps_io_emac0_txd0                         (HPS_ENET_TX_DATA[0]),
    .hps_io_emac0_txd1                         (HPS_ENET_TX_DATA[1]),
    .hps_io_emac0_txd2                         (HPS_ENET_TX_DATA[2]),
    .hps_io_emac0_txd3                         (HPS_ENET_TX_DATA[3]),
    .hps_io_emac0_rxd0                         (HPS_ENET_RX_DATA[0]),
    .hps_io_emac0_rxd1                         (HPS_ENET_RX_DATA[1]),
    .hps_io_emac0_rxd2                         (HPS_ENET_RX_DATA[2]),
    .hps_io_emac0_rxd3                         (HPS_ENET_RX_DATA[3]),
    .hps_io_mdio0_mdio                         (HPS_ENET_MDIO),
    .hps_io_mdio0_mdc                          (HPS_ENET_MDC),
    .hps_io_sdmmc_cclk                         (HPS_SD_CLK),
    .hps_io_sdmmc_cmd                          (HPS_SD_CMD),
    .hps_io_sdmmc_data0                        (HPS_SD_DATA[0]),
    .hps_io_sdmmc_data1                        (HPS_SD_DATA[1]),
    .hps_io_sdmmc_data2                        (HPS_SD_DATA[2]),
    .hps_io_sdmmc_data3                        (HPS_SD_DATA[3]),
    .hps_io_uart1_rx                           (HPS_UART_RX),
    .hps_io_uart1_tx                           (HPS_UART_TX),
    .hps_io_usb0_clk                           (HPS_USB_CLK),
    .hps_io_usb0_stp                           (HPS_USB_STP),
    .hps_io_usb0_dir                           (HPS_USB_DIR),
    .hps_io_usb0_nxt                           (HPS_USB_NXT),
    .hps_io_usb0_data0                         (HPS_USB_DATA[0]),
    .hps_io_usb0_data1                         (HPS_USB_DATA[1]),
    .hps_io_usb0_data2                         (HPS_USB_DATA[2]),
    .hps_io_usb0_data3                         (HPS_USB_DATA[3]),
    .hps_io_usb0_data4                         (HPS_USB_DATA[4]),
    .hps_io_usb0_data5                         (HPS_USB_DATA[5]),
    .hps_io_usb0_data6                         (HPS_USB_DATA[6]),
    .hps_io_usb0_data7                         (HPS_USB_DATA[7]),
    .hps_io_i2c1_sda                           (HPS_I2C_SDA),
    .hps_io_i2c1_scl                           (HPS_I2C_SCL),
    .hps_io_gpio28                             (HPS_GSENSOR_INT),
    .hps_io_gpio34                             (HPS_GSENSOR_I2C_EN),
    .hps_io_gpio40                             (HPS_KEY),
    .hps_io_gpio41                             (HPS_LED),

    .h2f_reset_reset                           (h2f_reset_reset),

    .subsys_hps_hps2fpga_awid                  (h2f_axi_awid),
    .subsys_hps_hps2fpga_awaddr                (h2f_axi_awaddr),
    .subsys_hps_hps2fpga_awlen                 (h2f_axi_awlen),
    .subsys_hps_hps2fpga_awsize                (h2f_axi_awsize),
    .subsys_hps_hps2fpga_awburst               (h2f_axi_awburst),
    .subsys_hps_hps2fpga_awlock                (h2f_axi_awlock),
    .subsys_hps_hps2fpga_awcache               (h2f_axi_awcache),
    .subsys_hps_hps2fpga_awprot                (h2f_axi_awprot),
    .subsys_hps_hps2fpga_awvalid               (h2f_axi_awvalid),
    .subsys_hps_hps2fpga_awready               (h2f_axi_awready),
    .subsys_hps_hps2fpga_wdata                 (h2f_axi_wdata),
    .subsys_hps_hps2fpga_wstrb                 (h2f_axi_wstrb),
    .subsys_hps_hps2fpga_wlast                 (h2f_axi_wlast),
    .subsys_hps_hps2fpga_wvalid                (h2f_axi_wvalid),
    .subsys_hps_hps2fpga_wready                (h2f_axi_wready),
    .subsys_hps_hps2fpga_bid                   (h2f_axi_bid),
    .subsys_hps_hps2fpga_bresp                 (h2f_axi_bresp),
    .subsys_hps_hps2fpga_bvalid                (h2f_axi_bvalid),
    .subsys_hps_hps2fpga_bready                (h2f_axi_bready),
    .subsys_hps_hps2fpga_arid                  (h2f_axi_arid),
    .subsys_hps_hps2fpga_araddr                (h2f_axi_araddr),
    .subsys_hps_hps2fpga_arlen                 (h2f_axi_arlen),
    .subsys_hps_hps2fpga_arsize                (h2f_axi_arsize),
    .subsys_hps_hps2fpga_arburst               (h2f_axi_arburst),
    .subsys_hps_hps2fpga_arlock                (h2f_axi_arlock),
    .subsys_hps_hps2fpga_arcache               (h2f_axi_arcache),
    .subsys_hps_hps2fpga_arprot                (h2f_axi_arprot),
    .subsys_hps_hps2fpga_arvalid               (h2f_axi_arvalid),
    .subsys_hps_hps2fpga_arready               (h2f_axi_arready),
    .subsys_hps_hps2fpga_rid                   (h2f_axi_rid),
    .subsys_hps_hps2fpga_rdata                 (h2f_axi_rdata),
    .subsys_hps_hps2fpga_rresp                 (h2f_axi_rresp),
    .subsys_hps_hps2fpga_rlast                 (h2f_axi_rlast),
    .subsys_hps_hps2fpga_rvalid                (h2f_axi_rvalid),
    .subsys_hps_hps2fpga_rready                (h2f_axi_rready),

    .f2h_irq1_in_irq                           (32'd0),

    // HPS warm reset handshake — idle (no warm reset support yet)
    .subsys_hps_h2f_warm_reset_handshake_reset_req (h2f_warm_reset_req_unused),
    .subsys_hps_h2f_warm_reset_handshake_reset_ack (1'b0),

    // FPGA-to-SDRAM AXI4 bridge — idle in splash (active in cores that use LPDDR4 from fabric)
    .f2sdram_araddr                            (32'd0),
    .f2sdram_arburst                           (2'b01),
    .f2sdram_arcache                           (4'd0),
    .f2sdram_arid                              (5'd0),
    .f2sdram_arlen                             (8'd0),
    .f2sdram_arlock                            (1'b0),
    .f2sdram_arprot                            (3'd0),
    .f2sdram_arqos                             (4'd0),
    .f2sdram_arready                           (f2sdram_arready_unused),
    .f2sdram_arsize                            (3'd0),
    .f2sdram_arvalid                           (1'b0),
    .f2sdram_awaddr                            (32'd0),
    .f2sdram_awburst                           (2'b01),
    .f2sdram_awcache                           (4'd0),
    .f2sdram_awid                              (5'd0),
    .f2sdram_awlen                             (8'd0),
    .f2sdram_awlock                            (1'b0),
    .f2sdram_awprot                            (3'd0),
    .f2sdram_awqos                             (4'd0),
    .f2sdram_awready                           (f2sdram_awready_unused),
    .f2sdram_awsize                            (3'd0),
    .f2sdram_awvalid                           (1'b0),
    .f2sdram_bid                               (f2sdram_bid_unused),
    .f2sdram_bready                            (1'b1),
    .f2sdram_bresp                             (f2sdram_bresp_unused),
    .f2sdram_bvalid                            (f2sdram_bvalid_unused),
    .f2sdram_rdata                             (f2sdram_rdata_unused),
    .f2sdram_rid                               (f2sdram_rid_unused),
    .f2sdram_rlast                             (f2sdram_rlast_unused),
    .f2sdram_rready                            (1'b1),
    .f2sdram_rresp                             (f2sdram_rresp_unused),
    .f2sdram_rvalid                            (f2sdram_rvalid_unused),
    .f2sdram_wdata                             (256'd0),
    .f2sdram_wlast                             (1'b0),
    .f2sdram_wready                            (f2sdram_wready_unused),
    .f2sdram_wstrb                             (32'd0),
    .f2sdram_wvalid                            (1'b0),
    .f2sdram_aruser                            (8'd0),
    .f2sdram_awuser                            (8'd0),
    .f2sdram_wuser                             (8'd0),
    .f2sdram_buser                             (f2sdram_buser_unused),
    .f2sdram_arregion                          (4'd0),
    .f2sdram_ruser                             (f2sdram_ruser_unused),
    .f2sdram_awregion                          (4'd0),

    .emif_hps_emif_mem_0_mem_cs                (LPDDR4A_CS_n),
    .emif_hps_emif_mem_0_mem_ca                (LPDDR4A_CA),
    .emif_hps_emif_mem_0_mem_cke               (LPDDR4A_CKE),
    .emif_hps_emif_mem_0_mem_dq                (LPDDR4A_DQ),
    .emif_hps_emif_mem_0_mem_dqs_t             (LPDDR4A_DQS),
    .emif_hps_emif_mem_0_mem_dqs_c             (LPDDR4A_DQS_n),
    .emif_hps_emif_mem_0_mem_dmi               (LPDDR4A_DM),
    .emif_hps_emif_mem_ck_0_mem_ck_t           (LPDDR4A_CK),
    .emif_hps_emif_mem_ck_0_mem_ck_c           (LPDDR4A_CK_n),
    .emif_hps_emif_mem_reset_n_mem_reset_n     (LPDDR4A_RESET_n),
    .emif_hps_emif_oct_0_oct_rzqin             (LPDDR4A_RZQ),
    .emif_hps_emif_ref_clk_0_clk               (LPDDR4A_REFCLK_p)
);

debounce debounce_inst (
    .clk      (sys_clk),
    .reset_n  (sys_reset_n),
    .data_in  (KEY),
    .data_out (fpga_debounced_buttons)
);
defparam debounce_inst.WIDTH         = 2;
defparam debounce_inst.POLARITY      = "LOW";
defparam debounce_inst.TIMEOUT       = 10000;
defparam debounce_inst.TIMEOUT_WIDTH = 32;

// ============================================================================
// HPS Bridge (common ABI v1.0)
// ============================================================================

wire        bridge_core_reset;
wire [23:0] bridge_bg_color;
wire [1:0]  bridge_video_mode_req;
wire [31:0] bridge_joy0, bridge_joy1, bridge_joy0_raw;
wire [31:0] bridge_osd_ctrl, bridge_osd_cfg0, bridge_osd_cfg1;
wire        osd_active;
wire [4:0]  osd_cursor_row;
wire        osd_act_select, osd_act_back;
wire        osd_act_scroll_down, osd_act_scroll_up;
wire [10:0] tile_wr_addr;
wire [15:0] tile_wr_data;
wire        tile_wr_en;
wire [10:0] tile_rd_addr;
wire [15:0] tile_rd_data;
wire        video_recover_pulse;
wire        hdmi_diag_clear;
wire        hdmi_ready;

// CDC: hdmi_ready (CLOCK2_50) → sys_clk
(* preserve *) reg [1:0] hdmi_ready_sync_r;
always_ff @(posedge sys_clk) begin
    hdmi_ready_sync_r <= {hdmi_ready_sync_r[0], hdmi_ready};
end
wire hdmi_ready_sys = hdmi_ready_sync_r[1];

// CDC: pll_locked → sys_clk
(* preserve *) reg [1:0] pll_locked_sync_r;
always_ff @(posedge sys_clk) begin
    pll_locked_sync_r <= {pll_locked_sync_r[0], sys_pll_locked & audio_pll_locked};
end
wire pll_locked_sys = pll_locked_sync_r[1];

// HDMI INT diagnostics — CDC to sys_clk
(* preserve *) reg [1:0] hdmi_int_sync_r;
always_ff @(posedge sys_clk) begin
    hdmi_int_sync_r <= {hdmi_int_sync_r[0], HDMI_TX_INT};
end
wire hdmi_int_sys = hdmi_int_sync_r[1];

// HDMI INT edge counter (saturating)
reg [7:0]  hdmi_int_fall_cnt = 8'd0;
reg        hdmi_int_prev = 1'b1;
reg        hdmi_int_ever_low = 1'b0;

always_ff @(posedge sys_clk or negedge sys_reset_n) begin
    if (!sys_reset_n) begin
        hdmi_int_fall_cnt <= 8'd0;
        hdmi_int_prev     <= 1'b1;
        hdmi_int_ever_low <= 1'b0;
    end else begin
        hdmi_int_prev <= hdmi_int_sys;
        if (!hdmi_int_sys)
            hdmi_int_ever_low <= 1'b1;
        if (hdmi_int_prev && !hdmi_int_sys && hdmi_int_fall_cnt != 8'hFF)
            hdmi_int_fall_cnt <= hdmi_int_fall_cnt + 8'd1;
        if (hdmi_diag_clear) begin
            hdmi_int_fall_cnt <= 8'd0;
            hdmi_int_ever_low <= 1'b0;
        end
    end
end

// ============================================================================
// DS2 Wired Controller
// ============================================================================
wire [31:0] ds2_buttons;
wire [31:0] ds2_analog;
wire [31:0] ds2_rx_dbg0;
wire [31:0] ds2_rx_dbg1;
wire [7:0]  ds2_rx_dbg2;
wire        ds2_connected;
wire        ds2_error;
wire [7:0]  ds2_id;
wire [2:0]  ds2_cmd_phase;
wire [3:0]  ds2_init_retry;
wire [1:0]  ds2_init_variant;

ds2_controller #(
    .CLK_HZ (148_500_000)   // splash sys_clk is 148.5 MHz
) u_ds2 (
    .clk           (sys_clk),
    .reset_n       (sys_reset_n),
    .ds2_clk       (GPIO_0_DS2_CLK),
    .ds2_cmd       (GPIO_0_DS2_CMD),
    .ds2_data      (GPIO_0_DS2_DATA),
    .ds2_attn      (GPIO_0_DS2_ATTN),
    .ds2_buttons   (ds2_buttons),
    .ds2_analog    (ds2_analog),
    .ds2_connected (ds2_connected),
    .ds2_error     (ds2_error),
    .ds2_rx_dbg0   (ds2_rx_dbg0),
    .ds2_rx_dbg1   (ds2_rx_dbg1),
    .ds2_rx_dbg2   (ds2_rx_dbg2),
    .ds2_id        (ds2_id),
    .ds2_cmd_phase_dbg    (ds2_cmd_phase),
    .ds2_init_retry_dbg   (ds2_init_retry),
    .ds2_init_variant_dbg (ds2_init_variant)
);

splash_hps_bridge u_hps_bridge (
    .clk             (sys_clk),
    .reset_n         (sys_reset_n),
    .h2f_reset       (h2f_reset_reset),

    .s_axi_awid      (h2f_axi_awid),
    .s_axi_awaddr    (h2f_axi_awaddr),
    .s_axi_awlen     (h2f_axi_awlen),
    .s_axi_awsize    (h2f_axi_awsize),
    .s_axi_awburst   (h2f_axi_awburst),
    .s_axi_awlock    (h2f_axi_awlock),
    .s_axi_awcache   (h2f_axi_awcache),
    .s_axi_awprot    (h2f_axi_awprot),
    .s_axi_awvalid   (h2f_axi_awvalid),
    .s_axi_awready   (h2f_axi_awready),
    .s_axi_wdata     (h2f_axi_wdata),
    .s_axi_wstrb     (h2f_axi_wstrb),
    .s_axi_wlast     (h2f_axi_wlast),
    .s_axi_wvalid    (h2f_axi_wvalid),
    .s_axi_wready    (h2f_axi_wready),
    .s_axi_bid       (h2f_axi_bid),
    .s_axi_bresp     (h2f_axi_bresp),
    .s_axi_bvalid    (h2f_axi_bvalid),
    .s_axi_bready    (h2f_axi_bready),
    .s_axi_arid      (h2f_axi_arid),
    .s_axi_araddr    (h2f_axi_araddr),
    .s_axi_arlen     (h2f_axi_arlen),
    .s_axi_arsize    (h2f_axi_arsize),
    .s_axi_arburst   (h2f_axi_arburst),
    .s_axi_arlock    (h2f_axi_arlock),
    .s_axi_arcache   (h2f_axi_arcache),
    .s_axi_arprot    (h2f_axi_arprot),
    .s_axi_arvalid   (h2f_axi_arvalid),
    .s_axi_arready   (h2f_axi_arready),
    .s_axi_rid       (h2f_axi_rid),
    .s_axi_rdata     (h2f_axi_rdata),
    .s_axi_rresp     (h2f_axi_rresp),
    .s_axi_rlast     (h2f_axi_rlast),
    .s_axi_rvalid    (h2f_axi_rvalid),
    .s_axi_rready    (h2f_axi_rready),

    .core_reset      (bridge_core_reset),
    .bg_color        (bridge_bg_color),
    .video_mode_req  (bridge_video_mode_req),

    .joy0_buttons    (bridge_joy0),
    .joy1_buttons    (bridge_joy1),
    .joy0_osd_buttons(bridge_joy0_raw),

    .osd_ctrl        (bridge_osd_ctrl),
    .osd_cfg0        (bridge_osd_cfg0),
    .osd_cfg1        (bridge_osd_cfg1),

    .osd_active      (osd_active),
    .osd_cursor_row  (osd_cursor_row),

    .osd_set_trigger        (osd_act_select),
    .osd_back_trigger       (osd_act_back),
    .osd_trigger_row        (osd_cursor_row),
    .osd_scroll_down_trigger(osd_act_scroll_down),
    .osd_scroll_up_trigger  (osd_act_scroll_up),

    .tile_wr_addr    (tile_wr_addr),
    .tile_wr_data    (tile_wr_data),
    .tile_wr_en      (tile_wr_en),
    .tile_rd_addr    (tile_rd_addr),
    .tile_rd_data    (tile_rd_data),

    .hdmi_ready_sync       (hdmi_ready_sys),
    .pll_locked_sync       (pll_locked_sys),
    .video_recover_busy    (1'b0),

    .hdmi_int_sync         (hdmi_int_sys),
    .hdmi_int_fall_count   (hdmi_int_fall_cnt),
    .hdmi_int_ever_low     (hdmi_int_ever_low),

    .video_recover_pulse   (video_recover_pulse),
    .hdmi_diag_clear       (hdmi_diag_clear),

    // DS2 wired controller (read-only bridge registers at 0x0F0/0x0F8)
    .ds2_buttons           (ds2_buttons),
    .ds2_analog            (ds2_analog),
    .ds2_connected         (ds2_connected),
    .ds2_error             (ds2_error),
    .ds2_rx_dbg0           (ds2_rx_dbg0),
    .ds2_rx_dbg1           (ds2_rx_dbg1),
    .ds2_rx_dbg2           (ds2_rx_dbg2),
    .ds2_id                (ds2_id),
    .ds2_cmd_phase         (ds2_cmd_phase),
    .ds2_init_retry        (ds2_init_retry),
    .ds2_init_variant      (ds2_init_variant)
);

// ============================================================================
// Video Mode Switch FSM (runs on CLOCK2_50, drives glitchless clock mux)
// ============================================================================
// Copied from ao486's proven mode-switch sequencer.

localparam MSW_IDLE       = 3'd0;
localparam MSW_APPLY_CFG  = 3'd1;
localparam MSW_SWITCH_CLK = 3'd2;
localparam MSW_SETTLE     = 3'd3;
localparam MSW_RELOAD     = 3'd4;
localparam MSW_DONE       = 3'd5;

reg [2:0]  msw_state = MSW_IDLE;
reg [7:0]  msw_settle_cnt = 8'd0;
reg [1:0]  output_mode = 2'd1;       // applied mode (1 = 1080p default)
reg        vid_clk_sel_r = 1'b0;     // 0=1080p, 1=720p
reg        msw_reload_50 = 1'b0;

assign vid_clk_sel = vid_clk_sel_r;

// CDC: reload toggle CLOCK2_50 → vid_clk
(* preserve *) reg [1:0] msw_reload_sync = 2'b0;
reg        msw_reload_prev = 1'b0;
always_ff @(posedge vid_clk or negedge vid_reset_n) begin
    if (!vid_reset_n) begin
        msw_reload_sync <= 2'b0;
        msw_reload_prev <= 1'b0;
    end else begin
        msw_reload_sync <= {msw_reload_sync[0], msw_reload_50};
        msw_reload_prev <= msw_reload_sync[1];
    end
end
wire mode_startup_pulse = (msw_reload_sync[1] != msw_reload_prev);

reg mode_changed_delayed = 1'b0;
always_ff @(posedge vid_clk or negedge vid_reset_n) begin
    if (!vid_reset_n) mode_changed_delayed <= 1'b0;
    else              mode_changed_delayed <= mode_startup_pulse;
end

// Startup detection
reg [2:0] msw_init_sr = 3'b000;
wire      msw_startup = (msw_init_sr == 3'b011);

// CDC: video_mode from bridge (sys_clk) → CLOCK2_50
(* preserve *) reg [1:0] vmode_sync1 = 2'd1, vmode_sync2 = 2'd1;
always_ff @(posedge CLOCK2_50) begin
    vmode_sync1 <= bridge_video_mode_req;
    vmode_sync2 <= vmode_sync1;
end

always_ff @(posedge CLOCK2_50 or negedge clk50_reset_n) begin
    if (!clk50_reset_n) begin
        msw_state      <= MSW_IDLE;
        msw_settle_cnt <= 8'd0;
        output_mode    <= 2'd1;
        vid_clk_sel_r  <= 1'b0;
        msw_reload_50  <= 1'b0;
        msw_init_sr    <= 3'b000;
    end else begin
        if (msw_init_sr != 3'b111)
            msw_init_sr <= {msw_init_sr[1:0], 1'b1};

        case (msw_state)
            MSW_IDLE: begin
                if (msw_startup || (vmode_sync2 != output_mode)) begin
                    output_mode <= vmode_sync2;
                    msw_state   <= MSW_APPLY_CFG;
                end
            end
            MSW_APPLY_CFG: msw_state <= MSW_SWITCH_CLK;
            MSW_SWITCH_CLK: begin
                vid_clk_sel_r  <= (output_mode == 2'd0) ? 1'b1 : 1'b0;
                msw_settle_cnt <= 8'd0;
                msw_state      <= MSW_SETTLE;
            end
            MSW_SETTLE: begin
                msw_settle_cnt <= msw_settle_cnt + 8'd1;
                if (msw_settle_cnt == 8'd199)
                    msw_state <= MSW_RELOAD;
            end
            MSW_RELOAD: begin
                msw_reload_50 <= ~msw_reload_50;
                msw_state     <= MSW_DONE;
            end
            MSW_DONE: msw_state <= MSW_IDLE;
            default:  msw_state <= MSW_IDLE;
        endcase
    end
end

// CDC: output_mode (CLOCK2_50) → vid_clk
(* preserve *) reg [1:0] output_mode_vid1 = 2'd1, output_mode_vid2 = 2'd1;
always_ff @(posedge vid_clk or negedge vid_reset_n) begin
    if (!vid_reset_n) begin
        output_mode_vid1 <= 2'd1;
        output_mode_vid2 <= 2'd1;
    end else begin
        output_mode_vid1 <= output_mode;
        output_mode_vid2 <= output_mode_vid1;
    end
end

// ============================================================================
// Video Timing + Mode LUT
// ============================================================================

// Mode config LUT — only timing params needed (no video_backend scaling)
(* preserve *) reg [11:0] mode_h_active, mode_h_front, mode_h_sync, mode_h_back;
(* preserve *) reg [11:0] mode_v_active, mode_v_front, mode_v_sync, mode_v_back;

always_ff @(posedge vid_clk or negedge vid_reset_n) begin
    if (!vid_reset_n || mode_startup_pulse) begin
        case (output_mode_vid2)
            2'd0: begin // 720p
                mode_h_active <= 12'd1280; mode_v_active <= 12'd720;
                mode_h_front  <= 12'd110;  mode_v_front  <= 12'd5;
                mode_h_sync   <= 12'd40;   mode_v_sync   <= 12'd5;
                mode_h_back   <= 12'd220;  mode_v_back   <= 12'd20;
            end
            default: begin // 1080p (modes 1, 2, 3 all use 148.5 MHz)
                mode_h_active <= 12'd1920; mode_v_active <= 12'd1080;
                mode_h_front  <= 12'd88;   mode_v_front  <= 12'd4;
                mode_h_sync   <= 12'd44;   mode_v_sync   <= 12'd5;
                mode_h_back   <= 12'd148;  mode_v_back   <= 12'd36;
            end
        endcase
    end
end

wire        vid_hsync, vid_vsync, vid_de;
wire [11:0] vid_x, vid_y;
wire        frame_start;

video_timing u_video_timing (
    .clk          (vid_clk),
    .reset_n      (vid_reset_n),
    .h_active     (mode_h_active),
    .h_front      (mode_h_front),
    .h_sync       (mode_h_sync),
    .h_back       (mode_h_back),
    .v_active     (mode_v_active),
    .v_front      (mode_v_front),
    .v_sync       (mode_v_sync),
    .v_back        (mode_v_back),
    .mode_changed (mode_changed_delayed),
    .hsync        (vid_hsync),
    .vsync        (vid_vsync),
    .de           (vid_de),
    .pixel_x      (vid_x),
    .pixel_y      (vid_y),
    .frame_start  (frame_start)
);

// ============================================================================
// Splash pixel generator — solid background color from bridge register
// ============================================================================

// CDC: bg_color (sys_clk) → vid_clk (quasi-static, safe with 2-stage sync)
(* preserve *) reg [23:0] bg_color_vid1 = 24'h001428, bg_color_vid2 = 24'h001428;
always_ff @(posedge vid_clk) begin
    bg_color_vid1 <= bridge_bg_color;
    bg_color_vid2 <= bg_color_vid1;
end

wire [7:0] splash_r = vid_de ? bg_color_vid2[23:16] : 8'd0;
wire [7:0] splash_g = vid_de ? bg_color_vid2[15:8]  : 8'd0;
wire [7:0] splash_b = vid_de ? bg_color_vid2[7:0]   : 8'd0;

// ============================================================================
// OSD — Menu FSM + Tile BRAM + Font ROM + Overlay + CDC
// ============================================================================

// OSD configuration decode
wire        osd_enable_cfg    = bridge_osd_ctrl[0];
wire        osd_force_open    = bridge_osd_ctrl[2];
wire        osd_force_close   = bridge_osd_ctrl[3];
wire [5:0]  osd_cols          = bridge_osd_cfg0[5:0];
wire [2:0]  osd_scale_raw     = {1'b0, bridge_osd_cfg0[7:6]} + 3'd2;
wire [4:0]  osd_rows          = bridge_osd_cfg0[12:8];
wire [7:0]  osd_x_chars       = bridge_osd_cfg0[23:16];
wire [7:0]  osd_y_chars       = bridge_osd_cfg0[31:24];
wire [4:0]  osd_first_row     = bridge_osd_cfg1[4:0];
wire [4:0]  osd_last_row      = bridge_osd_cfg1[12:8];
wire [7:0]  osd_highlight_attr= bridge_osd_cfg1[23:16];

// OSD Menu FSM
osd_menu_fsm #(
    .CLK_FREQ_HZ (148_500_000)
) u_osd_fsm (
    .clk            (sys_clk),
    .reset_n        (sys_reset_n),
    .joy0_buttons   (bridge_joy0_raw),
    .osd_enable     (osd_enable_cfg),
    .force_open     (osd_force_open),
    .force_close    (osd_force_close),
    .menu_first_row (osd_first_row),
    .menu_last_row  (osd_last_row),
    .osd_active     (osd_active),
    .cursor_row     (osd_cursor_row),
    .act_select     (osd_act_select),
    .act_back       (osd_act_back),
    .act_scroll_down(osd_act_scroll_down),
    .act_scroll_up  (osd_act_scroll_up)
);

// Dual-clock tile BRAM — inferred (matches NES core's proven pattern)
// Port A: sys_clk — write from bridge + read for bridge readback
// Port B: vid_clk — read from overlay
wire [10:0] osd_char_rd_addr;
wire [15:0] osd_char_rd_data;

(* ramstyle = "no_rw_check" *)
reg [15:0] char_bram [0:2047];

// Port A — write + read (sys_clk)
reg [15:0] char_bram_rd_a;
always_ff @(posedge sys_clk) begin
    if (tile_wr_en) char_bram[tile_wr_addr] <= tile_wr_data;
    char_bram_rd_a <= char_bram[tile_rd_addr];
end
assign tile_rd_data = char_bram_rd_a;

// Port B — read-only (vid_clk), 2-stage latency to match ao486's
// osd_overlay expectation (address at Stage 0, data consumed at Stage 2).
// Stage 1: BRAM read (1 cycle). Stage 2: output register (1 cycle).
reg [15:0] char_bram_rd_b_raw;
reg [15:0] char_bram_rd_b;
always_ff @(posedge vid_clk) begin
    char_bram_rd_b_raw <= char_bram[osd_char_rd_addr];
    char_bram_rd_b     <= char_bram_rd_b_raw;
end

assign osd_char_rd_data = char_bram_rd_b;

// Font ROM
wire [10:0] osd_font_addr;
wire [7:0]  osd_font_data;

osd_font_rom u_osd_font (
    .clk  (vid_clk),
    .addr (osd_font_addr),
    .data (osd_font_data)
);

// OSD pixel position
wire [4:0]  osd_cell_size = {2'd0, osd_scale_raw} << 3;
wire [12:0] osd_px_x_full = {5'd0, osd_x_chars} * {8'd0, osd_cell_size};
wire [12:0] osd_px_y_full = {5'd0, osd_y_chars} * {8'd0, osd_cell_size};
wire [11:0] osd_px_x = osd_px_x_full[11:0];
wire [11:0] osd_px_y = osd_px_y_full[11:0];

// OSD config CDC: sys_clk → vid_clk
(* preserve *) reg        osd_active_sync_vid_0 = 1'b0, osd_active_sync_vid_1 = 1'b0;
(* preserve *) reg [11:0] osd_px_x_v1 = 12'd0,  osd_px_x_v = 12'd0;
(* preserve *) reg [11:0] osd_px_y_v1 = 12'd0,  osd_px_y_v = 12'd0;
(* preserve *) reg [5:0]  osd_cols_v1 = 6'd0,   osd_cols_v = 6'd0;
(* preserve *) reg [4:0]  osd_rows_v1 = 5'd0,   osd_rows_v = 5'd0;
(* preserve *) reg [4:0]  cursor_row_sync_vid_0_r = 5'd0, cursor_row_sync_vid_1_r = 5'd0;
(* preserve *) reg [7:0]  osd_highlight_v1 = 8'd0, osd_highlight_v = 8'd0;
(* preserve *) reg [2:0]  osd_scale_v1 = 3'd2,    osd_scale_v = 3'd2;

// CDC for osd_cfg0 and osd_cfg1 (needed by SDC false path targets)
(* preserve *) reg [31:0] osd_cfg0_sync_vid_0 = 32'd0, osd_cfg0_sync_vid_1 = 32'd0;
(* preserve *) reg [31:0] osd_cfg1_sync_vid_0 = 32'd0, osd_cfg1_sync_vid_1 = 32'd0;

always_ff @(posedge vid_clk) begin
    osd_active_sync_vid_0   <= osd_active;
    osd_active_sync_vid_1   <= osd_active_sync_vid_0;
    osd_px_x_v1             <= osd_px_x;
    osd_px_x_v              <= osd_px_x_v1;
    osd_px_y_v1             <= osd_px_y;
    osd_px_y_v              <= osd_px_y_v1;
    osd_cols_v1             <= osd_cols;
    osd_cols_v              <= osd_cols_v1;
    osd_rows_v1             <= osd_rows;
    osd_rows_v              <= osd_rows_v1;
    cursor_row_sync_vid_0_r <= osd_cursor_row;
    cursor_row_sync_vid_1_r <= cursor_row_sync_vid_0_r;
    osd_highlight_v1        <= osd_highlight_attr;
    osd_highlight_v         <= osd_highlight_v1;
    osd_scale_v1            <= osd_scale_raw;
    osd_scale_v             <= osd_scale_v1;
    osd_cfg0_sync_vid_0     <= bridge_osd_cfg0;
    osd_cfg0_sync_vid_1     <= osd_cfg0_sync_vid_0;
    osd_cfg1_sync_vid_0     <= bridge_osd_cfg1;
    osd_cfg1_sync_vid_1     <= osd_cfg1_sync_vid_0;
end

// OSD Overlay renderer
wire [7:0] osd_out_r, osd_out_g, osd_out_b;
wire       osd_out_de, osd_out_hs, osd_out_vs;

osd_overlay u_osd_overlay (
    .clk            (vid_clk),
    .reset_n        (vid_reset_n),
    .pixel_x        (vid_x),
    .pixel_y        (vid_y),
    .vid_r          (splash_r),
    .vid_g          (splash_g),
    .vid_b          (splash_b),
    .vid_de         (vid_de),
    .vid_hsync      (vid_hsync),
    .vid_vsync      (vid_vsync),
    .osd_enable     (osd_active_sync_vid_1),
    .osd_global_transparent_bg (1'b0),
    .osd_x          (osd_px_x_v),
    .osd_y          (osd_px_y_v),
    .osd_cols       (osd_cols_v),
    .osd_rows       (osd_rows_v),
    .osd_scale      (osd_scale_v),
    .char_rd_addr   (osd_char_rd_addr),
    .char_rd_data   (osd_char_rd_data),
    .font_rd_addr   (osd_font_addr),
    .font_rd_data   (osd_font_data),
    .cursor_row     (cursor_row_sync_vid_1_r),
    .cursor_attr    (osd_highlight_v),
    .cursor_enable  (osd_active_sync_vid_1),
    .out_r          (osd_out_r),
    .out_g          (osd_out_g),
    .out_b          (osd_out_b),
    .out_de         (osd_out_de),
    .out_hsync      (osd_out_hs),
    .out_vsync      (osd_out_vs)
);

// ============================================================================
// HDMI output — 2-stage pipeline for timing closure
// ============================================================================

assign HDMI_TX_CLK = vid_clk;

reg        hdmi_tx_hs_r1 = 1'b1, hdmi_tx_vs_r1 = 1'b1, hdmi_tx_de_r1 = 1'b0;
reg [23:0] hdmi_tx_d_r1  = 24'd0;
reg        hdmi_tx_hs_r2 = 1'b1, hdmi_tx_vs_r2 = 1'b1, hdmi_tx_de_r2 = 1'b0;
reg [23:0] hdmi_tx_d_r2  = 24'd0;

always_ff @(posedge vid_clk) begin
    hdmi_tx_hs_r1 <= osd_out_hs;
    hdmi_tx_vs_r1 <= osd_out_vs;
    hdmi_tx_de_r1 <= osd_out_de;
    hdmi_tx_d_r1  <= osd_out_de ? {osd_out_r, osd_out_g, osd_out_b} : 24'd0;
    hdmi_tx_hs_r2 <= hdmi_tx_hs_r1;
    hdmi_tx_vs_r2 <= hdmi_tx_vs_r1;
    hdmi_tx_de_r2 <= hdmi_tx_de_r1;
    hdmi_tx_d_r2  <= hdmi_tx_d_r1;
end

assign HDMI_TX_HS = hdmi_tx_hs_r2;
assign HDMI_TX_VS = hdmi_tx_vs_r2;
assign HDMI_TX_DE = hdmi_tx_de_r2;
assign HDMI_TX_D  = hdmi_tx_d_r2;

// ============================================================================
// HDMI I2C Configuration
// ============================================================================

I2C_HDMI_Config u_hdmi_i2c (
    .iCLK        (CLOCK2_50),
    .iRST_N      (i2c_reset_n),
    .I2C_SCLK    (HDMI_I2C_SCL),
    .I2C_SDAT    (HDMI_I2C_SDA),
    .HDMI_TX_INT (HDMI_TX_INT),
    .READY       (hdmi_ready)
);

// ============================================================================
// Audio — silent I2S output (infrastructure for future menu sounds)
// ============================================================================

i2s_tx u_i2s (
    .mclk         (audio_mclk),
    .reset_n      (audio_reset_n),
    .left_sample  (16'd0),
    .right_sample (16'd0),
    .sclk         (HDMI_SCLK),
    .lrclk        (HDMI_LRCLK),
    .i2s_data     (HDMI_I2S),
    .sample_tick  ()
);

assign HDMI_MCLK = audio_mclk;

// ============================================================================
// LEDs
// ============================================================================

assign LED = {
    ~FAN_ALERT_n,          // 7: fan alert
    hdmi_ready,            // 6: HDMI ready
    pll_locked_sys,        // 5: PLLs locked
    osd_active,            // 4: OSD visible
    bridge_video_mode_req, // 3:2: video mode
    sys_pll_locked,        // 1: sys PLL
    audio_pll_locked       // 0: audio PLL
};

endmodule
