@echo off
setlocal EnableExtensions
for %%I in ("%~dp0..\..\..") do set "REPO=%%~fI"
set "EXE=%REPO%\out\tow-3\bin\Tow3Native.exe"
if not exist "%EXE%" (
    echo ERROR: %EXE% not found. Run scripts\build.bat first.
    exit /b 1
)
"%EXE%" "%REPO%\profiles\tow-3\game\NPJH50353_EBOOT.BIN" "%REPO%\profiles\tow-3\game\root" %*
exit /b %ERRORLEVEL%
