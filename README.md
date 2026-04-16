# retroDE Splash

Splash is the platform chassis of the retroDE project — the always-loaded
"main core" that boots the DE25-Nano, brings up HDMI / audio / OSD / input,
and runs `retrodesd`, the userspace supervisor that loads and switches
between game cores (NES, ao486, CoCo2, GB, Atari 2600, etc.).

Every retroDE core builds against the platform shell defined here:
top-level board RTL, clocking, HPS bridge ABI, OSD framework, and the
input pipeline. Splash itself has no CPU, no DDR, no game logic — it
exists to render the supervisor menu, hold the FPGA in a known state, and
hand off to whichever core the user picks.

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
├── qsys/                          Platform Designer subsystems
│   ├── qsys_top.qsys              top-level interconnect
│   ├── hps_subsys/                HPS + EMIF + AXI bridges
│   └── peripheral_subsys/         on-chip peripherals
├── software/                      HPS-side userspace
│   ├── retrodesd.c                supervisor daemon
│   ├── coremgr.c                  generic ROM core manager
│   ├── *_backend.c, *_osd.c       per-core session backends
│   ├── input_daemon.c, *_thread.c evdev → bridge input pipeline
│   └── ...
├── compile_splash.sh              one-shot Quartus build wrapper
├── post_flow.tcl                  RBF generation hook
├── LICENSE                        GPLv3 (combined work)
├── LICENSES/MIT.txt               MIT text for dual-hat files
└── CREDITS.md                     attribution + third-party notes
```

## Build

```bash
./compile_splash.sh
```

Produces `output_files/retroDE_splash.rbf` (partial reconfig bitstream).
Deploy is handled separately by the user's HPS-side flashing tooling — see
the wider retroDE project for the multi-core load/swap mechanism.

## License

The combined work is distributed under **GPLv3** (see `LICENSE`).
Selected files are dual-hatted under MIT or MIT-0 — those carry an
explicit `SPDX-License-Identifier:` header. Vendor-derived files
(Terasic, Intel/Altera) retain their upstream notices and licenses; see
`CREDITS.md` for the full attribution.

## Status

Work in progress. Splash boots, drives HDMI, runs the OSD and the
supervisor menu, and hands off cleanly to NES, CoCo2, ao486, GB, and
Atari 2600 cores. Documentation, packaging, and contributor guidelines
will follow as the project firms up.
