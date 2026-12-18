# db-psp-index — Master Router

> **Rule:** load on demand. Never read every `db-*` file in one session.

---

## By question

| Question | File |
|----------|------|
| What instruction is this / is it supported? | `db-allegrex-isa.md` |
| Why does a VFPU instruction look wrong? | `db-vfpu.md` |
| What address is that / where does the guest live? | `db-memory-map.md` |
| What is this NID / which library? | `db-nids.md` |
| Why is there no syscall table? | `db-syscalls.md` |
| How do display lists / GE registers work? | `db-ge.md` |
| ELF/PRX/module/relocation structure | `db-modules.md` |
| Where do I verify an external fact? | `08-debugging-and-references.md` |

## By symptom

| Symptom | File |
|---------|------|
| `Runtime::unsupported` fired | `db-allegrex-isa.md`, then `02-allegrex-isa.md` |
| VFPU translation garbage | `db-vfpu.md`, then `01-psp-hardware-bible.md` §VFPU |
| Import unresolved / NID `0x0` | `db-nids.md`, then `04-hle-nid-imports.md` |
| Bad pointer / guest RAM mismatch | `db-memory-map.md` |
| Nothing renders | `db-ge.md`, then `07-psp-code-patterns.md` §5 |
| Loader rejects input / relocations unsupported | `db-modules.md`, then `14-psp-elf-prx-pbp.md` |

## By phase

| Phase | Primary | Supporting |
|-------|---------|-----------|
| Identity / loader | `14-psp-elf-prx-pbp.md` | `db-modules.md` |
| Analysis | `15-psp-analyze.md` | `db-allegrex-isa.md` |
| Generation | `16-psp-recomp.md` | `02-allegrex-isa.md` |
| HLE | `04-hle-nid-imports.md` | `db-nids.md` |
| Runtime | `17-psprecomp-runtime.md` | `20-allegrex-context-layout.md` |
| Rendering | `db-ge.md` | `07-psp-code-patterns.md` §5 |
| Debugging | `12-ppsspp-debugging.md` | `13-decisional-brain.md` |

---

## Deliberately absent

The PS2 skill shipped large reference dumps (hardware registers, syscall tables, VU encodings). This PSP set does **not**, because:

- the decoder in `src/decoder.cpp` is authoritative for instructions,
- `configs/nids.csv` + your title's `imports.csv` are authoritative for imports,
- GE register details are revision-sensitive and change under you.

A plausible-looking invented table would be quoted as fact by the next session. `08-debugging-and-references.md` lists where to verify instead.
