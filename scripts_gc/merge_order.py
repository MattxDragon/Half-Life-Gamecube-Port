"""Build scripts_gc/iso_order.txt from -gc_filelog captures (open_<map>.txt) of every map.

Usage: python scripts_gc/merge_order.py scripts_gc/iso_order.txt valve
Files every map shares (player, weapons, common sounds, WAD directories) go first, up to
#hot-end (kept in the ARAM disc cache); then each map's files in story order, at the
place where they are first opened, so a level load streams instead of seeking.
"""
import os, re, sys

sp = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "build_gc", "gc_openlogs")
out, valve = sys.argv[1], sys.argv[2]
gcz = os.path.join(os.path.dirname(os.path.abspath(out)), "..", "build_gc", "gcz")
maps = sorted(f[5:-4] for f in os.listdir(sp) if f.startswith("open_") and f.endswith(".txt"))
seen, s, per = [], set(), {}
for m in maps:
    fs = []
    for l in open(os.path.join(sp, f"open_{m}.txt"), encoding="utf-8-sig", errors="ignore"):
        mm = re.search(r"\[GC-OPEN\] dvd:/hl/valve/(.+?)\s*$", l)
        if mm:
            fs.append(mm.group(1).lower())
    if m == "c0a0":
        fs.append("models/scientist01.mdl")  # ride-time sequence group
    per[m] = set(fs)
    for f in fs:
        if f not in s:
            s.add(f)
            seen.append(f)


def disc_size(f):
    """bytes the file takes on disc: its GCZ copy when the ISO builder made one"""
    p = os.path.join(valve, f)
    n = os.path.getsize(p)
    z = os.path.join(gcz, f + ".gcz")
    if os.path.exists(z) and os.path.getsize(z) <= n * 0.9:
        n = os.path.getsize(z)
    return n


need = max(6, int(len(maps) * 0.4))
cnt = {f: sum(1 for m in maps if f in per[m]) for f in seen}
cand = [f for f in seen if cnt[f] >= need and not f.endswith((".bsp", ".mp3")) and os.path.exists(os.path.join(valve, f))]
cand = [f for f in cand if not (f.endswith(".wad") and os.path.getsize(os.path.join(valve, f)) > 2 * 1048576)]
cand.sort(key=lambda f: -cnt[f])
pick, tot = set(), 0
for f in cand:
    n = disc_size(f)
    if f.endswith(".wad"):
        n = min(n, 65536)  # only the lump directory is read
    if tot + n <= int(6.0 * 1048576):
        pick.add(f)
        tot += n
hot = [f for f in seen if f in pick]  # keep open order inside the hot range
rest = [f for f in seen if f not in pick]
open(out, "w", newline="\n").write(
    f"# file open order for mk_gc_iso.py --order (-gc_filelog captures of {len(maps)} maps)\n"
    "# files most maps open come first, up to #hot-end\n" + "\n".join(hot) + "\n#hot-end\n" + "\n".join(rest) + "\n")
print(len(maps), "maps;", len(hot), "hot", round(tot / 1048576, 2), "MB on disc;", len(rest), "rest")
