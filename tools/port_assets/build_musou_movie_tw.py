#!/usr/bin/env python3
"""
build_musou_movie_tw.py - Layer 2 TW Musou, Subtitles & Gallery Thumbnails Offline Builder

Builds self-contained Traditional Chinese Musou & Movie assets under _sm5mod/packs_tw/
(100% symmetric with build_musou_movie_en.py; 0 _portmod dependency; NEVER overwrites
src/content/content_{musou,gallery}_data.h!):

  1. packs_tw/musou_tw.portpak (5 entries, exact TW LINKDATA_T IDs):
     - TW[28] ui/stsel_t.lzp     : 49 tex (0..36 verbatim + 37..48 6x SP HD portrait+mask AI-2x)
     - TW[29] ui/stsel_t.mes     : PS2 TW #1459 (23 Big5 rows, 16/17 stock match, 0 missing Big5)
     - TW[44] ui/stend_t.lzp     : 4 tex (0..2 verbatim + tex[3] 5x 192x112 SP result cards)
     - TW[46] ui/narration_t.lzp : 5 tex (0..3 verbatim + tex[4] 512x512 BGRA8 2x HD 288x80 map tags)
     - TW[47] ui/narration_t.mes : PS2 TW #1461 (276 Big5 rows, 204/204 stock match, 0 missing Big5)
  2. packs_tw/movie_tw.portpak (1 entry):
     - TW[15] common/super_t.bin : 253 slots (3..191 verbatim PC + empty 192 + PS2 #35[170..229] +
                                   PS2 #36[19..21] @ 60fps, Shift-JIS typo fixed, 0 missing Big5)
  3. work/tw_camp_tex45.bin (4096x2048 DXT1 60-cell 368x240 gallery thumbnail atlas):
     - Video source priority (Audit M-4):
         1) _sm5mod/movies_tw/movie193..252.mp4 (or --movies-dir)
         2) <pc_dir>/movie/movie193..252.mp4 (fallback)
         3) PS2 LINKMOV0/1.BIN direct PSS fallback
     - Automatically invokes single-owner build_ui_tw.py --camp-tex45 (unless --skip-ui-update).
  4. Optional --build-movies: transcodes 63 TW PS2 Special movies (193..255) into _sm5mod/movies_tw/
     (strictly refuses to write into <pc_dir>/movie/).
"""

from __future__ import annotations

import argparse
import concurrent.futures
import hashlib
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import time
from typing import Dict, List, Optional, Tuple, Union

import numpy as np
from PIL import Image, ImageDraw, ImageFilter, ImageFont

SCRIPT_DIR = Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

try:
    from .common_constants import (
        DEFAULT_AI_PYTHON,
        DEFAULT_AI_UI_MODEL,
        DEFAULT_FFMPEG,
        DEFAULT_FFPROBE,
        DEFAULT_PACKS_TW_DIR,
        DEFAULT_PC_TW_DIR,
        DEFAULT_PS2_TW_DIR,
        DEFAULT_PS3_TW_DIR,
        DEFAULT_SHARED_ART_DIR,
        DEFAULT_TEXCONV,
        DEFAULT_WORK_DIR,
        PC_TW_ENTRY_COUNT,
        PS2_TW_ENTRY_COUNT,
        REPO_ROOT,
    )
    from .build_movies_en import Ps2MovieArchives
    from .common_readers import (
        CanonicalPs3LinkData,
        PcLinkArchive,
        Ps2LinkArchive,
        Ps3LinkArchive,
        blit_rgba,
        build_gt1g_pc,
        crop_rgba,
        decode_tim2_rgba,
        extract_gt1g_textures,
        find_tim2_positions,
        load_valid_big5_info,
        lzp2_compress,
        lzp2_decompress,
        make_dds_dxt,
        make_pc_tex_hdr,
        open_ps3_linkdata_canonical,
        parse_str_table,
        reassemble_koei_container,
        rgba_to_bgra,
        save_rgba_png,
        texconv_decode_to_rgba,
        texconv_encode_dxt,
        texconv_resize_rgba,
        upscale_rgba_batch_ai_or_lanczos,
        verify_portpak,
        write_portpak,
    )
    from .font_ext_tw import resolve_tw_pil_font
    from .iso_source import VirtualSource
except ImportError:
    from common_constants import (
        DEFAULT_AI_PYTHON,
        DEFAULT_AI_UI_MODEL,
        DEFAULT_FFMPEG,
        DEFAULT_FFPROBE,
        DEFAULT_PACKS_TW_DIR,
        DEFAULT_PC_TW_DIR,
        DEFAULT_PS2_TW_DIR,
        DEFAULT_PS3_TW_DIR,
        DEFAULT_SHARED_ART_DIR,
        DEFAULT_TEXCONV,
        DEFAULT_WORK_DIR,
        PC_TW_ENTRY_COUNT,
        PS2_TW_ENTRY_COUNT,
        REPO_ROOT,
    )
    from build_movies_en import Ps2MovieArchives
    from common_readers import (
        CanonicalPs3LinkData,
        PcLinkArchive,
        Ps2LinkArchive,
        Ps3LinkArchive,
        blit_rgba,
        build_gt1g_pc,
        crop_rgba,
        decode_tim2_rgba,
        extract_gt1g_textures,
        find_tim2_positions,
        load_valid_big5_info,
        lzp2_compress,
        lzp2_decompress,
        make_dds_dxt,
        make_pc_tex_hdr,
        open_ps3_linkdata_canonical,
        parse_str_table,
        reassemble_koei_container,
        rgba_to_bgra,
        save_rgba_png,
        texconv_decode_to_rgba,
        texconv_encode_dxt,
        texconv_resize_rgba,
        upscale_rgba_batch_ai_or_lanczos,
        verify_portpak,
        write_portpak,
    )
    from font_ext_tw import resolve_tw_pil_font
    from iso_source import VirtualSource


DEFAULT_OUT_MUSOU_PAK = DEFAULT_PACKS_TW_DIR / "musou_tw.portpak"
DEFAULT_OUT_MUSOU_MANIFEST = DEFAULT_PACKS_TW_DIR / "musou_tw_manifest.json"
DEFAULT_OUT_MOVIE_PAK = DEFAULT_PACKS_TW_DIR / "movie_tw.portpak"
DEFAULT_OUT_MOVIE_MANIFEST = DEFAULT_PACKS_TW_DIR / "movie_tw_manifest.json"
DEFAULT_TEX45_OUT = DEFAULT_WORK_DIR / "tw_camp_tex45.bin"
DEFAULT_AI_CACHE = DEFAULT_WORK_DIR / "cache" / "tw_musou"
DEFAULT_MOVIES_TW_DIR = REPO_ROOT / "movies_tw"

# Exact TW LINKDATA_T stock IDs
TW_VID_SUPER_BIN = 15
TW_VID_STSEL_LZP = 28
TW_VID_STSEL_MES = 29
TW_VID_STEND_LZP = 44
TW_VID_NARRATION_LZP = 46
TW_VID_NARRATION_MES = 47

PS3_LOADBG_FOR_BGROUP: Dict[int, int] = {
    24: 105,
    25: 83,
    26: 91,
    27: 96,
}

SP_MOVIE_GROUPS: List[Tuple[int, int, str, int]] = [
    (0, 20, "ZhangHe",  193),
    (1, 22, "CaoPi",    203),
    (2, 23, "TaishiCi", 213),
    (3, 27, "LingTong", 223),
    (4, 30, "MaChao",   233),
    (5, 40, "Yueying",  243),
]

# Shift-JIS typo in PS2 TW #35 idx=211 (id=234) rowA[7]: "パタ─ン" -> Big5 "種類"
SJIS_TYPO_BYTES = bytes.fromhex("8370835ea2778393")
BIG5_FIX_BYTES = "種類".encode("big5")

ATLAS_W = 4096
ATLAS_H = 2048
CELL_W = 368
CELL_H = 240

MOVIE_SRC_W, MOVIE_SRC_H = 640, 336
MOVIE_SAR = "14/15"
MOVIE_SAR_PROBE = "14:15"
MOVIE_X265_PRESET = "slow"
MOVIE_X265_CRF = "20"
MOVIE_X265_PARAMS = "aq-mode=3:strong-intra-smoothing=0:log-level=error"
MOVIE_AUDIO_BITRATE = "320k"
MOVIE_AUDIO_TARGET_BPS = 320_000


def _resolve_tool(pref: Path, fallback_name: str) -> str:
    if pref.exists():
        return str(pref)
    found = shutil.which(fallback_name)
    if found:
        return found
    raise FileNotFoundError(f"Missing tool {fallback_name} (checked {pref} and PATH)")


# ============================================================================
# Big5 Coverage Check
# ============================================================================

def find_missing_big5(raw: bytes, valid_big5: set[int]) -> List[int]:
    miss: List[int] = []
    i = 0
    n = len(raw)
    while i < n:
        c = raw[i]
        if c == 0x1B and i + 1 < n:
            i += 3 if raw[i + 1] in (ord("C"), ord("P")) else 2
        elif c < 0x80:
            i += 1
        elif i + 1 < n:
            code = (c << 8) | raw[i + 1]
            if code not in valid_big5:
                miss.append(code)
            i += 2
        else:
            miss.append(c)
            break
    return miss


def verify_mes_zero_missing_big5(
    stock_big5: set[int], valid_big5: set[int], raw_mes: bytes, label: str
) -> Tuple[int, int]:
    strs = parse_str_table(raw_mes)
    ext_used: set[int] = set()
    missing: set[int] = set()
    for s in strs:
        j = 0
        while j < len(s):
            b0 = s[j]
            if b0 == 0x1B and j + 1 < len(s):
                j += 3 if s[j + 1] in (ord("C"), ord("P")) else 2
            elif b0 >= 0x81 and j + 1 < len(s):
                code = (b0 << 8) | s[j + 1]
                if code not in valid_big5:
                    missing.add(code)
                elif code not in stock_big5:
                    ext_used.add(code)
                j += 2
            else:
                j += 1
    if missing:
        raise ValueError(f"{label}: {len(missing)} missing Big5 glyphs: {[hex(c) for c in sorted(missing)]}")
    return len(strs), len(ext_used)


# ============================================================================
# TW[15] common/super_t.bin (253 slots @ 60fps)
# ============================================================================

def parse_super_t(data: bytes) -> dict:
    nsec = struct.unpack_from("<I", data, 0)[0]
    if nsec != 7:
        raise ValueError(f"super_t expected 7 sections, got {nsec}")
    secs = [struct.unpack_from("<II", data, 4 + i * 8) for i in range(7)]
    raw_s = [data[o : o + sz] for o, sz in secs]
    n_ent = len(raw_s[0]) // 4
    return {
        "n_ent": n_ent,
        "idx_a": [struct.unpack_from("<HH", raw_s[0], i * 4) for i in range(n_ent)],
        "rows_a": [struct.unpack_from("<HH", raw_s[1], i * 4) for i in range(len(raw_s[1]) // 4)],
        "idx_b": [struct.unpack_from("<HH", raw_s[2], i * 4) for i in range(len(raw_s[2]) // 4)],
        "rows_b": [struct.unpack_from("<HHH", raw_s[3], i * 6) for i in range(len(raw_s[3]) // 6)],
        "pool_a": parse_str_table(raw_s[4]),
        "pool_b1": parse_str_table(raw_s[5]),
        "pool_b2": parse_str_table(raw_s[6]),
    }


def serialize_super_t(st: dict) -> bytes:
    s0 = b"".join(struct.pack("<HH", n, b) for n, b in st["idx_a"])
    s1 = b"".join(struct.pack("<HH", t0, t1) for t0, t1 in st["rows_a"])
    s2 = b"".join(struct.pack("<HH", n, b) for n, b in st["idx_b"])
    s3 = b"".join(struct.pack("<HHH", sty, f0, f1) for sty, f0, f1 in st["rows_b"])

    def build_pool(strs: List[bytes]) -> bytes:
        n = len(strs)
        hdr_sz = 4 + n * 4
        offs: List[int] = []
        body = bytearray()
        for s in strs:
            offs.append(hdr_sz + len(body))
            body.extend(s)
            body.append(0)
        return struct.pack(f"<I{n}I", n, *offs) + bytes(body)

    blobs = [s0, s1, s2, s3, build_pool(st["pool_a"]), build_pool(st["pool_b1"]), build_pool(st["pool_b2"])]
    return reassemble_koei_container(blobs)


def cv_ps2_frame_30_to_60(t: int) -> int:
    if t == 0xFFFF:
        return 0xFFFF
    v = t * 2
    return 0xFFFE if v > 0xFFFE else v


def build_super_t_253(
    pc_arc: PcLinkArchive, ps2_arc: Ps2LinkArchive, valid_big5: set[int]
) -> Tuple[bytes, dict]:
    pc15_raw = pc_arc.read_entry(TW_VID_SUPER_BIN, decompress=False)
    pc_st = parse_super_t(pc15_raw)
    if serialize_super_t(pc_st) != pc15_raw:
        raise RuntimeError("Stock TW[15] super_t.bin round-trip mismatch!")
    if pc_st["n_ent"] != 189:
        raise RuntimeError(f"Expected TW[15] to have 189 entries, got {pc_st['n_ent']}")

    ps2_35 = parse_super_t(ps2_arc.read_entry(35, decompress=True)[0])
    ps2_36 = parse_super_t(ps2_arc.read_entry(36, decompress=True)[0])
    if ps2_35["n_ent"] != 230 or ps2_36["n_ent"] != 22:
        raise RuntimeError(f"Unexpected PS2 TW #35/#36 counts: {ps2_35['n_ent']}, {ps2_36['n_ent']}")

    idx_a = list(pc_st["idx_a"])
    rows_a = list(pc_st["rows_a"])
    idx_b = list(pc_st["idx_b"])
    rows_b = list(pc_st["rows_b"])
    pool_a = list(pc_st["pool_a"])
    pool_b1 = list(pc_st["pool_b1"])
    pool_b2 = list(pc_st["pool_b2"])

    # Slot 189 (movie 192: no subtitles)
    idx_a.append((0, len(rows_a)))
    idx_b.append((0, len(rows_b)))

    sjis_fixed = 0
    missing_all: set[int] = set()

    def append_from(src: dict, src_idx: int, pc_mid: int) -> None:
        nonlocal sjis_fixed
        na, ba = src["idx_a"][src_idx]
        nb, bb = src["idx_b"][src_idx]
        if na > 16 or nb > 8:
            raise ValueError(f"movie {pc_mid}: overflow prim capacity (nA={na}, nB={nb})")
        idx_a.append((na, len(rows_a)))
        for k in range(na):
            t0, t1 = src["rows_a"][ba + k]
            rows_a.append((cv_ps2_frame_30_to_60(t0), cv_ps2_frame_30_to_60(t1)))
            raw_s = src["pool_a"][ba + k]
            if SJIS_TYPO_BYTES in raw_s:
                raw_s = raw_s.replace(SJIS_TYPO_BYTES, BIG5_FIX_BYTES)
                sjis_fixed += 1
            missing_all.update(find_missing_big5(raw_s, valid_big5))
            pool_a.append(raw_s)

        idx_b.append((nb, len(rows_b)))
        for k in range(nb):
            sty, f0, f1 = src["rows_b"][bb + k]
            rows_b.append((sty, cv_ps2_frame_30_to_60(f0), cv_ps2_frame_30_to_60(f1)))
            s1 = src["pool_b1"][bb + k]
            s2 = src["pool_b2"][bb + k]
            missing_all.update(find_missing_big5(s1, valid_big5))
            missing_all.update(find_missing_big5(s2, valid_big5))
            pool_b1.append(s1)
            pool_b2.append(s2)

    for k in range(60):
        append_from(ps2_35, 170 + k, 193 + k)
    for k in range(3):
        append_from(ps2_36, 19 + k, 253 + k)

    if missing_all:
        raise RuntimeError(f"super_t.bin has missing Big5 glyphs: {[hex(x) for x in sorted(missing_all)]}")

    new_st = {
        "n_ent": len(idx_a),
        "idx_a": idx_a,
        "rows_a": rows_a,
        "idx_b": idx_b,
        "rows_b": rows_b,
        "pool_a": pool_a,
        "pool_b1": pool_b1,
        "pool_b2": pool_b2,
    }
    assert new_st["n_ent"] == 253
    out_bytes = serialize_super_t(new_st)
    if serialize_super_t(parse_super_t(out_bytes)) != out_bytes:
        raise RuntimeError("New TW[15] super_t.bin round-trip mismatch!")

    max_na = max(n for n, _ in idx_a)
    max_nb = max(n for n, _ in idx_b)
    assert max_na <= 13 and max_nb <= 4

    first_sub_sec: Dict[int, Optional[float]] = {}
    for mid in range(193, 253):
        na, ba = idx_a[mid - 3]
        t_first = None
        for k in range(na):
            t0, _t1 = rows_a[ba + k]
            if t0 != 0xFFFF:
                t_first = t0 / (60000.0 / 1001.0)
                break
        first_sub_sec[mid] = t_first

    info = {
        "size": len(out_bytes),
        "sha256": hashlib.sha256(out_bytes).hexdigest(),
        "n_entries": 253,
        "rows_a": len(rows_a),
        "rows_b": len(rows_b),
        "max_rows_a": max_na,
        "max_cards_b": max_nb,
        "sjis_typos_fixed": sjis_fixed,
        "first_sub_sec": first_sub_sec,
    }
    return out_bytes, info


# ============================================================================
# Musou Textures: TW[28] stsel_t.lzp, TW[44] stend_t.lzp, TW[46] narration_t.lzp
# ============================================================================

def build_stsel_ext_lzp(
    pc_arc: PcLinkArchive,
    ps2_arc: Ps2LinkArchive,
    texconv: Path,
    tmp_dir: Path,
    cache_dir: Path,
    ai_python: Path,
    ai_model: Path,
    no_ai: bool = False,
    dump_dir: Optional[Path] = None,
) -> Tuple[bytes, int, str]:
    stock_gt1g = pc_arc.read_entry(TW_VID_STSEL_LZP, decompress=True)
    blobs, meta = extract_gt1g_textures(stock_gt1g, big_endian=False)
    assert len(blobs) == 37, f"Expected 37 stock textures in TW[28], got {len(blobs)}"

    ps2_1439, _ = ps2_arc.read_entry(1439, decompress=True)
    t1439 = find_tim2_positions(ps2_1439)
    assert len(t1439) == 27

    slot_specs = [
        (17, 20, "tw_stsel17_caopi"),
        (18, 21, "tw_stsel18_zhanghe"),
        (19, 22, "tw_stsel19_lingtong"),
        (20, 23, "tw_stsel20_taishici"),
        (21, 24, "tw_stsel21_machao"),
        (22, 25, "tw_stsel22_yueying"),
    ]
    src_map: Dict[str, Tuple[int, int, bytes, int, int]] = {}
    for _slot, tim_idx, key in slot_specs:
        sw, sh, rgba = decode_tim2_rgba(ps2_1439, t1439[tim_idx])
        assert (sw, sh) == (512, 512)
        arr = np.frombuffer(rgba, dtype=np.uint8).reshape(512, 512, 4).astype(np.uint16)
        pre = np.empty_like(arr, dtype=np.uint8)
        a = arr[:, :, 3:4]
        pre[:, :, :3] = ((arr[:, :, :3] * a + 127) // 255).astype(np.uint8)
        pre[:, :, 3] = arr[:, :, 3].astype(np.uint8)
        src_map[key] = (sw, sh, pre.tobytes(), 1024, 1024)

    upscaled, sr_mode = upscale_rgba_batch_ai_or_lanczos(
        src_map, cache_dir, texconv, tmp_dir, ai_python, ai_model, no_ai=no_ai
    )

    for slot, _tim_idx, key in slot_specs:
        u_arr = np.frombuffer(upscaled[key], dtype=np.uint8).reshape(1024, 1024, 4)
        rgb_1024 = np.zeros((1024, 1024, 4), dtype=np.uint8)
        keep = u_arr[:, :, 3] > 4
        rgb_1024[keep, :3] = u_arr[keep, :3]
        rgb_1024[:, :, 3] = 255
        if dump_dir is not None and slot in (17, 18, 22):
            save_rgba_png(dump_dir / f"tw_{key}_rgb.png", 1024, 1024, rgb_1024.tobytes())
        dxt1 = texconv_encode_dxt(texconv, tmp_dir, f"{key}_rgb", 1024, 1024, rgb_1024.tobytes(), "DXT1")
        blobs.append(make_pc_tex_hdr(0x06, 1024, 1024, 1) + dxt1)
        meta.append(meta[2])

        mask_1024 = np.zeros((1024, 1024, 4), dtype=np.uint8)
        mask_1024[:, :, 3] = u_arr[:, :, 3]
        mask_512 = texconv_resize_rgba(texconv, tmp_dir, f"{key}_m512", 1024, 1024, mask_1024.tobytes(), 512, 512)
        mask_512[0::4] = bytes(512 * 512)
        mask_512[1::4] = bytes(512 * 512)
        mask_512[2::4] = bytes(512 * 512)
        dxt5 = texconv_encode_dxt(texconv, tmp_dir, f"{key}_mask", 512, 512, mask_512, "DXT5")
        blobs.append(make_pc_tex_hdr(0x08, 512, 512, 1) + dxt5)
        meta.append(meta[3])

    ext_gt1g = build_gt1g_pc(blobs, meta)
    return lzp2_compress(ext_gt1g), len(ext_gt1g), sr_mode


def build_stend_ext_lzp(
    pc_arc: PcLinkArchive,
    ps2_arc: Ps2LinkArchive,
    ps3_arc: Union[CanonicalPs3LinkData, Ps3LinkArchive],
    texconv: Path,
    tmp_dir: Path,
    dump_dir: Optional[Path] = None,
) -> Tuple[bytes, int]:
    stock_gt1g = pc_arc.read_entry(TW_VID_STEND_LZP, decompress=True)
    blobs, meta = extract_gt1g_textures(stock_gt1g, big_endian=False)
    assert len(blobs) == 3

    canvas = bytearray(1024 * 128 * 4)
    for idx, bg in enumerate((24, 25, 26, 27)):
        eid = PS3_LOADBG_FOR_BGROUP[bg]
        if isinstance(ps3_arc, CanonicalPs3LinkData):
            dec = ps3_arc.load(eid)
            if dec[:4] == b"LZP2":
                dec = lzp2_decompress(dec)
        else:
            dec = ps3_arc.read_entry(eid, decompress=True)
        bg_blobs, _ = extract_gt1g_textures(dec, big_endian=True)
        bg_dxt1 = bg_blobs[0][8 : 8 + 1048576]
        w, _h, rgba = texconv_decode_to_rgba(
            texconv, tmp_dir, f"stend_bg{bg}", make_dds_dxt(2048, 1024, "DXT1", bg_dxt1)
        )
        aw, ah = 1280, 720
        cw = int(round(ah * 192.0 / 112.0))
        x0 = max(0, (aw - cw) // 2)
        cropped = crop_rgba(rgba, w, x0, 0, cw, ah)
        card = texconv_resize_rgba(texconv, tmp_dir, f"stend_c{bg}", cw, ah, cropped, 192, 112)
        blit_rgba(canvas, 1024, 128, card, 192, 112, idx * 192, 0)

    ps2_1446, _ = ps2_arc.read_entry(1446, decompress=True)
    stage_408s = []
    for p in find_tim2_positions(ps2_1446):
        w, h, rgba = decode_tim2_rgba(ps2_1446, p)
        if (w, h) == (408, 216):
            stage_408s.append((w, h, rgba))
    assert len(stage_408s) == 24
    jw, jh, jrgba = stage_408s[23]
    cw = int(round(jh * 192.0 / 112.0))
    x0 = max(0, (jw - cw) // 2)
    jcrop = crop_rgba(jrgba, jw, x0, 0, cw, jh)
    jcard = texconv_resize_rgba(texconv, tmp_dir, "stend_c28", cw, jh, jcrop, 192, 112)
    blit_rgba(canvas, 1024, 128, jcard, 192, 112, 4 * 192, 0)

    if dump_dir is not None:
        save_rgba_png(dump_dir / "tw_stend_tex3_cards.png", 1024, 128, bytes(canvas))

    dxt1 = texconv_encode_dxt(texconv, tmp_dir, "stend_tex3", 1024, 128, canvas, "DXT1")
    blobs.append(make_pc_tex_hdr(0x06, 1024, 128, 1) + dxt1)
    meta.append(meta[2])
    ext_gt1g = build_gt1g_pc(blobs, meta)
    return lzp2_compress(ext_gt1g), len(ext_gt1g)


def build_narration_ext_lzp(
    pc_arc: PcLinkArchive,
    font_otf: Path,
    dump_dir: Optional[Path] = None,
    *,
    is_primary_font: bool = True,
) -> Tuple[bytes, int]:
    """Build TW[46] ui/narration_t.lzp (5 tex: 0..3 verbatim + tex[4] 512x512 BGRA8 2x HD 288x80 tags)."""
    stock_gt1g = pc_arc.read_entry(TW_VID_NARRATION_LZP, decompress=True)
    blobs, meta = extract_gt1g_textures(stock_gt1g, big_endian=False)
    assert len(blobs) == 4
    if not font_otf.exists():
        raise FileNotFoundError(f"Missing TW narration font file: {font_otf}")

    tags = ["江東", "河北", "潼關", "濡須口", "街亭"]
    canvas = Image.new("RGBA", (512, 512), (0, 0, 0, 0))
    for idx, text in enumerate(tags):
        cw, ch = 576, 160
        font_size = 114 if len(text) <= 2 else 104
        font = ImageFont.truetype(str(font_otf), font_size)

        tmp_im = Image.new("L", (cw, ch), 0)
        bbox = ImageDraw.Draw(tmp_im).textbbox((0, 0), text, font=font)
        tw, th = bbox[2] - bbox[0], bbox[3] - bbox[1]
        if not is_primary_font:
            # Ensure fallback Windows fonts (e.g. msjhbd.ttc / simkai.ttf) fit with safe stroke/shadow margins
            while font_size > 48 and (tw > cw - 36 or th > ch - 36):
                font_size -= 4
                font = ImageFont.truetype(str(font_otf), font_size)
                bbox = ImageDraw.Draw(tmp_im).textbbox((0, 0), text, font=font)
                tw, th = bbox[2] - bbox[0], bbox[3] - bbox[1]
        tx = (cw - tw) // 2 - bbox[0]
        ty = (ch - th) // 2 - bbox[1]

        glyph_mask = Image.new("L", (cw, ch), 0)
        ImageDraw.Draw(glyph_mask).text((tx, ty), text, fill=255, font=font)

        stroke_mask = Image.new("L", (cw, ch), 0)
        ImageDraw.Draw(stroke_mask).text((tx, ty), text, fill=255, font=font, stroke_width=8, stroke_fill=255)

        shadow = Image.new("RGBA", (cw, ch), (0, 0, 0, 0))
        sh_alpha = stroke_mask.filter(ImageFilter.GaussianBlur(radius=6))
        sh_arr = np.array(sh_alpha, dtype=np.float32) * 0.72
        sh_rgba = np.zeros((ch, cw, 4), dtype=np.uint8)
        sh_rgba[:, :, 3] = np.clip(sh_arr, 0, 255).astype(np.uint8)
        shadow.paste(Image.fromarray(sh_rgba, "RGBA"), (5, 6))

        outline = Image.new("RGBA", (cw, ch), (0, 0, 0, 0))
        outline.putalpha(stroke_mask)

        grad = np.zeros((ch, cw, 4), dtype=np.uint8)
        y_top = max(0, (ch - th) // 2)
        y_bot = min(ch - 1, y_top + max(1, th))
        ys = np.clip((np.arange(ch, dtype=np.float32) - y_top) / max(1, y_bot - y_top), 0.0, 1.0)
        r = np.where(ys < 0.45, 255 + (248 - 255) * (ys / 0.45), 248 + (242 - 248) * ((ys - 0.45) / 0.55))
        g = np.where(ys < 0.45, 232 + (146 - 232) * (ys / 0.45), 146 + (116 - 146) * ((ys - 0.45) / 0.55))
        b = np.where(ys < 0.45, 192 + (90 - 192) * (ys / 0.45), 90 + (62 - 90) * ((ys - 0.45) / 0.55))
        grad[:, :, 0] = r[:, None].astype(np.uint8)
        grad[:, :, 1] = g[:, None].astype(np.uint8)
        grad[:, :, 2] = b[:, None].astype(np.uint8)
        grad[:, :, 3] = np.array(glyph_mask, dtype=np.uint8)
        fill_im = Image.fromarray(grad, "RGBA")

        cell = Image.alpha_composite(Image.alpha_composite(shadow, outline), fill_im)
        canvas.paste(cell.resize((288, 80), Image.Resampling.LANCZOS), (0, idx * 80))

    rgba = canvas.tobytes()
    if dump_dir is not None:
        save_rgba_png(dump_dir / "tw_narration_tex4_tags.png", 512, 512, rgba)
    blobs.append(make_pc_tex_hdr(0x01, 512, 512, 1) + rgba_to_bgra(rgba))
    meta.append(meta[2])
    ext_gt1g = build_gt1g_pc(blobs, meta)
    return lzp2_compress(ext_gt1g), len(ext_gt1g)


# ============================================================================
# PS2 LINKMOV0/1 Optional 63-Movie Transcoder & Gallery Thumbnails
# (Ps2MovieArchives imported from build_movies_en with thread-safe VirtualSource)
# ============================================================================


def demux_pss_ac3_51(pss_data: bytes, movie_id: int) -> bytes:
    raw = bytearray()
    pos = 0
    n = len(pss_data)
    while True:
        p = pss_data.find(b"\x00\x00\x01\xbd", pos)
        if p < 0 or p + 9 > n:
            break
        pes_len = struct.unpack_from(">H", pss_data, p + 4)[0]
        hlen = pss_data[p + 8]
        pay_off = p + 9 + hlen
        pay_end = p + 6 + pes_len
        if pay_end > n:
            break
        if pay_off + 4 <= pay_end and pss_data[pay_off : pay_off + 4] == b"\xff\x90\x00\x00":
            raw.extend(pss_data[pay_off + 4 : pay_end])
        pos = pay_end
    if len(raw) < 2048:
        raise ValueError(f"movie {movie_id}: missing 0xFF900000 5.1 AC-3 stream")
    even_len = len(raw) & ~1
    swapped = bytearray(even_len)
    swapped[0::2] = raw[1:even_len:2]
    swapped[1::2] = raw[0:even_len:2]
    if swapped[:2] != b"\x0b\x77":
        raise ValueError(f"movie {movie_id}: bad swapped AC-3 syncword")
    return bytes(swapped)


def transcode_one_tw_movie(
    movie_id: int,
    ps2_dir: Union[VirtualSource, Path, str],
    out_dir: Path,
    ffmpeg_cmd: str,
    ffprobe_cmd: str,
    force: bool = False,
    ps2_archives: Optional[Ps2MovieArchives] = None,
) -> dict:
    out_mp4 = out_dir / f"movie{movie_id:03d}.mp4"

    if not force and out_mp4.exists() and out_mp4.stat().st_size > 400_000:
        pr = subprocess.run(
            [
                ffprobe_cmd, "-v", "error",
                "-show_entries", "stream=codec_type,codec_name,width,height,sample_aspect_ratio,channels,sample_rate,bit_rate",
                "-of", "json", str(out_mp4),
            ],
            capture_output=True, text=True,
        )
        if pr.returncode == 0:
            streams = json.loads(pr.stdout).get("streams", [])
            vs = [s for s in streams if s.get("codec_type") == "video"]
            as_ = [s for s in streams if s.get("codec_type") == "audio"]
            try:
                abps = int(as_[0].get("bit_rate", 0)) if len(as_) == 1 else 0
            except (TypeError, ValueError):
                abps = 0
            if (
                len(vs) == 1 and len(as_) == 1
                and vs[0].get("codec_name") == "hevc"
                and vs[0].get("width") == MOVIE_SRC_W and vs[0].get("height") == MOVIE_SRC_H
                and vs[0].get("sample_aspect_ratio") == MOVIE_SAR_PROBE
                and as_[0].get("codec_name") == "aac"
                and as_[0].get("channels") == 6
                and str(as_[0].get("sample_rate")) == "48000"
                and abs(abps - MOVIE_AUDIO_TARGET_BPS) <= 50_000
            ):
                return {"movie_id": movie_id, "mp4_bytes": out_mp4.stat().st_size, "skipped": True}

    arcs = ps2_archives if ps2_archives is not None else Ps2MovieArchives(ps2_dir)
    _arc_id, _entry_idx, pss_data = arcs.read_pss(movie_id)
    ac3_bytes = demux_pss_ac3_51(pss_data, movie_id)
    with tempfile.TemporaryDirectory(prefix=f"sm5tw_mov{movie_id}_") as td:
        tdp = Path(td)
        pss_p = tdp / f"m{movie_id:03d}.pss"
        ac3_p = tdp / f"m{movie_id:03d}.ac3"
        tmp_mp4 = out_dir / f"movie{movie_id:03d}.tmp.mp4"
        pss_p.write_bytes(pss_data)
        ac3_p.write_bytes(ac3_bytes)
        vf = (
            f"scale={MOVIE_SRC_W}:{MOVIE_SRC_H}:flags=neighbor:"
            "in_color_matrix=bt601:out_color_matrix=bt709,"
            f"fps=60000/1001,setsar={MOVIE_SAR}"
        )
        cmd = [
            ffmpeg_cmd, "-y", "-v", "error",
            "-i", str(pss_p),
            "-f", "ac3", "-i", str(ac3_p),
            "-map", "0:v:0", "-map", "1:a:0",
            "-vf", vf,
            "-c:v", "libx265", "-preset", MOVIE_X265_PRESET, "-crf", MOVIE_X265_CRF,
            "-pix_fmt", "yuv420p", "-x265-params", MOVIE_X265_PARAMS,
            "-tag:v", "hvc1",
            "-color_primaries", "bt709", "-color_trc", "bt709", "-colorspace", "bt709",
            "-c:a", "aac", "-b:a", MOVIE_AUDIO_BITRATE, "-ar", "48000", "-ac", "6",
            "-shortest", "-movflags", "+faststart",
            str(tmp_mp4),
        ]
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode != 0:
            if tmp_mp4.exists():
                tmp_mp4.unlink()
            raise RuntimeError(f"ffmpeg failed on movie{movie_id:03d}: {r.stderr.strip()}")
        os.replace(tmp_mp4, out_mp4)
    return {"movie_id": movie_id, "mp4_bytes": out_mp4.stat().st_size, "skipped": False}


def score_rgba_frame(rgba: bytes, w: int, h: int) -> float:
    arr = np.frombuffer(rgba, dtype=np.uint8).reshape(h, w, 4)[4 : h - 4 : 4, 4 : w - 4 : 4, :3].astype(np.float32)
    y = 0.299 * arr[:, :, 0] + 0.587 * arr[:, :, 1] + 0.114 * arr[:, :, 2]
    mean_y = float(y.mean())
    if mean_y < 28.0:
        return mean_y * 0.5
    if mean_y > 225.0:
        return (255.0 - mean_y) * 0.5
    std_y = float(y.std())
    mean_grad = float(np.abs(np.diff(y, axis=1)).mean())
    return min(mean_y, 140.0) * 0.8 + std_y * 1.5 + mean_grad * 3.0


def extract_best_thumb_rgba(
    src_path: Path, first_sub_sec: Optional[float], ffmpeg_cmd: str, ffprobe_cmd: str
) -> Tuple[bytes, float]:
    pr = subprocess.run(
        [ffprobe_cmd, "-v", "error", "-show_entries", "format=duration", "-of", "default=nw=1:nk=1", str(src_path)],
        capture_output=True, text=True, check=True,
    )
    dur = float(pr.stdout.strip())
    cands: List[float] = []
    if first_sub_sec is not None and 2.0 <= first_sub_sec + 1.5 < dur - 2.0:
        cands.append(first_sub_sec + 1.5)
    for frac in (0.18, 0.32, 0.48, 0.62):
        t = dur * frac
        if 2.0 <= t < dur - 2.0:
            cands.append(t)
    if not cands:
        cands = [max(0.5, dur * 0.3)]

    best_rgba: Optional[bytes] = None
    best_score = -1.0
    best_t = cands[0]
    for t in cands:
        r = subprocess.run(
            [
                ffmpeg_cmd, "-v", "error", "-ss", f"{t:.3f}", "-i", str(src_path),
                "-frames:v", "1",
                "-vf", f"scale=round(iw*sar/2)*2:ih:flags=lanczos,setsar=1,scale={CELL_W}:{CELL_H}:flags=lanczos",
                "-f", "rawvideo", "-pix_fmt", "rgba", "-",
            ],
            capture_output=True,
        )
        if r.returncode != 0 or len(r.stdout) != CELL_W * CELL_H * 4:
            continue
        sc = score_rgba_frame(r.stdout, CELL_W, CELL_H)
        if sc > best_score:
            best_score = sc
            best_rgba = r.stdout
            best_t = t
    if best_rgba is None:
        raise RuntimeError(f"Failed extracting thumbnail from {src_path}")
    return best_rgba, best_t


def build_gallery_thumb_tex45_tw(
    movies_tw_dir: Path,
    pc_movie_dir: Path,
    ps2_dir: Union[VirtualSource, Path, str],
    first_sub_sec: Dict[int, Optional[float]],
    texconv: Path,
    ffmpeg_cmd: str,
    ffprobe_cmd: str,
    tmp_dir: Path,
    out_tex45: Path,
    workers: int = 4,
    dump_dir: Optional[Path] = None,
) -> dict:
    """Build 60-cell 4096x2048 DXT1 gallery thumbnail atlas -> work/tw_camp_tex45.bin.

    Priority per movie: movies_tw/ -> <pc_dir>/movie/ -> direct PS2 LINKMOV0/1 PSS!
    """
    ps2_arcs: Optional[Ps2MovieArchives] = None
    jobs: List[Tuple[int, int, int, Path, Optional[float], str]] = []
    source_counts = {"movies_tw": 0, "pc_movie": 0, "ps2_pss": 0}

    for g, _cid, _name, m0 in SP_MOVIE_GROUPS:
        for k in range(10):
            mid = m0 + k
            p_mod = movies_tw_dir / f"movie{mid:03d}.mp4"
            p_pc = pc_movie_dir / f"movie{mid:03d}.mp4"
            if p_mod.exists() and p_mod.stat().st_size > 400_000:
                src_p = p_mod
                src_kind = "movies_tw"
            elif p_pc.exists() and p_pc.stat().st_size > 400_000:
                src_p = p_pc
                src_kind = "pc_movie"
            else:
                if ps2_arcs is None:
                    ps2_arcs = Ps2MovieArchives(ps2_dir)
                _, _, pss = ps2_arcs.read_pss(mid)
                src_p = tmp_dir / f"m{mid:03d}.pss"
                src_p.write_bytes(pss)
                src_kind = "ps2_pss"
            source_counts[src_kind] += 1
            jobs.append((g, k, mid, src_p, first_sub_sec.get(mid), src_kind))

    extracted: Dict[int, Tuple[bytes, float]] = {}
    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, workers)) as pool:
        futs = {
            pool.submit(extract_best_thumb_rgba, src_p, t0, ffmpeg_cmd, ffprobe_cmd): mid
            for _g, _k, mid, src_p, t0, _sk in jobs
        }
        for fut in concurrent.futures.as_completed(futs):
            extracted[futs[fut]] = fut.result()

    atlas = bytearray(ATLAS_W * ATLAS_H * 4)
    atlas[3::4] = b"\xff" * (ATLAS_W * ATLAS_H)
    contact_w, contact_h = 10 * CELL_W, 6 * CELL_H
    contact = bytearray(contact_w * contact_h * 4) if dump_dir is not None else None
    ts_map: Dict[str, float] = {}

    for g, k, mid, _src_p, _t0, _sk in jobs:
        rgba, picked_t = extracted[mid]
        ts_map[str(mid)] = round(picked_t, 2)
        blit_rgba(atlas, ATLAS_W, ATLAS_H, bytearray(rgba), CELL_W, CELL_H, k * CELL_W, g * CELL_H)
        if contact is not None:
            blit_rgba(contact, contact_w, contact_h, bytearray(rgba), CELL_W, CELL_H, k * CELL_W, g * CELL_H)

    if dump_dir is not None and contact is not None:
        save_rgba_png(dump_dir / "tw_thumbs_contact.png", contact_w, contact_h, bytes(contact))

    dxt1 = texconv_encode_dxt(texconv, tmp_dir, "tw_camp_t45", ATLAS_W, ATLAS_H, bytes(atlas), "DXT1")
    tex45_blob = make_pc_tex_hdr(0x06, ATLAS_W, ATLAS_H, 1) + dxt1
    assert len(tex45_blob) == 8 + (ATLAS_W // 4) * (ATLAS_H // 4) * 8

    out_tex45.parent.mkdir(parents=True, exist_ok=True)
    out_tex45.write_bytes(tex45_blob)
    return {
        "path": str(out_tex45),
        "bytes": len(tex45_blob),
        "sha256": hashlib.sha256(tex45_blob).hexdigest(),
        "cells": 60,
        "source_counts": source_counts,
        "picked_timestamps_sec": ts_map,
    }


def main() -> int:
    ap = argparse.ArgumentParser(
        description="Build Layer 2 TW musou_tw.portpak (5), movie_tw.portpak (1) & Gallery tex[45]"
    )
    ap.add_argument("--pc-dir", type=Path, default=DEFAULT_PC_TW_DIR)
    ap.add_argument("--ps2-dir", type=Path, default=DEFAULT_PS2_TW_DIR, help="PS2 Special TW directory or DVD9 .iso")
    ap.add_argument("--ps3-dir", type=Path, default=DEFAULT_PS3_TW_DIR, help="PS3 Empires directory or decrypted .iso")
    ap.add_argument("--shared-art-dir", type=Path, default=DEFAULT_SHARED_ART_DIR)
    ap.add_argument("--hd-ui-pak", type=Path, default=None, help="Forwarded to build_ui_tw.py")
    ap.add_argument("--movies-dir", type=Path, default=DEFAULT_MOVIES_TW_DIR)
    ap.add_argument("--texconv", type=Path, default=DEFAULT_TEXCONV)
    ap.add_argument("--ffmpeg", type=Path, default=DEFAULT_FFMPEG)
    ap.add_argument("--ffprobe", type=Path, default=DEFAULT_FFPROBE)
    ap.add_argument("--ai-python", type=Path, default=DEFAULT_AI_PYTHON)
    ap.add_argument("--ai-model", type=Path, default=DEFAULT_AI_UI_MODEL)
    ap.add_argument("--ai-cache", type=Path, default=DEFAULT_AI_CACHE)
    ap.add_argument("--font-otf", type=Path, default=None, help="Optional TW font file path (alias of --font-file)")
    ap.add_argument("--font-file", type=Path, default=None, help="Optional TW font file path (controls PIL narration tags & forwarded to build_ui_tw.py)")
    ap.add_argument("--font-face", type=str, default=None, help="Optional explicit GDI font face (forwarded to build_ui_tw.py GDI sheets; use --font-file for PIL tags)")
    ap.add_argument("--strict-font", action="store_true", help="Require 文鼎隸書DB (forbid automatic Windows font fallback)")
    ap.add_argument("--without-menghuo", action="store_true", help="2-ISO mode (forwarded to build_ui_tw.py)")
    st37_grp = ap.add_mutually_exclusive_group()
    st37_grp.add_argument("--station-tex37", type=Path, default=None, help="Forwarded to build_ui_tw.py")
    st37_grp.add_argument("--no-station-tex37", action="store_true", help="Forwarded to build_ui_tw.py")
    ap.add_argument("--ui-out-pak", type=Path, default=None, help="Optional custom output ui_tw.portpak")
    ap.add_argument("--ui-manifest", type=Path, default=None, help="Optional custom output ui_tw_manifest.json")
    ap.add_argument("--no-ai", action="store_true")
    ap.add_argument("--build-movies", action="store_true", help="Transcode 63 TW PS2 Special movies (193..255) into _sm5mod/movies_tw/")
    ap.add_argument("--force-movies", action="store_true", help="Force re-encode when --build-movies is set")
    ap.add_argument("--skip-thumbs", action="store_true", help="Skip 60 gallery thumbnails & ui_tw.portpak update")
    ap.add_argument("--skip-ui-update", action="store_true", help="Build tex45.bin without invoking build_ui_tw.py")
    ap.add_argument("--out-musou-pak", type=Path, default=DEFAULT_OUT_MUSOU_PAK)
    ap.add_argument("--out-musou-manifest", type=Path, default=DEFAULT_OUT_MUSOU_MANIFEST)
    ap.add_argument("--out-movie-pak", type=Path, default=DEFAULT_OUT_MOVIE_PAK)
    ap.add_argument("--out-movie-manifest", type=Path, default=DEFAULT_OUT_MOVIE_MANIFEST)
    ap.add_argument("--out-tex45", type=Path, default=DEFAULT_TEX45_OUT)
    ap.add_argument("--workers", type=int, default=4)
    ap.add_argument("--dump-previews", type=Path, default=None)
    args = ap.parse_args()

    if args.without_menghuo and args.station_tex37 is not None:
        raise ValueError("Cannot combine --without-menghuo with --station-tex37")

    t0 = time.perf_counter()
    if args.dump_previews:
        args.dump_previews.mkdir(parents=True, exist_ok=True)
    if not args.texconv.exists():
        raise FileNotFoundError(f"Missing texconv.exe: {args.texconv}")

    # Resolve PIL font via dual-channel fallback chain (文鼎隸書DB -> kaiu -> STKAITI -> simkai -> msjhbd -> msjh -> msyhbd)
    custom_font = args.font_file or args.font_otf
    narr_font_otf, narr_font_is_primary = resolve_tw_pil_font(custom_font, strict_font=args.strict_font)

    # Resolve ffmpeg/ffprobe lazily only when needed (--build-movies or thumbnail extraction)
    ffmpeg_cmd: Optional[str] = None
    ffprobe_cmd: Optional[str] = None
    if args.build_movies or not args.skip_thumbs:
        ffmpeg_cmd = _resolve_tool(args.ffmpeg, "ffmpeg")
        ffprobe_cmd = _resolve_tool(args.ffprobe, "ffprobe")

    ps2_vs = VirtualSource.from_any(args.ps2_dir).resolve_usrdir("ps2")

    # Optional --build-movies: strictly forbid writing into stock <pc_dir> or <pc_dir>/movie/
    if args.build_movies:
        assert ffmpeg_cmd is not None and ffprobe_cmd is not None
        pc_root_res = args.pc_dir.resolve()
        pc_mov_res = (args.pc_dir / "movie").resolve()
        out_mov_res = args.movies_dir.resolve()
        if out_mov_res == pc_root_res or out_mov_res.is_relative_to(pc_mov_res):
            raise ValueError(f"REFUSING to write movies into stock PC directory: {out_mov_res}")
        args.movies_dir.mkdir(parents=True, exist_ok=True)
        shared_mov_arcs = Ps2MovieArchives(ps2_vs)
        print(f"[MOV-TW] Transcoding 63 TW PS2 Special cutscenes -> {args.movies_dir} (workers={args.workers})...")
        with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, args.workers)) as pool:
            futs = [
                pool.submit(
                    transcode_one_tw_movie,
                    mid,
                    ps2_vs,
                    args.movies_dir,
                    ffmpeg_cmd,
                    ffprobe_cmd,
                    args.force_movies,
                    shared_mov_arcs,
                )
                for mid in range(193, 256)
            ]
            for fut in concurrent.futures.as_completed(futs):
                fut.result()

    stock_big5, valid_big5, big5_info = load_valid_big5_info(args.pc_dir)
    pc_arc = PcLinkArchive(args.pc_dir, prefix="LINKDATA_T")
    ps2_arc = Ps2LinkArchive.from_source(ps2_vs, "LINKDATA")
    if ps2_arc.count != PS2_TW_ENTRY_COUNT:
        raise ValueError(
            f"Expected PS2 Special TW LINKDATA ({PS2_TW_ENTRY_COUNT} entries), got {ps2_arc.count} in {ps2_vs.display_name}"
        )

    # 1. Verify TW[29] stsel_t.mes & TW[47] narration_t.mes
    print("[MUSOU-TW] Verifying TW[29] stsel_t.mes (23) & TW[47] narration_t.mes (276)...")
    pc_stsel_strs = parse_str_table(pc_arc.read_entry(TW_VID_STSEL_MES, decompress=False))
    ps2_stsel_mes, _ = ps2_arc.read_entry(1459, decompress=True)
    stsel_cnt, stsel_ext = verify_mes_zero_missing_big5(stock_big5, valid_big5, ps2_stsel_mes, "PS2 #1459 stsel_t.mes")
    ps2_stsel_strs = parse_str_table(ps2_stsel_mes)
    stsel_exact = sum(1 for a, b in zip(pc_stsel_strs, ps2_stsel_strs[:17]) if a == b)
    assert len(pc_stsel_strs) == 17 and stsel_cnt == 23 and stsel_exact >= 16, (
        f"Unexpected TW[29] stsel_t.mes match: {stsel_exact}/17"
    )

    pc_narr_strs = parse_str_table(pc_arc.read_entry(TW_VID_NARRATION_MES, decompress=False))
    ps2_narr_mes, _ = ps2_arc.read_entry(1461, decompress=True)
    narr_cnt, narr_ext = verify_mes_zero_missing_big5(stock_big5, valid_big5, ps2_narr_mes, "PS2 #1461 narration_t.mes")
    assert narr_cnt == 276 and parse_str_table(ps2_narr_mes)[:204] == pc_narr_strs
    print(
        f"  OK: TW[29] (23 rows, {stsel_exact}/17 stock match, {stsel_ext} ext Big5) & "
        f"TW[47] (276 rows, 204/204 stock match, {narr_ext} ext Big5), 0 missing"
    )

    # 2. Build TW[15] common/super_t.bin -> movie_tw.portpak
    print("[MOVIE-TW] Building TW[15] common/super_t.bin (253 slots @ 60fps) -> movie_tw.portpak...")
    super_t_bytes, super_info = build_super_t_253(pc_arc, ps2_arc, valid_big5)
    args.out_movie_pak.parent.mkdir(parents=True, exist_ok=True)
    write_portpak(args.out_movie_pak, {TW_VID_SUPER_BIN: super_t_bytes}, use_lz4=False, stock_count=PC_TW_ENTRY_COUNT)
    assert verify_portpak(args.out_movie_pak, stock_count=PC_TW_ENTRY_COUNT) == 1
    movie_manifest = {
        "schema": "sm5mod_movie_tw_v1",
        "out_pak": str(args.out_movie_pak),
        "out_pak_bytes": args.out_movie_pak.stat().st_size,
        "out_pak_sha256": hashlib.sha256(args.out_movie_pak.read_bytes()).hexdigest(),
        "total_entries": 1,
        "entries": [
            {
                "vid": TW_VID_SUPER_BIN,
                "name": "common/super_t.bin",
                **{k: v for k, v in super_info.items() if k != "first_sub_sec"},
            }
        ],
        "elapsed_seconds": round(time.perf_counter() - t0, 2),
    }
    args.out_movie_manifest.parent.mkdir(parents=True, exist_ok=True)
    args.out_movie_manifest.write_text(json.dumps(movie_manifest, indent=2, ensure_ascii=False), encoding="utf-8")
    print(
        f"  OK: {args.out_movie_pak.name} ({args.out_movie_pak.stat().st_size:,} B) | "
        f"A={super_info['rows_a']}, B={super_info['rows_b']}, sjis_fixed={super_info['sjis_typos_fixed']}, 0 missing Big5"
    )

    # 3. Build Musou textures (TW[28], TW[44], TW[46]) & optional Gallery tex[45]
    musou_entries: Dict[int, bytes] = {
        TW_VID_STSEL_MES: ps2_stsel_mes,
        TW_VID_NARRATION_MES: ps2_narr_mes,
    }
    musou_manifest_entries: List[dict] = [
        {"vid": TW_VID_STSEL_MES, "name": "ui/stsel_t.mes", "rows": 23, "bytes": len(ps2_stsel_mes)},
        {"vid": TW_VID_NARRATION_MES, "name": "ui/narration_t.mes", "rows": 276, "bytes": len(ps2_narr_mes)},
    ]

    tex45_info = None
    with tempfile.TemporaryDirectory(prefix="sm5_musou_tw_") as td:
        tmp = Path(td)

        print("[MUSOU-TW] Building TW[28] ui/stsel_t.lzp (49 tex)...")
        stsel_lzp, stsel_uncomp, stsel_sr = build_stsel_ext_lzp(
            pc_arc, ps2_arc, args.texconv, tmp, args.ai_cache,
            args.ai_python, args.ai_model, no_ai=args.no_ai, dump_dir=args.dump_previews,
        )
        musou_entries[TW_VID_STSEL_LZP] = stsel_lzp
        musou_manifest_entries.append({
            "vid": TW_VID_STSEL_LZP, "name": "ui/stsel_t.lzp", "ntex": 49, "sr_mode": stsel_sr,
            "uncomp_bytes": stsel_uncomp, "lzp2_bytes": len(stsel_lzp),
        })
        print(f"  TW[28] stsel_t.lzp: 49 tex [{stsel_sr}] | LZP2={len(stsel_lzp):,} B")

        print("[MUSOU-TW] Building TW[44] ui/stend_t.lzp (4 tex)...")
        with open_ps3_linkdata_canonical(args.ps3_dir) as ps3_arc:
            stend_lzp, stend_uncomp = build_stend_ext_lzp(
                pc_arc, ps2_arc, ps3_arc, args.texconv, tmp, dump_dir=args.dump_previews,
            )
        musou_entries[TW_VID_STEND_LZP] = stend_lzp
        musou_manifest_entries.append({
            "vid": TW_VID_STEND_LZP, "name": "ui/stend_t.lzp", "ntex": 4,
            "uncomp_bytes": stend_uncomp, "lzp2_bytes": len(stend_lzp),
        })
        print(f"  TW[44] stend_t.lzp: 4 tex | LZP2={len(stend_lzp):,} B")

        print(
            f"[MUSOU-TW] Building TW[46] ui/narration_t.lzp "
            f"(5 tex, 288x80 2x HD map tags, font={narr_font_otf.name})..."
        )
        narr_lzp, narr_uncomp = build_narration_ext_lzp(
            pc_arc, narr_font_otf, dump_dir=args.dump_previews, is_primary_font=narr_font_is_primary
        )
        musou_entries[TW_VID_NARRATION_LZP] = narr_lzp
        musou_manifest_entries.append({
            "vid": TW_VID_NARRATION_LZP, "name": "ui/narration_t.lzp", "ntex": 5,
            "tag_font": narr_font_otf.name, "tag_font_fallback": not narr_font_is_primary,
            "tag_row_size": [288, 80], "uncomp_bytes": narr_uncomp, "lzp2_bytes": len(narr_lzp),
        })
        print(f"  TW[46] narration_t.lzp: 5 tex | LZP2={len(narr_lzp):,} B")

        if not args.skip_thumbs:
            print(f"[MOVIE-TW] Extracting 60 gallery thumbnails -> {args.out_tex45.name}...")
            tex45_info = build_gallery_thumb_tex45_tw(
                args.movies_dir,
                args.pc_dir / "movie",
                ps2_vs,
                super_info["first_sub_sec"],
                args.texconv,
                ffmpeg_cmd,
                ffprobe_cmd,
                tmp,
                args.out_tex45,
                workers=args.workers,
                dump_dir=args.dump_previews,
            )
            print(
                f"  OK: {args.out_tex45.name} ({tex45_info['bytes']:,} B, 60 cells, "
                f"sources={tex45_info['source_counts']})"
            )

    assert len(musou_entries) == 5
    args.out_musou_pak.parent.mkdir(parents=True, exist_ok=True)
    write_portpak(args.out_musou_pak, musou_entries, use_lz4=False, stock_count=PC_TW_ENTRY_COUNT)
    assert verify_portpak(args.out_musou_pak, stock_count=PC_TW_ENTRY_COUNT) == len(musou_entries)
    musou_manifest = {
        "schema": "sm5mod_musou_tw_v1",
        "out_pak": str(args.out_musou_pak),
        "out_pak_bytes": args.out_musou_pak.stat().st_size,
        "out_pak_sha256": hashlib.sha256(args.out_musou_pak.read_bytes()).hexdigest(),
        "total_entries": len(musou_entries),
        "big5_validation": big5_info,
        "tag_font": narr_font_otf.name,
        "tag_font_fallback": not narr_font_is_primary,
        "entries": musou_manifest_entries,
        "camp_tex45": tex45_info,
        "elapsed_seconds": round(time.perf_counter() - t0, 2),
    }
    args.out_musou_manifest.parent.mkdir(parents=True, exist_ok=True)
    args.out_musou_manifest.write_text(json.dumps(musou_manifest, indent=2, ensure_ascii=False), encoding="utf-8")
    print(
        f"\nOK: {args.out_musou_pak.name} ({args.out_musou_pak.stat().st_size / (1024 * 1024):.2f} MiB, 5 entries) "
        f"+ {args.out_movie_pak.name} (1 entry) built in {musou_manifest['elapsed_seconds']}s!"
    )

    if (not args.skip_thumbs) and (not args.skip_ui_update):
        ui_cmd = [
            sys.executable,
            str(SCRIPT_DIR / "build_ui_tw.py"),
            "--pc-dir", str(args.pc_dir),
            "--ps2-dir", str(args.ps2_dir),
            "--ps3-dir", str(args.ps3_dir),
            "--shared-art-dir", str(args.shared_art_dir),
            "--texconv", str(args.texconv),
            "--ai-python", str(args.ai_python),
            "--ai-model", str(args.ai_model),
            "--camp-tex45", str(args.out_tex45),
        ]
        if custom_font is not None:
            ui_cmd.extend(["--font-file", str(custom_font)])
        if args.font_face is not None:
            ui_cmd.extend(["--font-face", args.font_face])
        if args.strict_font:
            ui_cmd.append("--strict-font")
        if args.without_menghuo:
            ui_cmd.append("--without-menghuo")
        if args.hd_ui_pak is not None:
            ui_cmd.extend(["--hd-ui-pak", str(args.hd_ui_pak)])
        if not args.without_menghuo:
            if args.station_tex37 is not None:
                ui_cmd.extend(["--station-tex37", str(args.station_tex37)])
            elif args.no_station_tex37 or args.ui_out_pak is not None:
                ui_cmd.append("--no-station-tex37")
            else:
                # Mirror build_musou_movie_en.py: only preserve tw_station_tex37.bin if recorded in ui_tw_manifest.json
                ui_mf_cand = args.ui_manifest if args.ui_manifest is not None else (DEFAULT_PACKS_TW_DIR / "ui_tw_manifest.json")
                default_st37 = DEFAULT_WORK_DIR / "tw_station_tex37.bin"
                preserve_st37 = False
                if ui_mf_cand.exists() and default_st37.exists():
                    try:
                        prev_ui_mf = json.loads(ui_mf_cand.read_text(encoding="utf-8"))
                        preserve_st37 = any(e.get("vid") == 5 and e.get("has_station_tex37") for e in prev_ui_mf.get("entries", []))
                    except (OSError, json.JSONDecodeError):
                        preserve_st37 = False
                if preserve_st37:
                    ui_cmd.extend(["--station-tex37", str(default_st37)])
                    print(f"  [MUSOU-TW] Preserving existing --station-tex37 {default_st37}")
                else:
                    ui_cmd.append("--no-station-tex37")
        if args.ui_out_pak is not None:
            ui_cmd.extend(["--out-pak", str(args.ui_out_pak)])
            ui_mf_out = (
                args.ui_manifest
                if args.ui_manifest is not None
                else args.ui_out_pak.with_name(f"{args.ui_out_pak.stem}_manifest.json")
            )
            ui_cmd.extend(["--manifest", str(ui_mf_out)])
        elif args.ui_manifest is not None:
            ui_cmd.extend(["--manifest", str(args.ui_manifest)])
        if args.no_ai:
            ui_cmd.append("--no-ai")
        print(f"\n[MUSOU-TW] Updating single-owner ui_tw.portpak with --camp-tex45 {args.out_tex45.name}...")
        proc = subprocess.run(ui_cmd, check=False)
        if proc.returncode != 0:
            raise RuntimeError(f"build_ui_tw.py failed with rc={proc.returncode}")

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
