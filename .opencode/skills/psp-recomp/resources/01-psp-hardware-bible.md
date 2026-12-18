# 01 — PSP Hardware Bible

> **Use when:** you need to know what the hardware actually is before blaming the recompiler. Everything here is scoped to *what PSPRecomp must model*.
> **Authority:** hardware facts must be checked against PPSSPP sources or psdevwiki before you build a fix on them. Where this file conflicts with the checked-out tree, the tree wins.

---

## The SoC, in one screen

| Part | What it is | Why the recompiler cares |
|------|-----------|--------------------------|
| **Allegrex** | The main CPU: MIPS32 (R4000-class) + Sony extensions | Every recompiled instruction targets this |
| **VFPU** | Vector FPU, 128 × 32-bit registers | The hardest part of translation — see §VFPU |
| **FPU** | Scalar IEEE-754 single precision | `fpr[32]`, `fcr31` |
| **GE** | Graphics Engine | Command lists via `sceGe_user`, not a recompiled device |
| **Media Engine** | A **second** Allegrex-class core | Kernel-only; games never call it directly |
| **eDRAM** | 2 MB frame/vertex memory | Guest addresses, not host memory |
| **Main RAM** | 32 MB | `psprecomp::Runtime` defaults to exactly this |
| **UMD** | Optical drive | `sceUmdUser` HLE |
| **IOP-adjacent blocks** | Audio (SasCore/Atrac3plus), MPEG, Font, Utility | HLE surface, huge on the import list |

> ⚠️ **PSP is not PS2.** There is no Emotion Engine, no VU0/VU1, no GS, no VIF, no DMA controller for graphics, no IOP. If you find yourself reaching for PS2 concepts, stop — see `SKILL.md` §5.

---

## Allegrex (main CPU)

| Property | Value |
|----------|-------|
| Base ISA | MIPS32, R4000-class |
| Extensions | VFPU, FPU, and Allegrex-specific opcodes (`ext`, `ins`, `seb`, `seh`, `bitrev`, `wsbh`, `wsbw`, `rotr`, `clz`, `clo`, `max`, `min`, `movz`, `movn`) |
| Native host mapping | The PSP is **little-endian** — same as x86-64, so no byte-swap layer is needed |
| Caches | Separate I-cache and D-cache; **not modelled** by the recompiler (see below) |

**What the framework does and does not model.** From `src/decoder.cpp`, the accepted instruction classes are exactly the `psprecomp::OpcodeKind` enum. There is no separate "PSP CPU model" document that overrides the decoder — the decoder *is* the model.

### Caches and `CACHE`

`include/psprecomp/codegen_policy.hpp` decides this, and it is a deliberate design choice:

- `CACHE` → **emitted as a no-op.** Guest RAM is already coherent in the host mapping; treating it as a host sync point would be wrong.
- `SYNC` → **a real ordering operation** (`memory_barrier()`).

Do not "restore" cache emulation. A `CACHE` instruction is a hint that costs nothing here.

---

## VFPU — the part that will bite you

The VFPU has **128 × 32-bit registers**, and the same physical storage is addressed through overlapping views: **scalar (S)**, **vector (V)**, and **matrix (M)**. A single VFPU instruction can therefore read or write a 4×4 matrix starting at any register.

**Current framework state (verified, `allegrex_context.hpp`):**

```cpp
// VFPU is represented as 128 scalar lanes for now. The physical PSP
// register views overlap; the final lowering layer will provide S/V/M views.
std::array<float, 128> vfpu{};
std::array<std::uint32_t, 16> vfpu_ctrl{};
```

Consequences you must respect:

1. **The 128-lane backing store is not the same thing as full VFPU semantics.** If a generated function depends on matrix-view behaviour that the lowering layer does not yet provide, the bug is in the *lowering*, not in the game.
2. **Do not reimplement matrix views in a profile.** That is framework work. Report it as a framework gap with a minimal reproduction.
3. `vfpu_ctrl[16]` holds the VFPU control words (prefix/state). Prefix instructions (`vpfx`) mutate per-instruction semantics — check the decoder before reasoning about an operand.

See `db-vfpu.md` for the instruction groups the decoder actually recognises.

---

## FPU

Single-precision, 32 registers, one control/status register (`fcr31`).

Verified detail worth remembering: **the FPU condition flag is bit 23 of `fcr31`.**

```cpp
bool fpu_condition() const noexcept { return (fcr31 & (1u << 23u)) != 0u; }
```

Conversion helpers in `AllegrexContext` already handle the awkward parts:

- `clamp_fpu_word(double)` — saturating float→word
- `round_ties_to_even(double)` — round-to-nearest-even
- `fpu_float_to_word(float, mode)` — mode-selectable conversion

**Do not hand-roll float→int in a profile.** Use the context helpers; they exist so every call site behaves identically.

---

## GE (Graphics Engine) and eDRAM

The GE is **not** recompiled and **not** emulated at the instruction level. Games drive it through:

- `sceGe_user` imports (`sceGeListEnQueue`, `sceGeListSync`, `sceGeDrawSync`, …), and
- **display lists** — packed command buffers in guest RAM that a real GE would consume.

In this project that whole path belongs to the **profile host**: a profile decides how display lists become host draw calls. The framework supplies the memory and the HLE entry point; it does not provide a renderer.

Practical consequences:

| Symptom | First suspect |
|---------|---------------|
| Nothing on screen, no crash | `sceGe_user` HLE returning success without queueing anything |
| Garbage geometry | Display-list decode (GE command format), not the CPU translation |
| Correct geometry, wrong colours/blend | GE render-state decode (texture/blend/alpha) |
| Everything black but drawing runs | Framebuffer address/stride in the host presenter |
| Flicker / tearing | Present timing relative to `sceDisplay` vblank HLE |

eDRAM is **guest-addressed**. Never assume a guest framebuffer pointer is a valid host pointer; go through `GuestMemory`.

---

## Main RAM

`Runtime`'s constructor default is the hardware number:

```cpp
explicit Runtime(std::uint32_t ram_size = 32u * 1024u * 1024u);
```

Later PSP models add extra RAM used mainly as UMD cache. **Do not "upgrade" the default** to model a PSP-2000+ — titles written for 32 MB must keep failing the same way they fail on hardware.

---

## What the framework does *not* model

Being explicit here prevents a whole class of wasted sessions:

- **No kernel.** `syscall` is decoded (`OpcodeKind::Syscall`) but there is no syscall table — user-mode titles reach the OS through **HLE imports**, not syscalls.
- **No MMU/TLB emulation surface.** Address translation is the host mapping in `GuestMemory`.
- **No cache model.** See above.
- **No Media Engine.** Second core, kernel-side only.
- **No UMD timing model.** `sceUmdUser` is HLE; "fast" reads are expected and can change guest behaviour (see `19-stripped-game-walkthrough.md` — the same class of bug the PS2 project hit with instantaneous file I/O).
- **No hardware audio DSP.** SasCore/Atrac3plus are HLE implementations in the profile.

---

## Cross-references

- Instruction set as implemented → `02-allegrex-isa.md`, `db-allegrex-isa.md`
- VFPU groups → `db-vfpu.md`
- Addresses → `db-memory-map.md`
- GE command handling → `db-ge.md`, `07-psp-code-patterns.md`
- Runtime/CPU state → `17-psprecomp-runtime.md`, `20-allegrex-context-layout.md`
