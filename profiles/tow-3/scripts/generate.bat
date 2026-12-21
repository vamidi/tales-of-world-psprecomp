@echo off
setlocal EnableExtensions
for %%I in ("%~dp0..\..\..") do set "REPO=%%~fI"
set "PSPRECOMP_EXTRA_FUNCTIONS_FILE=%REPO%\profiles\tow-3\extra_functions.txt"
"%REPO%\out\framework\psp_recomp.exe" "%REPO%\profiles\tow-3\game\NPJH50353_EBOOT.BIN" --auto "%REPO%\profiles\tow-3\generated" 0x08804000 0x2000
exit /b %ERRORLEVEL%
