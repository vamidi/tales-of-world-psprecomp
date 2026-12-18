# 12b — PPSSPP MCP Playbook (live A/B against the emulator)

> **Use when:** you need to compare the recompiled host against real emulated behaviour, or you want to inspect guest state at a precise PC.
> **Companion:** `12-ppsspp-debugging.md` covers the *GUI* oracle and the general A/B method. This file covers the **MCP server** that turns it into tool calls.

---

## What this gives you

`mcp-ppsspp` drives PPSSPP through its **built-in WebSocket debugger**. No plugin, no bridge inside the emulator.

```
agent  --stdio-->  mcp-ppsspp  --ws-->  PPSSPP debugger
```

For recompilation work that means you can, from a session:

- pause the emulator and read the **exact guest state** at a PC,
- read arbitrary guest memory (a range up to 64 KiB at a time),
- set **execution breakpoints** and inspect registers when they hit,
- capture a **screenshot** to compare pixels with the host,
- inject **button presses** to reach a milestone deterministically,
- write memory/registers to test a hypothesis.

---

## Setup

### 1. PPSSPP side

1. Launch PPSSPP and load the game (`ISO` or `EBOOT`).
2. **Settings → Tools → Developer Tools → Allow remote debugger**.
3. PPSSPP shows a URL like `http://localhost:52814/debugger/index.html`. **That is the browser UI.** The MCP server needs only **host + port** — it dials `ws://localhost:52814/debugger` itself.
4. Keep the game window responsive — the debugger dispatches from PPSSPP's main loop, so a frozen UI means hanging tool calls.

> ⚠️ **The port is chosen per launch.** Do not assume it is stable: re-read it from the Developer Tools dialog (or the exe's listening socket) every time PPSSPP restarts, and update `PPSSPP_PORT`. Symptom of a stale port: `ppsspp_ping` times out while PPSSPP is clearly running.
>
> Verify the port independently before blaming the server:
>
> ```powershell
> Get-NetTCPConnection -LocalPort <PORT> -State Listen |
>   Select-Object LocalPort, OwningProcess
> ```
>
> A `version` event on the socket is the ground truth — a healthy one answers
> `{"event":"version","name":"PPSSPP","version":"v1.20.4"}`.

### 2. Server side

```bash
npm install -g mcp-ppsspp
# or, per-project:
npm install mcp-ppsspp
```

Local install used in this workspace: `C:\PPSSPP-MCP-v0.2.0`
(entry point `node_modules/mcp-ppsspp/dist/index.js`, bin `mcp-ppsspp`).

Verified working in this workspace: PPSSPP **v1.20.4**, port **52814** — the MCP
`version` event answered over `ws://127.0.0.1:52814/debugger`.

If you prefer pinning the absolute path instead of `npx`:

```json
{
  "mcpServers": {
    "ppsspp": {
      "command": "node",
      "args": ["C:\\PPSSPP-MCP-v0.2.0\\node_modules\\mcp-ppsspp\\dist\\index.js"],
      "env": { "PPSSPP_PORT": "52814" }
    }
  }
}
```

### 3. Register with your MCP client

```json
{
  "mcpServers": {
    "ppsspp": {
      "command": "npx",
      "args": ["-y", "mcp-ppsspp"],
      "env": { "PPSSPP_PORT": "52814" }
    }
  }
}
```

| Env var | Default | Purpose |
|---------|---------|---------|
| `PPSSPP_HOST` | `127.0.0.1` | WebSocket host |
| `PPSSPP_PORT` | **required** | Port from PPSSPP's Developer Tools dialog |

**Verify before doing anything else:** call `ppsspp_ping` (returns the emulator version), then `ppsspp_get_info` (title, disc ID, run state). If ping fails, stop and fix the connection — do not architect around a dead bridge.

---

## Verified tool surface

> Checked against the installed package (`mcp-ppsspp` **0.2.0**). Do not assume the upstream README is current — verify with the live tool catalog.

### Connection / state

| Tool | Use |
|------|-----|
| `ppsspp_ping` | Connectivity + version |
| `ppsspp_get_info` | Title, disc ID, version, run state |
| `ppsspp_pause` / `ppsspp_resume` | Halt / continue emulation |
| `ppsspp_step` | One MIPS instruction |
| `ppsspp_reset` | Soft-reset the loaded game |

### Memory

| Tool | Use |
|------|-----|
| `ppsspp_read8` / `read16` / `read32` | Single scalar reads (LE) |
| `ppsspp_write8` / `write16` / `write32` | Single scalar writes |
| `ppsspp_read_range` | Up to **64 KiB** as a byte array |
| `ppsspp_write_range` | Byte array write |
| `ppsspp_read_string` | Null-terminated UTF-8 — paths, names, format strings |

### CPU

| Tool | Use |
|------|-----|
| `ppsspp_get_registers` | All Allegrex registers |
| `ppsspp_set_register` | Force a register value (hypothesis testing) |
| `ppsspp_breakpoint_add` | Execution breakpoint at an address |
| `ppsspp_breakpoint_list` | What is set |
| `ppsspp_breakpoint_remove` | Remove one |

### Input / visual

| Tool | Use |
|------|-----|
| `ppsspp_press_button` | Press for N frames, auto-release |
| `ppsspp_press_buttons` | Set **persistent** button state |
| `ppsspp_send_analog` | Analog stick position |
| `ppsspp_screenshot` | Framebuffer as inline PNG |

---

## Capability gaps (plan around them)

The server is smaller than the PCSX2 one. Do not call tools that do not exist.

| Wanted | Not available | Substitute |
|--------|---------------|-----------|
| Memory diff | ❌ | Two `ppsspp_read_range` calls, diff the byte arrays host-side |
| Pattern scan | ❌ | `read_range` in windows, scan locally |
| Disassembly | ❌ | **`dump_function <elf> <addr> <n>`** (the project's own decoder — better anyway) |
| Expression eval | ❌ | Compute from `ppsspp_get_registers` values |
| Savestate save/load | ❌ | PPSSPP's own savestate UI |
| Thread / module listing | ❌ | Infer from memory + logs; or PPSSPP's debugger UI |
| Conditional breakpoints | ❌ | Break unconditionally, then `get_registers` and filter host-side |
| Clear all breakpoints | ❌ | Remove individually, or restart PPSSPP |

---

## The A/B protocol, in tool calls

### Step 0 — agree on the milestone

A milestone is a **PC or a screen**, not "a few seconds in". Write it down.

### Step 1 — capture the reference

```
ppsspp_ping
ppsspp_get_info
# drive the game to the milestone
ppsspp_press_button(button="start", frames=2)
ppsspp_pause
ppsspp_get_registers          # freeze the reference state
ppsspp_screenshot             # freeze the reference pixels
```

### Step 2 — capture the host

Run the profile executable with the same logging you use for imports, and stop at the same phase. If you cannot break at the same PC on the host, add a temporary check in the profile host (never in generated code).

### Step 3 — compare, one axis at a time

| Axis | PPSSPP | Host | Suspect if different |
|------|--------|------|----------------------|
| Register file at PC | `ppsspp_get_registers` | your logger | Earlier translation or HLE |
| Memory at a pointer | `ppsspp_read_range` | `copy_out` | Loader, relocation, or a writer |
| Import order/count | PPSSPP log console | `report_hle_histogram` | HLE contract |
| Pixels | `ppsspp_screenshot` | host framebuffer dump | GE decode or presenter |
| Strings/paths | `ppsspp_read_string` | your HLE's `fopen` args | Path or game-root mapping |

**Record the first divergence, not the last.**

---

## Breakpoint workflow

The breakpoint is the highest-value tool here, because it gives you a **precise** state instead of a sampled one.

```
ppsspp_breakpoint_add(address=0x08812345)
ppsspp_resume                 # runs until PC hits the breakpoint
ppsspp_get_registers          # state at the breakpoint
ppsspp_read32(address=<a0>)   # inspect the argument's target
ppsspp_breakpoint_remove(address=0x08812345)
```

Rules:

1. `ppsspp_breakpoint_add` requires **executable** memory; it errors on data addresses. That error is useful — it tells you the address is not code.
2. Breakpoints persist until removed or PPSSPP restarts. Keep a list (`ppsspp_breakpoint_list`) and clean up, or your next experiment starts with stale halts.
3. After a hit, the emulator is paused. Resume explicitly.
4. For "did we even get here?" use `ppsspp_get_info` + step counts rather than guessing from the screen.

---

## Deterministic milestones via input injection

This is the capability the PS2 playbook lacked and it changes how you write walkthroughs: you can **drive the game** to a milestone reproducibly.

```
ppsspp_press_button(button="cross", frames=3)   # confirm
ppsspp_press_buttons(buttons=["start"])          # hold
ppsspp_send_analog(x=128, y=0)                   # neutral/left
ppsspp_reset                                     # back to boot
```

| Button name | |
|-------------|---|
| `cross`, `circle`, `triangle`, `square` | Face buttons |
| `up`, `down`, `left`, `right` | D-pad |
| `start`, `select`, `home` | System |
| `ltrigger`, `rtrigger` | Shoulders |

Use this to make "reach the title screen" a **scripted, repeatable** step instead of a manual one, so the host can be compared at exactly the same point every run.

---

## Memory ranges that matter

| Range | Region |
|-------|--------|
| `0x00010000`–`0x00013FFF` | Scratchpad (16 KiB) |
| `0x04000000`–`0x041FFFFF` | VRAM / eDRAM (2 MiB) |
| `0x08000000`–`0x087FFFFF` | Kernel RAM (8 MiB, low half) |
| `0x08800000`–`0x09FFFFFF` | **User RAM (24 MiB)** — most game state |
| `0xBC000000+` | Hardware registers (cached alias `0x1C000000`) |

Kernel mirrors at `0x88xxxxxx` map to the same physical RAM as `0x08xxxxxx`.

> Cross-check with `db-memory-map.md`. Addresses in tool calls are **guest** addresses, exactly like the ones in `psp_analyze` output — that is what makes the comparison valid.

---

## Discipline

| Do | Don't |
|----|-------|
| `ppsspp_ping` before a session of work | Assume the bridge is alive |
| `ppsspp_pause` before reading state | Read registers while running and call it evidence |
| Compare at one PC | Compare "around the same time" |
| Log the address you asked about | Trust a remembered address |
| Remove breakpoints after use | Leave halts that corrupt the next run |
| Verify tool names against the live catalog | Copy names from a README |

**`ppsspp_set_register` / `ppsspp_write32` — two legitimate uses, one trap.**

1. **Parity test (valid).** Apply the *same* write in both arms — emulator and host — then compare the next observable step. If they diverge, the difference is downstream of that write, which localises the bug. This is the correct way to use these tools for A/B work.
2. **Forcing state to reach a branch (valid).** Set a flag or signal a semaphore to take a path you cannot otherwise reach, and learn what that path does. Record that the state was forced.
3. **The trap.** A write that unblocks the *host* is evidence about the guest's contract — not a fix, and not proof the recompilation is correct. If you needed it to advance, the producer of that value is missing or wrong: revert the write and fix the producer (usually an HLE contract, `04-hle-nid-imports.md`).

Never leave a `set_register` / `write*` call in a run you are presenting as evidence that "the host works".

---

## When the server is unavailable

Fall back to `12-ppsspp-debugging.md` (GUI: Log Console, Disassembly, Memory View, GE Debugger). Record in the state file that no MCP oracle was available — a claim of comparison without a captured reference is not a comparison.

---

## Cross-references

- GUI oracle + general A/B method → `12-ppsspp-debugging.md`
- Instruction truth (instead of an MCP disassembler) → `02-allegrex-isa.md`
- Memory semantics → `db-memory-map.md`
- Reasoning loop → `13-decisional-brain.md`
- Walkthrough → `19-stripped-game-walkthrough.md`
