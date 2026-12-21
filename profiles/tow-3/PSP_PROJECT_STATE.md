# PSP Project State — tow-3

> Auto-maintained. Read at session start, update after every major action.
> This is the canonical state for `profiles/tow-3`.

## Repository

- PSPRecomp path: `D:\Personal\C++\tales-of-world-psprecomp`
- Git branch / commit: `master` / `bbc01a0` (with local tow-1/tow-2 work from other sessions; not touched)
- OS / compiler / generator: Windows / MSVC 19.51.36260 (14.51) / Ninja
- Build directories: `out/framework`, `out/tow-3`

## Target

- Title / region: Tales of the World: Radiant Mythology 3 (Japan)
- Product code: `NPJH50353`
- Profile: `tow-3`
- Executable: `profiles/tow-3/game/NPJH50353_EBOOT.BIN`
- ELF type / load base: `ET_EXEC` / `0x08804000`
- SHA-256: `59ada394a8e25894a1d44c1a62236c715e9f5ee4bea02513fc4f9e58ea94fb2a`
- Entry: `0x08804128`
- Module / gp: `EXP_ALFASYSTEM` / `0x08DA2070`
- Import stubs: `0x08B204EC`–`0x08B21538`
- Current phase: 7 — boot, HLE, opening movie, title screen, title menu,
  two-page notice, full character creation (menu/submenu/confirm), NOWLOADING
  and the post-creation cinematic sequence verified; field/gameplay features,
  OSK name entry and reinsertion tooling next. Japanese text extraction
  tooling is in place.

## Analysis and corpus

- Report: `profiles/tow-3/analysis/tow3_report.json`
- Relocations: 0 total; unsupported 0; invalid 0
- Imports: 391 across SDK and per-character/enemy data modules
- Analyzer function seeds: 18,505
- Extra pointer-table seeds: `profiles/tow-3/extra_functions.txt`
  (10,500 code pointers recovered from the single-RWE data segment)
- Corpus: `generated/`, 694→704 units, 28,992 function seeds, 931,192 emitted
  code PCs, 265,171 registered blocks, 391 import wrappers (~105 MB)
- Generated corpus is git-ignored; regenerate with `scripts/generate.bat`
  (which sets `PSPRECOMP_EXTRA_FUNCTIONS_FILE`).

### Text extraction

- `profiles/tow-3/tools/extract_text.py` walks `namco.bdi` (10,063 EZBIND
  archives, 4,932 roots, 101,362 entries; nested raw/gzip `.arc`/`.bin`
  archives are walked recursively) and writes translation templates below
  `out/tow3_text/`:
  - `text_records.jsonl` — per-string record with archive/path/extension,
    method, encoding, byte offset and byte length (for later reinsertion).
  - `translation_template.csv` — UTF-8-SIG template with empty `english` column.
  - `summary.json` — coverage by extension.
- Current extraction (2–20 s): **37,313 strings / 769,061 characters**:
  `.scr` 22,838 strings in 1,831 files (EUC-JP, NUL-terminated blocks, CRLF
  normalized to LF in output), `.txz` 766 strings in 9 files (Shift-JIS,
  `(id, offset)` table, literal `\n`), `CharGuideText*.bin` 282 strings in 3
  files (EUC-JP offset table), `.zqe` 6 strings in 1 file, and `.eboot` 13,421
  strings / 147,458 chars from the EBOOT `.rodata` string tables.
- `NPJH50353_EBOOT.BIN` `.rodata` (file offsets `0x3267C0..0x53E800`, VA
  `0x08B297C0 + (file_offset - 0x3267C0)`) holds NUL-terminated EUC-JP UI
  labels, character-creation strings (`名前：`, `性別：`, `職業：`, `髪型`,
  `顔`, `勝利ポーズ`, `ボイスタイプ`, `ランダムで選ぶ`, `決定`,
  `キャラクターの名前を設定します` at file `0x4F3004..0x4F3084`), item/skill
  descriptions, battle/tutorial messages, and debug scene names
  (`ニューゲーム`, `キャラメイク`, `タイトル` at file `0x326A14..`). The
  extractor records absolute file offsets/lengths (archive=`EBOOT`,
  extension=`.eboot`, method=`euc_strings`); round-trip verified. Single-kanji
  chunks are kept only beside a real string within 0x60 bytes.
- Format details:
  - `.scr`: starts with `FaceChat`; binary bytecode with NUL-terminated
    EUC-JP text blocks; text bytes sit at arbitrary offsets (offset/length in
    records). 567 of 2,398 `.scr` files contain no Japanese text.
  - `.txz`: `u32 count`, then `count × {u32 id, u32 offset}`; strings run from
    offset[i] to offset[i+1] (last to EOF), cp932, literal `\n` line break;
    tags such as `[指定色１]`/`[指定色戻し]` are inline.
  - `CharGuideText*.bin`: `u32 count`, `count × u32 offset` relative to
    `4 + 4*count`; NUL-terminated EUC-JP strings.
- `.ppt` resources (43,612 files) are image/font assets and are not scanned;
  title-menu and other baked-in image text will need separate handling.
- CLI: `python profiles/tow-3/tools/extract_text.py --out out/tow3_text`
  (add `--keyword キャラメイク --keyword-hits 5 --no-default-keywords` to
  search, or read `text_records.jsonl` directly).

### Why extra_functions.txt exists

`NPJH50353_EBOOT.BIN` is a single `PT_LOAD` `ET_EXEC` segment with `flags=7`
(RWX). The generic analyzer's `collect_relocated_data_code_pointers` only scans
non-executable segments and ET_EXEC has no relocations, so function-pointer
tables embedded in the data area are never seeded; indirect-called functions
then stop at `invalid internal function entry` (observed at `0x08AF34E4`,
`0x08AEEC38/70`, `0x08AEF600/620`, `0x08AEECE4`). `extra_functions.txt` lists
every non-zero word in the data region after the module info that points into
executable range, excluding existing seeds. `tools/codegen_main.cpp` gained a
generic `PSPRECOMP_EXTRA_FUNCTIONS_FILE` option because a 10.5k-entry list
exceeds the Windows environment-variable limit; `psp_recomp` in
`out/framework` was rebuilt with it.

## Build and run

```bat
cmd /c profiles\tow-3\scripts\generate.bat
cmd /c profiles\tow-3\scripts\build.bat
out\tow-3\bin\Tow3Native.exe profiles\tow-3\game\NPJH50353_EBOOT.BIN profiles\tow-3\game\root 2000000
```

Headless:

```bat
set PSPRECOMP_TOW3_NO_WINDOW=1
out\tow-3\bin\Tow3Native.exe profiles\tow-3\game\NPJH50353_EBOOT.BIN profiles\tow-3\game\root 50000000
```

`profiles/tow-3/game/root` holds the extracted `PSP_GAME` tree and
`UMD_DATA.BIN` (local, ignored). The IO feature finds the largest `*.iso` beside
`game/root` automatically or uses `PSPRECOMP_TOW3_ISO`.

Last verified result:

- `Tow3Native` builds (`BUILD OK: out/tow-3/bin/Tow3Native.exe`).
- 200k dispatches: no missing HLE/AOT, `module_start` completed, `user_main`
  running, GE callback/list active.
- 20M dispatches (GE raster disabled for speed): the opening movie decodes all
  2919 AVC frames (~97.3 s), the movie task returns `result=0` and its
  `soundThread` is deleted; the game then enters the title screen (23-word GE
  list drawn every frame, 2365 frames ~79 s with no input) and returns to the
  attract/intro movie, repeating the cycle.
- Title screen rendering verified by `PSPRECOMP_TOW3_FRAME_DUMP`: the title
  frame shows the "TALES OF THE WORLD: RADIANT MYTHOLOGY 3" logo,
  "Press Button" and the (c)2011 NBGI line (`out/frames/f-8000.png`).
- Headless full-cycle smoke run: `PSPRECOMP_TOW3_NO_WINDOW=1`,
  `PSPRECOMP_TOW3_GE_DISABLE=1`, 50M dispatches reaches the title and a second
  movie session without faults.
- Title menu → notice flow verified with timed `PAD_SCRIPT` (`START` at
  guest 130 s / 136 s, `CIRCLE` at 141 s; watch32 confirmed channel 6 edge
  `0x8` then raw `0x2000`): the game leaves the title screen, opens the
  4-option title menu, and selecting item 0 shows the NOTICE screen
  (`out/frames3_8400.png`: "NOTICE / テイルズ オブ ザ ワールド…の世界へようこそ！"
  with `○ 決定`). Without the Circle press the notice screen waits
  indefinitely.
- Text extractor verified: `python profiles/tow-3/tools/extract_text.py
  --out out/tow3_text` extracts 37,313 strings / 769,061 characters (including
  13,421 EBOOT `.rodata` strings) in 2–20 s; `translation_template.csv` has
  37,313 data rows and keeps byte offsets for later reinsertion. `.scr`,
  `.txz`, `.bin` and `.zqe` records were verified to decode back to the exact
  bytes at their recorded offsets; EBOOT records round-trip at file offsets.
- Character creation flow verified end-to-end with timed `PAD_SCRIPT`:
  title menu item 0 → two-page NOTICE (page 1 world welcome, page 2 character
  creation intro) → Circle → CHARACTER CREATE (name/sex/class/body/hair/face/
  skin/victory pose/voice/random/confirm menu, 3D preview, help text) → Down
  moves cursor (`out\frames7`: 名前 → 性別, Circle opens 男/女 submenu, Down
  selects 女, Circle confirms) → 10× Down to 決定, Circle opens
  "このキャラクターに決定しますか？" (default いいえ) → Up + Circle confirms
  はい → NOWLOADING → fade → post-creation cinematic (starfield/world tree
  movie; `out\frames9_sheet.png`, `out\intro_worldtree.png`). First OSK init
  confirmed via `[tow3-osk] init` when Circle hits the 名前 row.

## Host layout — feature architecture

`host/tow3_hle.cpp` is a composition root only: it owns one instance of each
feature and wires callbacks; handler bodies live in feature classes under
`host/features/` (classes/structs with private state):

- `kernel/tow3_kernel.{hpp,cpp}` — `KernelCore` owning `MemoryPartitions`,
  `Scheduler`, `KernelObjects`; SysMem/ThreadMan/Kernel_Library HLE.
- `features/system/tow3_display.{hpp,cpp}` — `DisplayFeature`: sceDisplay
  state, framebuffer, vblank, present counter and callbacks.
- `features/system/tow3_ge_hle.{hpp,cpp}` — `GeHleFeature`: sceGe_user
  queue/sync/stall/callback over `tow3_ge.cpp`.
- `features/system/tow3_system_services.{hpp,cpp}` — `SystemServicesFeature`:
  SysMem misc, UtilsForUser, scePower, Stdio, Suspend, OpenPSID, LoadExec,
  sceGameUpdate, sceImpose.
- `features/system/tow3_rtc.{hpp,cpp}` — `RtcFeature`: sceRtc tick/time/clock.
- `features/system/tow3_utility.{hpp,cpp}` — `UtilityFeature`: savedata, OSK,
  MsgDialog, system params, module load, Netconf/HtmlViewer/GamedataInstall.
- `features/input/tow3_pad_input.{hpp,cpp}` — `PadInputFeature`: sceCtrl reads,
  pad/analog scripts, periodic Start+Cross helper.
- `features/audio/tow3_audio.{hpp,cpp}` — `AudioFeature`: sceAudio, sceSasCore
  VAG/ADSR, sceAtrac3plus; music-task retirement is opt-in via
  `GameAddresses::sound_manager_global`.
- `features/io/tow3_io.{hpp,cpp}` — `IoFeature`: IoFileMgr, ModuleMgr, sceUmd,
  ISO-9660 LBN index, `/sce_lbn` raw extents, EZBIND indexing; no libfile
  secondary module (tow-3 has no libfile.prx import).
- `features/gameplay/tow3_intro_movie.{hpp,cpp}` — `IntroMovieFeature`:
  PSMF/ATRAC3+ FFmpeg decoders and all sceMpeg imports; tow-2 hardcoded
  diagnostics moved into `ProfileAddresses` (all 0 until tow-3 values are
  verified).
- `features/gameplay/tow3_title_screen.{hpp,cpp}`,
  `tow3_character_creation.{hpp,cpp}`, `tow3_field.{hpp,cpp}`,
  `tow3_skit.{hpp,cpp}` — clean tow-3 stubs owning archive/char state; no
  tow-2 addresses carried over.
- `features/diagnostics/tow3_diagnostics.{hpp,cpp}` — `DiagnosticsFeature`:
  address-agnostic dispatch/chain traces, WATCH32, DUMP_AT, SCAN_WORD and
  shutdown thread state report.
- `tow3_game_config.hpp` — `GameAddresses` struct for verified tow-3 guest
  addresses (all 0 = not discovered yet).
- `tow3_libfont.{hpp,cpp}`, `tow3_ge.cpp`, `ge/*`, `tow3_mpeg/atrac/ezbind`,
  `tow3_window*`, `tow3_hostfont_win32`, `tow3_audio_*` — generic
  rasterizer/presenter/font/audio infrastructure ported from tow-2 and
  namespaced to tow3.

## HLE surface / changes in this session

- Added `tools/codegen_main.cpp`: `PSPRECOMP_EXTRA_FUNCTIONS_FILE` (plus
  comma/whitespace/comment parsing in `extra_seeds_from_env`).
- Added tow-3 profile `CMakeLists.txt`, `README.md`, `scripts/{generate,build,play}.bat`,
  `extra_functions.txt` and full `host/` tree.
- Filled missing SDK NIDs found on the boot path:
  - `SysMemUserForUser` `0x1B4217BC` SetCompiledSdkVersion630_650.
  - `Kernel_Library` `0x293B45B8` getThreadId, `0xA089ECA4` memset,
    `0x1839852A` memcpy, `0xBEA46419` lockLwMutex, `0x15B6446B` unlockLwMutex.
  - `ThreadManForUser` `0x19CFF145`/`0x60107536` create/delete LwMutex,
    `0x3B183E26` getThreadExitStatus, `0x2C34E053` releaseWaitThread,
    `0x383F7BCC` terminateDeleteThread.
  - `sceRtc` feature for all 4 imports (`0x3F7AD767`, `0x27C4594C`,
    `0x4CFA57B0`, `0xE7C27D1B`).
  - `sceUtility`: MsgDialog complete-immediately handlers, Netconf/HtmlViewer/
    GamedataInstall stubs, full OSK/savedata/system-param handlers.
  - `scePower` `0x469989AD` SetClockFrequency630 alias; `sceGameUpdate`
    init/term; `sceImpose` `0x36AA6E91` SetLanguageMode.
  - `LoadExecForUser` `0xBD2F1094` sceKernelLoadExec.
- IO fix — **`SceIoStat.st_private[0]` is the UMD LBN**: `IoFeature` now builds
  an ISO-9660 extent index from the UMD image and writes `st_private[0]` (offset
  `+0x40`) in both `sceIoDread` and `sceIoGetstat`. It also handles
  `disc0:/sce_lbn<lba>_size<hex>` raw extent opens (`handle.base_offset` in
  `FileHandle`). Before this fix the engine built `sce_lbn0x0` and looped on
  `sceIoOpen` (249k retries); after the fix it opens `namco.bdi` at
  `sector=0x1A190 size=0x3b24f000` and proceeds to the movie.
- Audio pacing: with `PSPRECOMP_TOW3_AUDIO_DISABLE=1`, `audio_pacing_us` returns
  0, so `cSoundEffect` (priority 16) spins at `__sceSasCore` and starves
  `user_main` (priority 40). With audio enabled (default) the SAS grain delay
  yields and boot reaches the movie. Keep audio enabled for logic/boot runs.

## Post-movie bring-up fixes (this session)

- **Spurious SleepSema wakeups broke the task-manager handshake.** The
  execution-driven clock hook called `KernelObjects::handle_vblank_tick()`,
  which dequeued a `SleepSema` waiter every 16.7 ms. `SleepSema` is the title
  task manager's yield handshake, not a vblank semaphore: user_main's task
  scheduler loop (`0x08AA8E34`) wakes runner threads with `WakeupThread`
  (`0x08AA8F24`) and blocks on `WaitSemaCB` (`0x08AA8F34`); a runner yields in
  `0x08AA8DCC`, which always clears the manager's current-task pointer `[M]`
  (branch delay slot at `0x08AA8DF8`), signals `SleepSema`, then calls
  `SleepThreadCB`; on resume it restores `[M]` at `0x08AA8E10`. The spurious
  wake made user_main advance while ModuleDispatcher was blocked in
  `WaitThreadEnd`/`WaitEventFlag` with `[M] == 0`; when ModuleDispatcher woke,
  script `0x0895F5B8` dereferenced `[M]+0xC` at `0x08AA8CFC` and faulted at
  address `0x0000000C`. Fix: removed `handle_vblank_tick`/`next_vblank_us_`
  and its semaphore wakeup; the clock hook now only advances virtual time
  (`KernelCore::starvation_preempt`). Renamed the diagnostic knob
  `PSPRECOMP_TOW3_NO_VBLANK_SEMA` to `PSPRECOMP_TOW3_NO_CLOCK_HOOK`.
- **Clock hook pacing.** The hook interval changed from 20,000 to 2,000 outer
  dispatches (still 5000 us per tick ~2.5 us per outer dispatch, matching a
  PSP-speed CPU). The old 0.25 us/dispatch made the movie pump's vblank
  busy-wait burn tens of thousands of dispatches per frame.
- **Movie ringbuffer accounting.** `sceMpegRingbufferPut` used to ignore the
  available-packet argument, so the guest's byte counter hit the stream size
  after ~213 puts and the ring drained in ~960 decodes: playback ended
  normally after only 1146 frames (38.2 s) and the state machine restarted.
  It now clamps to `min(requested, available, ring room, remaining stream
  packets)`. `sceMpegGetAvcAu` consumes a Bresenham share of the stream's
  6806 data sectors per video AU (distributed over
  `MpegPlayer::estimated_frame_count()` ~2919 frames from FFmpeg metadata),
  and `sceMpegGetAtracAu` no longer consumes ring slots (ATRAC decodes from
  its own host stream). The ringbuffer then drains exactly over the full
  97.4 s movie.

## Discovered tow-3 guest facts (RE notes; not yet in GameAddresses)

- Task manager: global pointer variable at `0x08D9A0C8` (sign-extended
  `lw 0xA0C8` off `0x08DA0000`, not `0x08DAA0C8`) holds manager base
  `0x09A095C0`. Manager layout observed: `+0x00` current task pointer
  (root sentinel = `M+4` = `0x09A095C4`), `+0x3C` `SleepSema` UID, `+0x40`
  frame counter, `+0x44` virtual time, `+0x48`/`+0x49` flags.
- Task API: getter of manager pointer `0x088053AC`; current task getter
  `0x08AA8FD4`; state getter/setter `0x08AA8CFC`/`0x08AA8CF4` (`state = 4`
  means done/ready); yield/schedule `0x08AA8DCC`; scheduler loop `0x08AA8E34`;
  task runner thread entry `0x08AA91E8`.
- ThreadMan stub call sites: `SleepThreadCB` `0x08B1FAB8` (callers
  `0x08AA8E08`, `0x08AA91FC`), `WakeupThread` `0x08B1F9C0` (`0x08AA8F24`),
  `WaitSemaCB` `0x08B1FA98` (`0x08AA8F34`), `SignalSema` `0x08B1FA50`.
- Movie: `mpeg_main` script `0x0895F5B8` called from script dispatcher
  `0x0895E3E8`; formats `disc0:%s/PSP_GAME/USRDIR/%s` and `mpeg_main(%s)\n`;
  pump loop `0x08AA0FAC`; get-avc/avc-decode wrap in `0x08AACF74`; audio
  decode wrapper `0x08AACE8C`; per-vblank helper `0x08AAD5F0`.
- `title.pmf`: 13,940,736 bytes = 6807 x 2048-byte sectors; first sector is
  the PSMF header (`stream size` big-endian at `+0x0C` = `0x00D4B000` = 6806
  sectors), each remaining sector starts with a 14-byte MPEG-2 pack header
  and carries one video (`0xE0`) or audio (`0xBD`) PES packet; FFmpeg decodes
  2924 frames at 29.97 fps.
- Title screen renders as one 23-word GE list (1 two-triangle quad, texture
  base in EDRAM) per frame; with no input it idles 2365 frames (~79 s) before
  the attract loop restarts `title.pmf` (same 23-word list also draws a 514
  frame startup screen before the first movie).
- Title / logo / menu flow (stage machine table at `0x08C5A324`, 18 handlers;
  stage 9 `0x0895F86C` ticks the title scene via `0x08A8B714`):
  - Title scene work happens in `0x08A89FE8` (called by `0x08A8B714`), with
    the persistent scene object allocated per tick (`0x08A89CC0`, 6544 bytes).
  - `0x08A8A1C0` = startup logo/notice sequence, skippable by a new button
    press; loops 360 + 90 + 60 frames (`0x08A8A290`, `0x08A8A2CC`,
    `0x08A8A320`), testing `0x08A9F32C(input, 6) & 0xF3F9`.
  - `0x08A8A370` = title screen "Press Button" wait loop; counts scene+6528
    to 1801 frames. Button hit → `0x08A8A43C`; timeout → returns stage 8
    (stage 9 calls `0x089604D0`, which schedules the next movie).
  - `0x08A8A43C` = title press handler → title menu loop at `0x08A8A498`
    (4 options, cursor at scene+1636; UP `0x10` decrements with clamp, DOWN
    `0x40` wraps 0..3, CIRCLE `0x2000` confirms). Confirmed option returns a
    stage ID: 0→6, 1→5 (only if `0x08A8A5D0` save check passes), 2→11, 3→16;
    menu idle 1801 frames → stage 8. START/CIRCLE check masks: title screen
    `0x2008`, menu `0x2050`.
  - Stage 6 (`0x0895F19C`) after option 0 loads for several seconds, then
    shows a two-page "NOTICE" screen with an `○ 決定` prompt: page 1
    "テイルズ オブ ザ ワールド レディアント マイソロジー3の世界へようこそ！",
    page 2 "ここで、冒険に旅立つあなたの分身となるキャラクターの作成を行います".
    Circle advances each page; after page 2 it loads (~1 s) into the
    CHARACTER CREATE screen (`キャラクターメイク`):
    - Left menu: `名前: プレイヤー`, `性別: 男`, `職業: 剣士`, `身長・体型`,
      `髪型`, `顔`, `肌の色`, `勝利ポーズ`, `ボイスタイプ`,
      `ランダムで選ぶ`, `決定`; top prompts `モデル左右回転` / `○ 決定` /
      `× 戻る`; bottom help for the cursor item (e.g. `名前: プレイヤー /`
      `キャラクターの名前を設定します`); 3D character model preview on the
      right.
    - Assets: archive `0x678000` (417 entries: `charmake_tiny` 4096-byte zero
      template + character part `.ppt` textures) and archive `0x341000`
      (`cmake.eai` 272 bytes, `cmake.ppt` 16 KB).
    - Pressing Circle on the name item calls `sceUtilityOsk*`; the current
      HLE auto-reports QUIT, so the game returns to the same screen.
    - Menu navigation verified with `out\frames7`: Down (`0x40`) moves the
      highlight from 名前 to 性別 and updates the bottom help text; Circle
      opens a value submenu (性別: 男/女), Down selects 女, Circle confirms and
      the list/help show 性別: 女. Follow the same pattern for the other rows.
    - 決定 opens a confirmation dialog "このキャラクターに決定しますか？" with
      `はい` / `いいえ`; the default highlight is **いいえ** (`out\frames8`
      shows Circle selecting いいえ and returning to the menu). Press Up
      (`0x10`) to highlight はい, then Circle: the game briefly returns to the
      menu, shows the NOWLOADING screen, fades to black, and plays a cinematic
      (starfield/nebula zooming into a world tree; movie pump `ra=0x08AA0E80`
      active). Verified frames: `out\frames9_sheet.png`,
      `out\charmake_confirm_yes.png`, `out\nowloading.png`,
      `out\intro_starfield.png`, `out\intro_worldtree.png`.
    - The character-creation UI labels live in the EBOOT `.rodata` string
      table (see Text extraction above); they are not in the BDI `.scr`/`.txz`/
      `.bin`/`.zqe` payloads. The title-menu option labels were not found in
      the extracted text and may be baked into the `titlemenu*.ppt` images.
- Input system:
  - `sceCtrlReadBufferPositive` import stub `0x08B20008`; EBOOT wrapper
    `0x08AB374C` copies SceCtrlData into global struct `0x099AD00C`
    (Buttons at `0x099AD010`).
  - Main frame loop `0x088049F8` calls `0x08A9F138(manager)` each frame
    (at `0x08804BB4`), which reads `0x099AD010` and maps it through
    `0x08A9F458(manager, raw)` using the 8-entry mapper table at `0x08D34420`
    into channel words at `manager+4..manager+0x20`.
  - Input manager pointer global is `0x08D9A0D4`; heap base observed
    `0x09A2A500`. `0x08A9F114(manager, player)` returns the per-player input
    struct (stride `0x110`; player 0 = manager base). `0x08A9F32C(manager, 6)`
    returns channel 6 (`manager+28`) = newly pressed button edges, implemented
    by mapper `0x08A9F390`: `((raw ^ prev_raw) & released_mask) & raw`.
  - `0x08A9F578` resets the input channels (called once at title start).
  - `PSPRECOMP_TOW3_PAD_SCRIPT` masks are parsed with `strtoull(..., 0)`, so
    write hex masks explicitly with `0x` (`0x2000` Circle, `0x8` Start); a bare
    `2000` means decimal 2000 (`0x7D0`).
- Frame dumps: `PSPRECOMP_TOW3_FRAME_DUMP_FROM` / `_TO` constrain
  `FRAME_DUMP` + `FRAME_DUMP_EVERY` to a window-present-index window. The
  opening movie calls `window_present` directly in addition to display
  presents, so after the movie the frame-dump index leads the display present
  count by ~2,900–3,000. `CTRL_DIAG` now prints both `frame=` (display
  present) and `wframe=` (window present) to correlate dumps with guest time.
  In the `out\frames6` run: NOTICE page 1 was visible by wframe 7250 (~guest
  148.4 s, ~7 s after the 141 s title-menu confirm), page 2 appeared at
  wframe 7380 after the 151 s Circle, and CHARACTER CREATE appeared at wframe
  7580 after the 159 s Circle. Wframe rate is ~30/s in menus.

## Next steps

- Continue character creation / reach mode select. Verified input timeline
  (single emulator instance; do not use a tiny
  `PSPRECOMP_TOW3_AUDIO_MAX_DELAY_US` value, it starves `user_main`):
  - `130.0s` Start (`0x8`) skips startup logos and shows the title screen.
  - `136.0s` Start opens the 4-option title menu.
  - `141.0s` Circle (`0x2000`) confirms initial item 0. Stage 6 loads ~7 s
    before NOTICE page 1 is visible (~148 s).
  - `151.0s` Circle advances NOTICE page 1 → page 2 (~152 s).
  - `159.0s` Circle advances page 2 → CHARACTER CREATE (~160 s). Down (`0x40`)
    and Circle on this screen are then usable; Circle on the default
    `名前: プレイヤー` row invokes the OSK (`[tow3-osk] init` with
    `PSPRECOMP_TOW3_OSK_DIAG=1`, first seen at 155.2 s in a denser 151/155 s
    Circle cadence).
  - Earlier D-pad/analog probes in `out\frames5` at 150–160 s landed on the
    NOTICE pages, before CHARACTER CREATE existed (not a menu-input failure).
  - Capture with `FRAME_DUMP=out\frames6\f.ppm`, `FRAME_DUMP_EVERY=10`,
    `FRAME_DUMP_FROM=7250`, `FRAME_DUMP_TO=8300` (in that run
    `wframe ≈ display frame + 2918` after the opening movie). Title/menu
    backgrounds and some labels are `.ppt` image assets (e.g.
    `titlemenu00-04/11-14.ppt`).
- Populate `GameAddresses` in `tow3_game_config.hpp` with the verified title
  flow/input addresses listed above once the behavior is wired into feature
  classes.
- Extend `profiles/tow-3/tools/extract_text.py` (or add a reinsertion tool)
  for translation: records carry archive/path/method/offset/byte_length so
  patched payloads can be rebuilt and gzip-recompressed; test a rebuild on one
  `.scr`, `.txz`, `CharGuideText*.bin` entry and on the EBOOT `.rodata`
  strings (in-place byte offsets). Decide how to handle baked `.ppt` menu text
  (texture assets) separately.
- Let the post-creation cinematic finish (movie pump; wait for movie result
  and subsequent scene transitions) and record the in-game field/town/mode
  select screens and any remaining loading screens. Verified character-create
  press script so far: `130s START, 136s START, 141s CIRCLE, 151s CIRCLE,
  159s CIRCLE, 162..171s DOWN ×10, 173s CIRCLE, 175s UP, 177s CIRCLE`
  (`out\tow3_charmake6.log`, `out\frames9`); continue with timed Circle/Cross
  after the cinematic.
- Fix the OSK HLE to confirm a name instead of auto-QUIT when name entry is
  needed, and verify entering a custom name.
- Verify a full run through the new scenes without faults and update this
  file.

## Learned patterns

- Single-RWE `ET_EXEC` PSP EBOOTs need data-segment pointer seeds; the generic
  analyzer skips executable segments in `collect_relocated_data_code_pointers`.
- `SceIoDirent`/`SceIoStat::st_private[0]` is the UMD LBA for `disc0:` games;
  without it games build `sce_lbn0x0_...` and loop.
- ISO-9660 `/sce_lbn<lba>_size<bytes>` opens read raw byte ranges from the ISO;
  `disc0:` handles are byte-counted, `umd1:` would be sector-counted.
- Do not disable tow-3 audio for boot: the disabled path returns zero pacing
  delay and lets the high-priority sound thread starve `user_main`.
- `tools/codegen_main.cpp` accepts both `PSPRECOMP_EXTRA_FUNCTIONS` and a file
  via `PSPRECOMP_EXTRA_FUNCTIONS_FILE`; regenerate via `scripts/generate.bat`.
- `SleepSema` (created by the title task manager) is a yield
  handshake, not a vblank semaphore; never wake it from the clock hook.
- `sceMpegRingbufferPut` must clamp to the caller's available count and ring
  room, and fake consumption must match the PSMF sector count per AU.
- `PAD_SCRIPT` masks use C `strtoull(..., 0)`: prefix hex masks with `0x`.
- A tiny `PSPRECOMP_TOW3_AUDIO_MAX_DELAY_US` (e.g. 100) mimics the audio
  disabled path and lets the high-priority sound thread starve `user_main`
  during the movie; leave the default pacing for visual runs.
- `namco.bdi` starts with a ~0x16800-byte index table, then 4,932 root EZBIND
  archives containing 101,362 entries; nested archives live in `.arc`/`.bin`
  entries (raw or gzip-wrapped) and are already present in the file scan when
  raw. The text extractor walks roots recursively and skips non-text payloads.
