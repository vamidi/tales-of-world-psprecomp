# db-ge — Graphics Engine (Command Streams)

> **Use when:** the guest draws but the host does not, or pixels are wrong.
> **Honesty note:** GE register encodings are revision-sensitive. This file describes the *shape* of the problem and where things live in this project — it deliberately does not ship an invented register table.

---

## What the GE is, for recompilation purposes

The GE is **not recompiled** and **not emulated instruction-by-instruction**. Guest code builds **display lists** (packed command buffers in guest RAM) and hands them to the GE through `sceGe_user` imports. A real GE consumes those lists and rasterises into eDRAM.

In PSPRecomp:

| Layer | Owner |
|-------|-------|
| Building the command buffer | Guest code (recompiled — you only read it) |
| `sceGeListEnQueue` / `sceGeDrawSync` | **Profile HLE** |
| Decoding the command buffer | **Profile renderer** |
| Rasterising | Host GPU (profile backend) |
| Presenting | Profile, driven by `sceDisplay` HLE |

There is no framework renderer. `docs/ARCHITECTURE.md` puts "renderer/audio/input integration" squarely in the profile.

---

## The `sceGe_user` surface (typical)

These are the imports you will implement first. Exact NIDs come from your title's `*_imports.csv`, not from memory.

| Import | Role |
|--------|------|
| `sceGeListEnQueue` | Submit a display list (guest pointer!) |
| `sceGeListEnQueueHead` | Submit at the front |
| `sceGeListDeQueue` | Cancel |
| `sceGeListSync` | Wait for a specific list |
| `sceGeDrawSync` | Wait for all drawing |
| `sceGeEdramGetAddr` / `GetSize` | eDRAM base/size as **guest** addresses |
| `sceGeSetCallback` / `GetCallback` | Draw-completion callbacks |
| `sceGeBreak` / `Continue` | Debug pause/resume |

`tow-3` imports 11 of these.

### The contract that matters

`sceGeListEnQueue` must **not** pretend success if your renderer did nothing. A fake success lets the game proceed as if frames are being produced, and the "black screen" then appears hundreds of calls later.

---

## Command buffer shape

A display list is a sequence of 32-bit words where the upper bits select the command and the lower bits carry the payload or a count. Commands come in families:

- **register writes** (set GE state),
- **vertex/primitive submission** (draw something using current state),
- **jumps/calls** within the list,
- **finish/sync**,

and the payload data follows the command. Because the encoding changes between GE revisions, decode against a reference:

| Need | Where |
|------|-------|
| Authoritative encoding | psdevwiki GE page |
| Working decoder to compare | PPSSPP `GPU/` sources |
| Real submitted stream | PPSSPP GE Debugger frame capture |

---

## Where rendering bugs actually live

| Observation | Conclusion |
|-------------|-----------|
| `sceGeListEnQueue` never called in the host log | **Not a renderer bug.** The guest never reached drawing — go back to import/thread work |
| Called, but host enqueues 0 draws | Display-list decode or HLE that swallows the list |
| Draw count matches PPSSPP, image wrong | Check GE render state (test/blend/texture), not timing |
| Correct draws, black output | Framebuffer address/stride/format in the presenter |
| Tearing / stutter | Present timing vs `sceDisplay` vblank HLE |

**Cheapest diagnostic in the whole project:** run the same milestone in PPSSPP's GE Debugger. If PPSSPP also submits nothing, the renderer is innocent — you have an upstream stall (`12-ppsspp-debugging.md`).

---

## eDRAM

`sceGeEdramGetAddr` returns a **guest** address. From that point on:

1. Never treat it as a host pointer.
2. Framebuffer reads/writes go through `GuestMemory`.
3. Stride and pixel format come from the GE state, not from an assumption of `width * 4`.

A mismatch between the guest's assumed stride and the presenter's stride is the most common "geometry is right but the image is diagonal garbage" cause.

---

## Display path

`sceDisplay` (10 imports in `tow-3`) owns mode and framebuffer selection:

- `sceDisplaySetMode` — resolution/refresh,
- `sceDisplaySetFramebuf` — which buffer to show, and when,
- `sceDisplayWaitVblankStart` / `_CB` — the pacing primitive games rely on.

If vblank never fires, games that pace on it will appear to hang while the CPU is fine. That is a **timing/HLE** bug, not a graphics bug — but it presents as "no frames".

---

## Practical order of work

1. Implement `sceGe_user` HLE so submissions are **observed** (log count + address).
2. Build a minimal decoder that recognises the commands your title actually uses (census them from a captured stream — do not implement the whole set blindly).
3. Render nothing but clear-colour, and verify the framebuffer reaches the presenter.
4. Add geometry.
5. Add state (texture/blend/test).
6. Compare against PPSSPP at each step.

---

## Cross-references

- Guest-side draw patterns → `07-psp-code-patterns.md` §5
- Oracle protocol → `12-ppsspp-debugging.md`
- HLE contracts → `04-hle-nid-imports.md`
- Memory access rules → `db-memory-map.md`
- External sources → `08-debugging-and-references.md`
