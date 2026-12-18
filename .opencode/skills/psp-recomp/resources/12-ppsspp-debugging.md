# 12 — PPSSPP as the Reference Oracle

> **Use when:** you need to know what the game *should* do, or you want to prove the recompiled host diverges at a specific point.
> **Live tooling:** to drive PPSSPP through MCP (pause, registers, memory, breakpoints, screenshots, input injection) see `12b-ppsspp-mcp-playbook.md`. If no server is configured, use the GUI tools below.

---

## Why an oracle matters

Static analysis tells you what code *is*. It cannot tell you which of two plausible behaviours the hardware produced. PPSSPP is the best available answer, and it is the only way to distinguish:

- "the guest never reached this code" from "the guest reached it and our HLE lied"
- "the display list is wrong" from "the presenter is wrong"
- "the thread should have been preempted" from "our HLE made everything synchronous"

It is an **emulator**, not hardware. Treat disagreements carefully: PPSSPP can be wrong, and it is designed to be *compatible*, not cycle-accurate.

---

## What PPSSPP gives you

| Feature | Location | Use for |
|---------|----------|---------|
| **Log Console** | Developer Tools → Log Console | Which imports fire, in what order, with what args |
| **Disassembly** | Developer Tools → Disassembly | Compare against `dump_function` |
| **Memory View** | Developer Tools | Compare guest RAM at the same PC |
| **GE Debugger** | Developer Tools → GE Debugger | Frame capture: draw calls, textures, vertex data |
| **Savestates** | Emulation menu | Freeze a milestone to compare repeatedly |
| **Frame dump / screenshot** | GE Debugger + host tools | Pixel-level comparison |

Enable the developer tools in *Settings → System → Developer Tools* first. Which entries exist depends on the build; the core ones listed above are long-standing.

---

## The A/B protocol

Do this **at a milestone**, not "at some point".

1. **Define the milestone** precisely: a screen text, a log line, a PC range.
2. **Capture PPSSPP**: savestate at that milestone + GE frame + relevant log lines.
3. **Capture the host**: same milestone, same log categories, same frame.
4. **Compare one axis at a time** — call order, then arguments, then memory, then pixels. Never all at once.
5. **Record the first divergence**, not the last. The first is the cause; the rest are damage.

### Divergence decision table

| Axis | If PPSSPP differs | Suspect |
|------|-------------------|---------|
| Import call order | A call is missing on the host | HLE returned early / thread never ran |
| Import arguments | Pointer or flag differs | Earlier memory state or a struct writer |
| Import return value | Host returns "success" too easily | HLE contract (`04-hle-nid-imports.md`) |
| Guest RAM at entry | Different bytes | Loader, relocation, or an earlier writer |
| GE draw-call count | Host has fewer | `sceGeListEnQueue` or display-list decode |
| Pixels at same draw | Geometry/state differs | Render-state decode |

---

## Log-driven work

The highest-value use of a reference run is **call-order evidence**. Configure PPSSPP's log to the same channel you care about, and compare against the host's own logging.

On the host side the equivalents are:

- `Runtime::report_hle_histogram(limit)` with `PSPRECOMP_HLE_HISTOGRAM` — ranked import call counts,
- `Runtime::unsupported(pc, instruction, reason)` — decoder misses,
- `Runtime::stop(reason)` — explicit termination you added.

Matching *counts* is often enough to classify: if PPSSPP shows 900 `sceGeListEnQueue` calls and the host shows 3, you have a rendering-path bug, not a subtle semantics bug.

---

## Comparing instruction decoding

```
dump_function <elf> 0x08804128 40        # authoritative for the generator
```

vs PPSSPP's Disassembly view at the same address.

| Outcome | Meaning |
|---------|---------|
| Identical | Trust the host decoder |
| PPSSPP differs on base MIPS | Investigate — likely a real decoder bug worth a framework test |
| PPSSPP shows a VFPU instruction where the host says `Unsupported` | Expected gap; document it (`db-vfpu.md`) |

Do **not** "fix" the decoder to match PPSSPP without a failing test. Decoder changes invalidate the corpus and every measurement built on it.

---

## Memory comparison

To compare guest memory you need the **same instant**, which means the same PC, not the same wall-clock time.

1. Pick a PC you can break at (host: add a temporary check; PPSSPP: Disassembly breakpoint).
2. Dump a bounded region (e.g. 256 bytes around the pointer argument).
3. Diff.

Analyse **bounded** regions only. Dumping guest RAM into context is exactly the failure mode `SKILL.md` §9 warns about.

---

## GE debugging workflow

When the host renders nothing or garbage:

1. Confirm the guest reaches drawing: `sceGeListEnQueue` count > 0 in the host log.
2. Capture the same moment in PPSSPP's GE Debugger.
3. Compare **draw-call count and order** first.
4. Then compare vertex data for one draw call.
5. Then compare render state (test/blend/texture).
6. Then compare the final framebuffer.

If PPSSPP has *no* draw calls either, the game genuinely has not drawn — your blocker is upstream (usually I/O or a wait loop), not the renderer. This one check saves hours.

---

## Discipline

| Do | Don't |
|----|-------|
| Compare at a named milestone | Compare "roughly the same time" |
| Diff one axis per run | Change three things then compare |
| Trust the first divergence | Chase the visible crash |
| Pin the executable `sha256` | Compare against a different dump |
| Record what PPSSPP showed | Rely on memory of a previous run |

---

## If no oracle is available

Say so explicitly in the state file. Then substitute:

- **Internal invariants** (e.g. "framebuffer must be non-zero after N draws"),
- **Contract tests** on the HLE in `profiles/<id>/tests/`,
- **Deterministic probes** (counters, call histograms).

Never present a guess as a comparison.

---

## Cross-references

- Failure families → `06-game-porting-playbook.md`
- Reasoning loop → `13-decisional-brain.md`
- GE command surface → `db-ge.md`
- Walkthrough → `19-stripped-game-walkthrough.md`
