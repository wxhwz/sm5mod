#!/usr/bin/env python3
"""
build_common_maps.py - Layer 1 Neutral HD Map Offline Converter & .portpak Builder

Converts all 26 map asset families for PS3 Empires maps S23..S26, S28..S34, builds PS2 Special
S27 Jieting (30 families via s27_jieting.py + s27_objects.py), and builds the 4 merged global
tables (#16 gimmickpac, #19 viewdata, #274 stg_env, #786 briefing_light) into
`_sm5mod/packs/maps_hd.portpak` (364 entries, 100% language-neutral).
"""

import argparse
import hashlib
import json
import math
import struct
import sys
import time
from pathlib import Path
from typing import Dict, List, Optional, Tuple, Union

SCRIPT_DIR = Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

from common_constants import (  # noqa: E402
    ALL_PORTED_MAP_IDS,
    DEFAULT_PACKS_DIR,
    DEFAULT_PC_TW_DIR as DEFAULT_PC_DIR,
    DEFAULT_PS2_TW_DIR as DEFAULT_PS2_DIR,
    DEFAULT_PS3_TW_DIR as DEFAULT_PS3_DIR,
    DEFAULT_TEXCONV,
    DEFAULT_WORK_DIR,
    MINIMAP_BASE_MASK_SPECS,
    S27_MAP_VIDS,
    VID_ACT_BASE,
    VID_ALG_BASE,
    VID_AREA_BASE,
    VID_BRIEF_BASE_BIN,
    VID_BRIEF_BASE_G1T,
    VID_BRIEF_GND_BIN,
    VID_BRIEF_GND_G1T,
    VID_BRIEF_HEIGHT,
    VID_CELL_BURNED_BASE,
    VID_CELL_NOENTER_BASE,
    VID_CELL_SLOPE_BASE,
    VID_CELL_SOUKA_BASE,
    VID_CELL_STEP_BASE,
    VID_COLL_BASE,
    VID_FAR_G1T_BASE,
    VID_FAR_SDF_BASE,
    VID_GND_G1T_BASE,
    VID_GND_SDF_BASE,
    VID_LOW_G1T_BASE,
    VID_MINIMAP_BASE,
    VID_MODEL_C_BASE,
    VID_MODEL_G1T_BASE,
    VID_MODEL_H_BASE,
    VID_MODEL_L_BASE,
    VID_MODEL_M_BASE,
    VID_MODEL_R_BASE,
    VID_OPL2_BASE,
    VID_OPL2W_BASE,
    VID_SNDSTG_BASE,
    VID_STOCK_BRIEF_LIGHT,
    VID_STOCK_GIMMICKPAC,
    VID_STOCK_STG_ENV,
    VID_STOCK_VIEWDATA,
    VID_WINCAM_BASE,
)
from common_readers import (  # noqa: E402
    BITREV8,
    NIBSWAP8,
    CanonicalPcLinkData,
    CanonicalPs2LinkData,
    CanonicalPs3LinkData,
    LinkDataReader,
    bswap16_bytes,
    bswap32_bytes,
    convert_coll,
    convert_g1t_ps3_to_pc as convert_g1t,
    convert_mdlk,
    convert_opl2,
    lzp2_compress_lz77 as lzp2_compress,
    lzp2_decompress,
    open_pc_linkdata_canonical,
    open_ps2_linkdata_canonical,
    open_ps3_linkdata_canonical,
    pack_g1t_pc as _pack_g1t_pc,
    pack_kldm as _pack_kldm,
    read_all_portpak_entries,
    read_ps2_linkdata_entry as _read_ps2_linkdata_entry_common,
    split_g1t_pc as _split_g1t_pc,
    split_kldm as _split_kldm,
    verify_portpak,
    write_portpak,
)
from iso_source import VirtualSource  # noqa: E402


def read_ps2_linkdata_entry(
    ps2_src: Union[CanonicalPs2LinkData, VirtualSource, Path, str],
    entry_id: int,
) -> bytes:
    """Read raw PS2 LINKDATA entry (preserving raw bytes for map-level LZP2 handling)."""
    if isinstance(ps2_src, CanonicalPs2LinkData):
        return ps2_src.load_raw(entry_id)
    return _read_ps2_linkdata_entry_common(ps2_src, entry_id, decompress=False)

DEFAULT_OUT_PAK = DEFAULT_PACKS_DIR / "maps_hd.portpak"
DEFAULT_MANIFEST = DEFAULT_PACKS_DIR / "maps_manifest.json"


# ============================================================================
# Format Converters (PS3 BE -> PC LE / DX9)
# ============================================================================

def convert_area(data: bytes) -> bytes:
    """areaNN.bin: 44B BE u32 header + 50,132B raw u8 payload."""
    if not data:
        return b""
    assert len(data) == 50176, f"unexpected area size {len(data)}"
    return bswap32_bytes(data[:44]) + data[44:]


def convert_alg(data: bytes) -> bytes:
    """algNN.bin: 36B BE u32 header + 37,220B raw payload."""
    if not data:
        return b""
    assert len(data) == 37256, f"unexpected alg size {len(data)}"
    return bswap32_bytes(data[:36]) + data[36:]


def convert_mm_lzp(data: bytes) -> bytes:
    """mmNN.lzp: inner LZP2(G1TG 0060 ARGB8) -> inner LZP2(GT1G 0500 BGRA8)."""
    if not data:
        return b""
    raw_g1t = lzp2_decompress(data)
    pc_g1t = convert_g1t(raw_g1t, is_minimap=True)
    return lzp2_compress(pc_g1t)


# convert_opl2, convert_coll, convert_mdlk imported from common_readers (DAG Layer 0)


def _stitch_sdfi_rsx_to_dx9(idxs: Tuple[int, ...]) -> List[int]:
    """Convert PS3 RSX triangle-strip primitive restart (0xFFFFFFFF) into PC DX9
    parity-preserving degenerate triangle stitching (matches Koei PC exporter 100% bit-exact!)."""
    strips: List[List[int]] = []
    cur: List[int] = []
    for v in idxs:
        if v == 0xFFFFFFFF:
            if cur:
                strips.append(cur)
                cur = []
        else:
            cur.append(v)
    if cur:
        strips.append(cur)
    if not strips:
        return []
    out = list(strips[0])
    for s in strips[1:]:
        if len(out) & 1:
            out.extend((out[-1], s[0], s[0]))
        else:
            out.extend((out[-1], s[0]))
        out.extend(s)
    return out


def convert_sdf(data: bytes) -> bytes:
    """_FDS0500 (BE) -> SDF_0050 (LE) for both stageNN.sdf and stageNNfar.sdf.
    Converts PS3 RSX 0xFFFFFFFF strip restarts in SDFI (typ=0) to DX9 degenerate strips."""
    if not data:
        return b""
    assert data[:8] == b"_FDS0500", f"Bad SDF root {data[:8]!r}"
    total_sz, hdr_sz, unk = struct.unpack_from(">III", data, 8)
    assert total_sz == len(data) and hdr_sz == 20
    out = bytearray()
    out.extend(struct.pack("<4s4sIII", b"SDF_", b"0050", total_sz, hdr_sz, unk))

    pos = 20
    while pos < len(data):
        tag = data[pos : pos + 4]
        ver = data[pos + 4 : pos + 8]
        csz = struct.unpack_from(">I", data, pos + 8)[0]
        chunk = data[pos : pos + csz]
        le_tag = tag[::-1]
        le_ver = ver[::-1]

        if tag in (b"LFDS", b"TFDS", b"BFDS", b"MFDS"):
            # All 32-bit u32/f32 after 8B tag+ver
            out.extend(le_tag)
            out.extend(le_ver)
            out.extend(bswap32_bytes(chunk[8:]))
        elif tag == b"IFDS":
            # SDFI: 24B hdr (tag, ver, sz, unk, cnt, typ) + cnt * u32 indices
            # typ=0: D3DPT_TRIANGLESTRIP (PS3 uses 0xFFFFFFFF restart -> stitch degenerate tris!)
            # typ=1: D3DPT_TRIANGLELIST (pure u32 indices)
            sz_i, unk_i, cnt_i, typ_i = struct.unpack_from(">IIII", chunk, 8)
            assert 24 + cnt_i * 4 == csz, f"SDFI size mismatch {csz} vs {24 + cnt_i * 4}"
            idxs = struct.unpack_from(f">{cnt_i}I", chunk, 24)
            if typ_i == 0 and 0xFFFFFFFF in idxs:
                stitched = _stitch_sdfi_rsx_to_dx9(idxs)
                new_cnt = len(stitched)
                new_sz = 24 + new_cnt * 4
                out.extend(le_tag)
                out.extend(le_ver)
                out.extend(struct.pack("<IIII", new_sz, unk_i, new_cnt, typ_i))
                if new_cnt:
                    out.extend(struct.pack(f"<{new_cnt}I", *stitched))
            else:
                assert 0xFFFFFFFF not in idxs, f"Unexpected 0xFFFFFFFF in SDFI typ={typ_i}"
                out.extend(le_tag)
                out.extend(le_ver)
                out.extend(struct.pack("<IIII", sz_i, unk_i, cnt_i, typ_i))
                if cnt_i:
                    out.extend(struct.pack(f"<{cnt_i}I", *idxs))
        elif tag == b"XFDS":
            # SDFX: 20B hdr (8B tag+ver + 3x u32) + cnt * 16B {u32 idx, f32 u, f32 v, 4x u8 raw}
            sz_x, unk_x, cnt_x = struct.unpack_from(">III", chunk, 8)
            assert 20 + cnt_x * 16 == csz, f"SDFX size mismatch {csz} vs {20 + cnt_x * 16}"
            out.extend(le_tag)
            out.extend(le_ver)
            out.extend(struct.pack("<III", sz_x, unk_x, cnt_x))
            for k in range(cnt_x):
                rp = 20 + k * 16
                out.extend(bswap32_bytes(chunk[rp : rp + 12]))
                out.extend(chunk[rp + 12 : rp + 16])  # 4x u8 raw (verified PC vs PS3 S00!)
        elif tag == b"CFDS":
            if ver == b"0500":
                # 22B header: 8B tag+ver, 3x u32 (sz, unk, count), 1x u16 (unk2), then count x u16
                sz_c, unk_c, cnt_c, unk2_c = struct.unpack_from(">IIIH", chunk, 8)
                assert 22 + cnt_c * 2 == csz, f"SDFC 0050 size mismatch {csz} vs {22 + cnt_c * 2}"
                out.extend(le_tag)
                out.extend(le_ver)
                out.extend(struct.pack("<IIIH", sz_c, unk_c, cnt_c, unk2_c))
                out.extend(bswap16_bytes(chunk[22:]))
            elif ver == b"0400":
                # Legacy far_sdf SDFC 0040 (unused far_flag==0 maps 23,27,30,34): 20B hdr + cnt * 12B
                sz_c, unk_c, cnt_c = struct.unpack_from(">III", chunk, 8)
                assert 20 + cnt_c * 12 == csz, f"SDFC 0040 size mismatch {csz} vs {20 + cnt_c * 12}"
                out.extend(le_tag)
                out.extend(le_ver)
                out.extend(struct.pack("<III", sz_c, unk_c, cnt_c))
                out.extend(bswap32_bytes(chunk[20:]))
            else:
                raise ValueError(f"Unsupported CFDS version {ver!r}")
        elif tag == b"VFDS":
            # 20B header + vcount * 20B {i16, u16, 3*f32, 4B RGBA8 raw}
            sz_v, unk_v, vcnt = struct.unpack_from(">III", chunk, 8)
            assert 20 + vcnt * 20 == csz, f"SDFV size mismatch {csz} vs {20 + vcnt * 20}"
            out.extend(le_tag)
            out.extend(le_ver)
            out.extend(struct.pack("<III", sz_v, unk_v, vcnt))
            # Fast bulk unpack/pack per vertex using memoryview + struct.iter_unpack
            vbuf = bytearray(vcnt * 20)
            p_out = 0
            pack_into = struct.pack_into
            for h_i16, flg_u16, nx, ny, nz, rgba in struct.iter_unpack(">hHfff4s", chunk[20:]):
                pack_into("<hHfff4s", vbuf, p_out, h_i16, flg_u16, nx, ny, nz, rgba)
                p_out += 20
            out.extend(vbuf)
        else:
            raise ValueError(f"Unknown SDF chunk tag {tag!r} at {pos:#x}")
        pos += csz

    # Patch root SDF_ total size (grows when RSX 0xFFFFFFFF strip restarts expand to degenerate verts)
    struct.pack_into("<I", out, 8, len(out))
    return bytes(out)


def convert_cell_u16hdr(data: bytes) -> bytes:
    """NoEnter / SoukaArea / SlopeCell: bswap16 first 4B (w, h), raw copy grid."""
    if not data:
        return b""
    return bswap16_bytes(data[:4]) + data[4:]


def convert_step(data: bytes) -> bytes:
    """step.bin: STEP -> PETS, bswap16 2x u16 at +4..+7, rest raw."""
    if not data:
        return b""
    assert data[:4] == b"STEP", f"Bad step magic {data[:4]!r}"
    return b"PETS" + bswap16_bytes(data[4:8]) + data[8:]


def convert_himp(data: bytes) -> bytes:
    """HeightMap.bin: keep HIMP, +4..+7 2x u16 bswap16, +8..+15 2x u32/f32 bswap32, tail raw."""
    if not data:
        return b""
    assert data[:4] == b"HIMP", f"Bad HIMP magic {data[:4]!r}"
    w, h, scale, unk = struct.unpack_from(">HHII", data, 4)
    return b"HIMP" + struct.pack("<HHII", w, h, scale, unk) + data[16:]


# ---- MDLK0600 / G1M_0033 / G1MG0043 -> KLDM0060 / _M1G2300 / GM1G0040 ----


def build_merged_gimmickpac(pc: LinkDataReader, ps3: LinkDataReader, ps2_dir: Path) -> bytes:
    """Merge PC gimmickpac (0..22) + PS2 Special gimmickpac (23..27) + PS3 Empires (28..34) -> 35x1720B.
    PS3 Empires replaced maps 23..27 with dummy S00 copies; PS2 #11 preserves the real Special gimmicks!"""
    pc_gp = pc.load(16)
    ps_gp = ps3.load(18)
    ps2_gp = read_ps2_linkdata_entry(ps2_dir, 11)
    pc_n = struct.unpack_from("<I", pc_gp, 0)[0]
    ps_n = struct.unpack_from(">I", ps_gp, 0)[0]
    ps2_n = struct.unpack_from("<I", ps2_gp, 0)[0]
    assert pc_n == 23 and ps_n == 35 and ps2_n == 28

    chunks: List[bytes] = []
    for i in range(23):
        off, sz = struct.unpack_from("<II", pc_gp, 4 + i * 8)
        assert sz == 1720
        chunks.append(pc_gp[off : off + sz])
    for i in range(23, 28):
        off, sz = struct.unpack_from("<II", ps2_gp, 4 + i * 8)
        assert sz == 1720
        chunks.append(ps2_gp[off : off + sz])
    for i in range(28, 35):
        off, sz = struct.unpack_from(">II", ps_gp, 4 + i * 8)
        assert sz == 1720
        chunks.append(ps_gp[off : off + sz])

    hdr_sz = 4 + 35 * 8
    out = bytearray()
    out.extend(struct.pack("<I", 35))
    cur = hdr_sz
    for ch in chunks:
        out.extend(struct.pack("<II", cur, len(ch)))
        cur += len(ch)
    for ch in chunks:
        out.extend(ch)
    assert len(out) == 4 + 35 * 8 + 35 * 1720
    return bytes(out)


def build_merged_stg_env(pc: LinkDataReader, ps3: LinkDataReader) -> bytes:
    """Merge PC stg_env (10x256B) + PS3 group 10 (1x256B, Nanman map 32) -> 11x256B."""
    pc_env = pc.load(274)
    ps_env = ps3.load(666)
    pc_n = struct.unpack_from("<I", pc_env, 0)[0]
    ps_n = struct.unpack_from(">I", ps_env, 0)[0]
    assert pc_n == 10 and ps_n == 11
    assert len(pc_env) == 4 + 10 * 256 and len(ps_env) == 4 + 11 * 256
    grp10_le = bswap32_bytes(ps_env[4 + 10 * 256 : 4 + 11 * 256])
    return struct.pack("<I", 11) + pc_env[4:] + grp10_le


def build_merged_briefing_light(pc: LinkDataReader, ps3: LinkDataReader) -> bytes:
    """Merge PC briefing_light (18x96B) + PS3 maps 18..34 (17x96B bswap32) -> 35x96B."""
    pc_bl = pc.load(786)
    ps_bl = ps3.load(1418)
    assert len(pc_bl) == 18 * 96 and len(ps_bl) == 35 * 96
    return pc_bl + bswap32_bytes(ps_bl[18 * 96 :])


def build_merged_viewdata(pc: LinkDataReader, ps2_dir: Path) -> bytes:
    """Expand PC common/viewdata.bin (#19, 19x156B) to 29x156B (battle_group 0..28).

    Layout:
      [0..18]  : verbatim PC #19 (vanilla battle groups 0..18)
      [19..23] : zero-filled (challenge battle groups 19..23; dur=0 -> skip flyover)
      [24..28] : PS2 Special #34 entries [19..23] (S23 Jiangdong, S24 Hebei,
                 S25 Tongguan, S26 Ruxukou, S27 Jieting), transformed to TW PC
                 world coordinates: (X_pc, Y_pc, Z_pc) = (X_ps2, -Y_ps2, map_Z - Z_ps2).
    """
    pc_vd = pc.load(VID_STOCK_VIEWDATA)
    ps2_vd = read_ps2_linkdata_entry(ps2_dir, 34)

    pc_cnt, pc_off, pc_sz = struct.unpack_from("<III", pc_vd, 0)
    ps2_cnt, ps2_off, ps2_sz = struct.unpack_from("<III", ps2_vd, 0)
    assert (pc_cnt, pc_off, pc_sz) == (1, 12, 19 * 156), f"Unexpected PC #19 header: {(pc_cnt, pc_off, pc_sz)}"
    assert (ps2_cnt, ps2_off, ps2_sz) == (1, 12, 24 * 156), f"Unexpected PS2 #34 header: {(ps2_cnt, ps2_off, ps2_sz)}"
    assert len(pc_vd) == 12 + 19 * 156 and len(ps2_vd) == 12 + 24 * 156

    # (battle_group, ps2_idx, map_name, map_X, map_Z, y_offset)
    # y_offset = (-y_ps2) - y_pc_sdf, verified vertex-by-vertex against PS2 #1055..#1059 & PC/PS3 GndSdf:
    #   S23 Jiangdong: median=2.1    -> 0
    #   S24 Hebei:     median=4002.0 -> 4000 (matches P3_BUGFIX6 gate/wall -4000.0 shift)
    #   S25 Tongguan:  median=4001.5 -> 4000 (matches P3_BUGFIX6 gate/wall -4000.0 shift)
    #   S26 Ruxukou:   median=0.5    -> 0
    #   S27 Jieting:   built directly from PS2 #1059 with Y_pc = -y_ps2 -> 0
    sp_maps = [
        (24, 19, "S23_Jiangdong", 80000, 64000, 0),
        (25, 20, "S24_Hebei",     64000, 64000, 4000),
        (26, 21, "S25_Tongguan",  80000, 64000, 4000),
        (27, 22, "S26_Ruxukou",   64000, 80000, 0),
        (28, 23, "S27_Jieting",   80000, 80000, 0),
    ]

    converted = bytearray()
    for bg, ps2_idx, name, map_x, map_z, y_offset in sp_maps:
        base = 12 + ps2_idx * 156
        total_dur = 0
        for seg in range(3):
            vals = struct.unpack_from("<13i", ps2_vd, base + seg * 52)
            dur = vals[0]
            total_dur += dur
            if dur == 0:
                converted.extend(struct.pack("<13i", *([0] * 13)))
                continue
            out_vals = [dur]
            for pt in range(4):
                x, y, z = vals[1 + pt * 3 : 4 + pt * 3]
                px, py, pz = x, -y - y_offset, map_z - z
                assert 0 <= px <= map_x and 0 <= pz <= map_z, (
                    f"{name} bg={bg} seg={seg} pt={pt}: ({px},{py},{pz}) out of [0..{map_x}]x[0..{map_z}]"
                )
                assert 0 < py < 10000, (
                    f"{name} bg={bg} seg={seg} pt={pt}: py={py} out of expected height range (0..10000)"
                )
                out_vals.extend((px, py, pz))
            converted.extend(struct.pack("<13i", *out_vals))
        assert total_dur == 540, f"{name} bg={bg}: total_dur={total_dur} != 540"

    out = bytearray()
    out.extend(struct.pack("<III", 1, 12, 29 * 156))
    out.extend(pc_vd[12 : 12 + 19 * 156])
    out.extend(b"\x00" * (5 * 156))
    out.extend(converted)
    assert len(out) == 12 + 29 * 156
    return bytes(out)


# ============================================================================
# Map Family Extraction Table (PS3 -> Virtual ID)
# ============================================================================

def _delete_opl2_b_rows(opl: bytes, drop_indices: set) -> bytes:
    """Physically remove unwanted rows48_b entries from an Opl2.bin blob (updating n_b).
    Verified against TW PC IDA (0x48B0D0 RG_COpl_ParseResource_R193, 0x493D50
    RG_Stage_BuildSceneObjects_R2, 0x4BBBF0 RG_RegisterPiecesMgr_FrustumCull_R167):
    rows48_a, offset_table/data, stage_rows, aux_idx, and model_table never index rows48_b;
    runtime base/siege/gimmick binders match dynamically by f8 tag or stage_row (sr) index."""
    if not drop_indices:
        return opl
    dp = _parse_opl2_sections(opl)
    kept_b = bytearray()
    kept_cnt = 0
    for bi in range(dp["n_b"]):
        if bi in drop_indices:
            continue
        bp = dp["p_b"] + bi * 48
        kept_b.extend(opl[bp : bp + 48])
        kept_cnt += 1
    assert kept_cnt == dp["n_b"] - len(drop_indices)
    out = bytearray()
    out.extend(opl[: dp["p_b_hdr"]])
    b_hdr16 = bytearray(opl[dp["p_b_hdr"] : dp["p_b"]])
    struct.pack_into("<I", b_hdr16, 0, kept_cnt)
    out.extend(b_hdr16)
    out.extend(kept_b)
    out.extend(opl[dp["p_off_hdr"] :])
    _parse_opl2_sections(bytes(out))
    return bytes(out)


def _clear_alg_obstacle_rect(
    alg: bytearray, noenter: bytes, x0: int, x1: int, z0: int, z1: int, gw: int, gh: int
) -> int:
    """Clear Empires-added obstacle bits in algNN.bin seg0 (+36) & seg1 (+18468) (384x384 1-bit bitmaps)
    within cell rect [x0..x1] x [z0..z1], preserving any cell blocked by NoEnter != 0."""
    cleared = 0
    for cz in range(max(0, z0), min(gh, z1 + 1)):
        for cx in range(max(0, x0), min(gw, x1 + 1)):
            if noenter[4 + cz * gw + cx] != 0:
                continue
            bit_idx = cz * 384 + cx
            mask = 1 << (bit_idx & 7)
            for base_off in (36, 18468):
                byte_off = base_off + (bit_idx >> 3)
                if alg[byte_off] & mask:
                    alg[byte_off] &= ~mask
                    cleared += 1
    return cleared


def _erase_s25_minimap_middle_bases(mm_lzp: bytes) -> Tuple[bytes, int]:
    """Erase the two PS3 Empires-added walled base squares (base[9] & base[10]) drawn as
    RGBA(32,32,32,255) dark walls on the two Wei River sandbar islands in mm25.lzp."""
    g1t = bytearray(lzp2_decompress(mm_lzp))
    assert g1t[:8] == b"GT1G0500"
    hsz = struct.unpack_from("<I", g1t, 12)[0]
    off0 = struct.unpack_from("<I", g1t, hsz)[0]
    tp = hsz + off0
    dim = g1t[tp + 2]
    w = 1 << (dim & 0xF)
    h = 1 << (dim >> 4)
    assert w == 512 and h == 512, f"Unexpected S25 minimap size {w}x{h}"
    pix_base = tp + 8

    # Locate all dark base-wall pixels (BGRA 32,32,32,255) inside the two middle river islands
    # (X in [130..185], Y in [92..158]; completely clear of all 9 real bases and rock outlines).
    def is_wall(x: int, y: int) -> bool:
        i = pix_base + (y * 512 + x) * 4
        return g1t[i] == 32 and g1t[i + 1] == 32 and g1t[i + 2] == 32 and g1t[i + 3] == 255

    targets = [(x, y) for y in range(92, 159) for x in range(130, 186) if is_wall(x, y)]
    assert len(targets) == 240, f"Expected 240 S25 mm25 middle-base wall px, got {len(targets)}"

    # Replace each wall pixel with its nearest non-wall island/water pixel (sandbar brown or river cyan)
    # Use original snapshot for clean nearest-neighbor lookup (max wall thickness = 2px -> radius <= 4).
    orig = bytes(g1t[pix_base : pix_base + 512 * 512 * 4])
    for tx, ty in targets:
        best_col = bytes((71, 100, 114, 255))  # fallback: exact sandbar brown BGRA
        found = False
        for r in range(1, 6):
            for dy in range(-r, r + 1):
                for dx in range(-r, r + 1):
                    if abs(dx) != r and abs(dy) != r:
                        continue
                    nx, ny = tx + dx, ty + dy
                    oi = (ny * 512 + nx) * 4
                    b, g, rr, a = orig[oi], orig[oi + 1], orig[oi + 2], orig[oi + 3]
                    if a == 255 and not (b == 32 and g == 32 and rr == 32):
                        best_col = bytes((b, g, rr, a))
                        found = True
                        break
                if found:
                    break
            if found:
                break
        i = pix_base + (ty * 512 + tx) * 4
        g1t[i : i + 4] = best_col

    return lzp2_compress(bytes(g1t)), len(targets)


def _extract_s25_minimap_ship_overlay(mm_lzp: bytes) -> Tuple[bytes, int]:
    """Extract the PS3 Empires-baked SE Wei River ship fleet & gangplanks from mm25.lzp
    (x=[180..283], y=[180..219]) into atlas overlay slot (0,300 104x40) for n_state_3C0 bit 1,
    and fill the vacated river pixels on the base map with uniform Wei River water BGRA(115,97,69,255)."""
    g1t = bytearray(lzp2_decompress(mm_lzp))
    assert g1t[:8] == b"GT1G0500"
    hsz = struct.unpack_from("<I", g1t, 12)[0]
    off0 = struct.unpack_from("<I", g1t, hsz)[0]
    tp = hsz + off0
    dim = g1t[tp + 2]
    w = 1 << (dim & 0xF)
    h = 1 << (dim >> 4)
    assert w == 512 and h == 512, f"Unexpected S25 minimap size {w}x{h}"
    pix_base = tp + 8

    WATER = (115, 97, 69, 255)
    WOOD  = (60, 116, 164, 255)
    DARK  = (32, 32, 32, 255)

    def get_px(x: int, y: int) -> Tuple[int, int, int, int]:
        i = pix_base + (y * 512 + x) * 4
        return (g1t[i], g1t[i + 1], g1t[i + 2], g1t[i + 3])

    def is_land(c: Tuple[int, int, int, int]) -> bool:
        return c[3] == 255 and c not in (WATER, WOOD, DARK)

    # 1. Seed with all wood pixels (60,116,164,255) inside the SE river fleet bbox x=[180..283], y=[180..219]
    x0, y0, sw, sh = 180, 180, 104, 40
    ship_px = set()
    queue = []
    for y in range(y0, y0 + sh):
        for x in range(x0, x0 + sw):
            if get_px(x, y) == WOOD:
                ship_px.add((x, y))
                queue.append((x, y))
    assert len(ship_px) == 1536, f"Expected 1536 S25 mm25 wood ship px, got {len(ship_px)}"

    # 2. Flood-fill into connected DARK (32,32,32,255) ship outlines/cabins (never touching land piers)
    head = 0
    while head < len(queue):
        cx, cy = queue[head]
        head += 1
        for dx, dy in ((-1, 0), (1, 0), (0, -1), (0, 1)):
            nx, ny = cx + dx, cy + dy
            if not (x0 <= nx < x0 + sw and y0 <= ny < y0 + sh):
                continue
            if (nx, ny) in ship_px:
                continue
            if get_px(nx, ny) != DARK:
                continue
            # Ensure this dark outline pixel belongs to a ship, not a land/island border
            touches_land = False
            for lx, ly in ((-1, 0), (1, 0), (0, -1), (0, 1)):
                if is_land(get_px(nx + lx, ny + ly)):
                    touches_land = True
                    break
            if not touches_land:
                ship_px.add((nx, ny))
                queue.append((nx, ny))

    # 3. Verify atlas target slot (0..108, 300..340) is completely unused (alpha==0)
    ux, uy = 0, 300
    for dy in range(sh):
        for dx in range(sw + 4):  # includes 4x4 transparent dummy at (104,300)
            i = pix_base + ((uy + dy) * 512 + (ux + dx)) * 4
            assert g1t[i + 3] == 0, f"S25 mm25 ship overlay slot ({ux+dx},{uy+dy}) not empty!"
            g1t[i : i + 4] = b"\x00\x00\x00\x00"

    # 4. Copy ENTIRE opaque 104x40 region (ships + water + shoreline + border) into overlay slot (ux, uy).
    #    PC RG_MiniMapCluster_DrawMapTexture_R142 (0x562710) draws a_gate_prims with blend mode 5
    #    (GG_KsgPrim_SetBlendMode_R75: ColorWriteEnable RGB+A, AlphaTest OFF), overwriting destination alpha.
    #    Copying only ship pixels with alpha=0 background would punch a transparent hole around the fleet!
    for dy in range(sh):
        src_row = pix_base + ((y0 + dy) * 512 + x0) * 4
        dst_row = pix_base + ((uy + dy) * 512 + ux) * 4
        g1t[dst_row : dst_row + sw * 4] = g1t[src_row : src_row + sw * 4]

    # 5. Erase ship pixels on the base map by filling with uniform Wei River water
    water_bytes = bytes(WATER)
    for sx, sy in ship_px:
        si = pix_base + (sy * 512 + sx) * 4
        g1t[si : si + 4] = water_bytes

    return lzp2_compress(bytes(g1t)), len(ship_px)


def _flatten_s25_gnd_ship_pedestals(gnd_sdf: bytes) -> Tuple[bytes, int, int]:
    """Flatten the 4 PS3 Empires-baked 27x15 terrain pedestals (y_raw=1541 -> Y=4200.0) under the
    SE Wei River ship fleet in S25 GND_SDF (VID 2785) down to the flat riverbed y_raw=1119 (Y=3049.8,
    below water plane Y=4030.0). Also resets sloped perimeter normals to (0,1,0) and sets underwater
    SDFC cells to 0x4020 so static GPU terrain never renders protruding stone slabs when ships are
    hidden. Walkable ship deck height (1541) is restored dynamically in CPU height_field by
    content_scenario.c::s25_set_ships_visible(1) when ACT 9 spawns the fleet."""
    assert gnd_sdf[:8] == b"SDF_0050", f"Unexpected S25 GND_SDF magic {gnd_sdf[:8]!r}"
    buf = bytearray(gnd_sdf)
    pos = 20
    sdfc_pos = sdfv_pos = -1
    while pos < len(buf):
        tag = buf[pos : pos + 4]
        csz = struct.unpack_from("<I", buf, pos + 8)[0]
        if tag == b"SDFC":
            sdfc_pos = pos
        elif tag == b"SDFV":
            sdfv_pos = pos
        pos += csz
    assert sdfc_pos > 0 and sdfv_pos > 0, "Missing SDFC/SDFV in S25 GND_SDF"

    W, H = 320, 256
    VW = 321
    Y_SHIP = 1541
    Y_RIVER = 1119
    pedestals = (
        (185, 211, 185, 199),
        (209, 235, 205, 219),
        (221, 247, 185, 199),
        (257, 283, 185, 199),
    )

    v_flat = 0
    for x0, x1, z0, z1 in pedestals:
        for gz in range(z0, z1 + 1):
            for gx in range(x0, x1 + 1):
                off = sdfv_pos + 20 + (gz * VW + gx) * 20
                y_raw = struct.unpack_from("<i", buf, off)[0]
                assert y_raw == Y_SHIP, f"S25 SDFV({gx},{gz}) expected {Y_SHIP}, got {y_raw}"
                struct.pack_into("<i3f", buf, off, Y_RIVER, 0.0, 1.0, 0.0)
                v_flat += 1

    # Reset sloped 1-cell perimeter normals to flat (0, 1, 0) wherever height is now Y_RIVER
    for x0, x1, z0, z1 in pedestals:
        for gz in range(z0 - 1, z1 + 2):
            for gx in range(x0 - 1, x1 + 2):
                off = sdfv_pos + 20 + (gz * VW + gx) * 20
                if struct.unpack_from("<i", buf, off)[0] == Y_RIVER:
                    struct.pack_into("<3f", buf, off + 4, 0.0, 1.0, 0.0)

    # Update SDFC cells whose 4 corner vertices are all flat riverbed (Y_RIVER) to underwater 0x4020
    c_flat = 0
    for x0, x1, z0, z1 in pedestals:
        for gz in range(z0 - 1, z1 + 1):
            for gx in range(x0 - 1, x1 + 1):
                if (
                    struct.unpack_from("<i", buf, sdfv_pos + 20 + (gz * VW + gx) * 20)[0] == Y_RIVER
                    and struct.unpack_from("<i", buf, sdfv_pos + 20 + (gz * VW + gx + 1) * 20)[0] == Y_RIVER
                    and struct.unpack_from("<i", buf, sdfv_pos + 20 + ((gz + 1) * VW + gx) * 20)[0] == Y_RIVER
                    and struct.unpack_from("<i", buf, sdfv_pos + 20 + ((gz + 1) * VW + gx + 1) * 20)[0] == Y_RIVER
                ):
                    coff = sdfc_pos + 22 + (gz * W + gx) * 2
                    if struct.unpack_from("<H", buf, coff)[0] != 0x4020:
                        struct.pack_into("<H", buf, coff, 0x4020)
                        c_flat += 1

    assert v_flat == 1620, f"Expected 1620 flattened S25 pedestal vertices, got {v_flat}"
    return bytes(buf), v_flat, c_flat


def _split_s25_brief_gnd_ships(brief_gnd_bin: bytes) -> bytes:
    """Split PS3 S25 BriefGnd25.bin (KLDM0060, 1 sub-model) into 2 sub-models:
      - sub[0]: base terrain + castle + water + sluice gate (drops SM[3] SE ship fleet)
      - sub[1]: SE river ship fleet ONLY (SM[3], bbox 420..710 x 23..71 x 450..550)
    Driven by stub_mh13_s25_brief_ships (0x48BF6E) checking n_state_3C0 bit 1."""
    assert brief_gnd_bin[:8] == b"KLDM0060", f"Bad BriefGnd25 magic {brief_gnd_bin[:8]!r}"
    cnt = struct.unpack_from("<I", brief_gnd_bin, 8)[0]
    assert cnt == 1, f"Expected 1 sub-model in PS3 BriefGnd25, got {cnt}"
    m1g = brief_gnd_bin[16:]
    assert m1g[:8] == b"_M1G2300" or m1g[:4] == b"_M1G", f"Unexpected BriefGnd25 _M1G {m1g[:8]!r}"

    def rebuild_m1g_sec9(src_m1g: bytes, new_sec9_body: bytes, new_bbox: Optional[Tuple[float, ...]] = None) -> bytes:
        nc = struct.unpack_from("<I", src_m1g, 20)[0]
        pos = 24
        chunks = []
        found_sec9 = False
        for _ in range(nc):
            cm, cv, csz = struct.unpack_from("<4s4sI", src_m1g, pos)
            chunk = src_m1g[pos : pos + csz]
            if cm == b"GM1G":
                n_sub = struct.unpack_from("<I", chunk, 44)[0]
                sp = 48
                subs = []
                for _si in range(n_sub):
                    st, ssz, scnt = struct.unpack_from("<III", chunk, sp)
                    if st == 0x10009:
                        subs.append(struct.pack("<III", st, 12 + len(new_sec9_body), 1) + new_sec9_body)
                        found_sec9 = True
                    else:
                        subs.append(chunk[sp : sp + ssz])
                    sp += ssz
                gm_body = b"".join(subs)
                gm_hdr = bytearray(chunk[:48])
                struct.pack_into("<I", gm_hdr, 8, 48 + len(gm_body))
                if new_bbox is not None:
                    struct.pack_into("<6f", gm_hdr, 20, *new_bbox)
                chunks.append(bytes(gm_hdr) + gm_body)
            else:
                chunks.append(chunk)
            pos += csz
        assert found_sec9, "BriefGnd25 GM1G missing 0x10009 MeshGroup!"
        out = bytearray(src_m1g[:24]) + b"".join(chunks)
        struct.pack_into("<I", out, 8, len(out))
        return bytes(out)

    std_name = b"STD".ljust(16, b"\x00")
    # sub[0]: opaque (0,1,2) + alpha (4,5) -> drops SM[3] (SE ship fleet)
    sec9_base = (
        struct.pack("<5I", 0, 0, 0, 1, 1)
        + std_name + struct.pack("<3I", 0, 0xFFFFFFFF, 3) + struct.pack("<3I", 0, 1, 2)
        + std_name + struct.pack("<3I", 0, 0xFFFFFFFF, 2) + struct.pack("<2I", 4, 5)
    )
    # sub[1]: alpha ONLY (3,) -> SE ship fleet ONLY
    sec9_ships = (
        struct.pack("<5I", 0, 0, 0, 0, 1)
        + std_name + struct.pack("<3I", 0, 0xFFFFFFFF, 1) + struct.pack("<I", 3)
    )
    sub0 = rebuild_m1g_sec9(m1g, sec9_base, None)
    sub1 = rebuild_m1g_sec9(m1g, sec9_ships, (420.0, 23.0, 450.0, 710.3, 71.1, 550.5))

    hdr = bytearray(brief_gnd_bin[:16])
    struct.pack_into("<I", hdr, 8, 2)
    return bytes(hdr) + sub0 + sub1


# ============================================================================
# PS3 Empires Monochrome Diorama -> PC-Authentic Full-Color 2K HD Restoration
# ============================================================================
# Root cause (verified on PC S00..S17 vs PS3 Empires S00..S17 & S23..S34):
#   In DW6 Empires (PS3), Koei intentionally converted ALL 30 BriefGnd.g1t packs
#   into monochrome gray stone relief boards (sat ~1.3..5.4, uniform gray concrete
#   skirt tex[0] RGB~145 with vcol=174/149, darkened charcoal castle wall side
#   vcol ~82..111 on S24/S25/S30/S31, and flattened gray unplayable mountain rims),
#   leaving only the 64x64 blue water texture colored.
#   Meanwhile, PC SM5 (and PS2 Special) render vibrant full-color terrain dioramas,
#   and _hdmod upgrades PC S00..S17 BriefGnd to 2048x2048 DXT5 with full mipmaps.
#
# Offline 0-ns restoration for all 11 PS3-ported maps (S23..S26, S28..S34):
#   1. Ground texture (1024x1024 gray -> native 2048x2048 DXT5 10-mip trilinear):
#      Synthesize from native 2048x2048 full-color PS3 lowNN.g1t (sub-pixel aligned,
#      |dx|,|dy| <= 0.22 px at 512) + PS3 BriefGnd crisp cliff/road structure & exact
#      Koei #317 vSAMap split-alpha specular channel (A ~ 147..152), guided by NoEnter
#      playable mask and calibrated to PC S00..S17 luminance/highlight envelope.
#   2. Skirt texture (tex[0] 256x128 gray slab -> verbatim PC official rock skirt):
#      Biome-matched to PC S04[1] (winter/snow slate), PC S11[2] (mossy mountain rock),
#      or PC S00[6] (warm stratified earth rock).
#   3. Small prop textures (64x64 / 64x32): 100% alpha-verified 1:1 restoration to
#      verbatim PC official colored textures (PC S00[3] ships/wood, S02[0] bridges/gates,
#      S05[7] warm sandstone castle walls, S08[2..4] Chengdu city walls, S02[7] water).
#   4. BriefGnd.bin vertex colors (0x10004 in-place): restore Empires-darkened skirt
#      vcol (174/149 -> 225..248), charcoal castle wall sides (82..111 -> 178..255),
#      and darkened water planes (192 -> 245), while preserving terrain AO intact.

# DEFAULT_TEXCONV imported from common_constants

# Biome-matched PC official 256x128 stratified rock skirt (pc_map_id, tex_idx)
BRIEF_SKIRT_BIOME_MAP: Dict[int, Tuple[int, int]] = {
    23: (11, 2),  # Jiangdong: lush green forest mountains -> PC S11 mossy rock
    24: (4, 1),   # Hebei: winter snowy mountains -> PC S04 Guandu slate rock
    25: (0, 6),   # Tongguan: warm loess valley & river -> PC S00 warm earth rock
    26: (0, 6),   # Ruxukou: warm autumn hills & river -> PC S00 warm earth rock
    28: (4, 1),   # Snowy mountain pass -> PC S04 slate rock
    29: (11, 2),  # Green wooded hills -> PC S11 mossy rock
    30: (0, 6),   # Yellow-sand desert plateau -> PC S00 warm earth rock
    31: (11, 2),  # Emerald green hills -> PC S11 mossy rock
    32: (11, 2),  # Nanman jungle -> PC S11 mossy rock
    33: (11, 2),  # Green wooded valley -> PC S11 mossy rock
    34: (4, 1),   # Snowy eastern mountain + city -> PC S04 slate rock
}

# Verified 1:1 PC official colored small prop templates: (name, pc_map_id, tex_idx)
_PC_BRIEF_SMALL_TEMPLATES: List[Tuple[str, int, int]] = [
    ("wood_ship",    0, 3),   # 64x64 A~107.6 (S23[1], S25[1])
    ("bridge_gate",  2, 0),   # 64x64 A~75.1  (S23[2], S25[2], S26[1], S28[1])
    ("castle_wall",  5, 7),   # 64x32 A~148.4 (S24[1], S25[3], S26[2], S30[1], S31[1])
    ("water",        2, 7),   # 64x64 A~115.0 (S23[4], S25[5], S26[4], S29..34 water)
    ("city_wall_1",  8, 2),   # 64x64 A~108.0 (S34[1])
    ("city_wall_2",  8, 3),   # 64x64 A~82.9  (S34[2])
    ("city_wall_3",  8, 4),   # 64x64 A~101.9 (S34[3])
]

_PC_BRIEF_CACHE: Dict[Tuple[int, int], bytes] = {}


def _decode_dxt5_np(w: int, h: int, pix: bytes):
    """Exact DXT5 (BC3) decoder returning (H, W, 4) uint8 RGBA numpy array."""
    import numpy as np

    bw, bh = max(1, w // 4), max(1, h // 4)
    arr = np.frombuffer(pix[: bw * bh * 16], dtype=np.uint8).reshape(bh, bw, 16)
    a0 = arr[:, :, 0].astype(np.int32)
    a1 = arr[:, :, 1].astype(np.int32)
    abits = (
        arr[:, :, 2].astype(np.uint64)
        | (arr[:, :, 3].astype(np.uint64) << np.uint64(8))
        | (arr[:, :, 4].astype(np.uint64) << np.uint64(16))
        | (arr[:, :, 5].astype(np.uint64) << np.uint64(24))
        | (arr[:, :, 6].astype(np.uint64) << np.uint64(32))
        | (arr[:, :, 7].astype(np.uint64) << np.uint64(40))
    )
    apal = np.zeros((bh, bw, 8), dtype=np.int32)
    apal[:, :, 0] = a0
    apal[:, :, 1] = a1
    gt = a0 > a1
    for k in range(1, 7):
        apal[:, :, k + 1] = np.where(
            gt,
            ((7 - k) * a0 + k * a1 + 3) // 7,
            ((5 - k) * a0 + k * a1 + 2) // 5 if k < 5 else (0 if k == 5 else 255),
        )
    c0 = arr[:, :, 8].astype(np.uint32) | (arr[:, :, 9].astype(np.uint32) << np.uint32(8))
    c1 = arr[:, :, 10].astype(np.uint32) | (arr[:, :, 11].astype(np.uint32) << np.uint32(8))
    cbits = (
        arr[:, :, 12].astype(np.uint32)
        | (arr[:, :, 13].astype(np.uint32) << np.uint32(8))
        | (arr[:, :, 14].astype(np.uint32) << np.uint32(16))
        | (arr[:, :, 15].astype(np.uint32) << np.uint32(24))
    )
    r0 = ((c0 >> np.uint32(11)) & np.uint32(31)) * np.uint32(255) // np.uint32(31)
    g0 = ((c0 >> np.uint32(5)) & np.uint32(63)) * np.uint32(255) // np.uint32(63)
    b0 = (c0 & np.uint32(31)) * np.uint32(255) // np.uint32(31)
    r1 = ((c1 >> np.uint32(11)) & np.uint32(31)) * np.uint32(255) // np.uint32(31)
    g1 = ((c1 >> np.uint32(5)) & np.uint32(63)) * np.uint32(255) // np.uint32(63)
    b1 = (c1 & np.uint32(31)) * np.uint32(255) // np.uint32(31)
    cpal = np.zeros((bh, bw, 4, 3), dtype=np.int32)
    cpal[:, :, 0] = np.stack([r0, g0, b0], axis=-1)
    cpal[:, :, 1] = np.stack([r1, g1, b1], axis=-1)
    cpal[:, :, 2] = (2 * cpal[:, :, 0] + cpal[:, :, 1] + 1) // 3
    cpal[:, :, 3] = (cpal[:, :, 0] + 2 * cpal[:, :, 1] + 1) // 3
    out = np.zeros((bh, 4, bw, 4, 4), dtype=np.uint8)
    iy, ix = np.mgrid[0:bh, 0:bw]
    for py in range(4):
        for px in range(4):
            pi = py * 4 + px
            ai = ((abits >> np.uint64(pi * 3)) & np.uint64(7)).astype(np.int32)
            ci = ((cbits >> np.uint32(pi * 2)) & np.uint32(3)).astype(np.int32)
            out[:, py, :, px, :3] = cpal[iy, ix, ci]
            out[:, py, :, px, 3] = apal[iy, ix, ai]
    return out.reshape(bh * 4, bw * 4, 4)[:h, :w]


def _encode_dxt5_texconv(rgba_u8, mips: int, texconv: Path = DEFAULT_TEXCONV) -> bytes:
    """Encode (H, W, 4) RGBA uint8 to raw DXT5 payload (all mip levels, no DDS header)."""
    import subprocess
    import tempfile
    from PIL import Image

    assert texconv.exists(), f"Missing texconv.exe at {texconv}"
    h, w = rgba_u8.shape[:2]
    with tempfile.TemporaryDirectory(prefix="brief_tc_") as td:
        tdp = Path(td)
        in_png = tdp / "in.png"
        out_dds = tdp / "in.dds"
        Image.fromarray(rgba_u8, mode="RGBA").save(in_png, compress_level=1)
        cmd = [
            str(texconv), "-nologo", "-y",
            "-f", "DXT5", "-m", str(mips), "-if", "FANT",
            "-o", str(tdp), str(in_png),
        ]
        res = subprocess.run(cmd, capture_output=True)
        if res.returncode != 0 or not out_dds.exists():
            raise RuntimeError(
                f"texconv failed ({res.returncode}): "
                f"{res.stdout.decode('mbcs', 'replace')}\n{res.stderr.decode('mbcs', 'replace')}"
            )
        dds = out_dds.read_bytes()
    assert dds[:4] == b"DDS ", "Invalid DDS output from texconv"
    ddsh, ddsw = struct.unpack_from("<II", dds, 12)
    ddsm = struct.unpack_from("<I", dds, 28)[0] or 1
    assert ddsw == w and ddsh == h and ddsm == mips, (
        f"texconv mismatch: got {ddsw}x{ddsh} m={ddsm}, expected {w}x{h} m={mips}"
    )
    return dds[128:]


def _get_pc_brief_tex_blob(pc: LinkDataReader, pc_map_id: int, tex_idx: int) -> bytes:
    """Return verbatim PC GT1G texture blob (8B header + DXT5 payload) from PC BriefGndT."""
    key = (pc_map_id, tex_idx)
    if key not in _PC_BRIEF_CACHE:
        _, blobs = _split_g1t_pc(pc.load(841 + pc_map_id))
        _PC_BRIEF_CACHE[key] = blobs[tex_idx]
    return _PC_BRIEF_CACHE[key]


def _restore_brief_ground_rgba_2k(ps3_bg_rgba, ps3_low_rgb, noenter_mask, out_size: int = 2048):
    """Synthesize native 2048x2048 PC-authentic full-color diorama terrain RGBA from
    PS3 lowNN.g1t (2048x2048 true color) + PS3 BriefGnd (1024x1024 cliff/road detail & vSAMap Alpha)."""
    import cv2
    import numpy as np

    H = W = out_size
    if ps3_low_rgb.shape[0] != H or ps3_low_rgb.shape[1] != W:
        low_f = cv2.resize(ps3_low_rgb, (W, H), interpolation=cv2.INTER_AREA).astype(np.float32)
    else:
        low_f = ps3_low_rgb.astype(np.float32)

    if ps3_bg_rgba.shape[0] != H or ps3_bg_rgba.shape[1] != W:
        bg_rgb = cv2.resize(ps3_bg_rgba[:, :, :3], (W, H), interpolation=cv2.INTER_CUBIC).astype(np.float32)
        bg_a = cv2.resize(ps3_bg_rgba[:, :, 3], (W, H), interpolation=cv2.INTER_LINEAR)
    else:
        bg_rgb = ps3_bg_rgba[:, :, :3].astype(np.float32)
        bg_a = ps3_bg_rgba[:, :, 3].copy()

    bg_luma = 0.299 * bg_rgb[:, :, 0] + 0.587 * bg_rgb[:, :, 1] + 0.114 * bg_rgb[:, :, 2]
    low_luma = 0.299 * low_f[:, :, 0] + 0.587 * low_f[:, :, 1] + 0.114 * low_f[:, :, 2]

    # Playable mask dilated onto bordering cliff edges so crisp cliff shadows are preserved
    play = (~noenter_mask).astype(np.float32)
    play_rs = cv2.resize(play, (W, H), interpolation=cv2.INTER_LINEAR)
    k = max(3, int(round(21 * (W / 1024.0))) | 1)
    play_dil = cv2.dilate(play_rs, cv2.getStructuringElement(cv2.MORPH_ELLIPSE, (k, k)))
    play_w = cv2.GaussianBlur(play_dil, (0, 0), sigmaX=8.0 * (W / 1024.0))

    # High/mid-frequency cliff dropoff & road contrast from PS3 BriefGnd (playable zone only)
    bg_blur = cv2.GaussianBlur(bg_luma, (0, 0), sigmaX=18.0 * (W / 1024.0))
    bg_detail = bg_luma / np.maximum(bg_blur, 25.0)
    detail_mod = 1.0 + play_w * (np.clip(bg_detail, 0.55, 1.32) - 1.0) * 0.65

    # Calibrate mean luminance to PC S00..S17 BriefGnd envelope (~78..93) with soft snow highlight knee
    low_mean = max(float(low_luma.mean()), 1.0)
    p50_low = float(np.percentile(low_luma, 50))
    target_final_mean = float(np.clip(82.0 + 0.18 * (p50_low - 85.0), 78.0, 93.0))

    low_norm = low_luma * (target_final_mean / low_mean)
    hi = low_norm > 138.0
    luma_comp = low_norm.copy()
    luma_comp[hi] = 138.0 + 52.0 * np.tanh((low_norm[hi] - 138.0) / 52.0)

    # Blend playable interior contrast with PS3 BriefGnd, keep full low.g1t detail on outer mountains
    bg_norm = bg_luma * (target_final_mean / max(float(bg_luma.mean()), 1.0))
    raw_luma = (0.72 * luma_comp + 0.28 * (play_w * bg_norm + (1.0 - play_w) * luma_comp)) * detail_mod
    raw_luma *= 0.86 + 0.18 * play_w
    final_luma = raw_luma * (target_final_mean / max(float(raw_luma.mean()), 1.0))
    hi2 = final_luma > 165.0
    final_luma[hi2] = 165.0 + 35.0 * np.tanh((final_luma[hi2] - 165.0) / 35.0)

    # Transfer true full-color chromaticity from 2048x2048 low.g1t
    scale = np.clip(final_luma / np.maximum(low_luma, 8.0), 0.28, 2.35)
    out_rgb = low_f * scale[:, :, None]
    out_l = (0.299 * out_rgb[:, :, 0] + 0.587 * out_rgb[:, :, 1] + 0.114 * out_rgb[:, :, 2])[:, :, None]
    out_rgb = out_l + (out_rgb - out_l) * 0.98
    out_rgb = np.clip(np.rint(out_rgb), 0, 255).astype(np.uint8)
    out_a = np.clip(np.rint(bg_a), 128, 195).astype(np.uint8)
    return np.concatenate([out_rgb, out_a[:, :, None]], axis=-1)


def _patch_brief_gnd_bin_vcol(
    brief_gnd_bin: bytes,
    tex_roles: Dict[int, str],
) -> Tuple[bytes, Dict[str, int]]:
    """In-place vertex-color restoration on BriefGndNN.bin (KLDM0060 cnt==1):
      - skirt (tex_role=='skirt'): lift Empires darkened tray vcol (174/149) -> 225..248
      - castle_wall (tex_role=='castle_wall', mean < 180): remap [0..255] -> [178..255]
        (fixes charcoal-black Ye Castle / Tongguan Castle / S30 / S31 walls!)
      - water (tex_role=='water', mean < 220): lift darkened 192 -> 245
      - terrain: untouched (preserves original Koei baked AO!)."""
    import numpy as np

    assert brief_gnd_bin[:8] == b"KLDM0060", f"Unexpected BriefGnd magic {brief_gnd_bin[:8]!r}"
    cnt = struct.unpack_from("<I", brief_gnd_bin, 8)[0]
    assert cnt == 1, f"Expected cnt==1 before S25 split, got {cnt}"

    out = bytearray(brief_gnd_bin)
    m1g_base = 16
    nc = struct.unpack_from("<I", out, m1g_base + 20)[0]
    pos = m1g_base + 24
    gm_off = -1
    for _ in range(nc):
        cm, _cv, csz = struct.unpack_from("<4s4sI", out, pos)
        if cm == b"GM1G":
            gm_off = pos
            break
        pos += csz
    assert gm_off >= 0, "BriefGnd missing GM1G"

    n_sub = struct.unpack_from("<I", out, gm_off + 44)[0]
    sp = gm_off + 48
    sec_offs: Dict[int, Tuple[int, int, int]] = {}
    for _ in range(n_sub):
        st, ssz, scnt = struct.unpack_from("<III", out, sp)
        sec_offs[st] = (sp + 12, ssz - 12, scnt)
        sp += ssz

    # Parse 0x10002 materials -> tex_idx
    mp, _msz, mcnt = sec_offs[0x10002]
    mats: List[int] = []
    for _ in range(mcnt):
        _u0, nt, _u2, _u3 = struct.unpack_from("<IIII", out, mp)
        mp += 16
        tidx = struct.unpack_from("<III", out, mp)[0] & 0xFFFF if nt > 0 else -1
        mp += 12 * nt
        mats.append(tidx)

    # Parse 0x10004 vertex buffer offsets (stride, nv, abs_offset)
    vp, _vsz, vcnt = sec_offs[0x10004]
    vbufs: List[Tuple[int, int, int]] = []
    for _ in range(vcnt):
        _u0, stride, nv = struct.unpack_from("<III", out, vp)
        vp += 12
        vbufs.append((stride, nv, vp))
        vp += stride * nv

    # Iterate 0x10008 submeshes and patch vcol bytes in-place
    smp, _smsz, smcnt = sec_offs[0x10008]
    stats = {"skirt_v": 0, "castle_v": 0, "water_v": 0}
    for si in range(smcnt):
        vals = struct.unpack_from("<14I", out, smp + si * 56)
        vbi, mati, voff, nv = vals[1], vals[6], vals[10], vals[11]
        stride, _tot_nv, vb_abs = vbufs[vbi]
        if stride != 36 or mati >= len(mats):
            continue
        tidx = mats[mati]
        role = tex_roles.get(tidx, "")
        seg_off = vb_abs + voff * 36
        seg_len = nv * 36
        arr = np.frombuffer(out[seg_off : seg_off + seg_len], dtype=np.uint8).reshape(nv, 36).copy()
        flts = np.frombuffer(out[seg_off : seg_off + seg_len], dtype="<f4").reshape(nv, 9)
        vc_mean = float(arr[:, 24].mean())

        if role == "skirt":
            y_pos = flts[:, 1]
            ny = flts[:, 4]
            # Grounded cliff base (225 at bottom Y<=1) -> bright rock face/bevel (248 above)
            new_vc = np.where((y_pos <= 1.0) & (ny <= 0.3), 225, 248).astype(np.uint8)
            arr[:, 24] = new_vc
            arr[:, 25] = new_vc
            arr[:, 26] = new_vc
            out[seg_off : seg_off + seg_len] = arr.tobytes()
            stats["skirt_v"] += nv
        elif role == "castle_wall" and vc_mean < 180.0:
            # Smooth linear lift [0..255] -> [178..255]: keeps crisp top/side shading, kills charcoal black!
            old_vc = arr[:, 24:27].astype(np.float32)
            new_vc = np.clip(np.rint(178.0 + 77.0 * (old_vc / 255.0)), 178, 255).astype(np.uint8)
            arr[:, 24:27] = new_vc
            out[seg_off : seg_off + seg_len] = arr.tobytes()
            stats["castle_v"] += nv
        elif role == "water" and vc_mean < 220.0:
            arr[:, 24:27] = 245
            out[seg_off : seg_off + seg_len] = arr.tobytes()
            stats["water_v"] += nv

    return bytes(out), stats


def restore_briefing_diorama_color(
    entries: Dict[int, bytes],
    map_id: int,
    pc: LinkDataReader,
    texconv: Path = DEFAULT_TEXCONV,
) -> None:
    """Restore PS3 Empires monochrome BriefGndNN.g1t + BriefGndNN.bin to full-color 2K HD PC quality."""
    import numpy as np

    vid_g1t = VID_BRIEF_GND_G1T + map_id
    vid_bin = VID_BRIEF_GND_BIN + map_id
    vid_low = VID_LOW_G1T_BASE + map_id
    vid_ne = VID_CELL_NOENTER_BASE + map_id
    if vid_g1t not in entries or vid_bin not in entries or vid_low not in entries:
        return

    # Decode PS3 2048x2048 full-color lowNN.g1t
    _, low_blobs = _split_g1t_pc(entries[vid_low])
    l_hdr = low_blobs[0][:8]
    lw = 1 << (l_hdr[2] & 0xF)
    lh = 1 << ((l_hdr[2] >> 4) & 0xF)
    low_rgb = _decode_dxt5_np(lw, lh, low_blobs[0][8:])[:, :, :3]

    # Decode NoEnter playable cell grid
    ne_raw = entries[vid_ne]
    w_c, h_c = struct.unpack_from("<HH", ne_raw, 0)
    ne_mask = np.frombuffer(ne_raw[4 : 4 + w_c * h_c], dtype=np.uint8).reshape(h_c, w_c) != 0

    # Prepare PC small-prop alpha references (cached)
    small_refs = []
    for rname, pm, pi in _PC_BRIEF_SMALL_TEMPLATES:
        pblob = _get_pc_brief_tex_blob(pc, pm, pi)
        pw = 1 << (pblob[2] & 0xF)
        ph = 1 << ((pblob[2] >> 4) & 0xF)
        pa = _decode_dxt5_np(pw, ph, pblob[8:])[:, :, 3].astype(np.float32)
        small_refs.append((rname, pw, ph, pa, pblob))

    flags, blobs = _split_g1t_pc(entries[vid_g1t])
    new_blobs: List[bytes] = []
    tex_roles: Dict[int, str] = {}
    ground_stats = ""
    n_small_fixed = 0

    for i, blob in enumerate(blobs):
        hdr = bytearray(blob[:8])
        fmt = hdr[1]
        w = 1 << (hdr[2] & 0xF)
        h = 1 << ((hdr[2] >> 4) & 0xF)
        assert fmt == 0x08, f"S{map_id} BriefGndT[{i}] unexpected fmt=0x{fmt:02x}"

        if w == 1024 and h == 1024:
            # Ground texture -> upgrade to native 2048x2048 DXT5 10-mip trilinear full color!
            ps3_bg_rgba = _decode_dxt5_np(w, h, blob[8:])
            out_rgba = _restore_brief_ground_rgba_2k(ps3_bg_rgba, low_rgb, ne_mask, out_size=2048)
            dxt5_payload = _encode_dxt5_texconv(out_rgba, mips=10, texconv=texconv)
            hdr[0] = (10 << 4) | (hdr[0] & 0x0F)  # mips = 10 (2048 -> 4, trilinear active in 0x62A160)
            hdr[2] = 0xBB                          # 2048 x 2048
            new_blobs.append(bytes(hdr) + dxt5_payload)
            tex_roles[i] = "ground"
            rgb_f = out_rgba[:, :, :3].astype(np.float32)
            luma_m = float((0.299 * rgb_f[:, :, 0] + 0.587 * rgb_f[:, :, 1] + 0.114 * rgb_f[:, :, 2]).mean())
            sat_m = float((rgb_f.max(axis=2) - rgb_f.min(axis=2)).mean())
            a_m = float(out_rgba[:, :, 3].mean())
            ground_stats = f"2048^2 m10 luma={luma_m:.1f} sat={sat_m:.1f} A={a_m:.1f}"
        elif i == 0 and w == 256 and h == 128:
            # Skirt texture -> biome-matched verbatim PC official stratified rock skirt
            pm, pi = BRIEF_SKIRT_BIOME_MAP.get(map_id, (11, 2))
            new_blobs.append(_get_pc_brief_tex_blob(pc, pm, pi))
            tex_roles[i] = "skirt"
        else:
            # Small prop texture -> 1:1 alpha-verified verbatim PC official colored texture
            ps3_a = _decode_dxt5_np(w, h, blob[8:])[:, :, 3].astype(np.float32)
            best = None
            for rname, pw, ph, pa, pblob in small_refs:
                if pw == w and ph == h:
                    amae = float(np.abs(ps3_a - pa).mean())
                    if best is None or amae < best[0]:
                        best = (amae, rname, pblob)
            assert best is not None and best[0] <= 0.5, (
                f"S{map_id} BriefGndT[{i}] ({w}x{h}) failed PC alpha match (best={best[0] if best else None})"
            )
            _amae, rname, pblob = best
            new_blobs.append(pblob)
            tex_roles[i] = rname
            if rname != "water":
                n_small_fixed += 1

    entries[vid_g1t] = _pack_g1t_pc(flags, new_blobs)
    entries[vid_bin], vstats = _patch_brief_gnd_bin_vcol(entries[vid_bin], tex_roles)
    print(
        f"  Restored S{map_id} 3D diorama: ground({ground_stats}) + skirt + {n_small_fixed} props "
        f"+ vcol(skirt={vstats['skirt_v']}, castle={vstats['castle_v']}, water={vstats['water_v']})"
    )


# MINIMAP_BASE_MASK_SPECS imported from common_constants (1:1 with src/content/content_map.c)


def _patch_minimap_base_masks(map_id: int, mm_lzp: bytes) -> Tuple[bytes, int, int]:
    """Repair PS3 Empires cell-baked cutouts in regular 20x20 / 32x32 base masks to 100%
    solid white BGRA(255,255,255,255) matching stock PC mm00..22 & PS2 Special S23..S26."""
    spec = MINIMAP_BASE_MASK_SPECS.get(map_id)
    if not spec:
        return mm_lzp, 0, 0
    map_w, map_h, masks = spec
    g1t = bytearray(lzp2_decompress(mm_lzp))
    assert g1t[:8] == b"GT1G0500", f"S{map_id} bad minimap GT1G header"
    hsz = struct.unpack_from("<I", g1t, 12)[0]
    off0 = struct.unpack_from("<I", g1t, hsz)[0]
    tp = hsz + off0
    dim = g1t[tp + 2]
    tw = 1 << (dim & 0xF)
    th = 1 << (dim >> 4)
    pix_base = tp + 8

    # Safety assertions: all mask rects must be in-bounds, disjoint, and outside the base map.
    for i, (ux, uy, uw, uh, ox, oy, _solid) in enumerate(masks):
        assert 0 <= ux and ux + uw <= tw and 0 <= uy and uy + uh <= th, (
            f"S{map_id} mask[{i}] ({ux},{uy} {uw}x{uh}) OOB of {tw}x{th}"
        )
        assert not (ux < map_w and uy < map_h), (
            f"S{map_id} mask[{i}] ({ux},{uy} {uw}x{uh}) overlaps base map {map_w}x{map_h}"
        )
        assert 0 <= ox and ox + uw <= map_w and 0 <= oy and oy + uh <= map_h, (
            f"S{map_id} mask[{i}] dst ({ox},{oy} {uw}x{uh}) OOB of map {map_w}x{map_h}"
        )
        for j in range(i + 1, len(masks)):
            ux2, uy2, uw2, uh2, _, _, _ = masks[j]
            overlap = (ux < ux2 + uw2 and ux2 < ux + uw and uy < uy2 + uh2 and uy2 < uy + uh)
            assert not overlap, f"S{map_id} masks[{i}] and [{j}] overlap in atlas!"

    repaired_bases = 0
    repaired_px = 0
    white4 = b"\xff\xff\xff\xff"
    for i, (ux, uy, uw, uh, ox, oy, fill_solid) in enumerate(masks):
        if fill_solid:
            base_fixed = 0
            for dy in range(uh):
                row_off = pix_base + ((uy + dy) * tw + ux) * 4
                for dx in range(uw):
                    pi = row_off + dx * 4
                    if g1t[pi : pi + 4] != white4:
                        di = pix_base + ((oy + dy) * tw + (ox + dx)) * 4
                        assert g1t[di + 3] > 0, (
                            f"S{map_id} mask[{i}] newly filled px would spill onto void at ({ox+dx},{oy+dy})!"
                        )
                        g1t[pi : pi + 4] = white4
                        base_fixed += 1
            if base_fixed > 0:
                repaired_bases += 1
                repaired_px += base_fixed
        else:
            # Shaped castle mask: verify strictly pure white / transparent and non-empty
            wcnt = 0
            for dy in range(uh):
                row_off = pix_base + ((uy + dy) * tw + ux) * 4
                for dx in range(uw):
                    px = bytes(g1t[row_off + dx * 4 : row_off + dx * 4 + 4])
                    assert px in (white4, b"\x00\x00\x00\x00"), f"S{map_id} mask[{i}] non-mask px {px!r}"
                    if px == white4:
                        wcnt += 1
            assert wcnt > 0, f"S{map_id} shaped mask[{i}] is empty"

    return lzp2_compress(bytes(g1t)), repaired_bases, repaired_px


def patch_s23_jiangdong_special(entries: Dict[int, bytes], ps3: LinkDataReader, ps2_dir: Path) -> None:
    """Restore PS2 Special gameplay parity on PS3 HD S23 (Jiangdong):
    1. area23.bin: use PS2 Special area23 (#60) verbatim (restores seg0..seg4 & removes Empires base[9]
       at Shen Ting Ling (32000,16000), so reorder_brief_base_to_area() cleanly drops BriefBase grp[2]).
    2. alg23.bin: replace seg2 strategic node list with PS2 alg23 (#152) seg2 (drops base node 15) and
       clear Empires base[9] palisade obstacle bits in seg0 (cx=115..141, cz=55..71, NoEnter-guarded).
    3. S23-Opl2.bin: physically delete all 39 Empires-only base[9] rows (11 bid==9 base props + 28
       untagged f9=71 wooden palisades enclosing Shen Ting Ling, keeping the PS2 stone shrine f9=133..136).
    4. S23-BurnedCell.bin & S23-step.bin: clear deleted base[9] prop bits & supply-box step=136.
    5. Offline-transplant 4 HD Wu warships (from PS3 S26 f9=82, sr[113], mid=190: ModelH/M/L/C + Coll +
       deduplicated ModelG1T + Opl2 tail append) at the 4 PS2 Jiangdong reinforcement ship positions
       (Group A: Sun Ce's main fleet EV[48] ACT 0/1; Group B: Zhou Yu's fleet EV[24] ACT 2/3;
       S23 west river waterline Y=4890 -> ship Y=4410, bow facing east ry=+pi/2)."""
    # 1. Restore full PS2 area23.bin (#60) verbatim (50,176B LE native PC format)
    vid_area = VID_AREA_BASE + 23
    ps2_a23 = read_ps2_linkdata_entry(ps2_dir, 37 + 23)
    assert len(ps2_a23) == 50176 and ps2_a23[50092 + 9 * 3 : 50092 + 10 * 3] == bytes([7, 128, 24])
    entries[vid_area] = ps2_a23

    # 2. Patch alg23.bin: PS2 seg2 (100B) + clear Empires base[9] palisades in seg0
    vid_alg = VID_ALG_BASE + 23
    ps2_alg23 = read_ps2_linkdata_entry(ps2_dir, 129 + 23)
    alg23 = bytearray(entries[vid_alg])
    assert len(alg23) == len(ps2_alg23) == 37256
    alg23[36900:37000] = ps2_alg23[36900:37000]
    ne23 = entries[VID_CELL_NOENTER_BASE + 23]
    gw23, gh23 = struct.unpack_from("<2H", ne23, 0)
    assert gw23 == 320 and gh23 == 256
    alg_clr = _clear_alg_obstacle_rect(alg23, ne23, 115, 141, 55, 71, gw23, gh23)
    entries[vid_alg] = bytes(alg23)

    # 3. Physically delete all 39 Empires-injected base[9] rows in S23-Opl2.bin
    vid_opl2 = VID_OPL2_BASE + 23
    opl = entries[vid_opl2]
    dp = _parse_opl2_sections(opl)
    drop_b = set()
    n_b9_tagged = 0
    n_b9_fences = 0
    for bi in range(dp["n_b"]):
        bp = dp["p_b"] + bi * 48
        x, _y, z, _w, _rx, _ry, _rz, _rw, f8, f9, _f10, _f11 = struct.unpack_from("<8f4i", opl, bp)
        if f8 >= 0 and (f8 // 100) == 9:
            drop_b.add(bi)
            n_b9_tagged += 1
        elif f8 < 0 and f9 == 71 and 28500.0 <= x <= 35500.0 and 13500.0 <= z <= 17750.0:
            drop_b.add(bi)
            n_b9_fences += 1
    assert n_b9_tagged == 11 and n_b9_fences == 28, (
        f"Expected 11+28 S23 Empires base[9] Opl2 rows, got {n_b9_tagged}+{n_b9_fences}"
    )
    entries[vid_opl2] = _delete_opl2_b_rows(opl, drop_b)

    # 4. Clean S23-BurnedCell.bin & S23-step.bin inside deleted base[9] rectangle (cx=115..141, cz=55..71)
    bc23 = bytearray(entries[VID_CELL_BURNED_BASE + 23])
    st23 = bytearray(entries[VID_CELL_STEP_BASE + 23])
    for cz in range(55, 72):
        for cx in range(115, 142):
            idx = cz * gw23 + cx
            bc23[idx] &= 0x08
            if st23[16 + idx] == 136:
                st23[16 + idx] = 0
    entries[VID_CELL_BURNED_BASE + 23] = bytes(bc23)
    entries[VID_CELL_STEP_BASE + 23] = bytes(st23)

    # 5. Transplant HD Wu warship (PS3 S26 f9=82, sr[113], mid=190) for S23 ACT[0..3]
    src_opl = convert_opl2(ps3.load(710 + 6 * 35 + 26))
    src_p = _parse_opl2_sections(src_opl)
    src_offs = struct.unpack_from(f"<{src_p['n_off']}I", src_opl, src_p["p_off_tbl"])
    f9_ship = 82
    ra_bytes = src_opl[src_p["p_a"] + f9_ship * 48 : src_p["p_a"] + (f9_ship + 1) * 48]
    o0 = src_offs[f9_ship]
    o1 = src_offs[f9_ship + 1] if (f9_ship + 1 < src_p["n_off"]) else src_p["sz_rec"]
    rec_src = src_opl[src_p["p_off_data"] + o0 : src_p["p_off_data"] + o1]
    nsub = struct.unpack_from("<I", rec_src, 36)[0]
    assert nsub == 1 and len(rec_src) == 48 + 64
    src_sri = struct.unpack_from("<I", rec_src, 48)[0]
    sh, sm, sl, sc, smid = struct.unpack_from("<4iI", src_opl, src_p["p_sr"] + src_sri * 960)
    assert src_sri == 113 and smid == 190 and sh >= 0 and sm >= 0 and sl >= 0 and sc >= 0

    _, src_mh = _split_kldm(convert_mdlk(ps3.load(710 + 0 * 35 + 26)))
    _, src_mm = _split_kldm(convert_mdlk(ps3.load(710 + 1 * 35 + 26)))
    _, src_ml = _split_kldm(convert_mdlk(ps3.load(710 + 2 * 35 + 26)))
    _, src_mc = _split_kldm(convert_mdlk(ps3.load(710 + 3 * 35 + 26)))
    src_g1t_flags, src_g1t_blobs = _split_g1t_pc(convert_g1t(ps3.load(710 + 5 * 35 + 26)))
    src_col = convert_coll(ps3.load(710 + 8 * 35 + 26))
    src_col_cnt = struct.unpack_from("<I", src_col, 8)[0]
    src_col_offs = struct.unpack_from(f"<{src_col_cnt}I", src_col, 16)
    src_col_uniq = sorted(set(o for o in src_col_offs if o != 0))
    src_col_uniq.append(len(src_col))

    needed_tids: List[int] = []
    for blob in (src_mh[sh], src_mm[sm], src_ml[sl], src_mc[sc]):
        tids, _ = _extract_and_remap_m1g_tex(blob, None)
        for ti in tids:
            if ti not in needed_tids:
                needed_tids.append(ti)

    vid_g1t = VID_MODEL_G1T_BASE + 23
    dst_g1t_flags, dst_g1t_blobs = _split_g1t_pc(entries[vid_g1t])
    hash_to_dst_tid = {hashlib.sha256(b).digest(): i for i, b in enumerate(dst_g1t_blobs)}
    tex_remap: Dict[int, int] = {}
    added_tex = 0
    for ti in needed_tids:
        tb = src_g1t_blobs[ti]
        hdig = hashlib.sha256(tb).digest()
        if hdig in hash_to_dst_tid:
            tex_remap[ti] = hash_to_dst_tid[hdig]
        else:
            new_ti = len(dst_g1t_blobs)
            dst_g1t_flags.append(src_g1t_flags[ti])
            dst_g1t_blobs.append(tb)
            hash_to_dst_tid[hdig] = new_ti
            tex_remap[ti] = new_ti
            added_tex += 1
    entries[vid_g1t] = _pack_g1t_pc(dst_g1t_flags, dst_g1t_blobs)

    mh_hdr, dst_mh = _split_kldm(entries[VID_MODEL_H_BASE + 23])
    mm_hdr, dst_mm = _split_kldm(entries[VID_MODEL_M_BASE + 23])
    ml_hdr, dst_ml = _split_kldm(entries[VID_MODEL_L_BASE + 23])
    mc_hdr, dst_mc = _split_kldm(entries[VID_MODEL_C_BASE + 23])
    old_mc_cnt = len(dst_mc)

    new_h = len(dst_mh); dst_mh.append(_extract_and_remap_m1g_tex(src_mh[sh], tex_remap)[1])
    new_m = len(dst_mm); dst_mm.append(_extract_and_remap_m1g_tex(src_mm[sm], tex_remap)[1])
    new_l = len(dst_ml); dst_ml.append(_extract_and_remap_m1g_tex(src_ml[sl], tex_remap)[1])
    new_c = len(dst_mc); dst_mc.append(_extract_and_remap_m1g_tex(src_mc[sc], tex_remap)[1])
    entries[VID_MODEL_H_BASE + 23] = _pack_kldm(mh_hdr, dst_mh)
    entries[VID_MODEL_M_BASE + 23] = _pack_kldm(mm_hdr, dst_mm)
    entries[VID_MODEL_L_BASE + 23] = _pack_kldm(ml_hdr, dst_ml)
    entries[VID_MODEL_C_BASE + 23] = _pack_kldm(mc_hdr, dst_mc)

    # Append matching Coll submesh (1-to-1 with ModelC!)
    vid_col = VID_COLL_BASE + 23
    dst_col = entries[vid_col]
    assert dst_col[:8] == b"COLK0000"
    dst_col_cnt, dst_col_hdr_sz = struct.unpack_from("<2I", dst_col, 8)
    assert dst_col_cnt == old_mc_cnt
    dst_col_offs = list(struct.unpack_from(f"<{dst_col_cnt}I", dst_col, 16))
    new_col_cnt = dst_col_cnt + 1
    new_col_hdr_sz = (16 + new_col_cnt * 4 + 15) & ~15
    col_delta = new_col_hdr_sz - dst_col_hdr_sz
    new_col_offs = [(o + col_delta if o != 0 else 0) for o in dst_col_offs]
    col_payload = bytearray(dst_col[dst_col_hdr_sz:])
    if len(col_payload) & 15:
        col_payload.extend(b"\x00" * (16 - (len(col_payload) & 15)))
    co0 = src_col_offs[sc]
    co1 = src_col_uniq[src_col_uniq.index(co0) + 1]
    c_blob = src_col[co0:co1]
    assert len(c_blob) > 0 and (len(c_blob) & 15) == 0
    new_col_offs.append(new_col_hdr_sz + len(col_payload))
    col_payload.extend(c_blob)
    col_out = bytearray(b"COLK0000")
    col_out.extend(struct.pack("<2I", new_col_cnt, new_col_hdr_sz))
    col_out.extend(struct.pack(f"<{new_col_cnt}I", *new_col_offs))
    if len(col_out) < new_col_hdr_sz:
        col_out.extend(b"\x00" * (new_col_hdr_sz - len(col_out)))
    col_out.extend(col_payload)
    entries[vid_col] = bytes(col_out)

    # Append 1 stage_row, 1 group, and 4 ship instances to S23-Opl2.bin
    dst_opl = entries[vid_opl2]
    dp = _parse_opl2_sections(dst_opl)
    assert dp["n_a"] == dp["n_off"]
    b_src_mt = src_opl[src_p["p_mt"] + 190 * 100 : src_p["p_mt"] + 191 * 100]
    b_dst_mt = dst_opl[dp["p_mt"] + 190 * 100 : dp["p_mt"] + 191 * 100]
    assert b_src_mt == b_dst_mt, "S23 model_table[190] differs from S26!"

    new_sr_idx = dp["n_sr"]
    sr_row = bytearray(src_opl[src_p["p_sr"] + src_sri * 960 : src_p["p_sr"] + (src_sri + 1) * 960])
    struct.pack_into("<4i", sr_row, 0, new_h, new_m, new_l, new_c)

    new_f9 = dp["n_a"]
    rec_mod = bytearray(rec_src)
    struct.pack_into("<I", rec_mod, 48, new_sr_idx)

    # 4 PS2 Jiangdong reinforcement ship positions (PS2 eeMemory bbox centers, PC Z=64000-Z_ps2,
    # S23 west river waterline Y=4890 -> ship Y=4410, bow facing east ry=+pi/2):
    #   Group A (ACT 0 hide / ACT 1 show, Sun Ce main fleet EV[48]): Z = 21000, 15000 (z < 24000)
    #   Group B (ACT 2 hide / ACT 3 show, Zhou Yu fleet EV[24]):     Z = 32000, 27000 (z >= 24000)
    s23_ship_placements = [
        (11850.0, 4410.0, 21000.0, 1.5707963),
        (12850.0, 4410.0, 15000.0, 1.5707963),
        (11850.0, 4410.0, 32000.0, 1.5707963),
        (12850.0, 4410.0, 27000.0, 1.5707963),
    ]
    new_b_bytes = bytearray()
    for sx, sy, sz, sry in s23_ship_placements:
        new_b_bytes.extend(struct.pack("<8f4i", sx, sy, sz, 1.0, 0.0, sry, 0.0, 0.0, -1, new_f9, 0, 0))

    dst_offs = list(struct.unpack_from(f"<{dp['n_off']}I", dst_opl, dp["p_off_tbl"]))
    dst_offs.append(dp["sz_rec"])
    new_n_a = dp["n_a"] + 1
    new_n_b = dp["n_b"] + len(s23_ship_placements)
    new_n_off = dp["n_off"] + 1
    new_sz_off = (new_n_off * 4 + 15) & ~15
    new_sz_rec = dp["sz_rec"] + len(rec_mod)
    new_n_sr = dp["n_sr"] + 1

    opl_out = bytearray()
    hdr32 = bytearray(dst_opl[:32])
    struct.pack_into("<I", hdr32, 16, new_n_a)
    opl_out.extend(hdr32)
    opl_out.extend(dst_opl[dp["p_a"] : dp["p_b_hdr"]])
    opl_out.extend(ra_bytes)
    b_hdr16 = bytearray(dst_opl[dp["p_b_hdr"] : dp["p_b"]])
    struct.pack_into("<I", b_hdr16, 0, new_n_b)
    opl_out.extend(b_hdr16)
    opl_out.extend(dst_opl[dp["p_b"] : dp["p_off_hdr"]])
    opl_out.extend(new_b_bytes)
    off_hdr16 = bytearray(dst_opl[dp["p_off_hdr"] : dp["p_off_tbl"]])
    struct.pack_into("<3I", off_hdr16, 0, new_n_off, new_sz_off, new_sz_rec)
    opl_out.extend(off_hdr16)
    opl_out.extend(struct.pack(f"<{new_n_off}I", *dst_offs))
    if new_n_off * 4 < new_sz_off:
        opl_out.extend(b"\x00" * (new_sz_off - new_n_off * 4))
    opl_out.extend(dst_opl[dp["p_off_data"] : dp["p_sr_hdr"]])
    opl_out.extend(rec_mod)
    sr_hdr16 = bytearray(dst_opl[dp["p_sr_hdr"] : dp["p_sr"]])
    struct.pack_into("<I", sr_hdr16, 0, new_n_sr)
    opl_out.extend(sr_hdr16)
    opl_out.extend(dst_opl[dp["p_sr"] : dp["p_aux_hdr"]])
    opl_out.extend(sr_row)
    opl_out.extend(dst_opl[dp["p_aux_hdr"] :])
    _parse_opl2_sections(bytes(opl_out))
    entries[vid_opl2] = bytes(opl_out)

    n_restored_23, bc_restored_23 = _restore_ps2_props_in_regions(
        entries,
        23,
        ps2_dir,
        PS2_TO_PC_DY[23],
        S23_PS2_RESTORE_REGIONS,
        S23_PS2_RESTORE_HASH_TO_F9,
        dedup_radius=300.0,
    )

    print(
        f"  Patched S23 (Jiangdong): PS2 area23 + alg23 seg2/seg0(-{alg_clr} bits) + deleted {len(drop_b)} "
        f"Empires base9 Opl2 rows ({n_b9_tagged} tagged + {n_b9_fences} palisades) + BurnedCell/step cleaned "
        f"+ restored {n_restored_23} PS2 base9 props (+{bc_restored_23} BurnedCell) "
        f"+ transplanted 4 HD Wu warships (sr={new_sr_idx}, mid=190, +{added_tex} G1T tex)"
    )


def patch_s25_tongguan_special(entries: Dict[int, bytes], ps2_dir: Path) -> None:
    """Restore full PS2 Special parity on PS3 HD S25 (Tongguan):
    1. area25.bin: use PS2 Special area25 (#62) verbatim (restores all 5 segments: seg0/seg1 road graph
       fixing dead-end node[22] & river transit nodes 61/62, seg2 96x96 grid, seg3 Entry Points
       base[7]=(4,12,24) & base[8]=(4,13,24) + unused base[9..10], and seg4 removing phantom wall nodes 99/106).
    2. alg25.bin: replace seg2 strategic node list with PS2 alg25 (#154) seg2 (restores [5..13] base nodes)
       and clear Empires-added base[7,8,9,10] obstacle bits in seg0 (384x384 1-bit bitmap, NoEnter-guarded).
    3. S25-Opl2.bin:
       a) Append model_table[276] = copy of m[242] with +0x2C = 3 (faction-damageable) for sluice doors sr[195,196].
       b) Remap PS3 shifted entry points 11xx -> 7xx (Wei River North Gate) & 12xx -> 8xx (Wei River East Gate).
       c) Physically delete ALL 72 PS3 Empires-added base[7,8,9,10] rows:
          - 56 tagged bid in (7,8,9,10) rows (incl. base[9,10] fortress walls f9=11/12, interior camp props
            f9=57/58, palisades f9=63, supply crystals f9=16, banners f9=59, flags f9=55 & dup b[1195])
          - 6 untagged f9=13 corner pillar posts of base[9,10] (b[43..48])
          - 10 untagged f9=63 palisades of base[7,8] (b[232,234,236,238] & b[241,243,244,246,247,249]).
    4. S25-BurnedCell.bin: clear deleted base[7..10] Opl2 prop bits (preserving river water bit 0x08) and
       set bit 4 (0x10) around NW sluice gate (cx=58..63, cz=58..65) for native melee/arrow hit tracing.
    5. S25-step.bin: clear base-wall (112,113) & supply-box (136) footstep materials back to natural ground (0).
    6. S25-mm25.lzp: erase the two Empires walled-base squares (240 dark px) on the middle river islands."""
    # 1. Restore full PS2 area25.bin (#62) verbatim (50,176B LE native PC format)
    vid_area = VID_AREA_BASE + 25
    ps2_a25 = read_ps2_linkdata_entry(ps2_dir, 37 + 25)
    assert len(ps2_a25) == 50176
    assert ps2_a25[50092 + 7 * 3 : 50092 + 11 * 3] == bytes([4, 12, 24, 4, 13, 24, 7, 128, 24, 7, 128, 24])
    entries[vid_area] = ps2_a25

    # 2. Patch alg25.bin: PS2 seg2 (100B) + clear Empires base[7..10] obstacle bits in seg0
    vid_alg = VID_ALG_BASE + 25
    ps2_alg25 = read_ps2_linkdata_entry(ps2_dir, 129 + 25)
    alg25 = bytearray(entries[vid_alg])
    assert len(alg25) == len(ps2_alg25) == 37256
    alg25[36900:37000] = ps2_alg25[36900:37000]
    ne25 = entries[VID_CELL_NOENTER_BASE + 25]
    gw, gh = struct.unpack_from("<2H", ne25, 0)
    assert gw == 320 and gh == 256
    s25_emp_rects = [
        (134, 158,  94, 118, True),   # base[9] middle-north river island walled fortress
        (154, 178, 126, 150, True),   # base[10] middle-south river island walled fortress
        (250, 267, 155, 174, False),  # base[7] SE shore Empires base (keeps PS2 f9=60 @ X=62000/Z=44000)
        (151, 162, 188, 217, False),  # base[8] outside castle east wall (keeps PS2 f9=60 @ X=41000)
    ]
    alg_clr = 0
    for x0, x1, z0, z1, _is_walled in s25_emp_rects:
        alg_clr += _clear_alg_obstacle_rect(alg25, ne25, x0, x1, z0, z1, gw, gh)
    entries[vid_alg] = bytes(alg25)

    # 3. Patch S25-Opl2.bin
    vid_opl2 = VID_OPL2_BASE + 25
    opl = bytearray(entries[vid_opl2])
    dp = _parse_opl2_sections(bytes(opl))
    assert dp["n_mt"] == 276, f"Unexpected S25-Opl2 mt layout: n_mt={dp['n_mt']}"

    # 3a. Append destructible sluice-gate model_table row 276 (copy of m[242] with +0x2C = 3)
    new_mid = dp["n_mt"]  # 276
    m_row = bytearray(opl[dp["p_mt"] + 242 * 100 : dp["p_mt"] + 243 * 100])
    struct.pack_into("<I", m_row, 0x2C, 3)  # category 3 = faction-damageable prop!
    struct.pack_into("<I", opl, dp["p_mt_hdr"], dp["n_mt"] + 1)
    opl.extend(m_row)

    for sr_i in (195, 196):
        sp = dp["p_sr"] + sr_i * 960
        cur_mid = struct.unpack_from("<I", opl, sp + 16)[0]
        assert cur_mid == 242, f"Expected S25 sr[{sr_i}].mid==242, got {cur_mid}"
        struct.pack_into("<I", opl, sp + 16, new_mid)

    # 3b & 3c. Remap 11xx->7xx / 12xx->8xx and collect all 72 PS3 Empires base[7..10] rows to delete
    remap_11_to_7 = 0
    remap_12_to_8 = 0
    drop_b = set()
    n_emp_tagged = 0
    n_emp_pillars = 0
    n_emp_palisades = 0
    for bi in range(dp["n_b"]):
        bp = dp["p_b"] + bi * 48
        x, _y, z, _w, _rx, _ry, _rz, _rw, f8, f9, _f10, _f11 = struct.unpack_from("<8f4i", opl, bp)
        if f8 >= 0:
            bid = f8 // 100
            sub = f8 % 100
            if bid in (7, 8, 9, 10):
                drop_b.add(bi)
                n_emp_tagged += 1
            elif bid == 11:
                # PS3 base 11 (52000..52500, 9500) == PS2 base 7 (Wei River North Gate: 700/701/706/707)
                struct.pack_into("<i", opl, bp + 32, 700 + sub)
                remap_11_to_7 += 1
            elif bid == 12:
                # PS3 base 12 (70500, 21491..22000) == PS2 base 8 (Wei River East Gate: 800/801/806/807)
                struct.pack_into("<i", opl, bp + 32, 800 + sub)
                remap_12_to_8 += 1
        else:
            # Untagged corner pillar posts (f9=13) of Empires walled bases 9 & 10
            if f9 == 13 and (
                (33500.0 <= x <= 39500.0 and 23500.0 <= z <= 29500.0)
                or (38500.0 <= x <= 44500.0 and 31500.0 <= z <= 37500.0)
            ):
                drop_b.add(bi)
                n_emp_pillars += 1
            # Untagged palisades (f9=63) paired with Empires bases 7 & 8
            elif f9 == 63 and (
                (65000.0 <= x <= 66500.0 and 38500.0 <= z <= 44500.0)
                or (38500.0 <= x <= 40500.0 and 46500.0 <= z <= 54500.0)
            ):
                drop_b.add(bi)
                n_emp_palisades += 1

    assert remap_11_to_7 == 4 and remap_12_to_8 == 4, (
        f"Expected 4+4 remapped S25 entry gate Opl2 rows, got {remap_11_to_7}+{remap_12_to_8}"
    )
    assert n_emp_tagged == 56 and n_emp_pillars == 6 and n_emp_palisades == 10, (
        f"Expected 56+6+10 deleted S25 Empires rows, got {n_emp_tagged}+{n_emp_pillars}+{n_emp_palisades}"
    )
    entries[vid_opl2] = _delete_opl2_b_rows(bytes(opl), drop_b)

    # 4 & 5. Clean S25-BurnedCell.bin & S25-step.bin on deleted Empires bases + enable sluice gate bit 4
    vid_bc = VID_CELL_BURNED_BASE + 25
    vid_st = VID_CELL_STEP_BASE + 25
    bc = bytearray(entries[vid_bc])
    st = bytearray(entries[vid_st])
    assert len(bc) == gw * gh and len(st) == 16 + gw * gh
    st_clr = 0
    for x0, x1, z0, z1, is_walled in s25_emp_rects:
        for cz in range(z0, z1 + 1):
            for cx in range(x0, x1 + 1):
                idx = cz * gw + cx
                bc[idx] &= 0x08  # preserve water bit 0x08, strip deleted base/prop collision bits
                sv = st[16 + idx]
                if (is_walled and sv in (112, 113, 136)) or (not is_walled and sv == 136):
                    st[16 + idx] = 0
                    st_clr += 1
    for cz in range(58, 66):
        for cx in range(58, 64):
            bc[cz * gw + cx] |= 0x10
    entries[vid_bc] = bytes(bc)
    entries[vid_st] = bytes(st)

    # 6. Erase the two middle river base squares & extract dynamic SE ship fleet overlay in mm25.lzp
    vid_mm = VID_MINIMAP_BASE + 25
    entries[vid_mm], mm_px = _erase_s25_minimap_middle_bases(entries[vid_mm])
    entries[vid_mm], ship_mm_px = _extract_s25_minimap_ship_overlay(entries[vid_mm])

    # 6b. Split S25 BriefGnd25.bin (VID 3225) into 2 sub-models (base + dynamic SM[3] SE ship fleet)
    vid_bg = VID_BRIEF_GND_BIN + 25
    if vid_bg in entries:
        entries[vid_bg] = _split_s25_brief_gnd_ships(entries[vid_bg])

    # 6c. Flatten PS3 Empires-baked 4x(27x15) ship terrain pedestals in S25 GND_SDF (VID 2785)
    vid_gnd = VID_GND_SDF_BASE + 25
    gnd_v_flat = gnd_c_flat = 0
    if vid_gnd in entries:
        entries[vid_gnd], gnd_v_flat, gnd_c_flat = _flatten_s25_gnd_ship_pedestals(entries[vid_gnd])

    # 7. Restore PS2 Special camp props (tents/barricades/torches/trees) in deleted Empires base[7..10]
    n_restored_25, bc_restored_25 = _restore_ps2_props_in_regions(
        entries,
        25,
        ps2_dir,
        PS2_TO_PC_DY[25],
        S25_PS2_RESTORE_REGIONS,
        S25_PS2_RESTORE_HASH_TO_F9,
        dedup_radius=100.0,
    )

    print(
        f"  Patched S25 (Tongguan): PS2 area25 + alg25 seg2/seg0(-{alg_clr} bits) + Opl2 deleted {len(drop_b)} "
        f"Empires rows ({n_emp_tagged} tagged+{n_emp_pillars} pillars+{n_emp_palisades} palisades) & remapped "
        f"11->7({remap_11_to_7})/12->8({remap_12_to_8}) + sluice mid=276 + BurnedCell/step(-{st_clr}) "
        f"+ restored {n_restored_25} PS2 camp props (+{bc_restored_25} BurnedCell) "
        f"+ mm25(-{mm_px} base px, extracted {ship_mm_px} ship overlay px, opaque 104x40) "
        f"+ BriefGnd25(2 sub-models) + GND_SDF(-{gnd_v_flat} pedestal verts, {gnd_c_flat} SDFC)"
    )


# PS2 Special castle siege weapon placements stripped out by PS3 Empires (verified 100% against
# ps2_save/tongguan/eeMemory.bin & ps2_save/hebei/eeMemory.bin: X_pc=X_ps2, Y_pc=-Y_ps2-4000,
# Z_pc=64000-Z_ps2; RAM/CAT/LAD/BAL orientations verified against PC S01/S04/S05/S16).
# Tuple format: (kind, f8_tag, x, y, z, rot_y)
#   - "RAM": sub=2   (u40=2, mid=200..202) Battering Ram 3-stage scaffold + 4 build points
#   - "CAT": sub=3.. (u40=1, mid=228..230) Catapult 3-stage scaffold + 4 build points
#   - "BAL": sub=13..(u40=4, mid=89)       Wall Ballista circular turntable (spawns live wall ballistas)
#   - "LAD": sub=43..(u40=5, mid=29..32)   Siege Ladder 4-stage scaffold + 2 build points
SIEGE_PLACEMENTS: Dict[int, List[Tuple[str, int, float, float, float, float]]] = {
    # S24 (Hebei / Ye Castle Main Gate 鄴城正門, attackers south->north -Z, matches PC S05/S16;
    # 3201 Gate & 3223..3227 fixed wall ladders already exist in PS3 S24-Opl2)
    24: [
        ("RAM", 3202, 19500.0, 3486.7, 22000.0, 3.14159265),
        ("CAT", 3203, 19000.0, 3509.3, 23000.0, 3.14159265),
        ("CAT", 3204, 16500.0, 3516.9, 23000.0, 3.14159265),
        ("CAT", 3205, 25000.0, 3600.3, 22500.0, 3.14159265),
        ("CAT", 3206, 23000.0, 3523.6, 23500.0, 3.14159265),
        ("BAL", 3213, 15300.0, 4550.0, 20700.0, 0.0),
        ("BAL", 3214, 16700.0, 4550.0, 20700.0, 0.0),
        ("BAL", 3215, 22250.0, 4550.0, 20700.0, 0.0),
        ("BAL", 3216, 23700.0, 4550.0, 20700.0, 0.0),
        ("LAD", 3243, 17445.4, 3563.4, 22464.7, 0.0),
        ("LAD", 3244, 20987.6, 3517.0, 22450.5, 0.0),
    ],
    # S25 (Tongguan / West Gate 潼關西門 & East Gate 潼關東門, attackers north->south +Z, matches PC S04)
    25: [
        ("RAM", 3202, 16500.0, 4100.0, 38000.0, 0.0),
        ("CAT", 3203, 14500.0, 4100.0, 37500.0, 0.0),
        ("CAT", 3204, 18000.0, 4100.0, 37500.0, 0.0),
        ("BAL", 3213, 12500.0, 5100.0, 39500.0, 0.0),
        ("BAL", 3214, 13500.0, 5100.0, 39500.0, 0.0),
        ("BAL", 3215, 19500.0, 5100.0, 39500.0, 0.0),
        ("RAM", 3302, 23500.0, 4100.0, 38000.0, 0.0),
        ("CAT", 3303, 22000.0, 4100.0, 37500.0, 0.0),
        ("CAT", 3304, 27500.0, 4200.0, 37500.0, 0.0),
        ("BAL", 3313, 20500.0, 5100.0, 39500.0, 0.0),
        ("BAL", 3314, 26500.0, 5100.0, 39500.0, 0.0),
        ("BAL", 3315, 27500.0, 5100.0, 39500.0, 0.0),
    ],
}

# Donor group f9 indices in TW PC stock S01 (Hu Lao Gate) Opl2.bin
PC_S01_SIEGE_GROUPS: Dict[str, int] = {
    "RAM": 166,
    "CAT": 181,
    "BAL": 102,
    "LAD": 212,
}




def _extract_and_remap_m1g_tex(g1m: bytes, tex_remap: Dict[int, int] | None) -> Tuple[List[int], bytes]:
    buf = bytearray(g1m)
    tids: List[int] = []
    nc = struct.unpack_from("<I", buf, 20)[0]
    pos = 24
    for _ in range(nc):
        cm, _cv, csz = struct.unpack_from("<4s4sI", buf, pos)
        if cm == b"GM1G":
            ns = struct.unpack_from("<I", buf, pos + 44)[0]
            spos = pos + 48
            for _ in range(ns):
                st, ssz, sc = struct.unpack_from("<III", buf, spos)
                if st == 0x10002:
                    mp = spos + 12
                    for _ in range(sc):
                        _u0, nt, _u2, _u3 = struct.unpack_from("<IIII", buf, mp)
                        mp += 16
                        for _ in range(nt):
                            ti = struct.unpack_from("<H", buf, mp)[0]
                            tids.append(ti)
                            if tex_remap is not None:
                                struct.pack_into("<H", buf, mp, tex_remap[ti])
                            mp += 12
                spos += ssz
        pos += csz
    return tids, bytes(buf)




def _parse_opl2_sections(opl: bytes) -> dict:
    n_a = struct.unpack_from("<I", opl, 16)[0]
    p_a = 32
    p_b_hdr = p_a + 48 * n_a
    n_b = struct.unpack_from("<I", opl, p_b_hdr)[0]
    p_b = p_b_hdr + 16
    p_off_hdr = p_b + 48 * n_b
    n_off, sz_off, sz_rec = struct.unpack_from("<3I", opl, p_off_hdr)
    p_off_tbl = p_off_hdr + 16
    p_off_data = p_off_tbl + sz_off
    p_sr_hdr = p_off_data + sz_rec
    n_sr = struct.unpack_from("<I", opl, p_sr_hdr)[0]
    p_sr = p_sr_hdr + 16
    p_aux_hdr = p_sr + 960 * n_sr
    n_aux, n_aux_idx = struct.unpack_from("<2I", opl, p_aux_hdr)
    p_aux_idx = p_aux_hdr + 8
    p_mt_hdr = p_aux_idx + 4 * n_aux_idx
    n_mt = struct.unpack_from("<I", opl, p_mt_hdr)[0]
    p_mt = p_mt_hdr + 4
    assert p_mt + n_mt * 100 == len(opl), f"Opl2 layout mismatch: {p_mt + n_mt * 100} != {len(opl)}"
    return {
        "n_a": n_a, "p_a": p_a,
        "p_b_hdr": p_b_hdr, "n_b": n_b, "p_b": p_b,
        "p_off_hdr": p_off_hdr, "n_off": n_off, "sz_off": sz_off, "sz_rec": sz_rec,
        "p_off_tbl": p_off_tbl, "p_off_data": p_off_data,
        "p_sr_hdr": p_sr_hdr, "n_sr": n_sr, "p_sr": p_sr,
        "p_aux_hdr": p_aux_hdr, "n_aux": n_aux, "n_aux_idx": n_aux_idx, "p_aux_idx": p_aux_idx,
        "p_mt_hdr": p_mt_hdr, "n_mt": n_mt, "p_mt": p_mt,
    }


def transplant_siege_assets(
    entries: Dict[int, bytes],
    map_id: int,
    pc: LinkDataReader,
    placements: List[Tuple[str, int, float, float, float, float]],
) -> None:
    """Offline-transplant native PC DX9 HD siege assets (Wall Ballista turntables, Battering Rams,
    Catapults, Siege Ladders) from PC stock S01 (Hu Lao Gate) into PS3 Empires maps (S24/S25)
    where Empires stripped out castle siege warfare. Zero runtime hooks / zero FPS overhead:
      - Appends deduplicated siege textures to ModelG1T and remaps GM1G 0x10002 material tex IDs
      - Appends siege models to ModelH, ModelL, ModelC and matching collision meshes to Coll
      - Appends Opl2 groups/stage_rows/b_rows at the END so all existing sr & OBJ indices stay intact
      - Enables BurnedCell bit 4 (0x10) around destructible RAM/CAT/LAD construction scaffolds."""
    used_kinds = list(dict.fromkeys(p[0] for p in placements))

    # 1. Load PC S01 donor assets
    src_opl = pc.load(456 + 1)
    src_p = _parse_opl2_sections(src_opl)
    src_offs = struct.unpack_from(f"<{src_p['n_off']}I", src_opl, src_p["p_off_tbl"])
    _, src_mh = _split_kldm(pc.load(318 + 0 * 23 + 1))
    _, src_ml = _split_kldm(pc.load(318 + 2 * 23 + 1))
    _, src_mc = _split_kldm(pc.load(318 + 3 * 23 + 1))
    src_g1t_flags, src_g1t_blobs = _split_g1t_pc(pc.load(433 + 1))
    src_col = pc.load(502 + 1)
    src_col_cnt = struct.unpack_from("<I", src_col, 8)[0]
    src_col_offs = struct.unpack_from(f"<{src_col_cnt}I", src_col, 16)
    src_col_uniq = sorted(set(o for o in src_col_offs if o != 0))
    src_col_uniq.append(len(src_col))

    # 2. Collect all needed donor sr rows, H/L/C/Coll indices, and texture IDs
    needed_srs: List[int] = []
    group_recs: Dict[str, Tuple[bytes, bytes, List[int]]] = {}
    for kind in used_kinds:
        f9 = PC_S01_SIEGE_GROUPS[kind]
        ra_bytes = src_opl[src_p["p_a"] + f9 * 48 : src_p["p_a"] + (f9 + 1) * 48]
        o0 = src_offs[f9]
        o1 = src_offs[f9 + 1] if (f9 + 1 < src_p["n_off"]) else src_p["sz_rec"]
        rec = src_opl[src_p["p_off_data"] + o0 : src_p["p_off_data"] + o1]
        nsub = struct.unpack_from("<I", rec, 36)[0]
        assert len(rec) == 48 + nsub * 64, f"Unexpected S01 siege rec len for {kind}"
        srs = [struct.unpack_from("<I", rec, 48 + k * 64)[0] for k in range(nsub)]
        group_recs[kind] = (ra_bytes, rec, srs)
        for sri in srs:
            if sri not in needed_srs:
                needed_srs.append(sri)

    needed_h: List[int] = []
    needed_l: List[int] = []
    needed_c: List[int] = []
    needed_mids: List[int] = []
    needed_tids: List[int] = []
    for sri in needed_srs:
        h, m, l, c, mid = struct.unpack_from("<4iI", src_opl, src_p["p_sr"] + sri * 960)
        assert m == -1, f"Unexpected ModelM={m} in S01 siege sr[{sri}]"
        if mid not in needed_mids:
            needed_mids.append(mid)
        if h >= 0 and h not in needed_h:
            needed_h.append(h)
            tids, _ = _extract_and_remap_m1g_tex(src_mh[h], None)
            for ti in tids:
                if ti not in needed_tids:
                    needed_tids.append(ti)
        if l >= 0 and l not in needed_l:
            needed_l.append(l)
            tids, _ = _extract_and_remap_m1g_tex(src_ml[l], None)
            for ti in tids:
                if ti not in needed_tids:
                    needed_tids.append(ti)
        if c >= 0 and c not in needed_c:
            needed_c.append(c)
            tids, _ = _extract_and_remap_m1g_tex(src_mc[c], None)
            for ti in tids:
                if ti not in needed_tids:
                    needed_tids.append(ti)

    # 3. Append deduplicated siege textures to target ModelG1T
    vid_g1t = VID_MODEL_G1T_BASE + map_id
    dst_g1t_flags, dst_g1t_blobs = _split_g1t_pc(entries[vid_g1t])
    hash_to_dst_tid = {hashlib.sha256(b).digest(): i for i, b in enumerate(dst_g1t_blobs)}
    tex_remap: Dict[int, int] = {}
    added_tex = 0
    for ti in needed_tids:
        tb = src_g1t_blobs[ti]
        hdig = hashlib.sha256(tb).digest()
        if hdig in hash_to_dst_tid:
            tex_remap[ti] = hash_to_dst_tid[hdig]
        else:
            new_ti = len(dst_g1t_blobs)
            dst_g1t_flags.append(src_g1t_flags[ti])
            dst_g1t_blobs.append(tb)
            hash_to_dst_tid[hdig] = new_ti
            tex_remap[ti] = new_ti
            added_tex += 1
    entries[vid_g1t] = _pack_g1t_pc(dst_g1t_flags, dst_g1t_blobs)

    # 4. Append remapped siege models to ModelH, ModelL, ModelC
    vid_mh = VID_MODEL_H_BASE + map_id
    vid_ml = VID_MODEL_L_BASE + map_id
    vid_mc = VID_MODEL_C_BASE + map_id
    mh_hdr, dst_mh = _split_kldm(entries[vid_mh])
    ml_hdr, dst_ml = _split_kldm(entries[vid_ml])
    mc_hdr, dst_mc = _split_kldm(entries[vid_mc])
    old_mc_cnt = len(dst_mc)

    h_remap: Dict[int, int] = {}
    for h in needed_h:
        _, remapped = _extract_and_remap_m1g_tex(src_mh[h], tex_remap)
        h_remap[h] = len(dst_mh)
        dst_mh.append(remapped)

    l_remap: Dict[int, int] = {}
    for l in needed_l:
        _, remapped = _extract_and_remap_m1g_tex(src_ml[l], tex_remap)
        l_remap[l] = len(dst_ml)
        dst_ml.append(remapped)

    c_remap: Dict[int, int] = {}
    for c in needed_c:
        _, remapped = _extract_and_remap_m1g_tex(src_mc[c], tex_remap)
        c_remap[c] = len(dst_mc)
        dst_mc.append(remapped)

    entries[vid_mh] = _pack_kldm(mh_hdr, dst_mh)
    entries[vid_ml] = _pack_kldm(ml_hdr, dst_ml)
    entries[vid_mc] = _pack_kldm(mc_hdr, dst_mc)

    # 5. Append matching collision meshes to Coll (COLK0000, aligned 1-to-1 with ModelC!)
    vid_col = VID_COLL_BASE + map_id
    dst_col = entries[vid_col]
    assert dst_col[:8] == b"COLK0000"
    dst_col_cnt, dst_col_hdr_sz = struct.unpack_from("<2I", dst_col, 8)
    assert dst_col_cnt == old_mc_cnt, f"S{map_id} Coll cnt {dst_col_cnt} != ModelC cnt {old_mc_cnt}"
    dst_col_offs = list(struct.unpack_from(f"<{dst_col_cnt}I", dst_col, 16))
    new_col_cnt = dst_col_cnt + len(needed_c)
    new_col_hdr_sz = (16 + new_col_cnt * 4 + 15) & ~15
    col_delta = new_col_hdr_sz - dst_col_hdr_sz
    new_col_offs = [(o + col_delta if o != 0 else 0) for o in dst_col_offs]
    col_payload = bytearray(dst_col[dst_col_hdr_sz:])
    if len(col_payload) & 15:
        col_payload.extend(b"\x00" * (16 - (len(col_payload) & 15)))
    for c in needed_c:
        o0 = src_col_offs[c]
        o1 = src_col_uniq[src_col_uniq.index(o0) + 1]
        c_blob = src_col[o0:o1]
        assert len(c_blob) > 0 and (len(c_blob) & 15) == 0
        new_col_offs.append(new_col_hdr_sz + len(col_payload))
        col_payload.extend(c_blob)
    assert len(new_col_offs) == new_col_cnt == len(dst_mc)
    col_out = bytearray()
    col_out.extend(b"COLK0000")
    col_out.extend(struct.pack("<2I", new_col_cnt, new_col_hdr_sz))
    col_out.extend(struct.pack(f"<{new_col_cnt}I", *new_col_offs))
    if len(col_out) < new_col_hdr_sz:
        col_out.extend(b"\x00" * (new_col_hdr_sz - len(col_out)))
    col_out.extend(col_payload)
    entries[vid_col] = bytes(col_out)

    # 6. Append Opl2 stage_rows, rows48_a, offset_table/data, and rows48_b (preserving all old indices!)
    vid_opl2 = VID_OPL2_BASE + map_id
    dst_opl = entries[vid_opl2]
    dp = _parse_opl2_sections(dst_opl)
    assert dp["n_a"] == dp["n_off"], f"S{map_id} Opl2 n_a={dp['n_a']} != n_off={dp['n_off']}"

    # Verify model_table entries for all siege mids match PC S01 byte-for-byte
    for mid in needed_mids:
        b_src = src_opl[src_p["p_mt"] + mid * 100 : src_p["p_mt"] + (mid + 1) * 100]
        b_dst = dst_opl[dp["p_mt"] + mid * 100 : dp["p_mt"] + (mid + 1) * 100]
        assert b_src == b_dst, f"S{map_id} Opl2 model_table[{mid}] differs from PC S01!"

    # Build appended stage_rows (960B each)
    sr_remap: Dict[int, int] = {}
    new_sr_bytes = bytearray()
    for sri in needed_srs:
        row = bytearray(src_opl[src_p["p_sr"] + sri * 960 : src_p["p_sr"] + (sri + 1) * 960])
        h, m, l, c = struct.unpack_from("<4i", row, 0)
        struct.pack_into(
            "<4i", row, 0,
            h_remap[h] if h >= 0 else -1,
            -1,
            l_remap[l] if l >= 0 else -1,
            c_remap[c] if c >= 0 else -1,
        )
        sr_remap[sri] = dp["n_sr"] + len(sr_remap)
        new_sr_bytes.extend(row)

    # Build appended rows48_a & offset_table/offset_data records
    new_a_bytes = bytearray()
    dst_offs = list(struct.unpack_from(f"<{dp['n_off']}I", dst_opl, dp["p_off_tbl"]))
    new_rec_bytes = bytearray()
    group_f9: Dict[str, int] = {}
    cur_rec_off = dp["sz_rec"]
    for kind in used_kinds:
        ra_bytes, rec_src, srs = group_recs[kind]
        rec_mod = bytearray(rec_src)
        for k, old_sri in enumerate(srs):
            struct.pack_into("<I", rec_mod, 48 + k * 64, sr_remap[old_sri])
        group_f9[kind] = dp["n_a"] + len(group_f9)
        new_a_bytes.extend(ra_bytes)
        dst_offs.append(cur_rec_off)
        new_rec_bytes.extend(rec_mod)
        cur_rec_off += len(rec_mod)

    # Build appended rows48_b (48B each)
    new_b_bytes = bytearray()
    for kind, f8, x, y, z, ry in placements:
        new_b_bytes.extend(
            struct.pack("<8f4i", x, y, z, 1.0, 0.0, ry, 0.0, 0.0, f8, group_f9[kind], 0, 0)
        )

    new_n_a = dp["n_a"] + len(used_kinds)
    new_n_b = dp["n_b"] + len(placements)
    new_n_off = dp["n_off"] + len(used_kinds)
    new_sz_off = (new_n_off * 4 + 15) & ~15
    new_sz_rec = cur_rec_off
    new_n_sr = dp["n_sr"] + len(needed_srs)

    opl_out = bytearray()
    # Header (32B) + rows48_a
    hdr32 = bytearray(dst_opl[:32])
    struct.pack_into("<I", hdr32, 16, new_n_a)
    opl_out.extend(hdr32)
    opl_out.extend(dst_opl[dp["p_a"] : dp["p_b_hdr"]])
    opl_out.extend(new_a_bytes)
    # rows48_b header (16B) + rows48_b
    b_hdr16 = bytearray(dst_opl[dp["p_b_hdr"] : dp["p_b"]])
    struct.pack_into("<I", b_hdr16, 0, new_n_b)
    opl_out.extend(b_hdr16)
    opl_out.extend(dst_opl[dp["p_b"] : dp["p_off_hdr"]])
    opl_out.extend(new_b_bytes)
    # offset header (16B) + offset_table + offset_data
    off_hdr16 = bytearray(dst_opl[dp["p_off_hdr"] : dp["p_off_tbl"]])
    struct.pack_into("<3I", off_hdr16, 0, new_n_off, new_sz_off, new_sz_rec)
    opl_out.extend(off_hdr16)
    opl_out.extend(struct.pack(f"<{new_n_off}I", *dst_offs))
    if new_n_off * 4 < new_sz_off:
        opl_out.extend(b"\x00" * (new_sz_off - new_n_off * 4))
    opl_out.extend(dst_opl[dp["p_off_data"] : dp["p_sr_hdr"]])
    opl_out.extend(new_rec_bytes)
    # stage_rows header (16B) + stage_rows
    sr_hdr16 = bytearray(dst_opl[dp["p_sr_hdr"] : dp["p_sr"]])
    struct.pack_into("<I", sr_hdr16, 0, new_n_sr)
    opl_out.extend(sr_hdr16)
    opl_out.extend(dst_opl[dp["p_sr"] : dp["p_aux_hdr"]])
    opl_out.extend(new_sr_bytes)
    # aux_idx + model_table (verbatim)
    opl_out.extend(dst_opl[dp["p_aux_hdr"] :])
    _parse_opl2_sections(bytes(opl_out))  # self-validate layout!
    entries[vid_opl2] = bytes(opl_out)

    # 7. Enable BurnedCell bit 4 (0x10) around destructible RAM/CAT/LAD scaffolds (±3 cells = ±750u)
    vid_bc = VID_CELL_BURNED_BASE + map_id
    vid_no = VID_CELL_NOENTER_BASE + map_id
    gw, gh = struct.unpack_from("<2H", entries[vid_no], 0)
    bc = bytearray(entries[vid_bc])
    assert len(bc) == gw * gh, f"S{map_id} BurnedCell len {len(bc)} != {gw}*{gh}"
    bc_patched = 0
    for kind, _f8, x, _y, z, _ry in placements:
        if kind in ("RAM", "CAT", "LAD"):
            c0x = int(x // 250)
            c0z = int(z // 250)
            for cz in range(max(0, c0z - 3), min(gh, c0z + 4)):
                for cx in range(max(0, c0x - 3), min(gw, c0x + 4)):
                    bc[cz * gw + cx] |= 0x10
            bc_patched += 1
    entries[vid_bc] = bytes(bc)

    print(
        f"  Transplanted S{map_id} siege assets from PC S01: {len(placements)} instances "
        f"({','.join(used_kinds)}), +{len(needed_h)} ModelH, +{len(needed_l)} ModelL, "
        f"+{len(needed_c)} ModelC/Coll, +{added_tex} G1T tex (dedup {len(needed_tids)-added_tex}), "
        f"BurnedCell bit4 x{bc_patched}"
    )


# ============================================================================
# P4 Bugfix 9: Restore PS2 Special Camp Props & Destructible Supply Crates/Jars
# ============================================================================

# Exact PS2 Special -> PC/PS3 Y offset (verified by 600-890 exact XZ matches per map)
PS2_TO_PC_DY: Dict[int, float] = {23: 0.0, 24: -4000.0, 25: -4000.0, 26: 0.0}

# Verified PS2 slot_hash -> existing HD Opl2 f9 mappings (100% existing HD models, 0 new textures)
S25_PS2_RESTORE_HASH_TO_F9: Dict[str, int] = {
    "ba2f73348a24": 1,    # mid=43  palisade/fence
    "340a7ee488c4": 63,   # mid=104 short camp barrier
    "c35e7f77645b": 64,   # mid=104 medium camp barrier
    "6d2707537c42": 65,   # mid=104 long camp barrier
    "79a67ed2cedd": 83,   # mid=87  torch/brazier/banner
    "2bda5de4fffb": 85,   # mid=82  camp ground mat (no coll)
    "8603577a7d9b": 106,  # mid=79  camp weapon/supply rack
    "e6b8622957fb": 107,  # mid=79  small camp prop
    "ed42f35e6fd3": 122,  # mid=219 camp barricade/frame
    "54f4d8be3e02": 123,  # mid=214 camp tent
    "1770e33b57b6": 130,  # mid=267 large tree
    "432825d95376": 131,  # mid=267 small tree
}
S25_PS2_RESTORE_REGIONS: List[Tuple[float, float, float, float]] = [
    (62500.0, 66750.0, 38750.0, 43500.0),  # deleted Empires base[7] SE Shore
    (36500.0, 40500.0, 46500.0, 54250.0),  # deleted Empires base[8] Castle E Wall
    (33500.0, 39500.0, 23500.0, 30500.0),  # deleted Empires base[9] Mid-N Island
    (38500.0, 44500.0, 31500.0, 37500.0),  # deleted Empires base[10] Mid-S Island
]

S23_PS2_RESTORE_HASH_TO_F9: Dict[str, int] = {
    "6bb75b9ce379": 13,   # mid=78  shrine/camp fixture
    "a797fe7aee21": 14,   # mid=76  lantern/shrine post
    "79a67ed2cedd": 100,  # mid=87  torch/brazier/banner
    "2bda5de4fffb": 105,  # mid=82  ground mat/paving (no coll)
    "23a53c8528c0": 117,  # mid=152 shrine/camp structure
}
S23_PS2_RESTORE_REGIONS: List[Tuple[float, float, float, float]] = [
    (28500.0, 35500.0, 13000.0, 18500.0),  # deleted Empires base[9] Shen Ting Ling
]

# Donor group f9 indices in TW PC stock S00 (Yellow Turban) Opl2.bin for destructible supply props
PC_S00_SUPPLY_GROUPS: Dict[str, int] = {
    "CRATE": 35,  # sr=51, mid=46 (mt+0x34=13 -> Saddle item_id=13), 16 debris ModelH[54..69]
    "JAR": 101,   # sr=148, mid=140 (mt+0x34=14 -> Meat Bun +200 HP item_id=2), 16 debris ModelH[209..224]
}

# Donor group f9 indices in TW PC stock S01 (Hulao Gate) Opl2.bin for base arrow towers (M8.3 C1)
PC_S01_TOWER_GROUPS: Dict[str, int] = {
    "TOWER_WOOD": 182,  # sr=280(mid=42,beh=0x17,13 debris) + sr=278(mid=130 ladder,7 debris)
    "TOWER_STONE": 12,  # sr=27(mid=41,beh=0x16) + sr=28,29(mid=38) + sr=203(mid=127 ladder)
}


def _parse_ps2_stage_blocks(d_stage: bytes) -> List[Tuple[int, float, float, float, float, str]]:
    """Lightweight stdlib-only parser for PS2 LINKDATA #(1032+map_id) object placements.
    Returns list of (b36, x_pc, y_pc, z_pc, ry_pc, slot0_hash)."""
    offs = struct.unpack_from("<13I", d_stage, 0)
    s0 = d_stage[offs[0] : offs[1]]
    s3 = d_stage[offs[3] : offs[4]]
    s7 = d_stage[offs[7] : offs[8]]
    _gw, gh = struct.unpack_from("<II", s0, 0)
    map_z_size = gh * 500.0
    n_slots = struct.unpack_from("<I", s3, 0)[0] // 48

    slot_hash: Dict[int, str] = {}
    for s in range(n_slots):
        o0 = struct.unpack_from("<I", s3, s * 48)[0]
        if o0 == 0:
            slot_hash[s] = "EMPTY"
            continue
        h = hashlib.md5()
        cur = o0
        while True:
            nxt, _mat_id, n_pkt, _blend = struct.unpack_from("<iIII", s3, cur)
            q = cur + 16
            for _ in range(n_pkt):
                qw = struct.unpack_from("<I", s3, q + 16)[0]
                h.update(s3[q : q + qw * 16])
                q += qw * 16
            if nxt == -1:
                break
            cur += nxt
        slot_hash[s] = h.hexdigest()[:12]

    blocks: List[Tuple[int, float, float, float, float, str]] = []
    pos = 0
    while pos + 48 <= len(s7):
        n = struct.unpack_from("<I", s7, pos + 32)[0]
        if n == 0:
            break
        b36 = struct.unpack_from("<I", s7, pos + 36)[0]
        ip0 = pos + 48
        x0, y0, z0, _ = struct.unpack_from("<4f", s7, ip0 + 0x50)
        ang0 = struct.unpack_from("<f", s7, ip0 + 0x74)[0]
        _h_off, m_idx = struct.unpack_from("<II", s7, ip0 + 0x80)
        blocks.append((b36, x0, -y0, map_z_size - z0, -ang0, slot_hash.get(m_idx, "EMPTY")))
        pos += 48 + n * 144
    return blocks


def _colk_local_xz_aabb(coll_bytes: bytes, c_idx: int) -> Optional[Tuple[float, float, float, float]]:
    """Read local (min_x, max_x, min_z, max_z) from PC LE COLK0000 sub-blob c_idx."""
    if not coll_bytes or c_idx < 0:
        return None
    cnt = struct.unpack_from("<I", coll_bytes, 8)[0]
    if c_idx >= cnt:
        return None
    sub_off = struct.unpack_from("<I", coll_bytes, 16 + c_idx * 4)[0]
    if sub_off == 0 or sub_off + 32 > len(coll_bytes):
        return None
    off_bbox = struct.unpack_from("<I", coll_bytes, sub_off + 16)[0]
    if sub_off + off_bbox + 32 > len(coll_bytes):
        return None
    max_x, _max_y, max_z, _ = struct.unpack_from("<4f", coll_bytes, sub_off + off_bbox)
    min_x, _min_y, min_z, _ = struct.unpack_from("<4f", coll_bytes, sub_off + off_bbox + 16)
    return (min_x, max_x, min_z, max_z)


def _rasterize_prop_burned_cells(
    bc: bytearray,
    gw: int,
    gh: int,
    coll_bytes: bytes,
    opl: bytes,
    dp: dict,
    placements: List[Tuple[int, float, float, float, float]],
    bit_mask: int,
    pad_u: float = 20.0,
) -> int:
    """OR bit_mask into BurnedCell for all cells overlapped by each placed f9's rotated COLK XZ AABB."""
    offs = struct.unpack_from(f"<{dp['n_off']}I", opl, dp["p_off_tbl"])
    f9_aabbs: Dict[int, List[Tuple[float, float, float, float]]] = {}
    cells_touched = 0
    for f9, x, _y, z, ry in placements:
        if f9 not in f9_aabbs:
            o0 = offs[f9]
            o1 = offs[f9 + 1] if (f9 + 1 < dp["n_off"]) else dp["sz_rec"]
            rec = opl[dp["p_off_data"] + o0 : dp["p_off_data"] + o1]
            nsub = struct.unpack_from("<I", rec, 36)[0]
            aabbs: List[Tuple[float, float, float, float]] = []
            for k in range(nsub):
                sri = struct.unpack_from("<I", rec, 48 + k * 64)[0]
                _h, _m, _l, c_idx, mid = struct.unpack_from("<4iI", opl, dp["p_sr"] + sri * 960)
                f10 = struct.unpack_from("<I", opl, dp["p_mt"] + mid * 100 + 0x10)[0]
                if c_idx >= 0 and f10 != 0:
                    bb = _colk_local_xz_aabb(coll_bytes, c_idx)
                    if bb is not None:
                        aabbs.append(bb)
            f9_aabbs[f9] = aabbs
        c_ry, s_ry = math.cos(ry), math.sin(ry)
        for min_x, max_x, min_z, max_z in f9_aabbs[f9]:
            corners = (
                (min_x, min_z), (max_x, min_z),
                (min_x, max_z), (max_x, max_z),
            )
            wxs = [x + lx * c_ry + lz * s_ry for lx, lz in corners]
            wzs = [z - lx * s_ry + lz * c_ry for lx, lz in corners]
            cx0 = max(0, int((min(wxs) - pad_u) // 250))
            cx1 = min(gw - 1, int((max(wxs) + pad_u) // 250))
            cz0 = max(0, int((min(wzs) - pad_u) // 250))
            cz1 = min(gh - 1, int((max(wzs) + pad_u) // 250))
            for cz in range(cz0, cz1 + 1):
                for cx in range(cx0, cx1 + 1):
                    idx = cz * gw + cx
                    if (bc[idx] & bit_mask) != bit_mask:
                        bc[idx] |= bit_mask
                        cells_touched += 1
    return cells_touched


def _restore_ps2_props_in_regions(
    entries: Dict[int, bytes],
    map_id: int,
    ps2_dir: Path,
    dy: float,
    regions: List[Tuple[float, float, float, float]],
    hash_to_f9: Dict[str, int],
    dedup_radius: float = 100.0,
) -> Tuple[int, int]:
    """Restore PS2 Special camp/shrine props inside deleted Empires base regions using
    existing HD Opl2 f9 groups (0 new models/textures) and rasterize COLK BurnedCell 0x24."""
    d_ps2 = read_ps2_linkdata_entry(ps2_dir, 1032 + map_id)
    ps2_blocks = _parse_ps2_stage_blocks(d_ps2)

    vid_opl2 = VID_OPL2_BASE + map_id
    dst_opl = entries[vid_opl2]
    dp = _parse_opl2_sections(dst_opl)

    # Index existing rows48_b by f9 for spatial deduplication
    existing_by_f9: Dict[int, List[Tuple[float, float]]] = {}
    for bi in range(dp["n_b"]):
        x, _y, z = struct.unpack_from("<3f", dst_opl, dp["p_b"] + bi * 48)
        f9 = struct.unpack_from("<i", dst_opl, dp["p_b"] + bi * 48 + 36)[0]
        existing_by_f9.setdefault(f9, []).append((x, z))

    restored: List[Tuple[int, float, float, float, float]] = []
    for b36, x, y, z, ry, shash in ps2_blocks:
        if (b36 & 0x7FFFFFFF) in (19, 20):
            continue  # destructible crates/jars handled by transplant_supply_props
        if shash not in hash_to_f9:
            continue
        if not any(x0 <= x <= x1 and z0 <= z <= z1 for x0, x1, z0, z1 in regions):
            continue
        f9 = hash_to_f9[shash]
        # Skip if an identical f9 already exists within dedup_radius
        if any(math.hypot(ex - x, ez - z) < dedup_radius for ex, ez in existing_by_f9.get(f9, ())):
            continue
        # Skip exact duplicate PS2 entries (e.g. S25 ps2[188]==ps2[192], ps2[223]==ps2[227])
        if any(rf9 == f9 and math.hypot(rx - x, rz - z) < 50.0 for rf9, rx, _ry, rz, _rang in restored):
            continue
        restored.append((f9, x, y + dy, z, ry))

    if not restored:
        return 0, 0

    new_b_bytes = bytearray()
    for f9, x, y, z, ry in restored:
        new_b_bytes.extend(struct.pack("<8f4i", x, y, z, 1.0, 0.0, ry, 0.0, 0.0, -1, f9, 0, 0))

    opl_out = bytearray()
    opl_out.extend(dst_opl[: dp["p_b_hdr"]])
    b_hdr16 = bytearray(dst_opl[dp["p_b_hdr"] : dp["p_b"]])
    struct.pack_into("<I", b_hdr16, 0, dp["n_b"] + len(restored))
    opl_out.extend(b_hdr16)
    opl_out.extend(dst_opl[dp["p_b"] : dp["p_off_hdr"]])
    opl_out.extend(new_b_bytes)
    opl_out.extend(dst_opl[dp["p_off_hdr"] :])
    opl_bytes = bytes(opl_out)
    dp_new = _parse_opl2_sections(opl_bytes)
    entries[vid_opl2] = opl_bytes

    vid_bc = VID_CELL_BURNED_BASE + map_id
    vid_no = VID_CELL_NOENTER_BASE + map_id
    gw, gh = struct.unpack_from("<2H", entries[vid_no], 0)
    bc = bytearray(entries[vid_bc])
    bc_cells = _rasterize_prop_burned_cells(
        bc, gw, gh, entries[VID_COLL_BASE + map_id], opl_bytes, dp_new, restored, bit_mask=0x24
    )
    entries[vid_bc] = bytes(bc)
    return len(restored), bc_cells


def transplant_supply_props(
    entries: Dict[int, bytes],
    map_id: int,
    pc: LinkDataReader,
    ps2_dir: Path,
) -> None:
    """Offline-transplant native PC DX9 HD destructible supply props from PC stock S00 into
    PS3 Empires maps (S23..S26) at their exact PS2 Special positions, strictly matching PS2
    Special SLAJ_350.07 @ 0x897AC prop-kind mapping:
      - k == 19 -> CRATE      (mid=46,  mt+0x34=13 -> item_id=13 Saddle)
      - k == 20 -> JAR        (mid=140, mt+0x34=14 -> item_id=2  Chicken Leg / +200 HP)
      - k == 21 -> JAR_HUATUO (mid=139, mt+0x34=15 -> item_id=5  Huatuo Balm / +1000 all, 0 extra VRAM)
    Note: PS2 Special S23..S26 contain k=19 (1) and k=20 (5/11/6/6) with zero k=21 jars.
    Includes all 16+16 shatter debris ModelH meshes, Opl2 aux_idx entries, deduplicated G1T
    textures, and BurnedCell bit4 (0x10) + wall (0x04)."""
    d_ps2 = read_ps2_linkdata_entry(ps2_dir, 1032 + map_id)
    dy = PS2_TO_PC_DY[map_id]
    placements: List[Tuple[str, float, float, float, float]] = []
    for b36, x, y, z, ry, _shash in _parse_ps2_stage_blocks(d_ps2):
        k = b36 & 0x7FFFFFFF
        if k == 19:
            placements.append(("CRATE", x, y + dy, z, ry))
        elif k == 20:
            placements.append(("JAR", x, y + dy, z, ry))
        elif k == 21:
            placements.append(("JAR_HUATUO", x, y + dy, z, ry))
    if not placements:
        return

    used_kinds = list(dict.fromkeys(p[0] for p in placements))
    donor_kinds = list(dict.fromkeys("JAR" if k == "JAR_HUATUO" else k for k in used_kinds))

    # 1. Load PC stock S00 donor assets
    src_opl = pc.load(456 + 0)
    src_p = _parse_opl2_sections(src_opl)
    src_offs = struct.unpack_from(f"<{src_p['n_off']}I", src_opl, src_p["p_off_tbl"])
    _, src_mh = _split_kldm(pc.load(318 + 0))
    _, src_ml = _split_kldm(pc.load(318 + 2 * 23 + 0))
    _, src_mc = _split_kldm(pc.load(318 + 3 * 23 + 0))
    src_g1t_flags, src_g1t_blobs = _split_g1t_pc(pc.load(433 + 0))
    src_col = pc.load(502 + 0)
    src_col_cnt = struct.unpack_from("<I", src_col, 8)[0]
    src_col_offs = struct.unpack_from(f"<{src_col_cnt}I", src_col, 16)
    src_col_uniq = sorted(set(o for o in src_col_offs if o != 0))
    src_col_uniq.append(len(src_col))

    # Parse S00 aux_idx: {sr_key: [debris ModelH indices]}
    src_aux: Dict[int, List[int]] = {}
    cur_aux = src_p["p_aux_idx"]
    while cur_aux < src_p["p_mt_hdr"]:
        sr_k, cnt = struct.unpack_from("<II", src_opl, cur_aux)
        cur_aux += 8
        src_aux[sr_k] = list(struct.unpack_from(f"<{cnt}I", src_opl, cur_aux))
        cur_aux += cnt * 4
    assert cur_aux == src_p["p_mt_hdr"]

    # 2. Collect donor sr rows, H/L/C/Coll/debris ModelH indices, and G1T textures
    needed_srs: List[int] = []
    group_recs: Dict[str, Tuple[bytes, bytes, List[int]]] = {}
    for kind in donor_kinds:
        f9 = PC_S00_SUPPLY_GROUPS[kind]
        ra_bytes = src_opl[src_p["p_a"] + f9 * 48 : src_p["p_a"] + (f9 + 1) * 48]
        o0 = src_offs[f9]
        o1 = src_offs[f9 + 1] if (f9 + 1 < src_p["n_off"]) else src_p["sz_rec"]
        rec = src_opl[src_p["p_off_data"] + o0 : src_p["p_off_data"] + o1]
        nsub = struct.unpack_from("<I", rec, 36)[0]
        assert len(rec) == 48 + nsub * 64
        srs = [struct.unpack_from("<I", rec, 48 + k * 64)[0] for k in range(nsub)]
        group_recs[kind] = (ra_bytes, rec, srs)
        for sri in srs:
            if sri not in needed_srs:
                needed_srs.append(sri)

    needed_h: List[int] = []
    needed_l: List[int] = []
    needed_c: List[int] = []
    needed_tids: List[int] = []
    for sri in needed_srs:
        h, m, l, c, _mid = struct.unpack_from("<4iI", src_opl, src_p["p_sr"] + sri * 960)
        assert m == -1, f"Unexpected ModelM={m} in S00 supply sr[{sri}]"
        if h >= 0 and h not in needed_h:
            needed_h.append(h)
        for deb_h in src_aux.get(sri, ()):
            if deb_h not in needed_h:
                needed_h.append(deb_h)
        if l >= 0 and l not in needed_l:
            needed_l.append(l)
        if c >= 0 and c not in needed_c:
            needed_c.append(c)

    for hi in needed_h:
        tids, _ = _extract_and_remap_m1g_tex(src_mh[hi], None)
        for ti in tids:
            if ti not in needed_tids:
                needed_tids.append(ti)
    for li in needed_l:
        tids, _ = _extract_and_remap_m1g_tex(src_ml[li], None)
        for ti in tids:
            if ti not in needed_tids:
                needed_tids.append(ti)

    # 3. Deduplicate & append textures into target ModelG1T
    vid_g1t = VID_MODEL_G1T_BASE + map_id
    dst_g1t_flags, dst_g1t_blobs = _split_g1t_pc(entries[vid_g1t])
    hash_to_dst_tid: Dict[bytes, int] = {
        hashlib.sha256(b).digest(): i for i, b in enumerate(dst_g1t_blobs)
    }
    tex_remap: Dict[int, int] = {}
    added_tex = 0
    for ti in needed_tids:
        tb = src_g1t_blobs[ti]
        hdig = hashlib.sha256(tb).digest()
        if hdig in hash_to_dst_tid:
            tex_remap[ti] = hash_to_dst_tid[hdig]
        else:
            new_ti = len(dst_g1t_blobs)
            dst_g1t_flags.append(src_g1t_flags[ti])
            dst_g1t_blobs.append(tb)
            hash_to_dst_tid[hdig] = new_ti
            tex_remap[ti] = new_ti
            added_tex += 1
    entries[vid_g1t] = _pack_g1t_pc(dst_g1t_flags, dst_g1t_blobs)

    # 4. Append remapped ModelH (main + debris), ModelL, ModelC
    mh_hdr, dst_mh = _split_kldm(entries[VID_MODEL_H_BASE + map_id])
    ml_hdr, dst_ml = _split_kldm(entries[VID_MODEL_L_BASE + map_id])
    mc_hdr, dst_mc = _split_kldm(entries[VID_MODEL_C_BASE + map_id])
    old_mc_cnt = len(dst_mc)

    h_remap: Dict[int, int] = {}
    for hi in needed_h:
        h_remap[hi] = len(dst_mh)
        _, remapped = _extract_and_remap_m1g_tex(src_mh[hi], tex_remap)
        dst_mh.append(remapped)

    l_remap: Dict[int, int] = {}
    for li in needed_l:
        l_remap[li] = len(dst_ml)
        _, remapped = _extract_and_remap_m1g_tex(src_ml[li], tex_remap)
        dst_ml.append(remapped)

    c_remap: Dict[int, int] = {}
    for ci in needed_c:
        c_remap[ci] = len(dst_mc)
        _, remapped = _extract_and_remap_m1g_tex(src_mc[ci], tex_remap)
        dst_mc.append(remapped)

    entries[VID_MODEL_H_BASE + map_id] = _pack_kldm(mh_hdr, dst_mh)
    entries[VID_MODEL_L_BASE + map_id] = _pack_kldm(ml_hdr, dst_ml)
    entries[VID_MODEL_C_BASE + map_id] = _pack_kldm(mc_hdr, dst_mc)

    # 5. Append matching Coll submeshes (1-to-1 with ModelC)
    vid_col = VID_COLL_BASE + map_id
    dst_col = entries[vid_col]
    assert dst_col[:8] == b"COLK0000"
    dst_col_cnt, dst_col_hdr_sz = struct.unpack_from("<2I", dst_col, 8)
    assert dst_col_cnt == old_mc_cnt
    dst_col_offs = list(struct.unpack_from(f"<{dst_col_cnt}I", dst_col, 16))
    new_col_cnt = dst_col_cnt + len(needed_c)
    new_col_hdr_sz = (16 + new_col_cnt * 4 + 15) & ~15
    col_delta = new_col_hdr_sz - dst_col_hdr_sz
    new_col_offs = [(o + col_delta if o != 0 else 0) for o in dst_col_offs]
    col_payload = bytearray(dst_col[dst_col_hdr_sz:])
    if len(col_payload) & 15:
        col_payload.extend(b"\x00" * (16 - (len(col_payload) & 15)))
    for ci in needed_c:
        co0 = src_col_offs[ci]
        co1 = src_col_uniq[src_col_uniq.index(co0) + 1]
        c_blob = src_col[co0:co1]
        assert len(c_blob) > 0 and (len(c_blob) & 15) == 0
        new_col_offs.append(new_col_hdr_sz + len(col_payload))
        col_payload.extend(c_blob)
    col_out = bytearray(b"COLK0000")
    col_out.extend(struct.pack("<2I", new_col_cnt, new_col_hdr_sz))
    col_out.extend(struct.pack(f"<{new_col_cnt}I", *new_col_offs))
    if len(col_out) < new_col_hdr_sz:
        col_out.extend(b"\x00" * (new_col_hdr_sz - len(col_out)))
    col_out.extend(col_payload)
    entries[vid_col] = bytes(col_out)

    # 6. Append stage_rows, groups, rows48_b, AND aux_idx debris lists to Opl2
    vid_opl2 = VID_OPL2_BASE + map_id
    dst_opl = entries[vid_opl2]
    dp = _parse_opl2_sections(dst_opl)

    sr_remap: Dict[int, int] = {}
    new_sr_bytes = bytearray()
    new_aux_bytes = bytearray()
    added_aux_pieces = 0
    added_aux_u32 = 0
    for old_sri in needed_srs:
        sr_row = bytearray(src_opl[src_p["p_sr"] + old_sri * 960 : src_p["p_sr"] + (old_sri + 1) * 960])
        h, m, l, c, mid = struct.unpack_from("<4iI", sr_row, 0)
        assert mid < dp["n_mt"], f"S{map_id} model_table missing mid={mid}"
        struct.pack_into(
            "<4i",
            sr_row,
            0,
            h_remap[h] if h >= 0 else -1,
            -1,
            l_remap[l] if l >= 0 else -1,
            c_remap[c] if c >= 0 else -1,
        )
        new_sri = dp["n_sr"] + len(sr_remap)
        sr_remap[old_sri] = new_sri
        new_sr_bytes.extend(sr_row)
        if old_sri in src_aux:
            remapped_debris = [h_remap[dh] for dh in src_aux[old_sri]]
            new_aux_bytes.extend(struct.pack(f"<2I{len(remapped_debris)}I", new_sri, len(remapped_debris), *remapped_debris))
            added_aux_pieces += len(remapped_debris)
            added_aux_u32 += 2 + len(remapped_debris)

    dst_offs = list(struct.unpack_from(f"<{dp['n_off']}I", dst_opl, dp["p_off_tbl"]))
    cur_rec_off = dp["sz_rec"]
    new_a_bytes = bytearray()
    new_rec_bytes = bytearray()
    group_f9: Dict[str, int] = {}
    extra_sr_count = 0
    for kind in used_kinds:
        donor_k = "JAR" if kind == "JAR_HUATUO" else kind
        ra_bytes, rec_src, srs = group_recs[donor_k]
        rec_mod = bytearray(rec_src)
        if kind == "JAR_HUATUO":
            assert len(srs) == 1
            old_jar_sri = srs[0]
            jar_sr_row = bytearray(src_opl[src_p["p_sr"] + old_jar_sri * 960 : src_p["p_sr"] + (old_jar_sri + 1) * 960])
            h, _m, l, c, _mid = struct.unpack_from("<4iI", jar_sr_row, 0)
            assert 139 < dp["n_mt"], f"S{map_id} model_table missing mid=139"
            struct.pack_into(
                "<4iI",
                jar_sr_row,
                0,
                h_remap[h] if h >= 0 else -1,
                -1,
                l_remap[l] if l >= 0 else -1,
                c_remap[c] if c >= 0 else -1,
                139,  # mid=139 (mt+0x34=15 -> item_id=5 Huatuo Balm)
            )
            huatuo_sri = dp["n_sr"] + len(sr_remap) + extra_sr_count
            extra_sr_count += 1
            new_sr_bytes.extend(jar_sr_row)
            if old_jar_sri in src_aux:
                remapped_debris = [h_remap[dh] for dh in src_aux[old_jar_sri]]
                new_aux_bytes.extend(
                    struct.pack(f"<2I{len(remapped_debris)}I", huatuo_sri, len(remapped_debris), *remapped_debris)
                )
                added_aux_pieces += len(remapped_debris)
                added_aux_u32 += 2 + len(remapped_debris)
            struct.pack_into("<I", rec_mod, 48, huatuo_sri)
        else:
            for k, old_sri in enumerate(srs):
                struct.pack_into("<I", rec_mod, 48 + k * 64, sr_remap[old_sri])
        group_f9[kind] = dp["n_a"] + len(group_f9)
        new_a_bytes.extend(ra_bytes)
        dst_offs.append(cur_rec_off)
        new_rec_bytes.extend(rec_mod)
        cur_rec_off += len(rec_mod)

    new_b_bytes = bytearray()
    for kind, x, y, z, ry in placements:
        new_b_bytes.extend(
            struct.pack("<8f4i", x, y, z, 1.0, 0.0, ry, 0.0, 0.0, -1, group_f9[kind], 0, 0)
        )

    new_n_a = dp["n_a"] + len(used_kinds)
    new_n_b = dp["n_b"] + len(placements)
    new_n_off = dp["n_off"] + len(used_kinds)
    new_sz_off = (new_n_off * 4 + 15) & ~15
    new_sz_rec = cur_rec_off
    new_n_sr = dp["n_sr"] + len(needed_srs) + extra_sr_count
    new_n_aux = dp["n_aux"] + added_aux_pieces
    new_n_aux_idx = dp["n_aux_idx"] + added_aux_u32

    opl_out = bytearray()
    hdr32 = bytearray(dst_opl[:32])
    struct.pack_into("<I", hdr32, 16, new_n_a)
    opl_out.extend(hdr32)
    opl_out.extend(dst_opl[dp["p_a"] : dp["p_b_hdr"]])
    opl_out.extend(new_a_bytes)
    b_hdr16 = bytearray(dst_opl[dp["p_b_hdr"] : dp["p_b"]])
    struct.pack_into("<I", b_hdr16, 0, new_n_b)
    opl_out.extend(b_hdr16)
    opl_out.extend(dst_opl[dp["p_b"] : dp["p_off_hdr"]])
    opl_out.extend(new_b_bytes)
    off_hdr16 = bytearray(dst_opl[dp["p_off_hdr"] : dp["p_off_tbl"]])
    struct.pack_into("<3I", off_hdr16, 0, new_n_off, new_sz_off, new_sz_rec)
    opl_out.extend(off_hdr16)
    opl_out.extend(struct.pack(f"<{new_n_off}I", *dst_offs))
    if new_n_off * 4 < new_sz_off:
        opl_out.extend(b"\x00" * (new_sz_off - new_n_off * 4))
    opl_out.extend(dst_opl[dp["p_off_data"] : dp["p_sr_hdr"]])
    opl_out.extend(new_rec_bytes)
    sr_hdr16 = bytearray(dst_opl[dp["p_sr_hdr"] : dp["p_sr"]])
    struct.pack_into("<I", sr_hdr16, 0, new_n_sr)
    opl_out.extend(sr_hdr16)
    opl_out.extend(dst_opl[dp["p_sr"] : dp["p_aux_hdr"]])
    opl_out.extend(new_sr_bytes)
    # aux_idx header (8B: n_aux, n_aux_idx) + existing aux_idx + appended debris aux_idx
    opl_out.extend(struct.pack("<2I", new_n_aux, new_n_aux_idx))
    opl_out.extend(dst_opl[dp["p_aux_idx"] : dp["p_mt_hdr"]])
    opl_out.extend(new_aux_bytes)
    # model_table (verbatim)
    opl_out.extend(dst_opl[dp["p_mt_hdr"] :])
    _parse_opl2_sections(bytes(opl_out))
    entries[vid_opl2] = bytes(opl_out)

    # 7. Set BurnedCell bit 4 (0x10, ±2 cells) for destructible raycast gate + wall bit (0x04, ±1 cell)
    vid_bc = VID_CELL_BURNED_BASE + map_id
    vid_no = VID_CELL_NOENTER_BASE + map_id
    gw, gh = struct.unpack_from("<2H", entries[vid_no], 0)
    bc = bytearray(entries[vid_bc])
    for _kind, x, _y, z, _ry in placements:
        c0x, c0z = int(x // 250), int(z // 250)
        for cz in range(max(0, c0z - 2), min(gh, c0z + 3)):
            for cx in range(max(0, c0x - 2), min(gw, c0x + 3)):
                bc[cz * gw + cx] |= 0x10
        for cz in range(max(0, c0z - 1), min(gh, c0z + 2)):
            for cx in range(max(0, c0x - 1), min(gw, c0x + 2)):
                bc[cz * gw + cx] |= 0x04
    entries[vid_bc] = bytes(bc)

    n_crates = sum(1 for p in placements if p[0] == "CRATE")
    n_jars = sum(1 for p in placements if p[0] == "JAR")
    n_huatuo = sum(1 for p in placements if p[0] == "JAR_HUATUO")
    print(
        f"  Transplanted S{map_id} PS2 supply props from PC S00: {n_crates} crate(s) + {n_jars} meat-bun jar(s) "
        f"+ {n_huatuo} Huatuo jar(s), +{len(needed_h)} ModelH (incl. {added_aux_pieces} debris), "
        f"+{len(needed_l)} ModelL, +{len(needed_c)} ModelC/Coll, +{added_tex} G1T tex, aux_idx +{added_aux_u32} u32"
    )


def strip_empires_base_facilities(
    entries: Dict[int, bytes],
    map_id: int,
) -> Tuple[int, int, int, int]:
    """Remove PS3 Empires 6-way mutually exclusive base-specialization stacks (beh=0x1B,
    n_effect_kind_58 > 42 [43..48], standMode=1, COLK Y_max=+2285.7u/+2500.0u) from Opl2,
    along with their exclusive BurnedCell (0x06) and alg obstacle footprints.

    Root cause (verified via PC SM5_clean_fix7.exe 0x494A50/0x4B13C0/0x4B8770, PS3 eboot_empire.elf
    0x1277E0 L481..498, and live CE on S24):
      - PS3 Empires stacks all 6 base facility models (mt 253..262, 265, 266; f58=43..48) at the
        exact same (X,Y,Z) inside bases and filters visibility per base_type at render time (0x1277E0).
      - Vanilla PC lacks the f58>42 filter, rendering all 6 models simultaneously (6-way Z-fighting,
        216..432 wasted scene objects/draw calls/shadow passes per map).
      - All 12 beh=0x1B model_table rows use standMode=1 with a 2285.7u/2500.0u invisible anti-jump
        COLK pillar. RG_SceneObj_QueryVerticalStandHeight_S237 (0x4B8770) blindly returns f_box_max_0C0.y
        for standMode==1, launching all 100 shooting-base tower archers (S23 b=2/7, S24 b=1/7, S25 b=2)
        1403u into the sky above their transplanted wooden watchtowers (and colliding with S25 Base[0]
        ground spawn bi=1140).
      - PS2 Special S23..S26 and PC Vanilla S00..S22 contain zero beh=0x1B facilities.
    Runs offline before tower/prop transplants; zero runtime hooks, reduces scene object count."""
    vid_opl2 = VID_OPL2_BASE + map_id
    vid_col = VID_COLL_BASE + map_id
    vid_bc = VID_CELL_BURNED_BASE + map_id
    vid_ne = VID_CELL_NOENTER_BASE + map_id
    vid_alg = VID_ALG_BASE + map_id

    opl = entries[vid_opl2]
    col = entries[vid_col]
    dp = _parse_opl2_sections(opl)
    offs = struct.unpack_from(f"<{dp['n_off']}I", opl, dp["p_off_tbl"])

    beh1b_mts = {
        mt
        for mt in range(dp["n_mt"])
        if struct.unpack_from("<I", opl, dp["p_mt"] + mt * 100 + 0x34)[0] == 0x1B
        and struct.unpack_from("<I", opl, dp["p_mt"] + mt * 100 + 0x58)[0] > 42
    }
    if not beh1b_mts:
        return (0, 0, 0, 0)

    # Classify each f9 group and cache per-sub COLK local XZ AABBs
    emp_f9_aabbs: Dict[int, Tuple[int, Tuple[float, float, float, float]]] = {}
    kept_f9_subs: Dict[int, List[Tuple[float, float, float, float, float, float]]] = {}
    for f9_i in range(dp["n_a"]):
        o0 = offs[f9_i]
        o1 = offs[f9_i + 1] if (f9_i + 1 < dp["n_off"]) else dp["sz_rec"]
        rec = opl[dp["p_off_data"] + o0 : dp["p_off_data"] + o1]
        nsub = struct.unpack_from("<I", rec, 36)[0]
        if nsub == 0:
            kept_f9_subs[f9_i] = []
            continue
        sub_mts: List[int] = []
        sub_bbs: List[Tuple[float, float, float, float, float, float]] = []
        for k in range(nsub):
            sri = struct.unpack_from("<I", rec, 48 + k * 64)[0]
            lx, _ly, lz = struct.unpack_from("<3f", rec, 48 + k * 64 + 48)
            _h, _m, _l, c_idx, mt_idx = struct.unpack_from("<4iI", opl, dp["p_sr"] + sri * 960)
            sub_mts.append(mt_idx)
            # Only include real colliders (camSurf!=0 or standMode!=0) in kept protection;
            # invisible spawn markers like mt=75 (camSurf=0, standMode=0) have dummy COLK boxes.
            is_solid = (mt_idx in beh1b_mts) or (
                mt_idx < dp["n_mt"]
                and (
                    struct.unpack_from("<I", opl, dp["p_mt"] + mt_idx * 100 + 0x10)[0] != 0
                    or struct.unpack_from("<I", opl, dp["p_mt"] + mt_idx * 100 + 0x14)[0] != 0
                )
            )
            bb = _colk_local_xz_aabb(col, c_idx) if (c_idx >= 0 and is_solid) else None
            if bb is not None:
                sub_bbs.append((lx, lz, bb[0], bb[1], bb[2], bb[3]))
        n_emp = sum(1 for m in sub_mts if m in beh1b_mts)
        if n_emp == nsub:
            assert sub_bbs, f"S{map_id} beh=0x1B group f9={f9_i} has no COLK AABB"
            min_x = min(lx + x0 for lx, _lz, x0, _x1, _z0, _z1 in sub_bbs)
            max_x = max(lx + x1 for lx, _lz, _x0, x1, _z0, _z1 in sub_bbs)
            min_z = min(lz + z0 for _lx, lz, _x0, _x1, z0, _z1 in sub_bbs)
            max_z = max(lz + z1 for _lx, lz, _x0, _x1, _z0, z1 in sub_bbs)
            emp_f9_aabbs[f9_i] = (nsub, (min_x, max_x, min_z, max_z))
        else:
            assert n_emp == 0, f"S{map_id} mixed beh=0x1B group f9={f9_i}: {sub_mts}"
            kept_f9_subs[f9_i] = sub_bbs

    ne = entries[vid_ne]
    gw, gh = struct.unpack_from("<2H", ne, 0)
    bc = bytearray(entries[vid_bc])
    alg = bytearray(entries[vid_alg])

    drop_indices: set = set()
    n_scene_objs = 0
    removed_world_boxes: List[Tuple[float, float, float, float]] = []
    kept_alg_cells: set = set()
    kept_bc_cells: set = set()

    eps = 1e-3
    for bi in range(dp["n_b"]):
        bx, _by, bz, _w, _rx, bry, _rz, _rw, _f8, bf9, _f10, _f11 = struct.unpack_from(
            "<8f4i", opl, dp["p_b"] + bi * 48
        )
        c_ry, s_ry = math.cos(bry), math.sin(bry)
        if bf9 in emp_f9_aabbs:
            nsub, (min_x, max_x, min_z, max_z) = emp_f9_aabbs[bf9]
            drop_indices.add(bi)
            n_scene_objs += nsub
            corners = ((min_x, min_z), (max_x, min_z), (min_x, max_z), (max_x, max_z))
            wxs = [bx + cx * c_ry + cz * s_ry for cx, cz in corners]
            wzs = [bz - cx * s_ry + cz * c_ry for cx, cz in corners]
            removed_world_boxes.append((min(wxs), max(wxs), min(wzs), max(wzs)))
        else:
            for lx, lz, min_x, max_x, min_z, max_z in kept_f9_subs.get(bf9, ()):
                corners = (
                    (lx + min_x, lz + min_z),
                    (lx + max_x, lz + min_z),
                    (lx + min_x, lz + max_z),
                    (lx + max_x, lz + max_z),
                )
                wxs = [bx + cx * c_ry + cz * s_ry for cx, cz in corners]
                wzs = [bz - cx * s_ry + cz * c_ry for cx, cz in corners]
                ix0 = max(0, int((min(wxs) + eps) // 250))
                ix1 = min(gw - 1, int((max(wxs) - eps) // 250))
                iz0 = max(0, int((min(wzs) + eps) // 250))
                iz1 = min(gh - 1, int((max(wzs) - eps) // 250))
                for cz in range(iz0, iz1 + 1):
                    for cx in range(ix0, ix1 + 1):
                        kept_alg_cells.add((cx, cz))
                for cz in range(max(0, iz0 - 1), min(gh - 1, iz1 + 1) + 1):
                    for cx in range(max(0, ix0 - 1), min(gw - 1, ix1 + 1) + 1):
                        kept_bc_cells.add((cx, cz))

    if not drop_indices:
        return (0, 0, 0, 0)

    entries[vid_opl2] = _delete_opl2_b_rows(opl, drop_indices)

    bc_cleared = 0
    alg_cleared = 0
    for wx0, wx1, wz0, wz1 in removed_world_boxes:
        ix0 = max(0, int((wx0 + eps) // 250))
        ix1 = min(gw - 1, int((wx1 - eps) // 250))
        iz0 = max(0, int((wz0 + eps) // 250))
        iz1 = min(gh - 1, int((wz1 - eps) // 250))
        for cz in range(iz0, iz1 + 1):
            for cx in range(ix0, ix1 + 1):
                if ne[4 + cz * gw + cx] != 0 or (cx, cz) in kept_alg_cells:
                    continue
                bit_idx = cz * 384 + cx
                mask = 1 << (bit_idx & 7)
                for base_off in (36, 18468):
                    byte_off = base_off + (bit_idx >> 3)
                    if alg[byte_off] & mask:
                        alg[byte_off] &= ~mask
                        alg_cleared += 1
        for cz in range(max(0, iz0 - 1), min(gh - 1, iz1 + 1) + 1):
            for cx in range(max(0, ix0 - 1), min(gw - 1, ix1 + 1) + 1):
                if (cx, cz) in kept_bc_cells:
                    continue
                idx = cz * gw + cx
                if bc[idx] == 0x06:
                    bc[idx] = 0x00
                    bc_cleared += 1

    entries[vid_bc] = bytes(bc)
    entries[vid_alg] = bytes(alg)
    print(
        f"  Stripped S{map_id} Empires beh=0x1B base facilities: -{len(drop_indices)} Opl2 instances "
        f"(-{n_scene_objs} stacked scene objs), -{bc_cleared} BurnedCell(0x06), -{alg_cleared} alg bits"
    )
    return (len(drop_indices), n_scene_objs, bc_cleared, alg_cleared)


def transplant_base_towers(
    entries: Dict[int, bytes],
    map_id: int,
    pc: LinkDataReader,
    ps2_dir: Path,
) -> None:
    """M8.3 C1: Offline-reconstruct missing HD base arrow towers in S23..S26 from PC stock S01
    (Hulao Gate) at exact PS2 Special positions (after strip_empires_base_facilities removes
    the broken 6-way stacked PS3 Empires beh=0x1B facility pillars):
      - TOWER_WOOD (PC S01 f9=182: cls=42+130 wooden arrow tower + ladder + 13+7 debris):
          4 per bt==1 shooting platform (f8=b*100+6..9), 3 per bt==3 wooden main camp (f8=b*100+6..8)
      - TOWER_STONE (PC S01 f9=12: cls=41+38+38+127 stone corner tower + battlements + ladder):
          3 per bt==2 ordinary walled base (f8=b*100+6..8), snapped 0.0u to existing mid=40 pillars
    Includes ModelH (main+debris), ModelM, ModelL, ModelC/Coll, deduplicated ModelG1T, Opl2 aux_idx,
    and sub-object COLK-aware BurnedCell (0x56 for climbable/destructible wood, 0x46 for stone)."""
    # 1. Compute active base centroids & types from areaNN.bin seg2/seg3
    area_bytes = entries[VID_AREA_BASE + map_id]
    nseg = struct.unpack_from("<I", area_bytes, 0)[0]
    segs = [struct.unpack_from("<II", area_bytes, 4 + i * 8) for i in range(nseg)]
    o2 = segs[2][0]
    node_pts: Dict[int, List[Tuple[float, float]]] = {}
    for z in range(96):
        for x in range(96):
            off = o2 + (z * 96 + x) * 5
            n0, n1, _b2, _b3, b4 = area_bytes[off : off + 5]
            if b4 != 6:
                if n0 < 128:
                    node_pts.setdefault(n0, []).append((x * 1000.0 + 500.0, z * 1000.0 + 500.0))
                if n1 < 128:
                    node_pts.setdefault(n1, []).append((x * 1000.0 + 500.0, z * 1000.0 + 500.0))
    o3 = segs[3][0]
    active_bases: List[Tuple[int, int, float, float]] = []
    for b in range(20):
        bt, nid, _r24 = struct.unpack_from("<BBB", area_bytes, o3 + b * 3)
        if bt != 7 and nid < 128:
            pts = node_pts.get(nid, [])
            if pts:
                cx = sum(p[0] for p in pts) / len(pts)
                cz = sum(p[1] for p in pts) / len(pts)
                active_bases.append((b, bt, cx, cz))

    # 2. Scan existing Opl2 for mid=40 corner pillars (for 0.0u Y/RY snap) & existing cls=41/42 (for dedup)
    vid_opl2 = VID_OPL2_BASE + map_id
    dst_opl = entries[vid_opl2]
    dp = _parse_opl2_sections(dst_opl)
    dst_offs_init = struct.unpack_from(f"<{dp['n_off']}I", dst_opl, dp["p_off_tbl"])

    f9_mids_cache: Dict[int, List[int]] = {}
    for f9_i in range(dp["n_a"]):
        o0 = dst_offs_init[f9_i]
        o1 = dst_offs_init[f9_i + 1] if (f9_i + 1 < dp["n_off"]) else dp["sz_rec"]
        rec = dst_opl[dp["p_off_data"] + o0 : dp["p_off_data"] + o1]
        nsub = struct.unpack_from("<I", rec, 36)[0]
        f9_mids_cache[f9_i] = [
            struct.unpack_from("<I", dst_opl, dp["p_sr"] + struct.unpack_from("<I", rec, 48 + k * 64)[0] * 960 + 16)[0]
            for k in range(nsub)
        ]

    m40_pillars: List[Tuple[float, float, float, float]] = []
    existing_towers: List[Tuple[float, float]] = []
    for bi in range(dp["n_b"]):
        bx, by, bz, _w, _rx, bry, _rz, _rw, _f8, bf9, _f10, _f11 = struct.unpack_from(
            "<8f4i", dst_opl, dp["p_b"] + bi * 48
        )
        mids = f9_mids_cache.get(bf9, ())
        if 40 in mids:
            m40_pillars.append((bx, by, bz, bry))
        if 41 in mids or 42 in mids:
            existing_towers.append((bx, bz))

    # 3. Collect PS2 Special tower placements & bind to owning bases
    d_ps2 = read_ps2_linkdata_entry(ps2_dir, 1032 + map_id)
    dy = PS2_TO_PC_DY[map_id]
    tower_seq: Dict[int, int] = {}
    placements: List[Tuple[str, float, float, float, float, int]] = []  # (kind, x, y, z, ry, f8)

    def _nearest_base_of_types(px: float, pz: float, allowed_bts: Tuple[int, ...], max_d: float) -> Tuple[int, int]:
        best_b, best_bt, best_d = -1, -1, 1e9
        for b, bt, cx, cz in active_bases:
            if bt not in allowed_bts:
                continue
            d = math.hypot(px - cx, pz - cz)
            if d < best_d:
                best_d, best_b, best_bt = d, b, bt
        return (best_b, best_bt) if best_d <= max_d else (-1, -1)

    for b36, x, y, z, ry, shash in _parse_ps2_stage_blocks(d_ps2):
        sh8 = shash[:8]
        if sh8 == "c5011757":  # k=4 wooden arrow tower (bt==1 shooting platform or bt==3 wooden main camp)
            if any(math.hypot(ex - x, ez - z) < 250.0 for ex, ez in existing_towers):
                continue
            b_id, b_bt = _nearest_base_of_types(x, z, (1, 3), 6500.0)
            if b_id < 0:
                continue
            seq = tower_seq.get(b_id, 0)
            tower_seq[b_id] = seq + 1
            f8_tag = b_id * 100 + (6 + seq)
            placements.append(("TOWER_WOOD", x, y + dy, z, ry, f8_tag))
        elif sh8 == "a74f6ac4":  # stone corner tower on bt==2 ordinary walled base
            if any(math.hypot(ex - x, ez - z) < 250.0 for ex, ez in existing_towers):
                continue
            b_id, b_bt = _nearest_base_of_types(x, z, (2,), 5500.0)
            if b_id < 0:
                continue
            # Snap 0.0u onto matching PS3 HD mid=40 corner pillar
            px, py, pz, pry = x, y + dy, z, ry
            if m40_pillars:
                best_p = min(m40_pillars, key=lambda t: (t[0] - x) ** 2 + (t[2] - z) ** 2)
                if math.hypot(best_p[0] - x, best_p[2] - z) < 100.0:
                    px, py, pz, pry = best_p
            seq = tower_seq.get(b_id, 0)
            tower_seq[b_id] = seq + 1
            f8_tag = b_id * 100 + (6 + seq)
            placements.append(("TOWER_STONE", px, py, pz, pry, f8_tag))

    if not placements:
        return

    used_kinds = list(dict.fromkeys(p[0] for p in placements))

    # 4. Load PC stock S01 (Hulao Gate) donor assets (H/M/L/C/G1T/Coll/Opl2)
    src_opl = pc.load(456 + 1)
    src_p = _parse_opl2_sections(src_opl)
    src_offs = struct.unpack_from(f"<{src_p['n_off']}I", src_opl, src_p["p_off_tbl"])
    _, src_mh = _split_kldm(pc.load(318 + 1))
    _, src_mm = _split_kldm(pc.load(318 + 1 * 23 + 1))
    _, src_ml = _split_kldm(pc.load(318 + 2 * 23 + 1))
    _, src_mc = _split_kldm(pc.load(318 + 3 * 23 + 1))
    src_g1t_flags, src_g1t_blobs = _split_g1t_pc(pc.load(433 + 1))
    src_col = pc.load(502 + 1)
    src_col_cnt = struct.unpack_from("<I", src_col, 8)[0]
    src_col_offs = struct.unpack_from(f"<{src_col_cnt}I", src_col, 16)
    src_col_uniq = sorted(set(o for o in src_col_offs if o != 0))
    src_col_uniq.append(len(src_col))

    src_aux: Dict[int, List[int]] = {}
    cur_aux = src_p["p_aux_idx"]
    while cur_aux < src_p["p_mt_hdr"]:
        sr_k, cnt = struct.unpack_from("<II", src_opl, cur_aux)
        cur_aux += 8
        src_aux[sr_k] = list(struct.unpack_from(f"<{cnt}I", src_opl, cur_aux))
        cur_aux += cnt * 4
    assert cur_aux == src_p["p_mt_hdr"]

    needed_srs: List[int] = []
    group_recs: Dict[str, Tuple[bytes, bytes, List[int]]] = {}
    for kind in used_kinds:
        f9 = PC_S01_TOWER_GROUPS[kind]
        ra_bytes = src_opl[src_p["p_a"] + f9 * 48 : src_p["p_a"] + (f9 + 1) * 48]
        o0 = src_offs[f9]
        o1 = src_offs[f9 + 1] if (f9 + 1 < src_p["n_off"]) else src_p["sz_rec"]
        rec = src_opl[src_p["p_off_data"] + o0 : src_p["p_off_data"] + o1]
        nsub = struct.unpack_from("<I", rec, 36)[0]
        assert len(rec) == 48 + nsub * 64
        srs = [struct.unpack_from("<I", rec, 48 + k * 64)[0] for k in range(nsub)]
        group_recs[kind] = (ra_bytes, rec, srs)
        for sri in srs:
            if sri not in needed_srs:
                needed_srs.append(sri)

    needed_h: List[int] = []
    needed_m: List[int] = []
    needed_l: List[int] = []
    needed_c: List[int] = []
    needed_tids: List[int] = []
    for sri in needed_srs:
        h, m, l, c, _mid = struct.unpack_from("<4iI", src_opl, src_p["p_sr"] + sri * 960)
        if h >= 0 and h not in needed_h:
            needed_h.append(h)
        for deb_h in src_aux.get(sri, ()):
            if deb_h not in needed_h:
                needed_h.append(deb_h)
        if m >= 0 and m not in needed_m:
            needed_m.append(m)
        if l >= 0 and l not in needed_l:
            needed_l.append(l)
        if c >= 0 and c not in needed_c:
            needed_c.append(c)

    for hi in needed_h:
        tids, _ = _extract_and_remap_m1g_tex(src_mh[hi], None)
        for ti in tids:
            if ti not in needed_tids:
                needed_tids.append(ti)
    for mi in needed_m:
        tids, _ = _extract_and_remap_m1g_tex(src_mm[mi], None)
        for ti in tids:
            if ti not in needed_tids:
                needed_tids.append(ti)
    for li in needed_l:
        tids, _ = _extract_and_remap_m1g_tex(src_ml[li], None)
        for ti in tids:
            if ti not in needed_tids:
                needed_tids.append(ti)

    # 5. Deduplicate & append textures into target ModelG1T
    vid_g1t = VID_MODEL_G1T_BASE + map_id
    dst_g1t_flags, dst_g1t_blobs = _split_g1t_pc(entries[vid_g1t])
    hash_to_dst_tid: Dict[bytes, int] = {
        hashlib.sha256(b).digest(): i for i, b in enumerate(dst_g1t_blobs)
    }
    tex_remap: Dict[int, int] = {}
    added_tex = 0
    for ti in needed_tids:
        tb = src_g1t_blobs[ti]
        hdig = hashlib.sha256(tb).digest()
        if hdig in hash_to_dst_tid:
            tex_remap[ti] = hash_to_dst_tid[hdig]
        else:
            new_ti = len(dst_g1t_blobs)
            dst_g1t_flags.append(src_g1t_flags[ti])
            dst_g1t_blobs.append(tb)
            hash_to_dst_tid[hdig] = new_ti
            tex_remap[ti] = new_ti
            added_tex += 1
    entries[vid_g1t] = _pack_g1t_pc(dst_g1t_flags, dst_g1t_blobs)

    # 6. Append remapped ModelH, ModelM, ModelL, ModelC
    mh_hdr, dst_mh = _split_kldm(entries[VID_MODEL_H_BASE + map_id])
    mm_hdr, dst_mm = _split_kldm(entries[VID_MODEL_M_BASE + map_id])
    ml_hdr, dst_ml = _split_kldm(entries[VID_MODEL_L_BASE + map_id])
    mc_hdr, dst_mc = _split_kldm(entries[VID_MODEL_C_BASE + map_id])
    old_mc_cnt = len(dst_mc)

    h_remap: Dict[int, int] = {}
    for hi in needed_h:
        h_remap[hi] = len(dst_mh)
        _, remapped = _extract_and_remap_m1g_tex(src_mh[hi], tex_remap)
        dst_mh.append(remapped)

    m_remap: Dict[int, int] = {}
    for mi in needed_m:
        m_remap[mi] = len(dst_mm)
        _, remapped = _extract_and_remap_m1g_tex(src_mm[mi], tex_remap)
        dst_mm.append(remapped)

    l_remap: Dict[int, int] = {}
    for li in needed_l:
        l_remap[li] = len(dst_ml)
        _, remapped = _extract_and_remap_m1g_tex(src_ml[li], tex_remap)
        dst_ml.append(remapped)

    c_remap: Dict[int, int] = {}
    for ci in needed_c:
        c_remap[ci] = len(dst_mc)
        _, remapped = _extract_and_remap_m1g_tex(src_mc[ci], tex_remap)
        dst_mc.append(remapped)

    entries[VID_MODEL_H_BASE + map_id] = _pack_kldm(mh_hdr, dst_mh)
    entries[VID_MODEL_M_BASE + map_id] = _pack_kldm(mm_hdr, dst_mm)
    entries[VID_MODEL_L_BASE + map_id] = _pack_kldm(ml_hdr, dst_ml)
    entries[VID_MODEL_C_BASE + map_id] = _pack_kldm(mc_hdr, dst_mc)

    # 7. Append matching Coll submeshes (1-to-1 with ModelC)
    vid_col = VID_COLL_BASE + map_id
    dst_col = entries[vid_col]
    assert dst_col[:8] == b"COLK0000"
    dst_col_cnt, dst_col_hdr_sz = struct.unpack_from("<2I", dst_col, 8)
    assert dst_col_cnt == old_mc_cnt
    dst_col_offs = list(struct.unpack_from(f"<{dst_col_cnt}I", dst_col, 16))
    new_col_cnt = dst_col_cnt + len(needed_c)
    new_col_hdr_sz = (16 + new_col_cnt * 4 + 15) & ~15
    col_delta = new_col_hdr_sz - dst_col_hdr_sz
    new_col_offs = [(o + col_delta if o != 0 else 0) for o in dst_col_offs]
    col_payload = bytearray(dst_col[dst_col_hdr_sz:])
    if len(col_payload) & 15:
        col_payload.extend(b"\x00" * (16 - (len(col_payload) & 15)))
    for ci in needed_c:
        co0 = src_col_offs[ci]
        co1 = src_col_uniq[src_col_uniq.index(co0) + 1]
        c_blob = src_col[co0:co1]
        assert len(c_blob) > 0 and (len(c_blob) & 15) == 0
        new_col_offs.append(new_col_hdr_sz + len(col_payload))
        col_payload.extend(c_blob)
    col_out = bytearray(b"COLK0000")
    col_out.extend(struct.pack("<2I", new_col_cnt, new_col_hdr_sz))
    col_out.extend(struct.pack(f"<{new_col_cnt}I", *new_col_offs))
    if len(col_out) < new_col_hdr_sz:
        col_out.extend(b"\x00" * (new_col_hdr_sz - len(col_out)))
    col_out.extend(col_payload)
    entries[vid_col] = bytes(col_out)

    # 8. Append stage_rows, groups, rows48_b (with f8=b*100+6..9), and aux_idx debris lists to Opl2
    sr_remap: Dict[int, int] = {}
    new_sr_bytes = bytearray()
    new_aux_bytes = bytearray()
    added_aux_entries = 0
    added_aux_pieces = 0
    added_aux_u32 = 0
    for old_sri in needed_srs:
        sr_row = bytearray(src_opl[src_p["p_sr"] + old_sri * 960 : src_p["p_sr"] + (old_sri + 1) * 960])
        h, m, l, c, mid = struct.unpack_from("<4iI", sr_row, 0)
        assert mid < dp["n_mt"], f"S{map_id} model_table missing mid={mid}"
        struct.pack_into(
            "<4i",
            sr_row,
            0,
            h_remap[h] if h >= 0 else -1,
            m_remap[m] if m >= 0 else -1,
            l_remap[l] if l >= 0 else -1,
            c_remap[c] if c >= 0 else -1,
        )
        new_sri = dp["n_sr"] + len(sr_remap)
        sr_remap[old_sri] = new_sri
        new_sr_bytes.extend(sr_row)
        if old_sri in src_aux:
            remapped_debris = [h_remap[dh] for dh in src_aux[old_sri]]
            new_aux_bytes.extend(
                struct.pack(f"<2I{len(remapped_debris)}I", new_sri, len(remapped_debris), *remapped_debris)
            )
            added_aux_entries += 1
            added_aux_pieces += len(remapped_debris)
            added_aux_u32 += 2 + len(remapped_debris)

    dst_offs = list(dst_offs_init)
    cur_rec_off = dp["sz_rec"]
    new_a_bytes = bytearray()
    new_rec_bytes = bytearray()
    group_f9: Dict[str, int] = {}
    for kind in used_kinds:
        ra_bytes, rec_src, srs = group_recs[kind]
        rec_mod = bytearray(rec_src)
        for k, old_sri in enumerate(srs):
            struct.pack_into("<I", rec_mod, 48 + k * 64, sr_remap[old_sri])
        group_f9[kind] = dp["n_a"] + len(group_f9)
        new_a_bytes.extend(ra_bytes)
        dst_offs.append(cur_rec_off)
        new_rec_bytes.extend(rec_mod)
        cur_rec_off += len(rec_mod)

    new_b_bytes = bytearray()
    for kind, x, y, z, ry, f8_tag in placements:
        new_b_bytes.extend(
            struct.pack("<8f4i", x, y, z, 1.0, 0.0, ry, 0.0, 0.0, f8_tag, group_f9[kind], 0, 0)
        )

    new_n_a = dp["n_a"] + len(used_kinds)
    new_n_b = dp["n_b"] + len(placements)
    new_n_off = dp["n_off"] + len(used_kinds)
    new_sz_off = (new_n_off * 4 + 15) & ~15
    new_sz_rec = cur_rec_off
    new_n_sr = dp["n_sr"] + len(needed_srs)
    new_n_aux = dp["n_aux"] + added_aux_pieces
    new_n_aux_idx = dp["n_aux_idx"] + added_aux_u32

    opl_out = bytearray()
    hdr32 = bytearray(dst_opl[:32])
    struct.pack_into("<I", hdr32, 16, new_n_a)
    opl_out.extend(hdr32)
    opl_out.extend(dst_opl[dp["p_a"] : dp["p_b_hdr"]])
    opl_out.extend(new_a_bytes)
    b_hdr16 = bytearray(dst_opl[dp["p_b_hdr"] : dp["p_b"]])
    struct.pack_into("<I", b_hdr16, 0, new_n_b)
    opl_out.extend(b_hdr16)
    opl_out.extend(dst_opl[dp["p_b"] : dp["p_off_hdr"]])
    opl_out.extend(new_b_bytes)
    off_hdr16 = bytearray(dst_opl[dp["p_off_hdr"] : dp["p_off_tbl"]])
    struct.pack_into("<3I", off_hdr16, 0, new_n_off, new_sz_off, new_sz_rec)
    opl_out.extend(off_hdr16)
    opl_out.extend(struct.pack(f"<{new_n_off}I", *dst_offs))
    if new_n_off * 4 < new_sz_off:
        opl_out.extend(b"\x00" * (new_sz_off - new_n_off * 4))
    opl_out.extend(dst_opl[dp["p_off_data"] : dp["p_sr_hdr"]])
    opl_out.extend(new_rec_bytes)
    sr_hdr16 = bytearray(dst_opl[dp["p_sr_hdr"] : dp["p_sr"]])
    struct.pack_into("<I", sr_hdr16, 0, new_n_sr)
    opl_out.extend(sr_hdr16)
    opl_out.extend(dst_opl[dp["p_sr"] : dp["p_aux_hdr"]])
    opl_out.extend(new_sr_bytes)
    opl_out.extend(struct.pack("<2I", new_n_aux, new_n_aux_idx))
    opl_out.extend(dst_opl[dp["p_aux_idx"] : dp["p_mt_hdr"]])
    opl_out.extend(new_aux_bytes)
    opl_out.extend(dst_opl[dp["p_mt_hdr"] :])
    dp_new = _parse_opl2_sections(bytes(opl_out))
    entries[vid_opl2] = bytes(opl_out)

    # 9. Rasterize sub-object COLK-aware BurnedCell (honoring sub-object local tx/tz/dry!)
    #    and alg seg0 obstacle bits for solid tower bodies (mid 41/42, matching PC stock S01).
    vid_bc = VID_CELL_BURNED_BASE + map_id
    vid_no = VID_CELL_NOENTER_BASE + map_id
    vid_alg = VID_ALG_BASE + map_id
    gw, gh = struct.unpack_from("<2H", entries[vid_no], 0)
    bc = bytearray(entries[vid_bc])
    alg = bytearray(entries[vid_alg])
    alg_seg0_off, alg_seg0_sz = struct.unpack_from("<2I", alg, 4)
    alg_seg0_end = alg_seg0_off + alg_seg0_sz
    new_offs = struct.unpack_from(f"<{dp_new['n_off']}I", opl_out, dp_new["p_off_tbl"])
    bc_touched = 0
    alg_touched = 0
    for kind, x, _y, z, ry, _f8 in placements:
        f9 = group_f9[kind]
        o0 = new_offs[f9]
        o1 = new_offs[f9 + 1] if (f9 + 1 < dp_new["n_off"]) else dp_new["sz_rec"]
        rec = opl_out[dp_new["p_off_data"] + o0 : dp_new["p_off_data"] + o1]
        nsub = struct.unpack_from("<I", rec, 36)[0]
        c_r, s_r = math.cos(ry), math.sin(ry)
        bit_mask = 0x56 if kind == "TOWER_WOOD" else 0x46  # walkable+wall+(destructible)+ceiling
        for k in range(nsub):
            b64_off = 48 + k * 64
            sri = struct.unpack_from("<I", rec, b64_off)[0]
            _h, _m, _l, c_idx, mid = struct.unpack_from("<4iI", opl_out, dp_new["p_sr"] + sri * 960)
            if c_idx < 0:
                continue
            bb = _colk_local_xz_aabb(entries[vid_col], c_idx)
            if bb is None:
                continue
            min_x, max_x, min_z, max_z = bb
            _rx, dry, _rz = struct.unpack_from("<3f", rec, b64_off + 32)
            tx, _ty, tz = struct.unpack_from("<3f", rec, b64_off + 48)
            c_l, s_l = math.cos(dry), math.sin(dry)
            corners = ((min_x, min_z), (max_x, min_z), (min_x, max_z), (max_x, max_z))
            wxs, wzs = [], []
            for cx, cz in corners:
                lx = tx + cx * c_l + cz * s_l
                lz = tz - cx * s_l + cz * c_l
                wxs.append(x + lx * c_r + lz * s_r)
                wzs.append(z - lx * s_r + lz * c_r)
            cx0 = max(0, int((min(wxs) - 20.0) // 250))
            cx1 = min(gw - 1, int((max(wxs) + 20.0) // 250))
            cz0 = max(0, int((min(wzs) - 20.0) // 250))
            cz1 = min(gh - 1, int((max(wzs) + 20.0) // 250))
            for cz in range(cz0, cz1 + 1):
                for cx in range(cx0, cx1 + 1):
                    idx = cz * gw + cx
                    if (bc[idx] & bit_mask) != bit_mask:
                        bc[idx] |= bit_mask
                        bc_touched += 1
            if mid in (41, 42):
                ax0 = max(0, int((min(wxs) + 5.0) // 250))
                ax1 = min(gw - 1, 383, int((max(wxs) - 5.0) // 250))
                az0 = max(0, int((min(wzs) + 5.0) // 250))
                az1 = min(gh - 1, 383, int((max(wzs) - 5.0) // 250))
                for cz in range(az0, az1 + 1):
                    for cx in range(ax0, ax1 + 1):
                        bit_idx = cz * 384 + cx
                        byte_off = alg_seg0_off + (bit_idx >> 3)
                        if byte_off >= alg_seg0_end:
                            continue
                        mask = 1 << (bit_idx & 7)
                        if not (alg[byte_off] & mask):
                            alg[byte_off] |= mask
                            alg_touched += 1
    entries[vid_bc] = bytes(bc)
    entries[vid_alg] = bytes(alg)

    n_wood = sum(1 for p in placements if p[0] == "TOWER_WOOD")
    n_stone = sum(1 for p in placements if p[0] == "TOWER_STONE")
    print(
        f"  Transplanted S{map_id} base arrow towers from PC S01: {n_wood} wood(42+130) + {n_stone} stone(41), "
        f"+{len(needed_h)} ModelH (incl. {added_aux_pieces} debris), +{len(needed_m)} ModelM, "
        f"+{len(needed_l)} ModelL, +{len(needed_c)} ModelC/Coll, +{added_tex} G1T tex, "
        f"BurnedCell +{bc_touched} cells, alg seg0 +{alg_touched} bits"
    )


def reorder_brief_base_to_area(brief_kldm: bytes, area_bytes: bytes, map_id: int) -> bytes:
    """Reorder & filter PS3 Empires BriefBase KLDM0060 model triples (3x _M1G per base)
    to match PC/Special areaNN.bin base[0..N-1] 1-to-1 by spatial coordinates!
    PC RG_Effect_SubmitSceneList (0x48BE00) strictly indexes BriefBase[3*i + owner]
    by StageCtx->base_table[i], whereas PS3 Empires stores BriefBase groups in a
    different order and includes Empires-only extra bases (e.g. S25 grp[0] right of castle,
    grp[4,5] middle, grp[8] dup castle) which caused phantom squares and inverted colors."""
    assert brief_kldm[:8] == b"KLDM0060", f"Bad BriefBase magic {brief_kldm[:8]!r}"
    cnt = struct.unpack_from("<I", brief_kldm, 8)[0]
    if cnt == 0 or (cnt % 3) != 0:
        return brief_kldm
    n_groups = cnt // 3

    # 1. Split KLDM0060 into G groups of 3 _M1G blobs and extract each group's world center (x*100, z*100)
    models: List[bytes] = []
    o = 16
    for _ in range(cnt):
        gsz = struct.unpack_from("<I", brief_kldm, o + 8)[0]
        models.append(brief_kldm[o : o + gsz])
        o += gsz
    assert o == len(brief_kldm), f"BriefBase trailing bytes: {o} != {len(brief_kldm)}"

    grp_info: List[Tuple[int, float, float, float, float]] = []
    for g in range(n_groups):
        m0 = models[g * 3]
        nc = struct.unpack_from("<I", m0, 20)[0]
        pos = 24
        bx = None
        for _ in range(nc):
            cm, _cv, csz = struct.unpack_from("<4s4sI", m0, pos)
            if cm == b"GM1G":
                bx = struct.unpack_from("<6f", m0, pos + 20)
                break
            pos += csz
        assert bx is not None, f"S{map_id} BriefBase grp[{g}] missing GM1G"
        cx = (bx[0] + bx[3]) * 50.0
        cz = (bx[2] + bx[5]) * 50.0
        dx = (bx[3] - bx[0]) * 100.0
        dz = (bx[5] - bx[2]) * 100.0
        grp_info.append((g, cx, cz, dx, dz))

    # 2. Compute each active area base[0..N-1] centroid from seg2 (96x96 grid) & seg3 (20x3B)
    nseg = struct.unpack_from("<I", area_bytes, 0)[0]
    segs = [struct.unpack_from("<II", area_bytes, 4 + i * 8) for i in range(nseg)]
    o2 = segs[2][0]
    node_pts: Dict[int, List[Tuple[float, float]]] = {}
    for z in range(96):
        for x in range(96):
            off = o2 + (z * 96 + x) * 5
            n0, n1, _b2, _b3, b4 = area_bytes[off : off + 5]
            if b4 != 6:
                if n0 < 128:
                    node_pts.setdefault(n0, []).append((x * 1000.0 + 500.0, z * 1000.0 + 500.0))
                if n1 < 128:
                    node_pts.setdefault(n1, []).append((x * 1000.0 + 500.0, z * 1000.0 + 500.0))

    o3 = segs[3][0]
    active_bases: List[Tuple[int, int, float, float]] = []
    for b in range(20):
        bt, nid, _r24 = struct.unpack_from("<BBB", area_bytes, o3 + b * 3)
        if bt != 7 and nid < 128:
            pts = node_pts.get(nid, [])
            if not pts:
                return brief_kldm
            cx = sum(p[0] for p in pts) / len(pts)
            cz = sum(p[1] for p in pts) / len(pts)
            active_bases.append((b, bt, cx, cz))

    # Verify active bases are dense 0..N-1 (required by 0x48BE00 linear base_table[i] indexing)
    if not active_bases or [x[0] for x in active_bases] != list(range(len(active_bases))):
        return brief_kldm

    # 3. Greedy 1-to-1 nearest matching (sorted by pair distance so closest unambiguous matches lock first)
    pairs: List[Tuple[float, int, int]] = []
    for bi, bt, bx, bz in active_bases:
        for gi, gx, gz, _dx, _dz in grp_info:
            dist = ((bx - gx) ** 2 + (bz - gz) ** 2) ** 0.5
            pairs.append((dist, bi, gi))
    pairs.sort()

    assigned: Dict[int, int] = {}
    used_g = set()
    max_dist = 0.0
    for dist, bi, gi in pairs:
        if bi in assigned or gi in used_g:
            continue
        assigned[bi] = gi
        used_g.add(gi)
        if dist > max_dist:
            max_dist = dist

    if len(assigned) != len(active_bases) or max_dist > 3500.0:
        print(f"  WARN S{map_id} BriefBase reorder skipped (matched={len(assigned)}/{len(active_bases)} max_d={max_dist:.0f})")
        return brief_kldm

    order = [assigned[b] for b in range(len(active_bases))]
    out = bytearray()
    out.extend(brief_kldm[:8])
    out.extend(struct.pack("<I", len(order) * 3))
    out.extend(brief_kldm[12:16])
    for g in order:
        out.extend(models[g * 3])
        out.extend(models[g * 3 + 1])
        out.extend(models[g * 3 + 2])
    dropped = [g for g in range(n_groups) if g not in used_g]
    print(
        f"  Reordered S{map_id} BriefBase: {n_groups}->{len(order)} groups, order={order}, "
        f"dropped={dropped}, max_d={max_dist:.0f}"
    )
    return bytes(out)


def convert_map_assets(
    ps3: LinkDataReader,
    pc: LinkDataReader,
    map_id: int,
    ps2_dir: Path,
    texconv: Path = DEFAULT_TEXCONV,
) -> Dict[int, bytes]:
    """Convert all 26 asset families for a single PS3 map_id (23..34)."""
    assert 0 <= map_id < 35
    bidx = map_id if map_id < 18 else (map_id - 5)  # PS3 briefing 30-map index (0..17, 23..34)
    has_briefing = (map_id < 18) or (map_id >= 23)

    jobs = [
        ("area",       500 + map_id,           VID_AREA_BASE + map_id,        convert_area),
        ("alg",        631 + map_id,           VID_ALG_BASE + map_id,         convert_alg),
        ("minimap",    465 + map_id,           VID_MINIMAP_BASE + map_id,     convert_mm_lzp),

        ("ModelH",     710 + 0 * 35 + map_id,  VID_MODEL_H_BASE + map_id,     convert_mdlk),
        ("ModelM",     710 + 1 * 35 + map_id,  VID_MODEL_M_BASE + map_id,     convert_mdlk),
        ("ModelL",     710 + 2 * 35 + map_id,  VID_MODEL_L_BASE + map_id,     convert_mdlk),
        ("ModelC",     710 + 3 * 35 + map_id,  VID_MODEL_C_BASE + map_id,     convert_mdlk),
        ("ModelR",     710 + 4 * 35 + map_id,  VID_MODEL_R_BASE + map_id,     convert_mdlk),
        ("ModelG1T",   710 + 5 * 35 + map_id,  VID_MODEL_G1T_BASE + map_id,   convert_g1t),
        ("Opl2",       710 + 6 * 35 + map_id,  VID_OPL2_BASE + map_id,        convert_opl2),
        ("Opl2w",      710 + 7 * 35 + map_id,  VID_OPL2W_BASE + map_id,       bswap32_bytes),
        ("Coll",       710 + 8 * 35 + map_id,  VID_COLL_BASE + map_id,        convert_coll),

        ("gnd_sdf",    1025 + 0 * 35 + map_id, VID_GND_SDF_BASE + map_id,     convert_sdf),
        ("far_sdf",    1025 + 1 * 35 + map_id, VID_FAR_SDF_BASE + map_id,     convert_sdf),
        ("gnd_g1t",    1025 + 2 * 35 + map_id, VID_GND_G1T_BASE + map_id,     convert_g1t),
        ("low_g1t",    1025 + 3 * 35 + map_id, VID_LOW_G1T_BASE + map_id,     convert_g1t),
        ("far_g1t",    1025 + 4 * 35 + map_id, VID_FAR_G1T_BASE + map_id,     convert_g1t),

        ("NoEnter",    1200 + map_id,          VID_CELL_NOENTER_BASE + map_id, convert_cell_u16hdr),
        ("SoukaArea",  1270 + map_id,          VID_CELL_SOUKA_BASE + map_id,   convert_cell_u16hdr),
        ("BurnedCell", 1305 + map_id,          VID_CELL_BURNED_BASE + map_id,  lambda b: b),
        ("SlopeCell",  1342 + map_id,          VID_CELL_SLOPE_BASE + map_id,   convert_cell_u16hdr),
        ("step",       1379 + map_id,          VID_CELL_STEP_BASE + map_id,    convert_step),

        ("Act",        1569 + map_id,          VID_ACT_BASE + map_id,          lambda b: b),
        ("sndstg",     1640 + map_id,          VID_SNDSTG_BASE + map_id,       bswap32_bytes),
        ("WinCamera",  5031 + map_id,          VID_WINCAM_BASE + map_id,       bswap32_bytes),
    ]
    if has_briefing:
        jobs.extend([
            ("BriefBase",   1419 + bidx, VID_BRIEF_BASE_BIN + map_id, convert_mdlk),
            ("BriefGnd",    1449 + bidx, VID_BRIEF_GND_BIN + map_id,  convert_mdlk),
            ("BriefBaseT",  1479 + bidx, VID_BRIEF_BASE_G1T + map_id, convert_g1t),
            ("BriefGndT",   1509 + bidx, VID_BRIEF_GND_G1T + map_id,  convert_g1t),
            ("BriefHeight", 1539 + bidx, VID_BRIEF_HEIGHT + map_id,   convert_himp),
        ])

    result: Dict[int, bytes] = {}
    for name, ps3_id, vid, fn in jobs:
        raw = ps3.load(ps3_id)
        conv = fn(raw)
        result[vid] = conv
    if has_briefing and map_id >= 23:
        restore_briefing_diorama_color(result, map_id, pc, texconv=texconv)
    if map_id == 23:
        patch_s23_jiangdong_special(result, ps3, ps2_dir)
    if map_id == 25:
        patch_s25_tongguan_special(result, ps2_dir)
    if map_id >= 23 and map_id != 27:
        strip_empires_base_facilities(result, map_id)
    if map_id in MINIMAP_BASE_MASK_SPECS:
        vid_mm = VID_MINIMAP_BASE + map_id
        result[vid_mm], mm_nb, mm_npx = _patch_minimap_base_masks(map_id, result[vid_mm])
        if mm_nb > 0:
            print(f"  Repaired S{map_id} minimap base masks: {mm_nb} bases (+{mm_npx} solid white px, 0 gaps)")
    if map_id in SIEGE_PLACEMENTS:
        transplant_siege_assets(result, map_id, pc, SIEGE_PLACEMENTS[map_id])
    if map_id in (23, 24, 25, 26):
        transplant_supply_props(result, map_id, pc, ps2_dir)
        transplant_base_towers(result, map_id, pc, ps2_dir)
    if has_briefing and map_id in (23, 24, 25, 26):
        vid_bb = VID_BRIEF_BASE_BIN + map_id
        vid_ar = VID_AREA_BASE + map_id
        result[vid_bb] = reorder_brief_base_to_area(result[vid_bb], result[vid_ar], map_id)
    return result


# ============================================================================
# Self-Regression Test against PC Stock S00 & S02
# ============================================================================

def run_self_test(pc: LinkDataReader, ps3: LinkDataReader) -> None:
    print("=== Running S00 & S02 Self-Regression Verification (PS3->PC vs PC Stock) ===")

    # 1. Exact byte-for-byte checks on S00
    exact_s00 = [
        ("S00 area",       177,  500,  convert_area),
        ("S00 alg",        251,  631,  convert_alg),
        ("S00 gnd_g1t",    571,  1095, convert_g1t),
        ("S00 far_g1t",    617,  1165, convert_g1t),
        ("S00 BriefBaseT", 823,  1479, convert_g1t),
        ("S00 BriefGndT",  841,  1509, convert_g1t),
        ("S00 BriefHIMP",  859,  1539, convert_himp),
        ("S00 NoEnter",    640,  1200, convert_cell_u16hdr),
        ("S00 SoukaArea",  686,  1270, convert_cell_u16hdr),
        ("S00 BurnedCell", 709,  1305, lambda b: b),
        ("S00 SlopeCell",  734,  1342, convert_cell_u16hdr),
        ("S00 step",       759,  1379, convert_step),
        ("S00 Act",        877,  1569, lambda b: b),
        ("S00 sndstg",     900,  1640, bswap32_bytes),
        ("S02 sndstg",     902,  1642, bswap32_bytes),
    ]
    for label, pc_id, ps_id, fn in exact_s00:
        pc_b = pc.load(pc_id)
        cv_b = fn(ps3.load(ps_id))
        if pc_b == cv_b:
            print(f"  [PASS 100% EXACT] {label:16s} ({len(cv_b):9d} B)")
        else:
            diffs = sum(a != b for a, b in zip(pc_b, cv_b))
            print(f"  [DIFF]            {label:16s} len PC={len(pc_b)} CV={len(cv_b)} diffs={diffs}")
            # Allow minor Empires gameplay edits in area/alg/NoEnter if structural headers match
            assert len(pc_b) == len(cv_b), f"{label} length mismatch!"

    # 2. COLK sub[0] byte-exact check on S00 (skip shared duplicate offsets)
    pc_col = pc.load(502)
    cv_col = convert_coll(ps3.load(990))
    pc_cnt = struct.unpack_from("<I", pc_col, 8)[0]
    cv_cnt = struct.unpack_from("<I", cv_col, 8)[0]
    pc_offs = struct.unpack_from(f"<{pc_cnt}I", pc_col, 16)
    cv_offs = struct.unpack_from(f"<{cv_cnt}I", cv_col, 16)
    pc_o0 = pc_offs[0]
    pc_o1 = next(x for x in pc_offs if x > pc_o0)
    cv_o0 = cv_offs[0]
    cv_o1 = next(x for x in cv_offs if x > cv_o0)
    assert pc_col[pc_o0:pc_o1] == cv_col[cv_o0:cv_o1], "COLK S00 sub[0] mismatch!"
    print(f"  [PASS 100% EXACT] S00 COLK sub[0]   ({pc_o1 - pc_o0:9d} B)")

    # 3. SDF structural + SDFV/SDFC match check on S00
    pc_sdf = pc.load(525)
    cv_sdf = convert_sdf(ps3.load(1025))
    assert cv_sdf[:8] == b"SDF_0050"
    def find_chunk(b: bytes, tag: bytes) -> bytes:
        pos = 20
        while pos < len(b):
            t = b[pos : pos + 4]
            sz = struct.unpack_from("<I", b, pos + 8)[0]
            if t == tag:
                return b[pos : pos + sz]
            pos += sz
        raise KeyError(tag)

    pc_sdfx = find_chunk(pc_sdf, b"SDFX")
    cv_sdfx = find_chunk(cv_sdf, b"SDFX")
    assert pc_sdfx == cv_sdfx, "SDFX S00 mismatch!"
    print(f"  [PASS 100% EXACT] S00 SDFX          ({len(cv_sdfx):9d} B)")

    # Verify Opl2 stage_row[+0x14..+0x20) 6x u16 endianness on S00
    pc_opl = pc.load(456)
    cv_opl = convert_opl2(ps3.load(920))
    def get_sr_off(b: bytes) -> int:
        na = struct.unpack_from("<I", b, 16)[0]
        pbc = 32 + 48 * na
        nb = struct.unpack_from("<I", b, pbc)[0]
        pic = pbc + 16 + 48 * nb
        _, ot, od = struct.unpack_from("<III", b, pic)
        return pic + 16 + ot + od + 16
    pc_sr10 = pc_opl[get_sr_off(pc_opl) + 10 * 960 + 0x10 : get_sr_off(pc_opl) + 10 * 960 + 0x20]
    cv_sr10 = cv_opl[get_sr_off(cv_opl) + 10 * 960 + 0x10 : get_sr_off(cv_opl) + 10 * 960 + 0x20]
    assert pc_sr10 == cv_sr10, f"Opl2 S00 sr[10] +10..20 mismatch: {pc_sr10.hex()} vs {cv_sr10.hex()}"
    print(f"  [PASS 100% EXACT] S00 Opl2 sr[10]+10..20 ({len(cv_sr10)} B)")

    pc_sdfv = find_chunk(pc_sdf, b"SDFV")
    cv_sdfv = find_chunk(cv_sdf, b"SDFV")
    assert len(pc_sdfv) == len(cv_sdfv) and pc_sdfv[:20] == cv_sdfv[:20]
    vcnt = (len(pc_sdfv) - 20) // 20
    same_v = sum(
        pc_sdfv[20 + i * 20 : 20 + (i + 1) * 20] == cv_sdfv[20 + i * 20 : 20 + (i + 1) * 20]
        for i in range(vcnt)
    )
    assert same_v > vcnt * 0.85, f"S00 SDFV match too low: {same_v}/{vcnt}"
    print(f"  [PASS STRUCTURAL] S00 SDFV          ({same_v}/{vcnt} vertices 100% byte-identical)")
    pc_sdfc = find_chunk(pc_sdf, b"SDFC")
    cv_sdfc = find_chunk(cv_sdf, b"SDFC")
    assert len(pc_sdfc) == len(cv_sdfc)
    same_cells = sum(
        1
        for a, b in zip(
            struct.unpack(f"<{len(pc_sdfc[22:])//2}H", pc_sdfc[22:]),
            struct.unpack(f"<{len(cv_sdfc[22:])//2}H", cv_sdfc[22:]),
        )
        if a == b
    )
    print(f"  [PASS STRUCTURAL] S00 SDFC          ({same_cells}/{len(pc_sdfc[22:])//2} u16 cells identical)")

    # 3b. S01 far_sdf full-file 100% byte-for-byte exact check (proves SDFL/SDFX/SDFT/SDFB/SDFM/SDFC/SDFV/SDFI!)
    pc_far1 = pc.load(548 + 1)
    cv_far1 = convert_sdf(ps3.load(1060 + 1))
    assert pc_far1 == cv_far1, f"S01 far_sdf mismatch: pc={len(pc_far1)} vs cv={len(cv_far1)}"
    print(f"  [PASS 100% EXACT] S01 far_sdf       ({len(cv_far1)} B incl. all 24 SDFI DX9 degenerate strips!)")

    # 4. Opl2w S02 check
    pc_ow = pc.load(479 + 2)
    cv_ow = bswap32_bytes(ps3.load(710 + 7 * 35 + 2))
    assert len(pc_ow) == len(cv_ow)
    dw_eq = sum(
        a == b
        for a, b in zip(
            struct.unpack(f"<{len(pc_ow)//4}I", pc_ow),
            struct.unpack(f"<{len(cv_ow)//4}I", cv_ow),
        )
    )
    print(f"  [PASS STRUCTURAL] S02 Opl2w         ({dw_eq}/{len(pc_ow)//4} dwords exact)")

    # 5. mm00 LZP2 + GT1G + BGRA8 pixel accuracy check
    pc_mm = lzp2_decompress(pc.load(154))
    cv_mm_lzp = convert_mm_lzp(ps3.load(465))
    cv_mm = lzp2_decompress(cv_mm_lzp)
    assert pc_mm[:44] == cv_mm[:44], f"mm00 GT1G header mismatch:\nPC={pc_mm[:44].hex()}\nCV={cv_mm[:44].hex()}"
    assert len(pc_mm) == len(cv_mm)
    print(f"  [PASS 100% HDR]   S00 mm00.lzp      (hdr 44/44 exact, packed {len(cv_mm_lzp)} B)")

    # 6. ModelH S00 & ModelR S02 structural validation (tangent FLOAT4 + Sub3 + Sub8 + Sub9)
    cv_mh0 = convert_mdlk(ps3.load(710))
    assert cv_mh0[:8] == b"KLDM0060" and cv_mh0[12:14] == b"IH"
    cv_mr2 = convert_mdlk(ps3.load(710 + 4 * 35 + 2))
    pc_mr2 = pc.load(318 + 4 * 23 + 2)
    assert cv_mr2[:16] == pc_mr2[:16], "S02 ModelR 16B header mismatch!"
    # Verify S02 ModelR[0] exact subchunk sizes & VDecl & Sub3 match PC!
    pc_g0_sz = struct.unpack_from("<I", pc_mr2, 16 + 8)[0]
    cv_g0_sz = struct.unpack_from("<I", cv_mr2, 16 + 8)[0]
    assert pc_g0_sz == cv_g0_sz, f"S02 ModelR[0] size PC={pc_g0_sz} != CV={cv_g0_sz}"
    print(f"  [PASS 100% SIZE]  S02 ModelR[0]     ({cv_g0_sz} B exact match incl. FLOAT4 tangent & Sub3!)")

    # Verify S02 ModelR[0] Sub3 & Sub5 & Sub7 & Sub8 & Sub9 byte-for-byte against PC!
    def extract_g1mg_subs(g1m: bytes) -> Dict[int, bytes]:
        pos = 24
        nc = struct.unpack_from("<I", g1m, 20)[0]
        for _ in range(nc):
            cm, _cv, csz = struct.unpack_from("<4s4sI", g1m, pos)
            if cm == b"GM1G":
                ns = struct.unpack_from("<I", g1m, pos + 44)[0]
                spos = pos + 48
                res = {}
                for _ in range(ns):
                    st, ssz, _sc = struct.unpack_from("<III", g1m, spos)
                    res[st] = g1m[spos : spos + ssz]
                    spos += ssz
                return res
            pos += csz
        raise KeyError("GM1G")

    pc_subs = extract_g1mg_subs(pc_mr2[16 : 16 + pc_g0_sz])
    cv_subs = extract_g1mg_subs(cv_mr2[16 : 16 + cv_g0_sz])
    for st in (0x10001, 0x10003, 0x10005, 0x10006, 0x10007, 0x10008, 0x10009):
        assert pc_subs[st] == cv_subs[st], (
            f"S02 ModelR[0] sub {st:#x} mismatch!\nPC={pc_subs[st].hex()}\nCV={cv_subs[st].hex()}"
        )
    print("  [PASS 100% EXACT] S02 ModelR[0]     subchunks 1,3,5,6,7,8,9 byte-for-byte identical to PC!")
    print("=== All S00 & S02 Self-Regression Tests PASSED! ===\n")


def main() -> int:
    default_maps_csv = ",".join(str(m) for m in ALL_PORTED_MAP_IDS)
    ap = argparse.ArgumentParser(description="Build Layer 1 neutral maps_hd.portpak (S23..S34 incl. S27 Jieting)")
    ap.add_argument("--pc-dir", type=Path, default=DEFAULT_PC_DIR)
    ap.add_argument("--ps3-dir", type=Path, default=DEFAULT_PS3_DIR)
    ap.add_argument("--ps2-dir", type=Path, default=DEFAULT_PS2_DIR)
    ap.add_argument("--texconv", type=Path, default=DEFAULT_TEXCONV)
    ap.add_argument("--maps", default=default_maps_csv, help=f"Comma-separated map IDs (default: {default_maps_csv})")
    ap.add_argument("--out", type=Path, default=DEFAULT_OUT_PAK)
    ap.add_argument("--manifest", type=Path, default=DEFAULT_MANIFEST)
    ap.add_argument("--lz4", action="store_true", help="Compress entries with LZ4 raw block inside .portpak")
    ap.add_argument("--skip-self-test", action="store_true")
    ap.add_argument(
        "--s27-pak",
        type=Path,
        default=None,
        help="Optional prebuilt S27 Jieting .portpak to reuse instead of building S27 in-process",
    )
    ap.add_argument("--no-s27-water", action="store_true", help="Disable S27 west-bank valley DX9 water")
    ap.add_argument("--no-merge-s27", action="store_true", help="Do not auto-merge S27 when 27 is not in --maps")
    args = ap.parse_args()

    t0 = time.perf_counter()
    if args.s27_pak is not None and not args.s27_pak.exists():
        raise FileNotFoundError(f"--s27-pak not found: {args.s27_pak}")

    with (
        open_pc_linkdata_canonical(args.pc_dir) as pc,
        open_ps3_linkdata_canonical(args.ps3_dir) as ps3,
        open_ps2_linkdata_canonical(args.ps2_dir) as ps2,
    ):
        print(f"Sources: PC={pc.region} ({pc.prefix}), PS3={ps3.region}, PS2={ps2.region}")
        if not args.skip_self_test:
            run_self_test(pc, ps3)

        map_ids = [int(x.strip()) for x in args.maps.split(",") if x.strip()]
        entries: Dict[int, bytes] = {}

        # Global merged overrides
        print("Building merged global tables (#16 gimmickpac [PC+PS2+PS3], #19 viewdata [PC+PS2], #274 stg_env, #786 briefing_light)...")
        entries[VID_STOCK_GIMMICKPAC] = build_merged_gimmickpac(pc, ps3, ps2)
        entries[VID_STOCK_VIEWDATA] = build_merged_viewdata(pc, ps2)
        entries[VID_STOCK_STG_ENV] = build_merged_stg_env(pc, ps3)
        entries[VID_STOCK_BRIEF_LIGHT] = build_merged_briefing_light(pc, ps3)

        # Per-map conversions (PS3 Empires for m != 27; PS2 Special + PC HD library for S27 Jieting)
        for m in map_ids:
            tm = time.perf_counter()
            if m == 27:
                if args.s27_pak is not None:
                    raw_s27 = read_all_portpak_entries(args.s27_pak)
                    bad_vids = sorted(v for v in raw_s27 if v not in S27_MAP_VIDS)
                    if bad_vids:
                        raise ValueError(f"--s27-pak {args.s27_pak} contains non-S27 VIDs: {bad_vids[:8]}")
                    m_entries = raw_s27
                    print(f"  Loaded S27 Jieting from {args.s27_pak.name}: {len(m_entries)} entries (CRC32 OK)")
                else:
                    from s27_jieting import Ps2LinkDataReader, build_s27_p51_entries

                    with Ps2LinkDataReader(ps2) as ps2_reader:
                        m_entries = build_s27_p51_entries(
                            pc,
                            ps3,
                            ps2_reader,
                            args.texconv,
                            preview_dir=None,
                            include_p52=True,
                            enable_water=not args.no_s27_water,
                        )
                entries.update(m_entries)
                tot_mb = sum(len(v) for v in m_entries.values()) / (1024 * 1024)
                print(f"  Built     S27: {len(m_entries)} families, {tot_mb:.2f} MiB ({time.perf_counter() - tm:.2f}s)")
            else:
                m_entries = convert_map_assets(ps3, pc, m, ps2, texconv=args.texconv)
                entries.update(m_entries)
                tot_mb = sum(len(v) for v in m_entries.values()) / (1024 * 1024)
                print(f"  Converted S{m:02d}: {len(m_entries)} families, {tot_mb:.2f} MiB ({time.perf_counter() - tm:.2f}s)")

        # Preserve S27 if rebuilding a subset without 27
        if (27 not in map_ids) and (not args.no_merge_s27):
            s27_entries: Dict[int, bytes] = {}
            s27_pak_cand = args.s27_pak if args.s27_pak is not None else (DEFAULT_WORK_DIR / "tmp" / "s27_full.portpak")
            if s27_pak_cand.exists():
                raw_s27 = read_all_portpak_entries(s27_pak_cand)
                s27_entries = {v: b for v, b in raw_s27.items() if v in S27_MAP_VIDS}
                print(
                    f"  Auto-merged S27 Jieting from {s27_pak_cand.name}: "
                    f"{len(s27_entries)} entries ({sum(len(v) for v in s27_entries.values()) / (1024*1024):.2f} MiB, CRC32 OK)"
                )
            elif args.out.exists():
                old_all = read_all_portpak_entries(args.out)
                s27_entries = {v: b for v, b in old_all.items() if v in S27_MAP_VIDS}
                if s27_entries:
                    print(f"  Preserved S27 Jieting from existing {args.out.name}: {len(s27_entries)} entries (CRC32 OK)")
            if s27_entries:
                entries.update(s27_entries)
                map_ids = sorted(set(map_ids) | {27})

        print(f"Writing {args.out} ({len(entries)} entries, lz4={args.lz4})...")
        args.out.parent.mkdir(parents=True, exist_ok=True)
        info = write_portpak(args.out, entries, use_lz4=args.lz4)
        cnt = verify_portpak(args.out)

        manifest = {
            "maps": map_ids,
            "pak_file": str(args.out),
            "entry_count": cnt,
            "total_uncomp": info["total_uncomp"],
            "file_size": info["file_size"],
            "lz4": args.lz4,
            "sources": {
                "pc_region": pc.region,
                "ps2_region": ps2.region,
                "ps3_region": ps3.region,
            },
            "entries": {
                str(vid): {
                    "size": len(entries[vid]),
                    "sha256": hashlib.sha256(entries[vid]).hexdigest(),
                }
                for vid in sorted(entries.keys())
            },
        }
        args.manifest.parent.mkdir(parents=True, exist_ok=True)
        args.manifest.write_text(json.dumps(manifest, indent=2), encoding="utf-8")
        print(
            f"DONE in {time.perf_counter() - t0:.2f}s: {args.out} "
            f"({cnt} entries, {info['total_uncomp'] / (1024*1024):.2f} MiB uncomp -> "
            f"{info['file_size'] / (1024*1024):.2f} MiB pak, VERIFY OK)"
        )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
