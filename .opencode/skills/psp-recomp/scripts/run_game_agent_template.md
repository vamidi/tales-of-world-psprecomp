# Run Script Template (PSP)

> The PS2 skill shipped a `.bat` that launched `ps2EntryRunner.exe` with an ELF and killed it after N seconds. PSPRecomp has **no equivalent stock runner** — the executable is produced by your profile. This document is the template, not a script.

---

## What the runner must be

| Requirement | Why |
|-------------|-----|
| Launch the **profile's** executable | There is no generic `pspEntryRunner` |
| Pass the decrypted EBOOT path | The loader takes a file, not a container |
| Pass or set the **game root** | `Runtime::set_game_root()` resolves guest paths |
| Bounded runtime | A hang must end in a report, not a frozen agent |
| Log to a file **and** keep the first error visible | `SKILL.md` §3 forbids hiding output |

---

## Template (Windows `cmd`)

```bat
@echo off
REM ============================================================
REM  run_<profile>_agent.bat - bounded run + log capture
REM
REM  Usage:
REM    run_<profile>_agent.bat            (default 30s)
REM    run_<profile>_agent.bat 60         (60s)
REM    run_<profile>_agent.bat 60 mylog   (custom log name)
REM ============================================================

set "RUNNER=<REPO>\out\<profile>\Release\<Title>Native.exe"
set "EBOOT=<REPO>\profiles\<profile>\game\<EBOOT.BIN>"
set "GAMEROOT=<REPO>\profiles\<profile>\game"
set "LOGDIR=<REPO>\logs"
set "TIMEOUT_SEC=%~1"
set "LOGNAME=%~2"

if "%TIMEOUT_SEC%"=="" set "TIMEOUT_SEC=30"
if "%LOGNAME%"=="" set "LOGNAME=agent_run_latest"

set "LOGFILE=%LOGDIR%\%LOGNAME%.log"

if not exist "%LOGDIR%" mkdir "%LOGDIR%"
if not exist "%RUNNER%" (
    echo ERROR: runner not found: %RUNNER%
    echo        Did you configure with -DPSPRECOMP_PROFILE=<profile> ?
    exit /b 1
)
if not exist "%EBOOT%" (
    echo ERROR: EBOOT not found: %EBOOT%
    exit /b 1
)

if exist "%LOGFILE%" del "%LOGFILE%"

echo [agent_runner] runner : %RUNNER%
echo [agent_runner] eboot  : %EBOOT%
echo [agent_runner] log    : %LOGFILE%
echo [agent_runner] budget : %TIMEOUT_SEC%s

start /B "" "%RUNNER%" "%EBOOT%" "%GAMEROOT%" > "%LOGFILE%" 2>&1
timeout /t %TIMEOUT_SEC% /nobreak > nul 2>&1

taskkill /F /IM <Title>Native.exe > nul 2>&1
timeout /t 1 /nobreak > nul 2>&1

echo.
echo [agent_runner] done. Last 40 lines:
powershell -NoProfile -Command "Get-Content -Tail 40 '%LOGFILE%'"

exit /b 0
```

---

## Rules this template encodes

1. **Pre-flight existence checks** — a missing runner in a PSP project almost always means the profile was not selected at configure time.
2. **Bounded run** — an unbounded agent run on a hung guest is indistinguishable from a stuck agent.
3. **Tail, not full dump** — a large log in context displaces the instructions you need (`SKILL.md` §9).
4. **Never `> nul`** the actual output.

---

## Deterministic runs

Guest behaviour can vary with host timing (threads, async I/O). If you need repeatability:

| Lever | How |
|-------|-----|
| Fix the dispatch budget | `Runtime::run(entry, max_dispatches)` |
| Remove wall-clock dependence | Avoid sleeping HLE; use counted completion |
| Run twice before concluding | Non-reproducible results are common in this domain |

> Inherited from the PS2 project: single runs proved nothing there, and the same caution applies to any asynchronous guest. **Always run at least twice before drawing a conclusion.**

---

## Where it belongs

`profiles/<id>/scripts/` — per `docs/PROFILE_GUIDE.md`. Stable names, not stage-numbered copies.
