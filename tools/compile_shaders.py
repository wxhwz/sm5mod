#!/usr/bin/env python3
"""Offline shader compiler/assembler for _sm5mod.

Generates C header files under shaders/compiled/ from shaders/hlsl/ sources
(and stock LINKDATA.BIN vertex shaders for PBR/Water SM3.0 translation) so
sm5mod.dll has zero runtime dependency on d3dx9_36.dll or d3dcompiler.

Usage:
  python tools/compile_shaders.py                 # compile all targets
  python tools/compile_shaders.py --target pbr    # compile PBR shaders only
  python tools/compile_shaders.py --target water  # compile Water shaders only
"""
from __future__ import annotations

import argparse
import ctypes
import mmap
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
GAME_DIR = ROOT.parent
LINKDATA = GAME_DIR / "LINKDATA.BIN"
HLSL_DIR = ROOT / "shaders" / "hlsl"
OUT_DIR = ROOT / "shaders" / "compiled"

FXC_CANDIDATES = [
    Path(r"C:\Program Files (x86)\Windows Kits\10\bin\10.0.26100.0\x64\fxc.exe"),
    Path(r"C:\Program Files (x86)\Windows Kits\10\bin\10.0.22621.0\x64\fxc.exe"),
    Path(r"C:\Program Files (x86)\Windows Kits\10\bin\10.0.19041.0\x64\fxc.exe"),
]


def find_fxc() -> Path:
    for p in FXC_CANDIDATES:
        if p.exists():
            return p
    found = shutil.which("fxc.exe")
    if found:
        return Path(found)
    kits = Path(r"C:\Program Files (x86)\Windows Kits\10\bin")
    if kits.exists():
        matches = sorted(kits.glob("*/x64/fxc.exe"), reverse=True)
        if matches:
            return matches[0]
    raise FileNotFoundError("fxc.exe not found in Windows Kits or PATH")


def _com_get_ptr(obj: ctypes.c_void_p) -> int:
    vt = ctypes.cast(obj, ctypes.POINTER(ctypes.c_void_p)).contents.value
    fn_ptr = ctypes.cast(vt + 3 * ctypes.sizeof(ctypes.c_void_p), ctypes.POINTER(ctypes.c_void_p)).contents.value
    proto = ctypes.WINFUNCTYPE(ctypes.c_void_p, ctypes.c_void_p)
    return proto(fn_ptr)(obj)


def _com_get_size(obj: ctypes.c_void_p) -> int:
    vt = ctypes.cast(obj, ctypes.POINTER(ctypes.c_void_p)).contents.value
    fn_ptr = ctypes.cast(vt + 4 * ctypes.sizeof(ctypes.c_void_p), ctypes.POINTER(ctypes.c_void_p)).contents.value
    proto = ctypes.WINFUNCTYPE(ctypes.c_uint32, ctypes.c_void_p)
    return int(proto(fn_ptr)(obj))


def _com_release(obj: ctypes.c_void_p) -> None:
    if not obj or not obj.value:
        return
    vt = ctypes.cast(obj, ctypes.POINTER(ctypes.c_void_p)).contents.value
    fn_ptr = ctypes.cast(vt + 2 * ctypes.sizeof(ctypes.c_void_p), ctypes.POINTER(ctypes.c_void_p)).contents.value
    proto = ctypes.WINFUNCTYPE(ctypes.c_uint32, ctypes.c_void_p)
    proto(fn_ptr)(obj)


_D3DX9_DLL = None


def _get_d3dx9():
    global _D3DX9_DLL
    if _D3DX9_DLL is None:
        _D3DX9_DLL = ctypes.windll.LoadLibrary("d3dx9_36.dll")
    return _D3DX9_DLL


def assemble_d3d9_asm(src_bytes: bytes) -> list[int]:
    """Assemble D3D9 shader assembly via system d3dx9_36.dll::D3DXAssembleShader."""
    dll = _get_d3dx9()
    fn = dll.D3DXAssembleShader
    fn.argtypes = [
        ctypes.c_char_p,
        ctypes.c_uint,
        ctypes.c_void_p,
        ctypes.c_void_p,
        ctypes.c_uint32,
        ctypes.POINTER(ctypes.c_void_p),
        ctypes.POINTER(ctypes.c_void_p),
    ]
    fn.restype = ctypes.c_long

    buf = ctypes.c_void_p()
    err = ctypes.c_void_p()
    hr = fn(src_bytes, len(src_bytes), None, None, 0, ctypes.byref(buf), ctypes.byref(err))

    if hr != 0 or not buf.value:
        msg = ""
        if err.value:
            p = _com_get_ptr(err)
            sz = _com_get_size(err)
            msg = ctypes.string_at(p, sz).decode("ascii", errors="replace").strip()
            _com_release(err)
        raise RuntimeError(f"D3DXAssembleShader failed hr=0x{hr & 0xFFFFFFFF:08X}: {msg}")

    if err.value:
        _com_release(err)

    p = _com_get_ptr(buf)
    sz = _com_get_size(buf)
    raw = ctypes.string_at(p, sz)
    _com_release(buf)

    if len(raw) % 4 != 0:
        raise RuntimeError(f"Unexpected non-DWORD bytecode length: {len(raw)}")
    return list(struct.unpack(f"<{len(raw) // 4}I", raw))


def disassemble_d3d9_bc(bc_bytes: bytes) -> str:
    """Disassemble D3D9 shader bytecode via system d3dx9_36.dll::D3DXDisassembleShader."""
    dll = _get_d3dx9()
    fn = dll.D3DXDisassembleShader
    fn.argtypes = [
        ctypes.c_void_p,
        ctypes.c_int,
        ctypes.c_char_p,
        ctypes.POINTER(ctypes.c_void_p),
    ]
    fn.restype = ctypes.c_long

    buf = ctypes.c_void_p()
    hr = fn(ctypes.c_char_p(bc_bytes), 0, None, ctypes.byref(buf))
    if hr != 0 or not buf.value:
        raise RuntimeError(f"D3DXDisassembleShader failed hr=0x{hr & 0xFFFFFFFF:08X}")

    p = _com_get_ptr(buf)
    sz = _com_get_size(buf)
    txt = ctypes.string_at(p, sz).decode("ascii", errors="replace")
    _com_release(buf)
    return txt.rstrip("\x00")


def compile_hlsl_fxc(fxc: Path, hlsl_path: Path, entry: str, target: str) -> tuple[list[int], str]:
    """Compile an HLSL entry point via fxc.exe /O3 and return (dwords, slot_summary)."""
    with tempfile.TemporaryDirectory() as td:
        out_bin = Path(td) / f"{entry}.cso"
        out_asm = Path(td) / f"{entry}.asm"
        cmd = [
            str(fxc),
            "/nologo",
            "/O3",
            "/T", target,
            "/E", entry,
            "/Fo", str(out_bin),
            "/Fc", str(out_asm),
            str(hlsl_path),
        ]
        res = subprocess.run(cmd, capture_output=True, text=True)
        if res.returncode != 0:
            raise RuntimeError(f"fxc failed for {entry}:\n{res.stdout}\n{res.stderr}")
        raw = out_bin.read_bytes()
        asm_txt = out_asm.read_text(encoding="utf-8", errors="replace")
        slot_line = ""
        for line in asm_txt.splitlines():
            if "instruction slot" in line:
                slot_line = line.strip().lstrip("/ ")
        if len(raw) % 4 != 0:
            raise RuntimeError(f"Unexpected non-DWORD bytecode length: {len(raw)}")
        return list(struct.unpack(f"<{len(raw) // 4}I", raw)), slot_line


def fxc_dumpbin(fxc: Path, bc_bytes: bytes) -> str:
    with tempfile.TemporaryDirectory() as td:
        bin_p = Path(td) / "sh.cso"
        bin_p.write_bytes(bc_bytes)
        res = subprocess.run([str(fxc), "/nologo", "/dumpbin", str(bin_p)], capture_output=True, text=True)
        if res.returncode != 0:
            raise RuntimeError(f"fxc /dumpbin failed:\n{res.stdout}\n{res.stderr}")
        return res.stdout


def parse_multi_asm(path: Path) -> list[tuple[str, bytes]]:
    """Split a multi-shader .asm file delimited by '; === SHADER: <name> ==='."""
    sections: list[tuple[str, list[str]]] = []
    cur_name: str | None = None
    cur_lines: list[str] = []
    pat = re.compile(r"^;\s*===\s*SHADER:\s*([A-Za-z0-9_]+)\s*===\s*$")

    for line in path.read_text(encoding="utf-8").splitlines():
        m = pat.match(line)
        if m:
            if cur_name is not None:
                sections.append((cur_name, cur_lines))
            cur_name = m.group(1)
            cur_lines = []
        elif cur_name is not None:
            cur_lines.append(line)

    if cur_name is not None:
        sections.append((cur_name, cur_lines))

    return [(name, ("\n".join(lines) + "\n").encode("ascii")) for name, lines in sections]


def format_dword_array(array_name: str, dwords: list[int], comment: str = "", c_type: str = "DWORD") -> list[str]:
    lines: list[str] = []
    if comment:
        lines.append(f"/* {comment} */")
    lines.append(f"static const {c_type} {array_name}[{len(dwords)}] = {{")
    for i in range(0, len(dwords), 6):
        chunk = ", ".join(f"0x{w:08X}u" for w in dwords[i : i + 6])
        comma = "," if i + 6 < len(dwords) else ""
        lines.append(f"    {chunk}{comma}")
    lines.append("};")
    lines.append("")
    return lines


def write_multi_shader_header(
    out_path: Path,
    guard: str,
    banner: str,
    entries: list[tuple[str, list[int], str]],
    extra_header: list[str] | None = None,
    extra_footer: list[str] | None = None,
) -> None:
    lines = [
        "/* ============================================================================",
        f" * {out_path.name} - {banner}",
        " * Generated offline by tools/compile_shaders.py (zero runtime d3dx9 dependency).",
        " * ============================================================================ */",
        f"#ifndef {guard}",
        f"#define {guard}",
        "",
        "#include <windows.h>",
        "#include <stdint.h>",
        "",
    ]
    if extra_header:
        lines.extend(extra_header)
        lines.append("")
    for array_name, dwords, comment in entries:
        lines.extend(format_dword_array(array_name, dwords, comment))
    if extra_footer:
        lines.extend(extra_footer)
        lines.append("")
    lines.extend([
        f"#endif /* {guard} */",
        "",
    ])
    out_path.write_text("\n".join(lines), encoding="utf-8", newline="\n")


# ============================================================================
# Target 1: Tree Billboard VS (Phase 5B)
# ============================================================================
def build_tree() -> None:
    tree_src = (HLSL_DIR / "tree_stdb0_vs.asm").read_bytes()
    tree_dwords = assemble_d3d9_asm(tree_src)
    tree_out = OUT_DIR / "tree_stdb0_vs_shader.h"
    write_multi_shader_header(
        tree_out,
        guard="SM5_TREE_STDB0_VS_SHADER_H",
        banner="Precompiled vs_2_0 Bytecode for shaders/hlsl/tree_stdb0_vs.asm (CRC 0xAF433FB7)",
        entries=[("k_tree_stdb0_vs20_bytecode", tree_dwords, "")],
    )
    print(f"[OK] {tree_out.relative_to(ROOT)}: {len(tree_dwords)} DWORDs ({len(tree_dwords) * 4} bytes)")


# ============================================================================
# Target 2: Dual-Cascade Shadow + Soft PCSS Shaders (Phase 5E)
# ============================================================================
def build_shadow(fxc: Path) -> None:
    cascade_entries: list[tuple[str, list[int], str]] = []
    lndb_vs_src = (HLSL_DIR / "shadow_lndb_vs.asm").read_bytes()
    lndb_vs_dwords = assemble_d3d9_asm(lndb_vs_src)
    cascade_entries.append((
        "k_shcas_vs_lndb_fog",
        lndb_vs_dwords,
        f"shadow_lndb_vs.asm (CRC 0x94E6E33F, vs_2_0, {len(lndb_vs_dwords)} DWORDs)",
    ))
    print(f"[OK]   k_shcas_vs_lndb_fog: {len(lndb_vs_dwords)} DWORDs")

    for name, src_bytes in parse_multi_asm(HLSL_DIR / "shadow_cascade_ps.asm"):
        dwords = assemble_d3d9_asm(src_bytes)
        cascade_entries.append((name, dwords, f"shadow_cascade_ps.asm :: {name} ({len(dwords)} DWORDs)"))
        print(f"[OK]   {name}: {len(dwords)} DWORDs")

    cascade_out = OUT_DIR / "shadow_cascade_shaders.h"
    write_multi_shader_header(
        cascade_out,
        guard="SM5_SHADOW_CASCADE_SHADERS_H",
        banner="Precompiled Dual-Cascade Shadow Shaders (LNDB vs_2_0 + 8 base PS variants)",
        entries=cascade_entries,
    )
    print(f"[OK] {cascade_out.relative_to(ROOT)}: {len(cascade_entries)} shaders")

    p2_hlsl = HLSL_DIR / "p2_shadow_pcss.hlsl"
    p2_specs = [
        ("ps_p2_c363fd27_fog",   "k_shcas_p2_c363_fog"),
        ("ps_p2_c363fd27_nofog", "k_shcas_p2_c363_nofog"),
        ("ps_p2_9fb4f212",       "k_shcas_p2_9fb4"),
        ("ps_p2_d796ac6c",       "k_shcas_p2_d796"),
        ("ps_p2_e6b834ab",       "k_shcas_p2_e6b8"),
        ("ps_p2_d672ddb7",       "k_shcas_p2_d672"),
    ]
    p2_entries: list[tuple[str, list[int], str]] = []
    for entry_fn, arr_name in p2_specs:
        dwords, slots = compile_hlsl_fxc(fxc, p2_hlsl, entry_fn, "ps_2_b")
        p2_entries.append((arr_name, dwords, f"{entry_fn} (ps_2_b, {len(dwords)} DWORDs, {slots})"))
        print(f"[OK]   {arr_name}: {len(dwords)} DWORDs ({slots})")

    p2_out = OUT_DIR / "shadow_p2_shaders.h"
    write_multi_shader_header(
        p2_out,
        guard="SM5_SHADOW_P2_SHADERS_H",
        banner="Precompiled P2.3 Soft Shadow PCSS Shaders (6 ps_2_b entry points via fxc /O3)",
        entries=p2_entries,
    )
    print(f"[OK] {p2_out.relative_to(ROOT)}: {len(p2_entries)} shaders")


# ============================================================================
# Target 3: HDR PostFX Shaders (Phase 5G)
# ============================================================================
def build_hdr(fxc: Path) -> None:
    hdr_hlsl = HLSL_DIR / "hdr_postfx.hlsl"
    hdr_specs = [
        ("vs_hdr_fs",        "vs_3_0", "k_hdr_vs_fs"),
        ("ps_hdr_blit_ldr",  "ps_3_0", "k_hdr_ps_blit_ldr"),
        ("ps_bloom_ds0",     "ps_3_0", "k_hdr_ps_bloom_ds0"),
        ("ps_bloom_ds",      "ps_3_0", "k_hdr_ps_bloom_ds"),
        ("ps_bloom_us",      "ps_3_0", "k_hdr_ps_bloom_us"),
        ("ps_final_bypass",  "ps_3_0", "k_hdr_ps_final_bypass"),
        ("ps_final_gt7",     "ps_3_0", "k_hdr_ps_final_gt7"),
        ("ps_final_agx",     "ps_3_0", "k_hdr_ps_final_agx"),
        ("ps_final_aces",    "ps_3_0", "k_hdr_ps_final_aces"),
        ("ps_final_neutral", "ps_3_0", "k_hdr_ps_final_neutral"),
    ]
    hdr_entries: list[tuple[str, list[int], str]] = []
    for entry_fn, target, arr_name in hdr_specs:
        dwords, slots = compile_hlsl_fxc(fxc, hdr_hlsl, entry_fn, target)
        hdr_entries.append((arr_name, dwords, f"{entry_fn} ({target}, {len(dwords)} DWORDs, {slots})"))
        print(f"[OK]   {arr_name}: {len(dwords)} DWORDs ({slots})")

    hdr_out = OUT_DIR / "hdr_shaders.h"
    write_multi_shader_header(
        hdr_out,
        guard="SM5_HDR_SHADERS_H",
        banner="Precompiled Unified HDR PostFX Shaders (10 SM3.0 entry points via fxc /O3)",
        entries=hdr_entries,
    )
    print(f"[OK] {hdr_out.relative_to(ROOT)}: {len(hdr_entries)} shaders")


# ============================================================================
# Target 4: GTAO + Contact Shadows + Volumetrics Shaders (Phase 5G)
# ============================================================================
def build_lighting(fxc: Path) -> None:
    lit_hlsl = HLSL_DIR / "p2_lighting.hlsl"
    lit_specs = [
        ("vs_p2_fs",         "vs_3_0", "k_p2_vs_fs"),
        ("ps_p2_lin_depth",  "ps_3_0", "k_p2_ps_lin_depth"),
        ("ps_p2_depth_mip",  "ps_3_0", "k_p2_ps_depth_mip"),
        ("ps_p2_gtao_cs",    "ps_3_0", "k_p2_ps_gtao_cs"),
        ("ps_p2_bilateral",  "ps_3_0", "k_p2_ps_bilateral"),
        ("ps_p2_volumetric", "ps_3_0", "k_p2_ps_volumetric"),
        ("ps_p2_vol_blur",   "ps_3_0", "k_p2_ps_vol_blur"),
        ("ps_p2_composite",  "ps_3_0", "k_p2_ps_composite"),
        ("ps_p2_debug",      "ps_3_0", "k_p2_ps_debug"),
    ]
    lit_entries: list[tuple[str, list[int], str]] = []
    for entry_fn, target, arr_name in lit_specs:
        dwords, slots = compile_hlsl_fxc(fxc, lit_hlsl, entry_fn, target)
        lit_entries.append((arr_name, dwords, f"{entry_fn} ({target}, {len(dwords)} DWORDs, {slots})"))
        print(f"[OK]   {arr_name}: {len(dwords)} DWORDs ({slots})")

    lit_out = OUT_DIR / "p2_lighting_shaders.h"
    write_multi_shader_header(
        lit_out,
        guard="SM5_P2_LIGHTING_SHADERS_H",
        banner="Precompiled GTAO + Contact Shadows + Volumetrics Shaders (9 SM3.0 entry points via fxc /O3)",
        entries=lit_entries,
    )
    print(f"[OK] {lit_out.relative_to(ROOT)}: {len(lit_entries)} shaders")


# ============================================================================
# Shared LINKDATA.BIN Stock Shader Extractor (for PBR & Water VS translation)
# ============================================================================
def extract_stock_vs_from_linkdata(target_crcs: set[int]) -> dict[int, bytes]:
    if not LINKDATA.exists():
        raise FileNotFoundError(f"LINKDATA.BIN not found at {LINKDATA}")
    found: dict[int, bytes] = {}
    with LINKDATA.open("rb") as f:
        mm = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
        try:
            pos = 0
            while len(found) < len(target_crcs):
                idx = mm.find(b"LHSK", pos)
                if idx == -1:
                    break
                sz = struct.unpack_from("<I", mm, idx + 8)[0]
                blob = mm[idx : idx + sz]
                i = 32
                while i + 8 <= len(blob):
                    tok = struct.unpack_from("<I", blob, i)[0]
                    hi = tok & 0xFFFF0000
                    lo = tok & 0xFFFF
                    if hi == 0xFFFE0000 and 0x0101 <= lo <= 0x0300:
                        nt = struct.unpack_from("<I", blob, i + 4)[0] & 0xFFFF
                        if nt in (0xFFFE, 0x001F, 0x0051, 0x0052, 0x0053):
                            j = i + 4
                            ok = False
                            while j + 4 <= len(blob):
                                t = struct.unpack_from("<I", blob, j)[0]
                                op = t & 0xFFFF
                                if op == 0xFFFF:
                                    slen = (j + 4) - i
                                    sblob = blob[i : i + slen]
                                    crc = zlib.crc32(sblob) & 0xFFFFFFFF
                                    if crc in target_crcs and crc not in found:
                                        found[crc] = sblob
                                    i = j + 4
                                    ok = True
                                    break
                                elif op == 0xFFFE:
                                    j += 4 * (1 + ((t >> 16) & 0x7FFF))
                                else:
                                    j += 4 * (1 + ((t >> 24) & 0xF))
                            if ok:
                                continue
                    i += 4
                pos = idx + 4
        finally:
            mm.close()

    missing = target_crcs - set(found.keys())
    if missing:
        raise RuntimeError(f"Missing stock VS CRCs in LINKDATA.BIN: {[hex(x) for x in sorted(missing)]}")
    return found


# ============================================================================
# Target 5: PBR Material Shaders (Phase 5H: 11 ps_3_0 + 40 vs_3_0)
# ============================================================================
PBR_PS_SPECS = [
    # (stock_crc, family_id, sym_name, hlsl_entry, is_shadowed)
    (0x9FB4F212,  1, "k_pbr_ps_9fb4f212", "ps_p3_9fb4f212", 1),
    (0xA15A2283,  2, "k_pbr_ps_a15a2283", "ps_p3_a15a2283", 0),
    (0xE6B834AB,  3, "k_pbr_ps_e6b834ab", "ps_p3_e6b834ab", 1),
    (0x3CA86F66,  4, "k_pbr_ps_3ca86f66", "ps_p3_3ca86f66", 0),
    (0xD672DDB7,  5, "k_pbr_ps_d672ddb7", "ps_p3_d672ddb7", 1),
    (0xD796AC6C,  6, "k_pbr_ps_d796ac6c", "ps_p3_d796ac6c", 1),
    (0xDB47685D,  7, "k_pbr_ps_db47685d", "ps_p3_db47685d", 0),
    (0x66E09012,  8, "k_pbr_ps_66e09012", "ps_p3_66e09012", 0),
    (0xE2054D98,  9, "k_pbr_ps_e2054d98", "ps_p3_e2054d98", 0),
    (0x1DC21CBC, 10, "k_pbr_ps_1dc21cbc", "ps_p3_1dc21cbc", 0),
    (0x420DE9BD, 11, "k_pbr_ps_420de9bd", "ps_p3_420de9bd", 0),
]

PBR_VS_TARGETS = {
    # Family 1: RSTD + 13 RCSTD-C (Shadowed Characters/Cloth)
    0xC6C39137: (1, "rstd_sh"),
    0x0C08212D: (1, "cloth_sh"), 0x9403A2A1: (1, "cloth_sh"),
    0x88022254: (1, "cloth_sh"), 0x49509F2B: (1, "cloth_sh"),
    0xFD964929: (1, "cloth_sh"), 0x38DE0AFE: (1, "cloth_sh"),
    0x222CD3B0: (1, "cloth_sh"), 0xD64A09C6: (1, "cloth_sh"),
    0x329350A3: (1, "cloth_sh"), 0x471B5F75: (1, "cloth_sh"),
    0x6660EEBD: (1, "cloth_sh"), 0x03289B99: (1, "cloth_sh"),
    0x5D363B7D: (1, "cloth_sh"),
    # Family 2: RSTD_NS + 11 RCSTD_NS-C (Non-Shadowed Characters/Cloth)
    0xF0A6526B: (2, "rstd_ns"),
    0xCA99B292: (2, "cloth_ns"), 0xBB25F6D1: (2, "cloth_ns"),
    0xA667712E: (2, "cloth_ns"), 0x585D7E57: (2, "cloth_ns"),
    0x4A77A11D: (2, "cloth_ns"), 0x4945687C: (2, "cloth_ns"),
    0x5A736C0A: (2, "cloth_ns"), 0x49B8C009: (2, "cloth_ns"),
    0xFD6AB649: (2, "cloth_ns"), 0x1078931A: (2, "cloth_ns"),
    0xDE031038: (2, "cloth_ns"),
    # Family 3: STD Shadowed (StageObj main)
    0xD95C1E9F: (3, "std_sh"),
    # Family 4: STD Non-Shadowed
    0x16841759: (4, "std_ns_bspec"),
    0x82D434F7: (4, "std_ns_emis"),
    # Family 5: Untextured Lit StageObj Shadowed (D672DDB7)
    0x0B32F562: (5, "std_untex_sh"),
    # Family 6: Foliage/Billboards/T0 Shadowed (D796AC6C)
    0xF9EDD73C: (6, "stdb0_sh"),
    0xDF16EAD8: (6, "stdb2_sh"),
    0xD63367A9: (6, "stdt0_sh"),
    # Family 7: Foliage/Billboards/T0 Non-Shadowed (DB47685D)
    0xAF433FB7: (7, "stdb0_ns_zpush"),
    0xD076985E: (7, "stdb2_ns"),
    0xE8D56BF9: (7, "stdt0_ns"),
    # Family 8..11: Terrain (LND detail, LND base, LNDF far, LND simple)
    0xADD9CA27: (8,  "lnd_detail"),
    0x16EFC00A: (9,  "lnd_base"),
    0x0E302CBA: (10, "lndf_far"),
    0x957E67F9: (11, "lnd_simple"),
}

_VS30_OUT_DCLS = [
    "    dcl_position o0",
    "    dcl_texcoord0 o1",
    "    dcl_texcoord1 o2",
    "    dcl_texcoord2 o3",
    "    dcl_texcoord3 o4",
    "    dcl_texcoord4 o5",
    "    dcl_texcoord5 o6",
    "    dcl_texcoord6 o7",
    "    dcl_texcoord7 o8",
    "    dcl_texcoord8 o9",
]


def _parse_vs_header(asm_text: str):
    defs, dcls, body = [], [], []
    ctab = {}
    in_code = False
    for raw in asm_text.splitlines():
        s = raw.strip()
        if not s:
            continue
        if s.startswith("//"):
            m = re.match(r"//\s+(\w+)\s+([cb]\d+)\s+(\d+)", s)
            if m:
                ctab[m.group(1)] = (m.group(2), int(m.group(3)))
            continue
        if s == "vs_2_0":
            in_code = True
            continue
        if not in_code:
            continue
        if s.startswith("def "):
            defs.append("    " + s)
        elif s.startswith("dcl_"):
            dcls.append("    " + s)
        else:
            body.append("    " + s)
    return defs, dcls, body, ctab


def _emit_atmos_fog_block(
    r_to_eye: str,
    r_tmp1: str,
    r_tmp2: str,
    c_fog: int,
    c_scat: int,
    c_lit0: int,
    c_const_fog: str,
    o_trans: str,
    o_inscat: str,
    w_trans_src: str,
    w_inscat_src: str,
) -> list[str]:
    cs0 = f"c{c_scat}"
    cs1 = f"c{c_scat + 1}"
    cs2 = f"c{c_scat + 2}"
    cs3 = f"c{c_scat + 3}"
    return [
        f"    dp3 {r_tmp1}.w, {r_to_eye}, {r_to_eye}",
        f"    rsq {r_tmp2}.w, {r_tmp1}.w",
        f"    mul {r_tmp1}.w, {r_tmp1}.w, {r_tmp2}.w",
        f"    mul {r_tmp2}.xyz, {r_to_eye}, {r_tmp2}.w",
        f"    mad {r_tmp1}.w, c{c_fog}.x, {r_tmp1}.w, c{c_fog}.y",
        f"    mul {r_tmp1}.xyz, {r_tmp1}.w, {cs2}",
        f"    mul {r_tmp1}.xyz, {r_tmp1}, {c_const_fog}.y",
        f"    exp r11.x, {r_tmp1}.x",
        f"    exp r11.y, {r_tmp1}.y",
        f"    exp r11.z, {r_tmp1}.z",
        f"    min {o_trans}.xyz, r11, {c_const_fog}.x",
        f"    mov {o_trans}.w, {w_trans_src}",
        f"    dp3 {r_tmp1}.x, {r_tmp2}, c{c_lit0}",
        f"    mov {r_tmp1}.w, {cs0}.w",
        f"    mad {r_tmp1}.y, {r_tmp1}.w, {r_tmp1}.x, {cs1}.w",
        f"    mad {r_tmp1}.x, {r_tmp1}.x, {r_tmp1}.x, {c_const_fog}.x",
        f"    pow {r_tmp2}.x, {r_tmp1}.y, {c_const_fog}.z",
        f"    mul {r_tmp1}.xyz, {r_tmp1}.x, {cs0}",
        f"    mad {r_tmp1}.xyz, {cs1}, {r_tmp2}.x, {r_tmp1}",
        f"    add {o_inscat}.xyz, {r_tmp1}, {cs3}",
        f"    mov {o_inscat}.w, {w_inscat_src}",
    ]


def _translate_pbr_vs_to_vs30(crc: int, kind: str, asm_text: str) -> str:
    defs, dcls, body, ctab = _parse_vs_header(asm_text)

    extra_defs = [
        "    def c212, 1.0, 1.44269502, -1.5, 0.0",
        "    def c213, 0.0, 1.0, 2.0, 3.0",
    ]
    out = ["    vs_3_0"] + defs + extra_defs + dcls + _VS30_OUT_DCLS

    if kind in ("rstd_sh", "rstd_ns"):
        cut = next(i for i, l in enumerate(body) if "add r0.xyz, -r2, c167" in l)
        prefix = [l for l in body[:cut] if "oT0" not in l]
        out += prefix
        out += [
            "    mov r2.w, v0.w",
            "    dp4 o0.x, r2, c0",
            "    dp4 o0.y, r2, c1",
            "    dp4 o0.z, r2, c2",
            "    dp4 o0.w, r2, c3",
            "    mov o1.xy, v5",
            "    mov o1.z, c213.x",
            "    mov o1.w, c170.w",
        ]
        if kind == "rstd_sh":
            out += [
                "    dp4 o2.x, r2, c100",
                "    dp4 o2.y, r2, c101",
                "    dp4 o2.z, r2, c102",
                "    dp4 o2.w, r2, c103",
            ]
        else:
            out += ["    mov o2, c212.wwwx"]
        out += [
            "    mad r3, v4, c172.x, c172.w",
            "    mul o3, r3, c168",
            "    mad r3.xyz, c172.y, v4, c172.z",
            "    mul o4.xyz, r3, c169",
            "    mov o4.w, c212.x",
            "    mov o5.xyz, r1",
            "    mov o5.w, c212.w",
            "    add r0.xyz, -r2, c167",
            "    mov o6.xyz, -r0",
            "    mov o6.w, c212.w",
            "    mov o9.xyz, c170",
            "    mov o9.w, c212.w",
        ]
        out += _emit_atmos_fog_block("r0", "r3", "r4", 166, 174, 178, "c212", "o7", "o8", "c212.w", "c212.w")

    elif kind in ("cloth_sh", "cloth_ns"):
        lit_idx = next(i for i, l in enumerate(body) if ("-c178" in l or "-c179" in l))
        m_n = re.search(r"dp3\s+r\d+\.\w+,\s+(r\d+),\s+-c17[89]", body[lit_idx])
        assert m_n, f"Cannot find N_world reg in {crc:08X}: {body[lit_idx]}"
        r_nrm = m_n.group(1)

        pos_idx = next(i for i, l in enumerate(body) if "dp4 oPos.x," in l)
        m_p = re.search(r"dp4\s+oPos\.x,\s+(r\d+),\s+c0", body[pos_idx])
        assert m_p, f"Cannot find P_world reg in {crc:08X}: {body[pos_idx]}"
        r_pos = m_p.group(1)

        prefix = []
        v_already_sub = None
        for l in body[:lit_idx]:
            m_sub = re.match(r"\s*add\s+(r\d+)\.xyz,\s+-" + r_pos + r",\s+c167", l)
            if m_sub:
                v_already_sub = m_sub.group(1)
            prefix.append(l.replace("oPos.", "o0."))

        out += prefix
        out += [
            f"    mov o5.xyz, {r_nrm}",
            "    mov o5.w, c212.w",
        ]
        if v_already_sub is not None:
            out += [
                f"    mov r8.xyz, {v_already_sub}",
                "    mov o6.xyz, -r8",
                "    mov o6.w, c212.w",
            ]
        else:
            out += [
                f"    add r8.xyz, -{r_pos}, c167",
                "    mov o6.xyz, -r8",
                "    mov o6.w, c212.w",
            ]
        if kind == "cloth_sh":
            mw2s_reg = int(ctab["mW2S"][0][1:])
            out += [
                f"    dp4 o2.x, {r_pos}, c{mw2s_reg}",
                f"    dp4 o2.y, {r_pos}, c{mw2s_reg + 1}",
                f"    dp4 o2.z, {r_pos}, c{mw2s_reg + 2}",
                f"    dp4 o2.w, {r_pos}, c{mw2s_reg + 3}",
            ]
        else:
            out += ["    mov o2, c212.wwwx"]

        out += [
            "    mov o1.xy, v10",
            "    mov o1.z, c213.x",
            "    mov o1.w, c170.w",
            "    mad r9, v9, c172.x, c172.w",
            "    mul o3, r9, c168",
            "    mad r9.xyz, c172.y, v9, c172.z",
            "    mul o4.xyz, r9, c169",
            "    mov o4.w, c212.x",
            "    mov o9.xyz, c170",
            "    mov o9.w, c212.w",
        ]
        out += _emit_atmos_fog_block("r8", "r9", "r10", 166, 174, 178, "c212", "o7", "o8", "c212.w", "c212.w")

    elif kind == "std_sh":
        out += [
            "    dp4 r0.x, v0, c12",
            "    dp4 r0.y, v0, c13",
            "    dp4 r0.z, v0, c14",
            "    mov r0.w, v0.w",
            "    dp4 o0.x, r0, c4",
            "    dp4 o0.y, r0, c5",
            "    dp4 o0.z, r0, c6",
            "    dp4 o0.w, r0, c7",
            "    dp4 o2.x, r0, c8",
            "    dp4 o2.y, r0, c9",
            "    dp4 o2.z, r0, c10",
            "    dp4 o2.w, r0, c11",
            "    mov o1.xy, v3",
            "    mov o1.z, c213.y",
            "    mov o1.w, c23.w",
            "    mul o3, v2, c21",
            "    mul o4.xyz, v2, c22",
            "    if b0",
            "      mov o4.w, c212.x",
            "      mov o9.xyz, c23",
            "    else",
            "      mov o4.w, c212.w",
            "      mov o9.xyz, c212.w",
            "    endif",
            "    mov o9.w, c212.w",
            "    dp3 o5.x, v1, c12",
            "    dp3 o5.y, v1, c13",
            "    dp3 o5.z, v1, c14",
            "    mov o5.w, c212.w",
            "    add r1.xyz, -r0, c20",
            "    mov o6.xyz, -r1",
            "    mov o6.w, c212.w",
        ]
        out += _emit_atmos_fog_block("r1", "r2", "r3", 24, 0, 15, "c212", "o7", "o8", "c212.w", "c212.w")

    elif kind == "std_ns_bspec":
        out += [
            "    dp4 r0.x, v0, c8",
            "    dp4 r0.y, v0, c9",
            "    dp4 r0.z, v0, c10",
            "    mov r0.w, v0.w",
            "    dp4 o0.x, r0, c4",
            "    dp4 o0.y, r0, c5",
            "    dp4 o0.z, r0, c6",
            "    dp4 o0.w, r0, c7",
            "    mov o2, c212.wwwx",
            "    mov o1.xy, v3",
            "    mov o1.z, c213.y",
            "    mov o1.w, c19.w",
            "    mul o3, v2, c17",
            "    mul o4.xyz, v2, c18",
            "    if b0",
            "      mov o4.w, c212.x",
            "      mov o9.xyz, c19",
            "    else",
            "      mov o4.w, c212.w",
            "      mov o9.xyz, c212.w",
            "    endif",
            "    mov o9.w, c212.w",
            "    dp3 o5.x, v1, c8",
            "    dp3 o5.y, v1, c9",
            "    dp3 o5.z, v1, c10",
            "    mov o5.w, c212.w",
            "    add r1.xyz, -r0, c16",
            "    mov o6.xyz, -r1",
            "    mov o6.w, c212.w",
        ]
        out += _emit_atmos_fog_block("r1", "r2", "r3", 20, 0, 11, "c212", "o7", "o8", "c212.w", "c212.w")

    elif kind == "std_ns_emis":
        out += [
            "    dp4 r0.x, v0, c8",
            "    dp4 r0.y, v0, c9",
            "    dp4 r0.z, v0, c10",
            "    mov r0.w, v0.w",
            "    dp4 o0.x, r0, c4",
            "    dp4 o0.y, r0, c5",
            "    dp4 o0.z, r0, c6",
            "    dp4 o0.w, r0, c7",
            "    mov o2, c212.wwwx",
            "    mov o1.xy, v3",
            "    mov o1.z, c213.y",
            "    mov o1.w, c19.w",
            "    mul o3, v2, c17",
            "    mul o4.xyz, v2, c18",
            "    mov o4.w, c212.x",
            "    mov o9.xyz, c19",
            "    mov o9.w, c20.z",
            "    dp3 o5.x, v1, c8",
            "    dp3 o5.y, v1, c9",
            "    dp3 o5.z, v1, c10",
            "    mov o5.w, c212.w",
            "    add r1.xyz, -r0, c16",
            "    mov o6.xyz, -r1",
            "    mov o6.w, c212.w",
        ]
        out += _emit_atmos_fog_block("r1", "r2", "r3", 21, 0, 11, "c212", "o7", "o8", "c20.x", "c20.y")

    elif kind == "std_untex_sh":
        out += [
            "    dp4 r0.x, v0, c12",
            "    dp4 r0.y, v0, c13",
            "    dp4 r0.z, v0, c14",
            "    mov r0.w, v0.w",
            "    dp4 o0.x, r0, c4",
            "    dp4 o0.y, r0, c5",
            "    dp4 o0.z, r0, c6",
            "    dp4 o0.w, r0, c7",
            "    dp4 o2.x, r0, c8",
            "    dp4 o2.y, r0, c9",
            "    dp4 o2.z, r0, c10",
            "    dp4 o2.w, r0, c11",
            "    mov o1.xy, c212.ww",
            "    mov o1.z, c213.y",
            "    mov o1.w, c23.w",
            "    mul o3, v2, c21",
            "    mul o4.xyz, v2, c22",
            "    mov o4.w, c212.x",
            "    mov o9.xyz, c23",
            "    mov o9.w, c24.z",
            "    dp3 o5.x, v1, c12",
            "    dp3 o5.y, v1, c13",
            "    dp3 o5.z, v1, c14",
            "    mov o5.w, c212.w",
            "    add r1.xyz, -r0, c20",
            "    mov o6.xyz, -r1",
            "    mov o6.w, c212.w",
        ]
        out += _emit_atmos_fog_block("r1", "r2", "r3", 25, 0, 15, "c212", "o7", "o8", "c24.x", "c24.y")

    elif kind == "stdb0_sh":
        out += [
            "    mul r0.xyz, v4.y, c16",
            "    mad r0.xyz, v4.x, c15, r0",
            "    mad r0.xyz, v4.z, c17, r0",
            "    dp4 r1.x, v0, c12",
            "    dp4 r1.y, v0, c13",
            "    dp4 r1.z, v0, c14",
            "    add r0.xyz, r0, r1",
            "    mov r0.w, v0.w",
            "    dp4 o0.x, r0, c4",
            "    dp4 o0.y, r0, c5",
            "    dp4 o0.z, r0, c6",
            "    dp4 o0.w, r0, c7",
            "    dp4 o2.x, r0, c8",
            "    dp4 o2.y, r0, c9",
            "    dp4 o2.z, r0, c10",
            "    dp4 o2.w, r0, c11",
            "    mov o1.xy, v3",
            "    mov o1.z, c213.z",
            "    mov o1.w, c26.w",
            "    mul o3, v2, c24",
            "    mul o4.xyz, v2, c25",
            "    mov o4.w, c212.x",
            "    mov o9.xyz, c26",
            "    mov o9.w, c212.w",
            "    mul r1.xyz, v1.y, c16",
            "    mad r1.xyz, v1.x, c15, r1",
            "    mad o5.xyz, v1.z, c17, r1",
            "    mov o5.w, c212.w",
            "    add r1.xyz, -r0, c23",
            "    mov o6.xyz, -r1",
            "    mov o6.w, c212.w",
        ]
        out += _emit_atmos_fog_block("r1", "r2", "r3", 27, 0, 18, "c212", "o7", "o8", "c212.w", "c212.w")

    elif kind == "stdb0_ns_zpush":
        # AF433FB7: includes exact backdrop forest-wall c210.x pure oPos.z depth push along -c13
        out += [
            "    mul r0.xyz, v4.y, c12",
            "    mad r0.xyz, v4.x, c11, r0",
            "    mad r0.xyz, v4.z, c13, r0",
            "    dp4 r1.x, v0, c8",
            "    dp4 r1.y, v0, c9",
            "    dp4 r1.z, v0, c10",
            "    add r0.xyz, r0, r1",
            "    mov r0.w, v0.w",
            "    dp4 r6.x, r0, c4",
            "    dp4 r6.y, r0, c5",
            "    dp4 r6.z, r0, c6",
            "    dp4 r6.w, r0, c7",
            "    mov r2.x, c210.x",
            "    mad r1.xyz, -r2.x, c13, r0",
            "    mov r1.w, r0.w",
            "    dp4 r2.z, r1, c6",
            "    dp4 r2.w, r1, c7",
            "    max r2.w, r2.w, c212.x",
            "    rcp r2.w, r2.w",
            "    mul r2.z, r2.z, r2.w",
            "    min r2.z, r2.z, c212.x",
            "    mul r2.z, r2.z, r6.w",
            "    sge r2.x, r2.x, c212.x",
            "    sge r2.y, r6.w, c212.x",
            "    mul r2.x, r2.x, r2.y",
            "    add r2.z, r2.z, -r6.z",
            "    mad r6.z, r2.x, r2.z, r6.z",
            "    mov o0, r6",
            "    mov o2, c212.wwwx",
            "    mov o1.xy, v3",
            "    mov o1.z, c213.z",
            "    mov o1.w, c22.w",
            "    mul o3, v2, c20",
            "    mul o4.xyz, v2, c21",
            "    mov o4.w, c212.x",
            "    mov o9.xyz, c22",
            "    mov o9.w, c212.w",
            "    mul r1.xyz, v1.y, c12",
            "    mad r1.xyz, v1.x, c11, r1",
            "    mad o5.xyz, v1.z, c13, r1",
            "    mov o5.w, c212.w",
            "    add r1.xyz, -r0, c19",
            "    mov o6.xyz, -r1",
            "    mov o6.w, c212.w",
        ]
        out += _emit_atmos_fog_block("r1", "r2", "r3", 23, 0, 14, "c212", "o7", "o8", "c212.w", "c212.w")

    elif kind in ("stdb2_sh", "stdb2_ns"):
        is_sh = (kind == "stdb2_sh")
        c_l2w = 12 if is_sh else 8
        c_lit = 15 if is_sh else 11
        c_eye = 20 if is_sh else 16
        c_dif = 21 if is_sh else 17
        c_amb = 22 if is_sh else 18
        c_spc = 23 if is_sh else 19
        c_fog = 24 if is_sh else 20
        c_bbp = 25 if is_sh else 21
        c_bby = 26 if is_sh else 22
        out += [
            f"    dp4 r0.x, v0, c{c_l2w}",
            f"    dp4 r0.y, v0, c{c_l2w + 1}",
            f"    dp4 r0.z, v0, c{c_l2w + 2}",
            f"    add r1.xyz, -r0.yzxw, c{c_bbp}.yzxw",
            f"    mul r2.xyz, r1, c{c_bby}.zxyw",
            f"    mad r1.xyz, c{c_bby}.yzxw, r1.yzxw, -r2",
            "    nrm r2.xyz, r1",
            f"    mul r1.xyz, r2.zxyw, c{c_bby}.yzxw",
            f"    mad r1.xyz, r2.yzxw, c{c_bby}.zxyw, -r1",
            f"    mul r3.xyz, v4.y, c{c_bby}",
            "    mad r3.xyz, v4.x, r2, r3",
            "    mad r3.xyz, v4.z, r1, r3",
            "    add r0.xyz, r0, r3",
            "    mov r0.w, v0.w",
            "    dp4 o0.x, r0, c4",
            "    dp4 o0.y, r0, c5",
            "    dp4 o0.z, r0, c6",
            "    dp4 o0.w, r0, c7",
        ]
        if is_sh:
            out += [
                "    dp4 o2.x, r0, c8",
                "    dp4 o2.y, r0, c9",
                "    dp4 o2.z, r0, c10",
                "    dp4 o2.w, r0, c11",
            ]
        else:
            out += ["    mov o2, c212.wwwx"]
        out += [
            "    mov o1.xy, v3",
            "    mov o1.z, c213.z",
            f"    mov o1.w, c{c_spc}.w",
            f"    mul o3, v2, c{c_dif}",
            f"    mul o4.xyz, v2, c{c_amb}",
            "    mov o4.w, c212.x",
            f"    mov o9.xyz, c{c_spc}",
            "    mov o9.w, c212.w",
            f"    mul r3.xyz, v1.y, c{c_bby}",
            "    mad r2.xyz, v1.x, r2, r3",
            "    mad o5.xyz, v1.z, r1, r2",
            "    mov o5.w, c212.w",
            f"    add r1.xyz, -r0, c{c_eye}",
            "    mov o6.xyz, -r1",
            "    mov o6.w, c212.w",
        ]
        out += _emit_atmos_fog_block("r1", "r2", "r3", c_fog, 0, c_lit, "c212", "o7", "o8", "c212.w", "c212.w")

    elif kind in ("stdt0_sh", "stdt0_ns"):
        is_sh = (kind == "stdt0_sh")
        c_l2w = 12 if is_sh else 8
        c_lit = 15 if is_sh else 11
        c_eye = 20 if is_sh else 16
        c_dif = 21 if is_sh else 17
        c_amb = 22 if is_sh else 18
        c_spc = 23 if is_sh else 19
        c_fog = 24 if is_sh else 20
        c_trs = 25 if is_sh else 21
        out += [
            "    mov r0.w, v0.w",
            f"    dp4 r0.x, v0, c{c_l2w}",
            f"    dp4 r0.y, v0, c{c_l2w + 1}",
            f"    dp4 r0.z, v0, c{c_l2w + 2}",
            "    dp4 o0.x, r0, c4",
            "    dp4 o0.y, r0, c5",
            "    dp4 o0.z, r0, c6",
            "    dp4 o0.w, r0, c7",
        ]
        if is_sh:
            out += [
                "    dp4 o2.x, r0, c8",
                "    dp4 o2.y, r0, c9",
                "    dp4 o2.z, r0, c10",
                "    dp4 o2.w, r0, c11",
            ]
        else:
            out += ["    mov o2, c212.wwwx"]
        out += [
            f"    add o1.xy, v3, c{c_trs}",
            "    mov o1.z, c213.y",
            f"    mov o1.w, c{c_spc}.w",
            f"    mul o3, v2, c{c_dif}",
            f"    mul o4.xyz, v2, c{c_amb}",
            "    mov o4.w, c212.x",
            f"    mov o9.xyz, c{c_spc}",
            "    mov o9.w, c212.w",
            f"    dp3 o5.x, v1, c{c_l2w}",
            f"    dp3 o5.y, v1, c{c_l2w + 1}",
            f"    dp3 o5.z, v1, c{c_l2w + 2}",
            "    mov o5.w, c212.w",
            f"    add r1.xyz, -r0, c{c_eye}",
            "    mov o6.xyz, -r1",
            "    mov o6.w, c212.w",
        ]
        out += _emit_atmos_fog_block("r1", "r2", "r3", c_fog, 0, c_lit, "c212", "o7", "o8", "c212.w", "c212.w")

    elif kind in ("lnd_detail", "lnd_base", "lndf_far", "lnd_simple"):
        cut = next(i for i, l in enumerate(body) if "add r0.xyz, -r0, c104" in l)
        prefix = [
            l.replace("oPos.", "o0.").replace("oT0.", "o1.").replace("oT1.", "o2.")
            for l in body[:cut]
        ]
        out += prefix

        if kind == "lnd_detail":
            out += [
                "    mov o0.w, r0.w",
                "    add r2.x, r0.w, -c12.y",
                "    mul r2.x, r2.x, c12.x",
                "    mul r3, v4, c105",
                "    mov o3.xyz, r3",
                "    mov o3.w, r2.x",
                "    mul o4.xyz, v4, c106",
                "    mov o4.w, c107.w",
                "    mov o9.xyz, c107",
                "    mov o9.w, c212.x",
            ]
            w_trans = "r3.w"
        elif kind == "lnd_base":
            out += [
                "    mov o0.w, r0.w",
                "    mov o2, c212.wwww",
                "    add r2.x, r0.w, -c10.y",
                "    mul r2.x, r2.x, c10.x",
                "    mul r3, v4, c105",
                "    mov o3.xyz, r3",
                "    mov o3.w, r2.x",
                "    mul o4.xyz, v4, c106",
                "    mov o4.w, c107.w",
                "    mov o9.xyz, c107",
                "    mov o9.w, c212.x",
            ]
            w_trans = "r3.w"
        elif kind == "lndf_far":
            out += [
                "    mov o2.zw, c212.ww",
                "    mov o3.xyz, c105",
                "    mov o3.w, c212.w",
                "    mov o4.xyz, c106",
                "    mov o4.w, c212.w",
                "    mov o9, c212.wwww",
            ]
            w_trans = "c105.w"
        else:
            out += [
                "    mov o2, c212.wwww",
                "    mul r3, v4, c105",
                "    mov o3.xyz, r3",
                "    mov o3.w, c212.w",
                "    mul o4.xyz, v4, c106",
                "    mov o4.w, c212.w",
                "    mov o9, c212.wwww",
            ]
            w_trans = "r3.w"

        out += [
            "    dp3 o5.x, v1, c4",
            "    dp3 o5.y, v1, c5",
            "    dp3 o5.z, v1, c6",
            "    mov o5.w, c212.w",
            "    add r1.xyz, -r0, c104",
            "    mov o6.xyz, -r1",
            "    mov o6.w, c212.w",
        ]
        out += _emit_atmos_fog_block("r1", "r2", "r4", 7, 120, 114, "c212", "o7", "o8", w_trans, "c212.w")
    else:
        raise ValueError(f"Unknown PBR VS kind: {kind}")

    return "\n".join(out) + "\n"


def build_pbr(fxc: Path) -> None:
    pbr_hlsl = HLSL_DIR / "p3_pbr.hlsl"
    entries: list[tuple[str, list[int], str]] = []
    ps_rows = []
    vs_rows = []

    print("=== Compiling 11 PBR Pixel Shaders (fxc /O3 /T ps_3_0) ===")
    for crc, fam, sym, entry_fn, is_sh in PBR_PS_SPECS:
        dwords, slots = compile_hlsl_fxc(fxc, pbr_hlsl, entry_fn, "ps_3_0")
        entries.append((sym, dwords, f"{entry_fn} (stock CRC 0x{crc:08X}, fam={fam}, {len(dwords)} DWORDs, {slots})"))
        ps_rows.append((crc, fam, sym, len(dwords), is_sh))
        print(f"[OK]   {sym:<20s} (CRC {crc:08X} fam={fam:2d}): {len(dwords):4d} DWORDs ({slots})")

    print("=== Translating & Assembling 40 PBR Vertex Shaders (vs_3_0) ===")
    stock_vss = extract_stock_vs_from_linkdata(set(PBR_VS_TARGETS.keys()))
    for crc, (fam, kind) in sorted(PBR_VS_TARGETS.items(), key=lambda kv: (kv[1][0], kv[0])):
        stock_asm = disassemble_d3d9_bc(stock_vss[crc])
        vs30_src = _translate_pbr_vs_to_vs30(crc, kind, stock_asm)
        dwords = assemble_d3d9_asm(vs30_src.encode("ascii"))
        chk_txt = disassemble_d3d9_bc(struct.pack(f"<{len(dwords)}I", *dwords))
        m = re.search(r"approximately .+", chk_txt)
        slots = m.group(0).strip() if m else "ok"
        sym = f"k_pbr_vs_{crc:08x}"
        entries.append((sym, dwords, f"{sym} (stock CRC 0x{crc:08X}, fam={fam}, {kind}, {len(dwords)} DWORDs, {slots})"))
        vs_rows.append((crc, fam, sym, len(dwords), kind))
        print(f"[OK]   {sym:<20s} (fam={fam:2d} {kind:<14s}): {len(dwords):4d} DWORDs ({slots})")

    footer = [
        "typedef struct gfx_pbr_ps_desc_s {",
        "    uint32_t     crc;",
        "    uint8_t      family;",
        "    uint8_t      is_shadowed;",
        "    uint16_t     ndwords;",
        "    const DWORD *bc;",
        "} gfx_pbr_ps_desc_t;",
        "",
        f"#define GFX_PBR_PS_COUNT {len(ps_rows)}",
        "static const gfx_pbr_ps_desc_t k_pbr_ps_descs[GFX_PBR_PS_COUNT] = {",
    ]
    for crc, fam, sym, ndw, is_sh in ps_rows:
        footer.append(f"    {{ 0x{crc:08X}u, {fam:2d}u, {is_sh}u, {ndw:4d}u, {sym} }},")
    footer += [
        "};",
        "",
        "typedef struct gfx_pbr_vs_desc_s {",
        "    uint32_t     crc;",
        "    uint8_t      family;",
        "    uint8_t      _pad;",
        "    uint16_t     ndwords;",
        "    const DWORD *bc;",
        "} gfx_pbr_vs_desc_t;",
        "",
        f"#define GFX_PBR_VS_COUNT {len(vs_rows)}",
        "static const gfx_pbr_vs_desc_t k_pbr_vs_descs[GFX_PBR_VS_COUNT] = {",
    ]
    for crc, fam, sym, ndw, kind in vs_rows:
        footer.append(f"    {{ 0x{crc:08X}u, {fam:2d}u, 0u, {ndw:4d}u, {sym} }}, /* {kind} */")
    footer.append("};")

    pbr_out = OUT_DIR / "p3_pbr_shaders.h"
    write_multi_shader_header(
        pbr_out,
        guard="SM5_P3_PBR_SHADERS_H",
        banner="Precompiled Per-Pixel GGX PBR + BC5 Normal Map Shaders (11 ps_3_0 + 40 vs_3_0)",
        entries=entries,
        extra_footer=footer,
    )
    print(f"[OK] {pbr_out.relative_to(ROOT)}: {len(ps_rows)} PS + {len(vs_rows)} VS ({len(entries)} shaders)")


# ============================================================================
# Target 6: Physical Water Shaders (Phase 5H: 2 vs_3_0 + 1 fs vs_3_0 + 6 ps_3_0)
# ============================================================================
WATER_VS_SPECS = [
    # (stock_crc, sym_name, clip_tc_idx, clip_oreg)
    (0xE9B1FE3A, "k_water_vs_sh", 6, "o10"),
    (0xE87C3424, "k_water_vs_ns", 5, "o9"),
]

WATER_HLSL_SPECS = [
    ("vs_p3_water_fs",           "vs_3_0", "k_water_vs_fs"),
    ("ps_p3_water_depth_lin",    "ps_3_0", "k_water_ps_depth_lin"),
    ("ps_p3_water_depth_half",   "ps_3_0", "k_water_ps_depth_half"),
    ("ps_p3_water_53a40f31",     "ps_3_0", "k_water_ps_sh_prod"),
    ("ps_p3_water_53a40f31_dbg", "ps_3_0", "k_water_ps_sh_dbg"),
    ("ps_p3_water_ebaa02ee",     "ps_3_0", "k_water_ps_ns_prod"),
    ("ps_p3_water_ebaa02ee_dbg", "ps_3_0", "k_water_ps_ns_dbg"),
]


def _patch_water_vs_asm(stock_asm: str, clip_tc_idx: int, clip_oreg: str) -> str:
    """Mechanically add `dcl_texcoord{clip_tc_idx} {clip_oreg}` and output exact P_clip."""
    out_lines: list[str] = []
    inserted_dcl = False
    replaced_opos = 0
    for raw in stock_asm.splitlines():
        line = raw.rstrip()
        if line.lstrip().startswith("//") or line.strip() == "":
            continue
        out_lines.append(line)
        if not inserted_dcl and line.strip().startswith("dcl_color1 "):
            out_lines.append(f"    dcl_texcoord{clip_tc_idx} {clip_oreg}")
            inserted_dcl = True
        elif line.strip().startswith("dp4 o0."):
            comp = line.strip().split("o0.")[1][0]
            out_lines[-1] = line.replace(f"o0.{comp}", f"r2.{comp}")
            replaced_opos += 1
            if replaced_opos == 4:
                out_lines.append("    mov o0, r2")
                out_lines.append(f"    mov {clip_oreg}, r2")
    if not inserted_dcl or replaced_opos != 4:
        raise RuntimeError(f"Water VS patch failed: dcl={inserted_dcl} opos={replaced_opos}")
    return "\n".join(out_lines) + "\n"


def build_water(fxc: Path) -> None:
    water_hlsl = HLSL_DIR / "p3_water.hlsl"
    entries: list[tuple[str, list[int], str]] = []

    print("=== Translating & Compiling 9 Physical Water Shaders (SM3.0) ===")
    stock_vss = extract_stock_vs_from_linkdata({spec[0] for spec in WATER_VS_SPECS})
    for crc, sym, tc_idx, oreg in WATER_VS_SPECS:
        stock_asm = fxc_dumpbin(fxc, stock_vss[crc])
        patched = _patch_water_vs_asm(stock_asm, tc_idx, oreg)
        dwords = assemble_d3d9_asm(patched.encode("ascii"))
        chk_txt = fxc_dumpbin(fxc, struct.pack(f"<{len(dwords)}I", *dwords))
        m = re.search(r"approximately \d+ instruction slots.*", chk_txt)
        slots = m.group(0).strip() if m else "ok"
        entries.append((sym, dwords, f"{sym} (stock CRC 0x{crc:08X}, vs_3_0, {len(dwords)} DWORDs, {slots})"))
        print(f"[OK]   {sym:<22s} (vs_3_0): {len(dwords):4d} DWORDs ({slots})")

    for entry_fn, target, sym in WATER_HLSL_SPECS:
        dwords, slots = compile_hlsl_fxc(fxc, water_hlsl, entry_fn, target)
        m = re.search(r"approximately (\d+) instruction slots", slots)
        if target == "ps_3_0" and m and int(m.group(1)) > 512:
            raise RuntimeError(f"{entry_fn} exceeds ps_3_0 512 slot limit: {slots}")
        entries.append((sym, dwords, f"{entry_fn} ({target}, {len(dwords)} DWORDs, {slots})"))
        print(f"[OK]   {sym:<22s} ({target}): {len(dwords):4d} DWORDs ({slots})")

    header_defs = [
        "#define GFX_WATER_VS_SH_CRC  0xE9B1FE3Au /* Water_3_0.g1s VS (shadowed) */",
        "#define GFX_WATER_VS_NS_CRC  0xE87C3424u /* WaterNS_3_0.g1s VS (non-shadowed) */",
        "#define GFX_WATER_PS_SH_CRC  0x53A40F31u /* Water_3_0.g1s PS (shadowed) */",
        "#define GFX_WATER_PS_NS_CRC  0xEBAA02EEu /* WaterNS_3_0.g1s PS (non-shadowed) */",
    ]
    water_out = OUT_DIR / "p3_water_shaders.h"
    write_multi_shader_header(
        water_out,
        guard="SM5_P3_WATER_SHADERS_H",
        banner="Precompiled Physical Water Shaders (2 Water vs_3_0 + 1 FS vs_3_0 + 6 ps_3_0)",
        entries=entries,
        extra_header=header_defs,
    )
    print(f"[OK] {water_out.relative_to(ROOT)}: {len(entries)} shaders")


# ============================================================================
# Target 7: In-Game Overlay UI SDF & Glyph Shaders (Phase 7B: 1 vs_3_0 + 1 ps_3_0)
# ============================================================================
OVERLAY_HLSL_SPECS = [
    ("vs_overlay_ui", "vs_3_0", "k_overlay_ui_vs"),
    ("ps_overlay_ui", "ps_3_0", "k_overlay_ui_ps"),
]


def build_overlay(fxc: Path) -> None:
    overlay_hlsl = HLSL_DIR / "overlay_ui.hlsl"
    entries: list[tuple[str, list[int], str]] = []

    print("=== Compiling 2 Overlay UI Shaders (SM3.0 SDF + Glyph) ===")
    for entry_fn, target, sym in OVERLAY_HLSL_SPECS:
        dwords, slots = compile_hlsl_fxc(fxc, overlay_hlsl, entry_fn, target)
        entries.append((sym, dwords, f"{entry_fn} ({target}, {len(dwords)} DWORDs, {slots})"))
        print(f"[OK]   {sym:<22s} ({target}): {len(dwords):4d} DWORDs ({slots})")

    overlay_out = OUT_DIR / "overlay_ui_shaders.h"
    write_multi_shader_header(
        overlay_out,
        guard="SM5_OVERLAY_UI_SHADERS_H",
        banner="Precompiled SM3.0 In-Game Overlay UI Shaders (vs_3_0 with -0.5 offset + ps_3_0 SDF/Glyph)",
        entries=entries,
    )
    print(f"[OK] {overlay_out.relative_to(ROOT)}: {len(entries)} shaders")


def main() -> int:
    parser = argparse.ArgumentParser(description="Offline shader compiler/assembler for _sm5mod")
    parser.add_argument(
        "--target",
        choices=["all", "tree", "shadow", "hdr", "lighting", "pbr", "water", "overlay"],
        default="all",
        help="Shader target group to build (default: all)",
    )
    args = parser.parse_args()

    OUT_DIR.mkdir(parents=True, exist_ok=True)
    need_fxc = args.target in ("all", "shadow", "hdr", "lighting", "pbr", "water", "overlay")
    fxc = find_fxc() if need_fxc else Path()

    if args.target in ("all", "tree"):
        build_tree()
    if args.target in ("all", "shadow"):
        build_shadow(fxc)
    if args.target in ("all", "hdr"):
        build_hdr(fxc)
    if args.target in ("all", "lighting"):
        build_lighting(fxc)
    if args.target in ("all", "pbr"):
        build_pbr(fxc)
    if args.target in ("all", "water"):
        build_water(fxc)
    if args.target in ("all", "overlay"):
        build_overlay(fxc)
    return 0


if __name__ == "__main__":
    sys.exit(main())
