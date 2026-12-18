# 17 — `psprecomp_core` Runtime

> **Use when:** you need the real API surface, you are confused about dispatch, or an HLE/fast-path registration is not being hit.
> **Verified against:** `include/psprecomp/runtime.hpp`, `include/psprecomp/guest_memory.hpp`.

---

## Object model

```cpp
class Runtime {
public:
    using RecompiledFunction      = void (*)(Runtime &, AllegrexContext &);
    using RecompiledEntryFunction = void (*)(Runtime &, AllegrexContext &, std::uint16_t,
                                             GuestMemory::AotFastView &);
    using HleFunction             = std::function<void(Runtime &, AllegrexContext &)>;
    using NativeFastPath          = void (*)(Runtime &, AllegrexContext &);

    explicit Runtime(std::uint32_t ram_size = 32u * 1024u * 1024u);
};
```

Two things to note immediately:

- **`ram_size` defaults to 32 MB** — the hardware number. Do not raise it to model later PSP models; titles written for 32 MB must fail the same way.
- **HLE is `std::function`, generated code is a raw function pointer.** Generated units are hot and cannot afford indirect type-erasure; HLE can.

---

## The API that matters

### Registration

```cpp
void register_function(std::uint32_t address, RecompiledFunction fn, std::string name);
void register_hle(std::string library, std::uint32_t nid, HleFunction fn);
void register_native_fast_path(std::uint32_t address, NativeFastPath fn);
void register_generated_unit(std::uint32_t unit_index, std::uint32_t unit_address,
                             std::uint32_t unit_span, RecompiledFunction fn,
                             RecompiledEntryFunction entry_fn = nullptr);
```

### Invocation

```cpp
void invoke_import(std::string_view library, std::uint32_t nid, AllegrexContext &ctx);
void invoke_import_cached(std::uint32_t slot, std::string_view library, ...);
void invoke_native_fast_path(std::uint32_t address, AllegrexContext &ctx);
```

### Control

```cpp
void run(std::uint32_t entry, std::uint64_t max_dispatches = 10'000'000u);
void stop(std::string reason);
```

`max_dispatches` is your **run budget**, not a timeout. Exceeding it is a normal, reportable outcome — not a crash.

### Failure surfaces (keep them loud)

```cpp
void unsupported(std::uint32_t pc, std::uint32_t instruction, const std::string &reason);
void arithmetic_overflow(std::uint32_t pc, std::uint32_t instruction);
```

`arithmetic_overflow` exists because MIPS `add`/`sub` trap on signed overflow while `addu`/`subu` wrap. Collapsing the two hides real guest bugs.

### Accessors

```cpp
GuestMemory &memory();              const GuestMemory &memory() const;
NidRegistry &nids();                const NidRegistry &nids() const;
AllegrexContext &cpu();             const AllegrexContext &cpu() const;
void set_game_root(std::filesystem::path root);
std::vector<std::pair<std::string, std::uint64_t>> hle_histogram() const;
void report_hle_histogram(std::size_t limit = 25u) const;
```

`set_game_root()` is how a profile tells the HLE layer where guest-visible files live — the analogue of a virtual filesystem mount. Set it **before** `run()`.

`hle_histogram()` requires `PSPRECOMP_HLE_HISTOGRAM`. It exists to separate a synchronous compute phase from a wait loop the host never satisfies — one of the highest-value diagnostics in this project.

---

## Dispatch: what actually happens

1. Execution enters via `run(entry, budget)`.
2. The runtime looks up the address in the function table (dense unit lookup for the production outer dispatcher).
3. If a generated unit covers it, the unit runs. Units may **chain directly** when the runtime can prove the target is not replaced by an import/HLE/host override.
4. If the address is in the import stub range, `invoke_import` / `invoke_import_cached` resolves `(library, nid)` to an HLE function.
5. If a native fast path is registered for the address, `invoke_native_fast_path` takes precedence over the generated function.
6. Unknown address → missing-function death. This is a **seed/binding** problem (family A), not a CPU bug.

### Visibility boundaries

When host code (`std::function` HLE, fast path, scheduler boundary) runs, cached architectural state must be **materialised** first so the host sees a coherent context and can replace it. `RuntimeExecutionContextToken` exists to make that boundary explicit.

Practical rule: **bind everything before you run.** Replacing a function after warm-up can be bypassed by an already-chained path.

---

## Memory

```cpp
class GuestMemory {
    explicit GuestMemory(std::uint32_t size_bytes = 32u * 1024u * 1024u);

    class AotFastView { /* pre-resolved base + limits for generated code */ };
    AotFastView aot_fast_view() noexcept;

    void store8/16/32(std::uint32_t address, ...);
    void store_word_left/right(std::uint32_t address, std::uint32_t value);
    uint32_t load32(std::uint32_t address);   // and the 8/16 siblings

    void memory_barrier() const noexcept;
    void copy_in (std::uint32_t address, std::span<const std::uint8_t> data);
    void copy_out(std::uint32_t address, std::span<std::uint8_t> data) const;
    void zero(std::uint32_t address, std::size_t length);

    // AOT paths
    void aot_store8/16/32(...);  // fast, with *_slow fallbacks
    void aot_store_word_left/right(...);
    void aot_copy_lz_match(...);
};
```

Rules:

1. **Guest pointers are not host pointers.** Always go through `GuestMemory`.
2. **Unaligned access is real.** `Lwl/Lwr/Swl/Swr` and `store_word_left/right` exist for a reason; do not alias them to aligned stores.
3. **`AotFastView` is for generated code**, not for HLE. HLE should use the ordinary store/load API.
4. **`memory_barrier()` is the only `SYNC` implementation.** It is not decoration.
5. `aot_copy_lz_match` is a guest-side block-copy/expand helper used by generated code; not a general-purpose tool for profiles.

`guest_memory.hpp` is included by `generated_units.hpp` — **editing it invalidates the entire corpus** (`10-agent-guardrails.md` §4).

---

## Native fast paths

```cpp
void Runtime::register_native_fast_path(std::uint32_t address, NativeFastPath fn);
void Runtime::invoke_native_fast_path(std::uint32_t address, AllegrexContext &ctx);
```

Per `docs/ARCHITECTURE.md`: this is the extension point for a profile to replace a **measured guest leaf** without putting title-specific code in `psprecomp_core`.

Requirements before you use it:

| Requirement | Why |
|-------------|-----|
| Measured hot | Otherwise it is complexity without payoff |
| Behaviourally equivalent to the generated function | You are replacing it, not changing it |
| Profile-local | No game addresses in `src/` |
| Tested | A profile test asserting the same observable result |

`invoke_native_fast_path` falls back to the generated function when no callback is registered — so a missing registration degrades performance, not correctness. Use that property when debugging.

---

## Debugging the runtime

| Need | Method |
|------|--------|
| Which imports dominate | `report_hle_histogram()` |
| Which address died | `stop(reason)` with the PC, or a breakpoint in the outer dispatcher |
| Is a fast path even used | Temporarily remove the registration; behaviour must not change |
| Is chaining hiding a replacement | Register before `run()`; re-test |
| Did the decoder fail | `unsupported(pc, instruction, reason)` |

---

## Cross-references

- State layout → `20-allegrex-context-layout.md`
- HLE contracts → `04-hle-nid-imports.md`
- Generator → `16-psp-recomp.md`
- Memory map → `db-memory-map.md`
- Profile integration → `18-profile-host-and-hooks.md`
