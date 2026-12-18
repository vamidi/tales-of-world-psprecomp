# db-allegrex-isa — Instruction Reference (as implemented)

> **Authority:** `src/decoder.cpp` / `include/psprecomp/decoder.hpp`. This table describes what the project decodes, not what the ISA theoretically contains.

---

## Base MIPS32 + Allegrex

| Mnemonic | Kind | Notes |
|----------|------|-------|
| `addiu`, `slti`, `sltiu`, `andi`, `ori`, `xori`, `lui` | immediates | `lui`+`addiu`/`ori` pairs form addresses |
| `add`, `addu`, `sub`, `subu` | ALU | `add`/`sub` **trap** on overflow; `addu`/`subu` wrap |
| `and`, `or`, `xor`, `nor` | ALU | |
| `slt`, `sltu` | compare | Signed vs unsigned |
| `sll`, `srl`, `sra`, `sllv`, `srlv`, `srav` | shift | |
| `lw`, `lwl`, `lwr`, `sw`, `swl`, `swr` | word memory | Unaligned pairs are real |
| `lh`, `lhu`, `sh`, `lb`, `lbu`, `sb` | sub-word memory | |
| `beq`, `bne`, `blez`, `bgtz`, `bltz`, `bgez` | branch | Both `likely` forms present |
| `j`, `jal`, `jr`, `jalr` | jump | `jalr` sites are dispatches |
| `mfc1`, `mtc1`, `cfc1`, `ctc1` | COP1 move | |
| `mult`, `multu`, `div`, `divu` | HI/LO | |
| `mfhi`, `mflo`, `mthi`, `mtlo` | HI/LO move | |
| `syscall` | system | **Decoded only — no kernel** (`db-syscalls.md`) |

## Allegrex-specific

| Mnemonic | Kind | Notes |
|----------|------|-------|
| `max`, `min` | min/max | |
| `movz`, `movn` | conditional move | Move if zero / non-zero |
| `rotr`, `rotrv` | rotate | |
| `clz`, `clo` | count leading zeros/ones | |
| `ext`, `ins` | bitfield extract/insert | |
| `seb`, `seh` | sign-extend byte/half | |
| `bitrev` | bit reverse | |
| `wsbh`, `wsbw` | byte-swap half/word | |
| `cache` | hint | **Emitted as a no-op** (coherent host RAM) |
| `sync` | barrier | **Real** `memory_barrier()` |

## FPU (COP1)

| Group | Mnemonics |
|-------|-----------|
| Arithmetic | `add.s`, `sub.s`, `mul.s`, `div.s`, `sqrt.s`, `abs.s`, `mov.s`, `neg.s` |
| Convert/round | `round.w.s`, `trunc.w.s`, `ceil.w.s`, `floor.w.s`, `cvt.w.s`, `cvt.s.w` |
| Compare | `c.eq.s` and friends → `FpuCompare` |
| Branch | `bc1f`, `bc1t`, `bc1fl`, `bc1tl`, **`bvf`, `bvt`, `bvfl`, `bvtl`** |

> The `bvf`/`bvt` family are **VFPU condition** branches, not FPU — they appear in the FPU branch group in the decoder but test VFPU state. Do not confuse them with `bc1t`.

## VFPU

See `db-vfpu.md` — the VFPU set is large enough to warrant its own file.

---

## Branch delay slots

`DecodedInstruction::has_delay_slot()` and `is_control_flow()` are the authority. Practical rules:

1. The delay slot executes on **both** paths.
2. A `jr` may appear **inside** a delay slot.
3. Never reorder across a delay slot.
4. `FunctionAnalysis::labels` excludes delay slots; `entry_labels` includes entry/return continuations.

---

## `Unsupported` and generic fallbacks are signals

| Situation | Meaning |
|-----------|---------|
| `OpcodeKind::Unsupported` | Not decoded at all |
| `OpcodeKind::Vfpu` with mnemonic `vfpu0` / `vfpu1` / `vfpu3` / `vfpu` | Recognised VFPU **range**, unrecognised operation |
| `OpcodeKind::Vflush` | `vflush` — usually harmless |

`vfpu0`/`vfpu1`/`vfpu3` are the generic buckets for VFPU operation codes the decoder does not enumerate. Seeing them is a **coverage question**, not automatically a bug — but if a title relies on the missing operation, you will get wrong arithmetic with no `unsupported` call.

**Diagnostic:** `dump_function <elf> <addr> 20` and look for a generic mnemonic where you expected real arithmetic.

---

## Verification commands

```bash
dump_function <elf> 0x08804128 40        # authoritative decode
```

Compare with PPSSPP Disassembly only to *find* candidates. The repo decoder decides.

---

## Cross-references

- Translation rules → `02-allegrex-isa.md`
- VFPU → `db-vfpu.md`
- CPU state → `20-allegrex-context-layout.md`
- Caches → `01-psp-hardware-bible.md`
