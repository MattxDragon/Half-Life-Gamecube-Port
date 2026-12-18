#!/usr/bin/env python3
"""
Build a self-contained Nintendo GameCube Hybrid GCM + ISO9660/Joliet .iso image
containing boot.dol (with open-source apploader) and the Half-Life valve/ tree
under /hl/valve/ for Dolphin or GameCube ODE testing.
"""

import argparse
import os
import shutil
import struct
import sys

SECTOR_SIZE = 2048
DOL_DISC_OFFSET = 0x20000
MAX_DOL_SLOT = 0x800000 - DOL_DISC_OFFSET  # Reserve 0x20000..0x7FFFFF (~7.875 MB)
DATA_START_SECTOR = 0x800000 // SECTOR_SIZE  # Sector 4096 (8 MB)


def both32(v):
    return struct.pack("<II", v, v) if False else struct.pack("<I", v) + struct.pack(">I", v)


def both16(v):
    return struct.pack("<H", v) + struct.pack(">H", v)


def make_dir_record(extent_lba, data_len, is_dir, name_bytes, usize=0):
    nlen = len(name_bytes)
    pad = 1 if (nlen % 2 == 0) else 0
    # GCZ-compressed file: System Use "GZ" + big-endian uncompressed size (iso_gamecube.c)
    su = (b"GZ" + struct.pack(">I", usize)) if usize else b""
    rec_len = 33 + nlen + pad + len(su)
    if rec_len > 255:
        raise ValueError(f"Directory record too long: {rec_len}")
    date7 = bytes([126, 12, 6, 0, 0, 0, 0])  # 2026-12-06
    flags = 0x02 if is_dir else 0x00
    hdr = (
        struct.pack("<BB", rec_len, 0)
        + both32(extent_lba)
        + both32(data_len)
        + date7
        + struct.pack("<BBB", flags, 0, 0)
        + both16(1)
        + struct.pack("<B", nlen)
        + name_bytes
        + (b"\x00" * pad)
        + su
    )
    assert len(hdr) == rec_len
    return hdr


SPLASH_SIZE = (400, 300)  # the software renderer's output size on GC
LOGO_PRESCALE = 400 / 1024  # menu title art, see build_dir_tree (GC_LOGO_PRESCALE in AnimatedBanner.cpp)


def _composite_widescreen(bg_dir, Image):
    """Current Steam builds ship the menu art as resource/background/21_9_<row>_<col>_loading.tga
    (3840x1600); their 800x600 layout tiles are blank. Returns the 4:3 centre crop, or None."""
    rows = {}
    for name in os.listdir(bg_dir):
        p = name.lower().split("_")
        if len(p) == 5 and p[0] == "21" and p[1] == "9" and p[4] == "loading.tga" and p[2].isdigit() and len(p[3]) == 1:
            rows.setdefault(int(p[2]), {})[ord(p[3]) - 97] = os.path.join(bg_dir, name)
    if not rows:
        return None
    tiles = {r: {c: Image.open(f).convert("RGB") for c, f in cols.items()} for r, cols in rows.items()}
    first = tiles[min(tiles)]
    w = sum(first[c].size[0] for c in first)
    h = sum(tiles[r][min(tiles[r])].size[1] for r in tiles)
    canvas = Image.new("RGB", (w, h))
    y = 0
    for r in sorted(tiles):
        x = 0
        for c in sorted(tiles[r]):
            canvas.paste(tiles[r][c], (x, y))
            x += tiles[r][c].size[0]
        y += tiles[r][min(tiles[r])].size[1]
    cw = min(w, h * 4 // 3)
    return canvas.crop(((w - cw) // 2, 0, (w - cw) // 2 + cw, h))


def _save_splash(img, out_path, Image):
    """8-bit palettized BMP (dithered): the engine decodes it to 120 KB of indices
    instead of 480 KB of RGBA, so the menu background needs far less contiguous MEM1."""
    img.convert("RGB").quantize(256, dither=Image.Dither.FLOYDSTEINBERG).save(out_path, "BMP")


def make_menu_splash(src_valve_dir, out_path):
    """Build the menu background as one 24-bit BMP at the render size, for mainui's
    gfx/shell/splash.bmp path: the Steam 21:9 background (4:3 crop) if present, else
    resource/BackgroundLayout.txt tiles. Returns out_path, or None if there is no
    usable Steam background or Pillow is missing."""
    try:
        from PIL import Image
    except ImportError:
        return None
    bg_dir = os.path.join(src_valve_dir, "resource", "background")
    if os.path.isdir(bg_dir):
        wide = _composite_widescreen(bg_dir, Image)
        if wide is not None and wide.getbbox():
            _save_splash(wide.resize(SPLASH_SIZE, Image.LANCZOS), out_path, Image)
            return out_path
    layout = os.path.join(src_valve_dir, "resource", "BackgroundLayout.txt")
    if not os.path.isfile(layout):
        return None
    base = None
    tiles = []
    for line in open(layout, encoding="latin-1"):
        parts = line.split()
        if len(parts) >= 3 and parts[0].lower() == "resolution":
            base = (int(parts[1]), int(parts[2]))
        elif len(parts) >= 4 and parts[0].lower().endswith(".tga"):  # path, mode ("fit"), x, y
            tiles.append((parts[0], int(parts[-2]), int(parts[-1])))
    if not base or not tiles:
        return None
    canvas = Image.new("RGB", base, (0, 0, 0))
    for rel, x, y in tiles:
        path = os.path.join(src_valve_dir, *rel.replace("\\", "/").split("/"))
        if os.path.isfile(path):
            tile = Image.open(path).convert("RGB")  # Steam tiles carry alpha 0: paste opaque
            canvas.paste(tile, (x, y))
    _save_splash(canvas.resize(SPLASH_SIZE, Image.LANCZOS), out_path, Image)
    return out_path


def build_dir_tree(src_valve_dir, args_file=None, compress=True):
    # Virtual tree: root -> "hl" -> "valve" -> contents of src_valve_dir
    # Node dict: {name, is_dir, src_path, size, children: [...], lba, dir_size, parent}
    root = {"name": "", "is_dir": True, "children": [], "parent": None, "lba": 0, "size": 0}
    hl_dir = {"name": "hl", "is_dir": True, "children": [], "parent": root, "lba": 0, "size": 0}
    valve_dir = {"name": "valve", "is_dir": True, "children": [], "parent": hl_dir, "lba": 0, "size": 0}
    root["children"].append(hl_dir)
    hl_dir["children"].append(valve_dir)

    def scan(fs_dir, node):
        entries = sorted(os.listdir(fs_dir), key=lambda s: s.lower())
        for name in entries:
            full = os.path.join(fs_dir, name)
            if os.path.isdir(full):
                child = {"name": name, "is_dir": True, "children": [], "parent": node, "lba": 0, "size": 0}
                node["children"].append(child)
                scan(full, child)
            elif os.path.isfile(full):
                sz = os.path.getsize(full)
                node["children"].append({
                    "name": name,
                    "is_dir": False,
                    "src_path": full,
                    "parent": node,
                    "lba": 0,
                    "size": sz,
                })

    scan(src_valve_dir, valve_dir)

    splash = make_menu_splash(src_valve_dir, os.path.join(WORK_DIR, "gc_menu_splash.bmp"))
    if splash:
        def subdir(node, name):
            for c in node["children"]:
                if c["is_dir"] and c["name"].lower() == name:
                    return c
            c = {"name": name, "is_dir": True, "children": [], "parent": node, "lba": 0, "size": 0}
            node["children"].append(c)
            node["children"].sort(key=lambda n: n["name"].lower())
            return c
        shell = subdir(subdir(valve_dir, "gfx"), "shell")
        if not any(c["name"].lower() == "splash.bmp" for c in shell["children"]):
            shell["children"].append({"name": "splash.bmp", "is_dir": False, "src_path": splash,
                                      "parent": shell, "lba": 0, "size": os.path.getsize(splash)})
            shell["children"].sort(key=lambda n: n["name"].lower())
    # the animated HALF-LIFE title (resource/logo*.tga): mainui draws it at
    # ScreenWidth / 1024 = 400 / 1024, so ship it pre-shrunk to that size
    # (~0.7 MB in ref_soft instead of ~4.9 MB). AnimatedBanner.cpp scales the
    # header sizes back up by the same GC_LOGO_PRESCALE.
    try:
        from PIL import Image
    except ImportError:
        Image = None
    res = next((c for c in valve_dir["children"] if c["is_dir"] and c["name"].lower() == "resource"), None)
    if Image and res:
        out_dir = os.path.join(WORK_DIR, "gc_logo")
        os.makedirs(out_dir, exist_ok=True)
        for c in res["children"]:
            n = c["name"].lower()
            if c["is_dir"] or not n.startswith("logo") or not n.endswith(".tga") or n == "logo_game.tga":
                continue
            dst = os.path.join(out_dir, c["name"])
            if not os.path.exists(dst) or os.path.getmtime(dst) < os.path.getmtime(c["src_path"]):
                im = Image.open(c["src_path"]).convert("RGBA")
                w, h = im.size
                im = im.convert("RGBa").resize((max(1, round(w * LOGO_PRESCALE)), max(1, round(h * LOGO_PRESCALE))), Image.LANCZOS).convert("RGBA")
                im.save(dst, "TGA")
            c["src_path"] = dst
            c["size"] = os.path.getsize(dst)
    if args_file:
        # optional engine command line, read by the DOL from dvd:/hl/xash_args.txt
        hl_dir["children"].insert(0, {
            "name": "xash_args.txt",
            "is_dir": False,
            "src_path": args_file,
            "parent": hl_dir,
            "lba": 0,
            "size": os.path.getsize(args_file),
        })
        hl_dir["children"].sort(key=lambda n: n["name"].lower())
    if compress:
        gcz_compress_tree(valve_dir, src_valve_dir)
    return root


def export_sd(src_valve_dir, out_dir):
    """Write the disc's /hl tree (menu splash and shrunk logos included, nothing
    compressed) to out_dir/hl, for SD card installs run from boot.dol. Files that are
    already there with the same size and a newer date are skipped, so re-runs are quick."""
    root = build_dir_tree(src_valve_dir, None, compress=False)
    count = copied = 0

    def walk(node, path):
        nonlocal count, copied
        for c in node["children"]:
            dst = os.path.join(path, c["name"])
            if c["is_dir"]:
                os.makedirs(dst, exist_ok=True)
                walk(c, dst)
                continue
            count += 1
            if os.path.isfile(dst) and os.path.getsize(dst) == c["size"] and os.path.getmtime(dst) >= os.path.getmtime(c["src_path"]):
                continue
            shutil.copyfile(c["src_path"], dst)
            copied += 1

    os.makedirs(out_dir, exist_ok=True)
    walk(root, out_dir)
    print(f"SD card folder ready: {os.path.join(out_dir, 'hl')} ({count} files, {copied} copied)")


GCZ_CHUNK = 32768           # must match GCZ_CHUNK in iso_gamecube.c
GCZ_MIN_SIZE = 16384
GCZ_SKIP_EXT = (".mp3", ".avi", ".txt", ".cfg", ".lst", ".rc")
# scratch files (menu splash, shrunk logos, compressed-file cache): --work
WORK_DIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "build_gc")
GCZ_CACHE = os.path.join(WORK_DIR, "gcz")


def gcz_compress_file(src, dst):
    """GCZ1: header 'GCZ1', usize, chunk, n; then n x (start, clen) big-endian;
    each chunk raw deflate (or stored when that is not smaller), sector aligned so
    the disc reader fetches whole sectors."""
    import zlib
    data = open(src, "rb").read()
    n = (len(data) + GCZ_CHUNK - 1) // GCZ_CHUNK
    hdr_len = 16 + 8 * n
    pos = (hdr_len + SECTOR_SIZE - 1) // SECTOR_SIZE * SECTOR_SIZE
    table, body = [], bytearray()
    for i in range(n):
        raw = data[i * GCZ_CHUNK:(i + 1) * GCZ_CHUNK]
        co = zlib.compressobj(9, zlib.DEFLATED, -15)
        z = co.compress(raw) + co.flush()
        if len(z) >= len(raw) - 64:
            z = raw  # clen == chunk's own size marks a stored chunk
        table.append((pos + len(body), len(z)))
        body += z
        body += bytes(-len(body) % SECTOR_SIZE)
    out = bytearray(b"GCZ1" + struct.pack(">III", len(data), GCZ_CHUNK, n))
    for a, b in table:
        out += struct.pack(">II", a, b)
    out += bytes(pos - len(out))
    out += body
    with open(dst, "wb") as f:
        f.write(out)


def gcz_compress_tree(valve_dir, src_valve_dir):
    """Store big files deflated in 32 KB chunks: a level load reads far fewer
    sectors from the drive, and the ARAM disc cache holds more."""
    total_u = total_c = count = 0
    stack = [valve_dir]
    while stack:
        node = stack.pop()
        for c in node["children"]:
            if c["is_dir"]:
                stack.append(c)
                continue
            if c["size"] < GCZ_MIN_SIZE or c["name"].lower().endswith(GCZ_SKIP_EXT):
                continue
            src = c["src_path"]
            try:
                rel = os.path.relpath(os.path.abspath(src), os.path.abspath(src_valve_dir))
            except ValueError:
                rel = os.path.basename(src)
            if rel.startswith(".."):
                rel = os.path.join("_extra", os.path.basename(src))
            dst = os.path.join(GCZ_CACHE, rel + ".gcz")
            if not os.path.exists(dst) or os.path.getmtime(dst) < os.path.getmtime(src):
                os.makedirs(os.path.dirname(dst), exist_ok=True)
                gcz_compress_file(src, dst)
            csize = os.path.getsize(dst)
            if csize > c["size"] * 0.9:
                continue  # not worth it: keep the plain file
            c["disc_path"], c["usize"], c["size"] = dst, c["size"], csize
            total_u += c["usize"]
            total_c += csize
            count += 1
    if count:
        print(f"GCZ: {count} files compressed, {total_u / 1048576:.1f} MB -> {total_c / 1048576:.1f} MB on disc")


def encode_iso_name(name, is_dir, joliet):
    if joliet:
        return name.encode("utf-16-be")
    # Primary Volume Descriptor: preserve case/ASCII cleanly for libiso9660
    raw = name.encode("ascii", errors="replace")
    return raw


def layout_directory_records(dir_node, joliet):
    # Pre-pass or exact two-pass once LBAs are known; compute sector count first with dummy LBAs!
    recs = [
        make_dir_record(0, 0, True, b"\x00"),
        make_dir_record(0, 0, True, b"\x01"),
    ]
    for c in dir_node["children"]:
        nb = encode_iso_name(c["name"], c["is_dir"], joliet)
        recs.append(make_dir_record(0, 0, c["is_dir"], nb, c.get("usize", 0)))

    cur_off = 0
    for r in recs:
        rem = SECTOR_SIZE - (cur_off % SECTOR_SIZE)
        if len(r) > rem:
            cur_off += rem
        cur_off += len(r)
    if cur_off == 0 or (cur_off % SECTOR_SIZE) != 0:
        cur_off = ((cur_off + SECTOR_SIZE - 1) // SECTOR_SIZE) * SECTOR_SIZE
    return cur_off // SECTOR_SIZE, cur_off


def emit_directory_bytes(dir_node, lba_key, size_key, joliet):
    parent = dir_node["parent"] if dir_node["parent"] else dir_node
    recs = [
        make_dir_record(dir_node[lba_key], dir_node[size_key], True, b"\x00"),
        make_dir_record(parent[lba_key], parent[size_key], True, b"\x01"),
    ]
    for c in dir_node["children"]:
        nb = encode_iso_name(c["name"], c["is_dir"], joliet)
        clen = c[size_key] if c["is_dir"] else c["size"]
        recs.append(make_dir_record(c[lba_key], clen, c["is_dir"], nb, c.get("usize", 0)))

    out = bytearray()
    for r in recs:
        rem = SECTOR_SIZE - (len(out) % SECTOR_SIZE)
        if len(r) > rem:
            out.extend(b"\x00" * rem)
        out.extend(r)
    pad = (SECTOR_SIZE - (len(out) % SECTOR_SIZE)) % SECTOR_SIZE
    out.extend(b"\x00" * pad)
    assert len(out) == dir_node[size_key]
    return bytes(out)


def build_path_tables(dirs_bfs, lba_key, joliet):
    dir_to_num = {id(d): idx + 1 for idx, d in enumerate(dirs_bfs)}
    ltab = bytearray()
    mtab = bytearray()
    for idx, d in enumerate(dirs_bfs):
        parent_num = 1 if d["parent"] is None else dir_to_num[id(d["parent"])]
        if idx == 0:
            nb = b"\x00"
        else:
            nb = encode_iso_name(d["name"], True, joliet)
        pad = 1 if (len(nb) % 2 == 1) else 0
        lba = d[lba_key]
        ltab.extend(struct.pack("<BB", len(nb), 0))
        ltab.extend(struct.pack("<IH", lba, parent_num))
        ltab.extend(nb)
        if pad:
            ltab.append(0)
        mtab.extend(struct.pack("<BB", len(nb), 0))
        mtab.extend(struct.pack(">IH", lba, parent_num))
        mtab.extend(nb)
        if pad:
            mtab.append(0)
    return bytes(ltab), bytes(mtab)


def make_vd(vd_type, root_lba, root_size, pt_size, pt_l_lba, pt_m_lba, total_sectors, joliet):
    vd = bytearray(SECTOR_SIZE)
    vd[0] = vd_type
    vd[1:6] = b"CD001"
    vd[6] = 1
    sys_id = "GAMECUBE".ljust(32).encode("ascii")
    vol_id = "HL_GAMECUBE".ljust(32).encode("ascii")
    if joliet:
        sys_id = ("GAMECUBE".encode("utf-16-be") + b"\x00 " * 8)[:32]
        vol_id = ("HL_GAMECUBE".encode("utf-16-be") + b"\x00 " * 5)[:32]
        vd[88:91] = b"%/E"
    vd[8:40] = sys_id
    vd[40:72] = vol_id
    vd[80:88] = both32(total_sectors)
    vd[120:124] = both16(1)
    vd[124:128] = both16(1)
    vd[128:132] = both16(SECTOR_SIZE)
    vd[132:140] = both32(pt_size)
    vd[140:144] = struct.pack("<I", pt_l_lba)
    vd[148:152] = struct.pack(">I", pt_m_lba)
    vd[156:190] = make_dir_record(root_lba, root_size, True, b"\x00")
    vd[881] = 1
    return bytes(vd)


def patch_dol_in_iso(iso_path, dol_path):
    with open(dol_path, "rb") as f:
        dol = f.read()
    if len(dol) > MAX_DOL_SLOT:
        raise RuntimeError(f"boot.dol too large ({len(dol)} > {MAX_DOL_SLOT})")
    with open(iso_path, "r+b") as f:
        f.seek(DOL_DISC_OFFSET)
        f.write(dol)
        pad = (32 - (len(dol) % 32)) % 32
        if pad:
            f.write(b"\x00" * pad)
    print(f"Patched {dol_path} ({len(dol)} bytes) into {iso_path} at 0x{DOL_DISC_OFFSET:x}")


BANNER_VALVE_DIR = None  # set by build_iso: the banner uses the game's own title art
BANNER_DISC_OFFSET = 0x4000  # between the FST (0x3000) and the ISO9660 descriptors (0x8000)


def make_banner():
    """opening.bnr (BNR1: one language set, used by USA/JP IPLs).

    The IPL loads it through the FST once the region check passes; without it
    BS2 never launches the disc. 0x20 header, 96x32 RGB5A3 image in 4x4 tiles,
    then short/long title, maker and description strings.
    """
    W, H = 96, 32
    try:
        from PIL import Image
        img = Image.new("RGBA", (W, H))
        for y in range(H):  # near-black, warming to dark amber on the right
            for x in range(W):
                t = x / W
                img.putpixel((x, y), (int(10 + 30 * t), int(8 + 14 * t), int(6 + 4 * t), 255))
        art = os.path.join(BANNER_VALVE_DIR or "", "resource", "game_menu.tga")
        if BANNER_VALVE_DIR and os.path.isfile(art):  # the game's own orange HALF-LIFE wordmark
            mark = Image.open(art).convert("RGBA").resize((90, 15), Image.LANCZOS)
            r, g, b, a = mark.split()
            mark = Image.merge("RGBA", [c.point(lambda v: min(255, int(v * 1.35))) for c in (r, g, b)] + [a])
            img.alpha_composite(mark, (3, 8))
        px = img.load()
    except ImportError:  # plain bordered banner when Pillow is missing
        px = {(x, y): ((255, 140, 0) if x in (0, W - 1) or y in (0, H - 1) else (16, 16, 16))
              for x in range(W) for y in range(H)}

    image = bytearray()
    for ty in range(0, H, 4):
        for tx in range(0, W, 4):
            for y in range(ty, ty + 4):
                for x in range(tx, tx + 4):
                    r, g, b = px[x, y][:3]
                    image += struct.pack(">H", 0x8000 | ((r >> 3) << 10) | ((g >> 3) << 5) | (b >> 3))  # opaque RGB555

    def field(text, size):
        raw = text.encode("latin-1")[: size - 1]
        return raw + b"\x00" * (size - len(raw))

    bnr = bytearray(b"BNR1" + b"\x00" * 0x1C) + image
    bnr += field("Half-Life", 0x20)
    bnr += field("Valve", 0x20)
    bnr += field("Half-Life", 0x40)
    bnr += field("Valve", 0x40)
    bnr += field("Black Mesa Research Facility. A routine experiment goes wrong, and one scientist must fight his way out.", 0x80)
    assert len(bnr) == 0x1960
    return bytes(bnr)


def make_fst(files):
    """GameCube FST: root directory + one flat file per (name, disc_offset, size)."""
    names = b""
    entries = [struct.pack(">III", 0x01000000, 0, len(files) + 1)]
    for name, offset, size in files:
        entries.append(struct.pack(">III", len(names), offset, size))  # flags 0 = file, 24-bit name offset
        names += name.encode("ascii") + b"\x00"
    return b"".join(entries) + names


def build_iso(dol_path, apploader_bin_path, valve_dir, out_iso_path, args_file=None, order_file=None):
    with open(dol_path, "rb") as f:
        dol = f.read()
    if len(dol) > MAX_DOL_SLOT:
        raise RuntimeError(f"boot.dol ({len(dol)} bytes) exceeds DOL slot ({MAX_DOL_SLOT} bytes)")

    with open(apploader_bin_path, "rb") as f:
        app_bin = f.read()
    app_pad = (32 - (len(app_bin) % 32)) % 32
    app_bin_aligned = app_bin + (b"\x00" * app_pad)
    if 0x2460 + len(app_bin_aligned) > 0x3000:
        raise RuntimeError("Apploader too large to fit before 0x3000")

    root = build_dir_tree(valve_dir, args_file)

    # BFS directory list + collect files
    dirs_bfs = []
    files = []
    q = [root]
    while q:
        d = q.pop(0)
        dirs_bfs.append(d)
        for c in d["children"]:
            if c["is_dir"]:
                q.append(c)
            else:
                files.append(c)

    cur_sec = DATA_START_SECTOR

    # Assign PVD directory sectors
    for d in dirs_bfs:
        n_sec, b_len = layout_directory_records(d, joliet=False)
        d["pvd_lba"] = cur_sec
        d["pvd_size"] = b_len
        cur_sec += n_sec

    # Assign Joliet SVD directory sectors
    for d in dirs_bfs:
        n_sec, b_len = layout_directory_records(d, joliet=True)
        d["svd_lba"] = cur_sec
        d["svd_size"] = b_len
        cur_sec += n_sec

    # Build & place path tables
    pvd_ltab, pvd_mtab = build_path_tables(dirs_bfs, "pvd_lba", joliet=False)
    svd_ltab, svd_mtab = build_path_tables(dirs_bfs, "svd_lba", joliet=True)

    pvd_l_lba = cur_sec
    cur_sec += (len(pvd_ltab) + SECTOR_SIZE - 1) // SECTOR_SIZE
    pvd_m_lba = cur_sec
    cur_sec += (len(pvd_mtab) + SECTOR_SIZE - 1) // SECTOR_SIZE

    svd_l_lba = cur_sec
    cur_sec += (len(svd_ltab) + SECTOR_SIZE - 1) // SECTOR_SIZE
    svd_m_lba = cur_sec
    cur_sec += (len(svd_mtab) + SECTOR_SIZE - 1) // SECTOR_SIZE

    # Load-order layout: files listed in the order file (paths relative to valve/,
    # in the order the engine opens them) go first and contiguous, so a map load
    # reads forward across the disc instead of seeking all over it.
    # Files before a "#hot-end" line are the ones every map opens: their sector
    # range goes in the disc header (0x3F0: 'HOT1', first, end) and the engine's
    # ARAM cache keeps them across level changes.
    hot_rank = -1
    if order_file and os.path.isfile(order_file):
        with open(order_file, "r", encoding="utf-8") as f:
            rank = {}
            for line in f:
                line = line.strip().replace("\\", "/").lower()
                if line == "#hot-end":
                    hot_rank = len(rank)
                if line and not line.startswith("#") and line not in rank:
                    rank[line] = len(rank)
        vroot = os.path.abspath(valve_dir)
        def _key(fn):
            rel = os.path.relpath(os.path.abspath(fn["src_path"]), vroot).replace("\\", "/").lower()
            return rank.get(rel, len(rank))
        files.sort(key=_key)  # stable: unlisted files keep BFS order after the listed ones
        print(f"Load-order layout: {sum(1 for fn in files if _key(fn) < len(rank))} files placed first")

    # Assign file extents
    for fnode in files:
        fnode["pvd_lba"] = cur_sec
        fnode["svd_lba"] = cur_sec
        n_sec = max(1, (fnode["size"] + SECTOR_SIZE - 1) // SECTOR_SIZE)
        cur_sec += n_sec

    total_sectors = ((cur_sec + 15) // 16) * 16

    hot_range = None
    if hot_rank > 0:
        hot = [fn for fn in files if _key(fn) < hot_rank]
        if hot:
            hot_range = (min(fn["pvd_lba"] for fn in hot),
                         max(fn["pvd_lba"] + max(1, (fn["size"] + SECTOR_SIZE - 1) // SECTOR_SIZE) for fn in hot))
            print(f"Shared (hot) files: {len(hot)}, sectors {hot_range[0]}-{hot_range[1]} ({(hot_range[1] - hot_range[0]) * SECTOR_SIZE / 1048576:.2f} MB)")

    # disc map (first sector, sectors, path) next to the image, for load profiling
    with open(out_iso_path + ".map", "w", encoding="utf-8", newline="\n") as mf:
        for fnode in files:
            mf.write(f"{fnode['pvd_lba']} {max(1, (fnode['size'] + SECTOR_SIZE - 1) // SECTOR_SIZE)} {fnode['src_path']}\n")

    # GameCube header + BI2 + Apploader + FST
    boot_hdr = bytearray(0x440)
    boot_hdr[0x00:0x06] = b"GHLX01"
    boot_hdr[0x1C:0x20] = struct.pack(">I", 0xC2339F3D)
    title = b"Half-Life"
    boot_hdr[0x20:0x20 + len(title)] = title
    boot_hdr[0x420:0x424] = struct.pack(">I", DOL_DISC_OFFSET)
    if hot_range:
        boot_hdr[0x3F0:0x3FC] = b"HOT1" + struct.pack(">II", *hot_range)
    global BANNER_VALVE_DIR
    BANNER_VALVE_DIR = valve_dir
    banner = make_banner()
    fst_bin = make_fst([("opening.bnr", BANNER_DISC_OFFSET, len(banner))])
    assert 0x3000 + len(fst_bin) <= BANNER_DISC_OFFSET
    boot_hdr[0x424:0x428] = struct.pack(">I", 0x3000)
    boot_hdr[0x428:0x42C] = struct.pack(">I", len(fst_bin))
    boot_hdr[0x42C:0x430] = struct.pack(">I", len(fst_bin))

    bi2 = bytearray(0x2000)
    struct.pack_into(">I", bi2, 0x00, 0)           # debugMonitorSize
    struct.pack_into(">I", bi2, 0x04, 0x01800000)  # simMemSize
    struct.pack_into(">I", bi2, 0x18, 1)           # Country code: USA

    app_hdr = bytearray(0x20)
    app_hdr[0x00:0x0B] = b"2026/12/06\x00"
    struct.pack_into(">III", app_hdr, 0x10, 0x81200000, len(app_bin_aligned), 0)


    pvd = make_vd(1, root["pvd_lba"], root["pvd_size"], len(pvd_ltab), pvd_l_lba, pvd_m_lba, total_sectors, False)
    svd = make_vd(2, root["svd_lba"], root["svd_size"], len(svd_ltab), svd_l_lba, svd_m_lba, total_sectors, True)
    vdt = bytearray(SECTOR_SIZE)
    vdt[0] = 0xFF
    vdt[1:6] = b"CD001"
    vdt[6] = 1

    os.makedirs(os.path.dirname(os.path.abspath(out_iso_path)), exist_ok=True)
    with open(out_iso_path, "wb") as out:
        # Allocate prefix up to DATA_START_SECTOR
        out.write(boot_hdr)
        out.write(bi2)
        out.write(app_hdr)
        out.write(app_bin_aligned)
        out.seek(0x3000)
        out.write(fst_bin)
        out.seek(BANNER_DISC_OFFSET)
        out.write(banner)
        out.seek(16 * SECTOR_SIZE)
        out.write(pvd)
        out.write(svd)
        out.write(vdt)
        out.seek(DOL_DISC_OFFSET)
        out.write(dol)

        # Write directories + path tables
        for d in dirs_bfs:
            out.seek(d["pvd_lba"] * SECTOR_SIZE)
            out.write(emit_directory_bytes(d, "pvd_lba", "pvd_size", False))
        for d in dirs_bfs:
            out.seek(d["svd_lba"] * SECTOR_SIZE)
            out.write(emit_directory_bytes(d, "svd_lba", "svd_size", True))

        def write_sec(lba, data):
            out.seek(lba * SECTOR_SIZE)
            out.write(data)
            rem = (SECTOR_SIZE - (len(data) % SECTOR_SIZE)) % SECTOR_SIZE
            if rem:
                out.write(b"\x00" * rem)

        write_sec(pvd_l_lba, pvd_ltab)
        write_sec(pvd_m_lba, pvd_mtab)
        write_sec(svd_l_lba, svd_ltab)
        write_sec(svd_m_lba, svd_mtab)

        # Stream valve/ files cleanly
        for fnode in files:
            out.seek(fnode["pvd_lba"] * SECTOR_SIZE)
            with open(fnode.get("disc_path", fnode["src_path"]), "rb") as src:
                while True:
                    chunk = src.read(1024 * 1024)
                    if not chunk:
                        break
                    out.write(chunk)
            written = max(SECTOR_SIZE, ((fnode["size"] + SECTOR_SIZE - 1) // SECTOR_SIZE) * SECTOR_SIZE)
            rem = written - fnode["size"]
            if rem:
                out.write(b"\x00" * rem)

        # Pad final size
        final_len = total_sectors * SECTOR_SIZE
        out.seek(final_len - 1)
        out.write(b"\x00")

    print(f"Built {out_iso_path}: {len(dirs_bfs)} dirs, {len(files)} files, {final_len / (1024*1024):.2f} MB")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dol", required=True)
    ap.add_argument("--apploader")
    ap.add_argument("--valve", default="valve")
    ap.add_argument("--out", help="ISO to write")
    ap.add_argument("--sd-out", help="instead of an ISO, write an SD card folder (<dir>/hl/valve, unpacked)")
    ap.add_argument("--patch-dol", action="store_true")
    ap.add_argument("--args-file", help="text file placed at /hl/xash_args.txt (engine command line)")
    ap.add_argument("--order", default=os.path.join(os.path.dirname(os.path.abspath(__file__)), "iso_order.txt"),
                    help="file open order (paths relative to valve/) laid out first on the disc")
    ap.add_argument("--work", help="folder for scratch files (default: build_gc next to scripts_gc)")
    args = ap.parse_args()
    if args.work:
        global WORK_DIR, GCZ_CACHE
        WORK_DIR = os.path.abspath(args.work)
        GCZ_CACHE = os.path.join(WORK_DIR, "gcz")
    os.makedirs(WORK_DIR, exist_ok=True)  # a fresh checkout / release has no build_gc yet

    if args.sd_out:
        export_sd(args.valve, args.sd_out)
    elif not args.out:
        raise SystemExit("--out (ISO) or --sd-out (SD card folder) required")
    elif args.patch_dol and os.path.exists(args.out):
        patch_dol_in_iso(args.out, args.dol)
    else:
        if not args.apploader:
            raise SystemExit("--apploader required when building full ISO")
        build_iso(args.dol, args.apploader, args.valve, args.out, args.args_file, args.order)


if __name__ == "__main__":
    main()
