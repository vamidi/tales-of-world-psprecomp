@echo off
setlocal
rem Builds out\tow-1-nx\Tow1NX.nro with devkitA64 + libnx.
rem Requires DEVKITPRO (default C:\devkitPro) with devkitA64, libnx, switch-tools,
rem switch-ffmpeg and switch-freetype installed, plus Ninja.
for %%I in ("%~dp0..\..\..") do set "REPO=%%~fI"
cd /d "%REPO%"

if "%DEVKITPRO%"=="" set "DEVKITPRO=C:\devkitPro"

set "TOOLCHAIN=%REPO%\cmake\aarch64-switch.cmake"
set "BUILD=%REPO%\out\tow-1-nx"
set "NINJA=C:\ninja\ninja.exe"
if not exist "%NINJA%" set "NINJA=%DEVKITPRO%\tools\bin\ninja.exe"

cmake -S . -B "%BUILD%" -G Ninja ^
    -DCMAKE_TOOLCHAIN_FILE="%TOOLCHAIN%" ^
    -DCMAKE_MAKE_PROGRAM="%NINJA%" ^
    -DCMAKE_BUILD_TYPE=Release ^
    -DPSPRECOMP_PROFILE=tow-1 ^
    -DPSPRECOMP_BUILD_TESTS=OFF ^
    -DPSPRECOMP_BUILD_PROFILE_TESTS=OFF
if errorlevel 1 exit /b 1

cmake --build "%BUILD%" --target Tow1NX
if errorlevel 1 exit /b 1

echo.
echo [build-nx] OK: %BUILD%\Tow1NX.nro
