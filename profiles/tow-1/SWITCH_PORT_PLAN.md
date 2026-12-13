# ToW1 — Nintendo Switch port plan

Goal: run `Tales of the World: Radiant Mythology` (ULES00837) natively on
Nintendo Switch from the same PSPRecomp framework that already runs it on
Windows, using `D:\Personal\C++\gow-collection-nx` (`platform/nx`) as the
reference Switch layer.

## What the reference gives us

| gow-collection-nx | tow-1 equivalent |
|---|---|
| `platform/nx/nx_platform.cpp` | process init, SD paths, applet loop, exit |
| `platform/nx/gxm_window_nx.cpp` | thin `NWindow` wrapper; renderer owns the swapchain |
| `platform/nx/host_input_nx.cpp` | `PadState` → guest pad bits |
| `platform/nx/host_audio_nx.cpp` | `host/nx/tow1_audio_nx.cpp`: audout 48 kHz + 44.1→48 linear resample |
| `platform/nx/shim/windows.h` | not needed: tow-1 host is already `#if _WIN32` guarded |
| launcher / mod menu / shaders | out of scope for bring-up |

The reference has **no git submodules** (`.gitmodules` is absent); it expects a
separate `vitaRT` clone. Nothing else had to be fetched.

## Runtime boundary (already portable)

- `src/` + `include/psprecomp/` are plain C++20, no OS or x86 code.
- Generated AOT corpus (655 units, 122.8 MB) is plain C++.
- `tow1_hle.cpp`, `tow1_ge.cpp`, `tow1_mpeg.cpp`, `tow1_atrac.cpp` are portable
  except the GDI font block and the `#if _WIN32` presenter.
- devkitPro portlibs already ship **FFmpeg 4.4**, **FreeType**, SDL2 and glm;
  `std::filesystem`, `std::thread`, `std::mutex` all compile for
  `aarch64-none-elf`.

## Work items

1. **Presenter split** — `tow1_window.cpp` keeps the platform-neutral frame
   conversion/dump/input-schedule logic; Win32 window lives in
   `tow1_window_win32.cpp` behind `presenter::platform_*` hooks; new
   `nx/tow1_window_nx.cpp` implements those hooks with a libnx framebuffer.
2. **Font** — move the GDI glyph rasterizer to `tow1_hostfont_win32.cpp`; new
   `nx/tow1_hostfont_nx.cpp` uses FreeType with the system shared font.
3. **Bootstrap** — extract `main()` body into `tow1_bootstrap.cpp` so the PC
   and Switch entries share it; `nx/nx_main.cpp` supplies SD paths.
4. **Platform** — `nx/nx_platform.cpp`: heap, `appletLockExit`, focus handling,
   `sdmc:/switch/tow1` root, HOME/`+` exit.
5. **GE rasterizer** — the SSE kernels are `PSPRECOMP_GE_X86_SIMD` guarded at
   the helpers but not in the triangle/lerp loops; add AArch64 scalar fallbacks
   (NEON later if profiling asks for it).
6. **Build** — CMake `NINTENDO_SWITCH` branch producing `Tow1NX.nro`
   (`nx_create_nro`), linking `psprecomp_core` + FFmpeg + FreeType + `libnx`.
   `profiles/tow-1/scripts/build-nx.bat` drives it.
7. **Bring-up** — title screen first (skip the opening movie through the
   existing `PSPRECOMP_TOW1_SKIP_MOVIE` equivalent), then character creation,
   field, battle.

## Non-goals for the first milestone

- Reverb send processing and exact per-title ADSR curve calibration (the
  documented PSP ADSR curves are implemented; see the audio section).
- Switch save/load bridging (`sceUtilitySavedata` stays the headless stub).
- deko3d hardware scaling of the software GE output: the presenter now creates
  a 480×272 VI layer and Horizon scales it to the full display, so no CPU blit
  is needed.  A deko3d path is only needed if the VI scaler proves insufficient.

## Layout on SD

```
sdmc:/switch/tow1/
  Tow1NX.nro
  game/eboot.dec
  game/root/PSP_GAME/...
```

Build and install:

```powershell
cmd /c profiles\tow-1\scripts\build-nx.bat
powershell -File profiles\tow-1\scripts\install-nx.ps1 -SdRoot E:\ -Game
```

`install-nx.ps1` only copies the `.nro` unless `-Game` is given (the extracted
game tree is 341 MB plus the 439 MB `tow1.iso`).  The ISO is required: the
profile backs the PSP `umd1:` device with `game/tow1.iso` and the game reads its
archives through it with sector-addressed I/O.

Runtime logs go to `sdmc:/switch/tow1/logs/tow1.log` and `tow1.err.log` because
libnx homebrew has no console.

## Build status (2026-11-26)

| Item | Result |
|---|---|
| `Tow1NX.nro` | **built**, 112.75 MB (ELF 118.4 MB, AArch64 PIE) |
| Generated corpus | 655 units compiled with `-O1` |
| PC `Tow1Native.exe` | rebuilt after the presenter/bootstrap split, boots |
| FFmpeg | devkitPro portlibs 4.4; H.264 **and** ATRAC3+ decoders present |
| Font | FreeType + `pl` shared system font (no font file needed) |
| Input | Switch A/B/X/Y → PSP Circle/Cross/Triangle/Square, +/− → Start/Select, L/R, D-pad + left stick |
| Audio | waveOut (PC) / audout 48 kHz (Switch), WAV verification dump |

Not yet verified on hardware (no Switch/emulator on the build machine).  The
first thing to check after launching is `sdmc:/switch/tow1/logs/tow1.log`: the
bootstrap banner, the function count (280,866) and the first presented frame.

## Switch runtime knobs

All existing diagnostics are environment variables.  Since homebrew launches
have no environment, `tow1.cfg` next to the NRO is parsed at startup and every
`KEY=VALUE` line is published with `setenv`, e.g.:

```ini
# sdmc:/switch/tow1/tow1.cfg
PSPRECOMP_TOW1_FRAME_DIAG=1
PSPRECOMP_TOW1_SKIP_MOVIE=1
PSPRECOMP_TOW1_VSYNC=0
PSPRECOMP_TOW1_ISO=sdmc:/switch/tow1/game/tow1.iso
```

## Performance findings (Eden emulator, 2026-11-26)
Measured with `PSPRECOMP_TOW1_GE_TIME_DIAG=1` (average time per GE display
list) and the presenter's `guest_fps` log:

| Configuration | Scene | GE list | Guest FPS |
|---|---|---:|---:|
| 1 participant | logo | 167 ms | ~5 |
| 2 participants | logo | 47 ms | ~7 |
| 4 participants | logo | 25 ms | ~29 |
| 16 participants (pre-fix default in Eden) | logo | 100 ms | 9 |
| 4 participants | opening movie | ~26 ms | 29–30 (paced) |
| desktop, 16 participants (pre-fix) | logo | 39.5 ms | 19.7 |
| desktop, 8 participants (new default) | logo | 2.7 ms | 95.7 |

Two bugs were responsible for most of the slowness:

1. **The rasterizer defaulted to the wrong thread count.** The row-parallel
   pool (`ge_renderer.cpp`) sizes itself from
   `std::thread::hardware_concurrency()`, which newlib can report as 1 on the
   console and which emulators report as the *host* count (16 here, against the
   four cores Eden emulates — worse than four).  The Switch build now defaults
   to **4 participants** (the guest thread + three workers, matching the
   console's four cores); `PSPRECOMP_RASTER_THREADS` still overrides it.
2. **The opening movie never opened.** FFmpeg parsed `sdmc:/...` as a URL
   protocol, and `ensure_mpeg_player()` retried the whole open on every
   `sceMpegAvcDecode`.  Non-Windows paths now go through `file:`; the movie
   decodes normally (1,288 video frames observed) and the ATRAC3+ stream opens.

The GE pixel loop is still ~90% of the frame on this title.  Eden additionally
JIT-translates the AArch64 runtime to x86, so hardware should be faster than
these numbers.

The same measurement exposed a desktop regression in the same pool: the default
"use every logical CPU" collapsed on a 16-thread machine to **39.5 ms/list
(22 fps)**, because idle workers spin on PAUSE and starve the caller.  Eight
participants give **2.7 ms/list (95 fps)** and twelve give 1.9 ms (96 fps).
The default is now **8 on desktop, 4 on Switch**; `PSPRECOMP_RASTER_THREADS`
overrides either.

### AArch64 NEON raster kernels (2026-11-28)

The Switch build was still running the *scalar* GE pixel loop because only the
x86 path defined `PSPRECOMP_GE_X86_SIMD`; the SSE edge/barycentric/divide/lerp
kernels were never compiled for AArch64.  Measured with
`PSPRECOMP_TOW1_GE_TIME_DIAG=1` on the same full-screen Bandai Namco logo list:

| Build | Threads | GE list | Guest FPS |
|---|---:|---:|---:|
| PC x86, SSE | 8 | 2.0 ms | — |
| PC x86, SSE | 4 | 3.6 ms | — |
| Switch, scalar | 4 | 26–28 ms | ~27 |
| Switch, scalar | 2 | 50 ms | ~17 |
| Switch, NEON | 4 | 16 ms | ~38–40 |

The scaling from 2→4 participants (1.8×) and the unchanged cost with
`PSPRECOMP_TOW1_NO_WINDOW=1` (26.8 vs 27.9 ms) show the GE pixel loop is the
bottleneck, not the presenter or audio.  `PSPRECOMP_GE_SKIP_TEXTURE=1` drops the
NEON build from 16 ms to 11 ms, so texture sampling is about a third of the
remaining cost.

`ge_renderer.cpp` now selects NEON on AArch64 and mirrors the SSE kernels:
vector edge test/barycentric divide, vector `divide2/3/4`, vector `lerp_color`
and a `yield` spin hint.  The startup logo frame is visually identical
(`logo_neon.png`).  Still AArch64-scalar after this: nearest/linear texture
sampling, depth/blend and framebuffer writes.  Next wins are a decoded-texture
cache in the software sampler (removes per-pixel swizzle/CLUT unpack) and then
the deko3d GPU backend.

### Switch hardware results (2026-11-28)

Measured on the console in Application (title-takeover) mode, handheld 1280x720:

| Scene | Before | After |
|---|---:|---:|
| Logo GE list | 80 ms | **27 ms** |
| Logo present rate | 10.7 fps | **29 fps** |
| Opening movie | 20.5 fps | **26.6 fps** (30 fps gate) |
| Movie decode / scale | — | **5.5 ms / 0.44 ms** |

Fixes:

- `std::thread::hardware_concurrency()` returns 0 on devkitA64 and the process
  `InfoType_CoreMask` query returned garbage. `svcGetThreadCoreMask` showed the
  main thread pinned to core 0 (`mask=0x1`); the GE workers are now explicitly
  pinned to cores 1/2 with `svcSetThreadCoreMask`, which cut the logo list from
  80 ms to 27 ms. The old hard-coded 4 workers were contending on one core and
  were slower than serial.
- Widening the *main* thread's mask to `0x7` let the guest's own threads run
  concurrently and race the presenter (alternating black frames). The main
  thread is deliberately left on core 0; only host-side GE workers use the
  other cores.
- Direct raw-pointer paths for `sceDmacMemcpy`, `write_mpeg_frame` and the 8888
  presenter conversion removed roughly 25 ms/frame from the movie.
- `sceMpegAvcDecode`'s 30 fps gate used to write `init=1` when it deferred a
  frame, so the guest presented a stale/black buffer as soon as its loop ran
  faster than 30 fps. It now writes 0; the movie presents at the gate rate and
  the movie-start flicker is gone.  At end of stream it now returns
  `0x80618001` (`-0x7F9E7FFF`), which is what `FUN_08b1ad88` checks to leave the
  movie loop; `sceMpegGetAvcDecode` returns the same code, otherwise the guest
  retries `get-avc` forever on a black screen.  The Atrac side now reports EOF
  too (`sceMpegGetAtracAu` / `sceMpegAtracDecode` → `0x80618001`) when its PCM is
  exhausted, and the host movie skip stops the audio stream as well; previously
  the sound thread kept submitting the remaining ~100 s of movie audio and the
  title handoff waited forever.
- FFmpeg decode defaults back to one thread (5.5 ms/frame); frame threading
  remains opt-in via `PSPRECOMP_TOW1_MPEG_THREADS`.
- The presenter creates a **480×272** VI layer instead of 1280×720 and writes
  the guest frame 1:1.  Horizon scales the layer to the full display, so the
  screen is filled (720p handheld / 1080p docked) and the old CPU 2× blit and
  letterbox bars are gone.

The gate now uses an absolute `next_video += 33366` schedule (skipping missed
slots after a hitch), so the movie holds a true 30 fps and stays aligned with
real-time audio.  Remaining known stall: the ~0.26 s FFmpeg open at movie start;
it can be pre-warmed if it is still objectionable.

### Title handoff fix (2026-11-28)

The movie -> title black screen was a regression from setting `init=0` on every
deferred `sceMpegAvcDecode`.  The guest movie loop needs the "frame ready" flag
to keep its module-queue state machine moving; suppressing it entirely fixed the
movie-start flicker but stranded the title task (the PC build then spun at
`0x08B180FC` and hit the dispatch cap).

The handler now writes `init=1` once at least one frame has been decoded, so
the initial black buffer is never presented but the loop keeps advancing.  The
pre-regression EOF behavior is restored (`sceMpegAvcDecode` returns 0 at EOF
and `sceMpegGetAvcDecode` keeps succeeding); the Atrac EOF error returns were
reverted.  The absolute 30 fps pacing is preserved.

Verified on the PC build: it reaches the Notice/title screen at frame 5000 again
with `PSPRECOMP_TOW1_SKIP_MOVIE=1`.  The NX build in Eden does too, and an
injected Cross advances past the Notice at frame 6000.

On the console, however, the guest presents at ~47 fps but `ge-time` stops at
`lists=510` (the logo) and a present-6000 framebuffer dump is black: the title
task never submits GE lists.  Capping the audio pacing at 5 ms and disabling
audio did not change it (full disable stops the guest at `cSoundManager`).
The file probe shows `title/title.arc` and both PPTs open correctly on the
console, so the assets are present and loaded.

Follow-ups:
- `PSPRECOMP_TOW1_WALL_CLOCK=1` with `PSPRECOMP_TOW1_TIMESLICE=20000` crashed
  at `0x08821694` (null module queue), the known preemption race.
- Without timeslice, the wall-clock present yield still left GE at 510.
- The remaining waits are the movie `soundThread` (delayed at `0x08B1B7A0`)
  and `cSoundAtrac3` on `ATRAC3_MESSAGE` (messages=0, waiters=1).  The
  real-audout movie-audio cleanup is the current suspect.

Next: softly stop the movie audio at video EOF (without the `0x80618001`
Atrac error that crashed the sound thread) so `soundThread` completes, then
re-check whether the title task submits GE lists.
Further wins, in order of effort:

- NEON versions of the fragment kernels (`lerp_color`, edge test, blending).
- Specialized pixel loops per draw state instead of per-pixel branches.
- A deko3d backend behind `ge_gpu_backend.hpp` (the VCS profile already has a
  GPU backend); this removes the software pixel cost entirely.

## Audio (2026-11-27)

Status: **real on PC and Switch** — opening movie, title/menu BGM, and the
SAS voice engine.  The stage-2 Atrac3+ decoder is implemented and verified
offline against the game's 4:15 `credit.at3`; the field route was not re-run
for this audio pass.

### Architecture

| File | Role |
|---|---|
| `host/tow1_audio.hpp` | generic `start` / `submit` / `stop`; no game addresses |
| `host/tow1_audio_mix.cpp` | 32 mixer ports, 2 s rings, channel summing, WAV dump, overrun/underrun counters |
| `host/tow1_audio_win32.cpp` | waveOut, 4 × 1024-frame buffers, `CALLBACK_EVENT` |
| `host/nx/tow1_audio_nx.cpp` | audout 48 kHz stereo, 4 × 960-frame buffers, linear 44.1→48 kHz resample, dump-only fallback |
| `host/tow1_atrac_stream.cpp` | in-memory RIFF/AT3+ decode with FFmpeg `AVIOContext`; no temp files |
| `host/tow1_hle.cpp` | real `sceAudio`, `sceSasCore` VAG synthesizer, `sceAtrac3plus` |

The guest thread only enqueues: `sceAudioOutput*` and `__sceSasCore` copy into
mixer ports and then keep the existing per-grain scheduler delay, so file/title
threads still run.  `sceAudio` channels and the SAS grain are separate ports
and are summed; they never overwrite each other.  When the guest renders with
`__sceSasCore` and then submits the same buffer through `sceAudio`, the HLE
detects the buffer address and stops its own duplicate SAS submission.

`PSPRECOMP_TOW1_AUDIO_DUMP=path.wav` writes the mixed 44100 Hz stereo output
(the pre-resample mix on Switch, so both platforms produce the same file
format).  `PSPRECOMP_TOW1_AUDIO_DIAG=1` logs the backend, first submissions,
port identity, ring overruns and starvation.  `PSPRECOMP_TOW1_SAS_DIAG=1`
logs `SetVoice`/pitch/volume/ADSR/key-on/key-off and the first mixed grains;
`PSPRECOMP_TOW1_SAS_DUMP=prefix` writes the first four raw VAG images.

Provenance: the PS-ADPCM block layout, the VAG `0x06/0x03/0x07` markers and
the SAS ADSR rate equations are implemented from the documented PSP hardware
contract and were checked against the game's own captured VAG banks.  No
emulator or GPL audio source was copied into this profile.

Two mixer policies keep long streams gapless.  When a port is full, the newest
frames are rejected (never the frames already queued), so playback is not cut
in the middle.  The HLE also keeps a target queue per port: below it the sound
thread runs ahead (prebuffer), and above it the guest's virtual delay is
stretched so the device catches up.  `sceAudio` channels target 200 ms and the
SAS grain port targets 80 ms; the extra delay is capped at 250 ms.  Before this
change a paced movie run produced thousands of oldest-frame drops (audible
chops); after it, both PC and Eden runs show zero overflows and no interior
silence.

### What plays

- **Opening movie** — `tow1_atrac.cpp` still decodes the PMF ATRAC3+ stream;
  the guest now submits it on `sceAudio` channel 3 (2048 stereo frames per
  call) and it reaches the host device.
- **Title/menu BGM** — this game drives its music through `sceSasCore`, not
  Atrac.  The captured sound bank uses 32 VAG voices, grain 512, output mode 0
  (stereo), 44100 Hz.  VAG block flags are honoured: `0x06` loop start,
  `0x03` loop end, `0x07` end of sample; `0x01`/`0x02` are not loop points.
- **SFX/voice** — the same VAG synth supplies menu and field sounds; it now
  implements pitch resampling, L/R volume, key-on/off, one-shot end flags,
  loop points, the PSP simple-ADSR encoding and the documented linear/bent/
  exponential envelope curves.
- **Atrac3+ streams** — `sceAtracSetDataAndGetID` / `DecodeData` /
  `GetSoundSample` / `SetLoopNum` / `ReleaseAtracID` are real.  FFmpeg demuxes
  the guest RIFF image through a custom AVIO context over a host copy, so no
  guest pointer needs to stay alive and no temporary file is created.

### Measured evidence

| Scene | Platform | Measurement |
|---|---|---|
| Opening movie | PC, waveOut | 119.5 s dump, audible 9.4–111.2 s with no interior silence; 0 overflows, 0 starved pulls |
| Opening movie | Switch via Eden | final NRO: 106.1 s dump, audible 20.6–106.0 s with **no interior silence**; 0 overflows, 1 boot starvation |
| Title/menu BGM | PC, waveOut | 64 `SetVoice`, 32 keyed voices, grain 512; after the movie, RMS ≈1.8–2.0 k, zero-crossings ≈4.6–5.0 k/s, harmonic melody in the spectrogram |
| Atrac3+ | PC offline | `credit.at3`: 11,284,480 samples (4:15.8), RMS 6237.6, peak 32098, no loop markers (`-1/-1`) |
| Mixer health | PC, paced | 119.5 s movie run: **0** ring overflows, **0** starved pulls |
| Mixer health | Eden, paced | 106 s movie run: **0** ring overflows, 1 boot starved pull |

Ring drops are expected only in unpaced/headless fast-forward runs (the guest
advances several seconds of audio per wall second); the paced windowed and
Eden runs do not drop.

### Verification commands

PC movie:

```bat
cmd /c profiles\tow-1\scripts\build.bat
set PSPRECOMP_TOW1_AUDIO_DUMP=audio_pc.wav
out\tow-1\bin\Tow1Native.exe profiles\tow-1\game\eboot.dec profiles\tow-1\game\root 30000000
```

PC title BGM (paced window; skips the movie with a pad press):

```bat
set PSPRECOMP_TOW1_AUDIO_DUMP=audio_title.wav
set PSPRECOMP_TOW1_SKIP_MOVIE=1
set PSPRECOMP_TOW1_PRESS_START=1
set PSPRECOMP_TOW1_PRESS_START_ONLY=1
set PSPRECOMP_TOW1_SAS_DIAG=1
out\tow-1\bin\Tow1Native.exe profiles\tow-1\game\eboot.dec profiles\tow-1\game\root 350000000
```

Inspect a dump with FFmpeg (RMS is non-zero, and a spectrogram should show
harmonics rather than a single drone):

```bat
ffmpeg -i audio_pc.wav -lavfi "showspectrumpic=s=1024x512" audio.png
```

Switch/Eden:

```bat
cmd /c profiles\tow-1\scripts\build-nx.bat
copy out\tow-1-nx\Tow1NX.nro %APPDATA%\Eden\sdmc\switch\tow1\
rem tow1.cfg:
rem PSPRECOMP_TOW1_AUDIO_DUMP=sdmc:/switch/tow1/audio.wav
rem PSPRECOMP_TOW1_AUDIO_DIAG=1
"C:\Program Files\Eden\eden-cli.exe" %APPDATA%\Eden\sdmc\switch\tow1\Tow1NX.nro
```

Let the movie play, close Eden, then copy `audio.wav` out of the Eden SD tree
and check it with `ffprobe`/`ffmpeg`.  `sdmc:/switch/tow1/logs/tow1.err.log`
contains the `audout rate=48000 ... source=44100` banner and the submission
counts.

**How to test audio:** On PC, rebuild, run `Tow1Native.exe` with the window on
(audio is real-time paced), and either listen or set
`PSPRECOMP_TOW1_AUDIO_DUMP=audio_pc.wav` and verify with `ffprobe` plus a
spectrogram; set `PSPRECOMP_TOW1_AUDIO_DIAG=1` for submission/overrun logs.
On Switch, build the NRO, copy it to `sdmc:/switch/tow1/`, set
`PSPRECOMP_TOW1_AUDIO_DUMP=sdmc:/switch/tow1/audio.wav` and
`PSPRECOMP_TOW1_AUDIO_DIAG=1` in `tow1.cfg`, launch it in Eden (or on
hardware), let the opening movie play, then inspect `audio.wav` and
`logs/tow1.err.log`.  The dump is 44100 Hz stereo on both platforms.

### Remaining audio gaps

- Reverb type/parameters/send volumes are accepted and stored but not applied.
- Noise (`__sceSasSetNoise`) is a simple LFSR approximation, not the exact PSP
  noise clock.
- Atrac looping restarts the whole stream; `smpl` loop points are reported by
  `sceAtracGetSoundSample` but not trimmed during playback.
- `sceAudioGetChannelRestLength` reports 0.
- Field BGM/voice and battle SFX use the same verified paths, but the long
  gameplay route was not re-run in this audio pass; the title BGM and the
  offline AT3+ decode are the captured evidence.

## Next steps

1. Boot on hardware, confirm the title screen and NEW GAME menu in the log
   (`frame` diagnostics) and on screen.
2. Character creation → field.  Watch `tow1.err.log` for a missing-AOT or
   missing-HLE stop.
3. Measure frame time with the software GE rasterizer; if heavy scenes drop
   below ~25 fps, port the hot SSE kernels in `ge_renderer.cpp` to NEON or move
   presentation/blitting to deko3d.
4. Real savedata and field-by-field audio acceptance come after gameplay
   stability.  Audio itself is implemented (see below).
