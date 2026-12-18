# 18 — Profile Host and Hooks

> **Use when:** you are adding a title profile, wiring HLE, or deciding where a fix belongs.
> **Verified against:** `docs/PROFILE_GUIDE.md`, `docs/ARCHITECTURE.md`, `profiles/vcs/`, `include/psprecomp/runtime.hpp`.

---

## The boundary rule

> **Framework** = reusable PSP execution infrastructure, no game addresses.
> **Profile** = everything specific to one title: generated corpus, HLE, bootstrap, patches, renderer/audio/input.

From `docs/ARCHITECTURE.md`: "Nothing in the framework is supposed to require a specific game address or game asset."

If your change needs a game address, it is profile code. If it reproduces on `psprecomp_tests`, it may be framework code.

---

## Recommended layout

```
profiles/<id>/
  CMakeLists.txt
  README.md
  config/          analysis inputs, NID config
  data/            redistributable profile data
  generated/       checked-in AOT C++ corpus
  host/            HLE, bootstrap, renderer/audio/input, patches
  scripts/         build/run/benchmark entry points
  tests/           profile regression tests
  tools/           profile-specific generation helpers
  third_party/     dependencies + licences
  progress/        local handoffs (git-ignored)
  game/            local EBOOT/ISO (git-ignored, never committed)
  analysis/        local analyzer output (git-ignored)
```

Not every directory must exist. `vcs` is the complete reference; a new profile can start with `generated/`, `host/`, and `CMakeLists.txt`.

---

## Minimum viable profile

### 1. `CMakeLists.txt`

The root build only `add_subdirectory`s the selected profile:

```cmake
# root CMakeLists.txt (verified behaviour)
if(NOT PSPRECOMP_PROFILE STREQUAL "")
    set(PSPRECOMP_PROFILE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/profiles/${PSPRECOMP_PROFILE}")
    if(NOT EXISTS "${PSPRECOMP_PROFILE_DIR}/CMakeLists.txt")
        message(FATAL_ERROR "Unknown PSPRecomp profile: ${PSPRECOMP_PROFILE}")
    endif()
    add_subdirectory("${PSPRECOMP_PROFILE_DIR}" "profiles/${PSPRECOMP_PROFILE}")
endif()
```

So your profile's `CMakeLists.txt` must exist before `-DPSPRECOMP_PROFILE=<id>` will configure at all.

Minimal shape (adapt the VCS pattern, minus its tuning):

```cmake
set(PROFILE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")

file(GLOB PROFILE_GENERATED CONFIGURE_DEPENDS "${PROFILE_DIR}/generated/*.cpp")

add_executable(<Title>Native
    host/main.cpp
    host/hle.cpp
    ${PROFILE_GENERATED})

target_include_directories(<Title>Native PRIVATE
    "${PROFILE_DIR}/host"
    "${CMAKE_SOURCE_DIR}/include")
target_link_libraries(<Title>Native PRIVATE psprecomp_core)
```

For a corpus of any real size, copy the compile-option handling from
`profiles/vcs/CMakeLists.txt` (per-unit `/bigobj`, capped `/MP`, separate generated opt level). See `docs/VCS_NINJA_BUILD.md`.

### 2. `host/main.cpp` — bootstrap

```cpp
#include "psprecomp/elf32.hpp"
#include "psprecomp/runtime.hpp"

int main(int argc, char **argv) {
    psprecomp::Runtime runtime;                       // 32 MB guest RAM
    psprecomp::GuestMemory &mem = runtime.memory();

    auto elf = psprecomp::Elf32Image::from_file(argv[1]);
    const auto stats = elf.load_and_relocate(mem);    // <-- check stats
    if (stats.unsupported || stats.invalid) {
        // hard stop: the image is not faithfully loaded
        return 1;
    }

    const auto module = elf.find_module_info(mem);
    if (!module) return 2;

    register_profile_hle(runtime);                    // your HLE
    register_profile_functions(runtime);              // generated units / overrides
    runtime.set_game_root(argv[2]);                   // guest-visible files

    runtime.run(elf.runtime_entry());
    return 0;
}
```

Three hard rules encoded above:

1. **Check `RelocationStats`** before running anything.
2. **Bind before `run()`** — chaining can bypass late registrations.
3. **`set_game_root()` before `run()`** — the HLE layer resolves guest paths through it.

### 3. `host/hle.cpp` — imports

```cpp
#include "psprecomp/runtime.hpp"

void register_profile_hle(psprecomp::Runtime &rt) {
    rt.register_hle("IoFileMgrForUser", 0x109F50BCu,   // sceIoOpen
        [](psprecomp::Runtime &r, psprecomp::AllegrexContext &ctx) {
            const auto path_ptr = ctx.gpr[4];          // arg0 = guest pointer
            const auto flags    = ctx.gpr[5];
            // read the string via r.memory(), do host work, then:
            ctx.gpr[2] = static_cast<std::uint32_t>(-1); // PSP error convention
        });
}
```

> Read guest strings/pointers through `Runtime::memory()`. Returning "success" without writing the output buffer is the classic HLE defect (`04-hle-nid-imports.md`).

### 4. Generated registration

Generated units come with `generated_units.hpp`. Register them through
`Runtime::register_generated_unit(unit_index, unit_address, unit_span, fn, entry_fn)` — the index/address/span must match what the generator assumed, so prefer a generated registration helper over hand-written loops.

---

## Hooks, in precedence order

| Hook | API | Beats | Use for |
|------|-----|-------|---------|
| **Native fast path** | `register_native_fast_path` | Generated function | A measured hot leaf |
| **Function override** | `register_function` | Generated function | A specific wrong translation you cannot fix generically |
| **HLE import** | `register_hle` | Stub dispatch | SDK behaviour |
| **Generated code** | `register_generated_unit` | — | Everything else |

Precedence matters because of chaining: a native fast path registered for an address must be in place before any chained path reaches it.

---

## Comparing with the PS2 pattern

If you are coming from the PS2 skill, the closest analogue of a "game override" is a profile host that calls `register_function` / `register_hle` / `register_native_fast_path`.

| PS2 concept | PSP equivalent |
|-------------|----------------|
| `game_overrides.cpp` + `PS2_REGISTER_GAME_OVERRIDE(elf, entry, crc32)` | Profile host; the profile **is** the scoping mechanism |
| `bindAddressHandler(addr, "handler")` | `register_function(addr, fn, name)` |
| TOML `stubs` (`handler@0xADDR`) | NID→HLE in `configs/nids.csv` / profile config |
| TOML `skip` | Not needed — unbound addresses fail loudly at dispatch |
| PC-advance trap on raw handler binding | N/A — the runtime owns dispatch |

There is **no TOML** and **no address-keyed descriptor macro** in PSPRecomp. Do not look for them.

---

## Tests

`docs/PROFILE_GUIDE.md` expects profile regression tests (gate: `PSPRECOMP_BUILD_PROFILE_TESTS`).

What is worth testing:

| Test | Value |
|------|-------|
| HLE return/error contract | Prevents the "success without writing" class |
| Guest-pointer handling (bounds, unaligned) | Catches host-pointer mistakes |
| A native fast path equals the generated function | Proves equivalence |
| A boot milestone (N dispatches, no `unsupported`) | Cheap regression |

---

## Current state of `profiles/tow-3`

Verified: it contains only `analysis/` (4 files), `game/` (EBOOT + ISO), and `generated/` (only `generated_units.hpp`, no units). There is **no** `CMakeLists.txt`, `host/`, `tests/`, or `scripts/`.

So the next real steps are: generate units into `generated/`, add `host/`, add `CMakeLists.txt`, and only then can `-DPSPRECOMP_PROFILE=tow-3` configure.

---

## Cross-references

- HLE rules → `04-hle-nid-imports.md`
- Runtime API → `17-psprecomp-runtime.md`
- Walkthrough → `19-stripped-game-walkthrough.md`
- Build options → `03-psprecomp-pipeline.md`
