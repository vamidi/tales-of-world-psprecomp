# 03 — PSPRecomp Pipeline (analyze → recompile → profile → run)

> **Use when:** you need the exact commands, the real CLI syntax, or you forgot where generated code belongs.
> **Verified against:** root `CMakeLists.txt`, `tools/analyzer_main.cpp`, `tools/codegen_main.cpp`, `tools/dump_function.cpp`.

---

## The four stages

```
EBOOT/ELF  --psp_analyze-->  report.json + CSVs
                                  |
                                  +--psp_recomp-->  generated/*.cpp + generated_units.hpp
                                                          |
                                            profiles/<id>/generated/  (checked in)
                                                          |
                                            profile host + CMakeLists
                                                          |
                                                     host .exe
```

1. **Analyze** — find seeds, imports, relocations, report coverage.
2. **Recompile** — emit C++ translation units from the ELF.
3. **Integrate** — profile host binds HLE imports, native fast paths, renderer/audio/input.
4. **Run** — profile executable, then compare against PPSSPP.

---

## Tools (real binary names)

| Binary | Source | Purpose |
|--------|--------|---------|
| `psp_analyze` | `tools/analyzer_main.cpp` | ELF/PRX → JSON report + import/seed/function CSVs |
| `psp_recomp` | `tools/codegen_main.cpp` | ELF → generated C++ units |
| `dump_function` | `tools/dump_function.cpp` | Disassemble a range with the project's own decoder |

### Exact CLI (from the tools' own usage strings)

```text
psp_analyze  <decrypted ELF/PRX> [report.json] [load_base_hex]
             # default report name: psp_report.json

psp_recomp   <ELF> <functions.csv> <generated_manifest.cpp>        # manual, seed-list driven
psp_recomp   <ELF> --auto <generated_dir> [load_base_hex] [unit_span_bytes]

dump_function <elf> <address_hex> <count>
```

> There is **no TOML**. PSPRecomp configures with **CSV** (functions, NIDs) and **CMake options**. If you catch yourself writing `game.toml`, you are carrying over PS2 muscle memory.

### `dump_function` output

```
0x08804128 0x27BDFFE0 addiu rs=29 rt=29 rd=0 sa=0 imm=-32
```

It loads and relocates the ELF in a `GuestMemory` first, so it shows exactly what the recompiler sees — not what an external disassembler thinks.

---

## Build commands (reference, verify before use)

Framework only — this is the **regression baseline**, and it must always work:

```bash
cmake -S . -B out/framework -DPSPRECOMP_PROFILE=""
cmake --build out/framework --config Release
ctest --test-dir out/framework -C Release --output-on-failure
```

Framework + a profile:

```bash
cmake -S . -B out/<profile> -DPSPRECOMP_PROFILE=<profile>
cmake --build out/<profile> --config Release
```

Fast iteration with Ninja + MSVC (`docs/VCS_NINJA_BUILD.md` pattern):

```bat
call "C:\Program Files\Microsoft Visual Studio\2022\Community\Common7\Tools\VsDevCmd.bat" -arch=x64 -host_arch=x64
cmake -S . -B out/<profile>-ninja -G Ninja -DCMAKE_BUILD_TYPE=Release -DPSPRECOMP_PROFILE=<profile>
cmake --build out/<profile>-ninja --parallel 4
```

> The repo's `build_ninja.bat` hardcodes a Visual Studio **18** path and configures `out/framework` only. Check it before trusting it; a VS-2022 install needs `2022\Community`.

---

## What analysis produces

`psp_analyze` writes a JSON report plus three CSVs. Real fields from a `tow-3` run:

```json
{
  "input": "profiles\\tow-3\\game\\NPJH50353_EBOOT.BIN",
  "sha256": "59ada394...fb2a",
  "elf_type": 2,
  "is_psp_prx": false,
  "load_base": "0x08804000",
  "entry_relative": "0x08804128",
  "entry_runtime": "0x08804128",
  "relocations": {"total":0,"r_mips_32":0,"r_mips_26":0,"r_mips_hi16":0,"r_mips_lo16":0,"unsupported":0,"invalid":0},
  "module": {"name":"EXP_ALFASYSTEM","attributes":6,"version":"1.1",
             "gp":"0x08DA2070","stub_top":"0x08B204EC","stub_end":"0x08B21538"},
  "import_count": 391,
  "function_seed_count": 18505
}
```

| Artifact | Contents |
|----------|----------|
| `report.json` | Identity (sha256), ELF type, load base, relocations, module info, imports, coverage counters |
| `*_imports.csv` | `library,nid,name,stub_address` |
| `*_function_seeds.csv` | Seed addresses used as the starting point for function walks |
| `*_functions_auto.csv` | Automatic function map: `name,address,size` |

### What to check first

1. **`sha256`** — pin it. Every later conclusion is invalid if the input changed.
2. **`relocations.unsupported` / `.invalid`** — non-zero here means the loader skipped fixups. This is a hard, early blocker. `Elf32Image` handles `R_MIPS_32`, `R_MIPS_26`, `R_MIPS_HI16`, `R_MIPS_LO16`; anything else lands in `unsupported`.
3. **`import_count` and the library histogram** — your HLE workload, in priority order.
4. **`truncated_functions`** — boundary mistakes (see `02-allegrex-isa.md`).
5. **`is_psp_prx`** — `false` for a plain `ET_EXEC` EBOOT; `true` for a PRX (`ET_PSP_PRX = 0xFFA0`).

---

## Where generated code goes

| Output | Destination |
|--------|-------------|
| `recomp_unit_*.cpp` | `profiles/<id>/generated/` |
| `generated_units.hpp` | `profiles/<id>/generated/` |
| analysis CSVs / reports | `profiles/<id>/analysis/` (git-ignored working material) |
| local EBOOT / ISO | `profiles/<id>/game/` (never committed) |

`profiles/<id>/generated/` is **checked in** by convention — see `docs/PROFILE_GUIDE.md` §6, which requires you to document the executable hash, the seed/config inputs, and the exact generator command so the corpus is reproducible.

---

## Generated-code shape (verified)

`generated_units.hpp` declares, per unit index N:

```cpp
void recomp_unit_0000(Runtime &, AllegrexContext &);
void recomp_unit_0000_entry(Runtime &, AllegrexContext &, std::uint16_t,
                            GuestMemory::AotFastView &);
```

and `Runtime::register_generated_unit(unit_index, unit_address, unit_span, fn, entry_fn)`
registers them. Units chain directly when the runtime can prove the target was not replaced by an import/HLE/host override; otherwise a **visibility boundary** materialises the context (see `17-psprecomp-runtime.md`).

---

## Generation modes

| Mode | Command shape | When |
|------|---------------|------|
| **Auto** | `psp_recomp <ELF> --auto <dir> [load_base] [unit_span]` | Normal case. Splits `.text` into fixed-span units. |
| **Manual** | `psp_recomp <ELF> <functions.csv> <manifest.cpp>` | You have a curated function map (e.g. Ghidra export) and want explicit boundaries |

`unit_span_bytes` controls how much guest code lands per translation unit. It is a **build-time** trade-off: small units compile fast but chain more; large units compile slowly and approach the MSVC limits documented in `profiles/vcs/CMakeLists.txt` and `docs/VCS_NINJA_BUILD.md`.

---

## Build-cost reality

Generated corpora are enormous. From `CMakeLists.txt` and the VCS profile:

- Generated units are compiled at a **separate optimisation level** (`PSPRECOMP_GENERATED_OPT_LEVEL`, default `2`).
- Per-unit MSVC memory can exceed a gigabyte at `/Ox /Ob3`.
- `/MP` is capped by `PSPRECOMP_MSVC_MP_JOBS` precisely because `/MP` × MSBuild `/m` exhausts RAM.
- Profile-guided hot-unit optimisation (`PSPRECOMP_PROFILE_GUIDED_AOT`) optimises only measured units.

**Never run a clean build of a profile casually.** Incremental is the norm; a full profile rebuild is a decision, not a step.

---

## Cross-references

- Per-tool deep dives → `15-psp-analyze.md`, `16-psp-recomp.md`
- Profile structure → `18-profile-host-and-hooks.md`, `docs/PROFILE_GUIDE.md`
- Runtime execution → `17-psprecomp-runtime.md`
- Build gate → `SKILL.md` §4
