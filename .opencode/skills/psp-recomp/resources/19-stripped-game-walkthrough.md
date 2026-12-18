# 19 — Stripped-Game Walkthrough (PSP)

> **Use when:** you are taking a symbol-less retail EBOOT from "nothing" to "boots and draws".
> **Reference target:** `profiles/tow-3` — Tales of the World: Radiant Mythology 3, `NPJH50353`.

---

## 1. What matters most

**Dispatch is address based.**

```
0xADDR → generated function
0xSTUB → (library, nid) → HLE
```

Not function names, not source structure, not the ISO layout.

Consequences:

- Renaming things changes nothing about execution.
- A missing address is a **seed** problem; a lying address is an **HLE** problem.
- Address maps are **build specific**. Never carry them between region/revision EBOOTs.
- Pin the input `sha256` (`59ada394…` for the current `tow-3` EBOOT). An unpinned input makes every measurement unfalsifiable.

---

## 2. Analyze first

```bash
psp_analyze profiles/tow-3/game/NPJH50353_EBOOT.BIN profiles/tow-3/analysis/tow3_report.json
```

Read the report **before** generating anything:

| Field | `tow-3` reference | Verdict |
|-------|-------------------|---------|
| `elf_type` | `2` (`ET_EXEC`) | ✅ plain EBOOT |
| `load_base` | `0x08804000` | ✅ expected |
| `entry_runtime` | `0x08804128` | ✅ |
| `relocations.unsupported` / `.invalid` | `0` / `0` | ✅ safe to proceed |
| `module.name` | `EXP_ALFASYSTEM` | ✅ |
| `import_count` | `391` | ⚠️ large HLE surface |
| `function_seed_count` | `18,505` | ✅ plausible |
| `truncated_functions` | `153` | ⚠️ boundary work available |

**Stop condition:** if `relocations.unsupported` is non-zero, do not continue. Nothing downstream is trustworthy (`14-psp-elf-prx-pbp.md`).

---

## 3. Generate the corpus

```bash
psp_recomp profiles/tow-3/game/NPJH50353_EBOOT.BIN --auto profiles/tow-3/generated
```

Currently `profiles/tow-3/generated/` contains only `generated_units.hpp` — no units. Running the generator is the first concrete unblock.

After generation, sanity-check before building:

- unit count and per-unit size are sane for your machine (MSVC per-unit memory can exceed 1 GB at high opt levels — `03-psprecomp-pipeline.md`),
- `truncated_functions` unchanged,
- `generated_units.hpp` matches the emitted unit indices.

---

## 4. Make the profile configurable

`profiles/tow-3/CMakeLists.txt` does not exist yet, so `-DPSPRECOMP_PROFILE=tow-3` fails at configure time by design:

```
FATAL_ERROR "Unknown PSPRecomp profile: tow-3"
```

Minimum to get a buildable, launchable profile: `CMakeLists.txt` + `host/` (`18-profile-host-and-hooks.md`).

---

## 5. Import triage, in this order

From the `tow-3` histogram:

| Priority | Library | Count | Why first |
|----------|---------|-------|-----------|
| 1 | `IoFileMgrForUser` | 14 | Nothing loads without file I/O |
| 2 | `SysMemUserForUser` | 9 | Partition memory underpins everything |
| 3 | `ThreadManForUser` | 40 | Most code paths spawn threads |
| 4 | `sceUmdUser` | 5 | Disc presence/state checks gate boot |
| 5 | `sceDisplay` | 10 | First frame |
| 6 | `sceGe_user` | 11 | First frame |
| 7 | `sceAudio` / `sceSasCore` / `sceAtrac3plus` | 9 / 27 / 11 | Sound |
| 8 | `sceMpeg` / `sceUtility` / `sceLibFont` / `sceCtrl` | 25 / 24 / 8 / 2 | Features |

> Ignore the dozens of one-import "libraries" named after characters and enemy classes (`anise`, `enm010`, `hum040`, …). Those are data-driven module names, not SDK libraries — do **not** attempt to HLE them.

Extend `configs/nids.csv` (42 entries shipped) or a profile-local copy as you resolve names (`04-hle-nid-imports.md`).

---

## 6. The boot debug loop

Run, read the first hard blocker, fix **one** thing, repeat.

### Blocker A — dies at an address with no function

Not a CPU bug. It is family A.

1. Is the address inside `stub_top..stub_end`? → it is an import, not a function → binding/HLE.
2. Is it in an executable range but unseeded? → boundary/seed problem.
3. Is it in RAM with no file backing? → dynamically generated code (real limitation).

### Blocker B — `Runtime::unsupported` fires

1. `dump_function <elf> <addr> 20`.
2. Real instruction the decoder lacks → framework bug + framework test.
3. Data table → **seeding** bug, not decoder.

### Blocker C — same PC forever

This is family **D** (timing/signal), and it is the most commonly misdiagnosed.

1. Identify the import in the loop (`sceKernelWaitSema`, `sceCtrlPeekBufferPositive`, …).
2. Log its arguments and its return value.
3. Check who is supposed to make it succeed — a signal, an async completion, a callback.
4. Fix the **producer**, not the loop.

> Inherited lesson from the PS2 port of this project: making an async operation complete **instantly** can change guest behaviour, because the guest observes completion in a window real hardware could not produce. If a "correct" fix deadlocks, suspect instantaneous completion.

### Blocker D — runs but draws nothing

1. `sceGeListEnQueue` count > 0? If no → the game never reached drawing; go back to Blocker A/C.
2. Calls logged but no host draws → profile renderer integration.
3. Host draws, black frame → framebuffer address/stride/format in the presenter.

Confirm against PPSSPP before touching the renderer (`12-ppsspp-debugging.md`) — if PPSSPP also draws nothing at that milestone, the renderer is innocent.

---

## 7. Triaging an unknown `sub_xxx`

You usually cannot infer semantics from the address alone.

### Static clues

- all callsites (`ghydra_xrefs_list`)
- argument setup in `$a0..$a3`
- how the caller tests `$v0` (`==0`, `<0`, pointer use)
- PSP error-code constants near the failure path
- nearby strings in `.rodata`

### Dynamic clues

- import call order and counts (`report_hle_histogram`)
- the same PC repeating
- `unsupported` at that PC
- PPSSPP's log for the same address

### Classification trick

1. Return `0` (success), see if the caller proceeds.
2. Return `-1` (failure), see which path is taken.
3. Return the argument (`$a0`) to test pointer/identity expectations.

If a value unlocks progress, you have learned the caller's **contract**. Then implement it properly — never ship the triage value.

---

## 8. Evidence discipline

The PSP port has one advantage the PS2 port lacked: every measurement is cheap. Use it.

| Do | Don't |
|----|-------|
| Capture the first divergence | Chase the visible crash |
| Pin `sha256` | Compare across dumps |
| Change one thing per run | Batch three fixes |
| Compare against PPSSPP at a named milestone | Compare "roughly" |
| Record the observation with a number | Record an interpretation |

---

## 9. Final checklist before asking "why is it stuck?"

1. `sha256` pinned, `relocations.unsupported == 0`.
2. Corpus builds; `generated_units.hpp` present and consistent.
3. Profile configures and links (`PSPRECOMP_PROFILE=tow-3`).
4. First dispatch recorded, with the first 20 addresses.
5. First import call recorded, with args and return.
6. No `unsupported` at a real instruction address.
7. No same-PC spin without an identified producer.
8. `sceGeListEnQueue` count recorded.
9. PPSSPP comparison captured at the last milestone.

If all nine are true, you are in real behaviour emulation territory — escalate to `13-decisional-brain.md`, not to more patches.

---

## Cross-references

- Analyzer → `15-psp-analyze.md`
- Generator → `16-psp-recomp.md`
- Runtime → `17-psprecomp-runtime.md`
- Profile host → `18-profile-host-and-hooks.md`
- HLE → `04-hle-nid-imports.md`
- Phases → `11-operational-phases.md`
- Oracle → `12-ppsspp-debugging.md`
