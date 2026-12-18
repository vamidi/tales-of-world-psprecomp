# 08 — References and Where to Verify Things

> **Use when:** you need a fact this skill does not own, or you are about to assert a hardware detail from memory.
> **Principle:** this skill teaches *method*. Hardware numbers and NID tables drift; the sources below do not.

---

## Tier 1 — this repository (always authoritative)

| Path | Owns |
|------|------|
| `include/psprecomp/*.hpp` | The real API and state layout |
| `src/decoder.cpp` | What instruction semantics actually exist |
| `src/runtime.cpp` | Dispatch, chaining, visibility boundaries, imports |
| `src/elf32.cpp` | ELF/PRX parsing, relocations, module info, import scan |
| `src/guest_memory.cpp` | Address mapping, AOT fast paths, host pointers |
| `tools/*.cpp` | CLI surface of `psp_analyze` / `psp_recomp` / `dump_function` |
| `docs/ARCHITECTURE.md` | Framework vs profile boundary |
| `docs/PROFILE_GUIDE.md` | How a profile must be structured |
| `docs/SOURCE_PROVENANCE.md` | Licensing/decryption rules |
| `profiles/vcs/` | The one reference implementation that works |
| `tests/test_main.cpp` | What "correct" is enforced to mean |

**Rule:** if this skill and the tree disagree, the tree wins and the skill should be fixed.

---

## Tier 2 — the executable under analysis

| Artifact | What it proves |
|----------|----------------|
| `psp_analyze` report (`sha256`, `load_base`, relocations) | Identity and loadability |
| `*_imports.csv` | The HLE workload |
| `*_function_seeds.csv` / `*_functions_auto.csv` | Boundary quality |
| `dump_function` output | Exact instruction decoding |

Pin the `sha256` in the state file. An unpinned input makes every measurement unfalsifiable.

---

## Tier 3 — external references

Use these for facts the repo does not contain. Check the *specific* claim, never "the general idea".

| Topic | Source | Caveat |
|-------|--------|--------|
| Hardware behaviour, timing, edge cases | **PPSSPP** sources | The best available oracle; still an emulator |
| Registers, memory map, NIDs, module format | **psdevwiki** (pspdev wiki) | Community-maintained; cross-check |
| SDK function contracts | **PSPSDK** headers (`pspdev/pspsdk`) | Authoritative for signatures and error codes |
| NID→name data | PSPSDK `.exp`/stubs, or the project's `configs/nids.csv` | NID is `SHA-1(name)[0..3]` little-endian |
| GE command encoding | psdevwiki GE page + PPSSPP `GPU/` | Version-sensitive; several GE revisions exist |
| VFPU semantics | PPSSPP `Core/MIPS/VFPU*`, PSPSDK VFPU macros | Matrix views are the subtle part |
| Allegrex ISA | MIPS32 manuals + PPSSPP decoder + **`src/decoder.cpp`** | The repo decoder is the project's authority |

### How to cite a fact in your notes

Bad: *"GE supports 512×272."*
Good: *"Max display 480×272 for this title; verified against PPSSPP `Framebuffer` constants and the guest's `sceDisplaySetMode(480,272)` call site."*

The second form tells the next session whether to trust it.

---

## Sibling project — what to borrow and what to ignore

This skill was adapted from a PS2 static-recompilation skill. The **method** transfers; the **hardware does not**.

| Transferable | Not transferable |
|--------------|------------------|
| Layer-based diagnosis | EE/VU0/VU1/GS/VIF/DMA concepts |
| Triage ladder (`ret0` → contract → semantics) | PCSX2 debugger procedures |
| "Pin the input hash" discipline | PS2 memory constants and naming |
| Build-cost caution | 30k-file runner corpora |
| State-file protocol | PS2 syscall tables |

If a PSP problem seems to need a PS2 concept, the diagnosis is wrong — see `SKILL.md` §5.

---

## What this skill deliberately does not contain

| Missing | Why | Where to get it |
|---------|-----|-----------------|
| Full NID database | Changes per SDK; huge | PSPSDK / your title's `imports.csv` |
| Exhaustive GE register table | Revision-sensitive | psdevwiki / PPSSPP |
| Syscall number table | PSP user code does not use syscalls | `db-syscalls.md` |
| VFPU opcode truth table | Encoded in `decoder.cpp` | The decoder |
| Firmware/decryption details | Out of scope by policy | `docs/SOURCE_PROVENANCE.md` |

Writing a plausible-looking but unverified table here would be worse than writing nothing: it would be quoted as fact by the next session.

---

## Cross-references

- Memory addresses → `db-memory-map.md`
- Instruction groups → `db-allegrex-isa.md`
- VFPU → `db-vfpu.md`
- NIDs → `db-nids.md`
- Modules → `db-modules.md`
