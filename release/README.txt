HALF-LIFE FOR THE NINTENDO GAMECUBE
===================================

Quick start
-----------

1. Copy your Half-Life game files into the empty "valve" folder.

   On Steam: right-click Half-Life > Manage > Browse local files, open the
   "valve" folder there, select EVERYTHING inside it and copy it into the
   "valve" folder next to this file. When you're done, valve\halflife.wad
   should exist (not valve\valve\halflife.wad).

2. Double-click BuildISO.bat.

   It checks your files, checks that Python 3 is installed (get it from
   python.org and tick "Add python.exe to PATH" if you don't have it), offers
   to install the Pillow library if it's missing, and then builds
   HalfLife_GC.iso right here. The first build takes a few minutes.

3. Play it in Dolphin, or put the ISO on your SD card / ODE and boot it with
   Swiss, GC Loader, etc.

Prefer running boot.dol off an SD card instead of using an ISO? Open a command
prompt in this folder and run:   BuildISO.bat /sd
Then copy the "hl" folder from SD_Card to the root of your SD card and launch
hl\boot.dol from Swiss.

Saves need an SD card (SD2SP2 or SD Gecko). Without one the game still runs,
but saves only last until you turn the console off.

Controls
--------

  Left stick  move              R  fire          A  jump
  C-stick     look              L  alt fire      B  crouch
  D-pad up/down     weapons     Z  flashlight    X  reload
  D-pad left/right  quicksave / quickload        Y  use
  Start       menu

Please don't share the ISO you build: it contains Valve's game files.

Source code, more help and bug reports: see the GitHub page this came from.
