# Phase A Audit — Raw Input Ownership and OSD Parity

**Status:** Read-only audit, no code changes yet.
**Date:** 2026-04-05
**Scope:** Identify every writer of `INPUT_P1_RAW` (bridge offset `0x048`) in the current retroDE codebase, characterize the races Codex flagged, and note any adjacent OSD-parity gaps worth addressing while the shared input layer is being rebuilt.

---

## 1. Writers of `INPUT_P1_RAW` (`0x048`) — Complete Map

### 1.1 In-process writers (linked into `retrodesd`)

**File: `retroDE/software/ao486_keyboard.c`** — the only file linked into `retrodesd` that writes `0x048`.

| Line | Context | Behavior |
|------|---------|----------|
| 23 | `#define INPUT_P1_RAW_OFF 0x048` | Local define |
| 189 | `ao486_keyboard_pump_events` — raw_reg pointer init | Pointer into ao486 session's bridge base |
| 202-204 | F12 (OSD_HOTKEY) handler | Sets/clears `JOY_OSD` bit, writes register. Always active, regardless of OSD state. |
| 209-226 | OSD-open branch | Reads `OSD_STATUS` (0x104). If `osd_active` bit set, maps `KEY_UP/DOWN/LEFT/RIGHT/ENTER/ESC` to joy bits (0/1/2/3/9/7), writes register, **swallows the key** (does not forward to PS/2). |
| 228-232 | Normal key → PS/2 | When OSD not open, keys go to `keyboard_send_event()` which feeds the ao486 CPU's PS/2 FIFO. |
| 283 | `joy0_raw = 0` on gamepad open | Resets state on device discovery |
| 296 | `joy0_raw = 0` on gamepad close | Resets state on disconnect |
| 303 | `ao486_gamepad_pump` — raw_reg pointer | **Second writer inside the same file** |
| 311-324 | Gamepad event decode | D-pad (buttons, ABS_X/Y axes), face buttons, shoulders → `joy0_raw` |
| 331 | `*raw_reg = s->joy0_raw` | Write after processing each gamepad read batch |

**Critical observation:** `ao486_keyboard.c` houses both the keyboard and the gamepad readers, both mutating the same `s->joy0_raw` state variable, both writing the same register. They are called sequentially from the ao486 service thread's `poll()` (see `ao486_backend.c:455-456`) so they do not race against each other. But anything outside this thread that writes `0x048` races against both.

**Thread context:** `ao486_backend.c` has `needs_service_thread = 1`, so `ao486_keyboard_pump_events()` and `ao486_gamepad_pump()` run from the ao486 service thread, **not** the retrodesd main thread. The main thread reads `OSD_TRIGGER` (0x108) and writes tile RAM (0x1000). No cross-thread race within retrodesd on 0x048 — only one thread writes it.

### 1.2 Out-of-process writers (separate binaries, can run alongside retrodesd)

**File: `retroDE/software/input_daemon.c`**

| Line | Context | Behavior |
|------|---------|----------|
| 59 | `static uint32_t kb_keys[4]` | Keyboard bitmap state (separate from joy state) |
| 244-246 | `update_bridge_joypad()` — final write | Writes `joy[0].raw_buttons` (gamepad-only state) to `0x048` via its own mmap of the bridge. |
| 594 | Cleanup path — writes 0 | On daemon exit or fabric teardown. |

**What `input_daemon` does:** Opens evdev for gamepads AND keyboards, tracks gamepad state in `joy[]`, tracks keyboard state in `kb_keys[]`. Writes `INPUT_P1` (`0x040`, remapped) and `INPUT_P1_RAW` (`0x048`, un-remapped) from the **gamepad-only** path. The `kb_keys[]` state is populated but **never written to any bridge register from input_daemon** — it only flows to `input_test` (the per-key debug tool). **Confirmed via grep: input_daemon has no keyboard-to-bridge write path.**

### 1.3 Legacy standalone binaries (not linked into retrodesd)

These are pre-retrodesd standalone tools. They have their own `main()`, their own `bridge_map()`, and are not part of the retrodesd process tree. They **can** race with retrodesd if manually launched during the retrodesd flow, but they are not part of the current production flow.

- **`retroDE_ao486/software/ao486_loader.c`** (line 784, 797, 800, 822, 920, 955): Legacy ao486 control utility from before retrodesd existed. Has its own keyboard + gamepad + raw_reg code mirroring `ao486_keyboard.c`. Not linked into retrodesd. Build comment at the top confirms it's a standalone binary.
- **`retroDE_coco2/software/coco2_input.c`**: Separate binary. Writes `INPUT_P1` (0x040) for gameplay and handles PS/2 keyboard via `KEYBOARD_LO_OFF`/`KEYBOARD_HI_OFF` (0x020/0x024). **Does not write 0x048.** Codex was correct — coco2 is not on the common-ABI raw OSD path.

### 1.4 Adapter / backend files that do NOT write `0x048`

Verified via grep — zero references to `INPUT_P1_RAW` / `JOY0_RAW` / `0x048` / `raw_reg` in:

- `retroDE/software/rom_simple_backend.c`
- `retroDE/software/nes_adapter.c`
- `retroDE/software/gb_adapter.c`
- `retroDE/software/a2600_adapter.c`
- `retroDE/software/ao486_backend.c` (calls into `ao486_keyboard.c` for this)

**Consequence:** When retrodesd loads a NES / GB / Atari2600 core via `rom_simple_backend`, **no thread inside retrodesd feeds `INPUT_P1_RAW`**. The only input source for that core's OSD is whatever separate process happens to be running. In the current production flow, that must be `input_daemon` — but I could not find the script/service that launches `input_daemon` in the retrodesd flow (`core_loader.sh` only launches it for the legacy `coremgr` flow, not retrodesd). This is either a known gap or `input_daemon` is started by a mechanism I haven't found.

---

## 2. Race Characterization

### 2.1 Races that exist TODAY in retrodesd-only flow (ao486 core)

**None** on `0x048`. Only `ao486_keyboard.c` writes it, and both its keyboard and gamepad pumps run sequentially on the same service thread. `joy0_raw` is a per-session variable touched from one thread.

Minor observation: the keyboard pump's F12/nav-key handling reads `OSD_STATUS` (line 209) non-atomically with its register write. If the FSM asserts/clears `osd_active` mid-pump, a key event can be routed to the wrong handler (PS/2 vs. OSD joy bit). Very low-probability in practice, and not the race Codex was flagging.

### 2.2 Races that exist TODAY in retrodesd+input_daemon co-run (if input_daemon is manually started)

**Yes.** Two processes, two mmaps of `0x40000000`, both writing `0x048`:

- retrodesd (via `ao486_keyboard.c`, if ao486 is active) writes its session's merged `joy0_raw` from the ao486 service thread.
- `input_daemon` writes its `joy[0].raw_buttons` from its own event loop.

Neither knows about the other. Last-writer-wins. "Works in practice" because humans don't mash keyboard and gamepad simultaneously, but the architecture does not guarantee correctness.

### 2.3 Races that will exist POST-splash if nothing changes

- **Splash backend** needs to write `0x048` (so its own OSD can be navigated). If it writes directly like `ao486_keyboard.c` does, it races with `input_daemon` the same way.
- **rom_simple_backend cores** (NES, GB, A2600) need `input_daemon` for gamepad input since they have no in-process reader. So splash and input_daemon MUST coexist. The race is not avoidable without architectural change.

### 2.4 Races that Codex flagged but are NOT the current state

Codex's blocker-level concern was the cross-process race. It is correct that the race exists as a latent architectural fault, and it is correct that the fix must be at the process-boundary level (unix socket IPC, not just an in-process helper). My earlier framing of "exactly one thread in the retrodesd process owns the register" was insufficient — the fix must be "exactly one process, and it is retrodesd."

---

## 3. Input merge semantics that the shared owner must preserve

From reading the current code, these behaviors exist and must not regress:

1. **F12 toggle** (`OSD_HOTKEY`): sets/clears `JOY_OSD` bit (bit 16) regardless of OSD state. This is how the OSD is opened in the first place. `osd_menu_fsm` sees the bit flip in `INPUT_P1_RAW` and flips `osd_active`.
2. **Nav key swallowing when OSD is open**: When `osd_active == 1`, `KEY_UP/DOWN/LEFT/RIGHT/ENTER/ESC` are converted to joy bits AND suppressed from PS/2. When `osd_active == 0`, these same keys flow through to the ao486 CPU's PS/2 FIFO. The decision point is a live read of `OSD_STATUS` on each event.
3. **Key repeat**: Linux evdev `ev.value == 2` is key-repeat. `ao486_keyboard.c` treats it the same as `ev.value == 1` for PS/2 (line 229). For the joy-bit path, repeat events don't matter because the bit is already set.
4. **Gamepad A/B/Start/Select release debounce**: `input_daemon.c` lines 199-242 debounce button releases by holding them ~40ms to absorb BT radio dropouts and sub-frame taps. D-pad excluded. This is an `input_daemon`-only behavior today; `ao486_keyboard.c`'s gamepad path has no debounce. **The shared owner should apply debounce uniformly to all button sources**, not just gamepad.
5. **HAT vs. stick handling**: `input_daemon.c` prefers HAT (D-pad) events over analog stick events via `hat_seen` flag (lines 145, 158). Prevents stick drift from flooding the event queue.
6. **Shield remap**: `input_daemon.c` has a Shield-controller A/B remap (per-player, configurable). Applies to `INPUT_P1` only, not `INPUT_P1_RAW` — the raw register always carries the un-remapped physical state. The shared owner must preserve this raw/remapped split.
7. **Zero on disconnect/close**: Both `ao486_keyboard.c` (lines 283, 296) and `input_daemon.c` (line 594) write 0 to clear state on device disconnect. The shared owner must do this per-source, not globally — disconnecting a gamepad should not clear keyboard state.

---

## 4. Proposed `osd_input` shared owner — design adjustments based on audit

The earlier API sketch stands mostly intact, with these refinements driven by audit findings:

1. **Per-source state is mandatory, not optional.** The audit found at least these logical sources that can coexist in production: (a) ao486 in-process keyboard, (b) ao486 in-process gamepad (via `ao486_gamepad_pump`), (c) input_daemon gamepad, (d) future splash keyboard thread, (e) future input_daemon keyboard nav (if migrated). The owner must maintain a separate state entry per source and merge them. OR policy on press bits, simple LAST for D-pad (with HAT-preferred-over-stick already applied at source).

2. **`osd_active` dependency is a source-side concern, not owner-side.** Whether a keyboard press becomes a nav key (bit 0-9) or a PS/2 scancode is decided by the keyboard source at the moment of the event, based on a live read of `OSD_STATUS`. The owner only sees the final joy-bit intent. This keeps the owner OSD-state-ignorant and easier to test.

3. **Per-source debounce policy, centralized.** The audit-noted inconsistency (input_daemon debounces, ao486 doesn't) should be fixed by moving debounce into the owner so it applies to all sources uniformly. Keyboard sources probably don't need the same debounce window as Bluetooth gamepads, so the API exposes a per-source "debounce class" hint.

4. **F12/OSD_HOTKEY routing**: the current behavior is "keyboard sources set the JOY_OSD bit regardless of context." Preserved. Owner doesn't special-case it.

5. **Disconnect clears only that source's state**: The owner's `disconnect(src)` API zeros source `src`'s contribution and re-merges. Other sources unaffected. Matches guardrail 2.

6. **Snapshot-only wire format** for the IPC path: the socket carries full `buttons` words, not deltas. Reconnect = next packet is the full truth. Matches guardrail 1.

7. **Core load/switch clears all sources**: Explicit `osd_input_reset_all()` called from retrodesd's core load path. Matches guardrail 4.

---

## 5. Proposed Phase A scope — final

### Files touched (new)

- **`retroDE/software/osd_input.h`** — public API for the shared input owner.
- **`retroDE/software/osd_input.c`** — implementation: per-source state, merge logic, debounce, socket listener thread, `INPUT_P1_RAW` writer.
- **`retroDE/software/osd_input_proto.h`** — wire format for the unix socket IPC (shared between retrodesd and input_daemon).
- **`retroDE/software/tests/test_osd_input.c`** — host-side unit test against a mock bridge.

### Files modified

- **`retroDE/software/retrodesd.c`** — call `osd_input_init()` after `bridge_map()`; call `osd_input_reset_all()` on core load/switch; call `osd_input_shutdown()` on exit.
- **`retroDE/software/ao486_keyboard.c`** — stop writing `0x048` directly. Replace `*raw_reg = s->joy0_raw` writes with `osd_input_update_local(OSD_INPUT_SRC_AO486_KBD, s->joy0_raw)` in the keyboard pump and `osd_input_update_local(OSD_INPUT_SRC_AO486_GAMEPAD, s->joy0_raw)` in the gamepad pump. Remove `s->joy0_raw`'s role as the merged-write value — it becomes per-source intent state. PS/2 scancode → ao486 CPU path **untouched**.
- **`retroDE/software/input_daemon.c`** — stop `bridge_map()`ing 0x40000000. Remove `update_bridge_joypad()`'s register writes. Replace with unix-socket client to `/run/retrodesd/input.sock`. Send `osd_input_msg_t` snapshots on every change + ~2 Hz heartbeat. Keep: evdev discovery, Shield remap (remap still happens at source for `INPUT_P1`), HAT/stick logic, gamepad hot-plug. **Note on `INPUT_P1` (`0x040`, remapped):** This is a separate write path from `0x048` and is **not** part of Phase A's race fix. `input_daemon` keeps writing `0x040` directly because that's the core-side gameplay input, which is orthogonal to OSD navigation. If the user wants to unify both writes behind retrodesd in a future phase, it's additive work.

Wait — that last point is worth checking. If `input_daemon` still needs to `bridge_map()` for `0x040` writes, then Phase A doesn't actually remove its bridge mmap, and the process-boundary fix is only partial. This needs a decision before coding. See open questions below.

- **`retroDE/software/core_loader.sh`** — minor: comment updates only. Still kills `input_daemon` in `stop_userspace` for core-switch cleanliness.
- **Build command for retrodesd** — add `osd_input.c` to the source list.
- **Build command for input_daemon** — drop `bridge_common.h` dependency if full migration, else leave as-is.

### Files NOT touched in Phase A (per Codex)

- `retroDE_coco2/software/coco2_input.c` — not on the 0x048 path. Audit confirmed.
- `retroDE_ao486/software/ao486_loader.c` — legacy standalone, not in retrodesd flow. Out of scope; will age out naturally.
- `retroDE/software/ao486_osd.c` — OSD rendering, not input. Touched only if OSD parity work is scoped into Phase A (see §6).

### Phase A hardware gate (before Phase B proceeds)

1. **ao486 OSD nav still works** (legacy bridge layout, in-process keyboard+gamepad).
2. **NES OSD nav still works** (common ABI bridge layout, input via socket from input_daemon). This validates the path splash will ride.
3. **Core switch ao486 → NES → ao486**: no stuck inputs, no orphaned held buttons after reconfigure.
4. **Kill input_daemon while OSD is open**: retrodesd doesn't hang, keyboard OSD nav still works, gamepad input cleanly stops. Restart input_daemon: gamepad resumes without retrodesd restart.
5. **Host-side unit test passes** (see §7).

---

## 6. OSD parity audit — what ao486 has that others don't

Per the user's directive to look for OSD-parity gaps while the engine is out, here's what the audit turned up. Ranking from "extract now during Phase A" to "note for future work":

### 6.1 Candidates for extraction NOW (genuinely shared, low blast radius)

**None that are purely input-layer.** Everything in `ao486_osd.c` is tightly coupled to `ao486_session_t` and the ao486 config model (video mode, BIOS paths, IDE drives, CMOS settings). Extracting it would require defining a generic "OSD canvas" and "menu definition" abstraction, which is a bigger refactor than Phase A should take on.

**However:** `ao486_osd.c`'s tile drawing helpers (`osd_putchar`, `osd_clear`, `osd_puts`, `osd_box`, `osd_hline`) are duplicated in `retrodesd.c` (lines 346-407, as `sup_putchar` / `sup_clear` / etc. with identical logic). These are trivially extractable into a shared `osd_draw.c/h` and would eliminate the duplication. Splash will need them too (it will draw the supervisor menu on its canvas). **Proposed: extract `osd_draw.c/h` in Phase A alongside `osd_input.c/h`.** Low risk, mechanical, clearly reusable.

### 6.2 Candidates for future work (noted but deferred)

- **File browser (`ao486_osd.c:320-476`)**: only ao486 has a file browser. Eventually every core with loadable media needs one (NES/GB/A2600 ROM picker, coco2 disk picker). Extraction target for future phase.
- **Video mode selector (`ao486_osd.c:521-597`)**: only ao486 has runtime 720p/1080p switching via the glitchless vid_clk mux. Splash will have the same clock mux, so splash also needs this — but splash can write its own for v1 and the extraction can happen when a third core needs it. Two-instance rule: extract on the third use.
- **Config save/load (`ao486_osd.c:235-316`)**: only ao486 saves OSD state to disk. Generic enough to extract but requires a schema decision (key-value vs. structured) that's out of Phase A scope.
- **Menu item framework (`osd_menu_item_t` in `session_backend.h:113-117`)**: exists as a type but isn't used for dynamic menus anywhere. ao486's menu is drawn from hardcoded strings. A generic menu framework would be a substantial piece of work — flag as an OSD-parity backlog item.

### 6.3 Non-extraction quality improvements spotted during audit

These are things I noticed that are worth fixing eventually but are **not in Phase A scope** unless the user wants them:

- `ao486_keyboard.c` line 209: non-atomic `OSD_STATUS` read + register write. Low impact but unsound.
- `input_daemon.c` writes `joy[0].raw_buttons` for P1 but **only** `joy[0]` — P2's raw state is never mirrored anywhere. P2 OSD nav would not work. This is not a Phase A blocker (splash is single-player for OSD nav) but worth flagging.
- Footer hint in `retrodesd.c:445`: `"A: select   B: back to core"` — will become wrong when splash is the active core (no "back to core" destination). Already planned for fix in Phase C.
- `g_sup_tile_shadow` at `retrodesd.c:333` duplicates the tile-shadow logic in `ao486_session_t`. Part of the `osd_draw.c/h` extraction if we do it.

---

## 7. Unit test scope (host-side, `test_osd_input.c`)

Scenarios to cover:

1. Single-source keyboard press → register shows joy bit set. Release → cleared.
2. Single-source gamepad press (simulated via direct API, not socket) → register shows joy bit set.
3. Keyboard + gamepad simultaneously (different bits) → register shows OR of both.
4. Keyboard + gamepad simultaneously (same bit) → register shows one copy (OR is idempotent).
5. Source disconnect while holding bits → those bits clear on disconnect, other sources' bits unchanged.
6. `osd_input_reset_all()` while multiple sources hold bits → register = 0, all source state zeroed, post-reset new presses work.
7. Socket listener path: open a pair via `socketpair(SOCK_SEQPACKET)`, send `osd_input_msg_t` snapshots, verify owner updates gamepad source state.
8. Socket EOF while gamepad source is holding bits → source state clears immediately on EOF detection.
9. Release debounce: press + release in < debounce window → register still shows pressed for debounce duration.
10. Reconnect after disconnect (new socket connection) → new snapshot replaces stale state, no stuck bits.

Test harness uses an aligned buffer as the mock bridge, reads register value after each step. No threads in the test itself — single-threaded, drives time explicitly via an injected clock for debounce tests.

---

## 8. Open questions for user + Codex before implementation

These must be answered before I write any Phase A code.

### Q1 — `INPUT_P1` (`0x040`, remapped) ownership

Phase A scope as drafted moves `0x048` (raw) fully under retrodesd and has `input_daemon` send events via unix socket instead. But `input_daemon` also writes `0x040` (remapped gameplay input), which is orthogonal to OSD nav. Two options:

- **(A)** Leave `0x040` writes in `input_daemon` — it still `bridge_map()`s, still writes that register. Only `0x048` goes through the socket. **Pro:** smaller refactor, input_daemon's core responsibilities (gameplay input forwarding) unchanged. **Con:** input_daemon still owns a bridge mmap, so the "process boundary" fix is only partial — input_daemon could still race retrodesd on any other register it happens to touch.
- **(B)** Move both `0x040` and `0x048` writes into retrodesd. `input_daemon` becomes a pure evdev→socket shim with no bridge access. Retrodesd's owner writes both registers based on merged state (applying shield remap on the `0x040` side, passing through raw on the `0x048` side). **Pro:** clean single-owner model for the entire input register block. **Con:** bigger refactor — retrodesd gains responsibility for the remap logic, which today lives in `input_daemon.c`.

I lean toward **(B)** because it matches the spirit of Codex's feedback ("exactly one process owns the register" — the guardrail is weakened if we carve out exceptions), and because the remap logic is small (~30 lines) and stable. But (A) is defensible if Codex prefers a smaller blast radius for Phase A.

### Q2 — `osd_draw.c/h` extraction

Should the Phase A scope include extracting the tile-drawing helpers (`osd_putchar`, `osd_clear`, `osd_puts`, `osd_box`, `osd_hline`) into a shared module, or defer it? They are duplicated between `ao486_osd.c` and `retrodesd.c` today, splash will need them, and the extraction is mechanical.

- **(A)** Include in Phase A. One more file pair, ~150 lines net.
- **(B)** Defer to Phase B (build splash's own copy initially) or to a dedicated "OSD rendering cleanup" phase later.

I lean toward **(A)** — it's genuinely shared, matches the "while the engine is out" directive, and avoids a third copy materializing in splash.

### Q3 — Socket path + permissions

`/run/retrodesd/input.sock` — retrodesd creates the socket on startup (mkdir if needed, chmod 0660, root-owned). `input_daemon` connects as root (the DE25 root user). Any objection to this scheme, or prefer `/var/run/...` or `/tmp/...`?

### Q4 — P2 raw state

Audit finding 6.3 noted `input_daemon` never mirrors P2 raw state. Splash is P1-only for OSD nav, so this is not a Phase A blocker. **But** the shared owner should be P2-ready at the API level (expose a `OSD_INPUT_SRC_P2_GAMEPAD` source) even if nothing currently feeds it — cheap future-proofing. OK to include even though it's unused in v1?

### Q5 — Where is `input_daemon` actually started in the current retrodesd production flow?

Audit could not find a script/service that launches `input_daemon` when retrodesd is the flow. If the user can confirm where it's started (systemd unit? manual? launched by another daemon?), I can make sure the Phase A refactor doesn't break that startup path. If it's currently launched manually and there's no production script, Phase A can include adding a proper launcher (systemd unit in `retroDE/software/` alongside the binaries, or a wrapper shell script).

---

## 9. Summary — what I'm asking for

Before any code is written:

1. **User**: review this doc. Answer Q1–Q5, or redirect.
2. **User**: relay this doc to Codex for independent review.
3. **Codex**: sanity-check the race characterization, the scope, the unit test list, and the open questions.
4. **User**: green light → I proceed with Phase A implementation in one pass (new files + modifications), stopping at a single checkpoint commit on the retroDE repo for hardware verification.

No files have been changed outside of this audit document (`/home/ubuntu/FPGA_Projects/retroDE_splash/docs/phase_a_audit.md`).
