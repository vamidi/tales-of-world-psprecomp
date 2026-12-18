# db-vfpu — VFPU Reference and Current Limits

> **Authority:** `src/decoder.cpp` for decoding, `include/psprecomp/allegrex_context.hpp` for state.
> **Read first:** `01-psp-hardware-bible.md` §VFPU. This file assumes you know the storage is 128 scalar lanes.

---

## Mental model

The VFPU has 128 physical registers addressed through **overlapping views**:

| View | Granularity | Meaning |
|------|-------------|---------|
| **S** (scalar) | 1 float per register | `S000`–`S127` |
| **V** (vector) | 4 floats | A vector starts at any register, with optional "swizzle" masks |
| **M** (matrix) | 4×4 floats | A matrix starts at any register |

Two things follow, and they are the source of nearly every VFPU bug:

1. **A single instruction can touch 16 registers.** `vmmul` multiplies two 4×4 matrices.
2. **Register *numbering* is not register *storage*.** `M000` and `S000` refer to the same bytes.

---

## Current framework capability (verified)

```cpp
// VFPU is represented as 128 scalar lanes for now. The physical PSP
// register views overlap; the final lowering layer will provide S/V/M views.
std::array<float, 128> vfpu{};
std::array<std::uint32_t, 16> vfpu_ctrl{};
```

| Capability | Status |
|-----------|--------|
| 128-lane floating storage | ✅ Present |
| Scalar (`lv.s` / `sv.s` / `mfv` / `mtv`) | ✅ Decoded |
| Vector ops on a 4-lane span | ⚠️ Decoded; view semantics are the lowering's job |
| Matrix ops (`vmmul`, `vtfm`) | ⚠️ Decoded; 4×4 view lowering is the gap |
| Prefix state (`vpfx*`) | ✅ Stored in `vfpu_ctrl` |
| Full S/V/M view lowering | ❌ Not yet (stated in header) |

**Do not implement view lowering in a profile.** It is framework work; a profile-local version would diverge from every other title.

---

## Instruction groups the decoder recognises

| Mnemonic | Kind | Notes |
|----------|------|-------|
| `vadd`, `vsub`, `vdiv` | `VfpuVec3` | Opcode range `0x18`, ops 0/1/7 |
| `vmul` | `VfpuVec3` | Opcode range `0x19`, op 0 |
| `vdot` | `Vdot` | Dot product |
| `vscl` | `Vscl` | Scale by scalar |
| `vhdp` | `Vhdp` | Homogeneous dot product |
| `vcmp` | `Vcmp` | Compare → condition register |
| `vmin`, `vmax` | `Vminmax` | |
| `vscmp`, `vsge`, `vslt` | `VfpuCompare3` | 3-way compare family |
| `vmov`, `vabs`, `vneg` | `VfpuUnary` | Ops 0/1/2 |
| `vrcp`, `vrsq`, `vsin`, `vcos` | `VfpuUnary` | Ops 16–19 |
| `vcst` | `Vcst` | Hardware constant fill |
| `vocp` | `Vocp` | Sign-copy |
| `vmidt`, `vmzero`, `vmone` | `VfpuMatrixInit` | Matrix init |
| `vmmul` | `Vmmul` | 4×4 × 4×4 |
| `vtfm` | `Vtfm` | Transform (matrix × vector) |
| `vmscl` | `Vmscl` | Matrix scale |
| `vrot` | `Vrot` | Rotation |
| `viim.s`, `vfim.s` | `Viim`, `Vfim` | Immediate |
| `vpfxs`, `vpfxt`, `vpfxd` | `Vpfx` | Prefixes — **stateful** |
| `vf2h`, `vh2f` | `Vf2h`, `Vh2f` | Half ↔ float |
| `vf2in`, `vf2iz`, `vf2iu`, `vf2id` | `Vf2i` | Float → int variants |
| `vi2f` | `Vi2f` | Int → float |
| `vuc2i`, `vc2i`, `vus2i`, `vs2i` | `Vx2i` | Colour/int widening |
| `lv.s`, `sv.s` | `Lvs`, `Svs` | Scalar load/store |
| `lv.q`, `sv.q` | `Lvq`, `Svq` | Quad load/store |
| `vflush` | `Vflush` | Flush |

Unrecognised operations inside a recognised range decode to a **generic** kind with mnemonic `vfpu0`, `vfpu1`, `vfpu3`, or `vfpu`.

---

## Prefix instructions are stateful

`vpfxs` / `vpfxt` / `vpfxd` modify how the **next** vector instruction interprets its operands (source select, target mask, saturation). They are not no-ops and not reorderable.

If a translation uses the right opcode but produces the wrong lanes, check whether the preceding prefix was honoured before blaming the arithmetic.

`vfpu_ctrl[16]` holds this state.

---

## Reading a VFPU operand

You cannot read a `DecodedInstruction`'s `rs/rt/rd` and assume scalar semantics. The same bits encode a register **and** a view. Practical procedure:

1. `dump_function <elf> <addr> N` — get the mnemonic and raw word.
2. Read the decoder case for that mnemonic in `src/decoder.cpp`.
3. Only then reason about which lanes are involved.

Skipping step 2 is how sessions get lost.

---

## Symptoms and their real cause

| Symptom | Likely cause |
|---------|--------------|
| Wrong float results, no `unsupported` | Generic `vfpu*` fallback (op not enumerated) |
| Correct values, wrong lanes | View/swizzle lowering gap |
| Matrix math garbage | `vmmul`/`vtfm` view lowering |
| Values correct until a branch | `vcmp`/`bvf` condition path |
| Everything correct then a single frame is wrong | Prefix not applied before that instruction |

---

## What to report when it is a framework gap

A useful report contains:

```
Address:   0x08XXXXXX
Word:      0xXXXXXXXX
Mnemonic:  vmmul (decoder) / expected vmmul
Context:   lv.q into M000 at 0x..., result used by vtfm at 0x...
Observed:  lanes 2/3 swapped vs PPSSPP
Expected:  <specific>
```

That is actionable. "VFPU is broken" is not.

---

## Cross-references

- Storage and the S/V/M caveat → `01-psp-hardware-bible.md`
- Instruction table → `db-allegrex-isa.md`
- Context fields → `20-allegrex-context-layout.md`
- External verification → `08-debugging-and-references.md`
