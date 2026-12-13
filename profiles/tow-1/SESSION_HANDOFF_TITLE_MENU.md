# ToW1 Switch — title-menu draw handoff (2026-11-29)

## Status
The title/start screen is reached but the interactive title menu never draws.
The display holds the opening movie's last frame (vaguely "Tales of World
Radiant Mythology") and flickers. Everything up to the movie EOF and
`title.arc` load is confirmed working.

## Confirmed working (current NRO)
- Module completion is now in the game's `sceKernelStartModule` path
  (`start_module` reports status 1), plus a dispatcher completion in
  `wakeup_thread` guarded by `g_mpeg_player != nullptr`, so the title task
  runs before the module queue is released.
- Title task: `disc0:/PSP_GAME/USRDIR/title/title.pmf` open, soundThread uid 7,
  `user_main` leaves the libfont module loop and runs at `0x08B1D840`.
- `title.arc` load confirmed in `logs/tow1.err.log`:
  `lseek fd=11 ... -> 65896448` (`0x3ED8000`) then
  `read 145 sectors / 296,960 bytes`; `title.pmf` opened immediately after.
- Movie end: `MpegPlayer frames=3120`, `eof=1`, `g_mpeg_video_eof=1`,
  `g_atrac_eof=1` (soft audio EOF fired).
- Presenter holds the last non-black frame (`tow1_window.cpp`,
  `last_visible_frame`) to reduce flicker; auto-guild block restored.

## Remaining blocker
At the video EOF breakpoint (`tow1_hle.cpp` line ~4780, `g_mpeg_video_eof = true):
- `user_main` at `0x08B1D840`
- GE list count frozen at **514**; no title-menu GE list is queued after EOF
- VRAM `0x04088000` = last movie frame; VRAM `0x04000000` = all zero
- Scene/frame-manager object `0x08E136E4` render callbacks `+4`/`+12` are zero
- `title.arc` is loaded but the title-menu draw is not submitted

Next session: trace the title-scene code at `0x08B1D840` after EOF and the GE
enqueue/draw path. Determine why the loaded `title.arc`/EZBIND title-menu assets
do not produce a new GE draw list, and whether the scene callbacks are supposed
to be installed there. Also check the display/presenter alternation
(`0x04088000` vs `0x04000000`).

## Key guest addresses
- libfont module queue: `0x08B18000`/`0x08B180FC`
- frame manager: `0x08B34CAC`
- title/font scene: `0x08B1D840`
- title.pmf file-read helper (PC log `ra`): `0x08B1DCB0` / return `0x08B1DD2C`
- title scene callers: `0x08805690`, `0x0880579C`, `0x088057BC`
- title.arc gzip stream in ISO: `65,896,448` = `0x3ED8000`
- title.pmf path: `disc0:/PSP_GAME/USRDIR/title/title.pmf`
- scene/frame-manager object: `0x08E136E4` (callbacks `0x08E136E8`/`0x08E136F0`)
- display descriptor: `0x08E136F4`; base `0x04000000`, stride `0x200`, format 3,
  display offset `0x88000` -> `0x04088000`

## GDB recipe
Console: `192.168.0.245`; GDB stub `22225`. PID/base change on every launch.

1. Find process/base:
```
gdb -batch -ex "set confirm off" -ex "target extended-remote 192.168.0.245:22225" \
    -ex "info os processes"
# then attach <pid>, monitor get info  -> Tow1NX.elf base <base>
add-symbol-file out/tow-1-nx/bin/Tow1NX -o <base>
```
2. Thread/scheduler walk uses `g_scheduler` (`tow1::(anonymous namespace)::g_scheduler`).
   `ThreadRecord` records need `(char*)node+16` for the pair.
3. Open-file table: `g_files`; pair node offset `(char*)node+8`.
4. MpegPlayer: `g_mpeg_player` symbol link `0x70D1238`; read the unique_ptr raw
   pointer at `base+0x70D1238`, then the `MpegPlayer` first word is `Impl*`;
   `frames` at Impl+64, `eof` at Impl+56, width/height +44/+48.
5. Video EOF breakpoint: grep the current line for `g_mpeg_video_eof = true`
   (was `tow1_hle.cpp:4780`), then:
```
break tow1_hle.cpp:<line>
commands
silent
frame function tow1::run
p/x runtime.cpu_.pc
set $ram = (unsigned long)runtime.memory_.bytes_._M_impl._M_start
set $vram = (unsigned long)runtime.memory_.vram_._M_impl._M_start
set $scene = $ram + (0x08E136E4 - 0x08000000)
x/16xw $scene
x/32xw $vram
x/32xw $vram + 0x88000
detach
quit
end
continue
```
6. For GE-list tracing, break `tow1::execute_ge_list`; the `list` arg is a guest
   address (often uncached alias, canonicalize with `& 0x1FFFFFFF`). Read the
   RAM buffer at `bytes_._M_start + (canonical - 0x08000000)`.

## PC reference
```
$env:PSPRECOMP_FILE_DIAG='1'
$env:PSPRECOMP_TOW1_SKIP_MOVIE='1'
$env:SDL_VIDEODRIVER='dummy'
$env:SDL_AUDIODRIVER='dummy'
out/tow-1/bin/Tow1Native.exe profiles/tow-1/game/eboot.dec profiles/tow-1/game/root
```
PC expected sequence (observed): ISO seek/read `0x3ED8000` -> `title.pmf`
open -> soundThread -> module queue. PC log stops at the module queue at the
dispatch limit; the PC is the reference for the title-scene/asset path.

## Build / console
- Build: `profiles\tow-1\scripts\build-nx.bat` -> `out\tow-1-nx\Tow1NX.nro`
- Upload: to `/switch/tow1/Tow1NX.nro` via FTP `192.168.0.245:5000`
  (sys-ftpd closes on game launch; exit game to start FTP).
- `tow1.cfg` currently: `PSPRECOMP_TOW1_WALL_CLOCK=1`,
  `PSPRECOMP_TOW1_GE_TIME_DIAG=1`, `PSPRECOMP_FILE_DIAG=1`
  (backup `tow1.cfg.bak`).
- Logs: `/switch/tow1/logs/tow1.err.log`; file-diag lines are `[tow1][io]`.
- The source changes are uncommitted.

## Latest: after the video-EOF fix
- `sceMpegGetAvcAu` and `sceMpegAvcDecode` now return `0x80618001` at
  `g_mpeg_video_eof` instead of endlessly supplying AUs / success.
- Result: the movie loop exits; the screen goes black at movie end instead of
  looping on the final frame. `frames=3120`, `eof=1`, `eofV=eofA=1`.
- `title.pmf` + soundThread still present.
- Remaining: `user_main` still at `0x08B1D840`; GE count **frozen at 514**; no
  title-menu GE list; scene callbacks `0x08E136E4+4/+12` still zero; display
  blank/black.
- The movie EOF is no longer the target. Next: trace the `0x08B1D840`
  title-scene code after the movie loop exit and find why it never queues the
  title-menu draw.

## 2026-11-29 (later): root cause of the frozen movie pump

The movie pump is the guest function at `0x08B1AD88` (called once from
`0x08B1A8C8`, caller state machine in `FUN_08B1A???`).  It never returned, so
the caller never advanced past the movie; the title-menu task was never
started.  Disassembly + PC runs + a PPSSPP oracle at the pump showed that the
pump is a ringbuffer producer/consumer driven through the `sceMpeg*` NIDs:

- `0x08B1B018` calls `sceMpegRingbufferAvailableSize` (0xB5F6DC87) then
  `sceMpegRingbufferPut` (0xB240A59E); the returned packet count advances the
  guest's `s2` byte counter (`gpr18`) towards `s3` (stream size, `0x1ACA800`
  for `title.pmf`).
- `0x08B1B0C8`/`0x08B1B0D0` set the pump's "no space / finished this cycle"
  flag (`gpr22 = 0`) only when `sceMpegRingbufferAvailableSize` returns 0
  (ring full) or when `s2 == s3` and the ring is empty.
- `0x08B1B0F8` is the per-cycle finish path; it polls `sceCtrlPeekBufferPositive`
  and `sceMpegAvcDecodeStop` (0x740FCCD1).
- `0x08B1D1C4` is the video AU fetch (GetAvcAu 0xFE246728 + AvcDecode
  0x0E3C2E9D); `0x08B1D0DC` is the Atrac fetch (GetAtracAu 0xE1CE83A7 +
  AtracDecode 0x800C44DF).
- The pump stops only when both streams report `0x80618001` and the ring
  state converges; the old HLE returned success-with-empty-AU for Atrac, never
  tracked ringbuffer consumption, and never drained the AUs buffered at host
  EOF, so the pump spun forever.

HLE fixes now in `profiles/tow-1/host/tow1_hle.cpp` (uncommitted):
1. `sceMpegQueryStreamSize` stores the real stream size; `RingbufferPut`
   clamps to it and accumulates `used` packets instead of always filling the
   ring.  This makes the guest's `s2` reach `s3` exactly.
2. GetAvcAu/GetAtracAu consume one ringbuffer packet per AU and continue to
   report an AU after host EOF while the guest ringbuffer still has buffered
   packets; `ringbuffer_drain_all` releases the remainder on the first EOF AU.
3. GetAtracAu reports `0x80618001` when both audio/video have ended and the
   ring is drained.
4. AvcDecode/AtracDecode return a synthetic success for those drain AUs
   (`g_avc_drain_frame`/`g_atrac_drain_frame`).
5. `sceMpegAvcDecodeStop` reports pending frames (`g_avc_stop_pending = 3` at
   host video EOF) like the real AVP display-buffer drain.

PC result with `PSPRECOMP_TOW1_SKIP_MOVIE=1`: the pump returns (`[pump] ret`
via `0x08B1AEF8`) and GE list submissions jump from 531 to >35k instead of
freezing.  Still to verify on hardware: whether the caller's state machine
reaches the title-menu branch (pump return 0 vs 1) and whether AU PTS (still
written as zero) is required for the movie timeline.  Console was unreachable
(ping/FTP/GDB stub down) at the end of this session.

Oracle notes (PPSSPP 1.20.4, same ISO):
- At `0x08B1AF8C` mid-movie: `s2=0x00C1A000`, `s3=0x01ACA800`; AU rate is one
  GetAvcAu/AvcDecode per loop.
- At `0x08B1B0F8` (per-cycle finish): `ra=0x08B1AE04`, `s2=0x001E6000`,
  `s3=0x01ACA800`, i.e. the pump returns every cycle long before EOF; it is not
  a one-shot "play the whole movie" call.
- `0x08B1D740` = `[obj+20]-[obj+16]`, `0x08B1D750` = `[obj+16]`,
  `0x08B1D70C` pushes into a small ring.

## 2026-11-29 (hardware verification)

Built `out/tow-1-nx/Tow1NX.nro` with the fixes above and ran it on the
console. Result: the movie pump **does** complete now.

- At ~110 s the movie player is still decoding; at ~5 min the thread list no
  longer contains the pump and no longer contains `soundThread` (uid 7):
  - `uid=1 user_main` pc `0x08B34CAC` (inside the display present path, right
    after `sceDisplaySetFrameBuf`)
  - `uid=2 FileReadTask` `0x08B06B88`, `uid=3 cSoundManager` `0x08B2CE44`,
    `uid=4 cSoundAtrac3` `0x08B1C364`, `uid=5 ModuleDispatcher` `0x08B17FD8`
- `g_mpeg_bytes_fed == g_mpeg_stream_size == 0x1ACA800`.
- `g_lists_executed` grew from 514 to 35k–72k; `[tow1-nx] present` is ~60 fps,
  GE time ~0.24 ms/list. The game is alive and rendering every frame.
- But the screen is black and the title pointer the HLE probes,
  `0x08DB61D0`, is **0** (`tow1_hle.cpp` PRESS_START path). The engine never
  enters the title state.
- `0x08E136E4` (called the "scene object" in the earlier notes) is actually
  part of the game's internal pool/allocator: PPSSPP's first write there is
  `Write32 at 08e13700, PC=08b37144 (z_un_08b37054)`, a free-list/allocator
  init. Do **not** use it as the title-scene state. It is zero in the recomp
  because our heap layout/init timing differs; that is not the blocker.
- The HLE's `PSPRECOMP_TOW1_PRESS_START` injector (Start at 95 s, Cross at
  96 s) was enabled and the game relaunched: still `titleptr=0`, still black,
  user_main still in the present loop. So the remaining failure is *not*
  pad input and not the movie pump.
- PPSSPP oracle: with a clean process start it reaches the title movie/logo
  and `0x08E136E4`/`0x08DB61D0` differ from our run; PPSSPP is the reference
  for the next state-machine comparison.

Next lead: trace the engine state machine after `user_main` returns from the
movie task. `0x08805690`/`0x0880579C`/`0x088057BC` are the title-scene call
sites in unit 0000; verify whether they are reached after the movie. The
movie pump now returns 0 every cycle (`0x08B1AEF8`), so check whether the
caller's "done" branch (`0x08B1AA90`, pump return != 0) is ever taken and
whether `0x08DB61D0` is set there. The remaining work is in the engine's
post-movie transition, not in `sceMpeg`.

## 2026-11-29: 0x08DB61D0 is NOT a post-movie flag

Traced the post-movie branch and the title pointer:

- Pump `0x08B1AD88` returns `gpr21`; on hardware/PC it returns **0**
  (`[pump] ret ... gpr21=00000000`, ra `0x08B1AEF8`).
- `0x08B1A8DC` therefore takes `gpr2 == 0` -> `0x08B1A8E4`.
- `0x08B1A8E4` reads `[0x08E0C2A4]` (=1, audio enabled), compares against
  `gpr16` (=1), and jumps to `0x08B1AA7C`, which calls
  `sceKernelWaitThreadEnd` (`0x08B7B6B0`, NID 0x278C0DF5) on the movie sound
  thread handle `[0x08E11F74]`.
- It then loops through `0x08B1A8F0`/`0x08B1A8FC`/`0x08B1A900` checking the
  movie status globals. This whole caller function never calls the title
  pointer setter.

The title pointer has exactly one writer and one caller:

- Setter: `0x08805550` = `[0x08DB61D0] = a0; return` (unit 0000).
- Only caller: `0x08821670` inside `0x08821658` (unit 0014). It stores
  `0x08BB4A60` and then waits for the pointer to be cleared, pumping the
  libfont module queue (`0x08B17F8C`, `0x08806100`).
- Consumer: `0x088057E4`, reached when `[0x08DB61D0] != 0` at
  `0x08805690`. It calls `0x08B10540` and then stores 0 at `0x088057EC`.
  `0x08B10540` is the title/font scene init (calls libfont `0x08B1FACC`,
  `0x08B1F900`, display `0x08B34A68`, libfont `0x08B1A5B8`).
- Hardware proof: attaching immediately after a fresh launch showed
  `[0x08DB61D0] = 0x08BB4A60`; minutes later (post-movie) it is 0. It is a
  **boot-time title/font scene init request**, set and consumed long before
  the movie ends.
- Definitive watchpoint run (fresh launch, watch through the whole movie):
  - `START titleptr=08bb4a60`
  - one and only one write: `titleptr=00000000 guest_pc=088057ec`
    (the consumer clear at `0x088057EC`)
  - no further writes through the movie end and the black post-movie state.

Consequence: the HLE `PSPRECOMP_TOW1_PRESS_START` path's `title_active` probe
on `0x08DB61D0` is invalid for detecting the post-movie title state. The
post-movie black screen is not caused by this pointer being unset; the title
scene init already ran at boot. The next step is to check why the title
scene's render state stays black after the movie, and/or whether the title
task (`0x08821658`) is re-invoked after the movie (it is not, in the samples).

Console test note: `tow1.cfg` on the SD currently includes
`PSPRECOMP_TOW1_PRESS_START=1` from the auto-press experiment. Restore the
original 3-line cfg when the game is exited (sys-ftpd only runs outside the
game); the FTP upload of the restored cfg failed with the game running.

