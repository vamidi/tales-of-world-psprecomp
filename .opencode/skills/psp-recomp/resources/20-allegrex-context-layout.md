# 20 — `AllegrexContext` Layout and Helpers

> **Use when:** you are writing HLE or an override and need to know exactly where a value lives.
> **Verified against:** `include/psprecomp/allegrex_context.hpp`.

---

## The struct

```cpp
struct alignas(16) AllegrexContext {
    std::array<std::uint32_t, 32> gpr{};   // $0..$31
    std::uint32_t hi{};
    std::uint32_t lo{};
    std::uint32_t pc{};
    std::array<float, 32> fpr{};           // COP1 $f0..$f31
    std::uint32_t fcr31{};                 // FPU control/status

    // VFPU is represented as 128 scalar lanes for now. The physical PSP
    // register views overlap; the final lowering layer will provide S/V/M views.
    std::array<float, 128> vfpu{};
    std::array<std::uint32_t, 16> vfpu_ctrl{};
};
```

That is the **whole** state. There is no separate bank for the Media Engine, no shadow register file, and no per-thread context inside it — threading lives above this.

---

## Register conventions

| Register | Index | Role |
|----------|-------|------|
| `$zero` | 0 | Hardwired zero |
| `$at` | 1 | Assembler temporary |
| `$v0`–`$v1` | 2–3 | Return values |
| `$a0`–`$a3` | 4–7 | Arguments 0–3 |
| `$t0`–`$t7` | 8–15 | Caller-saved temporaries |
| `$s0`–`$s7` | 16–23 | Callee-saved |
| `$t8`–`$t9` | 24–25 | More temporaries |
| `$k0`–`$k1` | 26–27 | Kernel reserved |
| `$gp` | 28 | Global pointer (small-data base) |
| `$sp` | 29 | Stack pointer |
| `$fp` | 30 | Frame pointer |
| `$ra` | 31 | Return address |

### HLE call convention (memorise this)

| Item | Location |
|------|----------|
| Args 0–3 | `ctx.gpr[4]` … `ctx.gpr[7]` |
| Args 4+ | Guest stack at `ctx.gpr[29]` |
| Return | `ctx.gpr[2]` (`$v0`) |
| 64-bit return | `$v0`/`$v1` (`gpr[2]`/`gpr[3]`) |
| Pointers | **Guest addresses** — resolve through `Runtime::memory()` |
| Error | Negative PSP error code in `$v0` |

> `gpr[0]` must stay zero. If you ever assign to it, you have an indexing bug — the recompiler and the guest both assume it reads as 0.

---

## FPU

`fpr[32]` holds single-precision values as `float`. Bit-exactness matters, so use the bit accessors rather than casting floats around:

```cpp
std::uint32_t fpr_bits(std::uint32_t index) const;          // float -> raw bits
void set_fpr_bits(std::uint32_t index, std::uint32_t value); // raw bits -> float
```

`fpr_bits` overloads `std::bit_cast` — it does **not** round, clamp, or normalise. That is the point.

### Condition flag

```cpp
bool fpu_condition() const;                 // (fcr31 & (1u << 23u)) != 0u
void set_fpu_condition(bool value);
```

**`fcr31` bit 23** is the FPU condition flag used by `bc1t`/`bc1f` and by `c.eq.s`-style compares. If you are debugging a float branch that "sometimes" goes the wrong way, check which side sets bit 23.

### Conversion helpers

| Helper | Behaviour |
|--------|-----------|
| `clamp_fpu_word(double)` | Saturates to `int32` range |
| `round_ties_to_even(double)` | Round-to-nearest-even |
| `fpu_float_to_word(float, mode)` | Mode-selecting float→word |

Never hand-roll these in a profile: identical guest code must produce identical results everywhere.

---

## VFPU — read the caveat, not just the fields

```cpp
std::array<float, 128> vfpu;      // 128 scalar lanes
std::array<std::uint32_t, 16> vfpu_ctrl;
```

The header comment is a statement of current capability:

> *"VFPU is represented as 128 scalar lanes for now. The physical PSP register views overlap; the final lowering layer will provide S/V/M views."*

What this means in practice:

1. **The storage is 128 lanes; the semantics are not yet full VFPU.** Matrix/vector views are a lowering-layer gap.
2. **`vfpu_ctrl[16]`** carries VFPU control state (prefix/status). Prefix instructions mutate the meaning of the next instruction — do not reason about a VFPU operand without checking `Vpfx`.
3. **Do not implement S/V/M views in a profile.** That is framework work, and a profile-local version would diverge from every other title.
4. If a translation depends on matrix behaviour and misbehaves, the bug report is "lowering gap at address X with this instruction word", not "the game is wrong".

See `db-vfpu.md` for the instruction groups the decoder recognises.

---

## `hi` / `lo`

32-bit each, unlike the PS2's 64-bit pairs. `mult`/`multu`/`div`/`divu` write them; `mfhi`/`mflo`/`mthi`/`mtlo` move them; `ext`/`ins` and the shift instructions interact with `sa`-style immediates but store nothing here.

If a division result looks wrong, check whether the guest used `div` (signed) vs `divu` (unsigned) before blaming the context.

---

## `pc`

The context `pc` is the guest program counter used by the dispatcher. Rules:

- Reads during HLE tell you the **call site**, which is the single most useful piece of context you can log.
- Writes are the runtime's business. Do not "return" from HLE by assigning `pc` — the runtime owns dispatch.
- For a dead address, log `ctx.pc` plus `gpr[31]` (`$ra`) and the last few stack words.

---

## Debugging a context

There is no `dump()` helper on this struct (unlike the PS2 context). Write a temporary logger in your profile host, and keep it bounded:

```cpp
void log_context(const psprecomp::AllegrexContext &ctx, const char *tag) {
    std::fprintf(stderr, "[%s] pc=%08X ra=%08X sp=%08X a0=%08X a1=%08X v0=%08X\n",
                 tag, ctx.pc, ctx.gpr[31], ctx.gpr[29],
                 ctx.gpr[4], ctx.gpr[5], ctx.gpr[2]);
}
```

Log **registers**, not raw memory dumps — memory goes stale and bloats output (`SKILL.md` §9).

---

## Field-group summary

| Group | Fields | Notes |
|-------|--------|-------|
| GPR | `gpr[32]` | `gpr[0]` always 0 |
| HI/LO | `hi`, `lo` | 32-bit each |
| Control | `pc` | Runtime-owned |
| FPU | `fpr[32]`, `fcr31` | Bit-exact via `fpr_bits`; condition = bit 23 |
| VFPU | `vfpu[128]`, `vfpu_ctrl[16]` | 128 lanes; **S/V/M views pending** |

---

## Cross-references

- Instruction semantics → `02-allegrex-isa.md`
- VFPU groups → `db-vfpu.md`
- Runtime API → `17-psprecomp-runtime.md`
- HLE conventions → `04-hle-nid-imports.md`
