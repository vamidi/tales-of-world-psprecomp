@echo off
setlocal EnableExtensions
for %%I in ("%~dp0..\..\..") do set "REPO=%%~fI"
set "BUILD=%REPO%\out\tow-3"

if not exist "%REPO%\profiles\tow-3\generated\generated_registry.cpp" (
    echo tow-3: generated corpus missing.
    echo Run profiles\tow-3\scripts\generate.bat after placing the decrypted EBOOT
    echo at profiles\tow-3\game\NPJH50353_EBOOT.BIN.
    exit /b 1
)

set "VSDEV=C:\Program Files\Microsoft Visual Studio\18\Community\Common7\Tools\VsDevCmd.bat"
if not exist "%VSDEV%" (
    echo ERROR: VsDevCmd.bat not found at:
    echo   %VSDEV%
    echo Adjust VSDEV in this script for your Visual Studio installation.
    exit /b 1
)
call "%VSDEV%" -arch=x64 -host_arch=x64 -no_logo >nul
if errorlevel 1 exit /b 1

set "JOBS=%PSPRECOMP_JOBS%"
if not defined JOBS set "JOBS=8"

echo Configuring tow-3 (profile=tow-3, AOT /MP%JOBS%, /Ob0)...
cmake -S "%REPO%" -B "%BUILD%" -G Ninja ^
  -DCMAKE_BUILD_TYPE=Release ^
  -DPSPRECOMP_PROFILE=tow-3 ^
  -DPSPRECOMP_MSVC_MP_JOBS=%JOBS% ^
  -DPSPRECOMP_GENERATED_OPT_LEVEL=2 ^
  -DPSPRECOMP_BUILD_PROFILE_TESTS=OFF
if errorlevel 1 exit /b 1

echo Building Tow3Native...
cmake --build "%BUILD%" --target Tow3Native
if errorlevel 1 exit /b 1

echo BUILD OK: %BUILD%\bin\Tow3Native.exe
exit /b 0
