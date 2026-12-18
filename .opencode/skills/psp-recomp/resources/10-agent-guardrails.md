# 10 — Agent Guardrails: Mistake Taxonomy and Root-Cause Protocol

> **Use when:** you are about to change code, you just made a change that did not work, or you feel confident without evidence.

---

## §1 The five ways agents break this project

| # | Mistake | Real-world shape | Countermeasure |
|---|---------|------------------|----------------|
| 1 | **Hallucinated paths/APIs** | Calling `ps2_recomp`, `game.toml`, `R5900Context`, `registerFunction` | Open the header or run `--help`. Names in this repo: `psp_recomp`, CSV config, `AllegrexContext`, `register_function` |
| 2 | **Editing generated code** | "Just this once" patch in `profiles/*/generated/*.cpp` | Regenerate instead; fix the generator or the framework |
| 3 | **Clean build as a reflex** | `--clean-first` on a profile with a huge corpus | Incremental only; a clean profile build is a **decision** |
| 4 | **Symptom patching** | Adding a `ret0` HLE because the game got further | Identify the family (see `06-game-porting-playbook.md`) first |
| 5 | **Unfalsifiable claims** | "Should work now" without a run | Exit code + observed log line, or it did not happen |

---

## §2 Upstream awareness

You are working on a **framework + profiles** codebase adapted from upstream PSPRecomp. Before "fixing" framework behaviour:

1. Is the framework change generic? Reproduce it on `psprecomp_tests`, not only on your title.
2. Does it contradict `docs/ARCHITECTURE.md` or `docs/PROFILE_GUIDE.md`? Then it is probably profile work in disguise.
3. Is it a workaround for a **generated-corpus** problem? Fix the corpus.

A title-specific address in `src/` is a defect even if it makes your game boot.

---

## §3 Decision flowchart — "something is wrong"

```
Something is wrong
│
├─ Build fails?
│   ├─ First error is in a GENERATED file? → generator/decoder issue, not your edit
│   ├─ Missing symbol? → was the profile selected? (-DPSPRECOMP_PROFILE=)
│   ├─ Link error about a unit? → corpus/profile CMake mismatch
│   └─ Out of memory / MSVC internal error? → reduce /MP or per-unit opt (03 §Build-cost)
│
├─ Runs, dies at an address?
│   ├─ Address in stub range (≈0x08B2xxxx)? → import binding/HLE
│   ├─ `Runtime::unsupported` fired? → decoder gap OR data-as-code
│   ├─ Same PC forever? → family D: signal/timing, not translation
│   └─ Jumps into RAM with no file backing? → dynamic code (real limitation)
│
├─ Runs, no picture?
│   ├─ No `sceGe_user` calls logged? → game never reached drawing
│   ├─ Calls logged, no host draws? → profile renderer integration
│   └─ Host draws, black image? → framebuffer addr/stride/format in presenter
│
└─ Runs, no sound?
    ├─ `sceAudio` never called? → earlier blocker
    ├─ `sceSasCore`/`sceAtrac` called, silent? → HLE semantics
    └─ Audio callback never fires? → threading/signal path
```

---

## §4 Before writing ANY code

1. **Which layer owns this?** analyzer / generator / framework / profile host / host backend.
2. **What is the evidence?** A log line, a register dump, a report field — not an inference chain.
3. **What would prove me wrong?** If you cannot answer, you are guessing.
4. **What is the rebuild cost?** Generated corpus? Header? Only `src/`?
5. **Is the input pinned?** `sha256` in the state file.

### Header changes

Including a header from `include/psprecomp/` can rebuild `psprecomp_core`, every profile host file, **and** (if generated units include it) the whole corpus. That is the PSP analogue of the PS2 project's 30-hour rebuild.

`generated_units.hpp` includes `psprecomp/guest_memory.hpp` — touching `guest_memory.hpp` invalidates the entire corpus. **Ask before editing it.**

---

## §5 Verification ladder

Report which rung you actually reached. Never imply a higher rung.

| Rung | Evidence | Claim you may make |
|------|----------|--------------------|
| 0 | nothing run | "not run" |
| 1 | compiles | "compiles" |
| 2 | `psprecomp_tests` pass | "framework tests pass" |
| 3 | profile builds | "profile links" |
| 4 | profile launches, reaches a known log milestone | "boots to X" |
| 5 | observable behaviour matches PPSSPP | "behaves correctly at X" |

"The tests pass" is not "the game works". `SKILL.md` §5 says the same thing more bluntly.

---

## §6 Circuit breaker

After **3** failed attempts at the same symptom:

1. **Stop editing.**
2. Write down the hypothesis and the evidence for/against it.
3. Change the *class* of experiment (different layer, different probe), not the wording.
4. If still stuck, ask the user for the one fact you cannot detect locally.

Repeating a variant of the same patch is the most expensive failure mode available to you.

---

## §7 Red flags in your own reasoning

| Thought | Reality |
|---------|---------|
| "It should work now" | Then run it |
| "The decoder must be wrong" | `dump_function` says otherwise more often than not |
| "I'll patch the generated file temporarily" | It will be regenerated and you will lose it |
| "This HLE returns success, so it works" | Success is a binding test, not a behaviour test |
| "The game is stuck, so translation is broken" | Stuck-at-one-PC is usually a signal/timing gap |
| "Clean build will fix it" | It will cost hours and usually not fix it |
| "The NID matches, so the signature is right" | NID proves identity of the import, not the contract |

---

## Cross-references

- Diagnosis framework → `13-decisional-brain.md`
- Phase gates → `11-operational-phases.md`
- Failure families → `06-game-porting-playbook.md`
- Build gate → `SKILL.md` §4
