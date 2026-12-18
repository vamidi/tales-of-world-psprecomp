# 13 — Decisional Brain: How to Reason When You Are Stuck

> **Use when:** you have made two changes and the symptom has not moved, or you notice you are circling.
> This file is about *how you think*, not what the code looks like.

---

## The five-step loop

Run this **every** time you face a non-trivial symptom. Duplicated across sessions, it is the single highest-value habit in this skill.

---

### Step 1 — State the symptom as an observation

Not an interpretation. Not a cause.

| Bad | Good |
|-----|------|
| "The renderer is broken" | "The host logs 0 `sceGeListEnQueue` calls in 60 s" |
| "HLE is wrong" | "`sceIoOpen` returns 3 for a path PPSSPP returns -1 for" |
| "Threading is broken" | "The same PC repeats 4,000 times, import `sceKernelWaitSema` fires each time" |

If you cannot write the observation in one sentence with a number in it, you do not have one yet.

---

### Step 2 — Name the layer

Pick **one**. Ambiguity here is why sessions thrash.

```
input/hash → loader/relocations → analyzer seeds → decoder →
generator → framework runtime → profile HLE → host subsystem → build env
```

| Evidence | Layer |
|----------|-------|
| `relocations.unsupported > 0` | Loader |
| `truncated_functions` jumped | Analyzer seeds |
| `Runtime::unsupported` at a data address | Decoder *or* seeds |
| Import returns a plausible lie | Profile HLE |
| Import never called | Framework dispatch **or** upstream blocker |
| Compiles only sometimes | Build env |

---

### Step 3 — Build a falsifiable hypothesis

Write it as: **"If X is the cause, then changing Y will make Z change, and W will not."**

| Hypothesis | Prediction |
|------------|------------|
| "The game never draws because it is waiting on `sceIoOpen`" | Forcing `sceIoOpen` to succeed will increase `sceGeListEnQueue` above 0 |
| "HLE returns success before writing the output buffer" | Logging the buffer before/after shows the guest read stale bytes |
| "Semaphore is never signalled" | Instrumenting `signal`/`wait` shows wait > signal with no producer |

If both outcomes are consistent with your hypothesis, it is not falsifiable. Rewrite it.

---

### Step 4 — Change one thing

One. Not "the HLE and the dispatch path". One change, one run, one comparison.

Corollary: **do not batch**. A batch that "works" teaches you nothing about which part mattered, and you cannot revert half of it.

---

### Step 5 — Record, then decide

Update `PSP_PROJECT_STATE.md` with:

- the observation,
- the layer,
- the hypothesis and its outcome,
- the first new divergence (if any).

Then choose: **continue** (evidence accumulating), **reframe** (hypothesis falsified), or **escalate** (circuit breaker — `10-agent-guardrails.md` §6).

---

## Diagnosis escalation ladder

Move *up* one rung at a time. Each rung costs more, so do not skip.

| Rung | Technique | Cost | When |
|------|-----------|------|------|
| 1 | Read the log line you already have | free | always |
| 2 | Add one targeted log (import args, call count) | minutes | rung 1 inconclusive |
| 3 | `dump_function` the exact address | minutes | need instruction truth |
| 4 | Ghidra decompile + xrefs | tens of minutes | need intent |
| 5 | PPSSPP A/B at a milestone (`12-ppsspp-debugging.md`) | tens of minutes | need behaviour truth |
| 6 | Memory/register dump comparison | an hour+ | need byte-level divergence |
| 7 | Hand-written native fast path | hours | need a measured leaf replaced |

Escalating to rung 7 to avoid rung 2 is the classic expensive mistake.

---

## Anti-patterns (name them in yourself)

| Anti-pattern | Tell | Antidote |
|--------------|------|----------|
| **Confident guess** | "This must be it" with no evidence | Write the prediction first |
| **Patch drift** | Third variant of the same fix | Circuit breaker |
| **Layer smuggling** | Profile fix for a framework bug (or vice versa) | Re-read `docs/ARCHITECTURE.md` |
| **Metric chasing** | Optimising before correctness | Phase gates (`11-operational-phases.md`) |
| **Occam's shortcut** | Blaming the decoder from memory | `dump_function` |
| **Narrative lock** | Explaining new evidence inside the old story | Restate the observation from scratch |
| **Silent NOP** | `Runtime::unsupported` replaced by return | Keep failures loud |
| **Test-free confidence** | "Should be fine" | Verification ladder (`10-agent-guardrails.md` §5) |

---

## When the evidence contradicts the story

The story loses. Always.

1. Write down what you expected and what happened.
2. Delete the hypothesis **explicitly** (do not quietly narrow it).
3. Start at Step 1 with the new observation.
4. Record the falsification in the state file — a wrong hypothesis documented is worth more than a right one guessed.

---

## Asking the user

Ask only for facts you cannot detect locally:

| Legitimate | Not legitimate |
|-----------|----------------|
| Which title/region is the target | "Can you check if the renderer works?" |
| Where the game files live | "Does this look right to you?" |
| Whether a hypothesis is acceptable to pursue | Permission to skip reading output |

---

## Cross-references

- Mistake taxonomy → `10-agent-guardrails.md`
- Failure families → `06-game-porting-playbook.md`
- Oracle protocol → `12-ppsspp-debugging.md`
- Phase gates → `11-operational-phases.md`
