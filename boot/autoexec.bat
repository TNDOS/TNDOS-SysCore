@echo off
REM ==========================================================================
REM TNDDOS boot script -- stage A (firmware world)
REM
REM Runs BEFORE ExitBootServices. The firmware still owns the machine here, so
REM this script may only READ: SET, CD, DIR, TYPE, and programs that compute.
REM Anything that WRITES, or that needs our own block driver / FAT, belongs in
REM autotnxr.bat -- it would fail here, and worse, it would leave a program
REM half-alive across the boundary.
REM ==========================================================================

REM Switch to our own console first, so everything below is drawn by TNDDOS
REM itself instead of by the firmware.
CONSOLE fb

echo  TNDDOS -- stage A: firmware world
echo  ============================================================
echo.
echo   Reading through the firmware's file system.
echo   Nothing below this line starts a driver.
echo.
ver
mem
echo.
echo   --- File system (firmware view) ---
dir
cd \EFI\TNDOS
echo.
echo   --- Relative path test (cd .. then back) ---
cd ..
cd TNDOS
echo.
echo   --- TYPE demo ---
type HELLO.TXT
echo.
echo   --- Compute-only program ---
STRESS.TNX
echo.
echo   --- Read-only external tools ---
FIND DOS TNDOS.TXT
ATTRIB *.TNX
echo.
echo   --- MORE (paged) ---
MORE TNDOS.TXT
echo.
echo   --- TREE ---
TREE
echo.
echo   --- Memory self-test ---
memtest
echo.
echo   --- console backends (CONSOLE <name> switches) ---
CONSOLE
echo.
echo   --- console scale: SF 1.5 = 150%, SF auto = fit 80x25 ---
SF
echo.
echo   ==== stage A complete ====
echo.
REM ---------------------------------------------------------------------------
REM Leaving the firmware world is a DECISION, not a side effect.
REM
REM   EXITBOOT        -> stage B: drivers start, partitions are scanned,
REM                     volumes mount, then autotnxr.bat runs.
REM   no EXITBOOT     -> stay in stage A: firmware file system only,
REM                     no drivers, no block devices.
REM
REM Keep it last: everything after this line runs without firmware.
REM ---------------------------------------------------------------------------
echo   Leaving the firmware world (EXITBOOT) ...
EXITBOOT
echo.
