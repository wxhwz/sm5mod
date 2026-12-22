#!/usr/bin/env python3
"""
build_ui_tw.py - Layer 2 TW Single-Owner UI Texture Pack Builder (_sm5mod/packs_tw/ui_tw.portpak)

Builds packs_tw/ui_tw.portpak (22 entries, 100% symmetric with build_ui_en.py; 0 _portmod dependency!):
  1. TW[5]  ui/station_t.lzp (37 or 38 tex):
     - tex[0..34]: 35 stock verbatim (_hdmod compat)
     - tex[35]   : 1024x512 DXT5 2x HD Special battle titles (pure Python GDI32 font_ext_tw.py)
     - tex[36]   : 1024x512 DXT5 6 SP Musou 'OO傳' nameplates (AI-2x from PS2 TW #18[17..22])
     - tex[37]   : 1024x512 DXT5 Meng Huo common UI atlas (via --station-tex37 / auto work/tw_station_tex37.bin)
  2. TW[7]  ui/font_t.lzp (2 tex):
     - tex[0]    : stock verbatim (_hdmod 4K font compat)
     - tex[1]    : 1024x1024 DXT5 11-mip 110 extended Big5 glyphs (pure Python GDI32 + NumPy font_ext_tw.py)
  3. TW[30] ui/snsel_t.lzp (30 tex):
     - tex[0..23]: 24 stock verbatim
     - tex[24..27]: 1024x512 DXT1 stage previews from PS3 CHT native HD loadbg {105, 83, 91, 96}
     - tex[28]   : 1024x512 DXT1 Jieting preview (upscaled from PS2 TW #1446[23])
     - tex[29]   : 512x512 BGRA8 2x HD Special battle titles (pure Python GDI32 font_ext_tw.py)
  4. TW[39] ui/camp_t.lzp (53 tex — unified single ownership!):
     - tex[0..44]: 45 stock verbatim
     - tex[45]   : 4096x2048 DXT1 60 gallery thumbnails (via --camp-tex45 / auto work/tw_camp_tex45.bin;
                   else 16x16 DXT1 placeholder)
     - tex[46..51]: 6x 512x1024 DXT5 SP weapon cards lossless from work/shared_art/sp_wpncards_6.bin
     - tex[52]   : 512x1024 DXT5 Meng Huo stone pillar weapon card lossless from work/shared_art/mh_wpncard.bin
  5. VID 2240..2244 (ui/battle/btl24..28_t.lzp, 2-tex TW GT1G):
     - tex[0]: 2048x1024 DXT1 loadbg (PS3 CHT HD + Jieting PS2 #1446)
     - tex[1]: 512x512 DXT5 (4 faction brush rows 328x112 + bottom 392x64 PS2 #26 stage title)
  6. VID 2245..2251 (7 reused-map Special TW btl overlays, 2-tex TW GT1G)
  7. VID 2100..2105 (6 SP charaXX_t.lzp — SINGLE-ENCODE DXT5 from lossless work/shared_art/):
     - tex[0]: work/shared_art/sp_chara_{0..5}_t0.png (lossless 2048^2 RGBA portrait + TW green/orange/blue
               weapon cards) + 2x HD TW defeated calligraphy strip (0,1440,656,224) from _hdmod
               (fallback: stock TW PC #113+cid AI-2x), encoded ONCE to DXT5!
     - tex[1]: lossless 512x512 BGRA8 from work/shared_art/sp_chara_{0..5}_t1.bin
"""

from __future__ import annotations

import argparse
import hashlib
import json
from pathlib import Path
import sys
import tempfile
import time
from typing import Dict, List, Optional, Tuple, Union

import numpy as np
from PIL import Image

SCRIPT_DIR = Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

try:
    from .common_constants import (
        DEFAULT_AI_PYTHON,
        DEFAULT_AI_UI_MODEL,
        DEFAULT_HD_UI_PAK,
        DEFAULT_PACKS_TW_DIR,
        DEFAULT_PC_TW_DIR,
        DEFAULT_PS2_TW_DIR,
        DEFAULT_PS3_TW_DIR,
        DEFAULT_SHARED_ART_DIR,
        DEFAULT_TEXCONV,
        DEFAULT_WORK_DIR,
        EXTRA_BIG5_CODES,
        PC_TW_ENTRY_COUNT,
        PS2_TW_ENTRY_COUNT,
        SHARED_ART_MH_WPNCARD,
        SHARED_ART_SP_CHARA_T0_FMT,
        SHARED_ART_SP_CHARA_T1_FMT,
        SHARED_ART_SP_WPNCARDS,
        SP_OFFICERS,
        VID_CHARA_UI_BASE,
    )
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
        gt1g_tex_info,
        lzp2_compress,
        lzp2_decompress,
        make_dds_dxt,
        make_pc_tex_hdr,
        open_ps3_linkdata_canonical,
        read_hdmod_sm5pak_entry,
        rgba_to_bgra,
        save_rgba_png,
        texconv_decode_to_rgba,
        texconv_encode_dxt,
        texconv_resize_rgba,
        upscale_rgba_batch_ai_or_lanczos,
        verify_portpak,
        write_portpak,
    )
    from .font_ext_tw import (
        SP_TW_TITLES,
        build_font_atlas_dxt5_11mips,
        render_title_sheet_rgba,
    )
    from .iso_source import VirtualSource
except ImportError:
    from common_constants import (
        DEFAULT_AI_PYTHON,
        DEFAULT_AI_UI_MODEL,
        DEFAULT_HD_UI_PAK,
        DEFAULT_PACKS_TW_DIR,
        DEFAULT_PC_TW_DIR,
        DEFAULT_PS2_TW_DIR,
        DEFAULT_PS3_TW_DIR,
        DEFAULT_SHARED_ART_DIR,
        DEFAULT_TEXCONV,
        DEFAULT_WORK_DIR,
        EXTRA_BIG5_CODES,
        PC_TW_ENTRY_COUNT,
        PS2_TW_ENTRY_COUNT,
        SHARED_ART_MH_WPNCARD,
        SHARED_ART_SP_CHARA_T0_FMT,
        SHARED_ART_SP_CHARA_T1_FMT,
        SHARED_ART_SP_WPNCARDS,
        SP_OFFICERS,
        VID_CHARA_UI_BASE,
    )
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
        gt1g_tex_info,
        lzp2_compress,
        lzp2_decompress,
        make_dds_dxt,
        make_pc_tex_hdr,
        open_ps3_linkdata_canonical,
        read_hdmod_sm5pak_entry,
        rgba_to_bgra,
        save_rgba_png,
        texconv_decode_to_rgba,
        texconv_encode_dxt,
        texconv_resize_rgba,
        upscale_rgba_batch_ai_or_lanczos,
        verify_portpak,
        write_portpak,
    )
    from font_ext_tw import (
        SP_TW_TITLES,
        build_font_atlas_dxt5_11mips,
        render_title_sheet_rgba,
    )
    from iso_source import VirtualSource


DEFAULT_OUT_PAK = DEFAULT_PACKS_TW_DIR / "ui_tw.portpak"
DEFAULT_MANIFEST = DEFAULT_PACKS_TW_DIR / "ui_tw_manifest.json"
DEFAULT_AI_CACHE = DEFAULT_WORK_DIR / "cache" / "tw_ui"
DEFAULT_CAMP_TEX45 = DEFAULT_WORK_DIR / "tw_camp_tex45.bin"
DEFAULT_STATION_TEX37 = DEFAULT_WORK_DIR / "tw_station_tex37.bin"

# Exact TW LINKDATA_T stock IDs
TW_VID_STATION_LZP = 5
TW_VID_FONT_LZP = 7
TW_VID_SNSEL_LZP = 30
TW_VID_CAMP_LZP = 39
TW_VID_BTL_BASE = 89      # TW[89 + bg] = ui/battle/btlNN_t.lzp
TW_VID_CHARA_BASE = 113   # TW[113 + cid] = ui/chara/charaNN_t.lzp

# Verified PS3 Empires CHT LINKDATA IDs for 2048x1024 DXT1 loadbg
PS3_LOADBG_FOR_BGROUP: Dict[int, int] = {
    24: 105,  # S23 Jiangdong
    25: 83,   # S24 Hebei
    26: 91,   # S25 Tongguan
    27: 96,   # S26 Ruxukou
}


def extract_ps3_loadbg_dxt1_from_arc(
    ps3_arc: Union[CanonicalPs3LinkData, Ps3LinkArchive], ps3_eid: int
) -> bytes:
    if isinstance(ps3_arc, CanonicalPs3LinkData):
        dec = ps3_arc.load(ps3_eid)
        if dec[:4] == b"LZP2":
            dec = lzp2_decompress(dec)
    else:
        dec = ps3_arc.read_entry(ps3_eid, decompress=True)
    tex_blobs, _ = extract_gt1g_textures(dec, big_endian=True)
    pix = tex_blobs[0][8 : 8 + 1048576]
    if len(pix) != 1048576:
        raise ValueError(f"PS3 #{ps3_eid} DXT1 pixel len {len(pix)} != 1048576")
    return pix


def build_preview_1024x512_from_loadbg(
    texconv: Path, tmp_dir: Path, tag: str, loadbg_dxt1: bytes
) -> bytes:
    w, h, rgba = texconv_decode_to_rgba(
        texconv, tmp_dir, f"bg_{tag}", make_dds_dxt(2048, 1024, "DXT1", loadbg_dxt1)
    )
    assert (w, h) == (2048, 1024)
    active = crop_rgba(rgba, 2048, 0, 0, 1280, 720)
    scaled = texconv_resize_rgba(texconv, tmp_dir, f"sc_{tag}", 1280, 720, active, 1024, 576)
    band = crop_rgba(scaled, 1024, 0, 80, 1024, 416)
    canvas = bytearray(1024 * 512 * 4)
    blit_rgba(canvas, 1024, 512, band, 1024, 416, 0, 0)
    dxt1 = texconv_encode_dxt(texconv, tmp_dir, f"pv_{tag}", 1024, 512, canvas, "DXT1")
    return make_pc_tex_hdr(0x06, 1024, 512, 1) + dxt1


def build_preview_and_loadbg_from_ps2_tim2(
    texconv: Path, tmp_dir: Path, tag: str, sw: int, sh: int, rgba: bytearray
) -> Tuple[bytes, bytes]:
    s_pv = texconv_resize_rgba(texconv, tmp_dir, f"ps2pv_{tag}", sw, sh, rgba, 1024, 542)
    band = crop_rgba(s_pv, 1024, 0, 63, 1024, 416)
    pv_canvas = bytearray(1024 * 512 * 4)
    blit_rgba(pv_canvas, 1024, 512, band, 1024, 416, 0, 0)
    pv_blob = make_pc_tex_hdr(0x06, 1024, 512, 1) + texconv_encode_dxt(
        texconv, tmp_dir, f"ps2pvenc_{tag}", 1024, 512, pv_canvas, "DXT1"
    )

    s_bg = texconv_resize_rgba(texconv, tmp_dir, f"ps2bg_{tag}", sw, sh, rgba, 1280, 720)
    bg_canvas = bytearray(2048 * 1024 * 4)
    blit_rgba(bg_canvas, 2048, 1024, s_bg, 1280, 720, 0, 0)
    bg_dxt1 = texconv_encode_dxt(texconv, tmp_dir, f"ps2bgenc_{tag}", 2048, 1024, bg_canvas, "DXT1")
    return pv_blob, bg_dxt1


def scale_ps2_faction_brush_to_328x112(
    texconv: Path, tmp_dir: Path, tag: str, sw: int, sh: int, rgba: bytearray
) -> bytearray:
    arr = np.frombuffer(rgba, dtype=np.uint8).reshape(sh, sw, 4)
    ys, xs = np.where(arr[:, :, 3] > 8)
    if len(xs) == 0:
        return bytearray(328 * 112 * 4)
    min_x, max_x = int(xs.min()), int(xs.max())
    min_y, max_y = int(ys.min()), int(ys.max())
    bw = max_x - min_x + 1
    bh = max_y - min_y + 1
    crop = crop_rgba(rgba, sw, min_x, min_y, bw, bh)
    scale = min(84.0 / bh, 306.0 / bw)
    dw = max(16, int(round(bw * scale)))
    dh = max(16, int(round(bh * scale)))
    rsz = texconv_resize_rgba(texconv, tmp_dir, f"fac_{tag}", bw, bh, crop, dw, dh)
    row = bytearray(328 * 112 * 4)
    blit_rgba(row, 328, 112, rsz, dw, dh, max(0, (328 - dw) // 2), max(0, (112 - dh) // 2))
    return row


def scale_ps2_title_to_392x64(
    texconv: Path, tmp_dir: Path, tag: str, sw: int, sh: int, rgba: bytearray
) -> bytearray:
    arr = np.frombuffer(rgba, dtype=np.uint8).reshape(sh, sw, 4)
    ys, xs = np.where(arr[:, :, 3] > 8)
    if len(xs) == 0:
        raise RuntimeError(f"Empty PS2 title {tag}")
    min_x, max_x = int(xs.min()), int(xs.max())
    min_y, max_y = int(ys.min()), int(ys.max())
    bw = max_x - min_x + 1
    bh = max_y - min_y + 1
    crop = crop_rgba(rgba, sw, min_x, min_y, bw, bh)
    scale = min(48.0 / bh, 360.0 / bw)
    dw = max(16, int(round(bw * scale)))
    dh = max(16, int(round(bh * scale)))
    rsz = texconv_resize_rgba(texconv, tmp_dir, f"btlt_{tag}", bw, bh, crop, dw, dh)
    strip = bytearray(392 * 64 * 4)
    blit_rgba(strip, 392, 64, rsz, dw, dh, 10, max(0, (64 - dh) // 2))
    return strip


def load_gt1g_tex_blob(path: Path, expected_fmt: Optional[int] = None, expected_dims: Optional[Tuple[int, int]] = None) -> bytes:
    raw = path.read_bytes()
    if len(raw) < 16:
        raise ValueError(f"Invalid GT1G texture blob {path} (len={len(raw)})")
    fmt, w, h, mips = gt1g_tex_info(raw)
    if expected_fmt is not None and fmt != expected_fmt:
        raise ValueError(f"{path.name}: unexpected fmt 0x{fmt:02X} != 0x{expected_fmt:02X}")
    if expected_dims is not None and (w, h) != expected_dims:
        raise ValueError(f"{path.name}: unexpected dims {(w, h)} != {expected_dims}")
    if mips == 1:
        if fmt == 0x01:
            exp_sz = 8 + w * h * 4
        elif fmt == 0x06:
            exp_sz = 8 + (w // 4) * (h // 4) * 8
        elif fmt == 0x08:
            exp_sz = 8 + (w // 4) * (h // 4) * 16
        else:
            exp_sz = None
        if exp_sz is not None and len(raw) != exp_sz:
            raise ValueError(f"{path.name}: unexpected byte size {len(raw)} != {exp_sz} ({w}x{h} fmt=0x{fmt:02X})")
    return raw


def build_station_nameplates_tex36(
    ps2_arc: Ps2LinkArchive,
    texconv: Path,
    tmp_dir: Path,
    cache_dir: Path,
    ai_python: Path,
    ai_model: Path,
    no_ai: bool = False,
    dump_dir: Optional[Path] = None,
) -> Tuple[bytes, str]:
    """Build TW[5] station_t.lzp tex[36] (1024x512 DXT5, 6 SP 'OO傳' nameplates from PS2 #18[17..22])."""
    ps2_18, _ = ps2_arc.read_entry(18, decompress=True)
    t18 = find_tim2_positions(ps2_18)
    assert len(t18) == 23, f"Expected 23 TIM2 in PS2 TW #18, got {len(t18)}"
    slot_names = [
        (17, "tw_plate17_caopi"),
        (18, "tw_plate18_zhanghe"),
        (19, "tw_plate19_lingtong"),
        (20, "tw_plate20_taishici"),
        (21, "tw_plate21_machao"),
        (22, "tw_plate22_yueying"),
    ]
    src_map: Dict[str, Tuple[int, int, bytes, int, int]] = {}
    for slot, key in slot_names:
        sw, sh, rgba = decode_tim2_rgba(ps2_18, t18[slot])
        assert (sw, sh) == (160, 56), f"PS2 #18[{slot}] unexpected {sw}x{sh}"
        src_map[key] = (sw, sh, bytes(rgba), 320, 112)

    upscaled, sr_mode = upscale_rgba_batch_ai_or_lanczos(
        src_map, cache_dir, texconv, tmp_dir, ai_python, ai_model, no_ai=no_ai
    )
    canvas = bytearray(1024 * 512 * 4)
    for idx, (_slot, key) in enumerate(slot_names):
        col = idx & 1
        row = idx >> 1
        blit_rgba(canvas, 1024, 512, upscaled[key], 320, 112, col * 320, row * 120 + 4)

    if dump_dir is not None:
        save_rgba_png(dump_dir / "tw_station_nameplates_tex36.png", 1024, 512, bytes(canvas))
    dxt5 = texconv_encode_dxt(texconv, tmp_dir, "station_tex36", 1024, 512, canvas, "DXT5")
    return make_pc_tex_hdr(0x08, 1024, 512, 1) + dxt5, sr_mode


def build_sp_chara_packs_tw(
    pc_arc: PcLinkArchive,
    shared_art_dir: Path,
    hd_ui_pak: Optional[Path],
    texconv: Path,
    tmp_dir: Path,
    cache_dir: Path,
    ai_python: Path,
    ai_model: Path,
    no_ai: bool = False,
    dump_dir: Optional[Path] = None,
) -> Tuple[Dict[int, bytes], List[dict]]:
    """Build VID 2100..2105 TW 2x HD charaXX_t.lzp with SINGLE-ENCODE DXT5 from work/shared_art/.

    Reads lossless 2048x2048 RGBA work/shared_art/sp_chara_{0..5}_t0.png (portrait + TW green/orange/blue
    weapon cards, y>=1440 cleared), composites the 2x HD TW defeated calligraphy strip (0,1440,656,224)
    from _hdmod (or stock TW PC #113+cid AI-2x fallback), encodes ONCE to DXT5, and pairs with lossless
    work/shared_art/sp_chara_{0..5}_t1.bin.
    """
    # Collect any officers needing PC stock fallback AI-2x upscale in a single batch
    pc_fallback_strips: Dict[str, Tuple[int, int, bytes, int, int]] = {}
    hd_strips: Dict[int, bytes] = {}
    has_hd_pak = hd_ui_pak is not None and hd_ui_pak.is_file()

    for o_idx, (cid, name, *_) in enumerate(SP_OFFICERS):
        stock_eid = TW_VID_CHARA_BASE + cid
        hd0 = read_hdmod_sm5pak_entry(hd_ui_pak, stock_eid, 0) if has_hd_pak else None
        if hd0 and hd0[0] == 2048 and hd0[1] == 2048 and hd0[2] == 1:
            bgra0 = np.frombuffer(hd0[3][: 2048 * 2048 * 4], dtype=np.uint8).reshape(2048, 2048, 4)
            strip_bgra = bgra0[1440:1664, 0:656, :]
            strip_rgba = strip_bgra[:, :, [2, 1, 0, 3]].copy()
            hd_strips[o_idx] = strip_rgba.tobytes()
        else:
            stock_gt1g = pc_arc.read_entry(stock_eid, decompress=True)
            stock_blobs, _ = extract_gt1g_textures(stock_gt1g, big_endian=False)
            w0, h0, r0 = texconv_decode_to_rgba(
                texconv, tmp_dir, f"tw_ch_fb_{name}", make_dds_dxt(1024, 1024, "DXT5", stock_blobs[0][8 : 8 + 1024 * 1024])
            )
            assert (w0, h0) == (1024, 1024)
            strip_1x = crop_rgba(r0, 1024, 0, 720, 328, 112)
            pc_fallback_strips[f"tw_killed_{name}"] = (328, 112, bytes(strip_1x), 656, 224)

    fb_upscaled: Dict[str, bytearray] = {}
    fb_sr_mode = "hdmod_lossless"
    if pc_fallback_strips:
        fb_upscaled, fb_sr_mode = upscale_rgba_batch_ai_or_lanczos(
            pc_fallback_strips, cache_dir, texconv, tmp_dir, ai_python, ai_model, no_ai=no_ai
        )

    chara_packs: Dict[int, bytes] = {}
    reports: List[dict] = []
    for o_idx, (cid, name, *_) in enumerate(SP_OFFICERS):
        vid = VID_CHARA_UI_BASE + o_idx
        t0_png = shared_art_dir / SHARED_ART_SP_CHARA_T0_FMT.format(idx=o_idx)
        t1_bin = shared_art_dir / SHARED_ART_SP_CHARA_T1_FMT.format(idx=o_idx)
        if not t0_png.exists() or not t1_bin.exists():
            raise FileNotFoundError(
                f"Missing shared_art for SP chara {name}: {t0_png} / {t1_bin}; run build_common_movesets.py first!"
            )

        with Image.open(t0_png) as im:
            im_rgba = im.convert("RGBA")
            if im_rgba.size != (2048, 2048):
                raise ValueError(f"{t0_png.name}: unexpected size {im_rgba.size}")
            t0_rgba = bytearray(im_rgba.tobytes())

        # Guarantee clean bottom strip, then composite 2x HD TW defeated calligraphy into (0, 1440, 656, 224)
        t0_rgba[1440 * 2048 * 4 :] = b"\x00" * ((2048 - 1440) * 2048 * 4)
        if o_idx in hd_strips:
            strip_2x = bytearray(hd_strips[o_idx])
            killed_src = "hdmod_2048_lossless"
        else:
            strip_2x = fb_upscaled[f"tw_killed_{name}"]
            killed_src = f"pc_stock_{fb_sr_mode}"
        blit_rgba(t0_rgba, 2048, 2048, strip_2x, 656, 224, 0, 1440)

        # Verify defeated calligraphy strip is non-empty
        s_arr = np.frombuffer(strip_2x, dtype=np.uint8).reshape(224, 656, 4)
        ink_px = int(np.count_nonzero(s_arr[:, :, 3] > 32))
        if ink_px < 1000:
            raise RuntimeError(f"TW VID {vid} ({name}) defeated calligraphy strip too sparse (ink_px={ink_px})")

        if dump_dir is not None and o_idx in (0, 1):
            save_rgba_png(dump_dir / f"tw_chara_{name}_killed_656x224.png", 656, 224, bytes(strip_2x))

        t0_dxt5 = texconv_encode_dxt(texconv, tmp_dir, f"tw_ch0_{name}", 2048, 2048, bytes(t0_rgba), "DXT5")
        t0_rec = make_pc_tex_hdr(0x08, 2048, 2048, 1) + t0_dxt5
        t1_rec = load_gt1g_tex_blob(t1_bin, expected_fmt=0x01, expected_dims=(512, 512))

        gt1g = build_gt1g_pc([t0_rec, t1_rec], [1, 1])
        lzp = lzp2_compress(gt1g)
        chara_packs[vid] = lzp
        reports.append({
            "vid": vid,
            "cid": cid,
            "name": name,
            "killed_src": killed_src,
            "killed_ink_px": ink_px,
            "card_order": "tw_green_orange_blue",
            "uncomp_bytes": len(gt1g),
            "lzp2_bytes": len(lzp),
        })
    return chara_packs, reports


def main() -> int:
    ap = argparse.ArgumentParser(description="Build Layer 2 TW ui_tw.portpak (22 entries, single-owner UI)")
    ap.add_argument("--pc-dir", type=Path, default=DEFAULT_PC_TW_DIR)
    ap.add_argument("--ps2-dir", type=Path, default=DEFAULT_PS2_TW_DIR, help="PS2 Special TW directory or .iso")
    ap.add_argument("--ps3-dir", type=Path, default=DEFAULT_PS3_TW_DIR, help="PS3 Empires directory or decrypted .iso")
    ap.add_argument("--shared-art-dir", type=Path, default=DEFAULT_SHARED_ART_DIR)
    ap.add_argument("--hd-ui-pak", type=Path, default=DEFAULT_HD_UI_PAK)
    ap.add_argument("--texconv", type=Path, default=DEFAULT_TEXCONV)
    ap.add_argument("--ai-python", type=Path, default=DEFAULT_AI_PYTHON)
    ap.add_argument("--ai-model", type=Path, default=DEFAULT_AI_UI_MODEL)
    ap.add_argument("--ai-cache", type=Path, default=DEFAULT_AI_CACHE)
    ap.add_argument("--font-file", type=Path, default=None, help="Optional private path to TW font file (OTF/TTF/TTC)")
    ap.add_argument("--font-face", type=str, default=None, help="Optional explicit GDI font face (e.g. Microsoft JhengHei)")
    ap.add_argument("--strict-font", action="store_true", help="Require 文鼎隸書DB (forbid automatic Windows font fallback)")
    ap.add_argument("--without-menghuo", action="store_true", help="2-ISO mode: omit Meng Huo station tex[37] and camp tex[52]")
    ap.add_argument("--no-ai", action="store_true", help="Disable CUDA AI SR (use Lanczos/Cubic fallback)")
    c45_grp = ap.add_mutually_exclusive_group()
    c45_grp.add_argument("--camp-tex45", type=Path, default=None, help="4096x2048 DXT1 gallery thumb blob (auto work/tw_camp_tex45.bin)")
    c45_grp.add_argument("--no-camp-tex45", action="store_true", help="Use 16x16 placeholder for camp_t tex[45]")
    st37_grp = ap.add_mutually_exclusive_group()
    st37_grp.add_argument("--station-tex37", type=Path, default=None, help="1024x512 DXT5 Meng Huo station blob (auto work/tw_station_tex37.bin)")
    st37_grp.add_argument("--no-station-tex37", action="store_true", help="Omit station_t tex[37] even if work/tw_station_tex37.bin exists")
    ap.add_argument("--out-pak", type=Path, default=DEFAULT_OUT_PAK)
    ap.add_argument("--manifest", type=Path, default=DEFAULT_MANIFEST)
    ap.add_argument("--dump-previews", type=Path, default=None)
    args = ap.parse_args()

    with_menghuo = not args.without_menghuo
    if not with_menghuo and args.station_tex37 is not None:
        raise ValueError("Cannot combine --without-menghuo with --station-tex37")

    t0 = time.perf_counter()
    if args.dump_previews:
        args.dump_previews.mkdir(parents=True, exist_ok=True)
    if not args.texconv.exists():
        raise FileNotFoundError(f"Missing texconv.exe: {args.texconv}")

    is_default_out = args.out_pak.resolve() == DEFAULT_OUT_PAK.resolve()

    # Resolve optional auto-preserved single-owner sub-slots (default output only)
    camp_tex45_path = args.camp_tex45
    if camp_tex45_path is None and (not args.no_camp_tex45) and is_default_out and DEFAULT_CAMP_TEX45.exists():
        camp_tex45_path = DEFAULT_CAMP_TEX45
    elif camp_tex45_path is not None and not camp_tex45_path.exists():
        raise FileNotFoundError(f"Requested --camp-tex45 not found: {camp_tex45_path}")

    station_tex37_path = args.station_tex37 if with_menghuo else None
    if (
        with_menghuo
        and station_tex37_path is None
        and (not args.no_station_tex37)
        and is_default_out
        and DEFAULT_STATION_TEX37.exists()
    ):
        station_tex37_path = DEFAULT_STATION_TEX37
    elif station_tex37_path is not None and not station_tex37_path.exists():
        raise FileNotFoundError(f"Requested --station-tex37 not found: {station_tex37_path}")

    pc_arc = PcLinkArchive(args.pc_dir, prefix="LINKDATA_T")
    ps2_vs = VirtualSource.from_any(args.ps2_dir).resolve_usrdir("ps2")
    ps2_arc = Ps2LinkArchive.from_source(ps2_vs, "LINKDATA")
    if ps2_arc.count != PS2_TW_ENTRY_COUNT:
        raise ValueError(
            f"Expected PS2 Special TW LINKDATA ({PS2_TW_ENTRY_COUNT} entries), got {ps2_arc.count} in {ps2_vs.display_name}"
        )
    with open_ps3_linkdata_canonical(args.ps3_dir) as ps3_ld:
        print(
            f"[UI-TW] Sources: PC LINKDATA_T={pc_arc.count} | PS2 TW={ps2_arc.count} | PS3={ps3_ld.region} "
            f"| Mode={'3-ISO full' if with_menghuo else '2-ISO base (0 MH)'}"
        )
        ps3_loadbgs = {bg: extract_ps3_loadbg_dxt1_from_arc(ps3_ld, eid) for bg, eid in PS3_LOADBG_FOR_BGROUP.items()}

    # Decode PS2 #26 stage titles, #30 faction brush calligraphy, #1446 Jieting preview
    ps2_26, _ = ps2_arc.read_entry(26, decompress=True)
    t26 = find_tim2_positions(ps2_26)
    ps2_titles = {bg: decode_tim2_rgba(ps2_26, t26[bg]) for bg in (24, 25, 26, 27, 28)}

    ps2_30, _ = ps2_arc.read_entry(30, decompress=True)
    t30 = find_tim2_positions(ps2_30)
    ps2_factions = {fid: decode_tim2_rgba(ps2_30, t30[46 + fid]) for fid in (12, 14, 17, 19)}

    ps2_1446, _ = ps2_arc.read_entry(1446, decompress=True)
    stage_408s = []
    for p in find_tim2_positions(ps2_1446):
        w, h, rgba = decode_tim2_rgba(ps2_1446, p)
        if (w, h) == (408, 216):
            stage_408s.append((w, h, rgba))
    assert len(stage_408s) == 24
    jieting_ps2_pv = stage_408s[23]

    stock_btl_bgs = [1, 2, 3, 5, 6, 9, 10, 12, 16, 18]
    pc_btl_cache: Dict[int, Tuple[List[bytes], List[int]]] = {}
    for bg in stock_btl_bgs:
        dec = pc_arc.read_entry(TW_VID_BTL_BASE + bg, decompress=True)
        pc_btl_cache[bg] = extract_gt1g_textures(dec, big_endian=False)

    pak_entries: Dict[int, bytes] = {}
    manifest_entries: List[dict] = []

    with tempfile.TemporaryDirectory(prefix="sm5_ui_tw_") as td:
        tmp = Path(td)

        # ------------------------------------------------------------------
        # 1. TW[7] ui/font_t.lzp (2 tex: verbatim tex[0] + pure-Python 110 Big5 DXT5 11-mip tex[1])
        # ------------------------------------------------------------------
        print("[UI-TW] Building TW[7] ui/font_t.lzp (110 Big5 glyphs via pure-Python GDI32 + NumPy)...")
        stock_font_gt1g = pc_arc.read_entry(TW_VID_FONT_LZP, decompress=True)
        font_blobs, font_meta = extract_gt1g_textures(stock_font_gt1g, big_endian=False)
        assert len(font_blobs) == 1
        font_dxt5, font_alpha, font_info = build_font_atlas_dxt5_11mips(
            EXTRA_BIG5_CODES,
            font_file=args.font_file,
            strict_font=args.strict_font,
            font_face=args.font_face,
        )
        if args.dump_previews is not None:
            pv_h = ((len(EXTRA_BIG5_CODES) + 15) // 16) * 64
            a_arr = np.frombuffer(font_alpha[: 1024 * pv_h], dtype=np.uint8).reshape(pv_h, 1024)
            inv = 255 - a_arr
            pv_rgba = np.stack([inv, inv, inv, np.full_like(inv, 255)], axis=-1)
            save_rgba_png(args.dump_previews / "tw_font_ext_tex1.png", 1024, pv_h, pv_rgba.tobytes())
        font_blobs.append(make_pc_tex_hdr(0x08, 1024, 1024, mips=11, trilinear=True) + font_dxt5)
        font_meta.append(font_meta[0])
        ext_font_gt1g = build_gt1g_pc(font_blobs, font_meta)
        ext_font_lzp = lzp2_compress(ext_font_gt1g)
        pak_entries[TW_VID_FONT_LZP] = ext_font_lzp
        manifest_entries.append({
            "vid": TW_VID_FONT_LZP,
            "name": "ui/font_t.lzp",
            "ntex": len(font_blobs),
            "ext_glyph_count": font_info["glyph_count"],
            "font_face": font_info["font_face"],
            "font_fallback": font_info["font_fallback"],
            "uncomp_bytes": len(ext_font_gt1g),
            "lzp2_bytes": len(ext_font_lzp),
        })
        print(
            f"  TW[7] font_t.lzp: 2 tex ({font_info['glyph_count']} Big5, face={font_info['font_face']}, 11 mips) "
            f"| LZP2={len(ext_font_lzp):,} B"
        )

        # ------------------------------------------------------------------
        # 2. TW[5] ui/station_t.lzp (35 stock + tex[35] titles + tex[36] 6 SP plates + opt tex[37] MH)
        # ------------------------------------------------------------------
        print("[UI-TW] Building TW[5] ui/station_t.lzp...")
        stock_st_gt1g = pc_arc.read_entry(TW_VID_STATION_LZP, decompress=True)
        st_blobs, st_meta = extract_gt1g_textures(stock_st_gt1g, big_endian=False)
        assert len(st_blobs) == 35

        st_title_rgba, st_w, st_h, _st_rows = render_title_sheet_rgba(
            "station",
            SP_TW_TITLES,
            font_file=args.font_file,
            strict_font=args.strict_font,
            font_face=args.font_face,
        )
        assert (st_w, st_h) == (1024, 512)
        if args.dump_previews is not None:
            save_rgba_png(args.dump_previews / "tw_station_tex35_titles.png", 1024, 512, st_title_rgba)
        st_t35_dxt5 = texconv_encode_dxt(args.texconv, tmp, "tw_st_t35", 1024, 512, st_title_rgba, "DXT5")
        st_blobs.append(make_pc_tex_hdr(0x08, 1024, 512, 1) + st_t35_dxt5)
        st_meta.append(st_meta[33])

        st_t36_blob, plate_sr_mode = build_station_nameplates_tex36(
            ps2_arc, args.texconv, tmp, args.ai_cache, args.ai_python, args.ai_model,
            no_ai=args.no_ai, dump_dir=args.dump_previews,
        )
        st_blobs.append(st_t36_blob)
        st_meta.append(st_meta[33])

        if station_tex37_path is not None:
            st_t37_blob = load_gt1g_tex_blob(station_tex37_path, expected_fmt=0x08, expected_dims=(1024, 512))
            st_blobs.append(st_t37_blob)
            st_meta.append(st_meta[33])

        ext_st_gt1g = build_gt1g_pc(st_blobs, st_meta)
        ext_st_lzp = lzp2_compress(ext_st_gt1g)
        pak_entries[TW_VID_STATION_LZP] = ext_st_lzp
        manifest_entries.append({
            "vid": TW_VID_STATION_LZP,
            "name": "ui/station_t.lzp",
            "ntex": len(st_blobs),
            "plate_sr_mode": plate_sr_mode,
            "has_station_tex37": station_tex37_path is not None,
            "uncomp_bytes": len(ext_st_gt1g),
            "lzp2_bytes": len(ext_st_lzp),
        })
        print(
            f"  TW[5] station_t.lzp: {len(st_blobs)} tex (plates={plate_sr_mode}, "
            f"tex37={'YES' if station_tex37_path else 'OMITTED'}) | LZP2={len(ext_st_lzp):,} B"
        )

        # ------------------------------------------------------------------
        # 3. TW[30] ui/snsel_t.lzp (24 stock + tex[24..28] previews + tex[29] BGRA8 titles)
        # ------------------------------------------------------------------
        print("[UI-TW] Building TW[30] ui/snsel_t.lzp (30 tex)...")
        stock_sn_gt1g = pc_arc.read_entry(TW_VID_SNSEL_LZP, decompress=True)
        sn_blobs, sn_meta = extract_gt1g_textures(stock_sn_gt1g, big_endian=False)
        assert len(sn_blobs) == 24
        for bg in (24, 25, 26, 27):
            sn_blobs.append(build_preview_1024x512_from_loadbg(args.texconv, tmp, f"bg{bg}", ps3_loadbgs[bg]))
            sn_meta.append(sn_meta[1])
        jt_pv_blob, jt_bg_dxt1 = build_preview_and_loadbg_from_ps2_tim2(args.texconv, tmp, "jt", *jieting_ps2_pv)
        sn_blobs.append(jt_pv_blob)
        sn_meta.append(sn_meta[1])

        sn_title_rgba, sn_w, sn_h, _sn_rows = render_title_sheet_rgba(
            "snsel",
            SP_TW_TITLES,
            font_file=args.font_file,
            strict_font=args.strict_font,
            font_face=args.font_face,
        )
        assert (sn_w, sn_h) == (512, 512)
        if args.dump_previews is not None:
            save_rgba_png(args.dump_previews / "tw_snsel_tex29_titles.png", 512, 512, sn_title_rgba)
        sn_blobs.append(make_pc_tex_hdr(0x01, 512, 512, 1) + rgba_to_bgra(sn_title_rgba))
        sn_meta.append(sn_meta[20])

        ext_sn_gt1g = build_gt1g_pc(sn_blobs, sn_meta)
        ext_sn_lzp = lzp2_compress(ext_sn_gt1g)
        pak_entries[TW_VID_SNSEL_LZP] = ext_sn_lzp
        manifest_entries.append({
            "vid": TW_VID_SNSEL_LZP,
            "name": "ui/snsel_t.lzp",
            "ntex": len(sn_blobs),
            "uncomp_bytes": len(ext_sn_gt1g),
            "lzp2_bytes": len(ext_sn_lzp),
        })
        print(f"  TW[30] snsel_t.lzp: {len(sn_blobs)} tex | LZP2={len(ext_sn_lzp):,} B")

        # ------------------------------------------------------------------
        # 4. TW[39] ui/camp_t.lzp (45 stock + tex[45] thumbs/placeholder + tex[46..51] SP [+ tex[52] MH])
        # ------------------------------------------------------------------
        expected_camp_ntex = 53 if with_menghuo else 52
        print(
            f"[UI-TW] Building TW[39] ui/camp_t.lzp ({expected_camp_ntex} tex, "
            f"lossless weapon cards from work/shared_art/)..."
        )
        stock_camp_gt1g = pc_arc.read_entry(TW_VID_CAMP_LZP, decompress=True)
        camp_blobs, camp_meta = extract_gt1g_textures(stock_camp_gt1g, big_endian=False)
        assert len(camp_blobs) == 45

        if camp_tex45_path is not None:
            t45_blob = load_gt1g_tex_blob(camp_tex45_path, expected_fmt=0x06, expected_dims=(4096, 2048))
            tex45_lbl = "4096x2048_dxt1_60thumbs"
        else:
            t45_blob = make_pc_tex_hdr(0x06, 16, 16, 1) + (b"\x00" * 128)
            tex45_lbl = "placeholder_16x16"
        camp_blobs.append(t45_blob)
        camp_meta.append(camp_meta[0])

        sp_cards_path = args.shared_art_dir / SHARED_ART_SP_WPNCARDS
        if not sp_cards_path.exists():
            raise FileNotFoundError(f"Missing {sp_cards_path}; run build_common_movesets.py first!")

        sp_card_blobs, _ = extract_gt1g_textures(sp_cards_path.read_bytes(), big_endian=False)
        if len(sp_card_blobs) != 6:
            raise ValueError(f"{sp_cards_path.name}: expected 6 weapon cards, got {len(sp_card_blobs)}")
        for idx_c, cb in enumerate(sp_card_blobs):
            f, cw, ch, _m = gt1g_tex_info(cb)
            if (f, cw, ch) != (0x08, 512, 1024):
                raise ValueError(f"{sp_cards_path.name}[{idx_c}]: unexpected {(f, cw, ch)}")
            camp_blobs.append(cb)
            camp_meta.append(camp_meta[0])

        if with_menghuo:
            mh_card_path = args.shared_art_dir / SHARED_ART_MH_WPNCARD
            if not mh_card_path.exists():
                raise FileNotFoundError(
                    f"Missing {mh_card_path}; run build_common_menghuo.py first (or pass --without-menghuo)!"
                )
            mh_card_blob = load_gt1g_tex_blob(mh_card_path, expected_fmt=0x08, expected_dims=(512, 1024))
            camp_blobs.append(mh_card_blob)
            camp_meta.append(camp_meta[0])

        assert len(camp_blobs) == expected_camp_ntex
        ext_camp_gt1g = build_gt1g_pc(camp_blobs, camp_meta)
        ext_camp_lzp = lzp2_compress(ext_camp_gt1g)
        pak_entries[TW_VID_CAMP_LZP] = ext_camp_lzp
        manifest_entries.append({
            "vid": TW_VID_CAMP_LZP,
            "name": "ui/camp_t.lzp",
            "ntex": len(camp_blobs),
            "tex45_mode": tex45_lbl,
            "has_mh_wpncard": with_menghuo,
            "uncomp_bytes": len(ext_camp_gt1g),
            "lzp2_bytes": len(ext_camp_lzp),
        })
        print(f"  TW[39] camp_t.lzp: {len(camp_blobs)} tex (tex45={tex45_lbl}) | LZP2={len(ext_camp_lzp):,} B")

        # ------------------------------------------------------------------
        # 5. VID 2240..2251 (5 new btl24..28_t + 7 reused-map Special TW overlays)
        # ------------------------------------------------------------------
        pc_btl_t1_rgba: Dict[int, bytearray] = {}
        for bg in stock_btl_bgs:
            t1_pix = pc_btl_cache[bg][0][1][8 : 8 + 262144]
            w, h, r = texconv_decode_to_rgba(
                args.texconv, tmp, f"pcbtl{bg}", make_dds_dxt(512, 512, "DXT5", t1_pix)
            )
            assert (w, h) == (512, 512)
            pc_btl_t1_rgba[bg] = r

        hd_fac_rows = {
            "caocao": crop_rgba(pc_btl_t1_rgba[2], 512, 0, 0, 328, 112),
            "allied": crop_rgba(pc_btl_t1_rgba[1], 512, 0, 0, 328, 112),
            "wu":     crop_rgba(pc_btl_t1_rgba[10], 512, 0, 0, 328, 112),
            "wei":    crop_rgba(pc_btl_t1_rgba[12], 512, 0, 0, 328, 112),
            "shu":    crop_rgba(pc_btl_t1_rgba[18], 512, 0, 112, 328, 112),
            "sunce":  crop_rgba(pc_btl_t1_rgba[3], 512, 0, 0, 328, 112),
        }
        ps2_fac_rows = {
            "liuyao":   scale_ps2_faction_brush_to_328x112(args.texconv, tmp, "liuyao",   *ps2_factions[19]),
            "yuanshao": scale_ps2_faction_brush_to_328x112(args.texconv, tmp, "yuanshao", *ps2_factions[12]),
            "liuzhang": scale_ps2_faction_brush_to_328x112(args.texconv, tmp, "liuzhang", *ps2_factions[14]),
            "caopi":    scale_ps2_faction_brush_to_328x112(args.texconv, tmp, "caopi",    *ps2_factions[17]),
        }

        print("[UI-TW] Building VID 2240..2244 (btl24..28_t.lzp) & VID 2245..2251 (7 reused-map overlays)...")
        new_btl_specs = [
            (2240, 24, "btl24_t.lzp", ps3_loadbgs[24], [ps2_fac_rows["liuyao"]] * 4),
            (2241, 25, "btl25_t.lzp", ps3_loadbgs[25], [hd_fac_rows["caocao"]] * 4),
            (2242, 26, "btl26_t.lzp", ps3_loadbgs[26], [hd_fac_rows["allied"]] * 4),
            (2243, 27, "btl27_t.lzp", ps3_loadbgs[27], [hd_fac_rows["wu"]] * 4),
            (2244, 28, "btl28_t.lzp", jt_bg_dxt1,      [hd_fac_rows["wei"], hd_fac_rows["shu"], hd_fac_rows["wei"], hd_fac_rows["shu"]]),
        ]
        btl_meta = pc_btl_cache[2][1]
        for vid, bg, fname, bg_dxt1, fac_rows in new_btl_specs:
            t0_blob = make_pc_tex_hdr(0x06, 2048, 1024, 1) + bg_dxt1
            t1_canvas = bytearray(512 * 512 * 4)
            for r_i in range(4):
                blit_rgba(t1_canvas, 512, 512, fac_rows[r_i], 328, 112, 0, r_i * 112)
            title_strip = scale_ps2_title_to_392x64(args.texconv, tmp, f"bg{bg}", *ps2_titles[bg])
            blit_rgba(t1_canvas, 512, 512, title_strip, 392, 64, 0, 448)
            if args.dump_previews is not None:
                save_rgba_png(args.dump_previews / f"tw_btl{bg}_tex1.png", 512, 512, bytes(t1_canvas))
            t1_dxt5 = texconv_encode_dxt(args.texconv, tmp, f"btl{bg}_t1", 512, 512, t1_canvas, "DXT5")
            t1_blob = make_pc_tex_hdr(0x08, 512, 512, 1) + t1_dxt5
            gt1g = build_gt1g_pc([t0_blob, t1_blob], btl_meta)
            lzp = lzp2_compress(gt1g)
            pak_entries[vid] = lzp
            manifest_entries.append({
                "vid": vid, "name": f"ui/battle/{fname}", "bgroup": bg,
                "uncomp_bytes": len(gt1g), "lzp2_bytes": len(lzp),
            })

        reused_specs = [
            (2245, 51,  5, 2, "scen51_guandu_ys",   ps2_fac_rows["yuanshao"]),
            (2246, 54,  9, 1, "scen54_chengdu_lz",  ps2_fac_rows["liuzhang"]),
            (2247, 55, 10, 3, "scen55_jingzhou_sh", hd_fac_rows["shu"]),
            (2248, 59,  6, 3, "scen59_xudu_wei",    hd_fac_rows["wei"]),
            (2249, 60, 16, 3, "scen60_shiting_cp",  ps2_fac_rows["caopi"]),
            (2250, 61, 18, 2, "scen61_wzy_cp",      ps2_fac_rows["caopi"]),
            (2251, 62,  2, 3, "scen62_xiapi_sc",    hd_fac_rows["sunce"]),
        ]
        for vid, scen_id, stock_bg, rank_row, tag, fac_rgba in reused_specs:
            t0_blob = pc_btl_cache[stock_bg][0][0]
            t1_canvas = bytearray(pc_btl_t1_rgba[stock_bg])
            blit_rgba(t1_canvas, 512, 512, bytearray(328 * 112 * 4), 328, 112, 0, rank_row * 112)
            blit_rgba(t1_canvas, 512, 512, fac_rgba, 328, 112, 0, rank_row * 112)
            t1_dxt5 = texconv_encode_dxt(args.texconv, tmp, f"r_{tag}", 512, 512, t1_canvas, "DXT5")
            t1_blob = make_pc_tex_hdr(0x08, 512, 512, 1) + t1_dxt5
            gt1g = build_gt1g_pc([t0_blob, t1_blob], pc_btl_cache[stock_bg][1])
            lzp = lzp2_compress(gt1g)
            pak_entries[vid] = lzp
            manifest_entries.append({
                "vid": vid, "name": f"ui/battle/{tag}_t.lzp", "scenario_id": scen_id,
                "stock_bgroup": stock_bg, "rank_row": rank_row,
                "uncomp_bytes": len(gt1g), "lzp2_bytes": len(lzp),
            })

        # ------------------------------------------------------------------
        # 6. VID 2100..2105 (6 SP charaXX_t.lzp — SINGLE-ENCODE DXT5 from work/shared_art/)
        # ------------------------------------------------------------------
        print("[UI-TW] Building VID 2100..2105 (6 SP charaXX_t.lzp, single-encode DXT5 from shared_art)...")
        chara_packs, chara_reports = build_sp_chara_packs_tw(
            pc_arc, args.shared_art_dir, args.hd_ui_pak, args.texconv, tmp,
            args.ai_cache, args.ai_python, args.ai_model, no_ai=args.no_ai, dump_dir=args.dump_previews,
        )
        pak_entries.update(chara_packs)
        manifest_entries.extend(chara_reports)
        for rep in chara_reports:
            print(
                f"  VID {rep['vid']} ({rep['name']:8s}): killed={rep['killed_src']} "
                f"(ink={rep['killed_ink_px']:,}) | LZP2={rep['lzp2_bytes']:,} B"
            )

    assert len(pak_entries) == 22, f"Expected 22 entries in ui_tw.portpak, got {len(pak_entries)}"
    args.out_pak.parent.mkdir(parents=True, exist_ok=True)
    write_portpak(args.out_pak, pak_entries, use_lz4=False, stock_count=PC_TW_ENTRY_COUNT)
    assert verify_portpak(args.out_pak, stock_count=PC_TW_ENTRY_COUNT) == len(pak_entries)
    pak_sha = hashlib.sha256(args.out_pak.read_bytes()).hexdigest()

    manifest = {
        "schema": "sm5mod_ui_tw_v1",
        "out_pak": str(args.out_pak),
        "out_pak_bytes": args.out_pak.stat().st_size,
        "out_pak_sha256": pak_sha,
        "menghuo_enabled": with_menghuo,
        "font_face": font_info["font_face"],
        "font_fallback": font_info["font_fallback"],
        "total_entries": len(pak_entries),
        "entries": manifest_entries,
        "elapsed_seconds": round(time.perf_counter() - t0, 2),
    }
    args.manifest.parent.mkdir(parents=True, exist_ok=True)
    args.manifest.write_text(json.dumps(manifest, indent=2, ensure_ascii=False), encoding="utf-8")
    print(
        f"\nOK: {args.out_pak.name} ({args.out_pak.stat().st_size / (1024 * 1024):.2f} MiB, "
        f"{len(pak_entries)} entries) built & verified in {manifest['elapsed_seconds']}s!"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
