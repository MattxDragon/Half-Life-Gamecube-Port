#!/usr/bin/env python3
"""
Generate static library export tables for Xash3D FWGS + HLSDK-Portable on GameCube.

Produces:
  - build_gc/generated_library_tables.h
  - build_gc/server_exports.inc
  - build_gc/exports_<module>.c for:
      filesystem_stdio, ref_soft, menu, client, server
"""

import argparse
import os
import re
import subprocess
from pathlib import Path


EXCLUDED_SERVER_FILES = {"mpstubb.cpp", "stats.cpp", "wxdebug.cpp"}

CLIENT_EXPORTS = [
    "Initialize",
    "HUD_VidInit",
    "HUD_Init",
    "HUD_Shutdown",
    "HUD_Redraw",
    "HUD_UpdateClientData",
    "HUD_Reset",
    "HUD_PlayerMove",
    "HUD_PlayerMoveInit",
    "HUD_PlayerMoveTexture",
    "HUD_ConnectionlessPacket",
    "HUD_GetHullBounds",
    "HUD_Frame",
    "HUD_PostRunCmd",
    "HUD_Key_Event",
    "HUD_AddEntity",
    "HUD_CreateEntities",
    "HUD_StudioEvent",
    "HUD_TxferLocalOverrides",
    "HUD_ProcessPlayerState",
    "HUD_TxferPredictionData",
    "HUD_TempEntUpdate",
    "HUD_DrawNormalTriangles",
    "HUD_DrawTransparentTriangles",
    "HUD_GetUserEntity",
    "Demo_ReadBuffer",
    "CAM_Think",
    "CL_IsThirdPerson",
    "CL_CameraOffset",
    "CL_CreateMove",
    "IN_ActivateMouse",
    "IN_DeactivateMouse",
    "IN_MouseEvent",
    "IN_Accumulate",
    "IN_ClearStates",
    "V_CalcRefdef",
    "KB_Find",
    # Optional cdll_new_exports & extensions present in hlsdk-portable/cl_dll
    "HUD_GetStudioModelInterface",
    "HUD_DirectorMessage",
    "HUD_VoiceStatus",
    "HUD_ChatInputPosition",
    "IN_ClientMoveEvent",
    "IN_ClientLookEvent",
    "HUD_MobilityInterface",
    # FreeVGUI static support (INTERNAL_VGUI_SUPPORT)
    "InitVGUISupportAPI",
]

SERVER_CORE_EXPORTS = [
    "GetEntityAPI",
    "GetEntityAPI2",
    "GiveFnptrsToDll",
    "Server_GetPhysicsInterface",
]

LINK_RE = re.compile(r"LINK_ENTITY_TO_CLASS\s*\(\s*([A-Za-z_][A-Za-z0-9_]*)\s*,")
IF0_RE = re.compile(r"^\s*#\s*if\s+0\b")
IF_ANY_RE = re.compile(r"^\s*#\s*if(?:def|ndef)?\b")
ENDIF_RE = re.compile(r"^\s*#\s*endif\b")


def strip_c_comments(text: str) -> str:
    """Remove // and /* */ comments with a real scanner (respects string and
    char literals, and a '/*' inside a '//' comment is just comment text)."""
    out = []
    i, n = 0, len(text)
    while i < n:
        c = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if c == "/" and nxt == "/":
            j = text.find("\n", i)
            i = n if j < 0 else j  # keep the newline
        elif c == "/" and nxt == "*":
            j = text.find("*/", i + 2)
            block = text[i : (n if j < 0 else j + 2)]
            out.append("\n" * block.count("\n"))  # keep line structure for #if tracking
            i = n if j < 0 else j + 2
        elif c in "\"'":
            j = i + 1
            while j < n and text[j] != c and text[j] != "\n":
                j += 2 if text[j] == "\\" else 1
            out.append(text[i : j + 1])
            i = j + 1
        else:
            out.append(c)
            i += 1
    return "".join(out)


def strip_comments_and_if0(text: str) -> str:
    text = strip_c_comments(text)
    out_lines = []
    if0_depth = 0
    if_stack = []
    for code in text.splitlines():
        if IF0_RE.match(code):
            if_stack.append(True)
            if0_depth += 1
            continue
        if IF_ANY_RE.match(code):
            if_stack.append(False)
        elif ENDIF_RE.match(code) and if_stack:
            was_if0 = if_stack.pop()
            if was_if0:
                if0_depth -= 1
                continue
        if if0_depth == 0:
            out_lines.append(code)
    return "\n".join(out_lines)


def scan_server_entities(dlls_dir: Path) -> list[str]:
    entities = set()
    for cpp in sorted(dlls_dir.rglob("*.cpp")):
        if cpp.name.lower() in EXCLUDED_SERVER_FILES:
            continue
        raw = cpp.read_text(encoding="utf-8", errors="replace")
        cleaned = strip_comments_and_if0(raw)
        for m in LINK_RE.finditer(cleaned):
            entities.add(m.group(1))
    return sorted(entities)


def get_defined_symbols(nm_exe: str, obj_files: list[str]) -> set[str]:
    defined = set()
    # Chunk to stay well under Windows command-line limits
    chunk_size = 64
    for i in range(0, len(obj_files), chunk_size):
        chunk = obj_files[i : i + chunk_size]
        res = subprocess.run(
            [nm_exe, "--defined-only", "-g", "--format=just-symbols", *chunk],
            check=True,
            capture_output=True,
            text=True,
        )
        for line in res.stdout.splitlines():
            sym = line.strip()
            if sym:
                defined.add(sym)
    return defined


def write_if_changed(path: Path, content: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    if path.exists() and path.read_text(encoding="utf-8") == content:
        return
    path.write_text(content, encoding="utf-8")


def emit_export_c(name: str, symbols: list[str], extra_include: str | None = None) -> str:
    lines = [
        "/* Auto-generated by scripts_gc/gen_exports.py */",
        "typedef struct table_s { const char *name; void *pointer; } table_t;",
        "",
    ]
    if extra_include:
        lines.append(f'#include "{extra_include}"')
        lines.append("")
    else:
        for sym in symbols:
            lines.append(f"extern void {sym}( void );")
        lines.append("")
        lines.append(f"table_t lib_{name}_exports[] = {{")
        for sym in symbols:
            lines.append(f'\t{{ "{sym}", (void *)&{sym} }},')
        lines.append("\t{ 0, 0 }")
        lines.append("};")
    return "\n".join(lines) + "\n"


def emit_server_inc(symbols: list[str]) -> str:
    lines = ["/* Auto-generated by scripts_gc/gen_exports.py */", ""]
    for sym in symbols:
        lines.append(f"extern void {sym}( void );")
    lines.append("")
    lines.append("table_t lib_server_exports[] = {")
    for sym in symbols:
        lines.append(f'\t{{ "{sym}", (void *)&{sym} }},')
    lines.append("\t{ 0, 0 }")
    lines.append("};")
    return "\n".join(lines) + "\n"


def emit_generated_library_tables_h() -> str:
    modules = ["filesystem_stdio", "ref_soft", "menu", "client", "server"]
    lines = [
        "/* Auto-generated by scripts_gc/gen_exports.py */",
        "#ifndef GENERATED_LIBRARY_TABLES_H",
        "#define GENERATED_LIBRARY_TABLES_H",
        "",
    ]
    for mod in modules:
        lines.append(f"extern table_t lib_{mod}_exports[];")
    lines.append("")
    lines.append("struct { const char *name; void *func; } libs[] = {")
    for mod in modules:
        lines.append(f'\t{{ "{mod}", &lib_{mod}_exports }},')
    lines.append('\t{ "hl", &lib_server_exports },')
    lines.append("\t{ 0, 0 }")
    lines.append("};")
    lines.append("")
    lines.append("#endif /* GENERATED_LIBRARY_TABLES_H */")
    return "\n".join(lines) + "\n"


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--dlls-dir", required=True)
    ap.add_argument("--out-dir", required=True)
    ap.add_argument("--nm", default=None, help="Optional powerpc-eabi-nm to verify server symbols")
    ap.add_argument("--server-objs", nargs="*", default=[], help="Optional compiled server object files")
    args = ap.parse_args()

    out_dir = Path(args.out_dir)
    dlls_dir = Path(args.dlls_dir)

    entities = scan_server_entities(dlls_dir)
    server_symbols = SERVER_CORE_EXPORTS + entities

    if args.nm and args.server_objs:
        defined = get_defined_symbols(args.nm, args.server_objs)
        server_symbols = [s for s in server_symbols if s in defined]

    write_if_changed(out_dir / "generated_library_tables.h", emit_generated_library_tables_h())
    write_if_changed(out_dir / "server_exports.inc", emit_server_inc(server_symbols))
    write_if_changed(out_dir / "exports_filesystem_stdio.c", emit_export_c("filesystem_stdio", ["GetFSAPI", "CreateInterface"]))
    write_if_changed(out_dir / "exports_ref_soft.c", emit_export_c("ref_soft", ["GetRefAPI"]))
    write_if_changed(out_dir / "exports_menu.c", emit_export_c("menu", ["GetMenuAPI", "GetExtAPI"]))
    write_if_changed(out_dir / "exports_client.c", emit_export_c("client", CLIENT_EXPORTS))
    write_if_changed(out_dir / "exports_server.c", emit_export_c("server", [], extra_include="server_exports.inc"))

    print(f"Generated GameCube static export tables in {out_dir} ({len(server_symbols)} server exports, {len(CLIENT_EXPORTS)} client exports)")


if __name__ == "__main__":
    main()
