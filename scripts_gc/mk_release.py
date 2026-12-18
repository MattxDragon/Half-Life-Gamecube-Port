#!/usr/bin/env python3
"""Pack release.zip: what a player needs to build their own disc.

    boot.dol            the game (build it first: make -f Makefile.gamecube)
    BuildISO.bat        checks the valve folder and Python, then builds the ISO
    README.txt
    valve/              empty: the player copies their Half-Life files in here
    tools/              mk_gc_iso.py, apploader.bin, iso_order.txt

Usage: python scripts_gc/mk_release.py [--out build_gc/release.zip]
"""
import argparse
import os
import time
import zipfile

ROOT = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))


def crlf(path):
    # .bat and .txt files must have Windows line endings, whatever git did to them
    with open(path, "rb") as f:
        data = f.read().replace(b"\r\n", b"\n")
    return data.replace(b"\n", b"\r\n")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default=os.path.join(ROOT, "build_gc", "release.zip"))
    ap.add_argument("--dol", default=os.path.join(ROOT, "build_gc", "boot.dol"))
    ap.add_argument("--apploader", default=os.path.join(ROOT, "build_gc", "apploader.bin"))
    args = ap.parse_args()

    for p in (args.dol, args.apploader):
        if not os.path.isfile(p):
            raise SystemExit(f"{p} not found: build first (make -f Makefile.gamecube)")

    stamp = time.localtime()[:6]
    files = [
        ("boot.dol", open(args.dol, "rb").read()),
        ("BuildISO.bat", crlf(os.path.join(ROOT, "release", "BuildISO.bat"))),
        ("README.txt", crlf(os.path.join(ROOT, "release", "README.txt"))),
        ("tools/mk_gc_iso.py", open(os.path.join(ROOT, "scripts_gc", "mk_gc_iso.py"), "rb").read()),
        ("tools/iso_order.txt", open(os.path.join(ROOT, "scripts_gc", "iso_order.txt"), "rb").read()),
        ("tools/apploader.bin", open(args.apploader, "rb").read()),
    ]

    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
    with zipfile.ZipFile(args.out, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as z:
        d = zipfile.ZipInfo("valve/", stamp)  # empty folder entry
        d.external_attr = 0o40755 << 16 | 0x10
        z.writestr(d, b"")
        for name, data in files:
            z.writestr(zipfile.ZipInfo(name, stamp), data, zipfile.ZIP_DEFLATED)
    print(f"Wrote {args.out} ({os.path.getsize(args.out) / 1048576:.2f} MB)")


if __name__ == "__main__":
    main()
