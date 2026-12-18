# Profile Host Template (C++)

> Copy into `profiles/<id>/host/` and adapt. This is the PSP analogue of the PS2 skill's "game override template" — but there is no descriptor macro and no TOML. The profile **is** the scope.

---

## `host/profile_host.hpp`

```cpp
#pragma once
namespace psprecomp { class Runtime; }

void register_profile_hle(psprecomp::Runtime &rt);
void register_profile_functions(psprecomp::Runtime &rt);
```

---

## `host/main.cpp`

```cpp
#include "profile_host.hpp"

#include "psprecomp/elf32.hpp"
#include "psprecomp/runtime.hpp"

#include <cstdio>

int main(int argc, char **argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: <Title>Native <eboot> [game_root]\n");
        return 2;
    }

    psprecomp::Runtime runtime;               // 32 MB guest RAM (hardware default)

    psprecomp::Elf32Image elf =
        psprecomp::Elf32Image::from_file(argv[1]);

    const psprecomp::RelocationStats relocs =
        elf.load_and_relocate(runtime.memory());
    if (relocs.unsupported != 0 || relocs.invalid != 0) {
        std::fprintf(stderr,
                     "[host] refusing to run: relocations unsupported=%u invalid=%u\n",
                     relocs.unsupported, relocs.invalid);
        return 3;                              // hard stop - image is not faithful
    }

    const auto module = elf.find_module_info(runtime.memory());
    if (!module) {
        std::fprintf(stderr, "[host] no PSP module info found\n");
        return 4;
    }
    std::fprintf(stderr, "[host] module=%s entry=0x%08X gp=0x%08X\n",
                 module->name.c_str(), elf.runtime_entry(), module->gp);

    // Bind BEFORE run(): chaining can bypass late registrations.
    register_profile_hle(runtime);
    register_profile_functions(runtime);

    if (argc >= 3) runtime.set_game_root(argv[2]);

    runtime.run(elf.runtime_entry());
    return 0;
}
```

Three hard rules, encoded:

1. **Check `RelocationStats` before running.** A non-zero count means the image is wrong.
2. **Bind before `run()`.** Direct chaining may bypass a late `register_*`.
3. **`set_game_root()` before `run()`.** Guest paths resolve through it.

---

## `host/hle.cpp`

```cpp
#include "profile_host.hpp"
#include "psprecomp/runtime.hpp"

#include <cstdio>

namespace {

// sceIoOpen  (IoFileMgrForUser, 0x109F50BC)
void hle_sce_io_open(psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
    const std::uint32_t path_guest = ctx.gpr[4];
    const std::uint32_t flags      = ctx.gpr[5];

    // Guest pointer -> host string THROUGH GuestMemory. Never reinterpret_cast.
    std::string path;
    for (std::uint32_t a = path_guest; a < path_guest + 256u; ++a) {
        const auto c = static_cast<char>(rt.memory().load8(a));
        if (c == '\0') break;
        path.push_back(c);
    }

    std::fprintf(stderr, "[hle] sceIoOpen('%s', 0x%08X)\n", path.c_str(), flags);

    // Contract first: failure is a legitimate, game-visible outcome.
    ctx.gpr[2] = static_cast<std::uint32_t>(-1);   // PSP error convention
}

} // namespace

void register_profile_hle(psprecomp::Runtime &rt) {
    rt.register_hle("IoFileMgrForUser", 0x109F50BCu, hle_sce_io_open);
}
```

### Notes that prevent the classic bugs

| Rule | Failure if ignored |
|------|--------------------|
| Read guest strings via `memory()` | Host-pointer crash, or silently wrong path |
| Return the **real** error code | Game takes the "file exists" path on a fake success |
| Write output buffers before returning success | Downstream code reads uninitialised memory |
| Log `(library, nid, args)` | You cannot tell which import mattered |
| One `fprintf` per call in triage only | Log volume displaces context |

---

## `host/functions.cpp` (optional overrides)

```cpp
#include "profile_host.hpp"
#include "psprecomp/runtime.hpp"

void register_profile_functions(psprecomp::Runtime &rt) {
    // Generated units: prefer the generated registration helper so index /
    // address / span stay consistent with the corpus.
    register_generated_units(rt);

    // A measured hot leaf replaced natively (must be behaviourally equivalent).
    // rt.register_native_fast_path(0x08XXXXXXu, &my_leaf);

    // A single bad translation you cannot fix generically.
    // rt.register_function(0x08YYYYYYu, &my_override, "sub_08YYYYYY");
}
```

Precedence: native fast path → function override → generated code. HLE is a separate axis (imports only).

---

## `CMakeLists.txt` (minimal)

```cmake
set(PROFILE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
file(GLOB PROFILE_GENERATED CONFIGURE_DEPENDS "${PROFILE_DIR}/generated/*.cpp")

add_executable(<Title>Native
    host/main.cpp
    host/hle.cpp
    host/functions.cpp
    ${PROFILE_GENERATED})

target_include_directories(<Title>Native PRIVATE "${PROFILE_DIR}/host")
target_link_libraries(<Title>Native PRIVATE psprecomp_core)
```

For a real corpus, copy `profiles/vcs/CMakeLists.txt`'s generated-unit compile options
(`/bigobj`, capped `/MP`, separate generated opt level). See `docs/VCS_NINJA_BUILD.md`.

---

## Checklist before you call the host "done"

1. `RelocationStats` checked and logged.
2. Bindings happen before `run()`.
3. `set_game_root()` before `run()`.
4. Every HLE logs `(library, nid, args, pc)` at least once during bring-up.
5. No triage constant (`ret0`-style) survives into a "working" build.
6. A profile test asserts each non-trivial HLE contract.

---

## Cross-references

- HLE rules → `04-hle-nid-imports.md`
- Runtime API → `17-psprecomp-runtime.md`
- Profile layout → `18-profile-host-and-hooks.md`
- Walkthrough → `19-stripped-game-walkthrough.md`
