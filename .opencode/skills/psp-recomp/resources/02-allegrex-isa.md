# 02 — Allegrex ISA and Honest Translation Boundaries

> **Use when:** a generated translation looks wrong, an instruction is "unsupported", or you are about to reason about delay slots / VFPU / COP0.
> **Authority:** `include/psprecomp/decoder.hpp` is the real list. This file explains it.

---

## The decoder is the ground truth

`psprecomp::decode_allegrex(std::uint32_t)` returns a `DecodedInstruction`. If an opcode is not in `OpcodeKind`, it decodes as `Unsupported` and the analyzer counts it.

That count is not noise — it is your **coverage report**. In the bundled `tow-3` analysis, `unsupported_instruction_occurrences` was **7,350,328**. Treat a large number as "the decoder is walking data", not necessarily "7 million real instructions are missing" (see the caveat in §Interpreting the report).

---

## Instruction classes the decoder recognises

Taken directly from `OpcodeKind`:

| Group | Kinds |
|-------|-------|
| **Immediate / logical** | `Addiu`, `Slti`, `Sltiu`, `Andi`, `Ori`, `Xori`, `Lui` |
| **ALU (3-reg)** | `Add`, `Addu`, `Sub`, `Subu`, `And`, `Or`, `Xor`, `Nor`, `Slt`, `Sltu` |
| **Allegrex min/max/cond-move** | `Max`, `Min`, `Movz`, `Movn` |
| **Shifts** | `Sll`, `Srl`, `Sra`, `Rotr`, `Sllv`, `Srlv`, `Srav`, `Rotrv` |
| **Bit manipulation** | `Clz`, `Clo`, `Ext`, `Ins`, `Seb`, `Seh`, `Bitrev`, `Wsbh`, `Wsbw` |
| **Ordering** | `Sync` (real barrier), `Cache` (no-op — see `01-psp-hardware-bible.md`) |
| **Load/store** | `Lw`, `Lwl`, `Lwr`, `Sw`, `Swl`, `Swr`, `Lh`, `Lhu`, `Sh`, `Lb`, `Lbu`, `Sb`, `Lwc1`, `Swc1` |
| **Branches** | `Beq`, `Bne`, `Beql`, `Bnel`, `Blez`, `Bgtz`, `Blezl`, `Bgtzl`, `Bltz`, `Bgez`, `Bltzl`, `Bgezl`, `Bltzal`, `Bgezal`, `Bltzall`, `Bgezall` |
| **Jumps** | `J`, `Jal`, `Jr`, `Jalr` |
| **HI/LO** | `Mfhi`, `Mflo`, `Mthi`, `Mtlo`, `Mult`, `Multu`, `Div`, `Divu` |
| **COP1 move/control** | `Mfc1`, `Mtc1`, `Cfc1`, `Ctc1` |
| **FPU arithmetic** | `AddS`, `SubS`, `MulS`, `DivS`, `SqrtS`, `AbsS`, `MovS`, `NegS` |
| **FPU convert/round** | `RoundWS`, `TruncWS`, `CeilWS`, `FloorWS`, `CvtWS`, `CvtSW`, `FpuCompare` |
| **FPU branches** | `Bc1f`, `Bc1t`, `Bc1fl`, `Bc1tl`, `Bvf`, `Bvt`, `Bvfl`, `Bvtl` |
| **VFPU** | `Mfv`, `Mtv`, `Vpfx`, `Viim`, `Vfim`, `Vh2f`, `Vf2h`, `Vf2i`, `Vi2f`, `Vx2i`, `VmidT`, `Vmmov`, `VfpuMatrixInit`, `Vidt`, `Vcst`, `Vocp`, `VfpuHorizontal`, `Vrot`, `Vtfm`, `VfpuVectorInit`, `VfpuVec3`, `Vscl`, `Vdot`, `Vhdp`, `Vcmp`, `Vminmax`, `VfpuCompare3`, `Vcmov`, `VfpuUnary`, `Vmmul`, `Vmscl`, `VcrossQuat`, `Lvs`, `Svs`, `Lvq`, `Svq` |
| **System** | `Syscall` (decoded, **not** handled — no kernel), `Vflush`, `Unsupported` |

---

## Delay slots are real

`DecodedInstruction::has_delay_slot()` and `is_control_flow()` exist because the architecture has them. The analyzer tracks them explicitly: `FunctionAnalysis::labels` records decoded addresses **excluding delay slots**, while `entry_labels` records function entries and block/return continuations.

Practical rules:

1. **Never move code across a branch's delay slot.** It executes on both paths.
2. A `jr $ra` in a delay slot of another branch is legal and appears in real games. Do not "simplify" it away.
3. `entry_labels` is why resume points exist — a mid-function address can legitimately be entered (return continuations, switch targets). If a return lands somewhere the function table doesn't know, you get a missing-function death, not a CPU bug.

---

## Interpreting the analysis report honestly

`psp_analyze` reports:

| Field | Meaning | How to read it |
|-------|---------|----------------|
| `function_count` | Seeds analyzed | Not the same as "real source functions" |
| `unique_instruction_labels` | Distinct addresses decoded as instructions | Over-counts if data is walked |
| `basic_block_count_with_overlap` | Blocks summed across functions | Overlap is normal for shared tails |
| `indirect_call_sites` | `jalr` sites | Each is a dispatch you must support |
| `unsupported_instruction_occurrences` | Times `OpcodeKind::Unsupported` was hit | **Coverage signal, not a bug count** |
| `overlapping_label_occurrences` | Same address decoded under multiple functions | Expected with shared epilogues |
| `truncated_functions` | Hit `max_instructions_per_function` (default 131072) | Boundary problem — fix seeds, not the decoder |

`tow-3` reference run (Tales of the World: Radiant Mythology 3, `NPJH50353`): 18,505 functions, 19,837 indirect call sites, 153 truncated functions. A truncated function is the one number that usually *is* your fault — it means a seed's walk ran into the next function.

---

## COP0 / privileged code

`OpcodeKind` has **no** COP0 move/eret kinds. That is expected: PSP *user-mode* titles reach the kernel through imports (HLE), not through COP0 pokes. If a translation needs COP0, you are looking at:

- a kernel-mode module the profile should not be recompiling, or
- data being decoded as code (go fix the function seeds).

Do not add speculative COP0 semantics to "make it compile".

---

## Arithmetic correctness rules

| Operation | Rule |
|-----------|------|
| `Add`/`Sub` | Trap on signed overflow → `Runtime::arithmetic_overflow(pc, instruction)` |
| `Addu`/`Subu` | Wrap, never trap |
| FPU round/convert | Use `AllegrexContext::round_ties_to_even` / `clamp_fpu_word` / `fpu_float_to_word` |
| FPU condition | `fcr31` bit 23, via `fpu_condition()` / `set_fpu_condition()` |
| `CACHE` | Emit nothing (coherent host memory) |
| `SYNC` | Emit `memory_barrier()` |
| Unsupported | `Runtime::unsupported(pc, instruction, reason)` — do **not** silently NOP |

The last row matters: `Runtime::unsupported()` is a deliberate, greppable failure. Replacing it with a silent no-op converts a loud, localised bug into a silent, distant one.

---

## Cross-references

- Instruction reference table → `db-allegrex-isa.md`
- VFPU groups → `db-vfpu.md`
- CPU state fields → `20-allegrex-context-layout.md`
- Caches/`CACHE` policy → `01-psp-hardware-bible.md`
- Translation pipeline → `16-psp-recomp.md`
