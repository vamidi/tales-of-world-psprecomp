# Tales of the World: Radiant Mythology 2 — `tow-2`

> Current progress and verified behavior live in
> [`PSP_PROJECT_STATE.md`](PSP_PROJECT_STATE.md). The status table below is the
> original profile skeleton and is kept only as setup history.

Profile skeleton for the second PSP *Tales of the World: Radiant Mythology*
title, built with the PSPRecomp static-recompilation framework.

## Status

| Item | State |
|------|-------|
| CMake profile | **Wired** (`PSPRECOMP_PROFILE=tow-2`) |
| Decrypted EBOOT | **Ready** — `game/eboot.dec` (ISO already ships a decrypted ELF; section table restored for `psp_analyze`) |
| ISO / extracted game root | **ISO ready** — `game/Tales Of The World Radiant Mythology 2 (English 31-08).iso`; extracted `root/` still pending |
| AOT corpus (`generated/`) | **Pending** — produced by `psp_recomp` |
| Host (`host/`) | **Pending** — HLE/bootstrap/renderer not written yet |

The profile configures cleanly before the game files exist: `Tow2Native` is
only added to the build once `generated/*.cpp` and `host/*.cpp` are present.

## Target identity

Fill these in once the disc is available (verify with `psp_analyze`):

| Field | Value |
|-------|-------|
| Disc ID | `ULJS00175` |
| Region | Japan (`ULJS`); English-patched ISO |
| Input executable | `game/eboot.dec` (local, git-ignored) |
| SHA-256 | `5848ccfaa3291f1dcbef8b04f74de471f5a20387340a8a835c5fb95644f52b80` |
| ELF type / load base | `0xFFA0` / `0x08804000` |
| Module / gp | `TOW2_ALFASYSTEM` / `0x08CB5FA0` |

## Layout

```text
profiles/tow-2/
  CMakeLists.txt   Profile build wiring and the tow2_generate target
  generated/       AOT C++ corpus (checked in once generated)
  host/            Profile HLE, bootstrap, renderer/audio/input
  host/kernel/     KernelCore + memory partitions, scheduler, kernel objects
  host/features/   Categorized feature modules:
                     input/ (pad), audio/ (audio HLE), gameplay/ (title, movie,
                     charmake, field, skit), diagnostics/, io/
  host/ge/         tow2_ge renderer units (renderer, vertex, GPU backend, config)
  scripts/         build, play and corpus-generation entry points
  game/            Local EBOOT/ISO (git-ignored)
  analysis/        Local analyzer output (git-ignored)
```

## Generate the corpus

With the decrypted executable at `profiles/tow-2/game/eboot.dec`:

```bat
profiles\tow-2\scripts\generate.bat
```

Manual equivalent (the framework tools must be built first):

```bat
out\framework\psp_recomp.exe profiles\tow-2\game\eboot.dec ^
  --auto profiles\tow-2\generated 0x08804000 0x2000
```

Any extra entry seeds go through `PSPRECOMP_EXTRA_FUNCTIONS`
(comma-separated hex), as in `tow-1`.

## Build and run

```bat
cmake -S . -B out/tow-2 -G Ninja ^
  -DCMAKE_BUILD_TYPE=Release ^
  -DPSPRECOMP_PROFILE=tow-2 ^
  -DPSPRECOMP_MSVC_MP_JOBS=8 ^
  -DPSPRECOMP_GENERATED_OPT_LEVEL=2 ^
  -DPSPRECOMP_BUILD_PROFILE_TESTS=OFF
cmake --build out/tow-2 --target Tow2Native

out\tow-2\bin\Tow2Native.exe profiles\tow-2\game\eboot.dec profiles\tow-2\game\root
```

Or use `profiles\tow-2\scripts\build.bat` and `play.bat`.

CMake cache options owned by this profile:

| Option | Default | Meaning |
|--------|---------|---------|
| `PSPRECOMP_TOW2_EBOOT` | `profiles/tow-2/game/eboot.dec` | Input for `tow2_generate` |
| `PSPRECOMP_TOW2_LOAD_BASE` | `0x08804000` | Guest load base |
| `PSPRECOMP_TOW2_UNIT_SPAN` | `0x2000` | Bytes per AOT unit |

## Next steps

1. Drop the ISO/extracted tree under `game/` and the decrypted EBOOT at
   `game/eboot.dec`.
2. Run `psp_analyze` and record identity, imports, function seeds and
   `truncated_functions` in this README.
3. Generate the corpus, then add `host/main.cpp` and the profile HLE
   (start from `docs/PROFILE_GUIDE.md` and the `tow-1` host).
4. Build `Tow2Native`, run to the first dispatch, and triage unresolved imports.
