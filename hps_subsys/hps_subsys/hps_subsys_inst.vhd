	component hps_subsys is
		port (
			h2f_reset_reset                       : out   std_logic;                                         -- reset
			hps2fpga_clk_clk                      : in    std_logic                      := 'X';             -- clk
			hps2fpga_rst_reset                    : in    std_logic                      := 'X';             -- reset
			hps2fpga_awid                         : out   std_logic_vector(3 downto 0);                      -- awid
			hps2fpga_awaddr                       : out   std_logic_vector(37 downto 0);                     -- awaddr
			hps2fpga_awlen                        : out   std_logic_vector(7 downto 0);                      -- awlen
			hps2fpga_awsize                       : out   std_logic_vector(2 downto 0);                      -- awsize
			hps2fpga_awburst                      : out   std_logic_vector(1 downto 0);                      -- awburst
			hps2fpga_awlock                       : out   std_logic;                                         -- awlock
			hps2fpga_awcache                      : out   std_logic_vector(3 downto 0);                      -- awcache
			hps2fpga_awprot                       : out   std_logic_vector(2 downto 0);                      -- awprot
			hps2fpga_awvalid                      : out   std_logic;                                         -- awvalid
			hps2fpga_awready                      : in    std_logic                      := 'X';             -- awready
			hps2fpga_wdata                        : out   std_logic_vector(127 downto 0);                    -- wdata
			hps2fpga_wstrb                        : out   std_logic_vector(15 downto 0);                     -- wstrb
			hps2fpga_wlast                        : out   std_logic;                                         -- wlast
			hps2fpga_wvalid                       : out   std_logic;                                         -- wvalid
			hps2fpga_wready                       : in    std_logic                      := 'X';             -- wready
			hps2fpga_bid                          : in    std_logic_vector(3 downto 0)   := (others => 'X'); -- bid
			hps2fpga_bresp                        : in    std_logic_vector(1 downto 0)   := (others => 'X'); -- bresp
			hps2fpga_bvalid                       : in    std_logic                      := 'X';             -- bvalid
			hps2fpga_bready                       : out   std_logic;                                         -- bready
			hps2fpga_arid                         : out   std_logic_vector(3 downto 0);                      -- arid
			hps2fpga_araddr                       : out   std_logic_vector(37 downto 0);                     -- araddr
			hps2fpga_arlen                        : out   std_logic_vector(7 downto 0);                      -- arlen
			hps2fpga_arsize                       : out   std_logic_vector(2 downto 0);                      -- arsize
			hps2fpga_arburst                      : out   std_logic_vector(1 downto 0);                      -- arburst
			hps2fpga_arlock                       : out   std_logic;                                         -- arlock
			hps2fpga_arcache                      : out   std_logic_vector(3 downto 0);                      -- arcache
			hps2fpga_arprot                       : out   std_logic_vector(2 downto 0);                      -- arprot
			hps2fpga_arvalid                      : out   std_logic;                                         -- arvalid
			hps2fpga_arready                      : in    std_logic                      := 'X';             -- arready
			hps2fpga_rid                          : in    std_logic_vector(3 downto 0)   := (others => 'X'); -- rid
			hps2fpga_rdata                        : in    std_logic_vector(127 downto 0) := (others => 'X'); -- rdata
			hps2fpga_rresp                        : in    std_logic_vector(1 downto 0)   := (others => 'X'); -- rresp
			hps2fpga_rlast                        : in    std_logic                      := 'X';             -- rlast
			hps2fpga_rvalid                       : in    std_logic                      := 'X';             -- rvalid
			hps2fpga_rready                       : out   std_logic;                                         -- rready
			lwhps2fpga_clk_clk                    : in    std_logic                      := 'X';             -- clk
			lwhps2fpga_rst_reset                  : in    std_logic                      := 'X';             -- reset
			lwhps2fpga_awid                       : out   std_logic_vector(3 downto 0);                      -- awid
			lwhps2fpga_awaddr                     : out   std_logic_vector(28 downto 0);                     -- awaddr
			lwhps2fpga_awlen                      : out   std_logic_vector(7 downto 0);                      -- awlen
			lwhps2fpga_awsize                     : out   std_logic_vector(2 downto 0);                      -- awsize
			lwhps2fpga_awburst                    : out   std_logic_vector(1 downto 0);                      -- awburst
			lwhps2fpga_awlock                     : out   std_logic;                                         -- awlock
			lwhps2fpga_awcache                    : out   std_logic_vector(3 downto 0);                      -- awcache
			lwhps2fpga_awprot                     : out   std_logic_vector(2 downto 0);                      -- awprot
			lwhps2fpga_awvalid                    : out   std_logic;                                         -- awvalid
			lwhps2fpga_awready                    : in    std_logic                      := 'X';             -- awready
			lwhps2fpga_wdata                      : out   std_logic_vector(31 downto 0);                     -- wdata
			lwhps2fpga_wstrb                      : out   std_logic_vector(3 downto 0);                      -- wstrb
			lwhps2fpga_wlast                      : out   std_logic;                                         -- wlast
			lwhps2fpga_wvalid                     : out   std_logic;                                         -- wvalid
			lwhps2fpga_wready                     : in    std_logic                      := 'X';             -- wready
			lwhps2fpga_bid                        : in    std_logic_vector(3 downto 0)   := (others => 'X'); -- bid
			lwhps2fpga_bresp                      : in    std_logic_vector(1 downto 0)   := (others => 'X'); -- bresp
			lwhps2fpga_bvalid                     : in    std_logic                      := 'X';             -- bvalid
			lwhps2fpga_bready                     : out   std_logic;                                         -- bready
			lwhps2fpga_arid                       : out   std_logic_vector(3 downto 0);                      -- arid
			lwhps2fpga_araddr                     : out   std_logic_vector(28 downto 0);                     -- araddr
			lwhps2fpga_arlen                      : out   std_logic_vector(7 downto 0);                      -- arlen
			lwhps2fpga_arsize                     : out   std_logic_vector(2 downto 0);                      -- arsize
			lwhps2fpga_arburst                    : out   std_logic_vector(1 downto 0);                      -- arburst
			lwhps2fpga_arlock                     : out   std_logic;                                         -- arlock
			lwhps2fpga_arcache                    : out   std_logic_vector(3 downto 0);                      -- arcache
			lwhps2fpga_arprot                     : out   std_logic_vector(2 downto 0);                      -- arprot
			lwhps2fpga_arvalid                    : out   std_logic;                                         -- arvalid
			lwhps2fpga_arready                    : in    std_logic                      := 'X';             -- arready
			lwhps2fpga_rid                        : in    std_logic_vector(3 downto 0)   := (others => 'X'); -- rid
			lwhps2fpga_rdata                      : in    std_logic_vector(31 downto 0)  := (others => 'X'); -- rdata
			lwhps2fpga_rresp                      : in    std_logic_vector(1 downto 0)   := (others => 'X'); -- rresp
			lwhps2fpga_rlast                      : in    std_logic                      := 'X';             -- rlast
			lwhps2fpga_rvalid                     : in    std_logic                      := 'X';             -- rvalid
			lwhps2fpga_rready                     : out   std_logic;                                         -- rready
			h2f_warm_reset_handshake_reset_req    : out   std_logic;                                         -- reset_req
			h2f_warm_reset_handshake_reset_ack    : in    std_logic                      := 'X';             -- reset_ack
			hps_io_hps_osc_clk                    : in    std_logic                      := 'X';             -- hps_osc_clk
			hps_io_sdmmc_data0                    : inout std_logic                      := 'X';             -- sdmmc_data0
			hps_io_sdmmc_data1                    : inout std_logic                      := 'X';             -- sdmmc_data1
			hps_io_sdmmc_cclk                     : out   std_logic;                                         -- sdmmc_cclk
			hps_io_sdmmc_data2                    : inout std_logic                      := 'X';             -- sdmmc_data2
			hps_io_sdmmc_data3                    : inout std_logic                      := 'X';             -- sdmmc_data3
			hps_io_sdmmc_cmd                      : inout std_logic                      := 'X';             -- sdmmc_cmd
			hps_io_usb0_clk                       : in    std_logic                      := 'X';             -- usb0_clk
			hps_io_usb0_stp                       : out   std_logic;                                         -- usb0_stp
			hps_io_usb0_dir                       : in    std_logic                      := 'X';             -- usb0_dir
			hps_io_usb0_data0                     : inout std_logic                      := 'X';             -- usb0_data0
			hps_io_usb0_data1                     : inout std_logic                      := 'X';             -- usb0_data1
			hps_io_usb0_nxt                       : in    std_logic                      := 'X';             -- usb0_nxt
			hps_io_usb0_data2                     : inout std_logic                      := 'X';             -- usb0_data2
			hps_io_usb0_data3                     : inout std_logic                      := 'X';             -- usb0_data3
			hps_io_usb0_data4                     : inout std_logic                      := 'X';             -- usb0_data4
			hps_io_usb0_data5                     : inout std_logic                      := 'X';             -- usb0_data5
			hps_io_usb0_data6                     : inout std_logic                      := 'X';             -- usb0_data6
			hps_io_usb0_data7                     : inout std_logic                      := 'X';             -- usb0_data7
			hps_io_emac0_tx_clk                   : out   std_logic;                                         -- emac0_tx_clk
			hps_io_emac0_tx_ctl                   : out   std_logic;                                         -- emac0_tx_ctl
			hps_io_emac0_rx_clk                   : in    std_logic                      := 'X';             -- emac0_rx_clk
			hps_io_emac0_rx_ctl                   : in    std_logic                      := 'X';             -- emac0_rx_ctl
			hps_io_emac0_txd0                     : out   std_logic;                                         -- emac0_txd0
			hps_io_emac0_txd1                     : out   std_logic;                                         -- emac0_txd1
			hps_io_emac0_rxd0                     : in    std_logic                      := 'X';             -- emac0_rxd0
			hps_io_emac0_rxd1                     : in    std_logic                      := 'X';             -- emac0_rxd1
			hps_io_emac0_txd2                     : out   std_logic;                                         -- emac0_txd2
			hps_io_emac0_txd3                     : out   std_logic;                                         -- emac0_txd3
			hps_io_emac0_rxd2                     : in    std_logic                      := 'X';             -- emac0_rxd2
			hps_io_emac0_rxd3                     : in    std_logic                      := 'X';             -- emac0_rxd3
			hps_io_mdio0_mdio                     : inout std_logic                      := 'X';             -- mdio0_mdio
			hps_io_mdio0_mdc                      : out   std_logic;                                         -- mdio0_mdc
			hps_io_uart1_tx                       : out   std_logic;                                         -- uart1_tx
			hps_io_uart1_rx                       : in    std_logic                      := 'X';             -- uart1_rx
			hps_io_i2c1_sda                       : inout std_logic                      := 'X';             -- i2c1_sda
			hps_io_i2c1_scl                       : inout std_logic                      := 'X';             -- i2c1_scl
			hps_io_gpio28                         : inout std_logic                      := 'X';             -- gpio28
			hps_io_gpio34                         : inout std_logic                      := 'X';             -- gpio34
			hps_io_gpio40                         : inout std_logic                      := 'X';             -- gpio40
			hps_io_gpio41                         : inout std_logic                      := 'X';             -- gpio41
			f2h_irq1_in_irq                       : in    std_logic_vector(31 downto 0)  := (others => 'X'); -- irq
			f2h_irq0_in_irq                       : in    std_logic_vector(31 downto 0)  := (others => 'X'); -- irq
			f2sdram_clk_clk                       : in    std_logic                      := 'X';             -- clk
			f2sdram_rst_reset                     : in    std_logic                      := 'X';             -- reset
			f2sdram_araddr                        : in    std_logic_vector(31 downto 0)  := (others => 'X'); -- araddr
			f2sdram_arburst                       : in    std_logic_vector(1 downto 0)   := (others => 'X'); -- arburst
			f2sdram_arcache                       : in    std_logic_vector(3 downto 0)   := (others => 'X'); -- arcache
			f2sdram_arid                          : in    std_logic_vector(4 downto 0)   := (others => 'X'); -- arid
			f2sdram_arlen                         : in    std_logic_vector(7 downto 0)   := (others => 'X'); -- arlen
			f2sdram_arlock                        : in    std_logic                      := 'X';             -- arlock
			f2sdram_arprot                        : in    std_logic_vector(2 downto 0)   := (others => 'X'); -- arprot
			f2sdram_arqos                         : in    std_logic_vector(3 downto 0)   := (others => 'X'); -- arqos
			f2sdram_arready                       : out   std_logic;                                         -- arready
			f2sdram_arsize                        : in    std_logic_vector(2 downto 0)   := (others => 'X'); -- arsize
			f2sdram_arvalid                       : in    std_logic                      := 'X';             -- arvalid
			f2sdram_awaddr                        : in    std_logic_vector(31 downto 0)  := (others => 'X'); -- awaddr
			f2sdram_awburst                       : in    std_logic_vector(1 downto 0)   := (others => 'X'); -- awburst
			f2sdram_awcache                       : in    std_logic_vector(3 downto 0)   := (others => 'X'); -- awcache
			f2sdram_awid                          : in    std_logic_vector(4 downto 0)   := (others => 'X'); -- awid
			f2sdram_awlen                         : in    std_logic_vector(7 downto 0)   := (others => 'X'); -- awlen
			f2sdram_awlock                        : in    std_logic                      := 'X';             -- awlock
			f2sdram_awprot                        : in    std_logic_vector(2 downto 0)   := (others => 'X'); -- awprot
			f2sdram_awqos                         : in    std_logic_vector(3 downto 0)   := (others => 'X'); -- awqos
			f2sdram_awready                       : out   std_logic;                                         -- awready
			f2sdram_awsize                        : in    std_logic_vector(2 downto 0)   := (others => 'X'); -- awsize
			f2sdram_awvalid                       : in    std_logic                      := 'X';             -- awvalid
			f2sdram_bid                           : out   std_logic_vector(4 downto 0);                      -- bid
			f2sdram_bready                        : in    std_logic                      := 'X';             -- bready
			f2sdram_bresp                         : out   std_logic_vector(1 downto 0);                      -- bresp
			f2sdram_bvalid                        : out   std_logic;                                         -- bvalid
			f2sdram_rdata                         : out   std_logic_vector(255 downto 0);                    -- rdata
			f2sdram_rid                           : out   std_logic_vector(4 downto 0);                      -- rid
			f2sdram_rlast                         : out   std_logic;                                         -- rlast
			f2sdram_rready                        : in    std_logic                      := 'X';             -- rready
			f2sdram_rresp                         : out   std_logic_vector(1 downto 0);                      -- rresp
			f2sdram_rvalid                        : out   std_logic;                                         -- rvalid
			f2sdram_wdata                         : in    std_logic_vector(255 downto 0) := (others => 'X'); -- wdata
			f2sdram_wlast                         : in    std_logic                      := 'X';             -- wlast
			f2sdram_wready                        : out   std_logic;                                         -- wready
			f2sdram_wstrb                         : in    std_logic_vector(31 downto 0)  := (others => 'X'); -- wstrb
			f2sdram_wvalid                        : in    std_logic                      := 'X';             -- wvalid
			f2sdram_aruser                        : in    std_logic_vector(7 downto 0)   := (others => 'X'); -- aruser
			f2sdram_awuser                        : in    std_logic_vector(7 downto 0)   := (others => 'X'); -- awuser
			f2sdram_wuser                         : in    std_logic_vector(7 downto 0)   := (others => 'X'); -- wuser
			f2sdram_buser                         : out   std_logic_vector(7 downto 0);                      -- buser
			f2sdram_arregion                      : in    std_logic_vector(3 downto 0)   := (others => 'X'); -- arregion
			f2sdram_ruser                         : out   std_logic_vector(7 downto 0);                      -- ruser
			f2sdram_awregion                      : in    std_logic_vector(3 downto 0)   := (others => 'X'); -- awregion
			emif_hps_emif_mem_0_mem_cs            : out   std_logic_vector(0 downto 0);                      -- mem_cs
			emif_hps_emif_mem_0_mem_ca            : out   std_logic_vector(5 downto 0);                      -- mem_ca
			emif_hps_emif_mem_0_mem_cke           : out   std_logic_vector(0 downto 0);                      -- mem_cke
			emif_hps_emif_mem_0_mem_dq            : inout std_logic_vector(31 downto 0)  := (others => 'X'); -- mem_dq
			emif_hps_emif_mem_0_mem_dqs_t         : inout std_logic_vector(3 downto 0)   := (others => 'X'); -- mem_dqs_t
			emif_hps_emif_mem_0_mem_dqs_c         : inout std_logic_vector(3 downto 0)   := (others => 'X'); -- mem_dqs_c
			emif_hps_emif_mem_0_mem_dmi           : inout std_logic_vector(3 downto 0)   := (others => 'X'); -- mem_dmi
			emif_hps_emif_mem_ck_0_mem_ck_t       : out   std_logic_vector(0 downto 0);                      -- mem_ck_t
			emif_hps_emif_mem_ck_0_mem_ck_c       : out   std_logic_vector(0 downto 0);                      -- mem_ck_c
			emif_hps_emif_mem_reset_n_mem_reset_n : out   std_logic;                                         -- mem_reset_n
			emif_hps_emif_oct_0_oct_rzqin         : in    std_logic                      := 'X';             -- oct_rzqin
			emif_hps_emif_ref_clk_clk             : in    std_logic                      := 'X'              -- clk
		);
	end component hps_subsys;

	u0 : component hps_subsys
		port map (
			h2f_reset_reset                       => CONNECTED_TO_h2f_reset_reset,                       --                 h2f_reset.reset
			hps2fpga_clk_clk                      => CONNECTED_TO_hps2fpga_clk_clk,                      --              hps2fpga_clk.clk
			hps2fpga_rst_reset                    => CONNECTED_TO_hps2fpga_rst_reset,                    --              hps2fpga_rst.reset
			hps2fpga_awid                         => CONNECTED_TO_hps2fpga_awid,                         --                  hps2fpga.awid
			hps2fpga_awaddr                       => CONNECTED_TO_hps2fpga_awaddr,                       --                          .awaddr
			hps2fpga_awlen                        => CONNECTED_TO_hps2fpga_awlen,                        --                          .awlen
			hps2fpga_awsize                       => CONNECTED_TO_hps2fpga_awsize,                       --                          .awsize
			hps2fpga_awburst                      => CONNECTED_TO_hps2fpga_awburst,                      --                          .awburst
			hps2fpga_awlock                       => CONNECTED_TO_hps2fpga_awlock,                       --                          .awlock
			hps2fpga_awcache                      => CONNECTED_TO_hps2fpga_awcache,                      --                          .awcache
			hps2fpga_awprot                       => CONNECTED_TO_hps2fpga_awprot,                       --                          .awprot
			hps2fpga_awvalid                      => CONNECTED_TO_hps2fpga_awvalid,                      --                          .awvalid
			hps2fpga_awready                      => CONNECTED_TO_hps2fpga_awready,                      --                          .awready
			hps2fpga_wdata                        => CONNECTED_TO_hps2fpga_wdata,                        --                          .wdata
			hps2fpga_wstrb                        => CONNECTED_TO_hps2fpga_wstrb,                        --                          .wstrb
			hps2fpga_wlast                        => CONNECTED_TO_hps2fpga_wlast,                        --                          .wlast
			hps2fpga_wvalid                       => CONNECTED_TO_hps2fpga_wvalid,                       --                          .wvalid
			hps2fpga_wready                       => CONNECTED_TO_hps2fpga_wready,                       --                          .wready
			hps2fpga_bid                          => CONNECTED_TO_hps2fpga_bid,                          --                          .bid
			hps2fpga_bresp                        => CONNECTED_TO_hps2fpga_bresp,                        --                          .bresp
			hps2fpga_bvalid                       => CONNECTED_TO_hps2fpga_bvalid,                       --                          .bvalid
			hps2fpga_bready                       => CONNECTED_TO_hps2fpga_bready,                       --                          .bready
			hps2fpga_arid                         => CONNECTED_TO_hps2fpga_arid,                         --                          .arid
			hps2fpga_araddr                       => CONNECTED_TO_hps2fpga_araddr,                       --                          .araddr
			hps2fpga_arlen                        => CONNECTED_TO_hps2fpga_arlen,                        --                          .arlen
			hps2fpga_arsize                       => CONNECTED_TO_hps2fpga_arsize,                       --                          .arsize
			hps2fpga_arburst                      => CONNECTED_TO_hps2fpga_arburst,                      --                          .arburst
			hps2fpga_arlock                       => CONNECTED_TO_hps2fpga_arlock,                       --                          .arlock
			hps2fpga_arcache                      => CONNECTED_TO_hps2fpga_arcache,                      --                          .arcache
			hps2fpga_arprot                       => CONNECTED_TO_hps2fpga_arprot,                       --                          .arprot
			hps2fpga_arvalid                      => CONNECTED_TO_hps2fpga_arvalid,                      --                          .arvalid
			hps2fpga_arready                      => CONNECTED_TO_hps2fpga_arready,                      --                          .arready
			hps2fpga_rid                          => CONNECTED_TO_hps2fpga_rid,                          --                          .rid
			hps2fpga_rdata                        => CONNECTED_TO_hps2fpga_rdata,                        --                          .rdata
			hps2fpga_rresp                        => CONNECTED_TO_hps2fpga_rresp,                        --                          .rresp
			hps2fpga_rlast                        => CONNECTED_TO_hps2fpga_rlast,                        --                          .rlast
			hps2fpga_rvalid                       => CONNECTED_TO_hps2fpga_rvalid,                       --                          .rvalid
			hps2fpga_rready                       => CONNECTED_TO_hps2fpga_rready,                       --                          .rready
			lwhps2fpga_clk_clk                    => CONNECTED_TO_lwhps2fpga_clk_clk,                    --            lwhps2fpga_clk.clk
			lwhps2fpga_rst_reset                  => CONNECTED_TO_lwhps2fpga_rst_reset,                  --            lwhps2fpga_rst.reset
			lwhps2fpga_awid                       => CONNECTED_TO_lwhps2fpga_awid,                       --                lwhps2fpga.awid
			lwhps2fpga_awaddr                     => CONNECTED_TO_lwhps2fpga_awaddr,                     --                          .awaddr
			lwhps2fpga_awlen                      => CONNECTED_TO_lwhps2fpga_awlen,                      --                          .awlen
			lwhps2fpga_awsize                     => CONNECTED_TO_lwhps2fpga_awsize,                     --                          .awsize
			lwhps2fpga_awburst                    => CONNECTED_TO_lwhps2fpga_awburst,                    --                          .awburst
			lwhps2fpga_awlock                     => CONNECTED_TO_lwhps2fpga_awlock,                     --                          .awlock
			lwhps2fpga_awcache                    => CONNECTED_TO_lwhps2fpga_awcache,                    --                          .awcache
			lwhps2fpga_awprot                     => CONNECTED_TO_lwhps2fpga_awprot,                     --                          .awprot
			lwhps2fpga_awvalid                    => CONNECTED_TO_lwhps2fpga_awvalid,                    --                          .awvalid
			lwhps2fpga_awready                    => CONNECTED_TO_lwhps2fpga_awready,                    --                          .awready
			lwhps2fpga_wdata                      => CONNECTED_TO_lwhps2fpga_wdata,                      --                          .wdata
			lwhps2fpga_wstrb                      => CONNECTED_TO_lwhps2fpga_wstrb,                      --                          .wstrb
			lwhps2fpga_wlast                      => CONNECTED_TO_lwhps2fpga_wlast,                      --                          .wlast
			lwhps2fpga_wvalid                     => CONNECTED_TO_lwhps2fpga_wvalid,                     --                          .wvalid
			lwhps2fpga_wready                     => CONNECTED_TO_lwhps2fpga_wready,                     --                          .wready
			lwhps2fpga_bid                        => CONNECTED_TO_lwhps2fpga_bid,                        --                          .bid
			lwhps2fpga_bresp                      => CONNECTED_TO_lwhps2fpga_bresp,                      --                          .bresp
			lwhps2fpga_bvalid                     => CONNECTED_TO_lwhps2fpga_bvalid,                     --                          .bvalid
			lwhps2fpga_bready                     => CONNECTED_TO_lwhps2fpga_bready,                     --                          .bready
			lwhps2fpga_arid                       => CONNECTED_TO_lwhps2fpga_arid,                       --                          .arid
			lwhps2fpga_araddr                     => CONNECTED_TO_lwhps2fpga_araddr,                     --                          .araddr
			lwhps2fpga_arlen                      => CONNECTED_TO_lwhps2fpga_arlen,                      --                          .arlen
			lwhps2fpga_arsize                     => CONNECTED_TO_lwhps2fpga_arsize,                     --                          .arsize
			lwhps2fpga_arburst                    => CONNECTED_TO_lwhps2fpga_arburst,                    --                          .arburst
			lwhps2fpga_arlock                     => CONNECTED_TO_lwhps2fpga_arlock,                     --                          .arlock
			lwhps2fpga_arcache                    => CONNECTED_TO_lwhps2fpga_arcache,                    --                          .arcache
			lwhps2fpga_arprot                     => CONNECTED_TO_lwhps2fpga_arprot,                     --                          .arprot
			lwhps2fpga_arvalid                    => CONNECTED_TO_lwhps2fpga_arvalid,                    --                          .arvalid
			lwhps2fpga_arready                    => CONNECTED_TO_lwhps2fpga_arready,                    --                          .arready
			lwhps2fpga_rid                        => CONNECTED_TO_lwhps2fpga_rid,                        --                          .rid
			lwhps2fpga_rdata                      => CONNECTED_TO_lwhps2fpga_rdata,                      --                          .rdata
			lwhps2fpga_rresp                      => CONNECTED_TO_lwhps2fpga_rresp,                      --                          .rresp
			lwhps2fpga_rlast                      => CONNECTED_TO_lwhps2fpga_rlast,                      --                          .rlast
			lwhps2fpga_rvalid                     => CONNECTED_TO_lwhps2fpga_rvalid,                     --                          .rvalid
			lwhps2fpga_rready                     => CONNECTED_TO_lwhps2fpga_rready,                     --                          .rready
			h2f_warm_reset_handshake_reset_req    => CONNECTED_TO_h2f_warm_reset_handshake_reset_req,    --  h2f_warm_reset_handshake.reset_req
			h2f_warm_reset_handshake_reset_ack    => CONNECTED_TO_h2f_warm_reset_handshake_reset_ack,    --                          .reset_ack
			hps_io_hps_osc_clk                    => CONNECTED_TO_hps_io_hps_osc_clk,                    --                    hps_io.hps_osc_clk
			hps_io_sdmmc_data0                    => CONNECTED_TO_hps_io_sdmmc_data0,                    --                          .sdmmc_data0
			hps_io_sdmmc_data1                    => CONNECTED_TO_hps_io_sdmmc_data1,                    --                          .sdmmc_data1
			hps_io_sdmmc_cclk                     => CONNECTED_TO_hps_io_sdmmc_cclk,                     --                          .sdmmc_cclk
			hps_io_sdmmc_data2                    => CONNECTED_TO_hps_io_sdmmc_data2,                    --                          .sdmmc_data2
			hps_io_sdmmc_data3                    => CONNECTED_TO_hps_io_sdmmc_data3,                    --                          .sdmmc_data3
			hps_io_sdmmc_cmd                      => CONNECTED_TO_hps_io_sdmmc_cmd,                      --                          .sdmmc_cmd
			hps_io_usb0_clk                       => CONNECTED_TO_hps_io_usb0_clk,                       --                          .usb0_clk
			hps_io_usb0_stp                       => CONNECTED_TO_hps_io_usb0_stp,                       --                          .usb0_stp
			hps_io_usb0_dir                       => CONNECTED_TO_hps_io_usb0_dir,                       --                          .usb0_dir
			hps_io_usb0_data0                     => CONNECTED_TO_hps_io_usb0_data0,                     --                          .usb0_data0
			hps_io_usb0_data1                     => CONNECTED_TO_hps_io_usb0_data1,                     --                          .usb0_data1
			hps_io_usb0_nxt                       => CONNECTED_TO_hps_io_usb0_nxt,                       --                          .usb0_nxt
			hps_io_usb0_data2                     => CONNECTED_TO_hps_io_usb0_data2,                     --                          .usb0_data2
			hps_io_usb0_data3                     => CONNECTED_TO_hps_io_usb0_data3,                     --                          .usb0_data3
			hps_io_usb0_data4                     => CONNECTED_TO_hps_io_usb0_data4,                     --                          .usb0_data4
			hps_io_usb0_data5                     => CONNECTED_TO_hps_io_usb0_data5,                     --                          .usb0_data5
			hps_io_usb0_data6                     => CONNECTED_TO_hps_io_usb0_data6,                     --                          .usb0_data6
			hps_io_usb0_data7                     => CONNECTED_TO_hps_io_usb0_data7,                     --                          .usb0_data7
			hps_io_emac0_tx_clk                   => CONNECTED_TO_hps_io_emac0_tx_clk,                   --                          .emac0_tx_clk
			hps_io_emac0_tx_ctl                   => CONNECTED_TO_hps_io_emac0_tx_ctl,                   --                          .emac0_tx_ctl
			hps_io_emac0_rx_clk                   => CONNECTED_TO_hps_io_emac0_rx_clk,                   --                          .emac0_rx_clk
			hps_io_emac0_rx_ctl                   => CONNECTED_TO_hps_io_emac0_rx_ctl,                   --                          .emac0_rx_ctl
			hps_io_emac0_txd0                     => CONNECTED_TO_hps_io_emac0_txd0,                     --                          .emac0_txd0
			hps_io_emac0_txd1                     => CONNECTED_TO_hps_io_emac0_txd1,                     --                          .emac0_txd1
			hps_io_emac0_rxd0                     => CONNECTED_TO_hps_io_emac0_rxd0,                     --                          .emac0_rxd0
			hps_io_emac0_rxd1                     => CONNECTED_TO_hps_io_emac0_rxd1,                     --                          .emac0_rxd1
			hps_io_emac0_txd2                     => CONNECTED_TO_hps_io_emac0_txd2,                     --                          .emac0_txd2
			hps_io_emac0_txd3                     => CONNECTED_TO_hps_io_emac0_txd3,                     --                          .emac0_txd3
			hps_io_emac0_rxd2                     => CONNECTED_TO_hps_io_emac0_rxd2,                     --                          .emac0_rxd2
			hps_io_emac0_rxd3                     => CONNECTED_TO_hps_io_emac0_rxd3,                     --                          .emac0_rxd3
			hps_io_mdio0_mdio                     => CONNECTED_TO_hps_io_mdio0_mdio,                     --                          .mdio0_mdio
			hps_io_mdio0_mdc                      => CONNECTED_TO_hps_io_mdio0_mdc,                      --                          .mdio0_mdc
			hps_io_uart1_tx                       => CONNECTED_TO_hps_io_uart1_tx,                       --                          .uart1_tx
			hps_io_uart1_rx                       => CONNECTED_TO_hps_io_uart1_rx,                       --                          .uart1_rx
			hps_io_i2c1_sda                       => CONNECTED_TO_hps_io_i2c1_sda,                       --                          .i2c1_sda
			hps_io_i2c1_scl                       => CONNECTED_TO_hps_io_i2c1_scl,                       --                          .i2c1_scl
			hps_io_gpio28                         => CONNECTED_TO_hps_io_gpio28,                         --                          .gpio28
			hps_io_gpio34                         => CONNECTED_TO_hps_io_gpio34,                         --                          .gpio34
			hps_io_gpio40                         => CONNECTED_TO_hps_io_gpio40,                         --                          .gpio40
			hps_io_gpio41                         => CONNECTED_TO_hps_io_gpio41,                         --                          .gpio41
			f2h_irq1_in_irq                       => CONNECTED_TO_f2h_irq1_in_irq,                       --               f2h_irq1_in.irq
			f2h_irq0_in_irq                       => CONNECTED_TO_f2h_irq0_in_irq,                       --               f2h_irq0_in.irq
			f2sdram_clk_clk                       => CONNECTED_TO_f2sdram_clk_clk,                       --               f2sdram_clk.clk
			f2sdram_rst_reset                     => CONNECTED_TO_f2sdram_rst_reset,                     --               f2sdram_rst.reset
			f2sdram_araddr                        => CONNECTED_TO_f2sdram_araddr,                        --                   f2sdram.araddr
			f2sdram_arburst                       => CONNECTED_TO_f2sdram_arburst,                       --                          .arburst
			f2sdram_arcache                       => CONNECTED_TO_f2sdram_arcache,                       --                          .arcache
			f2sdram_arid                          => CONNECTED_TO_f2sdram_arid,                          --                          .arid
			f2sdram_arlen                         => CONNECTED_TO_f2sdram_arlen,                         --                          .arlen
			f2sdram_arlock                        => CONNECTED_TO_f2sdram_arlock,                        --                          .arlock
			f2sdram_arprot                        => CONNECTED_TO_f2sdram_arprot,                        --                          .arprot
			f2sdram_arqos                         => CONNECTED_TO_f2sdram_arqos,                         --                          .arqos
			f2sdram_arready                       => CONNECTED_TO_f2sdram_arready,                       --                          .arready
			f2sdram_arsize                        => CONNECTED_TO_f2sdram_arsize,                        --                          .arsize
			f2sdram_arvalid                       => CONNECTED_TO_f2sdram_arvalid,                       --                          .arvalid
			f2sdram_awaddr                        => CONNECTED_TO_f2sdram_awaddr,                        --                          .awaddr
			f2sdram_awburst                       => CONNECTED_TO_f2sdram_awburst,                       --                          .awburst
			f2sdram_awcache                       => CONNECTED_TO_f2sdram_awcache,                       --                          .awcache
			f2sdram_awid                          => CONNECTED_TO_f2sdram_awid,                          --                          .awid
			f2sdram_awlen                         => CONNECTED_TO_f2sdram_awlen,                         --                          .awlen
			f2sdram_awlock                        => CONNECTED_TO_f2sdram_awlock,                        --                          .awlock
			f2sdram_awprot                        => CONNECTED_TO_f2sdram_awprot,                        --                          .awprot
			f2sdram_awqos                         => CONNECTED_TO_f2sdram_awqos,                         --                          .awqos
			f2sdram_awready                       => CONNECTED_TO_f2sdram_awready,                       --                          .awready
			f2sdram_awsize                        => CONNECTED_TO_f2sdram_awsize,                        --                          .awsize
			f2sdram_awvalid                       => CONNECTED_TO_f2sdram_awvalid,                       --                          .awvalid
			f2sdram_bid                           => CONNECTED_TO_f2sdram_bid,                           --                          .bid
			f2sdram_bready                        => CONNECTED_TO_f2sdram_bready,                        --                          .bready
			f2sdram_bresp                         => CONNECTED_TO_f2sdram_bresp,                         --                          .bresp
			f2sdram_bvalid                        => CONNECTED_TO_f2sdram_bvalid,                        --                          .bvalid
			f2sdram_rdata                         => CONNECTED_TO_f2sdram_rdata,                         --                          .rdata
			f2sdram_rid                           => CONNECTED_TO_f2sdram_rid,                           --                          .rid
			f2sdram_rlast                         => CONNECTED_TO_f2sdram_rlast,                         --                          .rlast
			f2sdram_rready                        => CONNECTED_TO_f2sdram_rready,                        --                          .rready
			f2sdram_rresp                         => CONNECTED_TO_f2sdram_rresp,                         --                          .rresp
			f2sdram_rvalid                        => CONNECTED_TO_f2sdram_rvalid,                        --                          .rvalid
			f2sdram_wdata                         => CONNECTED_TO_f2sdram_wdata,                         --                          .wdata
			f2sdram_wlast                         => CONNECTED_TO_f2sdram_wlast,                         --                          .wlast
			f2sdram_wready                        => CONNECTED_TO_f2sdram_wready,                        --                          .wready
			f2sdram_wstrb                         => CONNECTED_TO_f2sdram_wstrb,                         --                          .wstrb
			f2sdram_wvalid                        => CONNECTED_TO_f2sdram_wvalid,                        --                          .wvalid
			f2sdram_aruser                        => CONNECTED_TO_f2sdram_aruser,                        --                          .aruser
			f2sdram_awuser                        => CONNECTED_TO_f2sdram_awuser,                        --                          .awuser
			f2sdram_wuser                         => CONNECTED_TO_f2sdram_wuser,                         --                          .wuser
			f2sdram_buser                         => CONNECTED_TO_f2sdram_buser,                         --                          .buser
			f2sdram_arregion                      => CONNECTED_TO_f2sdram_arregion,                      --                          .arregion
			f2sdram_ruser                         => CONNECTED_TO_f2sdram_ruser,                         --                          .ruser
			f2sdram_awregion                      => CONNECTED_TO_f2sdram_awregion,                      --                          .awregion
			emif_hps_emif_mem_0_mem_cs            => CONNECTED_TO_emif_hps_emif_mem_0_mem_cs,            --       emif_hps_emif_mem_0.mem_cs
			emif_hps_emif_mem_0_mem_ca            => CONNECTED_TO_emif_hps_emif_mem_0_mem_ca,            --                          .mem_ca
			emif_hps_emif_mem_0_mem_cke           => CONNECTED_TO_emif_hps_emif_mem_0_mem_cke,           --                          .mem_cke
			emif_hps_emif_mem_0_mem_dq            => CONNECTED_TO_emif_hps_emif_mem_0_mem_dq,            --                          .mem_dq
			emif_hps_emif_mem_0_mem_dqs_t         => CONNECTED_TO_emif_hps_emif_mem_0_mem_dqs_t,         --                          .mem_dqs_t
			emif_hps_emif_mem_0_mem_dqs_c         => CONNECTED_TO_emif_hps_emif_mem_0_mem_dqs_c,         --                          .mem_dqs_c
			emif_hps_emif_mem_0_mem_dmi           => CONNECTED_TO_emif_hps_emif_mem_0_mem_dmi,           --                          .mem_dmi
			emif_hps_emif_mem_ck_0_mem_ck_t       => CONNECTED_TO_emif_hps_emif_mem_ck_0_mem_ck_t,       --    emif_hps_emif_mem_ck_0.mem_ck_t
			emif_hps_emif_mem_ck_0_mem_ck_c       => CONNECTED_TO_emif_hps_emif_mem_ck_0_mem_ck_c,       --                          .mem_ck_c
			emif_hps_emif_mem_reset_n_mem_reset_n => CONNECTED_TO_emif_hps_emif_mem_reset_n_mem_reset_n, -- emif_hps_emif_mem_reset_n.mem_reset_n
			emif_hps_emif_oct_0_oct_rzqin         => CONNECTED_TO_emif_hps_emif_oct_0_oct_rzqin,         --       emif_hps_emif_oct_0.oct_rzqin
			emif_hps_emif_ref_clk_clk             => CONNECTED_TO_emif_hps_emif_ref_clk_clk              --     emif_hps_emif_ref_clk.clk
		);

