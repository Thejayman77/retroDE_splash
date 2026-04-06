# RetroDE Platform ABI v1.0

## Overview

The Platform ABI defines the FPGA↔HPS register contract that every emulation core
must implement. The HPS Core Manager (`coremgr`) uses this contract to manage cores
generically — loading ROMs, sending input, rendering OSD, managing saves — without
core-specific knowledge in the common code path.

Core-specific adapters on the HPS side translate between the generic ABI and
core-unique needs (e.g., NES mapper flags, Game Boy MBC type). The RTL bridge
for each core implements this ABI at a fixed base address on the hps2fpga bus.

**Bus**: hps2fpga AXI4 slave, base address `0x40000000`
**Data width**: 128-bit bus, 32-bit register access (single-beat, 4-byte aligned)
**Byte order**: Little-endian

---

## 1. Register Map

All offsets relative to hps2fpga base (`0x40000000`).

### 1.1 Identity Block (0x000–0x00F) — Read-Only

| Offset | Name           | Bits   | Description |
|--------|----------------|--------|-------------|
| 0x000  | CORE_ID        | [31:0] | Unique core identifier (see §2) |
| 0x004  | ABI_VERSION    | [15:0] | ABI version (major.minor, BCD: 0x0100 = v1.0) |
|        |                | [31:16]| Reserved (0) |
| 0x008  | CORE_STATUS    | [0]    | `core_ready` — core initialized, clocks running |
|        |                | [1]    | `core_paused` — core is paused (vblank-aligned) |
|        |                | [2]    | `rom_loaded` — **mirror** of CORE_CTRL.rom_loaded (see note) |
|        |                | [3]    | `osd_active` — OSD overlay currently visible |
|        |                | [31:4] | Reserved |
| 0x00C  | CORE_CAPS      | [0]    | Has save RAM |
|        |                | [1]    | Has savestates |
|        |                | [2]    | Has 2-player input |
|        |                | [3]    | Has analog input |
|        |                | [7:4]  | Max savestate slots (0 = no savestates) |
|        |                | [15:8] | OSD tile columns (e.g., 32) |
|        |                | [20:16]| OSD tile rows (e.g., 28) |
|        |                | [31:21]| Reserved |

**CORE_STATUS.rom_loaded** is a direct mirror of the CORE_CTRL.rom_loaded control
bit, not an independent acknowledgment. It exists so HPS can read a single status
register to get the complete core state without also reading CORE_CTRL. If a future
core needs a distinct "ROM accepted/validated" signal, it should use a core-specific
status bit in the diagnostics block (0x300+), not overload this mirror.

**CORE_STATUS rationale:** Only universal platform state lives here. Core-ready,
paused, rom-loaded, and OSD-active are conditions every core has. Feature-specific
status (save dirty, savestate busy, HDMI health) lives in the relevant feature block.

### 1.2 Control Register (0x010) — Read/Write, Latched

Bits in CORE_CTRL are **latched** — they hold their value until explicitly changed.
HPS writes the full register; RTL holds the value.

| Offset | Name           | Bits   | Description |
|--------|----------------|--------|-------------|
| 0x010  | CORE_CTRL      | [0]    | `reset` — hold 1 = core in reset, write 0 = run |
|        |                | [1]    | `rom_loaded` — set 1 after ROM write complete |
|        |                | [2]    | `pause` — hold 1 = core paused, write 0 = resume |
|        |                | [31:3] | Reserved |

### 1.3 Pulse Command Register (0x014) — Write-Only, Self-Clearing

Each bit triggers a **single-cycle pulse** in RTL. Writing 1 fires the action;
the bit self-clears. Multiple bits can fire simultaneously.

| Offset | Name           | Bits   | Description |
|--------|----------------|--------|-------------|
| 0x014  | CORE_PULSE     | [0]    | `save_dirty_clear` — acknowledge save RAM flush |
|        |                | [1]    | `ss_done_clear` — clear savestate done flag |
|        |                | [2]    | `video_recover` — trigger HDMI re-init sequence |
|        |                | [3]    | `hdmi_diag_clear` — clear HDMI diagnostic counters |
|        |                | [31:4] | Reserved |

### 1.4 Core-Specific Config Block (0x020–0x03F) — Read/Write

Reserved for core-specific registers. Each core defines its own layout here.
The common ABI does not prescribe meaning — adapters interpret these fields.

**NES core mapping:**

| Offset | Name           | Description |
|--------|----------------|-------------|
| 0x020  | MAPPER_FLAGS_LO| mapper_flags[31:0] |
| 0x024  | MAPPER_FLAGS_HI| mapper_flags[63:32] |
| 0x028  | PRG_MASK       | prg_mask[20:0] |
| 0x02C  | CHR_MASK       | chr_mask[19:0] |
| 0x030  | PRG_SIZE       | PRG ROM size in bytes |
| 0x034  | CHR_SIZE       | CHR ROM size in bytes |
| 0x038  | MISC_SIZE      | Trainer/misc size |
| 0x03C  | SYS_AUDIO      | {ext_audio[5], int_audio[4], sys_type[3:2]} |

**Game Boy core mapping (planned):**

| Offset | Name           | Description |
|--------|----------------|-------------|
| 0x020  | MBC_TYPE       | Memory bank controller type |
| 0x024  | ROM_SIZE       | ROM size code (from header) |
| 0x028  | RAM_SIZE       | External RAM size code |
| 0x02C  | CGB_FLAG       | Color Game Boy mode |
| 0x030–0x03C | (reserved) | — |

### 1.5 Input Block (0x040–0x05F) — Write-Only

| Offset | Name           | Bits   | Description |
|--------|----------------|--------|-------------|
| 0x040  | INPUT_P1       | [31:0] | Player 1 button bitmap (core-remapped) |
| 0x044  | INPUT_P2       | [31:0] | Player 2 button bitmap |
| 0x048  | INPUT_P1_RAW   | [31:0] | Player 1 un-remapped buttons (for OSD FSM) |
| 0x04C  | (reserved)     | [31:0] | (future: analog axes) |

**RetroDE Standard Button Bitmap:**

| Bit | Button  | Bit | Button  |
|-----|---------|-----|---------|
| 0   | RIGHT   | 8   | (rsvd)  |
| 1   | LEFT    | 9   | A       |
| 2   | DOWN    | 10  | X       |
| 3   | UP      | 11  | Y       |
| 4   | START   | 12  | L       |
| 5   | SELECT  | 13  | R       |
| 6   | (rsvd)  | 14  | L2      |
| 7   | B       | 15  | R2      |
|     |         | 16  | OSD     |

**ABI contract:** INPUT_P1/P2 carry the **core-remapped** button state (e.g.,
Shield A/B swap applied). The core reads these for gameplay. INPUT_P1_RAW
carries the un-remapped physical button state; the OSD FSM reads this register
so that physical A always means "select" and physical B always means "back,"
regardless of per-controller remapping. Button remapping is an HPS-side concern;
the ABI guarantees a consistent bitmap format for both raw and remapped views.

### 1.6 OSD Block (0x100–0x11F) — Read/Write

| Offset | Name           | Bits   | Description |
|--------|----------------|--------|-------------|
| 0x100  | OSD_CTRL       | [0]    | `osd_enable` — master OSD + combo-detect on/off (latched) |
|        |                | [2]    | `force_open` — force OSD visible (latched) |
|        |                | [3]    | `force_close` — force OSD hidden (self-clearing) |
|        |                | [4]    | `input_lock` — mask joypad to core when OSD active (latched) |
|        |                | [5]    | `save_pause` — pause core when OSD active (latched) |
|        |                | [31:6] | Reserved |
| 0x104  | OSD_STATUS     | [0]    | `osd_active` (read-only) |
|        |                | [12:8] | `cursor_row` (read-only) |
|        |                | [31:13]| Reserved |
| 0x108  | OSD_TRIGGER    | [4]    | `action_pending` — A button press (W1C from HPS, set by FSM) |
|        |                | [5]    | `back_pending` — B button press (W1C from HPS, set by FSM) |
|        |                | [12:8] | `trigger_row` — row that was selected (set by FSM, read-only) |
|        |                | [31:13]| Reserved |
| 0x10C  | OSD_INPUT      | [31:0] | Debug input override (reserved) |
| 0x110  | OSD_CFG0       | [5:0]  | `cols` — OSD tile columns |
|        |                | [12:8] | `rows` — OSD tile rows |
|        |                | [23:16]| `origin_x_chars` — X origin in character units |
|        |                | [31:24]| `origin_y_chars` — Y origin in character units |
| 0x114  | OSD_CFG1       | [4:0]  | `menu_first_row` — first navigable menu row |
|        |                | [12:8] | `menu_last_row` — last navigable menu row |
|        |                | [23:16]| `highlight_attr` — cursor/highlight attribute byte |
|        |                | [31:24]| `normal_attr` — normal text attribute byte |

### 1.7 Tile RAM Window (0x1000–0x1FFF) — Write-Only

2048 × 16-bit tile cells. Each write sets one character + attribute.

| Bits   | Description |
|--------|-------------|
| [7:0]  | Character code (ASCII or custom glyph index) |
| [11:8] | Foreground color index |
| [15:12]| Background color index |

Address formula: `0x1000 + (row * cols + col) * 4`
(4-byte aligned writes, only lower 16 bits used)

### 1.8 Save RAM Block (0x080–0x09F) — Read/Write

| Offset | Name           | Bits   | Description |
|--------|----------------|--------|-------------|
| 0x080  | SAVE_STATUS    | [0]    | `save_dirty` — save RAM modified since last flush (read-only) |
|        |                | [31:1] | Reserved |
| 0x084  | SAVE_SEQ       | [31:0] | Save write sequence counter (read-only, increments on each core SRAM write) |
| 0x088  | (reserved)     | — | — |
| 0x08C  | (reserved)     | — | — |

**Save RAM data window**: 0x80000–0x8FFFF (64KB), mapped to core save BRAM port B.
Write-protected when `rom_loaded=1 && reset=0` (core running).
4-byte aligned reads/writes, only lower 8 bits significant.

**Auto-save quiescence**: HPS monitors `SAVE_SEQ` — when it stops changing for
N seconds (configurable, default 2s), HPS triggers a save without pausing the core.

### 1.9 Savestate Block (0x200–0x21F) — Read/Write

| Offset | Name           | Bits   | Description |
|--------|----------------|--------|-------------|
| 0x200  | SS_CMD         | [0]    | `save_cmd` — pulse: start save |
|        |                | [1]    | `load_cmd` — pulse: start load |
|        |                | [2]    | `load_fifo_sclr` — pulse: clear load FIFO |
|        |                | [31:3] | Reserved |
| 0x204  | SS_STATUS      | [0]    | `ss_busy` |
|        |                | [1]    | `ss_done` (clears on read) |
|        |                | [2]    | `ss_supported` — mapper/core supports savestates |
|        |                | [12:4] | `save_fifo_usedw` |
|        |                | [13]   | `save_fifo_empty` |
|        |                | [14]   | `save_fifo_full` |
|        |                | [24:16]| `load_fifo_usedw` |
|        |                | [25]   | `load_fifo_empty` |
|        |                | [26]   | `load_fifo_full` |
| 0x208  | SS_DATA_LO     | [31:0] | Save FIFO read (lo) / Load FIFO write (lo) |
| 0x20C  | SS_DATA_HI     | [31:0] | Save FIFO read (hi) / Load FIFO write (hi, triggers push) |
| 0x210  | SS_SLOT        | [3:0]  | Current slot index (future, multi-slot) |
| 0x214  | (reserved)     | — | — |

### 1.10 ROM Staging Window (0x100000–0x1FFFFF) — Write-Only

Generic 1MB ROM staging area. The ABI defines the window; the **core adapter**
defines how the window is partitioned. Writes are serialized to SDRAM port 2.
Write-protected when `rom_loaded=1 && reset=0`.

**NES partitioning (adapter-defined):**

| Range              | Description |
|--------------------|-------------|
| 0x100000–0x17FFFF  | PRG ROM (512KB) |
| 0x180000–0x1FFFFF  | CHR ROM (512KB) |

**Game Boy partitioning (adapter-defined):**

| Range              | Description |
|--------------------|-------------|
| 0x100000–0x1FFFFF  | ROM (up to 1MB) |

Other cores may define different splits. The ABI only guarantees the 1MB window
exists at 0x100000 and writes go to SDRAM.

### 1.11 Video/HDMI Status Block (0x060–0x07F) — Read/Write

| Offset | Name           | Bits   | Description |
|--------|----------------|--------|-------------|
| 0x060  | VIDEO_STATUS   | [0]    | `hdmi_ready` — ADV7513 ready (read-only) |
|        |                | [1]    | `pll_locked` — pixel PLL locked (read-only) |
|        |                | [2]    | `video_recover_busy` — re-init in progress (read-only) |
|        |                | [31:3] | Reserved |
| 0x064  | HDMI_DIAG      | [0]    | `hdmi_int_sync` — live INT level (read-only) |
|        |                | [1]    | `hdmi_int_ever_low` — sticky (read-only) |
|        |                | [15:8] | `hdmi_int_fall_count` — saturating (read-only) |
|        |                | [31:16]| Reserved |
| 0x068–0x07F | (reserved) | — | Future video config |

### 1.12 Diagnostics Block (0x300–0x33F) — Read-Only, Optional

Core-specific debug counters. **Not required by the ABI** — cores may leave these
as zero or omit the block entirely. These are illustrative examples showing what
the NES core currently exposes; other cores will define their own layout.

**NES core diagnostics (illustrative — see `nes_hps_bridge.sv` for actual layout):**

| Offset | Name              | Description |
|--------|-------------------|-------------|
| 0x300  | DBG_STALL_TOTAL   | Total deadline stall cycles last frame |
| 0x304  | DBG_STALL_CPU_WR  | CPU write stall cycles last frame |
| 0x308  | DBG_STALL_CPU_DL  | CPU deadline stall cycles last frame |
| 0x30C  | DBG_STALL_PPU     | PPU total stall cycles last frame |
| 0x310  | DBG_STALL_PPU_DL  | PPU deadline stall cycles last frame |
| 0x314  | DBG_CPU_LATE_INFO | {cpu_late_events[15:0], cpu_max_lat[15:0]} |
| 0x318  | DBG_PPU_LATE_INFO | {ppu_late_events[15:0], ppu_max_lat[15:0]} |

The actual register layout may evolve as the NES core changes. This table is for
illustration only — the bridge source file is the authoritative reference.

---

## 2. Core IDs

| ID         | Core       | Description |
|------------|------------|-------------|
| 0x4E455300 | `NES\0`    | Nintendo Entertainment System |
| 0x474D4200 | `GMB\0`    | Game Boy / Game Boy Color |
| 0x534E4500 | `SNE\0`    | Super Nintendo (future) |
| 0x47454E00 | `GEN\0`    | Sega Genesis (future) |

---

## 3. Boot Sequence

1. HPS loads core bitstream via FPGA Manager (`/dev/fpga_manager/...`)
2. HPS waits for `CORE_STATUS.core_ready` (polls, timeout 500ms)
3. HPS reads `CORE_ID` and `ABI_VERSION` to select the correct adapter
4. HPS reads `CORE_CAPS` to discover core capabilities
5. HPS writes core-specific config (0x020–0x03F) via adapter
6. HPS writes `CORE_CTRL.reset = 1` (latched, holds core in reset)
7. HPS streams ROM data to ROM staging window (0x100000+)
8. HPS writes `CORE_CTRL.rom_loaded = 1` (latched)
9. HPS writes `CORE_CTRL.reset = 0` (latched, core starts running)
10. HPS begins sending input updates to INPUT_P1/P2
11. HPS optionally loads save RAM from SD card to save window (0x80000+)

Note: Steps 6–9 are explicit read-modify-write of CORE_CTRL (latched register).
Each write sets the full register value. There is no ambiguity about state.

---

## 4. OSD Protocol

**Target architecture: HPS-driven content, RTL-rendered overlay.**

The RTL side provides:
- Tile RAM (character + color per cell) — written by HPS
- OSD overlay renderer — composites tiles over core video
- `osd_menu_fsm` — cursor navigation, button edge detection, auto-repeat

The HPS side provides:
- Menu tree definition (strings, submenus, actions)
- Tile RAM updates in response to FSM triggers
- OSD_CFG0 configuration (selectable row range per menu/submenu)
- Force-close to dismiss OSD

**Current state:** The FSM and renderer RTL are the intended common RTL basis — they
carry no core-specific logic, though they were designed around current NES-era
interaction patterns and may need minor generalization for future cores. The HPS-side
menu content logic is still embedded in `nes_loader.c` and needs to be extracted
into a standalone `osdd` module during Phase 10D.

---

## 5. Save Protocol

1. HPS monitors `SAVE_STATUS.save_dirty` (0x080)
2. HPS monitors `SAVE_SEQ` (0x084) for quiescence detection
3. When dirty + quiescent (no seq change for N seconds), HPS reads save BRAM window
4. HPS writes data to SD card
5. HPS fires `CORE_PULSE.save_dirty_clear` (0x014, bit 0)
6. No core pause required (save BRAM is dual-port)

---

## 6. Savestate Protocol

**Save:**
1. HPS writes `SS_CMD.save_cmd` = 1 (pulse)
2. Core pauses, streams state into save FIFO
3. HPS polls `SS_STATUS.ss_busy` until clear
4. HPS reads SS_DATA_LO/HI pairs until save FIFO empty
5. HPS writes data to `.ss` file on SD card

**Load:**
1. HPS writes `SS_CMD.load_fifo_sclr` = 1 (clear stale data)
2. HPS writes `.ss` file data as SS_DATA_LO/HI pairs (HI write triggers push)
3. HPS writes `SS_CMD.load_cmd` = 1 (pulse)
4. Core loads state from load FIFO, resumes

---

## 7. Address Map Summary

| Range              | Block              | Type       |
|--------------------|--------------------|------------|
| 0x000–0x00F        | Identity (RO)      | Common ABI |
| 0x010–0x01F        | Control + Pulse    | Common ABI |
| 0x020–0x03F        | Core-specific cfg  | Per-core   |
| 0x040–0x05F        | Input              | Common ABI |
| 0x060–0x07F        | Video/HDMI status  | Common ABI |
| 0x080–0x09F        | Save RAM status    | Common ABI |
| 0x100–0x11F        | OSD registers      | Common ABI |
| 0x200–0x21F        | Savestate          | Common ABI |
| 0x300–0x33F        | Diagnostics (opt)  | Per-core   |
| 0x1000–0x1FFF      | Tile RAM           | Common ABI |
| 0x80000–0x8FFFF    | Save RAM data      | Common ABI |
| 0x100000–0x1FFFFF  | ROM staging        | Common ABI |

### Migration Path (NES current → ABI)

| Current Offset | Current Name     | ABI Offset | ABI Name       | Change |
|----------------|------------------|------------|----------------|--------|
| 0x00–0x1C      | Config regs      | 0x020–0x03C| Core-specific  | Move   |
| 0x20–0x44      | Status regs      | 0x300–0x33F| Diagnostics    | Move   |
| 0x48/0x4C      | Joy0/Joy1        | 0x040/0x044| INPUT_P1/P2    | Move   |
| 0x50           | Joy0 OSD         | 0x048      | INPUT_P1_RAW   | Move   |
| 0x100–0x11C    | OSD regs         | 0x100–0x11C| OSD block      | Same   |
| 0x200–0x214    | Savestate regs   | 0x200–0x214| SS block       | Same   |
| 0x1000–0x1FFF  | Tile RAM         | 0x1000–0x1FFF| Tile RAM     | Same   |
| 0x80000+       | Save BRAM        | 0x80000+   | Save RAM data  | Same   |
| 0x100000+      | ROM windows      | 0x100000+  | ROM staging    | Same   |
| (none)         | —                | 0x000–0x00F| Identity       | **New**|
| (none)         | —                | 0x010–0x01F| Ctrl + Pulse   | **New**|
| (none)         | —                | 0x060–0x07F| Video status   | **New**|
| (none)         | —                | 0x080–0x09F| Save status    | **New**|

---

## 8. Design Notes

- **No partial reconfiguration**: Core switching = full bitstream load. Simpler,
  proven on Agilex 5, no PR region constraints.
- **One bridge per core**: Each core compiles its own `xxx_hps_bridge.sv` implementing
  this ABI. The common RTL (OSD renderer, OSD FSM) is shared via instantiation.
- **AXI4 interface unchanged**: The hps2fpga bridge width (128-bit) and protocol
  (single-beat, 4-byte aligned) remain the same across all cores.
- **Core-specific adapters**: HPS-side `.c` files that know how to parse ROM headers,
  set mapper flags, etc. The common `coremgr` calls adapter functions via a vtable.
- **Latched vs pulse**: CORE_CTRL is latched (state bits). CORE_PULSE is self-clearing
  (action triggers). SS_CMD is also pulse. OSD_TRIGGER is W1C (set by FSM, cleared
  by HPS write). No mixing within a single register.
