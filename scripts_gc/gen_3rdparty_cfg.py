#!/usr/bin/env python3
"""
Generate generated config headers for third-party libraries bundled in xash3d-fwgs
(bzip2/bz_version.h and mpg123/config.h) into build_gc/gen_inc/.
"""

import argparse
import os
import re
from pathlib import Path

MPG123_CONFIG = {
    "PORTABLE_API": 1,
    "IEEE_FLOAT": 1,
    "GAPLESS": 1,
    "FRAME_INDEX": 1,
    "INDEX_SIZE": 1000,
    "USE_NEW_HUFFTABLE": 1,
    "NO_LAYER1": 1,
    "NO_LAYER2": 1,
    "NO_8BIT": 1,
    "NO_32BIT": 1,
    "NO_REAL": 1,
    "NO_SYNTH32": 1,
    "NO_NTOM": 1,
    "NO_DOWNSAMPLE": 1,
    "NO_EQUALIZER": 1,
    "NO_ICY": 1,
    "NO_STRING": 1,
    "NO_ID3V2": 1,
    "NO_MOREINFO": 1,
    "NO_WARNING": 1,
    "NO_ERRORMSG": 1,
    "NO_ERETURN": 1,
    "HAVE_STRERROR": 1,
    "HAVE_SYS_TYPES_H": 1,
    "HAVE_UNISTD_H": ("XASH_POSIX", 1),
    "HAVE_STRTOK_R": ("XASH_POSIX", 1),
    "HAVE_STRTOK_S": ("XASH_WIN32", 1),
    "WORDS_BIGENDIAN": ("XASH_BIG_ENDIAN", 1),
}

UNDEF_RE = re.compile(r"^(\s*)#(\s*)undef\s+(\w+)\s*$")


def gen_mpg123_config(src_path: Path, dst_path: Path) -> None:
    lines = src_path.read_text(encoding="utf-8").splitlines(True)
    out = ['#include "build.h"\n']
    for line in lines:
        m = UNDEF_RE.match(line)
        if not m:
            out.append(line)
            continue
        indent, space, name = m.groups()
        if name not in MPG123_CONFIG:
            out.append(f"{indent}/* #{space}undef {name} */\n")
            continue
        val = MPG123_CONFIG[name]
        if isinstance(val, tuple):
            out.append(f"#if {val[0]}\n#define {name} {val[1]}\n#endif\n")
        else:
            out.append(f"{indent}#{space}define {name} {val}\n")
    dst_path.parent.mkdir(parents=True, exist_ok=True)
    dst_path.write_text("".join(out), encoding="utf-8")


def gen_bzip2_version(src_path: Path, dst_path: Path) -> None:
    text = src_path.read_text(encoding="utf-8").replace("@BZ_VERSION@", "1.1.0-fwgs")
    dst_path.parent.mkdir(parents=True, exist_ok=True)
    dst_path.write_text(text, encoding="utf-8")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--root", default="xash3d-fwgs")
    ap.add_argument("--out", default="build_gc/gen_inc")
    args = ap.parse_args()

    root = Path(args.root)
    out = Path(args.out)
    gen_bzip2_version(
        root / "3rdparty/bzip2/bzip2/bz_version.h.in",
        out / "bzip2/bz_version.h",
    )
    gen_mpg123_config(
        root / "3rdparty/mpg123/mpg123/src/config.h.in",
        out / "mpg123/config.h",
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
