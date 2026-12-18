@echo off
setlocal EnableExtensions
title Half-Life GameCube - disc builder
cd /d "%~dp0"

rem ---------------------------------------------------------------------------
rem  Half-Life for the Nintendo GameCube - BuildISO.bat
rem
rem  Double-click to turn the valve folder next to this file into a bootable
rem  GameCube disc image (HalfLife_GC.iso).
rem
rem  BuildISO.bat /sd   makes an SD card folder (SD_Card\hl) instead, for
rem                     running boot.dol straight off an SD card.
rem ---------------------------------------------------------------------------

set "MODE=iso"
if /i "%~1"=="/sd" set "MODE=sd"
if /i "%~1"=="-sd" set "MODE=sd"
if /i "%~1"=="sd"  set "MODE=sd"

set "OUT_ISO=HalfLife_GC.iso"
set "OUT_SD=SD_Card"
set "WORK=%TEMP%\hl-gamecube-build"

echo.
echo  ==========================================================
echo     Half-Life for the Nintendo GameCube
echo  ==========================================================
echo.

rem --- the files that came in the zip -----------------------------------------
if not exist "boot.dol" (
    echo  [!] boot.dol is missing from this folder.
    echo      Extract the whole release zip again and run BuildISO.bat from there.
    goto :fail
)
if not exist "tools\mk_gc_iso.py" goto :missing_tools
if not exist "tools\apploader.bin" goto :missing_tools

rem --- the game files ---------------------------------------------------------
if exist "valve\halflife.wad" goto :have_valve

echo  [!] Your Half-Life game files aren't in the valve folder yet.
echo.
if exist "valve\valve\halflife.wad" (
    echo      It looks like you copied the valve folder INTO the valve folder,
    echo      so it ended up at valve\valve. Move everything from valve\valve
    echo      up one level so that valve\halflife.wad exists, then run this again.
    goto :fail
)
if exist "valve\Half-Life\valve\halflife.wad" (
    echo      It looks like you copied the whole Half-Life folder in here.
    echo      Only the CONTENTS of Half-Life\valve belong in this valve folder.
    goto :fail
)
echo      This tool can't ship Valve's files, you have to bring your own copy.
echo      If you have Half-Life on Steam, the folder you want is usually:
echo.
echo          C:\Program Files (x86)\Steam\steamapps\common\Half-Life\valve
echo.
echo      (In Steam: right-click Half-Life, Manage, Browse local files.)
echo      Copy everything INSIDE that valve folder into the empty valve folder
echo      next to this script, so that valve\halflife.wad exists.
goto :fail

:have_valve
if not exist "valve\liblist.gam" (
    echo  [!] valve\halflife.wad is there but valve\liblist.gam isn't.
    echo      The copy looks incomplete, copy the whole valve folder again.
    goto :fail
)
if not exist "valve\maps\c1a0.bsp" (
    echo  [!] valve\maps\c1a0.bsp is missing. The copy looks incomplete,
    echo      copy the whole valve folder again.
    goto :fail
)
echo  [ok] Half-Life game files found.

rem --- Python 3 ----------------------------------------------------------------
set "PY="
py -3 -c "import sys; sys.exit(0 if sys.version_info >= (3, 8) else 1)" >nul 2>&1 && set "PY=py -3"
if not defined PY (
    python -c "import sys; sys.exit(0 if sys.version_info >= (3, 8) else 1)" >nul 2>&1 && set "PY=python"
)
if not defined PY (
    echo  [!] Python 3.8 or newer is needed to build the disc and I couldn't find it.
    echo.
    echo      1. Get it from https://www.python.org/downloads/
    echo      2. In the installer, tick "Add python.exe to PATH" before you click Install.
    echo      3. Close this window and run BuildISO.bat again.
    goto :fail
)
echo  [ok] Python found.

rem --- Pillow (menu background, title logo, disc banner) -----------------------
%PY% -c "import PIL" >nul 2>&1
if not errorlevel 1 goto :have_pillow
echo.
echo  [?] One more thing: the Pillow image library isn't installed. It's needed to
echo      make the menu background and to shrink the HALF-LIFE title logo so the
echo      menu fits in the GameCube's memory.
echo.
choice /c YN /m "     Install it now with pip"
if errorlevel 2 (
    echo.
    echo      No problem. You can install it yourself with:  %PY% -m pip install pillow
    goto :fail
)
%PY% -m pip install --user --disable-pip-version-check pillow
%PY% -c "import PIL" >nul 2>&1
if errorlevel 1 (
    echo.
    echo  [!] Pillow still can't be loaded. Try running this in a command prompt:
    echo          %PY% -m pip install pillow
    goto :fail
)
:have_pillow
echo  [ok] Pillow found.
echo.

if /i "%MODE%"=="sd" goto :build_sd

rem --- build the disc image ------------------------------------------------------
echo  Building %OUT_ISO% ... this takes a few minutes the first time
echo  (every file is compressed once, later builds reuse that work).
echo.
%PY% "tools\mk_gc_iso.py" --dol "boot.dol" --apploader "tools\apploader.bin" --valve "valve" --out "%OUT_ISO%" --order "tools\iso_order.txt" --work "%WORK%"
if errorlevel 1 (
    echo.
    echo  [!] Building the disc image failed, see the messages above.
    echo      Most of the time this is a full drive: you need about 1 GB free
    echo      here and on the drive that holds %TEMP%.
    goto :fail
)
echo.
echo  ==========================================================
echo   Done!  %CD%\%OUT_ISO%
echo  ==========================================================
echo.
echo   - Dolphin: File, Open, and pick the ISO.
echo   - Real GameCube: copy it to your SD card or ODE like any other game
echo     and boot it with Swiss, GC Loader, etc.
echo   - Put an SD card in Slot A / SD2SP2 if you want your saves to survive
echo     a power-off, see the README.
echo.
echo   The ISO contains Valve's game files. Keep it for yourself, please
echo   don't upload or share it.
echo.
goto :end

:build_sd
echo  Writing an SD card folder to %OUT_SD%\hl ...
echo.
%PY% "tools\mk_gc_iso.py" --dol "boot.dol" --valve "valve" --sd-out "%OUT_SD%" --work "%WORK%"
if errorlevel 1 (
    echo.
    echo  [!] Writing the SD card folder failed, see the messages above.
    goto :fail
)
copy /y "boot.dol" "%OUT_SD%\hl\boot.dol" >nul
echo.
echo  ==========================================================
echo   Done!  %CD%\%OUT_SD%
echo  ==========================================================
echo.
echo   Copy the "hl" folder inside %OUT_SD% to the root of your SD card,
echo   so you end up with SD:\hl\valve\... and SD:\hl\boot.dol.
echo   Then launch hl\boot.dol from Swiss.
echo.
goto :end

:missing_tools
echo  [!] The tools folder is missing or incomplete.
echo      Extract the whole release zip again and run BuildISO.bat from there.
goto :fail

:fail
echo.
echo  Nothing was built.
echo.
pause
exit /b 1

:end
pause
exit /b 0
