# 16 — `psp_recomp` Deep Dive

> **Use when:** generating a corpus, choosing between auto and manual mode, or reviewing generated output.
> **Verified against:** `tools/codegen_main.cpp`, `include/psprecomp/codegen_policy.hpp`, `profiles/tow-3/generated/generated_units.hpp`.

---

## Command (exact)

```text
psp_recomp <ELF> <functions.csv> <generated_manifest.cpp>
psp_recomp <ELF> --auto <generated_dir> [load_base_hex] [unit_span_bytes]
```

| Mode | Use when |
|------|----------|
| **auto** (`--auto`) | Normal case. Splits executable memory into fixed-span units. |
| **manual** (CSV) | You have a curated function map (e.g. Ghidra export) and want explicit boundaries |

`unit_span_bytes` controls how much guest code lands in each translation unit. Smaller = more units, faster per-file compile, more cross-unit chaining. Larger = fewer files, slower and heavier compiles. Defaults are sensible; only change it when the build machine demands it.

---

## Input CSV format (manual mode)

```csv
# name,address,size
name,address,size
module_start,0x08804000,0x00000100
```

Hex with `0x` prefix. The parser (`load_functions`) rejects unparseable rows with `Invalid hex value: …`.

This is exactly what `tools/ghidra/ExportPSPFunctions.java` emits, deliberately (`05-ghidra-ghydramcp-guide.md`).

---

## Output shape (verified)

`generated_units.hpp` declares, per unit index N:

```cpp
void recomp_unit_0000(Runtime &, AllegrexContext &);
void recomp_unit_0000_entry(Runtime &, AllegrexContext &, std::uint16_t,
                            GuestMemory::AotFastView &);
```

Two entry points per unit, and the difference matters:

| Function | Signature | Meaning |
|----------|-----------|---------|
| `recomp_unit_NNNN` | `(Runtime&, AllegrexContext&)` | Normal entry; runtime resolves memory the slow way |
| `recomp_unit_NNNN_entry` | `+ (uint16_t, GuestMemory::AotFastView&)` | Pre-resolved entry used when chaining, with the fast view and a unit-relative offset |

Registration goes through:

```cpp
void Runtime::register_generated_unit(std::uint32_t unit_index,
                                      std::uint32_t unit_address,
                                      std::uint32_t unit_span,
                                      RecompiledFunction function,
                                      RecompiledEntryFunction entry_function = nullptr);
```

The `uint16_t` in the entry signature is an **offset within the unit** — this is how a cross-unit jump lands on a specific guest address without a table lookup per instruction.

---

## What the generator emits for awkward instructions

`codegen_policy.hpp` is short and worth reading in full:

```cpp
case OpcodeKind::Sync:  return "    rt.memory().memory_barrier();\n";
case OpcodeKind::Cache: return "    // PSP CACHE is a no-op in coherent host memory.\n";
```

Design intent (stated in the header comment): PSP cache maintenance targets a cache that has no host equivalent. Guest RAM is already coherent, so `CACHE` must **not** become a host synchronisation point, while `SYNC` is a real ordering operation.

> Do not "improve" this by adding cache flushes. It is a correctness decision, not an oversight.

### Unsupported instructions

Unsupported words go through `Runtime::unsupported(pc, instruction, reason)`. That is a deliberate, greppable failure. If you are tempted to make generated code skip them silently, the consequence is a distant, undiagnosable crash instead of a localised one.

---

## Corpus placement and regeneration discipline

| Output | Destination |
|--------|-------------|
| `recomp_unit_*.cpp` | `profiles/<id>/generated/` |
| `generated_units.hpp` | `profiles/<id>/generated/` |

Per `docs/PROFILE_GUIDE.md` §6, a checked-in corpus must document:

1. executable identity/hash,
2. stable function-map/config inputs,
3. exact generator command,
4. any post-generation deterministic passes.

Without those four, "the corpus is reproducible" is a claim, not a fact.

### Never hand-edit generated units

Reasons, in order of cost:

1. The next regeneration deletes the fix silently.
2. Reviewers cannot see the real cause in the diff.
3. The fix becomes invisible to `psp_analyze`/`psp_recomp` metrics.

If a fix feels like it belongs in generated code, it belongs in one of:

| Real cause | Correct location |
|-----------|------------------|
| Wrong instruction semantics | `src/decoder.cpp` / `src/runtime.cpp` + a framework test |
| Wrong boundary | seeds / Ghidra map / manual CSV |
| Wrong HLE behaviour | `profiles/<id>/host/` |
| A specific broken leaf | `Runtime::register_native_fast_path` in the profile |

---

## Regeneration causes rebuilding

Generated units are compiled at `PSPRECOMP_GENERATED_OPT_LEVEL` (default `2`), and the VCS profile's `CMakeLists.txt` exists mostly to stop MSVC from dying on them (per-unit `/bigobj`, capped `/MP`, optional `/GL-`, profile-guided hot units). Expect a corpus rebuild to be **expensive**.

Budget rules:

- Regenerate when boundaries/seeds change or decoder semantics change — not to test an HLE edit.
- Regenerate once, verify, then batch further changes.
- Never regenerate as a way to "clean up" a bad run.

---

## Reviewing generated output (what to actually look for)

You should not read thousands of units. Read **one** — the unit containing your failing address — and only for these signals:

| Signal | Meaning |
|--------|---------|
| `Runtime::unsupported(...)` at a real instruction address | Decoder gap |
| `Runtime::unsupported(...)` at a data address | Seeding bug |
| A `CACHE` no-op comment appearing in a loop | Normal |
| Direct chaining into a unit that should have been HLE'd | Fast-path/chaining assumption broken |
| Suspiciously short function for a known large one | Truncation/boundary error |

Everything else is the generator doing its job — leave it alone.

---

## Chaining and visibility boundaries

Generated units may chain directly when the runtime can prove the target has not been replaced by an import, HLE, or host override. Otherwise a **visibility boundary** materialises cached architectural state before host code can inspect or replace the guest context.

Practical consequence: if you register a native fast path or an HLE replacement *after* execution has warmed up, a chained path may bypass it. **Bind everything before `run()`** (`17-psprecomp-runtime.md`).

---

## Cross-references

- Analyzer → `15-psp-analyze.md`
- Runtime/dispatch → `17-psprecomp-runtime.md`
- Instruction semantics → `02-allegrex-isa.md`
- Build options → `03-psprecomp-pipeline.md`
- Profile integration → `18-profile-host-and-hooks.md`
