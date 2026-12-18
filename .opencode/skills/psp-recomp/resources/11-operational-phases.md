# 11 — Operational Phases (PSP)

> **Use when:** you need to know what "done" means for the current stage, or the session has drifted and you need a re-entry point.
> **Rule:** do not skip a phase gate. A phase that "mostly works" fails later in a way that costs more than finishing it.

---

## Phase 0 — Orientation (every session)

**Entry:** a new session, or a context reset.
**Exit:** the state file records verified paths and commands.

| Step | Action |
|------|--------|
| 0.1 | Locate the repo root (`CMakeLists.txt` with `project(PSPRecomp)`) |
| 0.2 | Read/create `PSP_PROJECT_STATE.md` (`SKILL.md` §10) |
| 0.3 | Record `git rev-parse HEAD`, branch, `git status --porcelain` |
| 0.4 | Identify the active profile (`profiles/*/` with content; the `tow-3` profile is the current work) |
| 0.5 | Verify the build directory and configuration from `CMakeCache.txt` |
| 0.6 | Confirm the executable `sha256` against the analysis report |

**Never** start by running a build. Start by knowing what you are building.

---

## Phase 1 — Input identity

**Entry:** Phase 0 complete.
**Exit:** `relocations.unsupported == 0 && relocations.invalid == 0`, and `sha256` pinned.

```bash
psp_analyze profiles/<id>/game/<EBOOT> profiles/<id>/analysis/report.json
```

Record: `elf_type`, `is_psp_prx`, `load_base`, `entry_runtime`, module name/attributes/gp, `import_count`, `function_seed_count`.

**Gate:** a non-zero relocation failure is a hard stop. Everything downstream is built on overlapping bytes if fixups were skipped.

---

## Phase 2 — Corpus

**Entry:** Phase 1 gate passed.
**Exit:** corpus builds; `generated_units.hpp` present; the profile links (or at least the units compile).

```bash
psp_recomp <ELF> --auto profiles/<id>/generated
```

Review before moving on:

- `truncated_functions` should be small and explainable,
- `unsupported_instruction_occurrences` should be interpreted (data-as-code vs real gap — `02-allegrex-isa.md`),
- unit count and per-unit size should be sane for your build machine.

**Gate:** do not debug runtime behaviour against a corpus you do not trust.

---

## Phase 3 — Import surface

**Entry:** Phase 2 gate passed.
**Exit:** every import is either resolved to a name or explicitly listed as "unknown, implemented by NID".

```bash
psp_analyze ...            # regenerate imports after extending configs/nids.csv
```

Priority order for HLE work:

1. `IoFileMgrForUser` + `sceUmdUser` (the game cannot load without them)
2. `SysMemUserForUser` (partition memory)
3. `ThreadManForUser` (anything with threads)
4. `sceDisplay` + `sceGe_user` (first frame)
5. `sceAudio` / `sceSasCore` / `sceAtrac3plus` (sound)
6. `sceMpeg`, `sceUtility`, `sceLibFont`, `sceCtrl`, `sceImpose`, `sceRtc`, `scePower` (features)

**Gate:** a title that cannot open a file cannot boot. Nothing before I/O matters.

---

## Phase 4 — First dispatch

**Entry:** Phases 1-3 gates passed; profile host registers `module_start`.
**Exit:** execution reaches guest code and the dispatch loop is stable (no missing-function death, no immediate `unsupported`).

Evidence to capture:

- first 20 dispatched addresses,
- the first `Runtime::unsupported` (if any) with instruction word,
- the first import call and its arguments.

**Gate:** a missing-function death here is a **seed/boundary** problem (family A), not a decoder problem.

---

## Phase 5 — First frame

**Entry:** Phase 4 gate passed.
**Exit:** something recognisable on screen, reproducible from cold start.

Checklist: `sceDisplaySetMode`/`SetFramebuf` observed → `sceGeListEnQueue` observed → host draw calls observed → non-black framebuffer.

**Gate:** do not chase audio or gameplay before a frame exists. A frame is the cheapest proof that CPU + memory + import contract + display path are all coherent.

---

## Phase 6 — Media

**Entry:** Phase 5 gate passed.
**Exit:** files load from the archive/UMD path; audio plays or is deliberately stubbed; video either plays or is documented as unsupported.

**Gate:** media bugs are the most time-expensive class. Keep them isolated behind a documented HLE contract so later gameplay work is not blocked by them.

---

## Phase 7 — Gameplay stability

**Entry:** Phases 5-6 gates passed.
**Exit:** the game loop survives N minutes without a family-A/B/D death.

Work: remove triage constants, replace with real contracts, re-test **cold** after each batch, compare against PPSSPP at the same milestone.

---

## Continuous refresh triggers

| Trigger | Re-read |
|---------|---------|
| Before any build | `SKILL.md` §4 + state file |
| Before editing `include/psprecomp/*.hpp` | `10-agent-guardrails.md` §4 (corpus invalidation) |
| Before touching generated output | `16-psp-recomp.md` |
| After any crash | `13-decisional-brain.md` + state file |
| After 3 failures | `10-agent-guardrails.md` §6 (circuit breaker) |
| New profile | `docs/PROFILE_GUIDE.md` + `18-profile-host-and-hooks.md` |

---

## Cross-references

- Concrete boot→play walkthrough → `19-stripped-game-walkthrough.md`
- Rail-guard rules → `10-agent-guardrails.md`
- Pipeline detail → `03-psprecomp-pipeline.md`
