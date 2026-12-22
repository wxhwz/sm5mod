#!/usr/bin/env python3
"""
build_musou_movie_en.py - Phase 9E Offline Musou Mode, Movie Subtitles & Gallery Thumbnails Builder (EN PC)

Builds:
  1. packs_en/musou_en.portpak + packs_en/musou_en_manifest.json (5 entries, EN LINKDATA_UK IDs):
       - EN[29] ui/stsel_e.lzp     : 49 textures (0..36 verbatim EN PC stock;
                                     37..48 = 6 SP 1024x1024 DXT1 RGB-on-black + 512x512 DXT5 (0,0,0,A)
                                     masks AI 2x upscaled from PS2 EN #1439[20..25])
       - EN[30] ui/stsel_e.mes     : PS2 EN #1459 (23 officer Musou biographies; 17/17 stock prefix match)
       - EN[45] ui/stend_e.lzp     : 4 textures (0..2 verbatim EN PC stock;
                                     tex[3] = 1024x128 DXT1 5x 192x112 SP result cards from PS3 EU HD loadbg
                                     {730,708,716,721} + PS2 EN #1446[23] Jieting)
       - EN[47] ui/narration_e.lzp : 5 textures (0..3 verbatim EN PC stock;
                                     tex[4] = 512x512 BGRA8 2x HD 1x5 map tags [480x80 per row, matching EN
                                     stock 240x40 quad]: Jiang Dong / He Bei / Tong Gate / Ru Xu Kou / Jie Ting)
       - EN[48] ui/narration_e.mes : PS2 EN #1461 (276 Musou narration pages; 204/204 stock prefix match)
  2. packs_en/movie_en.portpak + packs_en/movie_en_manifest.json (1 entry):
       - EN[16] common/super_e.bin : 253 slots (id 3..255):
                                     - idx 0..188   : 100% verbatim EN PC stock EN[16] (id 3..191)
                                     - idx 189      : empty slot (id 192 KOEI Game Previews)
                                     - idx 190..249 : PS2 EN #35[170..229] (60 SP officer cutscenes, 30->60fps x2)
                                     - idx 250..252 : PS2 EN #36[19..21]   (3 SP in-battle cutscenes, 30->60fps x2)
  3. work/en_camp_tex45.bin (4096x2048 DXT1, 10x6 grid of 368x240 2x HD gallery movie thumbnails
     extracted from movies_en/movie193..252.mp4) and invokes build_ui_en.py --camp-tex45 to update
     packs_en/ui_en.portpak (EN[40] camp_e.lzp tex[45]) under single-owner management.

Zero write access to _portmod/, _hdmod/, or original game directories.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import hashlib
import json
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from typing import Dict, List, Optional, Tuple, Union

import numpy as np
from PIL import Image, ImageDraw, ImageFilter, ImageFont

SCRIPT_DIR = Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

try:
    from .common_constants import (
        DEFAULT_AI_PYTHON,
        DEFAULT_AI_UI_MODEL as DEFAULT_AI_MODEL,
        DEFAULT_FFMPEG,
        DEFAULT_FFPROBE,
        DEFAULT_PACKS_EN_DIR,
        DEFAULT_PC_EN_DIR as DEFAULT_PC_DIR,
        DEFAULT_PS2_EN_DIR as DEFAULT_PS2_DIR,
        DEFAULT_PS3_EU_DIR as DEFAULT_PS3_DIR,
        DEFAULT_SHARED_ART_DIR,
        DEFAULT_TEXCONV,
        DEFAULT_WORK_DIR,
        PC_EN_ENTRY_COUNT,
        PS2_EN_ENTRY_COUNT,
        PS3_EU_ENTRY_COUNT,
        REPO_ROOT,
    )
    from .build_movies_en import Ps2MovieArchives, resolve_tool_bin
    from .build_ui_en import (
        DEFAULT_FONT_PATH,
        PS3_EU_LOADBG_FOR_BGROUP,
        extract_ps3_loadbg_dxt1,
        find_reisho_font,
        save_rgba_png,
    )
    from .common_readers import (
        PcLinkArchive,
        Ps2LinkArchive,
        Ps3LinkArchive,
        blit_rgba,
        build_gt1g_pc,
        crop_rgba,
        decode_tim2_rgba,
        extract_gt1g_textures,
        find_tim2_positions,
        lzp2_compress,
        make_dds_dxt,
        make_pc_tex_hdr,
        open_ps3_linkdata_canonical,
        parse_str_table,
        reassemble_koei_container,
        rgba_to_bgra,
        texconv_decode_to_rgba,
        texconv_encode_dxt,
        texconv_resize_rgba,
        upscale_rgba_batch_ai_or_lanczos,
        verify_portpak,
        write_portpak,
    )
    from .iso_source import VirtualSource
except ImportError:
    from common_constants import (  # noqa: E402
        DEFAULT_AI_PYTHON,
        DEFAULT_AI_UI_MODEL as DEFAULT_AI_MODEL,
        DEFAULT_FFMPEG,
        DEFAULT_FFPROBE,
        DEFAULT_PACKS_EN_DIR,
        DEFAULT_PC_EN_DIR as DEFAULT_PC_DIR,
        DEFAULT_PS2_EN_DIR as DEFAULT_PS2_DIR,
        DEFAULT_PS3_EU_DIR as DEFAULT_PS3_DIR,
        DEFAULT_SHARED_ART_DIR,
        DEFAULT_TEXCONV,
        DEFAULT_WORK_DIR,
        PC_EN_ENTRY_COUNT,
        PS2_EN_ENTRY_COUNT,
        PS3_EU_ENTRY_COUNT,
        REPO_ROOT,
    )
    from build_movies_en import Ps2MovieArchives, resolve_tool_bin  # noqa: E402
    from build_ui_en import (  # noqa: E402
        DEFAULT_FONT_PATH,
        PS3_EU_LOADBG_FOR_BGROUP,
        extract_ps3_loadbg_dxt1,
        find_reisho_font,
        save_rgba_png,
    )
    from common_readers import (  # noqa: E402
        PcLinkArchive,
        Ps2LinkArchive,
        Ps3LinkArchive,
        blit_rgba,
        build_gt1g_pc,
        crop_rgba,
        decode_tim2_rgba,
        extract_gt1g_textures,
        find_tim2_positions,
        lzp2_compress,
        make_dds_dxt,
        make_pc_tex_hdr,
        open_ps3_linkdata_canonical,
        parse_str_table,
        reassemble_koei_container,
        rgba_to_bgra,
        texconv_decode_to_rgba,
        texconv_encode_dxt,
        texconv_resize_rgba,
        upscale_rgba_batch_ai_or_lanczos,
        verify_portpak,
        write_portpak,
    )
    from iso_source import VirtualSource  # noqa: E402

# EN PC LINKDATA_UK IDs (id >= 8 shifted +1 vs TW)
EN_VID_SUPER_BIN = 16
EN_VID_STSEL_LZP = 29
EN_VID_STSEL_MES = 30
EN_VID_STEND_LZP = 45
EN_VID_NARRATION_LZP = 47
EN_VID_NARRATION_MES = 48

DEFAULT_AI_CACHE = DEFAULT_WORK_DIR / "cache" / "en_musou_sr"
DEFAULT_MOVIES_DIR = REPO_ROOT / "movies_en"
DEFAULT_OUT_MUSOU_PAK = DEFAULT_PACKS_EN_DIR / "musou_en.portpak"
DEFAULT_OUT_MUSOU_MANIFEST = DEFAULT_PACKS_EN_DIR / "musou_en_manifest.json"
DEFAULT_OUT_MOVIE_PAK = DEFAULT_PACKS_EN_DIR / "movie_en.portpak"
DEFAULT_OUT_MOVIE_MANIFEST = DEFAULT_PACKS_EN_DIR / "movie_en_manifest.json"
DEFAULT_TEX45_OUT = DEFAULT_WORK_DIR / "en_camp_tex45.bin"

# Official EN PS2 Special (PS2_EN[1438][19..23]) map place-name tags for bgroups 24..28
SP_NARRATION_MAP_TAGS_EN: List[str] = [
    "Jiang Dong",
    "He Bei",
    "Tong Gate",
    "Ru Xu Kou",
    "Jie Ting",
]

# 6 SP officers in gallery atlas row order (0..5)
SP_MOVIE_GROUPS: List[Tuple[int, int, str, int]] = [
    (0, 20, "ZhangHe", 193),
    (1, 22, "CaoPi", 203),
    (2, 23, "TaishiCi", 213),
    (3, 27, "LingTong", 223),
    (4, 30, "MaChao", 233),
    (5, 40, "Yueying", 243),
]

ATLAS_W = 4096
ATLAS_H = 2048
CELL_W = 368
CELL_H = 240


def check_pure_ascii(strings: List[bytes], label: str) -> None:
    bad: List[Tuple[int, bytes]] = []
    for idx, s in enumerate(strings):
        if any(b >= 0x80 for b in s):
            bad.append((idx, s[:60]))
    if bad:
        raise ValueError(f"{label}: found {len(bad)} non-ASCII strings, first={bad[0]!r}")


# ============================================================================
# EN[16] common/super_e.bin (253 slots: id 3..255)
# ============================================================================

def parse_super_bin(data: bytes) -> dict:
    nsec = struct.unpack_from("<I", data, 0)[0]
    if nsec != 7:
        raise ValueError(f"super_e expected 7 sections, got {nsec}")
    secs = [struct.unpack_from("<II", data, 4 + i * 8) for i in range(7)]
    raw_s = [data[o : o + sz] for o, sz in secs]
    n_ent = len(raw_s[0]) // 4
    idx_a = [struct.unpack_from("<HH", raw_s[0], i * 4) for i in range(n_ent)]
    rows_a = [struct.unpack_from("<HH", raw_s[1], i * 4) for i in range(len(raw_s[1]) // 4)]
    idx_b = [struct.unpack_from("<HH", raw_s[2], i * 4) for i in range(len(raw_s[2]) // 4)]
    rows_b = [struct.unpack_from("<HHH", raw_s[3], i * 6) for i in range(len(raw_s[3]) // 6)]
    return {
        "n_ent": n_ent,
        "idx_a": idx_a,
        "rows_a": rows_a,
        "idx_b": idx_b,
        "rows_b": rows_b,
        "pool_a": parse_str_table(raw_s[4]),
        "pool_b1": parse_str_table(raw_s[5]),
        "pool_b2": parse_str_table(raw_s[6]),
    }


def serialize_super_bin(st: dict) -> bytes:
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

    s4 = build_pool(st["pool_a"])
    s5 = build_pool(st["pool_b1"])
    s6 = build_pool(st["pool_b2"])

    return reassemble_koei_container([s0, s1, s2, s3, s4, s5, s6])


def cv_ps2_frame_30_to_60(t: int) -> int:
    if t == 0xFFFF:
        return 0xFFFF
    v = t * 2
    return 0xFFFE if v > 0xFFFE else v


def build_super_e_253(pc_arc: PcLinkArchive, ps2_arc: Ps2LinkArchive) -> Tuple[bytes, dict]:
    pc16_raw = pc_arc.read_entry(EN_VID_SUPER_BIN, decompress=False)
    pc_st = parse_super_bin(pc16_raw)
    if serialize_super_bin(pc_st) != pc16_raw:
        raise RuntimeError("EN[16] stock super_e.bin round-trip mismatch!")
    if pc_st["n_ent"] != 189:
        raise RuntimeError(f"Expected EN[16] to have 189 entries, got {pc_st['n_ent']}")

    ps2_35 = parse_super_bin(ps2_arc.read_entry(35, decompress=True)[0])
    ps2_36 = parse_super_bin(ps2_arc.read_entry(36, decompress=True)[0])
    if ps2_35["n_ent"] != 230 or ps2_36["n_ent"] != 22:
        raise RuntimeError(f"Unexpected PS2 EN #35/#36 counts: {ps2_35['n_ent']}, {ps2_36['n_ent']}")

    idx_a = list(pc_st["idx_a"])
    rows_a = list(pc_st["rows_a"])
    idx_b = list(pc_st["idx_b"])
    rows_b = list(pc_st["rows_b"])
    pool_a = list(pc_st["pool_a"])
    pool_b1 = list(pc_st["pool_b1"])
    pool_b2 = list(pc_st["pool_b2"])

    # Slot 189 (movie id 192: KOEI Game Previews, no subtitles)
    idx_a.append((0, len(rows_a)))
    idx_b.append((0, len(rows_b)))

    appended_strings: List[bytes] = []

    def append_from(src: dict, src_idx: int, pc_mid: int) -> None:
        na, ba = src["idx_a"][src_idx]
        nb, bb = src["idx_b"][src_idx]
        if na > 16 or nb > 8:
            raise ValueError(f"movie {pc_mid}: overflow prim capacity (nA={na}, nB={nb})")
        base_a = len(rows_a)
        idx_a.append((na, base_a))
        for k in range(na):
            t0, t1 = src["rows_a"][ba + k]
            rows_a.append((cv_ps2_frame_30_to_60(t0), cv_ps2_frame_30_to_60(t1)))
            raw_s = src["pool_a"][ba + k]
            appended_strings.append(raw_s)
            pool_a.append(raw_s)

        base_b = len(rows_b)
        idx_b.append((nb, base_b))
        for k in range(nb):
            sty, f0, f1 = src["rows_b"][bb + k]
            rows_b.append((sty, cv_ps2_frame_30_to_60(f0), cv_ps2_frame_30_to_60(f1)))
            s1 = src["pool_b1"][bb + k]
            s2 = src["pool_b2"][bb + k]
            appended_strings.append(s1)
            appended_strings.append(s2)
            pool_b1.append(s1)
            pool_b2.append(s2)

    # Slots 190..249 (movie id 193..252) <- PS2 EN #35 idx 170..229
    for k in range(60):
        append_from(ps2_35, 170 + k, 193 + k)

    # Slots 250..252 (movie id 253..255) <- PS2 EN #36 idx 19..21
    for k in range(3):
        append_from(ps2_36, 19 + k, 253 + k)

    check_pure_ascii(appended_strings, "EN[16] appended SP subtitles")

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
    out_bytes = serialize_super_bin(new_st)
    if serialize_super_bin(parse_super_bin(out_bytes)) != out_bytes:
        raise RuntimeError("New EN[16] super_e.bin round-trip mismatch!")

    max_na = max(n for n, _ in idx_a)
    max_nb = max(n for n, _ in idx_b)
    assert max_na <= 16 and max_nb <= 8, f"Unexpected max_na={max_na}, max_nb={max_nb}"

    # Extract first non-sentinel subtitle timestamp (seconds @ 59.94fps) for movie 193..252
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
        "first_sub_sec": first_sub_sec,
    }
    return out_bytes, info


# ============================================================================
# EN[29] ui/stsel_e.lzp (49 tex: 0..36 stock + 37..48 6x SP portrait + mask)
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
    stock_gt1g = pc_arc.read_entry(EN_VID_STSEL_LZP, decompress=True)
    blobs, meta = extract_gt1g_textures(stock_gt1g, big_endian=False)
    assert len(blobs) == 37, f"Expected 37 stock textures in EN[29], got {len(blobs)}"

    ps2_1439, _ = ps2_arc.read_entry(1439, decompress=True)
    t1439 = find_tim2_positions(ps2_1439)
    assert len(t1439) == 27, f"Expected 27 TIM2 in PS2 EN #1439, got {len(t1439)}"

    slot_specs = [
        (17, 20, "stsel17_caopi"),
        (18, 21, "stsel18_zhanghe"),
        (19, 22, "stsel19_lingtong"),
        (20, 23, "stsel20_taishici"),
        (21, 24, "stsel21_machao"),
        (22, 25, "stsel22_yueying"),
    ]
    src_map: Dict[str, Tuple[int, int, bytes, int, int]] = {}
    for _slot, tim_idx, key in slot_specs:
        sw, sh, rgba = decode_tim2_rgba(ps2_1439, t1439[tim_idx])
        assert (sw, sh) == (512, 512), f"PS2 EN #1439[{tim_idx}] unexpected {sw}x{sh}"
        arr = np.frombuffer(rgba, dtype=np.uint8).reshape(512, 512, 4)
        a = arr[:, :, 3:4].astype(np.uint16)
        pre = np.empty_like(arr)
        pre[:, :, :3] = ((arr[:, :, :3].astype(np.uint16) * a + 127) // 255).astype(np.uint8)
        pre[:, :, 3] = arr[:, :, 3]
        src_map[key] = (sw, sh, pre.tobytes(), 1024, 1024)

    upscaled, sr_mode = upscale_rgba_batch_ai_or_lanczos(
        src_map, cache_dir, texconv, tmp_dir, ai_python, ai_model, no_ai=no_ai
    )

    for slot, _tim_idx, key in slot_specs:
        arr = np.frombuffer(upscaled[key], dtype=np.uint8).reshape(1024, 1024, 4)
        # 1. Color texture: 1024x1024 DXT1 (fmt=0x06), RGB premultiplied on black with A=255
        rgb = np.zeros_like(arr)
        keep = arr[:, :, 3] > 4
        rgb[keep, :3] = arr[keep, :3]
        rgb[:, :, 3] = 255
        rgb_bytes = rgb.tobytes()
        if dump_dir is not None and slot in (17, 18, 22):
            save_rgba_png(dump_dir / f"en_stsel_{key}_rgb.png", 1024, 1024, rgb_bytes)
        dxt1 = texconv_encode_dxt(texconv, tmp_dir, f"{key}_rgb", 1024, 1024, rgb_bytes, "DXT1")
        blobs.append(make_pc_tex_hdr(0x06, 1024, 1024, 1) + dxt1)
        meta.append(meta[2])

        # 2. Alpha silhouette mask: 512x512 DXT5 (fmt=0x08), R=G=B=0, A=alpha
        mask_1024 = np.zeros_like(arr)
        mask_1024[:, :, 3] = arr[:, :, 3]
        mask_512 = texconv_resize_rgba(
            texconv, tmp_dir, f"{key}_m512", 1024, 1024, mask_1024.tobytes(), 512, 512
        )
        m_arr = np.frombuffer(mask_512, dtype=np.uint8).reshape(512, 512, 4).copy()
        m_arr[:, :, :3] = 0
        m_bytes = m_arr.tobytes()
        if dump_dir is not None and slot == 17:
            save_rgba_png(dump_dir / f"en_stsel_{key}_mask.png", 512, 512, m_bytes)
        dxt5 = texconv_encode_dxt(texconv, tmp_dir, f"{key}_mask", 512, 512, m_bytes, "DXT5")
        blobs.append(make_pc_tex_hdr(0x08, 512, 512, 1) + dxt5)
        meta.append(meta[3])

    ext_gt1g = build_gt1g_pc(blobs, meta)
    return lzp2_compress(ext_gt1g), len(ext_gt1g), sr_mode


# ============================================================================
# EN[45] ui/stend_e.lzp (4 tex: 0..2 stock + tex[3] 5x 192x112 SP result cards)
# ============================================================================

def build_stend_ext_lzp(
    pc_arc: PcLinkArchive,
    ps2_arc: Ps2LinkArchive,
    ps3_arc: Ps3LinkArchive,
    texconv: Path,
    tmp_dir: Path,
    dump_dir: Optional[Path] = None,
) -> Tuple[bytes, int]:
    stock_gt1g = pc_arc.read_entry(EN_VID_STEND_LZP, decompress=True)
    blobs, meta = extract_gt1g_textures(stock_gt1g, big_endian=False)
    assert len(blobs) == 3, f"Expected 3 stock textures in EN[45], got {len(blobs)}"

    canvas = bytearray(1024 * 128 * 4)
    # 24..27: from PS3 EU native HD loadbg (active 1280x720 inside 2048x1024)
    for idx, bg in enumerate([24, 25, 26, 27]):
        bg_dxt1 = extract_ps3_loadbg_dxt1(ps3_arc, PS3_EU_LOADBG_FOR_BGROUP[bg])
        w, h, rgba = texconv_decode_to_rgba(
            texconv, tmp_dir, f"stend_bg{bg}", make_dds_dxt(2048, 1024, "DXT1", bg_dxt1)
        )
        aw, ah = 1280, 720
        cw = int(round(ah * 192.0 / 112.0))
        x0 = max(0, (aw - cw) // 2)
        cropped = crop_rgba(rgba, w, x0, 0, cw, ah)
        card = texconv_resize_rgba(texconv, tmp_dir, f"stend_c{bg}", cw, ah, cropped, 192, 112)
        blit_rgba(canvas, 1024, 128, card, 192, 112, idx * 192, 0)

    # 28: Jieting from PS2 EN #1446 408x216 preview
    ps2_1446, _ = ps2_arc.read_entry(1446, decompress=True)
    stage_408s = []
    for p in find_tim2_positions(ps2_1446):
        w, h, rgba = decode_tim2_rgba(ps2_1446, p)
        if (w, h) == (408, 216):
            stage_408s.append((w, h, rgba))
    assert len(stage_408s) == 24, f"Expected 24 408x216 previews in PS2 EN #1446, got {len(stage_408s)}"
    jw, jh, jrgba = stage_408s[23]
    cw = int(round(jh * 192.0 / 112.0))
    x0 = max(0, (jw - cw) // 2)
    jcrop = crop_rgba(jrgba, jw, x0, 0, cw, jh)
    jcard = texconv_resize_rgba(texconv, tmp_dir, "stend_c28", cw, jh, jcrop, 192, 112)
    blit_rgba(canvas, 1024, 128, jcard, 192, 112, 4 * 192, 0)

    if dump_dir is not None:
        save_rgba_png(dump_dir / "en_stend_tex3_cards.png", 1024, 128, bytes(canvas))

    dxt1 = texconv_encode_dxt(texconv, tmp_dir, "stend_tex3", 1024, 128, canvas, "DXT1")
    blobs.append(make_pc_tex_hdr(0x06, 1024, 128, 1) + dxt1)
    meta.append(meta[2])

    ext_gt1g = build_gt1g_pc(blobs, meta)
    return lzp2_compress(ext_gt1g), len(ext_gt1g)


# ============================================================================
# EN[47] ui/narration_e.lzp (5 tex: 0..3 stock + tex[4] 512x512 BGRA8 2x HD tags)
# ============================================================================

def render_en_narration_tags_512x512(font_path: Path, is_reisho: bool) -> bytes:
    """Render 512x512 RGBA8 canvas with 1x5 Special map place-name tags at 480x80 (2x HD of EN stock 240x40).
    Calibrated pixel-for-pixel to stock EN[47] tex[2]:
      - Upright Iwata New Reisho Pro centered horizontally at x=240 (1x x=120)
      - Fill height ~21px at 1x (~42px at 2x, ~84px at 4x supersample)
      - 3-stop warm orange-peach vertical gradient:
          top RGB(254,235,197) -> mid RGB(247,193,151) -> bot RGB(240,149,104)
      - Crisp black outline (~2.4px at 1x) + soft drop shadow shifted (+2,+3) at 1x.
    """
    canvas = Image.new("RGBA", (512, 512), (0, 0, 0, 0))
    # 2x supersample of 480x80 = 960x160 (= 4x of 1x 240x40)
    cw, ch = 960, 160
    font_size = 122 if is_reisho else 108
    font = ImageFont.truetype(str(font_path), font_size)

    # Measure capital 'H' baseline/ascent so all 5 tags sit on an identical vertical baseline
    ref_im = Image.new("L", (cw, ch), 0)
    ref_bb = ImageDraw.Draw(ref_im).textbbox((0, 0), "Hu Lao Gate", font=font)
    ref_top = ref_bb[1]
    ref_h = max(1, ref_bb[3] - ref_bb[1])
    # Stock EN[47] tex[2] fill_y = [6..26] inside 40px -> [24..104] inside 160px
    target_top_4x = 24
    ty = target_top_4x - ref_top

    for idx, text in enumerate(SP_NARRATION_MAP_TAGS_EN):
        tmp_im = Image.new("L", (cw, ch), 0)
        bb = ImageDraw.Draw(tmp_im).textbbox((0, 0), text, font=font)
        tw = bb[2] - bb[0]
        tx = (cw - tw) // 2 - bb[0]

        # 1. Crisp glyph mask
        glyph_mask = Image.new("L", (cw, ch), 0)
        ImageDraw.Draw(glyph_mask).text((tx, ty), text, fill=255, font=font)

        # 2. Crisp black outline (~2.3px at 1x = 9px at 4x)
        stroke_mask = Image.new("L", (cw, ch), 0)
        ImageDraw.Draw(stroke_mask).text(
            (tx, ty), text, fill=255, font=font, stroke_width=9, stroke_fill=255
        )

        # 3. Soft drop shadow shifted (+7, +11) at 4x (~(+1.75, +2.75) at 1x)
        shadow = Image.new("RGBA", (cw, ch), (0, 0, 0, 0))
        sh_alpha = stroke_mask.filter(ImageFilter.GaussianBlur(radius=7))
        sh_arr = np.clip(np.array(sh_alpha, dtype=np.float32) * 0.72, 0, 255).astype(np.uint8)
        sh_rgba = np.zeros((ch, cw, 4), dtype=np.uint8)
        sh_rgba[:, :, 3] = sh_arr
        shadow.paste(Image.fromarray(sh_rgba, "RGBA"), (7, 11))

        # 4. Pure black outline layer
        outline = Image.new("RGBA", (cw, ch), (0, 0, 0, 0))
        outline.putalpha(stroke_mask)

        # 5. Stock-calibrated 3-stop orange-peach vertical gradient
        grad = np.zeros((ch, cw, 4), dtype=np.uint8)
        y_top = float(target_top_4x)
        y_bot = float(target_top_4x + ref_h)
        ys = np.clip((np.arange(ch, dtype=np.float32) - y_top) / max(1.0, y_bot - y_top), 0.0, 1.0)
        r = np.where(ys < 0.5, 254.0 + (247.0 - 254.0) * (ys / 0.5), 247.0 + (240.0 - 247.0) * ((ys - 0.5) / 0.5))
        g = np.where(ys < 0.5, 235.0 + (193.0 - 235.0) * (ys / 0.5), 193.0 + (149.0 - 193.0) * ((ys - 0.5) / 0.5))
        b = np.where(ys < 0.5, 197.0 + (151.0 - 197.0) * (ys / 0.5), 151.0 + (104.0 - 151.0) * ((ys - 0.5) / 0.5))
        grad[:, :, 0] = np.clip(r + 0.5, 0, 255)[:, None].astype(np.uint8)
        grad[:, :, 1] = np.clip(g + 0.5, 0, 255)[:, None].astype(np.uint8)
        grad[:, :, 2] = np.clip(b + 0.5, 0, 255)[:, None].astype(np.uint8)
        grad[:, :, 3] = np.array(glyph_mask, dtype=np.uint8)
        fill_im = Image.fromarray(grad, "RGBA")

        cell = Image.alpha_composite(shadow, outline)
        cell = Image.alpha_composite(cell, fill_im)
        cell_2x = cell.resize((480, 80), Image.Resampling.LANCZOS)
        canvas.paste(cell_2x, (0, idx * 80))

    return canvas.tobytes()


def build_narration_ext_lzp(
    pc_arc: PcLinkArchive,
    font_path: Path,
    is_reisho: bool,
    dump_dir: Optional[Path] = None,
) -> Tuple[bytes, int]:
    stock_gt1g = pc_arc.read_entry(EN_VID_NARRATION_LZP, decompress=True)
    blobs, meta = extract_gt1g_textures(stock_gt1g, big_endian=False)
    assert len(blobs) == 4, f"Expected 4 stock textures in EN[47], got {len(blobs)}"

    rgba = render_en_narration_tags_512x512(font_path, is_reisho=is_reisho)
    assert len(rgba) == 512 * 512 * 4
    if dump_dir is not None:
        save_rgba_png(dump_dir / "en_narration_tex4_tags.png", 512, 512, rgba)

    bgra = rgba_to_bgra(rgba)
    blobs.append(make_pc_tex_hdr(0x01, 512, 512, 1) + bgra)
    meta.append(meta[2])  # exact flags from stock tex[2] (BGRA8)

    ext_gt1g = build_gt1g_pc(blobs, meta)
    return lzp2_compress(ext_gt1g), len(ext_gt1g)


# ============================================================================
# 60-Cell 2x HD Gallery Thumbnail Atlas (4096x2048 DXT1 -> work/en_camp_tex45.bin)
# ============================================================================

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
    src_path: Path,
    first_sub_sec: Optional[float],
    ffmpeg_cmd: str,
    ffprobe_cmd: str,
) -> Tuple[bytes, float]:
    pr = subprocess.run(
        [ffprobe_cmd, "-v", "error", "-show_entries", "format=duration", "-of", "default=nw=1:nk=1", str(src_path)],
        capture_output=True,
        text=True,
        check=True,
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
                "-vf", (
                    "scale=round(iw*sar/2)*2:ih:flags=lanczos,setsar=1,"
                    f"scale={CELL_W}:{CELL_H}:flags=lanczos"
                ),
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


def build_gallery_thumb_tex45(
    movies_dir: Path,
    ps2_dir: Union[VirtualSource, Path, str],
    first_sub_sec: Dict[int, Optional[float]],
    texconv: Path,
    tmp_dir: Path,
    out_tex45: Path,
    ffmpeg_cmd: str,
    ffprobe_cmd: str,
    workers: int = 4,
    dump_dir: Optional[Path] = None,
) -> dict:
    ps2_mov: Optional[Ps2MovieArchives] = None
    pss_tmp_dir = tmp_dir / "pss_thumbs"
    jobs: List[Tuple[int, int, int, Path, Optional[float]]] = []
    pss_fallback_count = 0
    for g, _cid, _name, m0 in SP_MOVIE_GROUPS:
        for k in range(10):
            mid = m0 + k
            mp4 = movies_dir / f"movie{mid:03d}.mp4"
            if mp4.exists():
                src_p = mp4
            else:
                if ps2_mov is None:
                    ps2_mov = Ps2MovieArchives(ps2_dir)
                    pss_tmp_dir.mkdir(parents=True, exist_ok=True)
                _aid, _eidx, pss_raw = ps2_mov.read_pss(mid)
                src_p = pss_tmp_dir / f"movie{mid:03d}.pss"
                src_p.write_bytes(pss_raw)
                pss_fallback_count += 1
            jobs.append((g, k, mid, src_p, first_sub_sec.get(mid)))

    if pss_fallback_count > 0:
        print(f"  [9E] Thumbnail source fallback: {pss_fallback_count}/60 extracted directly from PS2 EN LINKMOV0/1.BIN")

    extracted: Dict[int, Tuple[bytes, float]] = {}
    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, workers)) as pool:
        futs = {
            pool.submit(extract_best_thumb_rgba, src_p, t0, ffmpeg_cmd, ffprobe_cmd): mid
            for _g, _k, mid, src_p, t0 in jobs
        }
        for fut in concurrent.futures.as_completed(futs):
            mid = futs[fut]
            extracted[mid] = fut.result()

    atlas = bytearray(ATLAS_W * ATLAS_H * 4)
    contact_w = 10 * CELL_W
    contact_h = 6 * CELL_H
    contact = bytearray(contact_w * contact_h * 4) if dump_dir is not None else None
    ts_map: Dict[str, float] = {}

    for g, k, mid, _mp4, _t0 in jobs:
        rgba, picked_t = extracted[mid]
        ts_map[str(mid)] = round(picked_t, 2)
        blit_rgba(atlas, ATLAS_W, ATLAS_H, bytearray(rgba), CELL_W, CELL_H, k * CELL_W, g * CELL_H)
        if contact is not None:
            blit_rgba(contact, contact_w, contact_h, bytearray(rgba), CELL_W, CELL_H, k * CELL_W, g * CELL_H)

    if dump_dir is not None and contact is not None:
        save_rgba_png(dump_dir / "en_thumbs_contact.png", contact_w, contact_h, bytes(contact))

    dxt1 = texconv_encode_dxt(texconv, tmp_dir, "en_camp_t45", ATLAS_W, ATLAS_H, bytes(atlas), "DXT1")
    tex45_blob = make_pc_tex_hdr(0x06, ATLAS_W, ATLAS_H, 1) + dxt1
    assert len(tex45_blob) == 8 + (ATLAS_W // 4) * (ATLAS_H // 4) * 8

    out_tex45.parent.mkdir(parents=True, exist_ok=True)
    out_tex45.write_bytes(tex45_blob)
    return {
        "path": str(out_tex45),
        "bytes": len(tex45_blob),
        "sha256": hashlib.sha256(tex45_blob).hexdigest(),
        "cells": 60,
        "picked_timestamps_sec": ts_map,
    }


def main() -> int:
    ap = argparse.ArgumentParser(
        description="Build Phase 9E EN Musou (musou_en.portpak), Subtitles (movie_en.portpak) & Gallery tex[45]"
    )
    ap.add_argument("--pc-dir", type=Path, default=DEFAULT_PC_DIR)
    ap.add_argument("--ps2-dir", type=Path, default=DEFAULT_PS2_DIR, help="PS2 Special EN directory or DVD9 .iso")
    ap.add_argument("--ps3-dir", type=Path, default=DEFAULT_PS3_DIR, help="PS3 Empires EU directory or decrypted .iso")
    ap.add_argument("--shared-art-dir", type=Path, default=DEFAULT_SHARED_ART_DIR, help="Forwarded to build_ui_en.py")
    ap.add_argument("--movies-dir", type=Path, default=DEFAULT_MOVIES_DIR)
    ap.add_argument("--texconv", type=Path, default=DEFAULT_TEXCONV)
    ap.add_argument("--ffmpeg", type=Path, default=DEFAULT_FFMPEG)
    ap.add_argument("--ffprobe", type=Path, default=DEFAULT_FFPROBE)
    ap.add_argument("--ai-python", type=Path, default=DEFAULT_AI_PYTHON)
    ap.add_argument("--ai-model", type=Path, default=DEFAULT_AI_MODEL)
    ap.add_argument("--ai-cache", type=Path, default=DEFAULT_AI_CACHE)
    ap.add_argument("--reisho-font", type=Path, default=None)
    ap.add_argument("--no-reisho", action="store_true", help="Disable Iwata New Reisho Pro (use fallback font)")
    ap.add_argument("--chorus-font", type=Path, default=None, help="Forwarded to build_ui_en.py")
    ap.add_argument("--no-chorus", action="store_true", help="Forwarded to build_ui_en.py")
    ap.add_argument("--without-menghuo", action="store_true", help="2-ISO mode (forwarded to build_ui_en.py)")
    st41_grp = ap.add_mutually_exclusive_group()
    st41_grp.add_argument("--station-tex41", type=Path, default=None, help="Forwarded to build_ui_en.py (Phase 9F Meng Huo)")
    st41_grp.add_argument("--no-station-tex41", action="store_true", help="Forwarded to build_ui_en.py (do not preserve tex[41])")
    ap.add_argument("--ui-out-pak", type=Path, default=None, help="Optional custom output ui_en.portpak path")
    ap.add_argument("--ui-manifest", type=Path, default=None, help="Optional custom output ui_en_manifest.json path")
    ap.add_argument("--fallback-font", type=Path, default=DEFAULT_FONT_PATH)
    ap.add_argument("--no-ai", action="store_true", help="Disable AI 2x upscale (use Lanczos fallback)")
    ap.add_argument("--out-musou-pak", type=Path, default=DEFAULT_OUT_MUSOU_PAK)
    ap.add_argument("--out-musou-manifest", type=Path, default=DEFAULT_OUT_MUSOU_MANIFEST)
    ap.add_argument("--out-movie-pak", type=Path, default=DEFAULT_OUT_MOVIE_PAK)
    ap.add_argument("--out-movie-manifest", type=Path, default=DEFAULT_OUT_MOVIE_MANIFEST)
    ap.add_argument("--out-tex45", type=Path, default=DEFAULT_TEX45_OUT)
    ap.add_argument("--skip-thumbs", action="store_true", help="Skip 60 gallery thumbnails & ui_en.portpak update")
    ap.add_argument("--skip-ui-update", action="store_true", help="Build tex45.bin but do not invoke build_ui_en.py")
    ap.add_argument("--workers", type=int, default=4)
    ap.add_argument("--dump-previews", type=Path, default=None)
    args = ap.parse_args()

    if args.without_menghuo and args.station_tex41 is not None:
        raise ValueError("Cannot combine --without-menghuo with --station-tex41")

    t0 = time.perf_counter()
    if args.dump_previews:
        args.dump_previews.mkdir(parents=True, exist_ok=True)

    reisho_font = None if args.no_reisho else find_reisho_font(args.reisho_font)
    if reisho_font is not None:
        tag_font_path = reisho_font
        tag_is_reisho = True
    else:
        if not args.fallback_font.exists():
            raise FileNotFoundError(f"Missing fallback font: {args.fallback_font}")
        tag_font_path = args.fallback_font
        tag_is_reisho = False
    print(f"[9E] Narration map tag font: {tag_font_path.name} (reisho={tag_is_reisho})")

    pc_arc = PcLinkArchive(args.pc_dir, prefix="LINKDATA_UK")
    ps2_vs = VirtualSource.from_any(args.ps2_dir).resolve_usrdir("ps2")
    ps2_arc = Ps2LinkArchive.from_source(ps2_vs, "LINKDATA")
    if ps2_arc.count != PS2_EN_ENTRY_COUNT:
        raise ValueError(
            f"Expected PS2 Special EN LINKDATA ({PS2_EN_ENTRY_COUNT} entries), got {ps2_arc.count} in {ps2_vs.display_name}"
        )
    with open_ps3_linkdata_canonical(args.ps3_dir) as ps3_canon:
        if ps3_canon.region != "eu":
            raise ValueError(
                f"Expected PS3 Empires EU ({PS3_EU_ENTRY_COUNT} active entries), got region={ps3_canon.region!r}"
            )
        ps3_arc = Ps3LinkArchive(ps3_canon.source)

    # ------------------------------------------------------------------
    # 1. Verify & load EN[30] stsel_e.mes (23) and EN[48] narration_e.mes (276)
    # ------------------------------------------------------------------
    print("[9E] Verifying EN[30] stsel_e.mes (23) & EN[48] narration_e.mes (276)...")
    pc_stsel_mes = parse_str_table(pc_arc.read_entry(EN_VID_STSEL_MES, decompress=False))
    ps2_stsel_mes, _ = ps2_arc.read_entry(1459, decompress=True)
    ps2_stsel_strs = parse_str_table(ps2_stsel_mes)
    assert len(ps2_stsel_strs) == 23, f"Expected 23 rows in PS2 EN #1459, got {len(ps2_stsel_strs)}"
    assert ps2_stsel_strs[:17] == pc_stsel_mes, "PS2 EN #1459 prefix[0..16] != PC EN[30]!"
    check_pure_ascii(ps2_stsel_strs, "EN[30] stsel_e.mes")

    pc_narr_mes = parse_str_table(pc_arc.read_entry(EN_VID_NARRATION_MES, decompress=False))
    ps2_narr_mes, _ = ps2_arc.read_entry(1461, decompress=True)
    ps2_narr_strs = parse_str_table(ps2_narr_mes)
    assert len(ps2_narr_strs) == 276, f"Expected 276 rows in PS2 EN #1461, got {len(ps2_narr_strs)}"
    assert ps2_narr_strs[:204] == pc_narr_mes, "PS2 EN #1461 prefix[0..203] != PC EN[48]!"
    check_pure_ascii(ps2_narr_strs, "EN[48] narration_e.mes")
    print("  OK: EN[30] (23 rows, 17/17 stock match) & EN[48] (276 rows, 204/204 stock match), pure ASCII")

    # ------------------------------------------------------------------
    # 2. Build EN[16] common/super_e.bin (253 slots) -> movie_en.portpak
    # ------------------------------------------------------------------
    print("[9E] Building EN[16] common/super_e.bin (253 slots, PS2 #35 + #36 @ 60fps)...")
    super_e_bytes, super_info = build_super_e_253(pc_arc, ps2_arc)
    movie_pak_entries = {EN_VID_SUPER_BIN: super_e_bytes}
    args.out_movie_pak.parent.mkdir(parents=True, exist_ok=True)
    write_portpak(args.out_movie_pak, movie_pak_entries, use_lz4=False, stock_count=PC_EN_ENTRY_COUNT)
    assert verify_portpak(args.out_movie_pak, stock_count=PC_EN_ENTRY_COUNT) == 1
    movie_pak_sha = hashlib.sha256(args.out_movie_pak.read_bytes()).hexdigest()
    movie_manifest = {
        "schema": "sm5mod_movie_en_v1",
        "out_pak": str(args.out_movie_pak),
        "out_pak_bytes": args.out_movie_pak.stat().st_size,
        "out_pak_sha256": movie_pak_sha,
        "total_entries": 1,
        "entries": [
            {
                "vid": EN_VID_SUPER_BIN,
                "name": "common/super_e.bin",
                "n_entries": super_info["n_entries"],
                "rows_a": super_info["rows_a"],
                "rows_b": super_info["rows_b"],
                "max_rows_a": super_info["max_rows_a"],
                "max_cards_b": super_info["max_cards_b"],
                "bytes": super_info["size"],
                "sha256": super_info["sha256"],
            }
        ],
        "elapsed_seconds": round(time.perf_counter() - t0, 2),
    }
    args.out_movie_manifest.parent.mkdir(parents=True, exist_ok=True)
    args.out_movie_manifest.write_text(json.dumps(movie_manifest, indent=2, ensure_ascii=False), encoding="utf-8")
    print(
        f"  OK: {args.out_movie_pak.name} ({args.out_movie_pak.stat().st_size:,} B) | "
        f"A={super_info['rows_a']} (max {super_info['max_rows_a']}), B={super_info['rows_b']} (max {super_info['max_cards_b']})"
    )

    # ------------------------------------------------------------------
    # 3. Build Musou textures (EN[29], EN[45], EN[47]) -> musou_en.portpak
    # ------------------------------------------------------------------
    musou_entries: Dict[int, bytes] = {
        EN_VID_STSEL_MES: ps2_stsel_mes,
        EN_VID_NARRATION_MES: ps2_narr_mes,
    }
    musou_manifest_entries = [
        {"vid": EN_VID_STSEL_MES, "name": "ui/stsel_e.mes", "rows": 23, "bytes": len(ps2_stsel_mes)},
        {"vid": EN_VID_NARRATION_MES, "name": "ui/narration_e.mes", "rows": 276, "bytes": len(ps2_narr_mes)},
    ]

    tex45_info = None
    with tempfile.TemporaryDirectory(prefix="sm5_9e_") as td:
        tmp = Path(td)

        print("[9E] Building EN[29] ui/stsel_e.lzp (49 tex: 0..36 verbatim + 37..48 6x SP HD portrait+mask)...")
        stsel_lzp, stsel_uncomp, stsel_sr = build_stsel_ext_lzp(
            pc_arc, ps2_arc, args.texconv, tmp, args.ai_cache,
            args.ai_python, args.ai_model, no_ai=args.no_ai, dump_dir=args.dump_previews
        )
        musou_entries[EN_VID_STSEL_LZP] = stsel_lzp
        musou_manifest_entries.append({
            "vid": EN_VID_STSEL_LZP, "name": "ui/stsel_e.lzp", "ntex": 49, "sr_mode": stsel_sr,
            "uncomp_bytes": stsel_uncomp, "lzp2_bytes": len(stsel_lzp),
        })
        print(f"  EN[29] stsel_e.lzp: 49 tex [{stsel_sr}] | GT1G={stsel_uncomp:,} B -> LZP2={len(stsel_lzp):,} B")

        print("[9E] Building EN[45] ui/stend_e.lzp (4 tex: 0..2 verbatim + tex[3] 5x SP HD result cards)...")
        stend_lzp, stend_uncomp = build_stend_ext_lzp(
            pc_arc, ps2_arc, ps3_arc, args.texconv, tmp, dump_dir=args.dump_previews
        )
        musou_entries[EN_VID_STEND_LZP] = stend_lzp
        musou_manifest_entries.append({
            "vid": EN_VID_STEND_LZP, "name": "ui/stend_e.lzp", "ntex": 4,
            "uncomp_bytes": stend_uncomp, "lzp2_bytes": len(stend_lzp),
        })
        print(f"  EN[45] stend_e.lzp: 4 tex | GT1G={stend_uncomp:,} B -> LZP2={len(stend_lzp):,} B")

        print("[9E] Building EN[47] ui/narration_e.lzp (5 tex: 0..3 verbatim + tex[4] 480x80 2x HD EN map tags)...")
        narr_lzp, narr_uncomp = build_narration_ext_lzp(
            pc_arc, tag_font_path, is_reisho=tag_is_reisho, dump_dir=args.dump_previews
        )
        musou_entries[EN_VID_NARRATION_LZP] = narr_lzp
        musou_manifest_entries.append({
            "vid": EN_VID_NARRATION_LZP, "name": "ui/narration_e.lzp", "ntex": 5,
            "tag_font": tag_font_path.name, "tag_row_size": [480, 80],
            "uncomp_bytes": narr_uncomp, "lzp2_bytes": len(narr_lzp),
        })
        print(f"  EN[47] narration_e.lzp: 5 tex | GT1G={narr_uncomp:,} B -> LZP2={len(narr_lzp):,} B")

        if not args.skip_thumbs:
            ffmpeg_cmd = resolve_tool_bin(args.ffmpeg, "ffmpeg")
            ffprobe_cmd = resolve_tool_bin(args.ffprobe, "ffprobe")
            print(f"[9E] Extracting 60 gallery thumbnails from {args.movies_dir} -> {args.out_tex45.name}...")
            tex45_info = build_gallery_thumb_tex45(
                args.movies_dir,
                ps2_vs,
                super_info["first_sub_sec"],
                args.texconv,
                tmp,
                args.out_tex45,
                ffmpeg_cmd=ffmpeg_cmd,
                ffprobe_cmd=ffprobe_cmd,
                workers=args.workers,
                dump_dir=args.dump_previews,
            )
            print(f"  OK: {args.out_tex45.name} ({tex45_info['bytes']:,} B, 4096x2048 DXT1, 60 cells)")

    args.out_musou_pak.parent.mkdir(parents=True, exist_ok=True)
    write_portpak(args.out_musou_pak, musou_entries, use_lz4=False, stock_count=PC_EN_ENTRY_COUNT)
    assert verify_portpak(args.out_musou_pak, stock_count=PC_EN_ENTRY_COUNT) == len(musou_entries)
    musou_pak_sha = hashlib.sha256(args.out_musou_pak.read_bytes()).hexdigest()
    musou_manifest = {
        "schema": "sm5mod_musou_en_v1",
        "out_pak": str(args.out_musou_pak),
        "out_pak_bytes": args.out_musou_pak.stat().st_size,
        "out_pak_sha256": musou_pak_sha,
        "total_entries": len(musou_entries),
        "entries": musou_manifest_entries,
        "camp_tex45": tex45_info,
        "elapsed_seconds": round(time.perf_counter() - t0, 2),
    }
    args.out_musou_manifest.parent.mkdir(parents=True, exist_ok=True)
    args.out_musou_manifest.write_text(json.dumps(musou_manifest, indent=2, ensure_ascii=False), encoding="utf-8")
    print(
        f"  OK: {args.out_musou_pak.name} ({args.out_musou_pak.stat().st_size / (1024 * 1024):.2f} MiB, "
        f"{len(musou_entries)} entries)"
    )

    # ------------------------------------------------------------------
    # 4. Single-owner update of packs_en/ui_en.portpak (EN[40] camp_e.lzp tex[45])
    # ------------------------------------------------------------------
    if (not args.skip_thumbs) and (not args.skip_ui_update):
        print(f"[9E] Updating ui_en.portpak via build_ui_en.py --camp-tex45 {args.out_tex45}...")
        ui_cmd = [
            sys.executable,
            str(SCRIPT_DIR / "build_ui_en.py"),
            "--pc-dir", str(args.pc_dir),
            "--ps2-dir", str(args.ps2_dir),
            "--ps3-dir", str(args.ps3_dir),
            "--shared-art-dir", str(args.shared_art_dir),
            "--texconv", str(args.texconv),
            "--ai-python", str(args.ai_python),
            "--ai-model", str(args.ai_model),
            "--camp-tex45", str(args.out_tex45),
        ]
        if args.no_ai:
            ui_cmd.append("--no-ai")
        if args.no_reisho:
            ui_cmd.append("--no-reisho")
        elif args.reisho_font is not None:
            ui_cmd.extend(["--reisho-font", str(args.reisho_font)])
        if args.no_chorus:
            ui_cmd.append("--no-chorus")
        elif args.chorus_font is not None:
            ui_cmd.extend(["--chorus-font", str(args.chorus_font)])
        if args.without_menghuo:
            ui_cmd.append("--without-menghuo")
        elif args.no_station_tex41:
            ui_cmd.append("--no-station-tex41")
        elif args.station_tex41 is not None:
            ui_cmd.extend(["--station-tex41", str(args.station_tex41)])
        elif args.ui_out_pak is not None:
            ui_cmd.append("--no-station-tex41")
        else:
            # Preserve Phase 9F Meng Huo station_e tex[41] if already recorded in default manifest
            ui_mf_cand = args.ui_manifest if args.ui_manifest is not None else (DEFAULT_PACKS_EN_DIR / "ui_en_manifest.json")
            default_st41 = DEFAULT_WORK_DIR / "en_station_tex41.bin"
            preserve_st41 = False
            if ui_mf_cand.exists() and default_st41.exists():
                try:
                    prev_ui_mf = json.loads(ui_mf_cand.read_text(encoding="utf-8"))
                    preserve_st41 = any(e.get("vid") == 5 and e.get("has_tex41") for e in prev_ui_mf.get("entries", []))
                except (OSError, json.JSONDecodeError):
                    preserve_st41 = False
            if preserve_st41:
                ui_cmd.extend(["--station-tex41", str(default_st41)])
                print(f"  [9E] Preserving existing Phase 9F --station-tex41 {default_st41}")
            else:
                ui_cmd.append("--no-station-tex41")
        if args.ui_out_pak is not None:
            ui_cmd.extend(["--out-pak", str(args.ui_out_pak)])
            ui_mf_out = args.ui_manifest if args.ui_manifest is not None else args.ui_out_pak.with_name(f"{args.ui_out_pak.stem}_manifest.json")
            ui_cmd.extend(["--manifest", str(ui_mf_out)])
        elif args.ui_manifest is not None:
            ui_cmd.extend(["--manifest", str(args.ui_manifest)])
        r = subprocess.run(ui_cmd)
        if r.returncode != 0:
            raise RuntimeError(f"build_ui_en.py --camp-tex45 failed with exit code {r.returncode}")

    print(f"\nALL PHASE 9E ASSET PACKS BUILT & VERIFIED in {round(time.perf_counter() - t0, 2)}s!")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
