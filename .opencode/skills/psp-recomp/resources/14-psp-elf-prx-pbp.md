# 14 — PSP Executables: ELF, PRX, PBP

> **Use when:** `psp_analyze` rejects your input, the load base looks wrong, or you are unsure what you actually extracted.
> **Verified against:** `include/psprecomp/elf32.hpp`, `src/elf32.cpp`.

---

## What you need as input

`psp_analyze` and `psp_recomp` accept a **decrypted ELF or PRX**. That is the whole input contract.

This project does **not** implement EBOOT decryption, and neither should you add it (`docs/SOURCE_PROVENANCE.md`). You are expected to bring a file you are legally allowed to analyze, already in the format the tools accept.

---

## The three formats, and where they fit

| Format | What it is | Accepted |
|--------|-----------|----------|
| **PBP** | A container (icons, metadata, and an `EBOOT.BIN` payload) | ❌ Not directly. Extract first |
| **`EBOOT.BIN`** | Usually an encrypted/signed ELF or PRX | ⚠️ Only if already decrypted |
| **ELF** (`ET_EXEC`) | Plain executable | ✅ `elf_type: 2` |
| **PRX** (`ET_PSP_PRX`) | Relocatable PSP module | ✅ `elf_type: 0xFFA0` |

Constants from the header:

```cpp
inline constexpr std::uint16_t kElfTypePspPrx      = 0xFFA0u;
inline constexpr std::uint32_t kDefaultPspUserLoadBase = 0x08804000u;
inline constexpr std::uint32_t kSectionTypePspRel   = 0x700000A0u;
```

`0x08804000` is the default **user** load base and matches the vast majority of retail EBOOTs (the `tow-3` reference run uses exactly this). If your analysis report shows a different `load_base`, confirm it yourself before trusting every address downstream.

---

## What the loader extracts

### `PspModuleInfo`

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

Reference values from the `tow-3` EBOOT:

```json
{"name":"EXP_ALFASYSTEM","attributes":6,"version":"1.1",
 "gp":"0x08DA2070","stub_top":"0x08B204EC","stub_end":"0x08B21538"}
```

Practical use: **`stub_top..stub_end` is the import call range.** A crash inside it is a binding problem, not a translation problem (`07-psp-code-patterns.md` §2). `gp` matters because MIPS small-data addressing is `$gp`-relative — if `gp` is wrong, `$gp`-relative loads land on garbage.

### `PspImport`

```cpp
struct PspImport { std::string library; std::uint32_t nid; std::uint32_t stub_address; };
```

Produced by `Elf32Image::scan_imports(memory, module)`.

### `PspRelocationSite` / `RelocationStats`

```cpp
struct RelocationStats {
    std::uint32_t total, r_mips_32, r_mips_26, r_mips_hi16, r_mips_lo16;
    std::uint32_t unsupported, invalid;
};
```

**Supported relocation types:** `R_MIPS_32`, `R_MIPS_26`, `R_MIPS_HI16`, `R_MIPS_LO16`.

Anything else is counted as `unsupported` and **not applied**. This is a hard early check:

```json
"relocations": {"total":0,"unsupported":0,"invalid":0}   // good
```

A non-zero `unsupported` means the in-memory image differs from the real one. Every downstream observation is then suspect. Stop and deal with it before anything else (`11-operational-phases.md` Phase 1).

---

## The loader API

```cpp
Elf32Image Elf32Image::from_file(path);
Elf32Image Elf32Image::from_bytes(bytes, source_name = "<memory>");

elf.entry();                 // relative entry
elf.runtime_entry(load_base);
elf.type();                  // 2 = ET_EXEC, 0xFFA0 = PRX
elf.is_psp_prx();
elf.segments(); elf.sections();

elf.load_into(memory, load_base);
elf.apply_relocations(memory, load_base);     // -> RelocationStats
elf.load_and_relocate(memory, load_base);     // -> RelocationStats

elf.find_module_info(memory, load_base);      // -> optional<PspModuleInfo>
elf.scan_imports(memory, module);             // -> vector<PspImport>
elf.relocation_sites(load_base);
elf.read_word_at_vaddr(address);
```

Note the ordering constraint encoded in the API: **module info and imports are read from `GuestMemory`, not from the file.** You must `load_into` first. That is why `scan_imports` takes both `memory` and `module`.

---

## Segments and the ELF view

```cpp
struct ElfSegment { type, offset, vaddr, paddr, file_size, memory_size, flags, alignment; };
struct ElfSection { name, type, flags, address, offset, size, link, info, alignment, entry_size; };
```

Two numbers that answer most questions:

- **`file_size` vs `memory_size`** — a large gap means a big `.bss`. Guest memory beyond `file_size` is zero at load; if the game expects non-zero, that is a loader bug to investigate, not a game bug.
- **`flags & 1`** on a segment — executable. `program_analysis` only decodes inside executable ranges, so "code in a non-exec segment" is a real diagnostic (usually encryption artifacts or a truncated dump).

PSP relocation sections use the PSP-specific type `0x700000A0` (`kSectionTypePspRel`), which standard ELF tooling will not recognise. That is why stock `readelf` output can look wrong for PRX files — use the project's loader.

---

## Sanity check before analyzing

```bash
# magic bytes
Format-Hex -Path .\EBOOT.BIN -Count 4      # expect 7F 45 4C 46
```

```bash
# then the real check
psp_analyze .\EBOOT.BIN report.json
```

Read from `report.json`:

| Field | Expectation |
|-------|-------------|
| `elf_type` | `2` or `65280` (`0xFFA0`) |
| `load_base` | `0x08804000` for most retail EBOOTs |
| `relocations.unsupported` / `.invalid` | `0` |
| `import_count` | > 0 (a title with no imports is not a game) |
| `function_seed_count` | Thousands, not dozens |

A `function_seed_count` of 3 means you analyzed a stub or the wrong segment.

---

## Multi-module titles

A title can consist of several modules: the main `EBOOT`, plus PRX libraries. The framework models **one executable per analysis run**. If a game loads PRXs at runtime:

- analyze each module separately for understanding,
- the modelling decision (which module is recompiled vs HLE'd) is **profile policy**,
- record the decision in the state file, because it determines what "the corpus" even means.

See `db-modules.md`.

---

## Cross-references

- Memory addresses → `db-memory-map.md`
- Module/PRX details → `db-modules.md`
- Analyzer usage → `15-psp-analyze.md`
- Licensing/provenance → `docs/SOURCE_PROVENANCE.md`
