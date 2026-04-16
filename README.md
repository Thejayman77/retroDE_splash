# retroDE Splash

Splash is the platform chassis of the [retroDE](https://github.com/Thejayman77/retroDE)
project — the always-loaded "main core" that boots the DE25-Nano, brings
up HDMI / audio / OSD / input, and runs `retrodesd`, the userspace
supervisor that loads and switches between game cores (NES, ao486,
CoCo2, GB, Atari 2600, etc.).

Every retroDE core builds against the platform shell defined here:
top-level board RTL, clocking, HPS bridge ABI, OSD framework, and the
input pipeline. Splash itself has no CPU, no DDR, no game logic — it
exists to render the supervisor menu, hold the FPGA in a known state,
and hand off to whichever core the user picks.

> **First time here?** Read the umbrella project's
> [SETUP.md](https://github.com/Thejayman77/retroDE/blob/main/SETUP.md)
> first — hardware, Quartus install, board flashing, file layout. Then
> [BUILDING.md](https://github.com/Thejayman77/retroDE/blob/main/BUILDING.md)
> for the per-core build flow.

## Hardware target

- **Board:** Terasic DE25-Nano (Agilex 5 SoC + LPDDR4 + SDRAM)
- **Toolchain:** Intel Quartus Prime Pro 26.1
- **HPS:** Linux on the Cortex-A55 cores, SD-card image based on
  Terasic's reference rootfs

## Repository layout

```
retroDE_splash/
├── retroDE_splash.sv              top-level board RTL
├── retroDE_splash.qsf / .sdc      pin assignments + timing constraints
├── rtl/
│   ├── splash_hps_bridge.sv       AXI4 slave (Common ABI v1.0)
│   └── platform/                  shared platform RTL
│       ├── I2C_Controller.v       clean-room MIT I2C master
│       ├── I2C_HDMI_Config.v      ADV7513 config (Terasic-derived)
│       ├── ds2_controller.sv      DualShock 2 wired interface
│       ├── osd_*.sv               OSD overlay / font / menu FSM
│       ├── i2s_tx.sv              I2S audio
│       ├── sdram_ctrl.sv          SDRAM controller
│       ├── video_timing.sv        runtime-configurable video timing
│       ├── glitchless_clkmux.sv   4:1 clock mux (Intel-derived)
│       └── debounce.v             button debounce (Altera MIT-0)
├── ip/                            Quartus IP catalog (PLLs, etc.)
├── hps_subsys/                    HPS + EMIF + AXI bridge subsystem
├── peripheral_subsys/             on-chip peripherals (LED/button/sysid)
├── qsys_top/                      top-level Platform Designer interconnect
├── software/                      HPS-side userspace
│   ├── retrodesd.c                supervisor daemon
│   ├── coremgr.c                  generic ROM core manager
│   ├── *_backend.c, *_osd.c       per-core session backends
│   ├── input_daemon.c, *_thread.c evdev → bridge input pipeline
│   └── u-boot/spl/                pre-built U-Boot SPL (GPLv2, from Terasic GHRD)
├── docs/
│   └── platform_abi.md            FPGA↔HPS register contract reference
├── compile_splash.sh              one-shot Quartus build wrapper
├── post_flow.tcl                  RBF + JIC generation hook
├── LICENSE                        GPLv3 (combined work)
├── LICENSES/                      MIT, MIT-0, GPL-2.0 license texts
└── CREDITS.md                     attribution + third-party notes
```

## Build

```bash
./compile_splash.sh
```

Build time: roughly 6–8 minutes on a modern machine. Splash is one of
the smaller cores. Outputs land in `output_files/`:

- `retroDE_splash.core.rbf` — runtime FPGA fabric (deploy this)
- `retroDE_splash_hps.hps.jic` — one-time QSPI flash image (see umbrella SETUP.md)
- `retroDE_splash.hps.rbf` — HPS-merged RBF (rarely needed)

## Manifest entry

Add this section to `~/cores/manifest.cfg` on your DE25 to register
splash with `retrodesd`:

```ini
[splash]
name=Splash (Main Menu)
rbf=/home/terasic/cores/retroDE_splash.core.rbf
backend=splash
core_id=0x53504C41          # "SPLA" — splash bridge identity
min_abi=0x00000100          # ABI v1.0
```

Splash should be the first entry in your manifest — `retrodesd` falls
back to `[splash]` when no other core is loaded, and uses it as the OSD
canvas for the supervisor menu.

See the [umbrella SETUP.md](https://github.com/Thejayman77/retroDE/blob/main/SETUP.md#manifestcfg)
for the full list of manifest options.

## License

The combined work is distributed under **GPLv3** (see `LICENSE`).

Per-file licensing:
- **GPLv3** — all original retroDE RTL and software (SPDX-tagged)
- **MIT** — `rtl/platform/I2C_Controller.v` (clean-room implementation)
- **MIT-0** — `rtl/platform/debounce.v`, `rtl/platform/glitchless_clkmux.sv`
  (Altera/Intel-derived)
- **Terasic Reference Design license** — `rtl/platform/I2C_HDMI_Config.v`
  (vendor-derived, redistributed per Terasic's grant for use on Terasic boards)
- **GPLv2** — `software/u-boot/spl/u-boot-spl-dtb.hex` (Terasic GHRD
  redistribution; corresponding source: [altera-opensource/u-boot-socfpga](https://github.com/altera-opensource/u-boot-socfpga))

See [CREDITS.md](CREDITS.md) for full attribution.

## Status

Working on real hardware. Splash boots, drives HDMI, runs the OSD and
the supervisor menu, and hands off cleanly to NES, CoCo2, ao486, GB,
and Atari 2600 cores. Documentation, packaging, and contributor
guidelines will firm up over time.
