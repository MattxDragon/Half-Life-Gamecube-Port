# Half-Life (`xash3d-fwgs` + `hlsdk-portable`) Nintendo GameCube Port Blueprint

Target toolchain: `devkitPPC` / `libogc` (`powerpc-eabi-gcc`, `powerpc-eabi-g++`, `powerpc-eabi-ld`, `powerpc-eabi-objcopy`, `elf2dol`).  
Target flags: `-mogc -mcpu=750 -meabi -mhard-float` (32-bit PowerPC Gekko, big-endian, hardware FPU).

---

## 1. Engine Entry & Platform Hooks (`xash3d-fwgs`)

### Main Loop & Initialization
* **Entry point:** `main(int argc, char **argv)` in `xash3d-fwgs/engine/common/launcher.c:43-57` (compiled when `XASH_ENABLE_MAIN=1`). Calls `Host_Main(szArgc, szArgv, XASH_GAMEDIR, 0, Sys_ChangeGame)`.
* **Host initialization:** `Host_Main` (`xash3d-fwgs/engine/common/host.c:1190-1373`) calls `Host_InitCommon` (`host.c:1043-1169`), which initializes:
  1. `Memory_Init()` (`host.c:1054`) and `host.mempool = Mem_AllocPool("Zone Engine")` (`host.c:1056`)
  2. `Platform_Init(...)` (`host.c:1123`, `engine/platform/platform.h:195-230`) — add `#elif XASH_GAMECUBE` -> `GameCube_Init()` (for `VIDEO_Init`, `PAD_Init`, `fatInitDefault`, `ASND_Init`/`AUDIO_Init`, etc.)
  3. `FS_Init()` (`host.c:1124`)
  4. `SV_Init()`, `CL_Init()` (`host.c:1265-1266`)
* **Main loop:** `while (host.status != HOST_CRASHED)` in `Host_Main` (`host.c:1365-1370`) computing `double newtime = Platform_DoubleTime()` and calling `COM_Frame(newtime - oldtime)`.
* **Shutdown:** `Host_ShutdownWithReason` (`host.c:1386-1433`) calls `Platform_Shutdown()` (`platform.h:232-259`).

### System Memory Allocation
* **Zone / Pool allocator:** `Memory_Init()` (`xash3d-fwgs/engine/common/zone.c:719-726`) resets `poolchain` and `poolcount`. `_Mem_AllocPool` / `Mem_AllocPool` (`engine/common/common.h:377, 398-399`) allocates pools backed by `Q_malloc` / `Q_free` / `Q_realloc` (`zone.c:50-52` -> `malloc`/`free`/`realloc`, or `SWAP_Malloc`/`SWAP_Free` when `XASH_CUSTOM_SWAP` is defined at `zone.c:27-48`).
* **Low-RAM tuning (24 MB MEM1):** Define `XASH_LOW_MEMORY=1` (or `2`) in `engine/common/common.h:122-131` to reduce `MAX_STATIC_ENTITIES` (`3096` -> `128` or `32`) and `MAX_DECALS` (`512` -> `256`).

### Filesystem I/O
* **Engine side:** `FS_Init()` (`xash3d-fwgs/engine/common/filesystem_engine.c:357-419`) calls:
  * `FS_DetermineRootDirectory` (`filesystem_engine.c:264-329`) — uses `XASH3D_BASEDIR` env or `getcwd()` (`filesystem_engine.c:323`). On GameCube, set `cwd` / rootdir to SD/DVD mount (e.g. `sd:/hl/` or `fat:/hl/`).
  * `FS_LoadProgs()` (`filesystem_engine.c:230-262`) — loads `filesystem_stdio` and resolves `GetFSAPI` and `CreateInterface`.
  * `g_fsapi.SetCurrentDirectory(rootdir)` and `g_fsapi.InitStdio(true, rootdir, host.default_gamedir, gamedir, rodir)` (`filesystem_engine.c:391-393`).
* **Filesystem module:** `FS_InitStdio` (`xash3d-fwgs/filesystem/searchpath.c:598-654`) mounts `valve/` and `*.pak`/`*.wad` via standard C/POSIX stdio (`filesystem/io.c`, `filesystem/dir.c`, `filesystem/sys.c`). Requires `libfat` + devoptab (`fopen`, `fread`, `fseek`, `opendir`, `stat`).

### Audio DMA / Mixing
* **Initialization & loading:** `CL_Init()` calls `S_Init()` (`xash3d-fwgs/engine/client/cl_main.c:4121`, `engine/client/sound/s_main.c:1980-2037`), which allocates `sndpool`, calls `SNDDMA_Init()`, and calls `S_InitSounds()`. Sound assets are loaded on demand by `S_LoadSound(sfx_t *sfx)` (`engine/client/sound/s_load.c:102-140`) -> `FS_LoadSound` (`engine/client/soundlib/snd_main.c:57`).
* **Platform DMA contract (`engine/platform/platform.h:533-537`):** Implement in a new `s_gamecube.c` (modeled on `engine/platform/sdl2/s_sdl2.c:75-230` and `engine/platform/stub/s_stub.c:46-94`):
  * `qboolean SNDDMA_Init(void)`: populate `snd.format.speed` (e.g. `32000` or `48000` / `SOUND_DMA_SPEED`), `snd.format.channels = 2`, `snd.format.width = 2` (16-bit signed), `snd.samples`, `snd.samplepos = 0`, `snd.buffer = Mem_Calloc(sndpool, snd.samples * 2)`, `snd.initialized = true`, and start `libogc` `AUDIO_Init` / `AUDIO_RegisterDMACallback`.
  * `void SNDDMA_BeginPainting(void)` / `void SNDDMA_Submit(void)`: called around `S_WriteLinearBlastStereo16` in `S_TransferPaintBuffer` (`engine/client/sound/s_mix.c:506-535`) to lock/unlock and flush/invalidate DCache (`DCFlushRange`) for the DMA ring buffer.
  * `void SNDDMA_Shutdown(void)` & `void SNDDMA_Activate(qboolean active)`.

### Input Polling
* **Per-frame polling:** `Host_InputFrame()` (`xash3d-fwgs/engine/client/input/input.c:703-708`) -> `IN_Commands()` (`input.c:671-694`) -> `IN_CollectInput()` (`input.c:593-619`) -> `Platform_MouseMove`, `Joy_FinalizeMove`, `Touch_GetMove`. When `clgame.dllFuncs.pfnLookEvent` is not used, `IN_EngineAppendMove()` (`input.c:644-669`) applies analog axes via `IN_JoyAppendMove()`.
* **Button / key events:** GameCube `PAD_ScanPads()` / `PAD_ButtonsHeld(0)` maps buttons to `engine/keydefs.h` keycodes and calls `Key_Event(int key, int down)` (`xash3d-fwgs/engine/client/input/in_keys.c:738`, declared in `engine/client/client.h:1266`), which routes to `clgame.dllFuncs.pfnKey_Event` (`in_keys.c:763`).

### Software Renderer Framebuffer Output (`ref_soft`)
* **Renderer init:** `R_Init()` (`xash3d-fwgs/ref/soft/r_main.c:1317-1382`) calls `gEngfuncs.R_Init_Video(REF_SOFTWARE)` (`engine/client/dll_int/ref_common.c:306-318` -> platform `R_Init_Video` at `platform.h:497`, see `engine/platform/dos/vid_dos.c:52-114` for minimal software-only setup), then `R_InitBlit(false)` (`xash3d-fwgs/ref/soft/r_glblit.c:514-538`).
* **Platform blit hooks (`engine/platform/platform.h:508-510`, wired via `ref_common.c:418-419`):**
  * `qboolean SW_CreateBuffer(int width, int height, uint *stride, uint *bpp, uint *r, uint *g, uint *b)`: called by `R_AllocScreen()` (`r_glblit.c:562-564`). Set `bpp = 2` (RGB565) or `bpp = 4` (RGBA8888) and matching masks/stride.
  * `void *SW_LockBuffer(void)` / `void SW_UnlockBuffer(void)`: called by `R_BlitScreen()` (`r_glblit.c:581-711`), which converts 8-bit `vid.buffer` through `vid.screen` (16bpp) or `vid.screen32` (32bpp). `SW_UnlockBuffer` converts/copies to GameCube XFB (YUY2/YUV422 via GX or CPU) or renders as a `GX_TF_RGB565` / `GX_TF_RGBA8` textured quad and calls `VIDEO_SetNextFramebuffer` + `VIDEO_Flush`.

---

## 2. Static Linking Glue (`xash3d-fwgs` + `hlsdk-portable`)

### Mechanism (`XASH_LIB == LIB_STATIC`)
* Define `XASH_LIB=3` (`LIB_STATIC`, `xash3d-fwgs/common/backends.h:61`) and `XASH_INTERNAL_GAMELIBS`.
* `xash3d-fwgs/engine/platform/misc/lib_static.c:19-75` replaces `dlopen`/`LoadLibrary` with lookups in `libs[]` (included from `"generated_library_tables.h"` at `lib_static.c:27`):
  * `COM_LoadLibrary(dllname, ...)` (`lib_static.c:41-44`) -> returns `table_t *` for `"filesystem_stdio"`, `"ref_soft"`, `"client"`, `"hl"` (or `"server"`), `"menu"`.
  * `COM_GetProcAddress(hInstance, name)` (`lib_static.c:51-54`) and `COM_FunctionFromName(hInstance, pName)` (`lib_static.c:61-64`) -> linear search in that module's `table_t` export table.

### Required Entry Points per Module
1. **`filesystem_stdio`** (`xash3d-fwgs/engine/common/filesystem_engine.c:238-259`):
   * `GetFSAPI` (`xash3d-fwgs/filesystem/dll.c:229`, `filesystem/exports.txt:1`)
   * `CreateInterface` (`xash3d-fwgs/filesystem/VFileSystem009.cpp`)
2. **`ref_soft`** (`xash3d-fwgs/engine/client/dll_int/ref_common.c:565`):
   * `GetRefAPI` (`xash3d-fwgs/ref/common/ref_context.c:60`)
3. **`client` (`hlsdk-portable/cl_dll/`)** (`xash3d-fwgs/engine/client/dll_int/cl_game.c:4076-4134`):
   * `CL_LoadProgs` checks `"GetClientAPI"`, then `"F"` (secured DLLs, `cl_game.c:4083-4088`), and otherwise resolves all 38 entries in `cdll_exports[]` (`cl_game.c:66-105`) plus optional entries in `cdll_new_exports[]` (`cl_game.c:108-121`).
   * `hlsdk-portable/cl_dll/` does not define `GetClientAPI` or `F`; it exports the individual `DLLEXPORT` functions directly:
     * `cl_dll/cdll_int.cpp:61-75`: `Initialize`, `HUD_VidInit`, `HUD_Init`, `HUD_Redraw`, `HUD_UpdateClientData`, `HUD_Reset`, `HUD_PlayerMove`, `HUD_PlayerMoveInit`, `HUD_PlayerMoveTexture`, `HUD_ConnectionlessPacket`, `HUD_GetHullBounds`, `HUD_Frame`, `HUD_VoiceStatus`, `HUD_DirectorMessage`, `HUD_MobilityInterface`
     * `cl_dll/entity.cpp:31-38`, `cl_dll/input.cpp:35-38`, `cl_dll/input_mouse.cpp:19-54`, `cl_dll/in_camera.cpp:38-40`, `cl_dll/demo.cpp:31`, `cl_dll/tri.cpp:22-23`, `cl_dll/view.cpp:45`, `cl_dll/hl/hl_weapons.cpp:1034` (`HUD_PostRunCmd`), `cl_dll/GameStudioModelRenderer.cpp:100` (`HUD_GetStudioModelInterface`), `cl_dll/vgui_SpectatorPanel.cpp:32` (`HUD_ChatInputPosition`).
4. **`server` (`hlsdk-portable/dlls/`)** (`xash3d-fwgs/engine/server/sv_game.c:5243-5315`):
   * `GetEntityAPI` (`hlsdk-portable/dlls/cbase.cpp:106`)
   * `GetEntityAPI2` (`hlsdk-portable/dlls/cbase.cpp:117`)
   * `GiveFnptrsToDll` (`hlsdk-portable/dlls/h_export.cpp:52`)
   * `Server_GetPhysicsInterface` (`hlsdk-portable/dlls/cbase.cpp:130`, optional)
   * `GetNewDLLFunctions` (optional; not defined in `hlsdk-portable/dlls/`)
   * **All `LINK_ENTITY_TO_CLASS` entity functions** (`hlsdk-portable/dlls/util.h:110` defines `extern "C" EXPORT void mapClassName(entvars_t *pev)`): `SV_CreateEntity` resolves entity classnames at runtime via `COM_FunctionFromName_SR` (`engine/server/sv_game.c:3548`, `engine/common/lib_common.c:41`) -> `COM_FunctionFromName` (`lib_static.c:61`). Every `LINK_ENTITY_TO_CLASS` symbol in `dlls/*.cpp` must be listed in `lib_server_exports[]`.
5. **`menu` (`gameui`)** (`xash3d-fwgs/engine/client/dll_int/cl_gameui.c:1394`):
   * `GetMenuAPI` (either link `3rdparty/mainui` or provide a minimal stub returning `false` if launching straight into a map/console).

### Avoiding Duplicate Global Symbol Collisions
* `hlsdk-portable/cl_dll/wscript:45-64, 79-83` and `hlsdk-portable/dlls/wscript:25-37` both compile `pm_shared/*.c`, `public/safe_snprintf.c`, `external/openbsd/strlcpy.c`, `strlcat.c`, and both define `enginefuncs_t g_engfuncs;` and `globalvars_t *gpGlobals;` (`cl_dll/hl/hl_baseentity.cpp:37-38` vs `dlls/h_export.cpp:29-30`).
* **Solution (matches `xash3d-fwgs/scripts/waifulib/xshlib.py:33-59, 83-115`):**
  1. Compile each module (`filesystem_stdio`, `ref_soft`, `client`, `server`) with its `link_helper.c` defining `table_t lib_<name>_exports[]`.
  2. Partial-link each module into a relocatable object: `powerpc-eabi-ld -r -o <name>.unstripped.o <objs...>`.
  3. Strip all global symbols except the single export table: `powerpc-eabi-objcopy -G lib_<name>_exports <name>.unstripped.o <name>.o`.
  4. Link `<name>.o` into the final `.elf` alongside the engine objects and `generated_library_tables.h`.

---

## 3. Endianness & Alignment

* **Compiler/header detection:** `xash3d-fwgs/3rdparty/library_suffix/include/build.h:174-202, 222-226` and `hlsdk-portable/public/build.h:169-189` automatically set `XASH_BIG_ENDIAN=1` (via `__BIG_ENDIAN__` / `__BYTE_ORDER__ == __ORDER_BIG_ENDIAN__`) and `XASH_PPC=1` (via `__PPC__` / `__powerpc__`) on `powerpc-eabi-gcc`.
* **Swap macros:**
  * `xash3d-fwgs/common/xash3d_types.h:270-305`: `Swap16`, `Swap32`, `LittleLong`, `LittleShort`, `LittleLongSW`, `LittleShortSW`, `LittleFloat` (`SwapFloat` in `public/xash3d_mathlib.h:359-364`), `HostFourCC`, `UnalignedShort`.
  * `xash3d-fwgs/public/swaplib.h:22-148`: declarative struct-swapper (`le_struct_begin`, `le_struct_field`, `le_struct_array`, `le_struct_swap`, `le_array_swap`), active when `!XASH_LITTLE_ENDIAN`.
  * `hlsdk-portable/common/byteswap.h:7-104`: C++ templates `LittleToHost`, `LittleToHostSW`, `ULittleToHost`, `ULittleToHostSW`.
* **Asset format coverage:**
  * **`.bsp`:** `xash3d-fwgs/engine/common/mod_bmodel.c` (`mlumpinfo_t` `LUMP_SWAP`/`LUMP_SWAP32` at lines `191-206`, `le_struct_begin` tables at lines `208-345`, `Mod_LoadTextures` at lines `3157-3173`, `IDDELUXEMAPHEADER`/`IDEXTRAHEADER`/`IDBSPXHEADER` at lines `2111, 4028, 4165`).
  * **`.mdl`:** `xash3d-fwgs/engine/common/mod_studio.c` (`le_struct_begin` tables at lines `62-203`, `Mod_LoadStudioModel` at lines `991-1078`, `Mod_SwapStudioSeqGroupAnims`) and `xash3d-fwgs/engine/common/model.c:618-639` (sequence group `.mdl` files).
  * **`.wad`:** `xash3d-fwgs/filesystem/wad.c:302-359` (`header.ident`, `numlumps`, `infotableofs`, `srclumps[i].filepos/disksize/size`) and `xash3d-fwgs/engine/common/imagelib/img_wad.c:24-54, 798, 847`.
  * **`.wav`:** `xash3d-fwgs/engine/client/soundlib/snd_wav.c:36-60, 85-278, 334, 437-506` (`GetLittleShort`, `GetLittleLong`, `LittleShort`, `LittleLong` for headers and 16-bit PCM samples).
* **Alignment:** `swaplib.h:38-58` (`swap_field_`) swaps byte-by-byte, and `UnalignedShort` (`xash3d_types.h:300-305`) / `ULittleToHost` (`byteswap.h:50-85`) use `memcpy`, avoiding unaligned trap issues.

---

## 4. Build System & `Makefile.gamecube` Plan

### Upstream Build Configuration
* **`xash3d-fwgs` (Waf):**
  * `public` (`public/wscript:143-159`): `public/*.c` (excluding `public/tests/*.c`).
  * `engine` (`engine/wscript:189-346`): `common/*.c`, `common/imagelib/*.c`, `common/soundlib/*.c`, `server/*.c`, `common/http/*.c`, `client/**/*.c`, `platform/misc/lib_static.c`, plus new `platform/gamecube/*.c` (`sys_gamecube.c`, `vid_gamecube.c`, `s_gamecube.c`, `in_gamecube.c`). Includes: `engine`, `engine/common`, `engine/common/imagelib`, `engine/server`, `engine/client`, `engine/client/vgui`, `engine/common/soundlib`, `engine/platform`, `common`, `public`, `pm_shared`, `filesystem`, `3rdparty/library_suffix/include`.
  * `ref_soft` (`ref/soft/wscript:16-30` + `ref/common/wscript:20-28`): `ref/soft/*.c` + `ref/common/*.c` with `-DREF_DLL=1`.
  * `filesystem_stdio` (`filesystem/wscript:34-47`): `filesystem/*.c`, `filesystem/*.cpp` (excluding `filesystem/tests/*`) with `-fno-exceptions`.
* **`hlsdk-portable` (Waf / CMake):**
  * `client` (`cl_dll/wscript:23-65`): `cl_dll/**/*.cpp` (excluding `GameStudioModelRenderer_Sample.cpp`), `game_shared/*.cpp` (excluding `voice_*.cpp`), `pm_shared/*.c`, `public/safe_snprintf.c`, and the 15 shared weapon `.cpp` files in `dlls/` (`crossbow.cpp`..`tripmine.cpp`), with `-DCLIENT_DLL=1`.
  * `server` (`dlls/wscript:22-46`): `dlls/**/*.cpp` (excluding `mpstubb.cpp`, `stats.cpp`, `Wxdebug.cpp`), `pm_shared/*.c`, `public/safe_snprintf.c`, `game_shared/voice_gamemgr.cpp`.

### Standalone `Makefile.gamecube` Architecture
1. **Toolchain & Flags:**
   * `CC = powerpc-eabi-gcc`, `CXX = powerpc-eabi-g++`, `LD = powerpc-eabi-ld`, `OBJCOPY = powerpc-eabi-objcopy`
   * `MACHDEP = -mogc -mcpu=750 -meabi -mhard-float`
   * Common defines: `-DXASH_GAMECUBE=1 -DXASH_BIG_ENDIAN=1 -DXASH_LIB=3 -DXASH_INTERNAL_GAMELIBS=1 -DXASH_ENABLE_MAIN=1 -DXASH_LOW_MEMORY=1 -DXASH_GAMEDIR=\"valve\"`
   * `libogc` includes/libs: `-I$(DEVKITPRO)/libogc/include -L$(DEVKITPRO)/libogc/lib/cube -lfat -logc -lm` (plus `zlib` / `miniz` from `3rdparty/miniz` or `devkitPPC` portlibs).
2. **Per-module relocatable objects:**
   * Build `filesystem_stdio.o`, `ref_soft.o`, `client.o`, `server.o` via `ld -r` + `objcopy -G lib_<name>_exports` (auto-generating `lib_server_exports` from `LINK_ENTITY_TO_CLASS` occurrences in `hlsdk-portable/dlls/*.cpp`).
3. **Final binary:**
   * Link `engine` + `public` + `filesystem_stdio.o` + `ref_soft.o` + `client.o` + `server.o` with `powerpc-eabi-g++ $(MACHDEP)` -> `xash_gc.elf` -> `elf2dol xash_gc.elf boot.dol`.


---

## Status & Testing (2026-12-06)

### Black screen: fixed
* Cause: a leftover "TEMPORARY GC CAMPAIGN VERIFICATION HOOK" in `Host_Main` (`host.c`) queued `map t0a0` 20 frames after boot. The map load ran MEM1 out of memory, `Sys_Error` shut the host down, and the screen stayed black. The hook is removed. The engine now boots to the interactive main menu and stays there.
* Cold DOL boot (Dolphin `-e boot.dol`, Swiss/SD loaders): the drive answered every read with "medium changed / motor stopped". `GC_TryMountDVD` now runs `DVD_Reset(DVD_RESETSOFT)`, then `DVD_ReadDiskID`, then the PVD read, each with a timeout. `DVD_Mount` is avoided because its drive-unlock step never completes under Dolphin.
* ARAM DVD read cache (3 MB, 96 x 32 KB LRU) in `sys_gamecube.c`. libiso9660 caches only one sector run, so menu precache was re-seeking two directory extents for every file lookup.
* `vid_gamecube.c`: explicit position matrix (z = -50) so the quad never lands on the near plane, texture-only TEV (no colour channel), `GX_CopyDisp` then `GX_DrawDone` before the flip, and `VIDEO_SetBlack(FALSE)` on the first presented frame.
* Verified in Dolphin frame dumps: the main menu renders correctly at 400x300, upscaled to the 640x480 XFB.

### Command line
GameCube DOLs get no argv. `GameCube_GetArgv` (called from `launcher.c`) reads extra arguments from `sd:/hl/xash_args.txt`, `fat:/hl/xash_args.txt` or `dvd:/hl/xash_args.txt`. `mk_gc_iso.py --args-file FILE` places that file on the disc.

### Dolphin test harness
* `scripts_gc/dolphin_test_config.py`: portable user dir `build_gc/dolphin_test`. The test profile has no audio, no panic/confirm dialogs, an off-screen render window, OSReport written to `Logs/dolphin.log`, `DefaultISO = build_gc/hl_gc.iso`, and optional `--dump-frames` / `--bigmem` (64 MB MEM1 for measuring only). `--normal` restores regular play settings: Cubeb audio at volume 100, an on-screen window, dialogs, real-time speed, and no dumps or log file.
* `scripts_gc/dolphin_run.py`: launches Dolphin hidden (`SW_HIDE`), with a **hard 15 s wall-clock cap** after which the process tree is force-killed (`taskkill /F /T`). It also stops early on `--until TEXT`.
* `scripts_gc/gc_test.ps1 -Map "c1a0" [-MemTrace] [-BigMem] [-Dump]`: builds, writes `+map ...` into a test ISO, configures, runs, and prints the `[MEM]` report. The `[MEM] in game: <map>` line is printed 30 frames after the client goes active.
* This Dolphin build has **no GameCube SD adapter emulation** (only Wii SD), so under Dolphin the game data comes from the virtual DVD (`dvd:/hl/valve`). On hardware, `sd:/hl/valve` via SD Gecko / SD2SP2 is probed first.
* Tests boot `boot.dol` directly by default, which skips both the IPL and the disc apploader. `gc_test.ps1 -Disc` boots the test ISO instead, and `-Bios <IPL.bin>` boots it through the real IPL. The BIOS is copied into the test profile for the run and removed by the next run without `-Bios`.

### Disc boot through the IPL
`hl_gc.iso` is a hybrid image: a GCM boot area (header with `0xC2339F3D` at 0x1C, bi2, apploader at 0x2440, FST at 0x3000, `opening.bnr` at 0x4000, `boot.dol` at 0x20000) plus ISO9660/Joliet from 0x8000 for `valve/`. The apploader is `scripts_gc/apploader.c`, built by the Makefile into `build_gc/apploader.bin`. Its IPL (BS2) requirements:
* Nothing may be written at 0x81300000+, where BS2 runs. The DOL header used to be DMA'd there, which overwrote the running IPL.
* BS2 zeroes low memory first. After `main()` returns 0, it reads the country code from the bi2 pointed to by `0x800000F4` (a USA IPL requires 1). It then loads `opening.bnr` through the FST at `0x80000038`/`0x8000003C`. If either is missing, it shows "The disc could not be read". The apploader now loads the boot header, bi2 and FST into its own space at 0x812xxxxx and sets those pointers.
* Checked in Dolphin with a USA IPL: the intro plays, then the Half-Life main menu appears within 8 s (silent, hidden). The skip-IPL disc boot also still reaches the menu.

### MEM1 work (24 MB)
Crashes fixed on the way to "in game":
* **freevgui on big-endian**: the TGA header and `DataInputStream` multi-byte reads were taken in host order, so every VGUI font failed to load and `Font::impl` stayed NULL (ISI at PC 0). The reads now swap to little-endian, and a failed bitmap font falls back to the stub font.
* **ref_soft stack overflow into .bss**: `R_EdgeDrawing` and `R_DrawBrushModel` kept about 290 KB of `ledges`/`lsurfs` on the stack, and `R_ScanEdges` another 96 KB of `basespans`. libogc's main stack is 128 KB (`s_mainStack`) and sits right above .bss, so each world frame overwrote client statics (VGUI `staticApp` vptr, so the next paint ISI'd at PC 0). On GC these buffers are now static (3000 edges / 1000 surfs / 3000 spans).
* `iso_gamecube.c` replaces libiso9660, which leaked about 18 MB through repeated `read_direntry` calls.
* `gen_exports.py` comment stripping fixed (multi_manager and env_render had been missing).

Memory reductions (all `XASH_GAMECUBE` / `GEKKO` only):
| Change | Saving |
|---|---|
| `HISTORY_MAX` 64 -> 8 (engine + hlsdk `cl_entity.h`, layouts must match) | ~1.7 KB per client entity / tempent |
| `max_edicts` 1200 -> 512 (c2a5 peaks at 301, c1a0 at 208) | ~2.2 KB per edict (client + server + baseline) |
| `MAX_LIGHTSTYLES` 256 -> 64 (GoldSrc limit) | 2 x 248 KB .bss (`cl`, `sv`) |
| `MAX_MODELS` 1024 -> 512, `MAX_RESOURCES` 1024 -> 768, `MAX_SFX` 2048 -> 1024 | ~420 KB .bss |
| `MAX_PHYSENTS` 600 -> 300 (engine + hlsdk `pm_defs.h`) | 2 x 150 KB .bss |
| ref_soft renders straight into the GX source buffer (in-place palette blit) | 234 KB |
| VGUI bitmap fonts kept at 1 bit per pixel (lossless) | ~380 KB |
| `mextrasurf_t` GL-only fields dropped (144 -> 112 B) | 32 B per BSP face |
| Sky faces follow `r_picmip` (sampler is resolution independent) | ~570 KB |
| `r_leafkeys` 32K entries, unused `r_warpbuffer` dropped, `MAXWIDTH/HEIGHT` 640x480 | ~290 KB .bss |
| Case-insensitive directory cache disabled (dvd: and FAT are already case-insensitive) | ~690 KB FileSystem pool |
| Particles 4096 -> 2048, tempents 192 -> 128, surface cache 768 -> 640 KB | ~420 KB |
| ref_soft builds mips 1-3 only for world `*.mip` textures (only the surface cache reads them; studio skins, sprites, 2D pics, sky and water use level 0) | ~650 KB on c2a5 |
| Lightmaps stored as one uint16 r+g+b sum per sample (the only readers, `R_BuildLightMap` and `GetEntityIllum`, use just the sum; bit-identical) | 1/3 of lightdata, ~190 KB on c2a5 |
| Loopback packets in per-message heap buffers instead of 8 fixed `NET_MAX_MESSAGE` slots | 256 KB .bss |
| XFB 400 px wide (= render width), VI scaler stretches it to the full line | 225 KB |

Checks:
* ARAM audio: `S_LoadSound` DMAs the PCM to ARAM, then `FS_FreeSound` frees the MEM1 copy, leaving only a `wavdata_t` header with `aram_addr`. If ARAM is full, the ARAM slot is freed and the sound stays in MEM1.
* `r_picmip` defaults to 1 on GC (`r_main.c`) and now also applies to sky faces.
* Changelevel: `Mod_PurgeStudioCache` frees the old world BSP, and on GC now also calls `Mod_FreeUnused()` *before* the next BSP is parsed. Previously that only happened after the new precache list was registered.
* `max_edicts` 512 is the main risk: an `ED_Alloc: no free edicts` Host_Error would show up on an unusually entity-heavy map. Raise it in `defaults.h` if one appears.

Results (24 MB build, Dolphin, hidden):
* Heap capacity of the 24 MB build is now about 15.6 MB. It was about 13.9 MB. After boot: 3.7 MB used, 11.5 MB left.
Lossless pass (no picmip / resolution change; frame dumps match pixel for pixel apart from timing-dependent text):
* **c1a0: passes.** In game: 12.1 MB used, **3.41 MB MEM1 free** (2760 KB arena + 734 KB in-heap), 208 of 512 edicts. No Host_Error, DSI or ISI.
* **c2a5: passes.** It used to run out of memory in `R_SetupSky`. In game it now uses 13.8 MB, with **1.73 MB MEM1 free** (1452 KB arena + 323 KB in-heap), 301 of 512 edicts. No errors.
* Still under the 2 MB goal on c2a5, by ~275 KB. The remaining lossless options cost speed rather than picture: surface cache 640 -> 512 KB (128 KB, more cache rebuilds) and GX FIFO 64 -> 32 KB (32 KB). Lossy options remain `r_picmip 2` and 320x240.
* Changelevel flush: implemented, but not yet exercised at runtime. `+map c1a0 +changelevel c1a1` on the disc command line never ran the changelevel.

* `nodes.cpp` handles big-endian `.nod` files (`LittleToHost` + `Byteswap*` on load/save). This was checked by reading the code only.
* Known cosmetic issue: ref_soft prints `leading edge overflow : -2147483648` on some frames (a NaN edge, caught by the existing bounds check).

## Real-hardware fixes (first physical GameCube run)

* **c0a0 -> c0a0a changelevel freeze was out-of-memory, not a save/DSI fault.** Loading `tride/c0a0_tr_dest.wav` (823 KB, 8-bit mono 22 kHz) found no contiguous block (3.5 MB free, fragmented). `S_GC_StreamWAVToARAM` (`s_load.c`) now streams plain 8/16-bit PCM WAVs of 256 KB or more to ARAM in 32 KB pieces (8-bit unsigned -> signed, 16-bit LE -> BE), so no big MEM1 block is needed. Anything else (ADPCM, cue/smpl loops, odd rates) takes the stock path. Verified in hidden Dolphin: `+map c0a0 ... +changelevel c0a0a` reaches "in game: c0a0a".
* **Brightness:** `GX_SetDispCopyGamma(GX_GM_1_7)` in `vid_gamecube.c`; `brightness` defaults to 1.5 on GC (`gamma.c`). `gamma` stays at the engine default 2.5 (higher = brighter; 2.2 would be darker). Both cvars are archived, so a stale `config.cfg` on the SD overrides them: delete it after updating.
* **SD menu:** not reproducible in Dolphin. The ISO build injects `gfx/shell/splash.bmp`; a hand-copied `sd:/hl/valve` has none and shows a plain background. Copy `build_gc/gc_menu_splash.bmp` to `sd:/hl/valve/gfx/shell/splash.bmp`. To capture a log on hardware, put `-log` in `sd:/hl/xash_args.txt` (writes `engine.log` in the write dir).
* **iso_gamecube.c / DVD:** already libogc-only (`DVD_ReadPrio`, 32-byte-aligned bounce buffer); no direct DI register access, so no change.
* **Rainbow seam sparkles:** span drawers already clamp endpoints to [0,bbextents]; no out-of-bounds reads found, cause not identified.

### Swiss / disc-boot storage rules
* A game root only counts if `<root>/valve/halflife.wad` exists (pak0.pak / liblist.gam no longer qualify), so an empty `sd:/hl/valve` can never shadow `dvd:/valve`. Probe order: sd, fat, carda, cardb, gcsd2 (`:/hl`), then `dvd:/hl`, the bare devices, `dvd:`.
* The writability test no longer creates `<root>/valve`; it writes `<root>/.gc_rw_test`. `valve/` (and `valve/save`, `config.cfg`) appear only on the first real write. Writes go to `sd:/hl/valve/...` (RamFS `ram:/hl` when no SD).
* `GC_TryMountDVD`: if low memory holds our disc ID `GHLX` (set by BS2 or Swiss), the PVD is read with a plain `DVD_ReadPrio` and the drive is not reset. Otherwise the old reset + ReadDiskID path runs. In Dolphin the ID is never set, so only the old path is exercised there.
* No raw DI register access exists in `engine/platform/gamecube`; all disc reads use `DVD_ReadPrio` with 32-byte aligned bounce buffers.

### Swiss .iso boot hardening (second pass)
* Fatal errors: `Platform_MessageBox` used to log only to OSReport; the following `exit()` went straight back to Swiss, which looked like a silent crash and reboot. `GC_Video_ShowFatal` (`vid_gamecube.c`) now prints title and message on the TV with the libogc console in the existing XFB and waits for A/START/RESET. libogc's own exception handler already waits for RESET/Z (`reload_timer` defaults to -1 in libogc 3.1 `default_panic.o`), so CPU exceptions show a register dump.
* MEM1 top: constructor `GC_ReserveLoaderMemory` caps Arena1Hi at 0x81780000 (512 KB for Swiss's resident disc emulation) only when booted from the disc image (`GHLX` in low memory), and honours a lower ArenaHi (0x80000034) or simulated memory size (0x800000F0) from any loader. Measured cost: with the 512 KB cap, `c0a0 -> c0a0a` fails (`mod_studio.c:1218`, 277 KB, heap fragmented, 3.5 MB free in holes); c1a0 still runs with 2.3 MB left. SD/DOL boots keep the full 24 MB. DOL + BSS end at 0x8094F000.
* Disc reads: `GC_DVDReadSafe` in `sys_gamecube.c`. At most 32 KB per `DVD_ReadPrio`, offset rounded down to 4, length up to 32, 32-byte aligned bounce (`gc_dvd_bounce`) unless the caller's buffer is already DMA-safe. `iso_gamecube.c` only uses the injected reader and has no hardware access.
* Saves: with read-only game data (dvd:/), the write dir is `<sd>/hl/save` (engine writes `<sd>/hl/save/valve/save/*.sav`, `config.cfg`), or `ram:/hl/save` without an SD.

### Swiss: game data from the ISO file on SD
* On hardware under Swiss, `hl_gc.iso` booted but the disc could not be read ("couldn't find the valve folder"). libogc has no `DVD_Open`/FST API (that is the Nintendo SDK), and an FST mount would read the same disc bytes through the same `DVD_ReadPrio`, so the GCM FST was left as is (root + `opening.bnr`).
* Fallback: if the DVD probe fails, `GC_TryMountSDImage` searches sd/fat/carda/cardb/gcsd2 up to two folders deep for an `.iso`/`.gcm` larger than 32 MB whose header starts `GHLX01` (i.e. the image Swiss booted), and mounts it as `dvd:/` through the same ISO9660 + ARAM cache code (`GC_DVD_ReadDirect` reads the file with `lseek`/`read`). Untested: Dolphin has no GC SD adapter.
* The fatal-error screen now appends the boot diagnostics (`GC_Diag`): low-memory disc ID/ArenaHi, DVD read result and drive status, which image was found, final base/write dirs.

### Tram changelevel save buffer, brightness (hardware feedback)
* `sv_save.c`: `SAVE_HEAPSIZE` is 512 KB on GC (was 4 MB, contiguous, OOM at the c0a0 trigger_changelevel on hardware). Measured: c0a0 40 KB, c1a0 72 KB. `StoreHashTable` is now bounded by `bufferSize` (logs an error and truncates instead of writing past the buffer); the game DLL already stops at `bufferSize` ("Save/Restore overflow!"). A console `changelevel` without a landmark skips the transition save, so Dolphin tests never hit this path; `save` uses the same `SaveInit`.
* Known, not fixed: `load` of a save right after `save` on c0a0 OOMs reading the 2.18 MB BSP in one block (`filesystem/io.c:51`, 5.6 MB free but fragmented, 2.1 MB arena). Fix would be per-lump BSP loading on GC.
* Brightness: `R_BuildScreenMap` (`r_glblit.c`) applies `pow(x, 0.75)` per channel to the 16-bit output table on GC, and `GX_SetDispCopyGamma(GX_GM_2_2)`. Dolphin frame mean went 75 -> 123.
* Rainbow speckles: the colormap index is `(pix >> 3) | ((light & 0x1f00) << 5)` with light 0..31 (`R_BuildLightMap` bounds then `/2048/3`), into a 32 x 8192 table, so it cannot read out of bounds; span s/t are already clamped to `bbextents`. Cause still unknown.

### Level loads without big contiguous blocks
* Sparse BSP loading (`mod_bmodel.c`, GC): `Mod_LoadModel` reads `.bsp` as header + one allocation per lump (`Mod_GC_LoadSparseBSP`); `Mod_LoadLump` maps lump offsets through `Mod_GC_LumpPtr`; BSPX is skipped (HL maps have none). The raw lighting lump is never loaded: `Mod_LoadLighting` streams it from the file in 12 KB pieces straight into the uint16 sums. Entity, texture and visibility lumps are freed right after their loaders copy them. All remaining lumps are freed with the header buffer (`MOD_FREE_LOADBUF` in `model.c`).
* Studio models (`mod_studio.c`, GC + `XASH_LOW_MEMORY`): textures are uploaded from the (in-place swapped) file buffer and only the bytes before `texturedataindex` are copied, instead of a full-size copy that was truncated afterwards.
* Results in hidden Dolphin, disc boot: the real tram transition `c0a0 -> c0a0a` (landmark `c0a0toa`) used to fail about half the time; now passes 3/3 (0.9-1.1 MB arena left) and 2/2 with the 512 KB reserve forced (680 KB left). c1a0 save -> load passes with the reserve forced.
* MEM1 top: a lower ArenaHi/simulated size announced by the loader is used as is; otherwise disc boots (GHLX) reserve 512 KB. `-gc_noreserve` in `xash_args.txt` drops the fixed reserve. The fatal screen shows `mem top`.
* Brightness: `expo` 0.85 in `R_BuildScreenMap`. The RGB555 screenmap theory does not apply: `vid.screen` has 65536 entries indexed by the full 16-bit pixel.

## Changelevel warm reload (zero-fragmentation level changes)

Hardware died at the second tram ride (c0a0a -> c0a0b) and Dolphin reproduces it
with `-gc_noreload` (519 KB BSP lump allocation fails with ~3.5 MB free in holes).
Every level change now starts the new level on a freshly booted heap:

- `SV_ChangeLevel` (sv_save.c), GameCube only: `SV_SaveGame("gctransition")` (all level
  files + the game DLL's global state), then `GC_ReloadForChangeLevel` (sys_gamecube.c).
  A plain `changelevel` with no landmark reboots with `+map <level>` instead.
- Reload: read the running DOL's header from the boot disc / SD image (checked against
  `__sbss_start` and the entry point), stage its .data section (696 KB) in the ARAM disc
  cache region, write a handoff block (resume command + every RAM-FS file, checksummed) to
  the reserved top 1.625 MB of ARAM (0x00E60000; `GC_ARAM_Alloc` no longer hands it out),
  unmount FAT, stop audio/video, `SYS_ResetSystem(SYS_SHUTDOWN)`, DMA .data back over
  itself and jump to the entry point. Text is untouched, crt0 clears .bss, and memory above
  our arena (Swiss, 0x81780000+) is never written.
- Next boot: `GameCube_GetArgv` reads the handoff before any ARAM use and wipes its magic.
  It keeps the args file's `-options`, replaces its `+commands` with
  `+gc_resumelevel gctransition <new> <landmark> <old>`, and restores the RAM FS.
  `gc_resumelevel` extracts the save like `load` and then runs the second half of
  `SV_ChangeLevel` on the new level (SpawnServer, LoadGameState / SpawnEntities,
  LoadAdjacentEnts from the old level's file). The old level is never loaded again.
- Switches: `-gc_noreload` (old in-place behaviour), `-gc_reloadonce` (keep the first
  change of a boot in place), `-gc_testchain` (tests only: forces c0a0 -> c0a0a -> c0a0b
  -> c2a5 after 60 frames per level).
- Also: on GC, `FILE_COPY_SIZE` in filesystem/io.c is 32 KB. The 1 MB copy buffer made
  every save fail once MEM1 was fragmented.

Dolphin, `-gc_testchain +map c0a0` (one 12.5 s run): c0a0 -> c0a0a -> c0a0b -> c2a5, every
step via warm reload, with no OOM or DSI. In-game memory compared with a fresh `+map` of the
same level:
c0a0a 3766 KB free vs 3878 KB; c0a0b 2311 KB vs 2508 KB; c2a5 1390 KB vs 1483 KB (the gap
is the saves held in Dolphin's RAM FS plus carried entities). Not yet run on hardware.

## Colour tint

The RGB555 theory does not apply: `vid.screen` has 65536 entries and maps the whole
16-bit pixel. The tint came from the GC brightness curve: 6-bit green was curved and
rounded separately from 5-bit red and blue, so dark greys came out green or blue-ish.
Green is now derived from the 5-bit curve (`2*rl[g>>1] + (g&1)`), so greys stay grey
(`expo` is still 0.85). ref_soft lightmaps are monochrome, so coloured light cannot show.

## Console polish pass (after the warm reload worked on hardware)

- Frame pacing: `SW_UnlockBuffer` no longer blocks on `VIDEO_WaitVSync`. The finished frame
  goes into the EFB, and a VI post-retrace callback copies it to the single XFB at the next
  vblank. The CPU only waits when it is faster than 60 Hz. An 18-20 ms frame used to wait
  for a second vsync (hard 30 fps); now it shows at the next retrace. This needs no second
  XFB (375 KB). `GC_Video_Quiesce` unhooks the callback before a warm reload.
- Seamless warm reload: the TV stays black (VI black) from the reboot until the new level
  has drawn 3 active frames (released after 8 s if nothing loads). Console notify lines
  only draw with `-dev`. The SD image path rides in the handoff, so the new boot skips the
  DVD probe and the SD folder scan. `gctransition.sav` is deleted once extracted.
- Timing (Dolphin, emulated clock): staging 0.6 s, boot to server spawn 3.0 s, the rest is
  ordinary level loading (entity spawn ~6-8 s and client precache ~6-10 s under Dolphin's
  DVD timing). The reload's own cost is about 3.6 s plus re-reading models that an
  in-place change kept cached. `-gc_logtime` prefixes log lines with ms since main().
- NPC flicker and dark NPCs: `R_RecursiveLightPoint` (ref/common/ref_light.c) still read
  `surf->samples` as color24, but GC stores uint16 r+g+b sums, so studio lighting sampled
  garbage that changed as models walked (bright <-> near-black with purple specks). It now
  reads the sums, as `SV_RecursiveLightPoint` already did.
- Dark-area colour specks: colormap rows scaled the texel without its LSBs using floor(),
  which biased greys green, and `BLEND_LM` / the studio span OR'd the unscaled LSBs back
  (+1 on random channels of dark colours). The colormap now scales from the middle of the
  missing bit with rounding, and the LSBs are no longer OR'd.
- Menu background: one failed `splash.bmp` load used to latch the menu to a grey fill for
  the session. It now retries up to 10 times, 1 s apart. The disc's splash is now an 8-bit
  dithered BMP (120 KB of indices to decode instead of 480 KB RGBA). It is freed while a
  map runs, as before.
- Memory (Dolphin, full 24 MB): c1a0 3164 KB free; c2a5 via the reload chain 1481 KB
  (1390 KB before the .sav cleanup). With the 512 KB Swiss reserve on hardware, c2a5 would
  be about 970 KB.

## Colour, coloured lighting, LOADING continuity (2026-12-06)

- **Coloured lightmaps.** Samples were stored as one uint16 r+g+b sum, so every light was
  white and surfaces showed raw texture colour (purple tram walls, no orange lamps).
  Now one uint16 of sqrt-coded RGB565 per sample (`common/gc_lightmap.h`, same memory).
  ref_soft draws world surfaces with `R_DrawSurfaceBlock_GC` (r_surf.c): full-565 texel
  (`vid.screen`) scaled per channel by its own light row through 8 KB of tables,
  4x4 ordered dither between the 32 rows. Dynamic lights are coloured too.
- **No curve after 565 quantization.** The 0.85 screen-map power and `GX_GM_2_2` copy
  gamma (total ~x^0.39) amplified 5/6/5 rounding in the darks into red/green blotches.
  Now: HL texgamma on texels before quantizing (r_image.c), HL lightgamma over the whole
  light range (r_surf.c), a black-safe lift L(x)=3x/(x+2) on light rows, identity
  screen map, `GX_GM_1_0`. Simulated grey error in dark rows: RMS 14.3 -> 2.9.
- **LOADING through the reboot.** The XFB is carved off the top of Arena1 (fixed address,
  outside the heap). `GC_Video_ShowLoading` draws a banner into the last frame's tiles
  and presents it; the reload no longer blacks the VI; the new boot keeps that XFB
  (handoff `pad[0]`) and presents nothing until the new level has 2 active frames.
- **Faster resumes.** The disc cache uses 64 KB blocks; .data is staged at the top of its
  ARAM and the remaining block tags go through the handoff (~2.3 MB kept). A resumed
  boot skips menu activation (`GC_IsWarmReload`).

### Rainbow stripes, brightness, per-span mips (2026-12-06, later)
- Root cause of the "rainbow sprinkle" black stripes (c0a0 tram walls, out_wall8 / -0out_w3):
  with r_picmip 1, texture mips are not multiples of the 16>>mip light block, and the
  surface drawer only wrapped once per block, so it read rows/columns past the end of the
  mip (random memory = coloured specks along every texture repeat seam).
  R_DrawSurfaceBlock_GC now wraps every column (`col[]`, r_gcsoffset % r_gcsmax) and every
  row; R_DrawSurface advances soffset modulo smax on GC.
- r_image.c (GC): world textures (*.mip) go neutral grey for out_wall8 and for every texel
  with luma < 70; bright coloured texels untouched.
- r_edge.c (GC): D_SolidSurfMips picks the mip per span (8 px steps) like GL per pixel,
  instead of one mip per surface from its nearest point.
- sw_texfilt stays 0 (tried 1: it fuzzed thin dark lines into speckle).
- GC_TVCurve lift raised 0.5 -> 0.8 (mid grey 0.5 -> 0.7): tram/menus were too dark on HW.
- Not measured on HW: frame rate cost of texfilt + per-span mips.
- r_picmip texel scale: surfaces address texels on the BSP's full-size grid, but the image
  is halved, so every world texture drew at half scale (twice the repeats). R_DrawSurface
  (GC) now reads image level m - p, or stretches level 0 by p - m (r_gcsh) when the cache
  is finer than the image. Water ("!"/"*" textures) is no longer halved (turbulent spans
  assume 64x64).
- Thin dark lines (c0a0 wall grooves in -0out_w3: rows 0 and 23 are near black) are kept
  through halving/mipping: the GC mip builder (also used for r_picmip halving now, instead
  of the bilinear resampler) keeps a dark row/column pair beside a clearly brighter one.
- kRenderTransAdd brushes are cached fullbright (r_gc_fullbright), as GoldSrc draws them
  without lightmaps (c0a0 title text came out dim blue).

## Tram light colour, loading banner, load times (2026-12-06)
- Cyan lights: `img_wad.c` cleared palette index 255's alpha with a uint32 mask, which on big-endian cleared RED (white -> cyan). Now byte-wise, as is `Image_FindBestBlack`.
- The engine's black/white LOADING banner on warm reload is gone; the frozen frame already shows the game's plaque.
- Disc layout: `scripts_gc/iso_order.txt` (from `-gc_filelog` runs of c0a0..c1a0b) puts files in the order the engine opens them. Files every map opens come first, up to `#hot-end`; `mk_gc_iso.py` writes their sector range to the disc header (0x3F0, `HOT1`) and a `.map` extent list next to the ISO. Regenerate the order file when new maps are profiled.
- ARAM disc cache: 8 MB (128 x 64 KB). Hot-range blocks are evicted last, so level changes read shared models/sounds from ARAM. If a sound allocation ever fails, `GC_ARAM_Alloc` shrinks the cache to 4 MB and retries.
- First in-game frame prefetches 1 MB after the load's last map-specific read (ride-time sequence groups and sentences).
- Dolphin (emulated seconds): c0a0 cold load to renderer 17.2 s -> 9.0 s; c0a0 -> c0a0a transition 11.7 s -> 8.0 s. Remaining cost is drive throughput (BSP ~1.3 s, map-specific sounds).
- Profiling switches: `-gc_timelog` (timestamps + `[GC-LOAD]` per slow file), `-gc_filelog` (`[GC-OPEN]` order).

## Main menu, purple loading flash, transition time (2026-12-07)
- Main menu now matches the PC layout: static HALF-LIFE logo (no moving glow/blip frames; `logo.tga` pre-shrunk to 400/1024 by `mk_gc_iso.py`, unloaded once in game), New game / Load game / Options / Quit with grey descriptions on the right, darker text colours, no console button, no version string. Resume game and Save/Load game appear when a game is running. Find/Create server are left out (no network).
- Purple flash: `sw_clearcolor` 48999 is magenta in the GC pixel layout; it now defaults to 0. Frames that are 90%+ clear colour (the world not yet drawn) are not presented for up to 30 frames, so the frozen loading frame stays on screen.
- 2D art (`gfx/shell`, `resource/`) is quantised without the TV curve bias; translucent blends use full 5/6/5 maths (fixes banding on the menu art).
- Load: ARAM cache 9 MB (144 slots, at least 24 kept for non-shared blocks; ISO directory blocks count as hot). The first 768 KB of `.data` stays in ARAM across warm reloads, so a level change does not re-read it from disc. Prefetch after the first in-game frame is 256 KB.
- UI precache must stay: it creates the menu objects; skipping it leaves them NULL and no frame is presented.
- Dolphin: c0a0 -> c0a0a transition 8.0 s -> about 6.6-7 s. `-gc_misslog` prints each cache miss with its block (map blocks to files with the ISO's `.map`).
- Purple during level loads (Dolphin only): Dolphin's default "store XFB copies to texture only" keeps the picture in its texture cache and fills the XFB's RAM with purple; the cache entry was lost during the reboot. Before the reboot `GC_Video_WriteShownToXFB` converts the last presented frame (still in `gc_sw_buf` as RGB565 tiles, checked by a signature) to YUY2 in the XFB RAM, so the loading picture stays. Harmless on hardware (same picture).

## Hardware load time and frame rate, disc polish (2026-12-07)
- Menu art gets the TV curve again (it skipped it to match PC on a monitor, which made the menu too dark on a real TV); help text grey is the curve-inverse of PC's 160.
- Options menu on GC: Controls, Controller, Audio, Video, Done (no Touch / Update / untranslated GameUI_ labels). Console header and disc text say only "Half-Life"; the Swiss/IPL banner is the game's own orange HALF-LIFE wordmark (`resource/game_menu.tga`), maker "Valve", with a one-line description.
- Menus are built on first open (`ADD_MENU` in BaseMenu.h); main, gyro and server info stay eager (`ADD_MENU_EAGER`) because other code calls them directly. Saved 0.5 s per level change.
- Disc cache: blocks read while booting (until `SV_SpawnServer`) are pinned (WAD directories, gfx, fonts, palette, sentences, client resources), so a warm reload does no disc reads before the map spawns (was 1.0 s).
- GCZ: `mk_gc_iso.py` stores files >= 16 KB deflated in 32 KB sector-aligned chunks (cache `build_gc/gcz/`) when that saves 10%+; the ISO directory record's System Use field "GZ"+size tells `iso_gamecube.c`, which inflates with miniz (64 KB of buffers). 515 MB -> 308 MB disc; c0a0 -> c0a0a 8.4 s -> 4-5.6 s in Dolphin.
- Surface cache: allocated at boot (640 KB) before the map exists, then `R_GC_SizeSurfaceCache` (first `R_NewMap` of each boot, before anything is cached) regrows it into the untouched arena, keeping 1.5 MB free, up to 2 MB. In c1a0 the 640 KB cache rebuilt every visible surface every frame: 88 ms -> 31 ms per frame (Dolphin). Maps with little free MEM1 keep 640 KB.
- `gc_perf.txt` (save folder, SD only): one line per level at each level change: load time, average/worst frame, % of frames slower than 30 fps, ms per frame in server / client / screen / world / present / vsync wait / sound. Ask for it after a hardware session. The same summary goes to the Dolphin log every 300 frames (`[GC-PERF]`).
- Disc layout from `-gc_filelog` captures of every single-player map (`scripts_gc/profile_maps.py`, then `scripts_gc/merge_order.py`).

## Flat/black shapes in the world, level change stall (2026-12-07)
- Flat dark polygons over walls (c1a0 lobby, doors): a small brush entity standing on a world face (the desk buttons, model `*16`) is split against the world BSP in `R_RecursiveClipBPoly`. An edge lying in the split plane got its two ends put on opposite sides by rounding noise with equal distances, so the split point was infinite/NaN and the face covered the screen with its texture coordinates clamped (one texel = flat colour; one row of it = the thin line). Distances within 0.01 of the plane now count as on it, and a piece that crosses the plane only once is dropped instead of using a stale split point (`r_bsp.c`).
- Also fixed: `R_DrawBrushModel` (translucent brush entities) set `insubmodel` before its early returns, so when such an entity was off screen the next frame's whole world was drawn with that entity's transform; `R_EdgeDrawing` now also clears it before the world (`r_main.c`).
- Level change stall: the first `svc_clientdata` after spawn marked every sequence number since the last one as dropped, one by one, though the ring holds only `CL_UPDATE_BACKUP` frames; after a reboot that gap is the whole sequence count (1.4-2.7 s in Dolphin, growing with play time). The loop is capped at the ring size (`cl_parse.c`). c1a0e -> c1a1 8.5 s -> 7.0 s.
- Tried and dropped: per-map packs of the files a map opens that the previous map did not (one contiguous region per load). Dolphin's drive is mostly throughput-bound (~37 ms per sequential 64 KB block, ~100 ms with a seek), so the same bytes in one place saved nothing (7.2 s vs 7.0 s) and cost 125 MB of disc.
- Remaining c1a1 load (7.0 s): ~3 s disc reads (BSP 0.9 s, map models and sounds ~2 s), BSP processing 0.6 s, client resource setup ~1 s, reboot 0.5 s.
- Test helpers (server commands, harmless in play): `gc_goto <classname> [index] [dx dy dz] [yaw]` puts the player next to an entity; `gc_after_spawn <frames> <command>` runs a command once the level has run that many frames (e.g. a level change from a fully loaded map). `[GC-LOAD] model` lines now include disc time.

## Texture detail: 8-bit paletted textures (2026-12-07)

- World textures (`*.mip`, not water) are no longer halved by `r_picmip`: full resolution,
  stored as byte indices + a pixel_t palette (`image_t.gcpal`), mips 1-3 pick per 2x2 block
  the texel nearest the block average (`GL_UploadGC8`, r_image.c). The surface cache builder
  (`R_DrawSurfaceBlock_GC`) looks the palette up; same work per texel, same frame times.
- Every image with <= 256 distinct texels is stored that way (skins, sprites, 2D pics);
  decals, sky faces and water stay 16-bit (their readers take pixel_t). The polyset drawers
  read 8-bit skins (`gcskin_t`, `GCSKIN`, `r_skinpal`, r_polyse.c); a 16-bit image bound to
  them gets an 8-bit copy on first bind (`GL_GCSkinView`). r_draw.c reads 8-bit pics.
- Palettes are shared: an image appends its colours to the palette the previous image of
  its kind left open (refcounted `gcpalblk_t`). One palette per image cost ~270 KB on c2a5.
- Studio skins: full resolution for the first 320 KB over the halved size per map
  (`GC_MDL_FULLRES_EXTRA`): view models first (precached at worldspawn), w_/p_ models stay
  halved. Chosen so c2a5 keeps the free memory it had.
- `GC_SURF_RESERVE` 1.5 MB -> 1 MB (c2a5 has always played with ~1 MB free in all): the c1a0
  lobby gets a 1.23 MB surface cache again.
- Measured (Dolphin): c2a5 27.7 ms (was 27.9), c1a1 17.6 (17.6), c1a0 lobby spin 25.3 (25.3).
  c2a5 via reload: 1464 KB free (was 1518), load 12.5 s (12.3). c1a0e -> c1a1 7.3 s.
  c0a0 -> c0a0a -> c0a0b fine. World texture memory: c2a5 703 KB, c1a0 1346 KB.
- Seen in passing, not changed: HUD weapon-menu icons draw as filled orange boxes
  (identical with 16-bit sprites, so it predates this work).

## HUD weapon icons, public release packaging (2026-12-07)

- HUD weapon-select icons drew as filled orange boxes. Their dark-grey backgrounds went through
  texgamma twice (engine `#texgamma.pal`, then `gc_q5`) plus the TV lift, reaching ~40 % grey,
  and the HUD draws additively. `#HUD/` images now use a straight 8 -> 5 bit table, and texels
  below 72 in every channel become black (the 3-bit `vid.modmap` tint turned what was left pink).
- `mk_gc_iso.py`: `--work` (scratch folder, created if missing), `--sd-out` (unpacked SD card
  tree with the menu splash and shrunk logos, for boot.dol from SD).
- `scripts_gc/mk_release.py` packs `build_gc/release.zip`: boot.dol, `release/BuildISO.bat`,
  `release/README.txt`, empty `valve/`, `tools/` (mk_gc_iso.py, apploader.bin, iso_order.txt).
  BuildISO.bat checks valve/ (and the usual wrong copies), Python 3.8+, offers to pip-install
  Pillow, builds `HalfLife_GC.iso` (or `/sd`). Tested from a fresh unzip: empty valve -> clear
  error; full run 31 s, ISO identical in size to the dev pipeline, boots to the menu in Dolphin.
- `githubrepo/` is the public tree: xash3d-fwgs (engine parts + used 3rdparty only), hlsdk-portable
  (no .git, android, cmake, waf), Makefile, scripts, release/, docs/DEVLOG.md (this file),
  GPLv3 LICENSE. It builds on its own with `make -f Makefile.gamecube -j8`.
