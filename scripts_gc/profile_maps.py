"""Capture -gc_filelog open order for every single-player map (Dolphin, hidden, 15 s cap each).

Builds the test ISO once with a fixed-size args file, then patches those bytes per map.
Writes build_gc/gc_openlogs/open_<map>.txt; then run merge_order.py. Run from the repo root.
"""
import os, re, subprocess, sys

SP = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "build_gc", "gc_openlogs")
os.makedirs(SP, exist_ok=True)
ISO = "build_gc/hl_gc_test.iso"
ARGS = "build_gc/xash_args_test.txt"
PAD = 512


def args_bytes(m):
    s = f"+map {m} -gc_filelog".encode("ascii")
    return s + b" " * (PAD - len(s) - 1) + b"\n"


maps = sorted(os.path.splitext(f)[0] for f in os.listdir("valve/maps")
              if re.match(r"^c\d+a\d+[a-z]?\.bsp$", f.lower()))
maps = [m for m in maps if not os.path.exists(os.path.join(SP, f"open_{m}.txt"))]
print(len(maps), "maps to profile", flush=True)

open(ARGS, "wb").write(args_bytes(maps[0] if maps else "c0a0"))
subprocess.run([sys.executable, "scripts_gc/mk_gc_iso.py", "--dol", "build_gc/boot.dol", "--apploader", "build_gc/apploader.bin",
                "--valve", "valve", "--out", ISO, "--args-file", ARGS], check=True, capture_output=True)
sector = None
for line in open(ISO + ".map", encoding="utf-8"):
    a, n, p = line.split(" ", 2)
    if p.strip().replace("\\", "/").endswith("xash_args_test.txt"):
        sector = int(a)
assert sector is not None
subprocess.run([sys.executable, "scripts_gc/dolphin_test_config.py", "--iso", ISO], check=True, capture_output=True)

for m in maps:
    with open(ISO, "r+b") as f:
        f.seek(sector * 2048)
        f.write(args_bytes(m))
    r = subprocess.run([sys.executable, "scripts_gc/dolphin_run.py", "--seconds", "15", "--until", f"in game: {m}", "--boot", ISO],
                       capture_output=True, text=True, errors="ignore")
    lines = [l for l in r.stdout.splitlines() if "[GC-OPEN]" in l]
    done = any(f"in game: {m}" in l for l in r.stdout.splitlines())
    open(os.path.join(SP, f"open_{m}.txt"), "w", encoding="utf-8").write("\n".join(lines) + "\n")
    print(m, len(lines), "opens", "in game" if done else "(not in game within 15 s)", flush=True)
print("done", flush=True)
