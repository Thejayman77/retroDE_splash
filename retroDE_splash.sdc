# ============================================================================
# RetroDE Splash Core - Timing Constraints
# ============================================================================
# Derived from ao486 SDC, stripped to just the clock domains splash uses:
#   - sys_pll outclk0 (148.5 MHz, sys_clk)
#   - sys_pll outclk1 (74.25 MHz, vid_clk source via glitchless mux)
#   - audio_pll outclk0 (12.288 MHz, audio_mclk)
#   - HPS internal clocks (from qsys_top)
# No EMIF, no ao486_pll, no cpu_clk_pll.
# ============================================================================

set_time_format -unit ns -decimal_places 3
derive_clock_uncertainty

# ============================================================================
# Reset synchronizers — async assert, synchronous deassert
# ============================================================================
set_false_path -to [get_registers -nowarn {sys_rst_sync[0]}]
set_false_path -to [get_registers -nowarn {vid_rst_sync[0]}]
set_false_path -to [get_registers -nowarn {aud_rst_sync[0]}]
set_false_path -to [get_registers -nowarn {i2c_rst_sync[0]}]
set_false_path -to [get_registers -nowarn {clk50_rst_sync[0]}]

# HDMI I2C block uses a slow fabric-generated clock
set_false_path -from [get_registers -nowarn {u_hdmi_i2c|*}]
set_false_path -to   [get_registers -nowarn {u_hdmi_i2c|*}]

# FPGA IO false paths
set_false_path -from [get_ports {KEY[*]}]
set_false_path -from [get_ports {SW[*]}]
set_false_path -to   [get_ports {LED[*]}]
set_false_path -from [get_ports {HDMI_I2C_SDA}]

# DS2 wired controller — slow SPI outputs, async input via 2-FF synchronizer
set_false_path -to [get_ports {GPIO_0_DS2_CLK GPIO_0_DS2_CMD GPIO_0_DS2_ATTN}]
set_false_path -to [get_registers {u_ds2|ds2_data_sync[0]}]

# Audio I2S outputs relative to forwarded MCLK
set_output_delay -clock {u_audio_pll|iopll_0_outclk0} -reference_pin [get_ports {HDMI_MCLK}] -max 3.0 [get_ports {HDMI_SCLK HDMI_LRCLK HDMI_I2S}]
set_output_delay -clock {u_audio_pll|iopll_0_outclk0} -reference_pin [get_ports {HDMI_MCLK}] -min -1.0 [get_ports {HDMI_SCLK HDMI_LRCLK HDMI_I2S}]

# ============================================================================
# Video clock domain (vid_clk from glitchless mux)
# ============================================================================
# vid_clk is muxed from outclk0 (148.5 MHz) or outclk1 (74.25 MHz).
# sys_clk is always outclk0. All cross-domain paths between sys_clk and
# vid_clk (when on outclk1) go through explicit CDC synchronizers in RTL.
set_false_path -from [get_clocks {u_sys_pll|iopll_0_outclk0}] -to [get_clocks {u_sys_pll|iopll_0_outclk1}]
set_false_path -from [get_clocks {u_sys_pll|iopll_0_outclk1}] -to [get_clocks {u_sys_pll|iopll_0_outclk0}]

# ============================================================================
# Mode switch sequencer CDC synchronizer endpoints
# ============================================================================
# sys_clk → CLOCK2_50: bridge video mode register → mode switch FSM
set_false_path -to [get_registers -nowarn {vmode_sync1[*]}]
# CLOCK2_50 → vid_clk: mode switch reload toggle
set_false_path -to [get_registers -nowarn {msw_reload_sync[0]}]
# CLOCK2_50 → vid_clk: output_mode → mode config LUT
set_false_path -to [get_registers -nowarn {output_mode_vid1[*]}]

# HDMI outputs — false path since HDMI_TX_CLK is the forwarded vid_clk
set_false_path -to [get_ports {HDMI_TX_D[*] HDMI_TX_DE HDMI_TX_HS HDMI_TX_VS}]

# Forwarded clocks are outputs, not data
set_false_path -to [get_ports {HDMI_TX_CLK}]
set_false_path -to [get_ports {HDMI_MCLK}]

# ============================================================================
# OSD CDC synchronizers (sys_clk → vid_clk)
# ============================================================================
# Register names must match the RTL in retroDE_splash.sv exactly.
set_false_path -to [get_registers -nowarn {osd_active_sync_vid_0}]
set_false_path -to [get_registers -nowarn {cursor_row_sync_vid_0_r[*]}]
set_false_path -to [get_registers -nowarn {osd_cfg0_sync_vid_0[*]}]
set_false_path -to [get_registers -nowarn {osd_cfg1_sync_vid_0[*]}]

# Background color CDC (sys_clk → vid_clk)
set_false_path -to [get_registers -nowarn {bg_color_vid1[*]}]

# CDC: hdmi_ready, pll_locked (top-level 2-stage syncs, NOT inside bridge)
set_false_path -to [get_registers -nowarn {hdmi_ready_sync_r[0]}]
set_false_path -to [get_registers -nowarn {pll_locked_sync_r[0]}]
set_false_path -to [get_registers -nowarn {hdmi_int_sync_r[0]}]

# ============================================================================
# Clock groups — fabric PLLs are asynchronous to each other
# ============================================================================
set_clock_groups -asynchronous \
    -group [get_clocks {u_sys_pll|iopll_0_outclk0 \
                        u_sys_pll|iopll_0_refclk \
                        u_sys_pll|iopll_0_m_cnt_clk \
                        u_sys_pll|iopll_0_n_cnt_clk \
                        u_sys_pll|iopll_0|tennm_ph2_iopll|ref_clk0}] \
    -group [get_clocks {u_audio_pll|iopll_0_outclk0 \
                        u_audio_pll|iopll_0_m_cnt_clk \
                        u_audio_pll|iopll_0_n_cnt_clk \
                        u_audio_pll|iopll_0|tennm_ph2_iopll|ref_clk0}]

# HPS clocks — async to all fabric PLLs
set hps_clk_names {hps_internal_osc l4_main_clk_src l4_mp_clk_src l4_sp_clk_src l4_sys_free_clk cs_at_clk cs_pdbg_clk cs_trace_clk_src hps_pll_c2_clk_src hps_pll_c2_clk}
set hps_clks_found [get_clocks -nowarn $hps_clk_names]
if {[get_collection_size $hps_clks_found] > 0} {
    set_clock_groups -asynchronous \
        -group $hps_clks_found \
        -group [get_clocks {u_sys_pll|iopll_0_outclk0}] \
        -group [get_clocks {u_audio_pll|iopll_0_outclk0}]
}

# Glitchless clock mux synchronizer false paths
set_false_path -to [get_registers -nowarn {u_vid_clkmux|u_sync*|din_s1}]
set_false_path -to [get_registers -nowarn {u_vid_clkmux|dly*}]
