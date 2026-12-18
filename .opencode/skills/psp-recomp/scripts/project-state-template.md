# PSP_PROJECT_STATE.md — Template

> Copy to the project root as `PSP_PROJECT_STATE.md` and fill it in.
> Keep it **factual and short**. Another session must be able to resume from it without reading this conversation.

---

```markdown
# PSP Project State

> Auto-maintained. Read at session start, update after every major action.

## Repository
- PSPRecomp path:
- Git branch / commit:
- Working tree status:        # git status --porcelain, summarised
- OS / compiler / generator:
- Build directory:

## Target
- Title and region/revision:  # e.g. Tales of the World: Radiant Mythology 3 (Japan)
- Product code:               # e.g. NPJH50353
- Profile ID:                 # e.g. tow-3
- Executable path:            # profiles/<id>/game/<EBOOT>
- ELF type / load base:       # e.g. ET_EXEC / 0x08804000
- Executable sha256:          # PIN THIS
- Module name / gp:           # from the analysis report
- Current phase:              # 0-7, see 11-operational-phases.md

## Analysis and corpus
- Report path:
- relocations.unsupported / .invalid:   # must both be 0
- import_count / import_libraries:
- function_seed_count:
- truncated_functions:
- Generator mode:             # auto | manual(<csv>)
- Generator command:
- Unit count / span:

## Build and run
- Configure command:
- Build command:
- Test command:
- Launch command:
- Last verified result:       # e.g. "builds; launches; stops at 0x088xxxxx"

## Current diagnosis
- Observation:               # one sentence, with a number
- Layer:                     # loader | seeds | decoder | generator | runtime | HLE | host | build
- Hypothesis:
- Prediction if true:
- Evidence for / against:

## HLE surface
- Implemented:
- Triage constants still in the tree:   # MUST be replaced before "done"
- Unknown NIDs:

## Changes and verification
- Changed files:
- Tests run and actual results:
- Verification rung reached:  # 0-5, see 10-agent-guardrails.md §5
- Known limitations / risks:

## Learned patterns
- `X causes Y; fix with Z`   (include the evidence and the scope)
```

---

## Filling it honestly

| Field | Common lie | Consequence |
|-------|-----------|-------------|
| `sha256` | omitted | Every later comparison is unfalsifiable |
| `truncated_functions` | "probably fine" | Boundary bugs blamed on the decoder |
| `verification rung` | "works" | Next session trusts a rung you never reached |
| `Triage constants` | left blank | `ret0` HLEs ship and cause diffuse failures |
| `Layer` | "everything" | No hypothesis is possible |

---

## Session close

1. **Synthesize patterns**, not a diary. One line per reusable lesson: `X causes Y; fix with Z`.
2. **Update** phase, last verified result, triage-constant list.
3. **Re-read** the file end-to-end. If it does not let a fresh session continue safely, it is not finished.

Skipping step 3 is how a "state file" becomes decoration.
