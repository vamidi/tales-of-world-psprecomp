# ToW2 — Nintendo Switch port plan

Goal: run `Tales of the World: Radiant Mythology 2` (ULJS00175, English-patched)
natively on Nintendo Switch from the same PSPRecomp framework that already runs
it on Windows, reusing the working tow-1 Switch layer.

Target facts:

| Item | Value |
|---|---|
| Product code | `ULJS00175` (English-patched ISO) |
| Load base | `0x08804000` |
| Module / gp | `TOW2_ALFASYSTEM` / `0x08CB5FA0` |
| Entry | `0x08804124` |
| AOT corpus | 568 units, 38,213 seeds |
| Imports | 416 across SDK + per-character/enemy modules |
| Secondary corpus | `generated_libfile/` (real `libfile.prx`, base `0x08000000`) |
| UMD backing | `game/tow2.iso` (1.07 GB, required) |

## What is shared with tow-1

`src/` + `include/psprecomp/` are plain C++20. The generated AOT corpus is plain
C++. The portable parts of the tow-2 host — `tow2_hle.cpp`, `tow2_ge.cpp`,
`tow2_ezbind.cpp`, `tow2_mpeg.cpp`, `tow2_atrac.cpp`, `host/ge/*` — compile for
`aarch64-none-elf`. Only the presenter, the glyph rasterizer and the process
entry are platform specific.

## Layout

```
profiles/tow-2/host/
  tow2_bootstrap.{hpp,cpp}      shared ELF load + HLE + runtime loop
  tow2_window.cpp               platform-neutral present/dump/vsync/input
  tow2_presenter.hpp            presenter boundary
  tow2_window_win32.cpp         Win32 window + keyboard -> pad
  tow2_hostfont.hpp             glyph rasterizer boundary
  tow2_hostfont_win32.cpp       GDI GetGlyphOutlineW
  main.cpp                      thin Windows entry
  nx/
    nx_main.cpp                 Switch entry (UINT64_MAX dispatch cap)
    nx_platform.{hpp,cpp}       sdmc:/switch/tow2, logs, appletLockExit
    tow2_window_nx.cpp          libnx linear framebuffer, 2x blit, PadState
    tow2_hostfont_nx.cpp        FreeType + `pl` shared system font
```

The CMake `NINTENDO_SWITCH` branch builds `Tow2NX.nro` from the common host
sources + `Tow2Corpus` + `Tow2ModuleCorpus`, links
`psprecomp_core avformat avcodec avutil swscale swresample freetype png16 z bz2`
in one link group, compiles generated units at `-O1`, and produces the NACP/NRO
with `nacptool`/`elf2nro` from `${DEVKITPRO}/tools/bin`.

## FFmpeg 4.4 compatibility

devkitPro portlibs ship FFmpeg 58.91 (4.4), while the PC build uses 8.x.
`tow2_mpeg.cpp` prefixes non-Windows paths with `file:` (FFmpeg would otherwise
parse `sdmc:` as a protocol) and takes a non-const `AVCodec*` when
`LIBAVCODEC_VERSION_MAJOR < 59`. `tow2_atrac.cpp` guards `AVChannelLayout`,
`ch_layout` and `swr_alloc_set_opts2` behind the same version check and uses
`channels`/`channel_layout` + `swr_alloc_set_opts` on 4.4.

`libavcodec.a` in the portlibs contains `ff_h264_decoder` and
`ff_atrac3p_decoder` (verified with `nm` on `h264dec.o`/`atrac3plusdec.o`).

## GE rasterizer

`host/ge/ge_renderer.cpp` defaults its row-parallel pool to **4 participants**
on `__SWITCH__` (the guest thread + three workers, matching the console's four
cores) and **8 on desktop**; `PSPRECOMP_RASTER_THREADS` overrides either. It
logs `[tow2-ge] raster participants=N` once. `tow2_ge.cpp` exposes
`PSPRECOMP_TOW2_GE_TIME_DIAG=1`, which prints `[tow2-ge-time] lists/avg_ms` every
30 lists.

## SD layout

```
sdmc:/switch/tow2/
  Tow2NX.nro
  tow2.cfg                 (optional KEY=VALUE diagnostics)
  game/eboot.dec
  game/root/PSP_GAME/...
  game/tow2.iso            (raw UMD image; required for archives)
  logs/tow2.log
  logs/tow2.err.log
```

Build and install:

```powershell
cmd /c profiles\tow-2\scripts\build-nx.bat
powershell -File profiles\tow-2\scripts\install-nx.ps1 -SdRoot E:\ -Game
```

`install-nx.ps1 -Junction` links `game/` instead of copying the 1.4 GB payload.

## Runtime knobs (`sdmc:/switch/tow2/tow2.cfg`)

```ini
PSPRECOMP_TOW2_FRAME_DIAG=1
PSPRECOMP_TOW2_FRAME_DUMP=sdmc:/switch/tow2/frame.ppm
PSPRECOMP_TOW2_FRAME_DUMP_EVERY=1000
PSPRECOMP_TOW2_GE_TIME_DIAG=1
PSPRECOMP_TOW2_VSYNC=0
PSPRECOMP_RASTER_THREADS=4
```

`PSPRECOMP_TOW2_NO_WINDOW=1` disables the presenter and the vsync pacing (PC
headless runs). `PSPRECOMP_TOW2_PAD_SCRIPT` / `PSPRECOMP_TOW2_PAD_ANALOG` inject
deterministic input on either platform.

## Build / run status (measured 2026-11-26)

Built with devkitA64 16.1 + libnx against the checked-in 568-unit corpus:

| Item | Result |
|---|---|
| `Tow2NX.nro` | **built**, 98,869,304 bytes (~94.3 MiB) |
| `Tow2NX` ELF | 104,840,992 bytes (AArch64 PIE) |
| NACP title id | `0100A2B0C0FF2002` (unique, so Eden does not share per-program config/save data with the tow-1 NRO) |
| Generated corpus | 568 units at `-O1` |
| Module corpus | 2 units (`generated_libfile`) linked into the NRO |
| PC `Tow2Native` | rebuilt after the split; boots with the same 222,494 registered functions |

### Eden run (eden-cli 0.2.1, 1920×1080 docked)

Evidence kept in `progress/nx-evidence/` (`tow2.log`, `tow2.err.log`,
`frame-{0,1000,2000,3000}.ppm/.png`).

```
Tow2Native PSP bootstrap
Executable: sdmc:/switch/tow2/game/eboot.dec
Entry:      0x08804124
Module:     TOW2_ALFASYSTEM
gp:         0x08CB5FA0
Relocs:     213047 (invalid 0, unsupported 0)
Functions:  222494
Dispatch cap: 18446744073709551615
```

- **ELF loads / HLE registers / threads start.** `libfile.prx` loads from the
  real module at `0x08000000`, `gp=0x08027C60`, before the guest starts.
- **Opening movie decodes.** `[tow2-mpeg] avc-decode ... frame=1352` with
  `[tow2-mpeg] dma dst=0x04088000`; `frame-1000.png` is a normal movie frame
  (not black). This is the FFmpeg 4.4 `file:` path working.
- **Title screen renders.** Frames 3000/3500 show *Tales of the World: Radiant
  Mythology 2* / PRESS START over the world-tree art, with the copyright line.
- **No `Missing AOT`, `Missing HLE`, unsupported instruction, guest fault or GE
  command-limit warning** in the 331 KB run log.
- Present pace at the title: present 3631 after 240 s, `guest_fps≈5.9`.

### Performance comparison

`PSPRECOMP_TOW2_GE_TIME_DIAG=1` (average software-GE time per display list) and
the presenter `guest_fps` log:

| Build | Participants | Scene | GE list | Guest FPS |
|---|---|---:|---:|---:|
| Switch under Eden | 4 (default) | title | ~160 ms | ~5.9 |
| Switch under Eden | 8 (override) | title | ~300 ms | drops to 1.3 at the transition |
| Windows desktop | 8 (default) | title | ~18 ms | (unpaced) |

So four participants remains the right Switch default; more oversubscribes the
four emulated cores. The remaining cost is the software GE pixel loop under
Eden's AArch64→x86 JIT; real hardware should be faster, and the next win is
NEON fragment kernels or a deko3d backend, not more host threads.

### Notes / remaining work

- First interactive milestone (Start → menu → character creation) has not been
  driven on Switch yet; the desktop pad script knobs
  (`PSPRECOMP_TOW2_PAD_SCRIPT` / `PSPRECOMP_TOW2_PAD_ANALOG`) work identically on
  the NRO through `tow2.cfg`.
- Audio (`sceSasCore`/`sceAtrac3plus`) and savedata remain the existing silent /
  headless stubs; they are host-wide, not Switch-specific.
- Logs are unbuffered (`_IONBF`) so a hard kill still leaves the complete SD log.

### Eden launch pitfall

Quote the NRO path. `Start-Process -ArgumentList @('-g', $path)` joins arguments
with spaces and does not quote them, so a user directory such as
`C:\Users\Valencio Hoffman\...` is split and Eden reports
`Failed to obtain loader for Hoffman\AppData\...`. Use:

```powershell
$arg = '-g "' + $nro + '"'
Start-Process "C:\Program Files\Eden\eden-cli.exe" -ArgumentList $arg
```


## Bring-up checklist

1. ✅ Build `Tow2NX.nro` with devkitA64.
2. ✅ Stage `sdmc:/switch/tow2` and launch the NRO in Eden.
3. ✅ Confirm in `logs/tow2.err.log`: bootstrap banner, function count, module/gp,
   and that `libfile.prx` registered.
4. ✅ Confirm no `Missing AOT` / `Missing HLE` stop before the title/movie.
5. ✅ Capture a guest frame and confirm real pixels, not black.
6. ✅ Confirm the opening movie decodes (FFmpeg `file:` path).
