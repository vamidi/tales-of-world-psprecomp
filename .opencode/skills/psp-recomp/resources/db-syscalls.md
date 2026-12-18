# db-syscalls — Syscalls vs Imports

> **Short version:** PSP *user-mode* code does not use syscalls to reach the OS. It calls **imports**. The decoder recognises `syscall`, but this framework has no syscall table.

---

## Why there is no syscall table here

`OpcodeKind::Syscall` exists because `syscall` is a legal decoded instruction — the recompiler must recognise it to translate or reject it. That is **not** the same as implementing it.

There is no kernel, no syscall dispatcher, and no numbering table in `psprecomp_core`. Adding one would be inventing an execution model the framework does not have.

---

## How PSP software really reaches the OS

```
guest code
   │  jal 0x08B2xxxx          <- an import stub in the module's stub table
   ▼
stub slot (stub_top..stub_end)
   │  (library, nid)
   ▼
Runtime::invoke_import / invoke_import_cached
   ▼
HleFunction registered by the profile
```

That is the whole contract. Every SDK call is an **import**, resolved by NID (`db-nids.md`).

| Concept | In this project |
|---------|-----------------|
| Kernel syscall | Not modelled |
| SDK import | **The** path — HLE by `(library, nid)` |
| Interrupt | Not modelled at instruction level |
| Exception | Not modelled beyond `Runtime::unsupported` / `arithmetic_overflow` |

---

## If you actually hit a `syscall`

| Situation | Meaning | Action |
|-----------|---------|--------|
| `syscall` in a function you are analyzing | Kernel-mode code, or data decoded as code | Check the seed; this is probably not a function |
| `syscall` reached at runtime | The corpus included kernel-side code | Boundary problem — exclude it |
| A title that genuinely needs a kernel service | Out of scope for the framework | HLE the *import* the game uses instead |

**Do not** add a fake syscall dispatcher that returns success. It will make kernel-path code proceed into state it cannot handle, producing a crash far from the cause.

---

## What to do instead

1. Find the import the surrounding code uses (`dump_function` around the call site).
2. Implement that import's contract (`04-hle-nid-imports.md`).
3. If the code path is genuinely kernel-only, document why and stop — do not force it.

---

## Threading is not a syscall layer

Newcomers sometimes expect a "syscall layer" to provide threads. In PSPRecomp, threading is **HLE**:

- `ThreadManForUser` exports (`sceKernelCreateThread`, `StartThread`, `WaitSema`, `SignalSema`, …) — see `configs/nids.csv`.
- The runtime does not schedule guest threads for you; the profile's HLE decides how threads map onto host execution and when blocking calls return.

This is the single largest source of family-D stalls (`06-game-porting-playbook.md`).

---

## Cross-references

- Import mechanism → `04-hle-nid-imports.md`
- NID table → `db-nids.md`
- Threading patterns → `07-psp-code-patterns.md` §7
- Decoder → `02-allegrex-isa.md`
