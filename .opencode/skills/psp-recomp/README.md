# PSPRecomp Agent Skill

An operating manual for an LLM agent doing **PSP static recompilation** with [PSPRecomp](https://github.com/jessicanataliagta/PSPRecomp): Allegrex reverse engineering, ELF/PRX analysis, HLE/NID implementation, and per-title profile development.

This README is for the *human driver*. The agent itself reads `SKILL.md`.

---

## What this skill changes

Without it, an agent will do the predictable wrong things: invent a TOML config that does not exist, edit generated C++ that gets regenerated, clean-build a corpus that takes hours, and assume PSP hardware works like a PS2.

With it, the agent gets:

- **A layer model** — input → analyzer → generator → framework runtime → profile HLE → host backend — so it diagnoses the failing layer instead of guessing.
- **Verified commands** — real tool names, real CLI syntax, real CMake options, taken from the checked-out source.
- **Hard boundaries** — what belongs in the reusable framework vs. a title profile.
- **A stop condition** — circuit breaker after repeated failures, instead of burning tokens on variations of one bad patch.
- **Persistent memory** — a `PSP_PROJECT_STATE.md` it reads at session start and updates as it works.

---

## Prerequisites

| Requirement | Why |
|-------------|-----|
| **CMake 3.20+** | `CMakeLists.txt` requires it |
| **C++20 compiler** | Required by the project |
| **Visual Studio 2022** (C++ desktop workload) | Current Windows profile builds |
| **Ninja** (optional) | Much faster incremental builds; bundled with VS |
| **Ghidra** (optional) | Function boundaries and decompilation — see `resources/05-ghidra-ghydramcp-guide.md` |
| **GhydraMCP** (optional) | Lets the agent drive Ghidra itself |
| **PPSSPP** (recommended) | The reference oracle for "what should this do?" |
| **Your own game files** | No commercial game data is included or downloadable |

> No decryption support is provided or expected. Bring a decrypted ELF/PRX you are legally allowed to analyze.

---

## Start a session

Paste this into your agent (Cursor, Claude Code, OpenCode, etc.):

```text
Read `.opencode/skills/psp-recomp/SKILL.md`, then follow its §2 boot sequence.

Do not proceed until you have:
  1. Located the PSPRecomp repository and the active profile.
  2. Read `PSP_PROJECT_STATE.md` if it exists (create one from
     `scripts/project-state-template.md` if it does not).
  3. Reported the verified build command, the active executable (with sha256),
     and the current phase — before changing any code.

Known constraints for this workspace:
  - There is NO TOML config. Configuration is CSV + CMake options.
  - `psp_analyze`, `psp_recomp`, `dump_function` are the only tools.
  - Never edit `profiles/*/generated/*.cpp`.
  - Never clean-build a profile without asking me first.
```

### Resume a project

```text
Read `.opencode/skills/psp-recomp/SKILL.md` and `PSP_PROJECT_STATE.md`.
Resume from the recorded phase and last verified result. Do not re-litigate
conclusions marked as verified unless new evidence contradicts them.
```

### Start a new title

```text
Read `.opencode/skills/psp-recomp/SKILL.md` and run its §2 boot sequence.
I'm porting [TITLE] ([PRODUCT CODE, e.g. NPJH50353]).
The decrypted EBOOT is at: [PATH]
PSPRecomp repo is at: [PATH]
Start at Phase 1 (input identity). Report the analysis summary before generating.
```

---

## Resource library

The agent loads these **on demand**. `SKILL.md` §1 tells it which one to open.

**Pipeline and workflow**

| File | Content |
|------|---------|
| `SKILL.md` | Router, boot sequence, prohibitions, build gate |
| `01-psp-hardware-bible.md` | Allegrex, VFPU limits, FPU, GE, RAM, what is *not* modelled |
| `02-allegrex-isa.md` | Instruction groups as implemented, delay slots, arithmetic rules |
| `03-psprecomp-pipeline.md` | Real CLI, build commands, artifacts, output placement |
| `04-hle-nid-imports.md` | NIDs, registry, HLE registration, argument conventions |
| `05-ghidra-ghydramcp-guide.md` | Ghidra for Allegrex, function export, MCP usage |
| `06-game-porting-playbook.md` | Levers, failure families A–E, ordering, anti-patterns |
| `07-psp-code-patterns.md` | Stub calls, poll loops, display lists, media, threads |

**Toolchain as built**

| File | Content |
|------|---------|
| `14-psp-elf-prx-pbp.md` | ELF/PRX/PBP, module info, relocations |
| `15-psp-analyze.md` | Every report field, and what each counter really means |
| `16-psp-recomp.md` | Generator modes, unit shape, regeneration discipline |
| `17-psprecomp-runtime.md` | `Runtime` API, dispatch, chaining, memory, fast paths |
| `18-profile-host-and-hooks.md` | Profile layout, minimal CMake, bootstrap, hook precedence |
| `19-stripped-game-walkthrough.md` | End-to-end boot→draw loop with real reference values |
| `20-allegrex-context-layout.md` | CPU state fields and register conventions |

**Judgement and debugging**

| File | Content |
|------|---------|
| `08-debugging-and-references.md` | Where to verify facts; what is deliberately omitted |
| `10-agent-guardrails.md` | Mistake taxonomy, decision flowchart, verification ladder |
| `11-operational-phases.md` | Phases 0–7 with entry/exit gates |
| `12-ppsspp-debugging.md` | PPSSPP as oracle, A/B protocol, divergence table |
| `12b-ppsspp-mcp-playbook.md` | `mcp-ppsspp` live control: setup, verified tools, gaps, A/B recipes |
| `13-decisional-brain.md` | Five-step reasoning loop, escalation ladder |

**Quick reference**

| File | Content |
|------|---------|
| `db-psp-index.md` | Master router → topic to file |
| `db-allegrex-isa.md` | Instruction reference as implemented |
| `db-vfpu.md` | VFPU groups and current limits |
| `db-memory-map.md` | Verified addresses vs commonly documented ones |
| `db-nids.md` | Shipped NID table, derivation, traps |
| `db-syscalls.md` | Why there is no syscall table |
| `db-ge.md` | GE command streams; where rendering bugs live |
| `db-modules.md` | ELF/PRX/module/import/relocation structures |

**Scripts and examples**

| File | Content |
|------|---------|
| `scripts/project-state-template.md` | `PSP_PROJECT_STATE.md` template |
| `scripts/run_game_agent_template.md` | Bounded-run script template |
| `scripts/install_ghydramcp.py` | GhydraMCP installer |
| `examples/profile-host-template.md` | Minimal profile host + CMake |
| `examples/functions-csv-format.md` | Function-map CSV format |

> Everything here was checked against the checked-out repository. Where the code is the authority (decoder, runtime, loader), the skill says so instead of duplicating it.

---

## How to work with the agent

- **Keep `PSP_PROJECT_STATE.md` open.** It should record the pinned `sha256`, the phase, the last verified result, and any triage constants still in the tree. If it drifts, correct it — the agent believes it.
- **Demand the first divergence, not a story.** "It should work" is not a result; a log line with a number is.
- **Watch for phase skipping.** The most common failure is chasing rendering before file I/O works.
- **Let builds finish.** Incremental builds are fast; clean builds are not.
- **Pin the executable.** Comparisons across different dumps are meaningless.

---

## Troubleshooting

| Symptom | Tell the agent |
|---------|----------------|
| It invents `game.toml` | "There is no TOML. Read `04-hle-nid-imports.md` and `03-psprecomp-pipeline.md`." |
| It edits `generated/*.cpp` | "Read `16-psp-recomp.md` §Never hand-edit generated units." |
| It runs a clean build | "Read `SKILL.md` §4 build gate. Ask me first." |
| It blames the decoder | "Run `dump_function` and show the output before concluding." |
| It is circling | "Invoke the circuit breaker in `10-agent-guardrails.md` §6." |
| It claims success without output | "Show the exit code and the log line." |
| It forgets the target | "Do a context refresh from `PSP_PROJECT_STATE.md`." |

---

## Scope and provenance

This skill is an agent workflow layered on top of PSPRecomp. It contains **no** game data, no decryption code, and no copyrighted assets. See `docs/SOURCE_PROVENANCE.md` in the repository for the project's own licensing and code-origin rules.

The PS2 variant of this skill lives alongside it (`ps2-recomp`). Methodology transfers; **hardware does not** — see `SKILL.md` §5 item 6.
