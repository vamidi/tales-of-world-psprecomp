# 04 — HLE, NIDs and Imports

> **Use when:** an import is unresolved, a "working" HLE behaves subtly wrong, or you need to know what a NID actually is.
> **Verified against:** `include/psprecomp/nid_registry.hpp`, `include/psprecomp/elf32.hpp`, `include/psprecomp/runtime.hpp`, `configs/nids.csv`.

---

## What a NID is

PSP modules import functions by **NID**, a 32-bit identifier derived from the function's name — not by name and not by address. The standard derivation is the first four bytes of `SHA-1(name)`, stored little-endian.

Consequences that decide real bugs:

1. **NID equality is not semantic equality.** Two HLE implementations can share a NID and behave differently; callers only see the contract.
2. **The same function can appear in several libraries.** Look up `(library, nid)`, never `nid` alone.
3. **You cannot guess a NID from a name** unless you hash it. The repo ships a CSV instead of deriving — that is intentional: the CSV is a curated, reviewable contract.

---

## The registry

```cpp
struct NidSymbol { std::string library; std::uint32_t nid; std::string name; };

class NidRegistry {
    void add(std::string library, std::uint32_t nid, std::string name);
    void load_csv(const std::filesystem::path &path);                       // "library,nid,name"
    std::optional<std::string> resolve(const std::string &library,
                                       std::uint32_t nid) const;
    std::vector<NidSymbol> all() const;
};
```

CSV format (comments with `#` allowed):

```csv
library,nid,name
IoFileMgrForUser,0x109F50BC,sceIoOpen
ThreadManForUser,0x446D8DE6,sceKernelCreateThread
```

### Shipped coverage (`configs/nids.csv`, 42 entries)

| Library | Entries | Notes |
|---------|---------|-------|
| `ThreadManForUser` | 18 | threads, callbacks, semaphores, fixed-pool (`Fpl`) |
| `IoFileMgrForUser` | 11 | open/close/read/write/lseek/stat/devctl, dir ops |
| `SysMemUserForUser` | 8 | partitions, block head, `Printf`, SDK/compiler version, max free |
| `sceUmdUser` | 6 | medium check, drive stat, wait, callbacks, activate |
| `LoadExecForUser` | 1 | exit callback registration |

> This is a **starter** set, not a NID database. A real title imports far more — the `tow-3` EBOOT has **391 imports** across libraries including `sceGe_user` (11), `sceMpeg` (25), `sceSasCore` (27), `sceUtility` (24), `sceAtrac3plus` (11), `sceDisplay` (10), `sceLibFont` (8), `sceCtrl` (2). Expect to extend the CSV per title.

---

## How imports surface

`psp_analyze` scans the module's stub table:

```cpp
struct PspImport { std::string library; std::uint32_t nid; std::uint32_t stub_address; };

Elf32Image::find_module_info(memory, load_base);   // -> PspModuleInfo
Elf32Image::scan_imports(memory, module);          // -> std::vector<PspImport>
```

Result CSV: `library,nid,name,stub_address`, where `name` is whatever the registry resolved (empty if unknown).

A `tow-3` import row:

```csv
sceAudio,0x136CAF51,,0x08B1FFB8
```

The empty `name` is the signal: **registry miss**. That is a documentation task, not automatically a runtime bug — you can implement the HLE by NID before you know the name.

---

## Registering HLE

```cpp
using HleFunction = std::function<void(Runtime &, AllegrexContext &)>;

void Runtime::register_hle(std::string library, std::uint32_t nid, HleFunction function);
void Runtime::invoke_import(std::string_view library, std::uint32_t nid, AllegrexContext &ctx);
void Runtime::invoke_import_cached(std::uint32_t slot, std::string_view library,
                                   /* ... */);
```

Key points:

- **HLE functions are `std::function`**, not raw pointers — capture is allowed. Keep captures immutable and thread-free; HLE runs inline on the guest path.
- **`invoke_import_cached` exists for hot imports.** The slot caches the resolved target. If you change an import binding after warm-up, the cache is stale by construction — bind first, run second.
- **The context is passed by reference and is the only channel.** Arguments are in `gpr[4..7]` (`$a0$-$a3`), further args on the guest stack, result in `gpr[2]` (`$v0`).

### Argument/return conventions

| What | Where |
|------|-------|
| Args 0-3 | `ctx.gpr[4..7]` |
| Args 4+ | Guest stack at `ctx.gpr[29]` (sp), 16-byte aligned at call sites |
| Return | `ctx.gpr[2]` (`v0`); 64-bit results use `v0`/`v1` |
| Pointers | **Guest addresses.** Read/write via `Runtime::memory()`, never dereference |

> Your HLE must read guest pointers through `GuestMemory`. A host `reinterpret_cast` on a guest pointer is the single most common way to turn a working import into an unfixable crash.

---

## HLE maturity ladder

Do not jump to "correct" — climb. Each step is observable.

| Step | Implementation | What it proves |
|------|----------------|----------------|
| 1 | Return a sane constant (`0` success, `-1` failure) | The caller's branch contract |
| 2 | Log `(library, nid, args, pc, ra)` and return a constant | Whether the call matters |
| 3 | Implement the *shape*: write outputs, honour buffer sizes | Data flow is right |
| 4 | Implement the *contract*: error codes, partial reads, blocking | Control flow is right |
| 5 | Implement timing/blocking semantics + wakeups | Concurrency is right |

`Runtime::report_hle_histogram(limit)` gives you the ranked call counts (requires `PSPRECOMP_HLE_HISTOGRAM`) — use it to separate a compute phase from a wait loop the host never satisfies.

---

## The NID trap that wastes the most time

> **A matching NID proves a binding, not a behaviour.**

A `sceIoRead` HLE that always returns the requested size will let a game proceed into code that reads the buffer it never filled. The crash then appears hundreds of calls later, in a function that has nothing to do with I/O.

When behaviour matters, implement:

- the **exact** return convention (`>=0` bytes, `<0` PSP error code),
- **partial** reads (short read is legal),
- the blocking/async distinction (`sceIoRead` vs `sceIoReadAsync` + callback),
- error paths — especially "file not found", which games *do* branch on.

---

## Where HLE belongs

| Kind | Location |
|------|----------|
| Title-specific HLE | `profiles/<id>/host/` |
| Reusable, game-neutral HLE | framework (`src/`), rare by design |
| NID → name data | `configs/nids.csv` (generic) or profile `config/` |

`docs/ARCHITECTURE.md`: the framework "is not supposed to require a specific game address or game asset." If your HLE change needs a game address, it is profile code.

---

## Cross-references

- NID reference → `db-nids.md`
- Syscall vs import distinction → `db-syscalls.md`
- Runtime API → `17-psprecomp-runtime.md`
- Profile host structure → `18-profile-host-and-hooks.md`
- Import-related symptoms → `19-stripped-game-walkthrough.md`
