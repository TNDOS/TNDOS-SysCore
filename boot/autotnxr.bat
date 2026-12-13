@echo off
REM ==========================================================================
REM TNDDOS boot script -- stage B (our own world)
REM
REM Runs AFTER ExitBootServices. The firmware is gone: no Boot Services, no
REM firmware file system, no LoadImage. Everything here goes through TNDDOS's
REM own block drivers and its own FAT.
REM
REM That is why the write tests live here and not in autoexec.bat.
REM ==========================================================================

echo.
echo  TNDDOS -- stage B: our own world
echo  ============================================================
echo.
echo   --- Drives ---
vol
echo.
echo   --- File system (our FAT) ---
dir
echo.
echo   --- Write ops (mkdir / copy / list / cleanup) ---
md TMP
copy TNDOS.TXT TMP\COPY.TXT
dir TMP
type TMP\COPY.TXT
del TMP\COPY.TXT
rd TMP
echo.
echo   --- FAT layer self-test ---
FATWRITE
echo.
echo   ============================================================
echo    Welcome to TNDDOS (2ndDOS) -- ready.
echo    Type HELP for commands, CONSOLE / SF to tune the display.
echo   ============================================================
echo.
