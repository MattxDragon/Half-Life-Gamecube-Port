# Half-Life for the Nintendo GameCube

<p align="center">
  <img src="docs/cover.png" alt="Half-Life GameCube Cover Art" width="280">
</p>

---

This is a port of the original Half-Life (1998) campaign to the Nintendo GameCube. It runs on a real console and in Dolphin.

It's built on [Xash3D FWGS](https://github.com/FWGS/xash3d-fwgs), the open-source GoldSrc-compatible engine, and [hlsdk-portable](https://github.com/FWGS/hlsdk-portable), the open version of Valve's game code. Everything is compiled into one `boot.dol` with devkitPPC and libogc. The engine renders the game in software on the GameCube's CPU and hands the finished frame to the GPU to display.

This port was developed with heavy assistance from AI coding tools (for porting glue, memory optimization passes, and debugging), with all code reviewed, tested, and tuned by hand in Dolphin and on hardware.

**No game files are included.** You need your own copy of Half-Life; the Steam version works. This repo and the release zip contain only code and tools. You provide the `valve` folder.

---

## What works

- The whole single-player campaign, from the tram ride to the ending. Save and load work, including quicksave and quickload on the D-pad.
- Level changes work, including the seamless ones (tram, elevators, doors between maps).
- Music (the mp3 soundtrack), sound effects, voices and sentences are all in.
- The original menu, using the Steam version's background and the animated HALF-LIFE logo.
- Full-resolution world textures. Weapons and characters are full-resolution as far as memory allows.
- Coloured lighting with a brightness curve tuned for a CRT. The PC values looked muddy on a real TV.
- NTSC and PAL. The game uses whatever video mode your console prefers, so 480p works if your setup supports it.

## What doesn't (yet)

- **Multiplayer.** There's no networking at all.
- **Expansions and mods.** Opposing Force, Blue Shift and the HD model pack aren't supported. It's `valve` only.
- **Intro videos** don't play. The menu comes straight up.
- **Real hardware** has had less testing than Dolphin. If something breaks on your console, please open an issue and say what you're booting it with (Swiss, GC Loader, PicoBoot and so on). That helps a lot.

## Performance

In Dolphin, most areas run between 35 and 55 fps. The heaviest place I've measured is the start of Surface Tension (`c2a5`), at about 36 fps. Level changes take 5 to 12 seconds depending on the map.

The game renders at 400×300 and is scaled up to fill the TV. It's a software renderer on a 486 MHz PowerPC, so it won't look like the PC version at 1080p. It does look a lot better than you'd expect.

---

## Getting it running

### What you need

- Half-Life (the Steam version is easiest).
- The `release.zip` from the [Releases](../../releases) page.
- To build the disc image: Windows with **Python 3.8+** ([python.org](https://www.python.org/downloads/), and tick "Add python.exe to PATH" in the installer).
- To play on a console: some way to boot homebrew or backups, such as Swiss, GC Loader, PicoBoot or an SD2SP2.
- For saves that survive a power-off: an SD card adapter (SD2SP2, or an SD Gecko in slot A).

### Step 1: Unzip and add your game files

Unzip `release.zip` somewhere with about 1.5 GB free. You'll get this:

```
boot.dol
BuildISO.bat
valve\          <- empty, your game files go here
tools\          <- the disc builder, leave it alone
README.txt
```

Find your Half-Life install. On Steam, right-click Half-Life, then choose **Manage → Browse local files**. Open the `valve` folder in there, select everything inside it, and copy it all into the empty `valve` folder from the zip.

Copy the **contents** of the folder, not the folder itself. When you're done, `valve\halflife.wad` should exist. If you end up with `valve\valve\...`, it's one level too deep, and the script will tell you so.

### Step 2a: Build a disc image (recommended)

Double-click **`BuildISO.bat`**.

The script checks your game files and checks for Python. If the Pillow image library is missing, it offers to install it; it needs Pillow to make the menu background and shrink the title logo. Then it builds `HalfLife_GC.iso` next to itself.

The first build takes a few minutes, because every file gets compressed for the disc. Later builds reuse that work and go much faster.

If anything is missing, the script tells you exactly what and stops without building anything.

Once you have the ISO:

- **Dolphin:** File → Open → `HalfLife_GC.iso`.
- **Console:** put it wherever your loader expects games (Swiss on an SD card, GC Loader, and so on) and boot it like any other disc.

### Step 2b: Run it from an SD card instead (no ISO)

Some people would rather launch a DOL from Swiss and keep everything loose on the SD card. For that, run this from a command prompt in the unzipped folder:

```
BuildISO.bat /sd
```

This writes an `SD_Card\hl` folder. It holds your game files with the menu background and the shrunk title logo already in place, plus a copy of `boot.dol`. Copy that `hl` folder to the root of your SD card, so you have `SD:\hl\valve\...` and `SD:\hl\boot.dol`, then launch `hl\boot.dol` from Swiss.

Please don't copy the raw Steam `valve` folder straight onto the card. The menu expects the prepared logo files, and without them it uses about 4 MB more memory than it should.

To be upfront: the disc image is the route I test the most. SD booting is supported, but it has had fewer hours on it.

### Saves

The game looks for a writable SD card at startup, on SD2SP2, SD Gecko in slot A or B, or a FAT device.

- If you booted the **disc image**, saves go to `SD:\hl\save\valve\save\`.
- If you booted **from the SD card**, saves go to `SD:\hl\valve\save\`.
- If there's **no SD card at all**, the game still runs, but saves live in RAM and disappear when you turn the console off. Quicksaves are still useful within a session.

Your settings (`config.cfg`) are kept on the card too, one folder up from the saves.

---

## Controls

| Button | In game | In menus |
|---|---|---|
| Left stick | Move / strafe | Navigate |
| C-stick | Look | — |
| R | Fire | — |
| L | Alt fire | — |
| A | Jump | Select |
| B | Crouch | Back |
| X | Reload | — |
| Y | Use (doors, buttons, scientists) | — |
| Z | Flashlight | — |
| D-pad up / down | Next / previous weapon | Navigate |
| D-pad left | Quicksave | Navigate |
| D-pad right | Quickload | Navigate |
| Start | Pause menu | Back |

The C-stick has a small dead zone and a curve, so slow movements are precise and a full push turns fast.

---

## Building from source

You only need this if you want to change the code. The release zip has a ready-made `boot.dol`.

### Requirements

- [devkitPro](https://devkitpro.org/wiki/Getting_Started) with the `gamecube-dev` group installed (devkitPPC, libogc, libfat).
- Python 3.8+ (with Pillow if you want to build ISOs).
- `make`. On Windows, devkitPro's MSYS2 shell works, and so does Git Bash with devkitPro's tools on `PATH`.

### Build

```sh
make -f Makefile.gamecube -j8
```

That gives you `build_gc/boot.dol` and `build_gc/apploader.bin` (the tiny open-source apploader the disc boots through).

To make a disc image from your own `valve` folder:

```sh
python scripts_gc/mk_gc_iso.py --dol build_gc/boot.dol --apploader build_gc/apploader.bin \
       --valve path/to/valve --out build_gc/hl_gc.iso
```

To pack a release zip the same way as the one on the Releases page:

```sh
python scripts_gc/mk_release.py
```

### Useful switches

The engine reads an optional command line from `hl/xash_args.txt` on the disc or SD card, which is handy for testing. For example, `+map c1a1` drops you straight into a map. To bake one into a test ISO, use `mk_gc_iso.py --args-file`.

`scripts_gc/gc_test.ps1` is the script I use for testing in Dolphin. It builds, packs a test ISO with a command line, runs Dolphin hidden for a few seconds and filters the log. You'll need to point `scripts_gc/dolphin_test_config.py` at your own Dolphin install.

### Repo layout

| Path | What it is |
|---|---|
| `xash3d-fwgs/` | The engine, with the GameCube platform layer in `engine/platform/gamecube/`. Only the parts and libraries this build uses are included. |
| `hlsdk-portable/` | Half-Life's game and client code (server `dlls/`, client `cl_dll/`). |
| `Makefile.gamecube` | The whole build: one static DOL with the engine, renderer, menu, client and server linked together. |
| `scripts_gc/` | Disc builder, apploader, export table generator, test scripts. |
| `release/` | `BuildISO.bat` and the README that go into the release zip. |
| `docs/DEVLOG.md` | My running notes from the port: what broke, why, what fixed it, with measurements. |

Both engine trees are based on upstream FWGS. xash3d-fwgs is from commit `3372bec` (Dec 2026) and hlsdk-portable from `b562490` (Nov 2026). Most GameCube-specific changes are behind `#if XASH_GAMECUBE` or `#if defined( GEKKO )`, so they're easy to find with a search.

---

## How it fits in 24 MB

The GameCube has 24 MB of main RAM plus 16 MB of slower ARAM. The PC version of Half-Life wanted 32 MB back in 1998 and uses a lot more today. Getting it to fit took most of the work. Here are the highlights; the gory details are in [`docs/DEVLOG.md`](docs/DEVLOG.md).

- **Textures are stored as 8-bit indices into shared palettes**, the same format the WAD files use. That's half the size of 16-bit texels. World textures are full resolution. Weapon and character skins get a per-map memory budget, so the gun in your hand stays sharp.
- **ARAM does the heavy lifting.** It holds a 9 MB read cache for the disc and all the sound samples. Main RAM only keeps what has to be there.
- **The software renderer's surface cache is sized per map** from whatever memory is left after loading. On roomy maps you get a bigger cache, and the frame rate is noticeably smoother when you turn around quickly.
- **Every level change restarts the engine fresh.** It carries the save state across, then boots clean with the next map. That sounds drastic, but it stops memory fragmentation from building up over a long play session. Before this, after enough level changes the heap got so chopped up that a big model or texture couldn't find a home, and the game would crash with an out-of-memory error.
- **Disc reads are laid out in load order and compressed per file.** That matters a lot on a drive that does about 2 MB/s and hates seeking.

---

## Credits

- **Valve**, for Half-Life and for releasing the SDK.
- **The FWGS team and Xash3D contributors** (a1batross, mittorn and many others), and **Unkle Mike** for the original Xash3D. Without their engine this port wouldn't exist.
- **devkitPro / libogc**, for the toolchain and libraries that make GameCube homebrew possible.
- **The Dolphin team.** Most of this was debugged in Dolphin, and its accuracy made that possible.
- The authors of mpg123, bzip2 and miniz, which are bundled.
- **AI assistance** was used throughout development to help write the GameCube platform layer, work through the 24 MB memory constraints, and debug issues. (Opus 5.5)

## License

- The engine (`xash3d-fwgs/`) and my GameCube port code are under the **GNU GPL v3**; see [`LICENSE`](LICENSE). The menu (`3rdparty/mainui`) is GPL v2 or later. The bundled libraries keep their own licenses: mpg123 is LGPL 2.1, bzip2 is BSD-style, miniz is public domain (Unlicense), and MultiEmulator is MIT. Their license texts are next to their code.
- The game code (`hlsdk-portable/`) is under the **Half-Life 1 SDK license** from Valve; see [`hlsdk-portable/LICENSE`](hlsdk-portable/LICENSE). Among other things, it means **no commercial use**.
- Half-Life's game data (maps, models, sounds, textures, everything in `valve/`) belongs to Valve and isn't part of this project. **Please don't share ISOs you've built**, because they contain those files.

This is a fan project. It isn't affiliated with or endorsed by Valve or Nintendo. "Half-Life" is a trademark of Valve Corporation, and "GameCube" is a trademark of Nintendo.
