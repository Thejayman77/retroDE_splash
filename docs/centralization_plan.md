# Centralization Plan — retroDE Platform Consolidation (v2)

**Status:** Planning (post-Codex-audit revision)
**Date:** 2026-04-06

---

## Goal

Make `retroDE_splash/` the single central platform project that owns all
shared infrastructure. Every emulation core becomes a self-contained
satellite. `retroDE/` is deleted once empty.

---

## Pre-migration inventory

Full dependency audit of everything in `retroDE/` consumed by other projects:

### Shared RTL (retroDE/rtl/)
| File | Consumed by |
|------|------------|
| video_timing.sv (OLD parameterized) | a2600, coco2, gb (via QSF) |
| i2s_tx.sv | a2600, coco2 (via QSF) |
| I2C_HDMI_Config.v | a2600, coco2 (via QSF) |
| I2C_Controller.v | a2600, coco2 (via QSF) |
| sdram_ctrl.sv | gb (via QSF); coco2 has local copy |
| osd_overlay.sv (OLD fixed-scale) | NES top (retroDE.sv) uses it directly |
| osd_menu_fsm.sv (OLD no-scroll) | NES top uses it directly |
| osd_font_rom.sv + cp437_8x8.mem | NES top uses it directly |

### Shared RTL local copies in satellite cores
| Core | Local OSD copies (old versions) |
|------|-------------------------------|
| Atari2600 | rtl/osd_overlay.sv, rtl/osd_menu_fsm.sv, rtl/osd_font_rom.sv |
| GB | rtl/osd_overlay.sv, rtl/osd_menu_fsm.sv, rtl/osd_font_rom.sv |
| coco2 | none (different display path) |

### Shared IP (retroDE/ip/)
| File | Consumed by |
|------|------------|
| sys_pll.ip | a2600, coco2, gb (via QSF) |
| audio_pll.ip | a2600, coco2, gb (via QSF) |
| pll.ip (fixed pixel PLL) | a2600 only |

### Shared Qsys (retroDE/)
| Path | Consumed by |
|------|------------|
| qsys_top.qsys | a2600, coco2, gb, splash |
| hps_subsys/ (full tree) | a2600, coco2, gb, splash |
| peripheral_subsys/ (full tree) | a2600, coco2, gb, splash |
| ip/qsys_top/clk_100.ip | a2600, coco2, gb, splash |
| ip/qsys_top/rst_in.ip | a2600, coco2, gb, splash |
| ip/qsys_top/user_rst_clkgate_0.ip | a2600, coco2, gb, splash |
| ip/qsys_top/ext_hps_f2sdram_master.ip | a2600, coco2, gb, splash |

### Shared misc (retroDE/)
| Path | Consumed by |
|------|------------|
| custom_ip/debounce/debounce.v | a2600, coco2, gb, splash |

### Build/runtime assets (retroDE/software/)
| Path | Consumed by |
|------|------------|
| software/u-boot/spl/u-boot-spl-dtb.hex | ALL cores via compile scripts + post_flow.tcl |
| software/ (all .c/.h files) | retrodesd build |

### ao486-specific cross-references (retroDE_ao486/)
| Path | Consumed by |
|------|------------|
| rtl/shared/osd_overlay.sv (CURRENT) | splash |
| rtl/shared/osd_menu_fsm.sv (CURRENT) | splash |
| rtl/shared/video_timing.sv (CURRENT) | splash |
| rtl/shared/osd_font_rom.sv | splash |
| rtl/shared/i2s_tx.sv | splash |
| rtl/shared/I2C_HDMI_Config.v | splash |
| rtl/shared/I2C_Controller.v | splash |
| rtl/shared/cp437_8x8.mem | splash (symlink) |
| rtl/ao486/glitchless_clkmux.sv | splash |
| ip/sys_pll.ip | splash |
| ip/audio_pll.ip | splash |

---

## Target layout

```
retroDE_splash/                  ← THE platform + splash core
  retroDE_splash.sv
  rtl/
    platform/                    ← canonical shared RTL
      osd_overlay.sv             (from ao486, configurable scale + cursor fix)
      osd_menu_fsm.sv            (from ao486, with scroll outputs)
      video_timing.sv            (from ao486, runtime-selectable)
      osd_font_rom.sv            (from ao486)
      i2s_tx.sv                  (from ao486)
      I2C_HDMI_Config.v          (from ao486)
      I2C_Controller.v           (from ao486)
      cp437_8x8.mem              (from ao486, real file)
      glitchless_clkmux.sv       (from ao486)
      debounce.v                 (from retroDE)
      sdram_ctrl.sv              (from retroDE — used by GB, possibly others)
    splash_hps_bridge.sv
  ip/
    sys_pll.ip                   (from ao486)
    audio_pll.ip                 (from ao486)
    pll.ip                       (from retroDE — fixed pixel PLL for a2600)
  qsys/
    qsys_top.qsys               (from retroDE)
    hps_subsys/                  (from retroDE)
    peripheral_subsys/           (from retroDE)
    ip/                          (from retroDE — clk_100, rst_in, etc.)
  software/                      (from retroDE/software/)
    u-boot/spl/u-boot-spl-dtb.hex  ← moved here, all scripts updated
    retrodesd.c, fabric_mgr.c, etc.
  docs/
    platform_abi.md              (from retroDE/docs/)
    centralization_plan.md

retroDE_nes/                     ← NES core ONLY (new)
  retroDE_nes.sv                 (adapted from retroDE/retroDE.sv)
  rtl/nes/                       (from retroDE/rtl/nes/)
  QSF refs → ../retroDE_splash/rtl/platform/, qsys/, ip/

retroDE_ao486/                   ← ao486 core ONLY (cleaned)
  retroDE_ao486.sv               (updated refs)
  rtl/ao486/                     (unchanged)
  rtl/shared/ DELETED
  ip/sys_pll.ip, audio_pll.ip DELETED
  QSF refs → ../retroDE_splash/rtl/platform/, qsys/, ip/

retroDE_Atari2600/               ← updated refs, local OSD copies DELETED
retroDE_gb/                      ← updated refs, local OSD copies DELETED
retroDE_coco2/                   ← updated refs

retroDE/                         ← DELETED
```

---

## Phase plan

### Phase 0 — Pre-migration grep gate

**Scope:** Establish the baseline. Run repo-wide across ALL file types
that carry path references:
```
rg "../retroDE/|/home/ubuntu/FPGA_Projects/retroDE[^_]" \
  -g "*.qsf" -g "*.qsys" -g "*.ip" -g "*.qip" -g "*.xml" \
  -g "*.tcl" -g "*.sh" -g "*.sv" -g "*.v" -g "*.md" -g "*.c" -g "*.h"
```
across all project directories. Record every hit. This is the checklist
that must reach zero by Phase 8.

**Risk:** Zero. Read-only.

---

### Phase 1 — Move shared RTL into retroDE_splash/rtl/platform/

**Scope:** Copy canonical shared modules into `retroDE_splash/rtl/platform/`.
Update splash's QSF only. Replace symlink with real file.

**Files:**
- From retroDE_ao486/rtl/shared/: osd_overlay.sv, osd_menu_fsm.sv,
  video_timing.sv, osd_font_rom.sv, i2s_tx.sv, I2C_HDMI_Config.v,
  I2C_Controller.v, cp437_8x8.mem
- From retroDE_ao486/rtl/ao486/: glitchless_clkmux.sv
- From retroDE/custom_ip/debounce/: debounce.v
- From retroDE/rtl/: sdram_ctrl.sv

**Verification:** Splash compiles.

**Grep gate:** `rg "../retroDE_ao486/" retroDE_splash/` → zero (except
this plan doc).

---

### Phase 2 — Move shared IPs into retroDE_splash/ip/

**Scope:** Copy sys_pll.ip, audio_pll.ip, and pll.ip into
retroDE_splash/ip/. Update splash QSF. May require IP regeneration if
internal paths are absolute.

**Verification:** Splash compiles.

---

### Phase 3 — Move Qsys + sub-IPs into retroDE_splash/qsys/

**Scope:** Copy qsys_top.qsys, hps_subsys/, peripheral_subsys/, and all
ip/qsys_top/ sub-IPs into retroDE_splash/qsys/. Update splash QSF.

**Critical step:** After copy, open qsys_top.qsys in Platform Designer
and verify all internal component references resolve. Regenerate if
needed. The sub-IP files (clk_100.ip, rst_in.ip, ext_hps_f2sdram_master.ip,
emif_io96b_hps.ip, agilex_hps.ip, sysid.ip, led_pio.ip, etc.) contain
relative paths that must be updated.

**Canary test:** After splash compiles, update Atari2600's QSF to
reference the new location. Compile Atari2600. If it fails, Qsys paths
need more work before proceeding.

**Verification:** Splash compiles. Atari2600 compiles.

**Grep gate:** `rg "../retroDE/" retroDE_splash/` → zero.

---

### Phase 4 — Move u-boot hex + software into retroDE_splash/software/

**Scope:** Move retroDE/software/ → retroDE_splash/software/. This
includes the u-boot SPL hex that every core's compile script and
post_flow.tcl references. Update ALL compile scripts and post_flow.tcl
files across ALL core projects to point at
`../retroDE_splash/software/u-boot/spl/u-boot-spl-dtb.hex`.

**Why before core migrations:** Every core's build depends on the u-boot
hex path. Changing it once and updating all scripts in one pass is
cleaner than fixing paths per-core during Phases 5-7.

**Files to update:**
- retroDE_splash/compile_splash.sh + post_flow.tcl (local path now)
- retroDE_ao486/compile_ao486.sh + post_flow.tcl
- retroDE_Atari2600/compile_a2600.sh + post_flow.tcl
- retroDE_gb/compile_gb.sh + post_flow.tcl
- retroDE_coco2/compile_coco2.sh + post_flow.tcl

**Verification:** retrodesd builds from new location. Every core's
compile script finds the u-boot hex at the new path.

---

### Phase 5 — Update ao486 to reference retroDE_splash/

**Scope:** Update retroDE_ao486's QSF to reference
`../retroDE_splash/rtl/platform/` for shared modules,
`../retroDE_splash/ip/` for PLLs, `../retroDE_splash/qsys/` for Qsys.
Delete retroDE_ao486/rtl/shared/ and duplicate PLL IPs.

**Verification:** ao486 compiles. Hardware test: OSD works.

**Grep gate:** `rg "../retroDE/" retroDE_ao486/` → zero.

---

### Phase 6 — Extract NES into retroDE_nes/

**Scope:** Create retroDE_nes/ Quartus project. Move retroDE/retroDE.sv
→ retroDE_nes/retroDE_nes.sv (rename module). Move retroDE/rtl/nes/ →
retroDE_nes/rtl/nes/. Create QSF/QPF/SDC referencing
../retroDE_splash/ for all shared infrastructure.

**PORT ADAPTATION REQUIRED:** The NES top-level currently uses OLD
versions of shared modules (fixed-scale osd_overlay, parameterized
video_timing, no-scroll osd_menu_fsm). Switching to the canonical
platform versions requires wiring changes:
- osd_overlay: add osd_scale port connection
- video_timing: switch from compile-time params to runtime input ports
  + mode_changed signal (or keep the old parameterized version as a
  NES-local copy if runtime mode switching isn't needed for NES)
- osd_menu_fsm: add act_scroll_down/act_scroll_up port connections

**Decision (per Codex audit + user approval):** NES stays fixed 720p
during extraction. Uses the canonical platform video_timing.sv with
runtime ports, but feeds fixed 720p constants and a one-shot startup
pulse (no glitchless clkmux, no mode LUT, no CLOCK2_50 FSM). Runtime
1080p/720p switching is added as a separate follow-up pass that applies
to NES, Atari, GB, and coco2 uniformly — platform-level infrastructure,
not per-core.

**Verification:** NES compiles from retroDE_nes/. Load RBF, verify OSD,
verify ROM loading.

---

### Phase 7 — Update remaining cores (Atari2600, GB, coco2)

**Scope:** Update each core's QSF to reference ../retroDE_splash/.
**This is NOT mechanical** — Codex correctly identified that Atari and
GB have local old-version OSD copies that must be deleted and replaced
with the canonical platform versions. Same port adaptation as NES
(Phase 6).

**Per-core work:**

**Atari2600:**
- Delete local rtl/osd_overlay.sv, rtl/osd_menu_fsm.sv, rtl/osd_font_rom.sv
- Update QSF to reference ../retroDE_splash/rtl/platform/ versions
- Update top-level port connections for new osd_overlay (add osd_scale)
  and new osd_menu_fsm (add scroll outputs)
- Compile + verify

**GB:**
- Same as Atari: delete local OSD copies, update to platform versions
- sdram_ctrl.sv: update QSF ref from ../retroDE/rtl/ to
  ../retroDE_splash/rtl/platform/
- Compile + verify

**coco2:**
- No local OSD copies to delete (uses different display path)
- Update QSF refs for shared IPs/Qsys/debounce
- Local sdram_ctrl.sv stays local (coco2 has its own copy)
- Compile + verify

**Risk:** Medium-high for Atari and GB (port adaptations). Low for coco2.

---

### Phase 8 — Move docs, final grep gate, delete retroDE/

**Scope:** Move retroDE/docs/platform_abi.md → retroDE_splash/docs/.
Run the final grep gate across ALL projects:
```
rg "../retroDE/|/home/ubuntu/FPGA_Projects/retroDE[^_]"
```
Must return zero hits (excluding this plan doc and git history). Delete
retroDE/.

**Verification:** Every core compiles independently referencing only
../retroDE_splash/. retrodesd builds from retroDE_splash/software/.

---

## Completion gates (applied after every phase)

1. **Compile gate:** Every affected project compiles successfully.
2. **Grep gate:** Repo-wide scan across all path-carrying file types:
   ```
   rg "../retroDE/" <project>/ -g "*.qsf" -g "*.qsys" -g "*.ip" \
     -g "*.qip" -g "*.xml" -g "*.tcl" -g "*.sh" -g "*.sv" -g "*.v" \
     -g "*.md" -g "*.c" -g "*.h"
   ```
   Must return zero unexpected hits for the references that phase eliminated.
3. **Hardware gate (milestones only):** Full OSD test after Phase 1
   (splash), Phase 5 (ao486), Phase 6 (NES).

---

## On the "plugin" question

Codex correctly noted that this plan achieves RTL plugin isolation (each
core is a self-contained Quartus project) but NOT software plugin
isolation (adding a new core still requires editing central software —
new backend, new adapter, register in retrodesd.c).

True software plugin isolation (e.g. a vtable registry that discovers
backends via dlopen or a manifest-driven factory) is a separate
architectural project. It's desirable but out of scope for this
centralization pass. The current approach (explicit registration in
retrodesd.c) is acceptable for the current core count (~6 cores) and
becomes a problem only when the core count grows significantly.

---

## Risk summary

| Phase | Risk | Why |
|-------|------|-----|
| 0 | Zero | Read-only inventory |
| 1 | Low | Only splash QSF changes |
| 2 | Medium | IP internal paths may be absolute |
| 3 | High | Qsys internal cross-references |
| 4 | Low-Medium | Many scripts to update but mechanical |
| 5 | Medium | ao486 has most module instantiations |
| 6 | Medium-High | NES port adaptation + new project creation |
| 7 | Medium-High | Atari/GB port adaptations (mini Phase 6s) |
| 8 | Zero | Cleanup only |
