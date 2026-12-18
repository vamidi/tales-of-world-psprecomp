# db-memory-map — Guest Address Space

> **Two-tier honesty:** §A is verified from this repo. §B is commonly documented PSP layout — confirm before building on it.

---

## A. Verified in this repository

| Fact | Value | Source |
|------|-------|--------|
| Default user load base | `0x08804000` | `kDefaultPspUserLoadBase` in `elf32.hpp` |
| Guest RAM size | 32 MB | `Runtime` / `GuestMemory` default ctor |
| `tow-3` load base | `0x08804000` | analysis report |
| `tow-3` entry | `0x08804128` | analysis report |
| `tow-3` module `gp` | `0x08DA2070` | module info |
| `tow-3` stub range | `0x08B204EC` – `0x08B21538` | module info |
| `tow-3` module info address | `0x08B2153C` | analysis report |
| `tow-3` segment 0 | vaddr `0x08804000`, filesz `5,857,408`, memsz `18,592,596`, flags `7` | analysis report |

Derived from those numbers, and worth internalising:

- **`.text`+data occupy ~5.9 MB on file; the image spans ~18.6 MB in memory.** About 12.7 MB is zero-filled `.bss` at load. If a subsystem expects pre-initialised data there, that is a loader question, not a game bug.
- **`0x08B2xxxx` is the import stub window for this title.** A crash there is a binding problem. The window is *per module* — do not hardcode it for another game; read `stub_top..stub_end` from the report.
- **`gp` (`0x08DA2070`) is above the stub window**, in the small-data region. A wrong `gp` corrupts every `$gp`-relative access with no crash.

---

## B. Commonly documented PSP layout (verify before relying)

| Range (typical) | Contents | Status |
|-----------------|----------|--------|
| `0x00010000` – `0x00013FFF` | Scratchpad, 16 KiB | Commonly documented — verify |
| `0x04000000` – `0x041FFFFF` | VRAM / eDRAM, 2 MiB | Commonly documented — verify |
| `0x08000000` – `0x087FFFFF` | Kernel RAM, 8 MiB (low half) | Commonly documented — verify |
| `0x08800000` – `0x09FFFFFF` | **User RAM, 24 MiB** | Shape corroborated by `mcp-ppsspp` and PSPSDK usage |
| `0x08804000` | **Default EBOOT load base** | ✅ verified constant in this repo |
| `0x88xxxxxx` | Kernel mirror of `0x08xxxxxx` (same physical RAM) | Commonly documented — verify |
| `0xBC000000`+ | Hardware registers (cached alias `0x1C000000`) | Commonly documented — verify |

> **Total = 32 MiB:** 8 MiB kernel low half + 24 MiB user. That matches `Runtime`'s 32 MB default exactly, which is the check that makes this table worth trusting at all.
>
> **Why still caveated:** firmware version, model (1000/2000/3000/Go) and kernel/user mapping shift details. PPSSPP's memory-map source confirms a specific range fastest (`08-debugging-and-references.md`).

---

## How memory is actually accessed

```cpp
Runtime rt;                       // 32 MB
GuestMemory &mem = rt.memory();

mem.load32(addr);                 // and load8/load16
mem.store32(addr, value);         // and store8/16
mem.store_word_left/right(addr, v);  // swl/swr
mem.copy_in(addr, span);          // host -> guest
mem.copy_out(addr, span);         // guest -> host
mem.zero(addr, length);
mem.memory_barrier();             // SYNC
```

**Generated code** additionally uses `GuestMemory::AotFastView` (pre-resolved base + limits) and `aot_store*` fast paths with slow-path fallbacks.

Rules:

1. **A guest pointer is an integer, not a host pointer.** Resolve through `GuestMemory`.
2. **Bounds and alignment are real.** Unaligned 32-bit access is legal on MIPS but must go through the `lwl/lwr/swl/swr` paths.
3. **`AotFastView` is for generated code.** HLE uses the ordinary API.
4. **Changing `guest_memory.hpp` invalidates the whole generated corpus** (`10-agent-guardrails.md` §4).

---

## Addressing pitfalls

| Pitfall | Symptom | Check |
|---------|---------|-------|
| Wrong `load_base` | Every address off by a constant | Report `load_base` vs `0x08804000` |
| Wrong `gp` | Silent garbage from `$gp`-relative loads | Module info `gp` |
| Truncated dump | Holes in `.text` | `filesz` vs segment list |
| Assuming 64 MB | Allocation failures that hardware would not have | `Runtime` ctor default |
| Host pointer cast | Crash inside HLE or silent corruption | Grep for `reinterpret_cast` on guest values |

---

## Cross-references

- ELF/segment structure → `db-modules.md`
- Runtime memory API → `17-psprecomp-runtime.md`
- Context fields → `20-allegrex-context-layout.md`
- External verification → `08-debugging-and-references.md`
