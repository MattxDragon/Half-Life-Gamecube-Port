#!/usr/bin/env python3
"""
Configure the portable Dolphin user dir (build_gc/dolphin_test) for silent,
headless-ish GameCube test runs of build_gc/boot.dol:
  - no audio, no panic/confirm dialogs
  - OSReport (printf/SYS_Report) written to Logs/dolphin.log
  - hl_gc.iso inserted as the default disc so boot.dol finds dvd:/hl/valve
  - optional PNG frame dumping (Dump/Frames) to verify real video output

Note: Dolphin has no GameCube SD-adapter emulation (only Wii SD), so game data
reaches the DOL through the virtual DVD, not sd:/.
"""
import argparse
import configparser
import os

ap = argparse.ArgumentParser()
ap.add_argument("--user-dir", default="build_gc/dolphin_test")
ap.add_argument("--iso", default="build_gc/hl_gc.iso")
ap.add_argument("--dump-frames", action="store_true")
ap.add_argument("--bigmem", action="store_true", help="64 MB MEM1 (measurement builds only)")
ap.add_argument("--bios", help="IPL.bin to boot through (copied into the test profile as GC/USA/IPL.bin); default skips the IPL")
ap.add_argument("--normal", action="store_true",
                help="restore regular play settings: audio on, visible window, dialogs, real-time speed, no dumps/log file")
args = ap.parse_args()

cfg_dir = os.path.join(args.user_dir, "Config")
os.makedirs(cfg_dir, exist_ok=True)
open(os.path.join(args.user_dir, "portable.txt"), "a").close()


def update(name, values):
    path = os.path.join(cfg_dir, name)
    cp = configparser.ConfigParser(interpolation=None, strict=False)
    cp.optionxform = str
    if os.path.exists(path):
        try:
            cp.read(path, encoding="utf-8")
        except configparser.Error:
            # a Dolphin killed mid-write can leave a zero-filled file: start it afresh
            cp = configparser.ConfigParser(interpolation=None, strict=False)
            cp.optionxform = str
    for section, kv in values.items():
        if not cp.has_section(section):
            cp.add_section(section)
        for k, v in kv.items():
            cp.set(section, k, v)
    with open(path, "w", encoding="utf-8") as f:
        cp.write(f, space_around_delimiters=True)


if args.normal:
    update("Dolphin.ini", {
        "Core": {"DefaultISO": os.path.abspath(args.iso), "SkipIPL": "True", "EmulationSpeed": "1.00000000",
                 "RAMOverrideEnable": "False", "MEM1Size": "0x01800000"},
        "DSP": {"Backend": "Cubeb", "Volume": "100"},
        "Interface": {"UsePanicHandlers": "True", "ConfirmStop": "True", "PauseOnFocusLost": "False",
                      "ShowActiveTitle": "True"},
        "Display": {"RenderToMain": "True", "RenderWindowXPos": "-1", "RenderWindowYPos": "-1",
                    "RenderWindowWidth": "640", "RenderWindowHeight": "528", "Fullscreen": "False"},
        "Movie": {"DumpFrames": "False", "DumpFramesSilent": "False"},
    })
    update("Logger.ini", {"Options": {"WriteToFile": "False", "WriteToConsole": "False",
                                      "WriteToWindow": "False", "Verbosity": "2"},
                          "Logs": {"OSREPORT": "True", "OSREPORT_HLE": "True", "DVDINTERFACE": "False"}})
    update("GFX.ini", {"Settings": {"DumpFramesAsImages": "False"}})
    print("Dolphin normal play config written to", cfg_dir)
    raise SystemExit(0)

dump = "True" if args.dump_frames else "False"
ipl_copy = os.path.join(args.user_dir, "GC", "USA", "IPL.bin")
if args.bios:
    import shutil
    os.makedirs(os.path.dirname(ipl_copy), exist_ok=True)
    shutil.copyfile(args.bios, ipl_copy)
elif os.path.isfile(ipl_copy):
    os.remove(ipl_copy)  # never leave a BIOS copy in the test profile
update("Dolphin.ini", {
    "Core": {
        "DefaultISO": os.path.abspath(args.iso),
        "SkipIPL": "False" if args.bios else "True",
        "EmulationSpeed": "0.00000000",  # unthrottled: tests finish sooner
        "RAMOverrideEnable": "True" if args.bigmem else "False",
        "MEM1Size": "0x04000000" if args.bigmem else "0x01800000",
    },
    "DSP": {"Backend": "No Audio Output", "Volume": "0"},
    "Interface": {"UsePanicHandlers": "False", "ConfirmStop": "False",
                  "PauseOnFocusLost": "False", "ShowActiveTitle": "False"},
    # keep the render window off-screen and separate from the (hidden) main window
    "Display": {"RenderToMain": "False", "RenderWindowXPos": "-32000", "RenderWindowYPos": "-32000",
                "RenderWindowWidth": "640", "RenderWindowHeight": "528", "Fullscreen": "False"},
    "Analytics": {"Enabled": "False", "PermissionAsked": "True"},
    "AutoUpdate": {"UpdateTrack": ""},
    "Movie": {"DumpFrames": dump, "DumpFramesSilent": "True"},
})
update("Logger.ini", {
    "Options": {
        "WriteToFile": "True",
        "WriteToConsole": "False",
        "WriteToWindow": "False",
        "Verbosity": "2",
    },
    "Logs": {"OSREPORT": "True", "OSREPORT_HLE": "True"},
})
update("GFX.ini", {"Settings": {"DumpFramesAsImages": dump}})
print("Dolphin test config written to", cfg_dir)
