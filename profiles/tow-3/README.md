# tow-3 — Tales of the World: Radiant Mythology 3 (Japan)

Profile for `NPJH50353` (SHA-256
`59ada394a8e25894a1d44c1a62236c715e9f5ee4bea02513fc4f9e58ea94fb2a`).
The EBOOT is an `ET_EXEC` loaded at `0x08804000`; the module is
`EXP_ALFASYSTEM` with `gp = 0x08DA2070`.

## Layout

```text
game/NPJH50353_EBOOT.BIN   decrypted EBOOT (local, ignored)
game/root/                 extracted PSP_GAME tree + UMD_DATA.BIN (local)
generated/                 AOT corpus emitted by psp_recomp (local input)
host/                      profile host, HLE and features
  tow3_hle.cpp             composition root only; no handler bodies
  tow3_game_config.hpp     verified game addresses (0 = not discovered yet)
  features/system/         display, GE HLE, system services, utility dialogs
  features/input/          sceCtrl reads and deterministic pad scripts
  features/audio/          sceAudio / sceSasCore / sceAtrac3plus
  features/io/             IoFileMgr / ModuleMgr / UMD / EZBIND
  features/gameplay/       intro movie, title, charmake, field, skit
  features/diagnostics/    opt-in tracing and memory probes
  kernel/                  KernelCore: partitions, scheduler, kernel objects
  ge/                      software GE rasterizer
scripts/                   generate / build / play entry points
tools/                     offline text extraction (extract_text.py)
```

## Build and run

```bat
profiles\tow-3\scripts\generate.bat
profiles\tow-3\scripts\build.bat
out\tow-3\bin\Tow3Native.exe profiles\tow-3\game\NPJH50353_EBOOT.BIN profiles\tow-3\game\root 2000000
```

`game/root` holds the extracted `PSP_GAME` tree and `UMD_DATA.BIN`. The UMD
ISO used for raw sector reads is found automatically beside `game/root`
(largest `*.iso`), or can be overridden with `PSPRECOMP_TOW3_ISO`.

The tow-3 EBOOT is a single-RWE `ET_EXEC`; many functions are only reached via
data function-pointer tables. `extra_functions.txt` carries those pointer-table
seeds and `scripts/generate.bat` passes it through `PSPRECOMP_EXTRA_FUNCTIONS_FILE`
(also supported by the generic `psp_recomp` tool).

## Diagnostics

Environment variables use the `PSPRECOMP_TOW3_` prefix, for example:

- `PSPRECOMP_TOW3_NO_WINDOW=1` headless run
- `PSPRECOMP_TOW3_PAD_SCRIPT="1000000:0x4000:200000"` timed Cross press
- `PSPRECOMP_TOW3_TRACE_PCS=0x08804128` dispatch tracing
- `PSPRECOMP_TOW3_FRAME_DUMP=frame.ppm` frame capture (use
  `PSPRECOMP_TOW3_FRAME_DUMP_EVERY` plus `_FROM` / `_TO` to limit the
  present-index range; present indices run at ~30/s of guest time)
- `PSPRECOMP_FILE_DIAG=1` / `PSPRECOMP_MODULE_DIAG=1` file and module logs

`PSPRECOMP_TOW3_PAD_SCRIPT` masks use C integer syntax; prefix hex masks with
`0x` (`0x8` Start, `0x2000` Circle, `0x4000` Cross).

## Text extraction

`tools/extract_text.py` walks the EZBIND archive tree inside `namco.bdi` and
extracts Japanese strings from `.scr` (EUC-JP), `.txz` (Shift-JIS), `.bin`
(CharGuideText), `.zqe` resources, and the EBOOT `.rodata` string tables into
`out/tow3_text/` (`text_records.jsonl`, `translation_template.csv`,
`summary.json`):

```bat
python profiles\tow-3\tools\extract_text.py --out out\tow3_text
python profiles\tow-3\tools\extract_text.py --out out\tow3_text --keyword キャラメイク --no-default-keywords
```

See `PSP_PROJECT_STATE.md` in this directory for current status.
