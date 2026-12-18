#!/usr/bin/env python3
"""
Run build_gc/boot.dol in Dolphin for a fixed time, then close it and print the
interesting OSReport lines from Logs/dolphin.log.

  python scripts_gc/dolphin_run.py --seconds 8
"""
import argparse
import glob
import os
import re
import subprocess
import time

ap = argparse.ArgumentParser()
ap.add_argument("--dolphin", default="dolphin/Dolphin.exe")
ap.add_argument("--user-dir", default="build_gc/dolphin_test")
ap.add_argument("--dol", default="build_gc/boot.dol")
ap.add_argument("--boot", help="boot this file instead of --dol (an .iso goes through the disc apploader, and the IPL when the config enables it)")
ap.add_argument("--seconds", type=float, default=15.0, help="capped at 15 s")
ap.add_argument("--all", action="store_true", help="print every OSReport line")
ap.add_argument("--until", help="stop early once an OSReport line contains this text")
args = ap.parse_args()

user = os.path.abspath(args.user_dir)
log = os.path.join(user, "Logs", "dolphin.log")
frames = os.path.join(user, "Dump", "Frames")
if os.path.exists(log):
    os.remove(log)
for f in glob.glob(os.path.join(frames, "*")):
    os.remove(f)

# launch hidden (same STARTUPINFO as Start-Process -WindowStyle Hidden)
si = subprocess.STARTUPINFO()
si.dwFlags |= subprocess.STARTF_USESHOWWINDOW
si.wShowWindow = 0  # SW_HIDE
proc = subprocess.Popen([os.path.abspath(args.dolphin), "-u", user, "-b", "-e", os.path.abspath(args.boot or args.dol)],
                        startupinfo=si, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
t0 = time.time()
def log_has(text):
    try:
        with open(log, encoding="utf-8", errors="replace") as f:
            return text in f.read()
    except OSError:
        return False

# hard wall-clock cap: Dolphin never lives longer than HARD_LIMIT seconds
HARD_LIMIT = 15.0
deadline = t0 + min(args.seconds, HARD_LIMIT)
while time.time() < deadline and proc.poll() is None:
    time.sleep(0.25)
    if args.until and log_has(args.until):
        deadline = min(deadline, time.time() + 2.0)  # let a few more frames run
        args.until = None

if proc.poll() is None:
    # force-kill the whole tree immediately; never wait on a polite close
    subprocess.run(["taskkill", "/F", "/T", "/PID", str(proc.pid)], capture_output=True)
    try:
        proc.wait(timeout=3)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait(timeout=3)
still = subprocess.run(["tasklist", "/FI", f"PID eq {proc.pid}", "/NH"], capture_output=True, text=True).stdout
if "Dolphin" in still:
    print(f"WARNING: Dolphin PID {proc.pid} still alive")
print(f"Dolphin exited (code {proc.returncode}) after {time.time() - t0:.1f}s")

noise = re.compile(r"allocated at|bytes real\)|Unknown command|^\s*$")
lines = []
if os.path.exists(log):
    with open(log, encoding="utf-8", errors="replace") as f:
        for line in f:
            m = re.search(r"N\[OSREPORT(?:_HLE)?\]: ?(.*)", line)
            if m:
                if args.all or not noise.search(m.group(1)):
                    lines.append(m.group(1).rstrip())
            elif re.search(r"\b(DSI|ISI|exception|Invalid read|Invalid write|PanicAlert)\b", line, re.I):
                lines.append("[DOLPHIN] " + line.strip())
print("\n".join(lines))
pngs = sorted(glob.glob(os.path.join(frames, "*.png")))
print(f"--- {len(lines)} log lines, {len(pngs)} dumped frames" + (f", last: {pngs[-1]}" if pngs else ""))
