# 06 — Game Porting Playbook (PSP)

> **Use when:** you are deciding what to do next on a title that boots partially, or you need a repeatable way to classify an unknown function.
> **Pairs with:** `19-stripped-game-walkthrough.md` (the concrete boot→play loop) and `11-operational-phases.md` (phase gates).

---

## The core discipline

PSPRecomp gives you three levers, in order of preference:

| Lever | Where | Cost | Reversible |
|-------|-------|------|-----------|
| **HLE contract fix** | `profiles/<id>/host/` | Low | Yes |
| **Boundary/seed fix** | analysis + regenerate | Medium (corpus rebuild) | Yes |
| **Native fast path** | `Runtime::register_native_fast_path` | High (hand-written guest leaf) | Yes, but expensive |

and one non-lever:

| Non-lever | Why |
|-----------|-----|
| **Editing `generated/*.cpp`** | It is regenerated. Your fix disappears on the next corpus build, and the diff hides the real cause. |

If a fix *must* live in generated output, the correct move is to fix the **generator** (`tools/codegen_main.cpp`) or the **framework**, then regenerate.

---

## Classify before you implement

For an unknown address, gather evidence in this order. Stop as soon as the classification is decided.

### 1. Shape

```bash
dump_function <elf> 0x08812345 60
```

| Shape | Likely role |
|-------|-------------|
| Prologue `addiu sp,sp,-N`, no calls | Leaf utility |
| Calls only `jal` to imports (`0x08B20xxx` range) | Thin SDK wrapper |
| Many `lw` from a base + fixed offsets | Struct accessor |
| `syscall` present | Kernel-path code — probably not your HLE target |
| Tight loop around one import | Poll/wait loop — check the import's contract first |

### 2. Callers

```bash
ghydra_xrefs_list(to_addr="0x08812345")
```

One caller with a constant argument and a `beqz $v0` after it → returns a **status**. Many callers, pointer in `$a0` → **mutator**.

### 3. Strings and constants

Nearby `lui/addiu` pairs pointing into `.rodata`, or literals like `0x0C` / `0x03` (PSP error codes) tell you the failure contract.

### 4. Runtime evidence

Never skip this step. Log-line evidence beats decompiler inference:

- import call histogram (`report_hle_histogram`)
- the same PC repeating (a wait loop vs a busy recompute)
- `Runtime::unsupported(pc, ...)` firing (decoder gap vs data-as-code)

---

## The five porting failure families

Almost every stall is one of these. Name it before fixing it.

| Family | Signature | First fix |
|--------|-----------|-----------|
| **A. Missing binding** | function address has no entry; execution "vanishes" | Add seed / regenerate, or `register_function` |
| **B. Wrong HLE contract** | game proceeds then dies far away | Fix return code / output write / blocking |
| **C. Boundary error** | truncated functions, impossible instructions | Fix seeds, use Ghidra map |
| **D. Timing/blocking** | spin at one PC, never advances | HLE that must block or signal, not return instantly |
| **E. Host subsystem gap** | CPU fine, nothing renders / no audio | Profile renderer/audio/input |

> Family **D** is the one that gets misdiagnosed most often. A wait loop is not a broken recompiler — it is a missing *signal*, usually because an async operation completed "too fast" or a semaphore was never signalled. The PS2 project lost multiple sessions to exactly this (instantaneous file I/O changing guest behaviour). Assume the same class of bug exists here.

---

## Title-specific knowledge belongs in the profile

Per `docs/PROFILE_GUIDE.md` and `docs/ARCHITECTURE.md`:

- game addresses → `profiles/<id>/host/` or `config/`
- generated corpus → `profiles/<id>/generated/` (checked in, reproducible)
- local executable / ISO → `profiles/<id>/game/` (**never committed**)
- notes and handoffs → `profiles/<id>/progress/` (git-ignored)

A framework change needs a **generic** justification: reproduce it on the framework tests, not just on your title.

---

## Ordering the work

1. **Identity first.** Pin the executable `sha256`. Every conclusion is conditional on it.
2. **Loader second.** `relocations.unsupported`/`invalid` must be zero before anything else is meaningful.
3. **Imports third.** Get `import_count` resolved-to-name as high as practical; unknown NIDs are implementable by NID, but knowing the name saves hours.
4. **Boot fourth.** Reach the first frame. Do not chase correctness of later systems yet.
5. **Media fifth.** File/UMD loading, then audio, then video (MPEG/Atrac are usually the deepest rabbit holes).
6. **Gameplay last.** It only becomes debuggable once the loop is stable.

---

## Anti-patterns

| Anti-pattern | Why it fails |
|--------------|--------------|
| Implementing 40 HLEs before first boot | You cannot tell which ones mattered |
| `ret0` for everything | Turns crisp blockers into diffuse late crashes |
| Regenerating the corpus to test one HLE change | Corpus rebuilds are expensive; HLE lives outside it |
| "Fixing" the decoder to accept unknown words | Hides data-as-code and corrupts coverage metrics |
| Profiling before correctness | Optimising a path that will be rewritten |
| Committing `game/` or `analysis/` dumps | Licence and repository-hygiene violation |

---

## Cross-references

- Concrete loop → `19-stripped-game-walkthrough.md`
- HLE rules → `04-hle-nid-imports.md`
- Boundaries → `02-allegrex-isa.md`, `05-ghidra-ghydramcp-guide.md`
- Diagnosis framework → `13-decisional-brain.md`
- Phase gates → `11-operational-phases.md`
