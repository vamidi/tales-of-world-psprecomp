# 05 — Ghidra and GhydraMCP for Allegrex

> **Use when:** you need function boundaries Ghidra found, you want to read a `sub_xxx`, or you are driving Ghidra from the agent instead of the GUI.
> **Verified against:** `tools/ghidra/ExportPSPFunctions.java`, and the live `ghydra_*` MCP tool catalog.

---

## The division of labour

| Tool | Strength | Use it for |
|------|----------|-----------|
| **Ghidra** | Function discovery, control flow, decompilation, xrefs | Understanding *what* code does |
| **`psp_analyze`** | The actual seed/coverage model the recompiler uses | Accuracy of the *generated corpus* |
| **`dump_function`** | The project's own decoder on relocated memory | Authoritative instruction decoding |
| **PPSSPP** | Real hardware behaviour | Runtime truth (`12-ppsspp-debugging.md`) |

> Ghidra's function map makes the recompiler's job easier; it does **not** replace `psp_analyze`. Different boundaries are expected, and the recompiler only accepts what you feed it.

---

## Loading a PSP executable in Ghidra

1. **Use the decrypted ELF/PRX.** `psp_analyze` will not decrypt for you and neither will Ghidra.
2. **Processor:** Ghidra's `MIPS` language handles the Allegrex base ISA (MIPS32 + the `rotr`/`bitrev`/`seb`/`seh`/`wsbh`/`wsbw`/`ext`/`ins` families appear as many retail titles' decoders see them). Expect **VFPU opcodes to be unrecognised** — that is acceptable and expected, and does not hurt function boundaries or control flow.
3. **Base address:** retail EBOOTs commonly load at `0x08804000` (`kDefaultPspUserLoadBase`). Confirm with `psp_analyze`'s `load_base` before importing; a wrong base shifts every address and silently invalidates the export.
4. **Analyze** with the default analyzers. Then verify the seed count is in the same order of magnitude as `psp_analyze`'s `function_seed_count`.

### VFPU caveat

Ghidra will show VFPU instructions as bad or raw words. Do **not** let that tempt you into hand-fixing the corpus. Instruction decoding is the recompiler's job (`decoder.hpp`); Ghidra's opinion is not authoritative on opcode semantics.

---

## Exporting a function map

The repo ships the script you need:

```
tools/ghidra/ExportPSPFunctions.java     // @category PSPRecomp
```

It writes exactly the CSV `psp_recomp` consumes in manual mode:

```csv
name,address,size
module_start,0x08804000,0x00000100
```

How it behaves (read the source if you doubt this):

- Skips **external** functions and functions with **empty bodies**.
- Computes `size = maxAddress - entry + 1`.
- Emits `0x%08X` for both address and size.
- Escapes commas/quotes/newlines in names.

### Running it

1. Put the script in `$GHIDRA_HOME/Ghidra/Features/.../ghidra_scripts/` **or** use *Window → Script Manager → add path* and point at `tools/ghidra`.
2. Open the program, then run `ExportPSPFunctions`.
3. Choose the output CSV path.
4. The console prints `Exported N functions to ...`.

### Then feed the recompiler

```bash
psp_recomp <ELF> <functions.csv> <generated_manifest.cpp>
```

Or keep auto mode (`--auto`) and use the Ghidra map only as a **review artifact** to explain why boundaries differ. Choose one mode and stay consistent — mixing them makes diffs unreadable.

---

## GhydraMCP — driving Ghidra from the agent

The MCP server exposes the `ghydra_*` tools (see the live catalog; do not assume names, they are enumerated for you).

Typical flow:

```
ghydra_instances_list()                     # discover running Ghidra instances
ghydra_instances_use(port)                  # select one
ghydra_functions_list(name_contains="...")  # find the target
ghydra_functions_decompile(address="0x...") # read it
ghydra_xrefs_list(to_addr="0x...")          # who calls it
ghydra_functions_rename(...)                # label what you learned
```

Rules:

1. **Never ask the user to read Ghidra for you** when the MCP tools are available.
2. **Never decompile blind.** Resolve the address from `psp_analyze` output or a log line first.
3. **Persist findings in the state file**, not only as Ghidra labels — labels do not survive a project that is not saved, and they are invisible to the next session's transcript.
4. `ghydra_programs_save()` after a batch of renames, or the work is lost on restart.

### One-shot installer

```
scripts/install_ghydramcp.py <path_to_mcp_config.json>
```

It pulls the latest `starsong-consulting/GhydraMCP` release and writes the MCP config entry. It is generic — no PSP specifics.

---

## What good boundaries look like

| Signal | Meaning |
|--------|---------|
| Ghidra count ≈ `function_seed_count` | Healthy |
| Ghidra count ≫ analyzer count | Analyzer is under-seeding — use the Ghidra map |
| Ghidra count ≪ analyzer count | Analyzer is walking data as code — check `truncated_functions` and `unsupported_instruction_occurrences` |
| Many Ghidra functions with size `0x4`–`0x8` | Bad analysis; re-run auto-analysis before exporting |

---

## Using external disassemblers responsibly

An external disassembler is useful for *reading*. It is **not** authoritative for the corpus. When the two disagree, `dump_function` wins:

```bash
dump_function <elf> 0x08804128 40
```

That is the same decoder the generator uses, on the same relocated memory.

---

## Cross-references

- Analyzer report fields → `15-psp-analyze.md`
- Manual vs auto generation → `16-psp-recomp.md`
- Runtime truth → `12-ppsspp-debugging.md`
- Function-boundary problems → `19-stripped-game-walkthrough.md`
