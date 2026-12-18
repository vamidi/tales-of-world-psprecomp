# db-modules — ELF, PRX, Modules, Imports, Relocations

> **Authority:** `include/psprecomp/elf32.hpp`, `src/elf32.cpp`.
> **Companion:** `14-psp-elf-prx-pbp.md` (practical input handling).

---

## Types and constants

```cpp
kElfTypePspPrx          = 0xFFA0   // ET_PSP_PRX
kDefaultPspUserLoadBase = 0x08804000
kSectionTypePspRel      = 0x700000A0   // PSP relocation section
```

| `elf_type` | Meaning |
|-----------|---------|
| `2` | `ET_EXEC` — plain executable (`is_psp_prx: false`) |
| `65280` (`0xFFA0`) | `ET_PSP_PRX` — relocatable module (`is_psp_prx: true`) |

> `kSectionTypePspRel = 0x700000A0` is PSP-specific: stock ELF tooling will not recognise it, so `readelf`-style output can look wrong for PRX files. Use the project's loader as the authority.

---

## Segments and sections

```cpp
struct ElfSegment { type, offset, vaddr, paddr, file_size, memory_size, flags, alignment; };
struct ElfSection { name, type, flags, address, offset, size, link, info, alignment, entry_size; };
```

Keep two numbers in view:

| Comparison | Meaning |
|-----------|---------|
| `file_size < memory_size` | `.bss` — guest memory there is **zero** at load |
| `flags & 1` | Executable; `program_analysis` only decodes in these ranges |

Executable-range checks come from:

```cpp
bool is_executable_address(const std::vector<ExecutableRange> &ranges, std::uint32_t address);
```

A "function" outside every executable range is not code. That is a seeding/decryption artifact, not a decoder bug.

---

## Module info

```cpp
struct PspModuleInfo {
    std::uint16_t attributes;
    std::uint8_t  minor_version, major_version;
    std::string   name;
    std::uint32_t gp;
    std::uint32_t ent_top, ent_end;      // exports
    std::uint32_t stub_top, stub_end;    // imports
    std::uint32_t address;
};
```

| Field | Why you care |
|-------|--------------|
| `name` | Real build identity (better than the filename) |
| `attributes` | Module flags; `tow-3` reports `6` |
| `gp` | `$gp` for small-data addressing — wrong `gp` corrupts `$gp`-relative loads silently |
| `ent_top..ent_end` | Export table — what this module *provides* |
| `stub_top..stub_end` | Import table — the **import call range** |
| `address` | Where the module info itself lives |

Read it only **after** loading into memory:

```cpp
elf.load_into(mem, load_base);
auto module = elf.find_module_info(mem, load_base);   // optional<PspModuleInfo>
```

That ordering is encoded in the API: module info is read from `GuestMemory`, not from the file bytes.

---

## Imports

```cpp
struct PspImport { std::string library; std::uint32_t nid; std::uint32_t stub_address; };

auto imports = elf.scan_imports(mem, *module);
```

Each entry is a callable stub at `stub_address`. At runtime, execution entering that address is an **import call**, dispatched by `(library, nid)` to HLE.

`tow-3` reference: 391 imports, stub range `0x08B204EC`–`0x08B21538`.

---

## Relocations

```cpp
struct PspRelocationSite { patch_address, type, patch_segment, target_segment; };

struct RelocationStats {
    total, r_mips_32, r_mips_26, r_mips_hi16, r_mips_lo16;
    unsupported, invalid;
};
```

| Type | Fixes |
|------|-------|
| `R_MIPS_32` | 32-bit absolute data pointers |
| `R_MIPS_26` | `jal`/`j` targets (26-bit field) |
| `R_MIPS_HI16` | Upper half of `lui`+`addiu`/`ori` pairs |
| `R_MIPS_LO16` | Lower half of the same pair |

**Supported set is exactly those four.** Anything else increments `unsupported` and is **not applied**.

That makes `unsupported != 0` a hard stop:

```json
"relocations": {"total":0,"unsupported":0,"invalid":0}
```

`ET_EXEC` EBOOTs frequently have zero relocations (the `tow-3` reference does). A PRX usually has many. Zero relocations on a PRX is itself a red flag.

---

## Loader API

```cpp
Elf32Image from_file(path) / from_bytes(bytes, name);

elf.entry();                 elf.runtime_entry(load_base);
elf.type();                  elf.is_psp_prx();
elf.segments();              elf.sections();

elf.load_into(mem, load_base);
elf.apply_relocations(mem, load_base);    // -> RelocationStats
elf.load_and_relocate(mem, load_base);    // -> RelocationStats
elf.relocation_sites(load_base);

elf.find_module_info(mem, load_base);
elf.scan_imports(mem, module);
elf.read_word_at_vaddr(address);
```

`read_word_at_vaddr` reads from the **file image** (not host memory) — handy for inspecting a patch site before load.

---

## Multi-module titles

The framework analyses **one executable per run**. If a title loads PRX libraries at runtime, that is a profile policy decision:

| Policy | When |
|--------|------|
| Analyze the main EBOOT only, HLE the library surface | Simplest; usually right first |
| Recompile each module separately | Only if module code is hot and behaviourally critical |

Record the decision in `PSP_PROJECT_STATE.md`. "The corpus" means different things under each policy.

---

## Sanity checklist

`psp_analyze` report → expect:

| Field | Expectation |
|-------|-------------|
| `elf_type` | `2` or `65280` |
| `load_base` | `0x08804000` for most retail |
| `relocations.unsupported`/`.invalid` | `0` |
| `import_count` | > 0 |
| `module.name` | plausible, non-empty |
| `function_seed_count` | thousands |

---

## Cross-references

- Practical input handling → `14-psp-elf-prx-pbp.md`
- Analysis → `15-psp-analyze.md`
- NIDs → `db-nids.md`
- Memory → `db-memory-map.md`
