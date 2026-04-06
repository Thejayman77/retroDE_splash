# Phase B — Splash Core RTL Implementation Plan

**Status:** In progress
**Date:** 2026-04-05

---

## Architecture

Splash = ao486 top-level shell stripped of everything except the video+OSD+audio+HDMI pipeline, with:
- A new `splash_hps_bridge.sv` modeled on `nes_hps_bridge.sv` (common ABI v1.0, OSD at 0x100)
- A simple pixel generator replacing the ao486 framebuffer (solid configurable background color)
- No CPU, no DDR, no EMIF, no ROM staging, no PS/2 FIFOs, no f2sdram traffic

Rides the shared `../retroDE/qsys_top.qsys` + `hps_subsys` + `peripheral_subsys` (same as Atari/NES/GB).

---

## Module inventory (what stays, what goes)

### KEEP from ao486 (copy into splash top)
- `sys_pll` — 148.5 MHz (sys_clk) + 74.25 MHz (720p source)
- `glitchless_clkmux` — vid_clk mux: sel=0→1080p, sel=1→720p
- `audio_pll` — 12.288 MHz audio master clock
- `i2s_tx` — I2S serializer (outputs silence for now)
- `video_timing` — parameterized timing gen, reload on mode change
- `osd_menu_fsm` — joypad navigation FSM (sys_clk domain)
- `osd_overlay` — tile renderer (vid_clk domain, configurable scale from ao486's version)
- `osd_font_rom` + `cp437_8x8.mem` — font ROM
- Dual-clock tile BRAM (sys_clk write, vid_clk read)
- CDC pipeline (osd_active, cursor_row, cfg0, cfg1: sys_clk → vid_clk)
- `I2C_HDMI_Config` — ADV7513 I2C setup
- `debounce` — KEY button debouncer
- `qsys_top` instantiation (h2f AXI, resets, PIOs, HPS IO)
- Video mode switch FSM (CLOCK2_50 domain, drives vid_clk_sel + timing reload)
- HDMI output registers (2-stage pipeline near pads)

### STRIP (ao486-specific, not needed)
- `ao486_pll`, `cpu_clk_pll`, `u_cpu_clkmux` — CPU clocking
- `system.v` (ao486 SoC) — entire CPU + peripherals
- `ddram_axi_bridge`, `emif_axi_mux`, `axi_fb_arbiter` — DDR plumbing
- `EMIF_Qsys` (`u_emif_lpddr4b`) — FPGA-side LPDDR4B
- `lpddr4b_loader` — BIOS loader
- `ao486_video_source`, `video_backend` — framebuffer read/write pipeline
- All PS/2 async FIFOs + ps2_device instances
- `cpu_speed_ctrl`, `ide_mgmt_cdc`, `ao486_memory_frontend`, `ao486_memory_service`
- `pll_reconfig_fsm`, `f2sdram_idle_master`

### NEW for splash
- `splash_hps_bridge.sv` — common ABI v1.0, modeled on nes_hps_bridge.sv
  - 0x000–0x00F: Identity (CORE_ID=0x53504C41 "SPLA", ABI_VERSION=0x00000100)
  - 0x010–0x01F: Control + Pulse (minimal — reset, rom_loaded stub, pause stub)
  - 0x020–0x03F: Splash-specific config (0x020 = BG_COLOR [23:0])
  - 0x040–0x05F: Input (P1, P2, P1_RAW — written by retrodesd via osd_input)
  - 0x060–0x07F: Video/HDMI status (hdmi_ready, pll_locked)
  - 0x100–0x11F: OSD registers (common ABI, same as NES)
  - 0x1000–0x1FFF: Tile RAM (2048 × 16-bit cells)
  - 0x300–0x33F: Diagnostics (PS/2 loopback queue — future FPGA-side consumer)
  - No ROM staging window (0x100000+), no save RAM (0x80000+), no savestates (0x200+)
- Splash pixel generator — combinational: outputs `bg_color[23:0]` when DE is active, 0 otherwise. Feeds into osd_overlay as the "video source."

---

## Qsys / IP strategy

Reference shared infrastructure from `../retroDE/` (same as Atari/GB):
- `QSYS_FILE ../retroDE/qsys_top.qsys`
- `QSYS_FILE ../retroDE/hps_subsys/hps_subsys.qsys`
- `QSYS_FILE ../retroDE/peripheral_subsys/peripheral_subsys.qsys`
- `IP_FILE ../retroDE/ip/qsys_top/clk_100.ip`
- `IP_FILE ../retroDE/ip/qsys_top/rst_in.ip`
- `IP_FILE ../retroDE/ip/qsys_top/user_rst_clkgate_0.ip`
- `IP_FILE ../retroDE/hps_subsys/ip/hps_subsys/agilex_hps.ip`
- `IP_FILE ../retroDE/hps_subsys/ip/qsys_top/emif_io96b_hps.ip`
- Peripheral subsys IPs (sysid, led_pio, button_pio, dipsw_pio, etc.)

PLL IPs — reference ao486's copies (they're identical to shared, just already generated):
- `IP_FILE ../retroDE_ao486/ip/sys_pll.ip` — 148.5 + 74.25 MHz
- `IP_FILE ../retroDE_ao486/ip/audio_pll.ip` — 12.288 MHz

Shared RTL (instantiate from ../retroDE_ao486/rtl/shared/):
- `osd_overlay.sv` (the configurable-scale version with cursor column guard)
- `osd_font_rom.sv` + `cp437_8x8.mem`
- `osd_menu_fsm.sv` (the version with scroll outputs)
- `video_timing.sv`
- `i2s_tx.sv`
- `I2C_Controller.v` + `I2C_HDMI_Config.v`
- `video_backend.sv` — NOT used, strip

The `glitchless_clkmux` is a vendor primitive instantiation (tennm_glitchless_clkmux), not a separate file — it's inline in the top-level.

---

## Video pipeline for splash

```
sys_pll → 148.5 MHz (sys_clk)
         → 74.25 MHz (sys_clk_720p)
              ↓
glitchless_clkmux (sel from mode switch FSM)
              ↓
         vid_clk (148.5 or 74.25 MHz)
              ↓
video_timing (parameterized H/V from mode LUT)
    → vid_de, vid_hsync, vid_vsync, pixel_x, pixel_y
              ↓
splash pixel gen (combinational):
    vid_r/g/b = vid_de ? bg_color[23:0] : 24'd0
              ↓
osd_overlay (vid_clk, configurable scale)
    composites OSD tiles over solid background
              ↓
HDMI output regs (2-stage near pads)
    → HDMI_TX_D/DE/HS/VS/CLK
```

Background color register: 24-bit RGB at bridge offset 0x020. Default at reset: 0x001428 (dark navy). HPS writes it; takes effect next pixel. Contrast enforcement (luminance clamp) happens in the bridge's register write path — cap L at 180/255, scale all channels down preserving hue if exceeded.

---

## File structure

```
retroDE_splash/
├── retroDE_splash.qpf
├── retroDE_splash.qsf
├── retroDE_splash.sdc
├── retroDE_splash.sv         # top-level
├── rtl/
│   └── splash_hps_bridge.sv  # common ABI bridge
├── output_files/
├── compile_splash.sh
├── README.md
└── docs/
    ├── phase_a_audit.md
    └── phase_b_plan.md
```

Shared RTL files are referenced via relative paths in the QSF (SOURCE_FILE assignments pointing to `../retroDE_ao486/rtl/shared/` and `../retroDE/rtl/`).

---

## SDC strategy

Based on ao486's SDC, stripped to just the clocks splash uses:
- sys_pll outclk0 (148.5 MHz) and outclk1 (74.25 MHz)
- audio_pll outclk0 (12.288 MHz)
- HPS internal clocks (from qsys_top)
- False paths: sys_clk ↔ vid_clk CDC synchronizers, HDMI outputs, HPS↔fabric
- Clock groups: sys_pll outputs, audio_pll, HPS clocks all async to each other
- No EMIF, no ao486_pll, no cpu_clk_pll references

---

## f2sdram handling

Idle it (same as ao486). The shared qsys_top exports f2sdram AXI signals; splash ties them all to inactive (awvalid=0, wvalid=0, arvalid=0, bready=1, rready=1).

---

## Implementation order

1. Project skeleton: qpf, qsf, sdc, compile script
2. splash_hps_bridge.sv (modeled on nes_hps_bridge.sv, stripped)
3. retroDE_splash.sv top-level (strip ao486.sv, wire splash pipeline)
4. Review checkpoint → Codex
5. First compile attempt
