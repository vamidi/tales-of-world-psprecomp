# 07 — PSP Code Patterns You Will Actually Meet

> **Use when:** decoding a hot function, reading a display list, or explaining why the guest is spinning.
> **Note:** these are *guest-side* patterns. The recompiled C++ already follows them; you are reading them to understand behaviour, not to rewrite them.

---

## 1. SDK wrapper thins

A large fraction of a retail EBOOT is one-line wrappers around imports:

```
addiu  sp, sp, -0x18
sw     ra, 0x14(sp)
sw     a0, 0x10(sp)     # keep arg across the call
jal    sceIoOpen        # stub slot in the 0x08B2xxxx range
 addiu a1, zero, 1      # delay slot executes before the call
lw     ra, 0x14(sp)
jr     ra
 addiu sp, sp, 0x18
```

**Implication for you:** when an import is unresolved, *every* caller of every wrapper dies. Resolving a single NID can revive dozens of call sites at once — check the import histogram before assuming a function-specific bug.

---

## 2. Stub-slot calls

Imports live in the module's stub table (`PspModuleInfo::stub_top .. stub_end`). A call into that range is an **import call**, not a function call.

`psp_analyze` records them as `PspImport { library, nid, stub_address }`. If you see a crash inside the stub range, it is a **binding/dispatch** problem, not a translation problem.

---

## 3. The delay-slot branch

```
beqz   a0, .Lskip
 move  v0, zero        # executed whether or not the branch is taken
```

or the nastier form:

```
jr     ra
 lui   v0, 0x0890      # sets the return value on the way out
```

Rules: the delay slot always executes; a `jr` in a delay slot of another branch is legal. Never "normalise" these — the decoder already models them, and `has_delay_slot()` is authoritative.

---

## 4. Busy-wait / poll loops

```
.Lpoll:
  jal   sceCtrlPeekBufferPositive
  beqz  v0, .Lpoll
   nop
```

or the blocking form:

```
  jal   sceKernelWaitSema
  move  a0, s0
```

Clues that you are in family D (timing), not a translation bug:

- the **same PC** repeats with no forward progress,
- the surrounding function is dominated by one import,
- the import returns "success" but nothing changes.

**The fix is almost never in the loop.** It is in the HLE contract: signal the semaphore, complete the async callback, or make the blocking call actually block.

> Historical warning, worth inheriting: making an async operation complete **instantly** can change guest behaviour — the guest may observe completion in a window where real hardware could not. If a fix "obviously works" but the game deadlocks, suspect instantaneous completion.

---

## 5. Display lists (GE command buffers)

Games queue GE work as packed command buffers:

- `sceGeListEnQueue(list, stall, cbid, ...)` where `list` is a **guest address**
- the buffer is a sequence of commands; the uppermost bits of each word select the command
- `sceGeListSync` / `sceGeDrawSync` are the completion contracts

You will see functions that *build* these buffers with `sw` sequences and pointer bumps. That is normal guest code; it does not need special treatment. What needs attention is the **profile host** that consumes them.

| Symptom | Where the bug is |
|---------|------------------|
| No draw calls reaching the host | `sceGeListEnQueue` HLE |
| Draw calls with wrong sizes/positions | Display-list decode |
| Right geometry, wrong look | Render-state decode (test/blend/texture) |
| Picture but no flip | `sceDisplay` set/present path |

---

## 6. Media pipeline patterns

| Import family | Pattern | Typical trap |
|---------------|---------|--------------|
| `sceMpeg` | ring buffers + `sceMpegGetAvcAu` / `sceMpegAvcDecode` | Decoder ring-buffer bookkeeping; "frame ready" signalling |
| `sceAtrac3plus` | `CreateDecoder` → `AddStreamData` → `GetNext` | Sound-loop reset semantics; fake-first-frame |
| `sceSasCore` | SAS voice setup + `sceSasSetVoice` per voice | Voice/pitch/loop params; mixing sample rate |
| `sceAudio` | `sceAudioOutputBlocking` / `OutputPannedBlocking` | Blocking-until-consumed contract |

These are the deepest HLE work in any PSP port. Do them **after** boot and I/O, never before.

---

## 7. Threads, semaphores, callbacks

`ThreadManForUser` is the largest real-import group in a typical title (18 in the shipped `nids.csv`, **40** in the `tow-3` EBOOT).

Patterns:

- `sceKernelCreateThread` → `sceKernelStartThread` with a **guest function pointer argument**; your HLE must not start it synchronously
- `sceKernelCreateSema` / `WaitSema` / `SignalSema` — the most common source of family-D deadlocks
- `sceKernelCreateCallback` + `DelayThreadCB` — callbacks must be deliverable, or the guest sleeps forever
- `sceKernelExitDeleteThread` — thread teardown, not process exit

Priority and ordering matter: a thread that should have been preempted changes the interleaving. Do not "fix" a hang by making everything synchronous without checking who was supposed to yield.

---

## 8. Self-modifying / generated code

PSP titles sometimes write code into guest RAM and execute it. Signs:

- `Runtime::unsupported` at an address with no file-backed content,
- a jump target that is inside a data allocation,
- a write to a page that is later `jr`'d into.

The recompiler only covers **statically present** code. Dynamically generated code is a real limitation, not a bug to paper over — see `01-psp-hardware-bible.md` §What the framework does not model.

---

## Cross-references

- Instruction groups → `02-allegrex-isa.md`
- GE details → `db-ge.md`
- Runtime API → `17-psprecomp-runtime.md`
- Signal/deadlock debugging → `12-ppsspp-debugging.md`, `13-decisional-brain.md`
