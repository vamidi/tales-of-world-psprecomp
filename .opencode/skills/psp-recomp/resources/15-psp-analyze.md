# 15 — `psp_analyze` Deep Dive

> **Use when:** you are reading a report, deciding whether boundaries are good, or explaining a coverage number.
> **Verified against:** `tools/analyzer_main.cpp`, `include/psprecomp/program_analysis.hpp`.

---

## Command

```text
psp_analyze <decrypted ELF/PRX> [report.json] [load_base_hex]
```

- `report.json` defaults to `psp_report.json`.
- `load_base_hex` defaults to `0x08804000`.

```bash
psp_analyze profiles/tow-3/game/NPJH50353_EBOOT.BIN profiles/tow-3/analysis/tow3_report.json
```

---

## What it does

1. Parse the ELF (`Elf32Image::from_file`).
2. Load segments into `GuestMemory`.
3. Apply relocations.
4. Locate `PspModuleInfo`, then scan imports.
5. Generate **seeds** (function starts).
6. Walk each seed with the Allegrex decoder, producing `FunctionAnalysis`.
7. Write JSON + three CSVs.

The walker is deliberately conservative:

```cpp
ProgramAnalysis analyze_program(const Elf32Image &elf,
                                const GuestMemory &memory,
                                std::uint32_t load_base,
                                std::size_t max_instructions_per_function = 131072u);
```

> `131072` instructions is the truncation threshold. A function hitting it is a **boundary bug**, not a big function.

---

## Report fields, one by one

### Identity

| Field | Meaning | Check |
|-------|---------|-------|
| `input` | Path analyzed | Should be the profile's `game/` copy |
| `sha256` | Input hash | **Pin this in the state file** |
| `elf_type` | `2` = `ET_EXEC`, `0xFFA0` = PRX | Must be one of these |
| `is_psp_prx` | Convenience flag | `false` for plain EBOOT |
| `load_base` | Load address | `0x08804000` for most retail |
| `entry_relative` / `entry_runtime` | Entry before/after base | Difference should equal `load_base` |

### Relocations — check this **first**

```json
"relocations": {"total":0,"r_mips_32":0,"r_mips_26":0,"r_mips_hi16":0,"r_mips_lo16":0,
                "unsupported":0,"invalid":0}
```

| Field | Meaning |
|-------|---------|
| `r_mips_32` / `r_mips_26` | Absolute 32-bit and jump-target fixups |
| `r_mips_hi16` / `r_mips_lo16` | Paired `lui`/`addiu` fixups |
| `unsupported` | Types the loader does not implement — **not applied** |
| `invalid` | Malformed sites |

`unsupported != 0` or `invalid != 0` ⇒ stop. The guest image is wrong (`11-operational-phases.md` Phase 1 gate).

### Segments

```json
{"index":0,"type":1,"vaddr_relative":"0x08804000","vaddr_runtime":"0x08804000",
 "filesz":5857408,"memsz":18592596,"flags":7}
```

Note `memsz` ≫ `filesz`: ~12.7 MB of `.bss` in the `tow-3` reference. Memory past `filesz` is zeroed at load — if a subsystem expects pre-initialised data there, that is a loader question.

`flags: 7` = read/write/execute on one PT_LOAD. Normal for PSP.

### Module

```json
{"name":"EXP_ALFASYSTEM","attributes":6,"version":"1.1","address":"0x08B2153C",
 "gp":"0x08DA2070","stub_top":"0x08B204EC","stub_end":"0x08B21538"}
```

| Field | Use |
|-------|-----|
| `name` | Real module name — better than the filename for identifying the build |
| `attributes` | Module flags; `6` here |
| `gp` | `$gp` for small-data addressing — a wrong `gp` corrupts every `$gp`-relative access |
| `stub_top..stub_end` | The import call range. Crashes here = binding problem |

### Imports

```json
"import_count": 391,
"import_libraries": {"IoFileMgrForUser":14,"ThreadManForUser":40,"sceGe_user":11,
                     "sceMpeg":25,"sceSasCore":27,"sceUtility":24, ...}
```

This histogram is your **work queue**, in priority order (`11-operational-phases.md` Phase 3).

> Beware the "library" names that are actually per-asset modules. The `tow-3` report lists dozens of one-import libraries named after characters and enemy classes (`anise`, `enm010`, `hum040`, …). Those are data-driven module names, not SDK libraries. Do not try to HLE them.

### Coverage

| Field | Reference value | Interpretation |
|-------|-----------------|----------------|
| `function_seed_count` | 18,505 | Seeds, not "source functions" |
| `function_count` | 18,505 | Same thing after analysis |
| `unique_instruction_labels` | 720,637 | Distinct decoded addresses |
| `unique_block_entries` | 194,707 | Distinct block starts |
| `basic_block_count_with_overlap` | 6,421,898 | Summed per function; **overlap inflates this** |
| `indirect_call_sites` | 19,837 | `jalr` sites — each needs dispatch support |
| `unsupported_instruction_occurrences` | 7,350,328 | Decoder misses; usually data walked as code |
| `overlapping_label_occurrences` | 6,227,191 | Shared tails/epilogues |
| `truncated_functions` | 153 | **Boundary bugs** — the actionable number |

### The one number that is always your fault

`truncated_functions > 0` means a walk ran past a real function end. Causes:

1. missing epilogue detection at a tail-call,
2. a seed placed in data that flows into real code,
3. a shared epilogue that belongs to a *previous* function.

Fix by improving seeds (Ghidra map, manual CSV) — not by raising `max_instructions_per_function`.

### The number people misread

`unsupported_instruction_occurrences` is **occurrences**, and a seed walking `.rodata` will "execute" millions of `Unsupported` words. Before treating it as a decoder gap:

```bash
dump_function <elf> <address_in_question> 20
```

If those addresses are inside a data table, the problem is seeding.

---

## Artifacts

| File | Columns | Use |
|------|---------|-----|
| `<base>_imports.csv` | `library,nid,name,stub_address` | Build `configs/nids.csv`; find unknown NIDs |
| `<base>_function_seeds.csv` | Seed map | Feed manual and auto seeding |
| `<base>_functions_auto.csv` | `name,address,size` | Boundary review; diff against a Ghidra export |

An empty `name` in the imports CSV is a **registry miss** — a documentation task, not automatically a runtime bug (`04-hle-nid-imports.md`).

---

## Using the output well

| Goal | Do |
|------|-----|
| Confirm the input | `sha256` + `elf_type` + `load_base` |
| Decide if you can start | `relocations.unsupported == 0` |
| Plan HLE work | `import_libraries` histogram |
| Diagnose misses | `truncated_functions`, then `dump_function` |
| Improve boundaries | Export Ghidra map, re-run `psp_recomp` in manual mode |
| Track regression | Re-run and diff the JSON — counters are a cheap health check |

---

## Cross-references

- CLI/build → `03-psprecomp-pipeline.md`
- Generator → `16-psp-recomp.md`
- Boundary repair → `05-ghidra-ghydramcp-guide.md`
- Failure families → `06-game-porting-playbook.md`
