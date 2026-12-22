#!/usr/bin/env python3
"""
build_ui_en.py - Phase 9C Offline UI Texture Pack Builder for English PC (DW6_WIN.exe)

Builds packs_en/ui_en.portpak (and packs_en/ui_en_manifest.json) as the SINGLE OWNER of
all shared EN UI texture archives:
  1. EN[5]  ui/station_e.lzp (41 tex in Batch 1; 42 tex when --station-tex41 is provided):
       - tex[0..38] : 100% bit-for-bit verbatim copy of stock EN PC EN[5]
       - tex[39]    : 1024x512 DXT5 (1x5 rows x 656x96) Special EN stage titles (Iwata New Reisho Pro matched to stock tex[35], fallback PS2 AI-SR)
       - tex[40]    : 1024x512 DXT5 (2x3 cells x 320x120) 6 SP Musou nameplates (PS2[18][17..22], AI-SR 2x)
       - tex[41]    : optional Phase 9F Meng Huo common UI atlas via --station-tex41
  2. EN[8]  ui/name_e.lzp (6 tex, all 1024x512 DXT5):
       - tex[1,2,3,5]: 100% bit-for-bit verbatim copy of stock EN PC EN[8]
       - tex[4] cell 331 (200, 64, 200, 32): lossless pixel copy of stock Yi Ji from tex[0] (200, 256, 200, 32)
       - tex[0] cell 41  (200, 256, 200, 32): "Meng Huo" (Iwata New Reisho Pro matched to stock EN[8])
       - tex[4] cells 326..330: "Hou Xuan", "Cheng Yi", "Cheng Yin", "Yang Qiu", "Liang Xing"
  3. EN[31] ui/snsel_e.lzp (30 tex: 24 stock verbatim + 6 appended):
       - tex[0..23] : 100% bit-for-bit verbatim copy of stock EN PC EN[31]
       - tex[24..27]: 1024x512 DXT1 (active 1024x416) stage previews from PS3 EU loadbg {730,708,716,721}
       - tex[28]    : 1024x512 DXT1 (active 1024x416) Jieting preview (AI-SR from PS2 EN #1446[23])
       - tex[29]    : 512x512 BGRA8 (1x5 rows x 512x80, aspect-calibrated for 392x40 quad) EN stage titles (Iwata New Reisho Pro matched to stock tex[20])
  4. EN[40] ui/camp_e.lzp (53 tex: 45 stock verbatim + 8 appended):
       - tex[0..44] : 100% bit-for-bit verbatim copy of stock EN PC EN[40]
       - tex[45]    : 16x16 DXT1 placeholder (or --camp-tex45 for Phase 9E 60 Gallery movie thumbnails)
       - tex[46..52]: 7x 512x1024 DXT5 artwork weapon cards (lossless copy from work/shared_art/)
  5. VID 2240..2244 (ui/battle/btl24..28_e.lzp, 3-texture EN GT1G):
       - tex[0]: 2048x1024 DXT1 loading/camp background (PS3 EU lossless / PS2 EN Jieting AI-SR)
       - tex[1]: 1024x64   DXT5 EN stage title banner (TeX Gyre Chorus / ITC Zapf Chancery matched to stock EN btl00..23_e, fallback PS2 AI-SR)
       - tex[2]: 512x512   DXT5 4 faction victory rows (512x112 each; EN PC HD + PS2[30] AI-SR)
  6. VID 2245..2251 (7 reused-map Special EN overlay btl packs, 3-texture EN GT1G):
       - tex[0], tex[1]: 100% bit-for-bit lossless copy from stock EN PC EN[90 + stock_bg]
       - tex[2]: stock EN PC 512x512 DXT5 with only the Special scenario's rank_row (512x112) updated
  7. VID 2100..2105 (6 SP officer EN 2x HD charaXX_e.lzp: Zhang He / Cao Pi / Taishi Ci /
     Ling Tong / Ma Chao / Yue Ying):
       - tex[0] (2048x2048 DXT5, SINGLE-ENCODE from lossless work/shared_art/sp_chara_{0..5}_t0.png):
         rotates the 3 weapon cards (512x336) from TW order (Green/Orange/Blue) to EN stock order
         (Orange/Blue/Green, matching DW6_WIN.exe 0x00713850..0x00713870), and composites 2x AI-SR
         official EN StageEnd killed calligraphy from stock EN[134,136,137,141,144,154] (0,720,392,112 -> 784x224)
       - tex[1] (512x512 BGRA8): 100% bit-for-bit lossless copy from work/shared_art/sp_chara_{0..5}_t1.bin

STRICT CONTRACT: EN[7] (ui/ascii.lzp) is NEVER overridden in ui_en.portpak. Zero _portmod dependency.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import sys
import tempfile
import time
from pathlib import Path
from typing import Dict, List, Optional, Tuple

import numpy as np
from PIL import Image, ImageDraw, ImageFilter, ImageFont

SCRIPT_DIR = Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

try:
    from .common_constants import (
        DEFAULT_AI_PYTHON,
        DEFAULT_AI_UI_MODEL as DEFAULT_AI_MODEL,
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
        SHARED_ART_MH_WPNCARD,
        SHARED_ART_SP_CHARA_T0_FMT,
        SHARED_ART_SP_CHARA_T1_FMT,
        SHARED_ART_SP_WPNCARDS,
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
        gt1g_tex_info,
        lzp2_compress,
        make_dds_dxt,
        make_pc_tex_hdr,
        open_ps3_linkdata_canonical,
        rgba_to_bgra,
        rotate_chara_weapon_cards_tw_to_en_2x,
        texconv_decode_to_rgba,
        texconv_encode_dxt,
        texconv_resize_rgba,
        tight_alpha_bbox,
        upscale_rgba_batch_ai_or_lanczos,
        verify_portpak,
        write_portpak,
    )
    from .iso_source import VirtualSource
except ImportError:
    from common_constants import (  # noqa: E402
        DEFAULT_AI_PYTHON,
        DEFAULT_AI_UI_MODEL as DEFAULT_AI_MODEL,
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
        SHARED_ART_MH_WPNCARD,
        SHARED_ART_SP_CHARA_T0_FMT,
        SHARED_ART_SP_CHARA_T1_FMT,
        SHARED_ART_SP_WPNCARDS,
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
        gt1g_tex_info,
        lzp2_compress,
        make_dds_dxt,
        make_pc_tex_hdr,
        open_ps3_linkdata_canonical,
        rgba_to_bgra,
        rotate_chara_weapon_cards_tw_to_en_2x,
        texconv_decode_to_rgba,
        texconv_encode_dxt,
        texconv_resize_rgba,
        tight_alpha_bbox,
        upscale_rgba_batch_ai_or_lanczos,
        verify_portpak,
        write_portpak,
    )
    from iso_source import VirtualSource  # noqa: E402

# Default paths (read-only sources; outputs strictly under _sm5mod/packs_en & _sm5mod/work)
WIN_FONTS_DIR = Path(os.environ.get("WINDIR", r"C:\Windows")) / "Fonts"
DEFAULT_AI_CACHE = DEFAULT_WORK_DIR / "cache" / "en_ui_sr"
DEFAULT_FONT_PATH = WIN_FONTS_DIR / "arialbd.ttf"
DEFAULT_OUT_PAK = DEFAULT_PACKS_EN_DIR / "ui_en.portpak"
DEFAULT_MANIFEST = DEFAULT_PACKS_EN_DIR / "ui_en_manifest.json"
DEFAULT_CAMP_TEX45 = DEFAULT_WORK_DIR / "en_camp_tex45.bin"
DEFAULT_STATION_TEX41 = DEFAULT_WORK_DIR / "en_station_tex41.bin"

# Official EN Special stage titles (matching SLUS_217.74 & content_i18n.c, bgroups 24..28)
SPECIAL_STAGE_TITLES_EN: List[Tuple[int, str]] = [
    (24, "Battle of Jiang Dong"),
    (25, "Struggle at He Bei"),
    (26, "Battle of Tong Gate"),
    (27, "Battle of Ru Xu Kou"),
    (28, "Battle of Jie Ting"),
]

# 6 SP officers whose charaXX_e.lzp (VID 2100..2105) must carry EN killed calligraphy & EN weapon card order
SP_CHARA_UI_EN_SPECS: List[Tuple[int, int, str]] = [
    (2100, 134, "chara20_zhanghe_e.lzp"),
    (2101, 136, "chara22_caopi_e.lzp"),
    (2102, 137, "chara23_taishici_e.lzp"),
    (2103, 141, "chara27_lingtong_e.lzp"),
    (2104, 144, "chara30_machao_e.lzp"),
    (2105, 154, "chara40_yueying_e.lzp"),
]


def find_reisho_font(explicit: Optional[Path] = None) -> Optional[Path]:
    """Locate official KOEI typeface (Iwata New Reisho Pro) if installed."""
    if explicit is not None:
        if not explicit.exists():
            raise FileNotFoundError(f"Missing --reisho-font file: {explicit}")
        return explicit
    cands: List[Path] = []
    local_app = os.environ.get("LOCALAPPDATA", "")
    if local_app:
        cands.append(Path(local_app) / r"Microsoft\Windows\Fonts\Iwata New Reisho Pro.otf")
        cands.append(Path(local_app) / r"Microsoft\Windows\Fonts\Iwata New Reisho Pro.ttf")
    cands.append(WIN_FONTS_DIR / "Iwata New Reisho Pro.otf")
    cands.append(WIN_FONTS_DIR / "Iwata New Reisho Pro.ttf")
    for p in cands:
        if p.exists():
            return p
    return None


def find_chorus_font(explicit: Optional[Path] = None) -> Optional[Path]:
    """Locate TeX Gyre Chorus (ITC Zapf Chancery) for EN battle title banners (btl24..28_e tex[1])."""
    if explicit is not None:
        if not explicit.exists():
            raise FileNotFoundError(f"Missing --chorus-font file: {explicit}")
        return explicit
    names = [
        "texgyrechorus-mediumitalic.otf",
        "texgyrechorus-mediumitalic.ttf",
        "TeXGyreChorus-MediumItalic.otf",
        "URWChanceryL-MediItal.otf",
        "URWChanceryL-MediItal.ttf",
    ]
    dirs: List[Path] = []
    local_app = os.environ.get("LOCALAPPDATA", "")
    if local_app:
        dirs.append(Path(local_app) / r"Microsoft\Windows\Fonts")
    dirs.append(WIN_FONTS_DIR)
    for d in dirs:
        for n in names:
            p = d / n
            if p.exists():
                return p
    return None

# EN PC LINKDATA_UK IDs (id >= 8 shifted +1 vs TW due to EN[8] ui/name_e.lzp)
EN_VID_STATION_LZP = 5
EN_VID_FORBIDDEN_ASCII = 7
EN_VID_NAME_LZP = 8
EN_VID_SNSEL_LZP = 31
EN_VID_CAMP_LZP = 40
EN_VID_BTL_BASE = 90  # EN[90..113] = ui/battle/btl00_e..btl23_e.lzp
VID_NEW_BTL_BASE = 2240  # 2240..2244 = btl24..28_e, 2245..2251 = 7 reused-map Special overlays

# Empirically SHA-256 verified PS3 Empires EU LINKDATA IDs for 2048x1024 DXT1 loadbg
PS3_EU_LOADBG_FOR_BGROUP: Dict[int, int] = {
    24: 730,  # Jiangdong
    25: 708,  # Hebei
    26: 716,  # Tongguan
    27: 721,  # Ruxukou
}

# EN[8] ui/name_e.lzp cell grid: page = id // 80, row = (id % 80) // 5, col = id % 5, cell = 200x32
NAME_E_NEW_OFFICERS: List[Tuple[int, str]] = [
    (41, "Meng Huo"),     # tex[0] (200, 256, 200, 32) - overwrites old Yi Ji after lossless copy to 331
    (326, "Hou Xuan"),    # tex[4] (200, 32,  200, 32)
    (327, "Cheng Yi"),    # tex[4] (400, 32,  200, 32)
    (328, "Cheng Yin"),   # tex[4] (600, 32,  200, 32)
    (329, "Yang Qiu"),    # tex[4] (800, 32,  200, 32)
    (330, "Liang Xing"),  # tex[4] (0,   64,  200, 32)
]
NAME_E_YI_JI_OLD_ID = 41
NAME_E_YI_JI_NEW_ID = 331  # tex[4] (200, 64, 200, 32)


def name_e_cell_rect(officer_id: int) -> Tuple[int, int, int, int, int]:
    page = officer_id // 80
    rem = officer_id % 80
    row = rem // 5
    col = rem % 5
    return page, col * 200, row * 32, 200, 32


def save_rgba_png(path: Path, w: int, h: int, rgba: bytes) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    Image.frombytes("RGBA", (w, h), bytes(rgba)).save(path)


def extract_ps3_loadbg_dxt1(ps3_arc: Ps3LinkArchive, ps3_eid: int) -> bytes:
    dec = ps3_arc.read_entry(ps3_eid, decompress=True)
    tex_blobs, _ = extract_gt1g_textures(dec, big_endian=True)
    pix = tex_blobs[0][8 : 8 + 1048576]
    if len(pix) != 1048576:
        raise ValueError(f"PS3 EU #{ps3_eid} DXT1 pixel len {len(pix)} != 1048576")
    return pix


def build_preview_1024x512_from_loadbg(
    texconv: Path, tmp_dir: Path, tag: str, loadbg_dxt1: bytes
) -> bytes:
    """Convert PS3 2048x1024 DXT1 loadbg (active 1280x720) -> PC 1024x512 DXT1 snsel preview (active 1024x416)."""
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


def _validate_gt1g_tex_blob(
    raw: bytes,
    label: str,
    expected_fmt: Optional[int] = None,
    expected_dims: Optional[Tuple[int, int]] = None,
    expected_mips: Optional[int] = 1,
) -> bytes:
    if len(raw) < 16:
        raise ValueError(f"GT1G texture blob too small: {label} (len={len(raw)})")
    fmt, w, h, mips = gt1g_tex_info(raw)
    if mips < 1:
        raise ValueError(f"{label}: invalid mips={mips}")
    if expected_mips is not None and mips != expected_mips:
        raise ValueError(f"{label}: unexpected mips={mips} != {expected_mips}")
    if expected_fmt is not None and fmt != expected_fmt:
        raise ValueError(f"{label}: unexpected fmt 0x{fmt:02X} != 0x{expected_fmt:02X}")
    if expected_dims is not None and (w, h) != expected_dims:
        raise ValueError(f"{label}: unexpected dims {(w, h)} != {expected_dims}")
    if fmt in (0x01, 0x06, 0x08):
        total_pix = 0
        mw, mh = w, h
        for _ in range(mips):
            if fmt == 0x01:
                total_pix += mw * mh * 4
            elif fmt == 0x06:
                total_pix += max(1, mw // 4) * max(1, mh // 4) * 8
            else:
                total_pix += max(1, mw // 4) * max(1, mh // 4) * 16
            mw = max(1, mw >> 1)
            mh = max(1, mh >> 1)
        exp_sz = 8 + total_pix
        if len(raw) != exp_sz:
            raise ValueError(f"{label}: unexpected byte size {len(raw)} != {exp_sz} ({w}x{h} mips={mips} fmt=0x{fmt:02X})")
    return raw


def load_optional_gt1g_tex_blob(
    asset_path: Path,
    texconv: Path,
    tmp_dir: Path,
    tag: str,
    default_fmt: int = 0x08,
    expected_dims: Optional[Tuple[int, int]] = None,
) -> bytes:
    """Load an optional Phase 9E/9F texture slot from either a raw .gt1tex blob or a PNG image."""
    if asset_path.suffix.lower() in (".png", ".tga", ".bmp"):
        with Image.open(asset_path) as im_src:
            im = im_src.convert("RGBA")
            w, h = im.size
            rgba = im.tobytes()
        if expected_dims is not None and (w, h) != expected_dims:
            raise ValueError(f"{asset_path.name}: unexpected image dims {(w, h)} != {expected_dims}")
        dxt_fmt = "DXT1" if default_fmt == 0x06 else "DXT5"
        pix = texconv_encode_dxt(texconv, tmp_dir, tag, w, h, rgba, dxt_fmt)
        return make_pc_tex_hdr(default_fmt, w, h, 1) + pix
    return _validate_gt1g_tex_blob(
        asset_path.read_bytes(),
        asset_path.name,
        expected_fmt=default_fmt,
        expected_dims=expected_dims,
    )


def render_reisho_stage_title_2x(
    text: str,
    font_path: Path,
    *,
    w_2x: int,
    h_2x: int,
    out_w: int,
    out_h: int,
    font_size_2x: int,
    x_2x: int,
    y_top_2x: int,
    top_rgb: Tuple[int, int, int],
    bot_rgb: Tuple[int, int, int],
    stroke_2x: float,
    glow_rgb: Tuple[int, int, int],
    glow_dilate_2x: int,
    glow_blur_2x: float,
    glow_alpha_gain: float,
    glow_alpha_cap: int,
    max_w_2x: int,
    ss: int = 2,
) -> bytearray:
    """Render an EN stage title in Iwata New Reisho Pro matching KOEI's stock snsel_e/station_e style.

    Renders at 2x stock proportions (with supersampled fractional stroke), applies the stock
    vertical ink gradient and outer glow, then resamples horizontally to the target UV slot
    (512x80 for snsel_e tex[29] -> 392x40 quad; 656x96 for station_e tex[39] -> 384x48 quad)
    so the on-screen aspect ratio matches stock 1:1.
    """
    W = w_2x * ss
    H = h_2x * ss
    font = ImageFont.truetype(str(font_path), int(round(font_size_2x * ss)))
    sw = int(round(stroke_2x * ss))

    probe_dr = ImageDraw.Draw(Image.new("L", (1, 1), 0))
    hb = probe_dr.textbbox((0, 0), "H", font=font, stroke_width=sw)
    h_top = hb[1]
    h_cap = max(1, hb[3] - hb[1])
    tb = probe_dr.textbbox((0, 0), text, font=font, stroke_width=sw)
    tw = tb[2] - tb[0]

    tmp_w = max(W, x_2x * ss + tw + 8 * ss)
    tmp = Image.new("L", (tmp_w, H), 0)
    dr = ImageDraw.Draw(tmp)
    draw_x = x_2x * ss - tb[0]
    draw_y = y_top_2x * ss - h_top
    dr.text((draw_x, draw_y), text, font=font, fill=255, stroke_width=sw, stroke_fill=255)

    if tw > max_w_2x * ss:
        crop = tmp.crop((x_2x * ss, 0, x_2x * ss + tw + 4 * ss, H))
        squeezed = crop.resize((max_w_2x * ss, H), Image.LANCZOS)
        mask_hi = Image.new("L", (W, H), 0)
        mask_hi.paste(squeezed, (x_2x * ss, 0))
    else:
        mask_hi = tmp.crop((0, 0, W, H))

    mask = mask_hi.resize((w_2x, h_2x), Image.LANCZOS) if ss > 1 else mask_hi
    m_arr = np.array(mask, dtype=np.float32) / 255.0

    g_img = mask.filter(ImageFilter.MaxFilter(glow_dilate_2x * 2 + 1)) if glow_dilate_2x > 0 else mask
    if glow_blur_2x > 0:
        g_img = g_img.filter(ImageFilter.GaussianBlur(radius=glow_blur_2x))
    g_alpha = np.clip(np.array(g_img, dtype=np.float32) * glow_alpha_gain, 0.0, float(glow_alpha_cap)) / 255.0

    yy = np.arange(h_2x, dtype=np.float32)[:, None]
    y0 = float(y_top_2x)
    y1 = float(y_top_2x + h_cap / ss)
    t = np.clip((yy - y0) / max(1.0, y1 - y0), 0.0, 1.0)
    core_r = top_rgb[0] * (1.0 - t) + bot_rgb[0] * t
    core_g = top_rgb[1] * (1.0 - t) + bot_rgb[1] * t
    core_b = top_rgb[2] * (1.0 - t) + bot_rgb[2] * t

    out_a = m_arr + g_alpha * (1.0 - m_arr)
    safe_a = np.where(out_a > 1e-6, out_a, 1.0)
    out_r = (core_r * m_arr + glow_rgb[0] * g_alpha * (1.0 - m_arr)) / safe_a
    out_g = (core_g * m_arr + glow_rgb[1] * g_alpha * (1.0 - m_arr)) / safe_a
    out_b = (core_b * m_arr + glow_rgb[2] * g_alpha * (1.0 - m_arr)) / safe_a

    rgba = np.zeros((h_2x, w_2x, 4), dtype=np.uint8)
    rgba[:, :, 0] = np.clip(np.round(out_r), 0, 255).astype(np.uint8)
    rgba[:, :, 1] = np.clip(np.round(out_g), 0, 255).astype(np.uint8)
    rgba[:, :, 2] = np.clip(np.round(out_b), 0, 255).astype(np.uint8)
    rgba[:, :, 3] = np.clip(np.round(out_a * 255.0), 0, 255).astype(np.uint8)

    im = Image.fromarray(rgba, "RGBA")
    if (out_w, out_h) != (w_2x, h_2x):
        im = im.resize((out_w, out_h), Image.LANCZOS)
    return bytearray(im.tobytes())


def render_name_e_cell(text: str, font_path: Path, is_reisho: bool = False) -> bytearray:
    """Render a 200x32 pure-white officer name matching stock EN[8] ui/name_e.lzp.
    When Iwata New Reisho Pro is available, matches stock EN[8] typeface, cap height (23px),
    0.25px faux-bold weight (1px at 4x), and stock alpha ceiling (~227) via 4x supersampling."""
    if is_reisho:
        W, H = 800, 128
        fs = 128
        sw = 1
        while fs >= 64:
            f = ImageFont.truetype(str(font_path), fs)
            tmp = Image.new("L", (W * 2, H), 0)
            dr = ImageDraw.Draw(tmp)
            hb = dr.textbbox((0, 0), "H", font=f, stroke_width=sw)
            tb = dr.textbbox((0, 0), text, font=f, stroke_width=sw)
            if (tb[2] - tb[0]) <= 776 and (tb[3] - tb[1]) <= 112:
                break
            fs -= 4
        mask_hi = Image.new("L", (W, H), 0)
        dr = ImageDraw.Draw(mask_hi)
        x = 12 - tb[0]
        y = 12 - hb[1]
        dr.text((x, y), text, font=f, fill=255, stroke_width=sw, stroke_fill=255)
        mask = mask_hi.resize((200, 32), Image.LANCZOS)
        a_arr = np.clip(np.round(np.array(mask, dtype=np.float32) * (227.0 / 255.0)), 0, 255).astype(np.uint8)
        rgba = np.zeros((32, 200, 4), dtype=np.uint8)
        rgba[:, :, 0] = 255
        rgba[:, :, 1] = 255
        rgba[:, :, 2] = 255
        rgba[:, :, 3] = a_arr
        return bytearray(rgba.tobytes())

    cell = Image.new("RGBA", (200, 32), (255, 255, 255, 0))
    draw = ImageDraw.Draw(cell)
    font_size = 24
    while font_size >= 14:
        font = ImageFont.truetype(str(font_path), font_size)
        bbox = draw.textbbox((0, 0), text, font=font)
        tw = bbox[2] - bbox[0]
        th = bbox[3] - bbox[1]
        if tw <= 194 and th <= 26:
            break
        font_size -= 1
    # Anchor to stock Yi Ji / Xiahou Dun visual metrics: x=2, top ink y=3..4
    x = 2 - bbox[0]
    y = max(1, (28 - th) // 2 - bbox[1] + 1)
    draw.text((x, y), text, font=font, fill=(255, 255, 255, 255))
    return bytearray(cell.tobytes())


def place_faction_row_512x112(upscaled_rgba: bytearray, dw: int, dh: int) -> bytearray:
    """Place an upscaled PS2 EN faction banner into a 512x112 EN btl tex[2] row.
    Stock EN btl02_e row 0 ('Cao Cao's Forces') occupies x=[6..386] (centered in 392px);
    we center within 392px when dw <= 384, or within 512px otherwise."""
    row = bytearray(512 * 112 * 4)
    if dw <= 384:
        dx = max(6, (392 - dw) // 2)
    else:
        dx = max(0, (512 - dw) // 2)
    dy = max(0, (112 - dh) // 2)
    blit_rgba(row, 512, 112, upscaled_rgba, dw, dh, dx, dy)
    return row


def render_chorus_btl_title_1024x64(
    text: str,
    font_path: Path,
    *,
    base_size: float = 53.0,
    stroke: float = 0.60,
    faux_bold_x: float = 1.15,
    base_hscale: float = 1.21,
    shear_right: float = 0.06,
    tracking: float = 1.8,
    space_extra: float = 3.5,
    x0: float = 8.5,
    y_base: float = 44.0,
    max_ink_w: float = 650.0,
    ss: int = 4,
) -> bytearray:
    """Render a 1024x64 EN battle title banner using TeX Gyre Chorus (ITC Zapf Chancery)
    calibrated pixel-for-pixel to stock EN PC btl00..23_e.lzp tex[1].

    Matches stock metrics measured across all 24 stock EN PC banners:
      - Fixed baseline y=42..43, left anchor x=8..9, width <= 650px (3-tier vertical sizing 53/51/47)
      - Directional horizontal faux-bold (preserves crisp thin serifs without vertical bloat)
      - Linear vertical ink gradient: top RGB(49, 40, 33) -> bottom RGB(49, 49, 74)
      - Tight soft outer glow: RGB(222, 221, 222), MaxFilter(3) + Blur(2.6) * 2.1 capped at 205/255
    """
    label = text.upper()

    def measure_natural_w(sz: float) -> Tuple[float, int]:
        f = ImageFont.truetype(str(font_path), int(round(sz * ss)))
        sw = int(round(stroke * ss))
        dr0 = ImageDraw.Draw(Image.new("L", (1, 1), 0))
        cx = 0.0
        max_r = 0.0
        min_l = 1e9
        for ch in label:
            bb = dr0.textbbox((cx, 0), ch, font=f, stroke_width=sw)
            if bb[2] > bb[0]:
                min_l = min(min_l, float(bb[0]))
                max_r = max(max_r, float(bb[2]))
            cx += dr0.textlength(ch, font=f) + tracking * ss + (space_extra * ss if ch == " " else 0.0)
        eb = dr0.textbbox((0, 0), "E", font=f, stroke_width=sw)
        return (max_r - min_l) / ss + faux_bold_x, eb[3]

    nat_w_base, _ = measure_natural_w(base_size)
    est_w = nat_w_base * base_hscale
    if est_w <= 675.0:
        sz = base_size
    elif est_w <= 795.0:
        sz = 51.0
    else:
        sz = 47.0

    nat_w, eb_bot = measure_natural_w(sz)
    hscale = min(base_hscale, max_ink_w / max(1.0, nat_w))

    f = ImageFont.truetype(str(font_path), int(round(sz * ss)))
    sw = int(round(stroke * ss))
    tmp_w = int(round((nat_w + 160.0) * ss))
    tmp_h = 80 * ss
    tmp = Image.new("L", (tmp_w, tmp_h), 0)
    dr = ImageDraw.Draw(tmp)
    pad_x = 60.0 * ss
    cy = y_base * ss - eb_bot

    fb_px = max(0, int(round(faux_bold_x * ss)))
    for dx_fb in range(0, fb_px + 1):
        cx = pad_x + dx_fb
        for ch in label:
            dr.text((cx, cy), ch, font=f, fill=255, stroke_width=sw, stroke_fill=255)
            cx += dr.textlength(ch, font=f) + tracking * ss + (space_extra * ss if ch == " " else 0.0)

    out_w_hi = max(1024 * ss, int(round((tmp_w + 80 * ss) * hscale)))
    a = 1.0 / hscale
    b = shear_right / hscale
    c = -(shear_right * y_base * ss) / hscale
    xformed = tmp.transform((out_w_hi, 64 * ss), Image.AFFINE, (a, b, c, 0.0, 1.0, 0.0), resample=Image.BICUBIC)

    bbox = xformed.getbbox()
    assert bbox is not None, f"Empty rendered Chorus banner for '{text}'"
    ink_l, ink_t, ink_r, ink_b = bbox
    min_top_hi = int(round(7.5 * ss))
    max_bot_hi = int(round(56.0 * ss))
    dy_hi = 0
    if ink_t < min_top_hi:
        dy_hi = min(min_top_hi - ink_t, max(0, max_bot_hi - ink_b))
    elif ink_b > max_bot_hi:
        dy_hi = -min(ink_b - max_bot_hi, max(0, ink_t - min_top_hi))

    crop_x = xformed.crop((ink_l, 0, ink_r, 64 * ss))
    max_w_hi = int(round(max_ink_w * ss))
    if crop_x.width > max_w_hi:
        crop_x = crop_x.resize((max_w_hi, 64 * ss), Image.LANCZOS)

    canvas_hi = Image.new("L", (1024 * ss, 64 * ss), 0)
    canvas_hi.paste(crop_x, (int(round(x0 * ss)), dy_hi))
    mask = canvas_hi.resize((1024, 64), Image.LANCZOS)
    m_arr = np.array(mask, dtype=np.float32) / 255.0

    # KOEI stock outer glow: MaxFilter(3) + GaussianBlur(2.6) * 2.1, capped at 205/255, RGB(222,221,222)
    g_img = mask.filter(ImageFilter.MaxFilter(3)).filter(ImageFilter.GaussianBlur(radius=2.6))
    g_a = np.clip(np.array(g_img, dtype=np.float32) * 2.1, 0.0, 205.0) / 255.0

    # KOEI stock vertical ink gradient: top RGB(49,40,33) -> bottom RGB(49,49,74)
    yy = np.arange(64, dtype=np.float32)[:, None]
    y_top = 10.0 + (base_size - sz) * 0.65
    t = np.clip((yy - y_top) / max(1.0, 42.5 - y_top), 0.0, 1.0)
    cr = 49.0 * (1.0 - t) + 49.0 * t
    cg = 40.0 * (1.0 - t) + 49.0 * t
    cb = 33.0 * (1.0 - t) + 74.0 * t

    out_a = m_arr + g_a * (1.0 - m_arr)
    safe_a = np.where(out_a > 1e-6, out_a, 1.0)
    out_r = (cr * m_arr + 222.0 * g_a * (1.0 - m_arr)) / safe_a
    out_g = (cg * m_arr + 221.0 * g_a * (1.0 - m_arr)) / safe_a
    out_b = (cb * m_arr + 222.0 * g_a * (1.0 - m_arr)) / safe_a

    res = np.zeros((64, 1024, 4), dtype=np.uint8)
    res[:, :, 0] = np.clip(np.round(out_r), 0, 255).astype(np.uint8)
    res[:, :, 1] = np.clip(np.round(out_g), 0, 255).astype(np.uint8)
    res[:, :, 2] = np.clip(np.round(out_b), 0, 255).astype(np.uint8)
    res[:, :, 3] = np.clip(np.round(out_a * 255.0), 0, 255).astype(np.uint8)
    return bytearray(res.tobytes())


def build_btl_title_1024x64_ps2_fallback(upscaled_rgba: bytearray, dw: int, dh: int) -> bytearray:
    """Fallback when TeX Gyre Chorus is absent (--no-chorus): place proportionally scaled
    PS2[26] ink core (no vertical squash) into 1024x64 with KOEI vertical gradient and
    stock RGB(222,221,222) outer glow (zero top/bottom clip)."""
    src = Image.frombytes("RGBA", (dw, dh), bytes(upscaled_rgba))
    arr_s = np.array(src, dtype=np.float32)
    a_s = arr_s[:, :, 3] / 255.0
    lum_s = (arr_s[:, :, 0] + arr_s[:, :, 1] + arr_s[:, :, 2]) / 3.0
    core_m = np.clip((165.0 - lum_s) / 75.0, 0.0, 1.0) * a_s

    # Align dense glyph body bottom to stock baseline y=42..43 (verify_packs.py: 41 <= b_bot <= 44)
    # while keeping top/bottom glow margin (ink_t + dy >= 5, ink_b + dy <= 55).
    ys, xs = np.where(core_m >= 0.35)
    if len(ys):
        ink_t, ink_b = int(ys.min()), int(ys.max())
        ink_l = int(xs.min())
        rc = (core_m >= 0.70).sum(axis=1)
        if rc.max() > 0:
            body = np.where(rc >= 0.35 * rc.max())[0]
            target_dy = 43 - int(body[-1])
        else:
            target_dy = int(round(30.0 - (ink_t + ink_b) / 2.0))
        dy = max(6 - ink_t, min(55 - ink_b, target_dy))
        dx = max(0, 9 - ink_l)
    else:
        dx, dy = 8, max(2, (64 - dh) // 2)

    mask_arr = np.zeros((64, 1024), dtype=np.float32)
    sy0 = max(0, -dy)
    ty0 = max(0, dy)
    h_cp = min(dh - sy0, 64 - ty0)
    sx0 = max(0, -dx)
    tx0 = max(0, dx)
    w_cp = min(dw - sx0, 1024 - tx0)
    if h_cp > 0 and w_cp > 0:
        mask_arr[ty0 : ty0 + h_cp, tx0 : tx0 + w_cp] = core_m[sy0 : sy0 + h_cp, sx0 : sx0 + w_cp]

    mask_img = Image.fromarray(np.clip(np.round(mask_arr * 255.0), 0, 255).astype(np.uint8), "L")
    g_img = mask_img.filter(ImageFilter.MaxFilter(3)).filter(ImageFilter.GaussianBlur(radius=2.6))
    g_a = np.clip(np.array(g_img, dtype=np.float32) * 2.1, 0.0, 205.0) / 255.0

    yy = np.arange(64, dtype=np.float32)[:, None]
    t = np.clip((yy - 10.0) / 32.5, 0.0, 1.0)
    cr = 49.0 * (1.0 - t) + 49.0 * t
    cg = 40.0 * (1.0 - t) + 49.0 * t
    cb = 33.0 * (1.0 - t) + 74.0 * t

    out_a = mask_arr + g_a * (1.0 - mask_arr)
    safe_a = np.where(out_a > 1e-6, out_a, 1.0)
    out_r = (cr * mask_arr + 222.0 * g_a * (1.0 - mask_arr)) / safe_a
    out_g = (cg * mask_arr + 221.0 * g_a * (1.0 - mask_arr)) / safe_a
    out_b = (cb * mask_arr + 222.0 * g_a * (1.0 - mask_arr)) / safe_a

    res = np.zeros((64, 1024, 4), dtype=np.uint8)
    res[:, :, 0] = np.clip(np.round(out_r), 0, 255).astype(np.uint8)
    res[:, :, 1] = np.clip(np.round(out_g), 0, 255).astype(np.uint8)
    res[:, :, 2] = np.clip(np.round(out_b), 0, 255).astype(np.uint8)
    res[:, :, 3] = np.clip(np.round(out_a * 255.0), 0, 255).astype(np.uint8)
    return bytearray(res.tobytes())


def main() -> int:
    ap = argparse.ArgumentParser(description="Build Layer 2 EN UI texture pack (ui_en.portpak, 22 entries)")
    ap.add_argument("--pc-dir", type=Path, default=DEFAULT_PC_DIR)
    ap.add_argument("--ps2-dir", type=Path, default=DEFAULT_PS2_DIR, help="PS2 Special EN directory or .iso")
    ap.add_argument("--ps3-dir", type=Path, default=DEFAULT_PS3_DIR, help="PS3 Empires EU directory or decrypted .iso")
    ap.add_argument("--shared-art-dir", type=Path, default=DEFAULT_SHARED_ART_DIR)
    ap.add_argument("--texconv", type=Path, default=DEFAULT_TEXCONV)
    ap.add_argument("--ai-python", type=Path, default=DEFAULT_AI_PYTHON)
    ap.add_argument("--ai-model", type=Path, default=DEFAULT_AI_MODEL)
    ap.add_argument("--ai-cache", type=Path, default=DEFAULT_AI_CACHE)
    ap.add_argument("--font-path", type=Path, default=DEFAULT_FONT_PATH)
    ap.add_argument("--reisho-font", type=Path, default=None, help="Path to Iwata New Reisho Pro.otf (auto-detected)")
    ap.add_argument("--no-reisho", action="store_true", help="Disable Iwata New Reisho Pro (force PS2/Arial fallback)")
    ap.add_argument("--chorus-font", type=Path, default=None, help="Path to texgyrechorus-mediumitalic.otf (auto-detected)")
    ap.add_argument("--no-chorus", action="store_true", help="Disable TeX Gyre Chorus for btl tex[1] (force PS2 AI-SR fallback)")
    ap.add_argument("--without-menghuo", action="store_true", help="2-ISO mode: keep name_e tex[0] verbatim, station=41, camp=52")
    ap.add_argument("--no-ai", action="store_true", help="Disable AI 4x->target upscale (use Lanczos fallback)")
    st41_grp = ap.add_mutually_exclusive_group()
    st41_grp.add_argument("--station-tex41", type=Path, default=None, help="Optional Phase 9F Meng Huo station tex[41]")
    st41_grp.add_argument("--no-station-tex41", action="store_true", help="Do not auto-preserve work/en_station_tex41.bin")
    c45_grp = ap.add_mutually_exclusive_group()
    c45_grp.add_argument("--camp-tex45", type=Path, default=None, help="Optional Phase 9E 60 Gallery thumbnails camp tex[45]")
    c45_grp.add_argument("--no-camp-tex45", action="store_true", help="Do not auto-preserve work/en_camp_tex45.bin")
    ap.add_argument("--out-pak", type=Path, default=DEFAULT_OUT_PAK)
    ap.add_argument("--manifest", type=Path, default=DEFAULT_MANIFEST)
    ap.add_argument("--dump-previews", type=Path, default=None, help="Optional dir to dump verification PNGs")
    args = ap.parse_args()

    with_menghuo = not args.without_menghuo
    if not with_menghuo and args.station_tex41 is not None:
        raise ValueError("Cannot combine --without-menghuo with --station-tex41")

    t0 = time.perf_counter()
    if not args.texconv.exists():
        raise FileNotFoundError(f"Missing texconv.exe: {args.texconv}")
    if not args.font_path.exists():
        raise FileNotFoundError(f"Missing font file for name_e.lzp: {args.font_path}")
    if not args.shared_art_dir.is_dir():
        raise FileNotFoundError(
            f"Missing shared_art directory: {args.shared_art_dir}; "
            f"run build_common_movesets.py first!"
        )

    # Resolve optional Batch 2/3 single-owner slots (auto-preserve existing work/ blobs on default output)
    station_tex41_path = args.station_tex41 if with_menghuo else None
    if station_tex41_path is not None and not station_tex41_path.exists():
        raise FileNotFoundError(f"Missing --station-tex41 file: {station_tex41_path}")
    if (
        with_menghuo
        and station_tex41_path is None
        and (not args.no_station_tex41)
        and args.out_pak.resolve() == DEFAULT_OUT_PAK.resolve()
        and DEFAULT_STATION_TEX41.exists()
    ):
        station_tex41_path = DEFAULT_STATION_TEX41
        print(f"[UI-EN] Auto-preserving {station_tex41_path.name} for EN[5] tex[41]")

    camp_tex45_path = args.camp_tex45
    if camp_tex45_path is not None and not camp_tex45_path.exists():
        raise FileNotFoundError(f"Missing --camp-tex45 file: {camp_tex45_path}")
    if (
        camp_tex45_path is None
        and (not args.no_camp_tex45)
        and args.out_pak.resolve() == DEFAULT_OUT_PAK.resolve()
        and DEFAULT_CAMP_TEX45.exists()
    ):
        camp_tex45_path = DEFAULT_CAMP_TEX45
        print(f"[UI-EN] Auto-preserving {camp_tex45_path.name} for EN[40] tex[45]")

    reisho_font = None if args.no_reisho else find_reisho_font(args.reisho_font)
    chorus_font = None if args.no_chorus else find_chorus_font(args.chorus_font)
    title_font_mode = f"reisho ({reisho_font.name})" if reisho_font else "ps2-aisr-fallback"
    btl_title_font_mode = f"chorus ({chorus_font.name})" if chorus_font else "ps2-aisr-fallback"
    name_font_path = reisho_font if reisho_font else args.font_path
    name_is_reisho = reisho_font is not None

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

    print(
        f"[UI-EN] Sources: PC LINKDATA_UK={pc_arc.count} | PS2 EN={ps2_arc.count} | PS3 EU={ps3_arc.count} | "
        f"Mode={'3-ISO full' if with_menghuo else '2-ISO base (0 MH)'} | "
        f"TitleFont={title_font_mode} | BtlTitleFont={btl_title_font_mode}"
    )

    # ------------------------------------------------------------------
    # 1. Decode PS2 EN TIM2 sources:
    #    - PS2[26][24..28]: 5 EN Special stage titles (296x32)
    #    - PS2[18][17..22]: 6 EN SP Musou nameplates (160x56)
    #    - PS2[30][46+fac]: 4 EN faction banners (200x56: 12=Yuan Shao, 14=Liu Zhang, 17=Cao Pi, 19=Liu Yong)
    #    - PS2[1446][23]  : Jieting stage preview (408x216)
    # ------------------------------------------------------------------
    ps2_26, _ = ps2_arc.read_entry(26, decompress=True)
    t26 = find_tim2_positions(ps2_26)
    assert len(t26) >= 29, f"Expected >=29 TIM2 in PS2 EN #26, got {len(t26)}"
    ps2_titles: Dict[int, Tuple[int, int, bytearray]] = {}
    for bg in [24, 25, 26, 27, 28]:
        w, h, rgba = decode_tim2_rgba(ps2_26, t26[bg])
        assert (w, h) == (296, 32), f"PS2 EN #26[{bg}] unexpected {w}x{h}"
        ps2_titles[bg] = (w, h, rgba)

    ps2_18, _ = ps2_arc.read_entry(18, decompress=True)
    t18 = find_tim2_positions(ps2_18)
    assert len(t18) == 23, f"Expected 23 TIM2 in PS2 EN #18, got {len(t18)}"
    ps2_plates: Dict[int, Tuple[int, int, bytearray]] = {}
    plate_keys = [
        (17, "plate17_caopi"),
        (18, "plate18_zhanghe"),
        (19, "plate19_lingtong"),
        (20, "plate20_taishici"),
        (21, "plate21_machao"),
        (22, "plate22_yueying"),
    ]
    for slot, _key in plate_keys:
        w, h, rgba = decode_tim2_rgba(ps2_18, t18[slot])
        assert (w, h) == (160, 56), f"PS2 EN #18[{slot}] unexpected {w}x{h}"
        ps2_plates[slot] = (w, h, rgba)

    ps2_30, _ = ps2_arc.read_entry(30, decompress=True)
    t30 = find_tim2_positions(ps2_30)
    assert len(t30) == 73, f"Expected 73 TIM2 in PS2 EN #30, got {len(t30)}"
    ps2_fac_specs = [
        (12, "yuanshao"),
        (14, "liuzhang"),
        (17, "caopi"),
        (19, "liuyong"),
    ]
    ps2_factions_cropped: Dict[str, Tuple[int, int, bytes, int, int]] = {}
    for fac_id, fkey in ps2_fac_specs:
        sw, sh, rgba = decode_tim2_rgba(ps2_30, t30[46 + fac_id])
        bb = tight_alpha_bbox(rgba, sw, sh, thresh=8)
        assert bb is not None, f"Empty PS2 EN #30[{46 + fac_id}] faction texture"
        bx, by, bw, bh = bb
        crop = crop_rgba(rgba, sw, bx, by, bw, bh)
        # Scale proportionally to match EN PC btl faction height (~84px), cap width at 460px
        scale = min(84.0 / bh, 460.0 / bw)
        dw = max(16, int(round(bw * scale)))
        dh = max(16, int(round(bh * scale)))
        ps2_factions_cropped[fkey] = (bw, bh, bytes(crop), dw, dh)

    ps2_1446, _ = ps2_arc.read_entry(1446, decompress=True)
    t1446 = find_tim2_positions(ps2_1446)
    stage_408s = []
    for p in t1446:
        w, h, rgba = decode_tim2_rgba(ps2_1446, p)
        if (w, h) == (408, 216):
            stage_408s.append((w, h, rgba))
    assert len(stage_408s) == 24, f"Expected 24 408x216 previews in PS2 EN #1446, got {len(stage_408s)}"
    jt_w, jt_h, jt_rgba = stage_408s[23]

    # ------------------------------------------------------------------
    # 2. Extract PS3 EU native HD loadbg DXT1 for stages 24..27
    # ------------------------------------------------------------------
    ps3_loadbgs: Dict[int, bytes] = {}
    for bg, ps3_eid in PS3_EU_LOADBG_FOR_BGROUP.items():
        ps3_loadbgs[bg] = extract_ps3_loadbg_dxt1(ps3_arc, ps3_eid)

    # ------------------------------------------------------------------
    # 3. Prepare single batched AI-SR map for all PS2 EN assets
    # ------------------------------------------------------------------
    sr_src_map: Dict[str, Tuple[int, int, bytes, int, int]] = {}
    # Stage titles:
    #   - btl24..28_e tex[1]: rendered directly with TeX Gyre Chorus (ITC Zapf Chancery);
    #     when --no-chorus / font absent, fall back to proportional PS2[26] AI-SR (zero vertical squash)
    #   - station_e tex[39] / snsel_e tex[29]: rendered with Iwata New Reisho Pro;
    #     fallback PS2 sheets kept only when Reisho is absent or --no-reisho is passed
    btl_title_dims: Dict[int, Tuple[int, int]] = {}
    for bg in [24, 25, 26, 27, 28]:
        sw, sh, rgba = ps2_titles[bg]
        if chorus_font is None:
            bb = tight_alpha_bbox(rgba, sw, sh, thresh=8)
            assert bb is not None, f"Empty PS2 EN #26[{bg}] stage title"
            bx, by, bw, bh = bb
            crop = crop_rgba(rgba, sw, bx, by, bw, bh)
            # Uniform scale matching PC/PS2 ~2.40x (capped to <=668x58 so ink height ~45..49px, zero squash)
            scale = min(2.42, 668.0 / bw, 58.0 / bh)
            dw = max(16, int(round(bw * scale)))
            dh = max(16, int(round(bh * scale)))
            btl_title_dims[bg] = (dw, dh)
            sr_src_map[f"btl_title_bg{bg}"] = (bw, bh, bytes(crop), dw, dh)
        if reisho_font is None:
            sr_src_map[f"titlest_bg{bg}"] = (sw, sh, bytes(rgba), 506, 64)
            sr_src_map[f"titlesn_bg{bg}"] = (sw, sh, bytes(rgba), 387, 64)
    # 6 SP Musou nameplates (160x56 -> 320x112)
    for slot, key in plate_keys:
        sw, sh, rgba = ps2_plates[slot]
        sr_src_map[key] = (sw, sh, bytes(rgba), 320, 112)
    # 4 PS2 EN faction banners
    for fkey, (bw, bh, crop_b, dw, dh) in ps2_factions_cropped.items():
        sr_src_map[f"fac_{fkey}"] = (bw, bh, crop_b, dw, dh)
    # Jieting preview & loadbg
    sr_src_map["jieting_pv"] = (jt_w, jt_h, bytes(jt_rgba), 1024, 542)
    sr_src_map["jieting_bg"] = (jt_w, jt_h, bytes(jt_rgba), 1280, 720)

    pak_entries: Dict[int, bytes] = {}
    manifest_entries: List[dict] = []

    with tempfile.TemporaryDirectory(prefix="sm5_ui_en_") as td:
        tmp = Path(td)

        # Decode 6 stock EN SP officer charaXX_e.lzp StageEnd killed calligraphies (0,720,392,112 -> 784x224)
        for vid, en_eid, _fname in SP_CHARA_UI_EN_SPECS:
            st_b, _ = extract_gt1g_textures(pc_arc.read_entry(en_eid, decompress=True), big_endian=False)
            if len(st_b) < 2 or gt1g_tex_info(st_b[0])[:3] != (0x08, 1024, 1024):
                raise ValueError(f"Stock EN[{en_eid}] unexpected charaXX tex[0] format")
            _, _, en_t0_rgba = texconv_decode_to_rgba(
                args.texconv,
                tmp,
                f"sp_en_{vid}",
                make_dds_dxt(1024, 1024, "DXT5", st_b[0][8 : 8 + 1024 * 1024]),
            )
            killed_crop = crop_rgba(en_t0_rgba, 1024, 0, 720, 392, 112)
            if tight_alpha_bbox(killed_crop, 392, 112, thresh=16) is None:
                raise ValueError(f"Stock EN[{en_eid}] killed calligraphy region (0,720,392,112) is empty")
            sr_src_map[f"sp_killed_{vid}"] = (392, 112, bytes(killed_crop), 784, 224)

        print(f"[UI-EN] Running AI-SR batch ({len(sr_src_map)} items, no_ai={args.no_ai})...")
        sr_out, sr_mode = upscale_rgba_batch_ai_or_lanczos(
            sr_src_map,
            args.ai_cache,
            args.texconv,
            tmp,
            args.ai_python,
            args.ai_model,
            no_ai=args.no_ai,
        )
        print(f"  SR mode: {sr_mode}")

        # ------------------------------------------------------------------
        # 4. EN[5] ui/station_e.lzp (39 stock verbatim + tex[39] titles + tex[40] SP plates [+ opt tex[41]])
        # ------------------------------------------------------------------
        print("[UI-EN] Building EN[5] ui/station_e.lzp...")
        stock_st_gt1g = pc_arc.read_entry(EN_VID_STATION_LZP, decompress=True)
        st_blobs, st_meta = extract_gt1g_textures(stock_st_gt1g, big_endian=False)
        assert len(st_blobs) == 39, f"Expected 39 stock textures in EN[5], got {len(st_blobs)}"

        # tex[39]: 1024x512 DXT5, 5 rows of 656x96 (g_station_title_rect = {39,39,0,0,656,480,1024,512})
        # Stock EN[5] tex[35] uses upright Iwata New Reisho Pro in 384x48 rows (mapped to same quad).
        t39_canvas = bytearray(1024 * 512 * 4)
        for idx, (bg, title_text) in enumerate(SPECIAL_STAGE_TITLES_EN):
            if reisho_font is not None:
                row_656 = render_reisho_stage_title_2x(
                    title_text,
                    reisho_font,
                    w_2x=768,
                    h_2x=96,
                    out_w=656,
                    out_h=96,
                    font_size_2x=79,
                    x_2x=10,
                    y_top_2x=18,
                    top_rgb=(25, 26, 41),
                    bot_rgb=(25, 26, 41),
                    stroke_2x=1.0,
                    glow_rgb=(230, 239, 222),
                    glow_dilate_2x=2,
                    glow_blur_2x=3.5,
                    glow_alpha_gain=1.20,
                    glow_alpha_cap=205,
                    max_w_2x=746,
                )
                blit_rgba(t39_canvas, 1024, 512, row_656, 656, 96, 0, idx * 96)
            else:
                title_506 = sr_out[f"titlest_bg{bg}"]
                blit_rgba(t39_canvas, 1024, 512, title_506, 506, 64, 16, idx * 96 + 16)
        if args.dump_previews:
            save_rgba_png(args.dump_previews / "en_station_tex39_titles.png", 1024, 512, bytes(t39_canvas))
        t39_dxt5 = texconv_encode_dxt(args.texconv, tmp, "st_t39", 1024, 512, t39_canvas, "DXT5")
        st_blobs.append(make_pc_tex_hdr(0x08, 1024, 512, 1) + t39_dxt5)
        st_meta.append(st_meta[37])

        # tex[40]: 1024x512 DXT5, 2 cols x 3 rows of 320x120 (6 SP Musou plates, centered +4px vertically)
        t40_canvas = bytearray(1024 * 512 * 4)
        for idx, (_slot, key) in enumerate(plate_keys):
            col = idx & 1
            row = idx >> 1
            blit_rgba(t40_canvas, 1024, 512, sr_out[key], 320, 112, col * 320, row * 120 + 4)
        if args.dump_previews:
            save_rgba_png(args.dump_previews / "en_station_tex40_plates.png", 1024, 512, bytes(t40_canvas))
        t40_dxt5 = texconv_encode_dxt(args.texconv, tmp, "st_t40", 1024, 512, t40_canvas, "DXT5")
        st_blobs.append(make_pc_tex_hdr(0x08, 1024, 512, 1) + t40_dxt5)
        st_meta.append(st_meta[37])

        # Optional tex[41] (Phase 9F Meng Huo common UI atlas)
        if station_tex41_path is not None:
            t41_blob = load_optional_gt1g_tex_blob(
                station_tex41_path, args.texconv, tmp, "st_t41", default_fmt=0x08, expected_dims=(1024, 512)
            )
            st_blobs.append(t41_blob)
            st_meta.append(st_meta[37])

        ext_st_gt1g = build_gt1g_pc(st_blobs, st_meta)
        ext_st_lzp = lzp2_compress(ext_st_gt1g)
        pak_entries[EN_VID_STATION_LZP] = ext_st_lzp
        manifest_entries.append({
            "vid": EN_VID_STATION_LZP,
            "name": "ui/station_e.lzp",
            "ntex": len(st_blobs),
            "sr_mode": sr_mode,
            "has_tex41": station_tex41_path is not None,
            "uncomp_bytes": len(ext_st_gt1g),
            "lzp2_bytes": len(ext_st_lzp),
        })
        print(f"  EN[5] station_e.lzp: {len(st_blobs)} tex | GT1G={len(ext_st_gt1g):,} B -> LZP2={len(ext_st_lzp):,} B")

        # ------------------------------------------------------------------
        # 5. EN[8] ui/name_e.lzp (6 tex 1024x512 DXT5):
        #    - 3-ISO (with_menghuo=True): lossless Yi Ji copy 41->331 + Meng Huo (41) + 5 SP officers (326..330)
        #    - 2-ISO (with_menghuo=False): tex[0] 100% VERBATIM (zero re-encode!) + ONLY 5 SP officers in tex[4]
        # ------------------------------------------------------------------
        print("[UI-EN] Building EN[8] ui/name_e.lzp...")
        stock_name_gt1g = pc_arc.read_entry(EN_VID_NAME_LZP, decompress=True)
        name_blobs, name_meta = extract_gt1g_textures(stock_name_gt1g, big_endian=False)
        assert len(name_blobs) == 6, f"Expected 6 textures in EN[8], got {len(name_blobs)}"
        for i, tb in enumerate(name_blobs):
            f, tw, th, _m = gt1g_tex_info(tb)
            assert (f, tw, th) == (0x08, 1024, 512), f"EN[8] tex[{i}] unexpected fmt={f} {tw}x{th}"

        w4, h4, name_t4_rgba = texconv_decode_to_rgba(
            args.texconv, tmp, "name_t4", make_dds_dxt(1024, 512, "DXT5", name_blobs[4][8 : 8 + 524288])
        )
        assert (w4, h4) == (1024, 512)

        patched_cells_map: Dict[str, str] = {}
        if with_menghuo:
            # 3-ISO: decode tex[0] & tex[4]; keep tex[1,2,3,5] byte-for-byte untouched
            w0, h0, name_t0_rgba = texconv_decode_to_rgba(
                args.texconv, tmp, "name_t0", make_dds_dxt(1024, 512, "DXT5", name_blobs[0][8 : 8 + 524288])
            )
            assert (w0, h0) == (1024, 512)

            # Step 1: Lossless pixel copy of stock Yi Ji (id=41 in tex[0]) -> id=331 in tex[4]
            p_old, x_old, y_old, cw, ch = name_e_cell_rect(NAME_E_YI_JI_OLD_ID)
            p_new, x_new, y_new, _, _ = name_e_cell_rect(NAME_E_YI_JI_NEW_ID)
            assert p_old == 0 and p_new == 4
            yiji_stock_cell = crop_rgba(name_t0_rgba, 1024, x_old, y_old, cw, ch)
            assert tight_alpha_bbox(yiji_stock_cell, cw, ch, thresh=8) is not None, "Stock Yi Ji cell unexpectedly empty"
            blit_rgba(name_t4_rgba, 1024, 512, yiji_stock_cell, cw, ch, x_new, y_new)

            # Step 2: Render 6 new officer names (Meng Huo at 41, Hou Xuan..Liang Xing at 326..330)
            page_bufs = {0: name_t0_rgba, 4: name_t4_rgba}
            for oid, label in NAME_E_NEW_OFFICERS:
                pg, cx, cy, cw, ch = name_e_cell_rect(oid)
                cell_rgba = render_name_e_cell(label, name_font_path, is_reisho=name_is_reisho)
                assert tight_alpha_bbox(cell_rgba, cw, ch, thresh=8) is not None, f"Rendered cell empty for {label}"
                blit_rgba(page_bufs[pg], 1024, 512, cell_rgba, cw, ch, cx, cy)
                patched_cells_map[str(oid)] = label
            patched_cells_map[str(NAME_E_YI_JI_NEW_ID)] = "Yi Ji (lossless copy from 41)"

            if args.dump_previews:
                save_rgba_png(args.dump_previews / "en_name_tex0.png", 1024, 512, bytes(name_t0_rgba))
                save_rgba_png(args.dump_previews / "en_name_tex4.png", 1024, 512, bytes(name_t4_rgba))

            name_blobs[0] = make_pc_tex_hdr(0x08, 1024, 512, 1) + texconv_encode_dxt(
                args.texconv, tmp, "name_t0_enc", 1024, 512, name_t0_rgba, "DXT5"
            )
            name_blobs[4] = make_pc_tex_hdr(0x08, 1024, 512, 1) + texconv_encode_dxt(
                args.texconv, tmp, "name_t4_enc", 1024, 512, name_t4_rgba, "DXT5"
            )
            name_summary = "7 cells updated, tex[1,2,3,5] verbatim"
        else:
            # 2-ISO: tex[0,1,2,3,5] 100% VERBATIM (zero re-encode on tex[0]!); update ONLY 5 SP officers in tex[4]
            for oid, label in NAME_E_NEW_OFFICERS:
                if oid == NAME_E_YI_JI_OLD_ID:
                    continue
                pg, cx, cy, cw, ch = name_e_cell_rect(oid)
                assert pg == 4
                cell_rgba = render_name_e_cell(label, name_font_path, is_reisho=name_is_reisho)
                assert tight_alpha_bbox(cell_rgba, cw, ch, thresh=8) is not None, f"Rendered cell empty for {label}"
                blit_rgba(name_t4_rgba, 1024, 512, cell_rgba, cw, ch, cx, cy)
                patched_cells_map[str(oid)] = label

            if args.dump_previews:
                save_rgba_png(args.dump_previews / "en_name_tex4.png", 1024, 512, bytes(name_t4_rgba))

            name_blobs[4] = make_pc_tex_hdr(0x08, 1024, 512, 1) + texconv_encode_dxt(
                args.texconv, tmp, "name_t4_enc", 1024, 512, name_t4_rgba, "DXT5"
            )
            name_summary = "5 SP cells updated in tex[4], tex[0,1,2,3,5] 100% verbatim"

        ext_name_gt1g = build_gt1g_pc(name_blobs, name_meta)
        ext_name_lzp = lzp2_compress(ext_name_gt1g)
        pak_entries[EN_VID_NAME_LZP] = ext_name_lzp
        manifest_entries.append({
            "vid": EN_VID_NAME_LZP,
            "name": "ui/name_e.lzp",
            "ntex": len(name_blobs),
            "tex0_verbatim": not with_menghuo,
            "patched_cells": patched_cells_map,
            "uncomp_bytes": len(ext_name_gt1g),
            "lzp2_bytes": len(ext_name_lzp),
        })
        print(f"  EN[8] name_e.lzp: 6 tex ({name_summary}) | LZP2={len(ext_name_lzp):,} B")

        # ------------------------------------------------------------------
        # 6. EN[31] ui/snsel_e.lzp (24 stock verbatim + tex[24..28] previews + tex[29] 512x512 BGRA8 titles)
        # ------------------------------------------------------------------
        print("[UI-EN] Building EN[31] ui/snsel_e.lzp...")
        stock_sn_gt1g = pc_arc.read_entry(EN_VID_SNSEL_LZP, decompress=True)
        sn_blobs, sn_meta = extract_gt1g_textures(stock_sn_gt1g, big_endian=False)
        assert len(sn_blobs) == 24, f"Expected 24 stock textures in EN[31], got {len(sn_blobs)}"

        for bg in [24, 25, 26, 27]:
            pv_blob = build_preview_1024x512_from_loadbg(args.texconv, tmp, f"bg{bg}", ps3_loadbgs[bg])
            sn_blobs.append(pv_blob)
            sn_meta.append(sn_meta[1])

        # Jieting preview tex[28] (1024x512 DXT1, active 1024x416) & loadbg (2048x1024 DXT1, active 1280x720)
        jt_band = crop_rgba(sr_out["jieting_pv"], 1024, 0, 63, 1024, 416)
        jt_pv_canvas = bytearray(1024 * 512 * 4)
        blit_rgba(jt_pv_canvas, 1024, 512, jt_band, 1024, 416, 0, 0)
        jt_pv_blob = make_pc_tex_hdr(0x06, 1024, 512, 1) + texconv_encode_dxt(
            args.texconv, tmp, "jt_pv_enc", 1024, 512, jt_pv_canvas, "DXT1"
        )
        sn_blobs.append(jt_pv_blob)
        sn_meta.append(sn_meta[1])

        jt_bg_canvas = bytearray(2048 * 1024 * 4)
        blit_rgba(jt_bg_canvas, 2048, 1024, sr_out["jieting_bg"], 1280, 720, 0, 0)
        jt_bg_dxt1 = texconv_encode_dxt(args.texconv, tmp, "jt_bg_enc", 2048, 1024, jt_bg_canvas, "DXT1")

        # tex[29]: 512x512 BGRA8 (fmt=0x01), 5 rows of 512x80 (k_snsel_tex29_rect = {29,29,0,0,512,400,512,512})
        # Stock EN[31] tex[20] uses upright Iwata New Reisho Pro in 392x40 rows (mapped to same quad).
        t29_canvas = bytearray(512 * 512 * 4)
        for idx, (bg, title_text) in enumerate(SPECIAL_STAGE_TITLES_EN):
            if reisho_font is not None:
                row_512 = render_reisho_stage_title_2x(
                    title_text,
                    reisho_font,
                    w_2x=784,
                    h_2x=80,
                    out_w=512,
                    out_h=80,
                    font_size_2x=64,
                    x_2x=22,
                    y_top_2x=16,
                    top_rgb=(47, 40, 33),
                    bot_rgb=(46, 50, 84),
                    stroke_2x=0.9,
                    glow_rgb=(214, 234, 224),
                    glow_dilate_2x=2,
                    glow_blur_2x=3.5,
                    glow_alpha_gain=1.40,
                    glow_alpha_cap=220,
                    max_w_2x=744,
                )
                blit_rgba(t29_canvas, 512, 512, row_512, 512, 80, 0, idx * 80)
            else:
                blit_rgba(t29_canvas, 512, 512, sr_out[f"titlesn_bg{bg}"], 387, 64, 8, idx * 80 + 8)
        if args.dump_previews:
            save_rgba_png(args.dump_previews / "en_snsel_tex29_titles.png", 512, 512, bytes(t29_canvas))
        t29_blob = make_pc_tex_hdr(0x01, 512, 512, 1) + rgba_to_bgra(bytes(t29_canvas))
        sn_blobs.append(t29_blob)
        sn_meta.append(sn_meta[20])

        ext_sn_gt1g = build_gt1g_pc(sn_blobs, sn_meta)
        ext_sn_lzp = lzp2_compress(ext_sn_gt1g)
        pak_entries[EN_VID_SNSEL_LZP] = ext_sn_lzp
        manifest_entries.append({
            "vid": EN_VID_SNSEL_LZP,
            "name": "ui/snsel_e.lzp",
            "ntex": len(sn_blobs),
            "uncomp_bytes": len(ext_sn_gt1g),
            "lzp2_bytes": len(ext_sn_lzp),
        })
        print(f"  EN[31] snsel_e.lzp: {len(sn_blobs)} tex | GT1G={len(ext_sn_gt1g):,} B -> LZP2={len(ext_sn_lzp):,} B")

        # ------------------------------------------------------------------
        # 7. EN[40] ui/camp_e.lzp (45 stock verbatim + tex[45] placeholder/9E + tex[46..52] lossless weapon cards)
        # ------------------------------------------------------------------
        print("[UI-EN] Building EN[40] ui/camp_e.lzp...")
        stock_camp_gt1g = pc_arc.read_entry(EN_VID_CAMP_LZP, decompress=True)
        camp_blobs, camp_meta = extract_gt1g_textures(stock_camp_gt1g, big_endian=False)
        assert len(camp_blobs) == 45, f"Expected 45 stock textures in EN[40], got {len(camp_blobs)}"

        # tex[45]: 16x16 DXT1 placeholder (or --camp-tex45 for Phase 9E 60 Gallery movie thumbnails)
        if camp_tex45_path is not None:
            t45_blob = load_optional_gt1g_tex_blob(
                camp_tex45_path, args.texconv, tmp, "camp_t45", default_fmt=0x06, expected_dims=(4096, 2048)
            )
        else:
            t45_dxt1 = texconv_encode_dxt(args.texconv, tmp, "camp_t45_ph", 16, 16, bytes(16 * 16 * 4), "DXT1")
            t45_blob = make_pc_tex_hdr(0x06, 16, 16, 1) + t45_dxt1
        camp_blobs.append(t45_blob)
        camp_meta.append(camp_meta[0])

        # tex[46..51]: 6x SP weapon cards [+ tex[52] MH weapon card in 3-ISO mode] (lossless from work/shared_art/)
        sp_cards_path = args.shared_art_dir / SHARED_ART_SP_WPNCARDS
        if not sp_cards_path.exists():
            raise FileNotFoundError(f"Missing {sp_cards_path}; run build_common_movesets.py first!")
        sp_card_blobs, _ = extract_gt1g_textures(sp_cards_path.read_bytes(), big_endian=False)
        if len(sp_card_blobs) != 6:
            raise ValueError(f"{sp_cards_path.name}: expected 6 weapon cards, got {len(sp_card_blobs)}")
        for idx_c, cb in enumerate(sp_card_blobs):
            _validate_gt1g_tex_blob(cb, f"{sp_cards_path.name}[{idx_c}]", expected_fmt=0x08, expected_dims=(512, 1024))
            camp_blobs.append(cb)
            camp_meta.append(camp_meta[0])

        if with_menghuo:
            mh_card_path = args.shared_art_dir / SHARED_ART_MH_WPNCARD
            if not mh_card_path.exists():
                raise FileNotFoundError(
                    f"Missing {mh_card_path}; run build_common_menghuo.py first (or pass --without-menghuo)!"
                )
            mh_card_blob = _validate_gt1g_tex_blob(
                mh_card_path.read_bytes(), mh_card_path.name, expected_fmt=0x08, expected_dims=(512, 1024)
            )
            camp_blobs.append(mh_card_blob)
            camp_meta.append(camp_meta[0])

        expected_camp_ntex = 53 if with_menghuo else 52
        assert len(camp_blobs) == expected_camp_ntex
        ext_camp_gt1g = build_gt1g_pc(camp_blobs, camp_meta)
        ext_camp_lzp = lzp2_compress(ext_camp_gt1g)
        pak_entries[EN_VID_CAMP_LZP] = ext_camp_lzp
        manifest_entries.append({
            "vid": EN_VID_CAMP_LZP,
            "name": "ui/camp_e.lzp",
            "ntex": len(camp_blobs),
            "has_camp_tex45": camp_tex45_path is not None,
            "has_mh_wpncard": with_menghuo,
            "weapon_cards_copied": (
                "tex[46..52] lossless from work/shared_art/"
                if with_menghuo
                else "tex[46..51] lossless from work/shared_art/"
            ),
            "uncomp_bytes": len(ext_camp_gt1g),
            "lzp2_bytes": len(ext_camp_lzp),
        })
        print(f"  EN[40] camp_e.lzp: {len(camp_blobs)} tex | GT1G={len(ext_camp_gt1g):,} B -> LZP2={len(ext_camp_lzp):,} B")

        # ------------------------------------------------------------------
        # 8. Extract EN PC stock 3-texture btl packs (EN[90 + bg]) for HD 512x112 faction rows & overlays
        # ------------------------------------------------------------------
        stock_btl_bgs = [1, 2, 3, 5, 6, 9, 10, 12, 16, 18]
        pc_btl_cache: Dict[int, Tuple[List[bytes], List[int]]] = {}
        pc_btl_t2_rgba: Dict[int, bytearray] = {}
        for bg in stock_btl_bgs:
            dec = pc_arc.read_entry(EN_VID_BTL_BASE + bg, decompress=True)
            blobs, meta = extract_gt1g_textures(dec, big_endian=False)
            assert len(blobs) == 3, f"EN btl{bg:02d}_e expected 3 tex, got {len(blobs)}"
            pc_btl_cache[bg] = (blobs, meta)
            t2_pix = blobs[2][8 : 8 + 262144]
            w, h, rgba = texconv_decode_to_rgba(
                args.texconv, tmp, f"enbtl{bg}_t2", make_dds_dxt(512, 512, "DXT5", t2_pix)
            )
            assert (w, h) == (512, 512)
            pc_btl_t2_rgba[bg] = rgba

        # Full-width 512x112 stock EN HD faction rows
        hd_fac_rows: Dict[str, bytearray] = {
            "caocao": crop_rgba(pc_btl_t2_rgba[2], 512, 0, 0, 512, 112),    # btl02_e row 0 = Cao Cao's Forces
            "allied": crop_rgba(pc_btl_t2_rgba[1], 512, 0, 0, 512, 112),    # btl01_e row 0 = Allied Forces
            "wu":     crop_rgba(pc_btl_t2_rgba[10], 512, 0, 0, 512, 112),   # btl10_e row 0 = Wu Forces
            "wei":    crop_rgba(pc_btl_t2_rgba[12], 512, 0, 0, 512, 112),   # btl12_e row 0 = Wei Forces
            "shu":    crop_rgba(pc_btl_t2_rgba[18], 512, 0, 112, 512, 112), # btl18_e row 1 = Shu Forces
            "sunce":  crop_rgba(pc_btl_t2_rgba[3], 512, 0, 0, 512, 112),    # btl03_e row 0 = Sun Ce's Forces
        }
        ps2_fac_rows: Dict[str, bytearray] = {}
        for _fid, fkey in ps2_fac_specs:
            _bw, _bh, _cb, dw, dh = ps2_factions_cropped[fkey]
            ps2_fac_rows[fkey] = place_faction_row_512x112(sr_out[f"fac_{fkey}"], dw, dh)

        # ------------------------------------------------------------------
        # 9. VID 2240..2244 (btl24..28_e.lzp, 3-texture EN GT1G)
        # ------------------------------------------------------------------
        print("[UI-EN] Building VID 2240..2244 (3-tex EN btl24..28_e.lzp)...")
        new_btl_specs = [
            (2240, 24, "btl24_e.lzp", ps3_loadbgs[24], [ps2_fac_rows["liuyong"]] * 4),
            (2241, 25, "btl25_e.lzp", ps3_loadbgs[25], [hd_fac_rows["caocao"]] * 4),
            (2242, 26, "btl26_e.lzp", ps3_loadbgs[26], [hd_fac_rows["allied"]] * 4),
            (2243, 27, "btl27_e.lzp", ps3_loadbgs[27], [hd_fac_rows["wu"]] * 4),
            (2244, 28, "btl28_e.lzp", jt_bg_dxt1,      [hd_fac_rows["wei"], hd_fac_rows["shu"], hd_fac_rows["wei"], hd_fac_rows["shu"]]),
        ]
        btl3_meta = pc_btl_cache[2][1]  # exact 3-entry metadata from stock EN btl02_e.lzp
        assert len(btl3_meta) == 3

        btl_title_by_bg = dict(SPECIAL_STAGE_TITLES_EN)
        for vid, bg, fname, bg_dxt1, fac_rows in new_btl_specs:
            t0_blob = make_pc_tex_hdr(0x06, 2048, 1024, 1) + bg_dxt1

            # tex[1]: 1024x64 DXT5 EN stage title banner (TeX Gyre Chorus calibrated to stock EN btl00..23_e)
            if chorus_font is not None:
                t1_canvas = render_chorus_btl_title_1024x64(btl_title_by_bg[bg], chorus_font)
            else:
                dw, dh = btl_title_dims[bg]
                t1_canvas = build_btl_title_1024x64_ps2_fallback(sr_out[f"btl_title_bg{bg}"], dw, dh)
            t1_dxt5 = texconv_encode_dxt(args.texconv, tmp, f"btl{bg}_t1", 1024, 64, t1_canvas, "DXT5")
            t1_blob = make_pc_tex_hdr(0x08, 1024, 64, 1) + t1_dxt5

            # tex[2]: 512x512 DXT5 4 faction rows (512x112 each)
            t2_canvas = bytearray(512 * 512 * 4)
            for r_i in range(4):
                blit_rgba(t2_canvas, 512, 512, fac_rows[r_i], 512, 112, 0, r_i * 112)
            if args.dump_previews:
                save_rgba_png(args.dump_previews / f"en_btl{bg}_tex1_title.png", 1024, 64, bytes(t1_canvas))
                save_rgba_png(args.dump_previews / f"en_btl{bg}_tex2_factions.png", 512, 512, bytes(t2_canvas))
            t2_dxt5 = texconv_encode_dxt(args.texconv, tmp, f"btl{bg}_t2", 512, 512, t2_canvas, "DXT5")
            t2_blob = make_pc_tex_hdr(0x08, 512, 512, 1) + t2_dxt5

            gt1g = build_gt1g_pc([t0_blob, t1_blob, t2_blob], btl3_meta)
            lzp = lzp2_compress(gt1g)
            pak_entries[vid] = lzp
            manifest_entries.append({
                "vid": vid,
                "name": f"ui/battle/{fname}",
                "bgroup": bg,
                "ntex": 3,
                "uncomp_bytes": len(gt1g),
                "lzp2_bytes": len(lzp),
            })
            print(f"  VID {vid} ({fname}, 3 tex): GT1G={len(gt1g):,} B -> LZP2={len(lzp):,} B")

        # ------------------------------------------------------------------
        # 10. VID 2245..2251 (7 reused-map Special EN overlays, 3-tex GT1G; tex[0] & tex[1] verbatim)
        # ------------------------------------------------------------------
        print("[UI-EN] Building VID 2245..2251 (7 reused-map 3-tex EN btl overlays)...")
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
            t0_blob = pc_btl_cache[stock_bg][0][0]  # 100% lossless stock 2048x1024 DXT1
            t1_blob = pc_btl_cache[stock_bg][0][1]  # 100% lossless stock 1024x64 DXT5 title banner
            t2_canvas = bytearray(pc_btl_t2_rgba[stock_bg])
            blit_rgba(t2_canvas, 512, 512, bytearray(512 * 112 * 4), 512, 112, 0, rank_row * 112)
            blit_rgba(t2_canvas, 512, 512, fac_rgba, 512, 112, 0, rank_row * 112)
            if args.dump_previews and scen_id in (51, 60, 62):
                save_rgba_png(args.dump_previews / f"en_{tag}_tex2.png", 512, 512, bytes(t2_canvas))
            t2_dxt5 = texconv_encode_dxt(args.texconv, tmp, f"r_{tag}", 512, 512, t2_canvas, "DXT5")
            t2_blob = make_pc_tex_hdr(0x08, 512, 512, 1) + t2_dxt5
            gt1g = build_gt1g_pc([t0_blob, t1_blob, t2_blob], pc_btl_cache[stock_bg][1])
            lzp = lzp2_compress(gt1g)
            pak_entries[vid] = lzp
            manifest_entries.append({
                "vid": vid,
                "name": f"ui/battle/{tag}_e.lzp",
                "scenario_id": scen_id,
                "stock_bgroup": stock_bg,
                "rank_row": rank_row,
                "ntex": 3,
                "uncomp_bytes": len(gt1g),
                "lzp2_bytes": len(lzp),
            })
            print(f"  VID {vid} (scen {scen_id} / btl{stock_bg:02d}_e row {rank_row}, 3 tex): LZP2={len(lzp):,} B")

        # ------------------------------------------------------------------
        # 11. VID 2100..2105 (6 SP officer EN 2x HD charaXX_e.lzp — SINGLE-ENCODE DXT5)
        #     Reads lossless 2048x2048 RGBA PNG & 512x512 BGRA8 tex[1] from work/shared_art/,
        #     rotates 3 weapon cards (512x336) TW->EN order (Orange@0, Blue@336, Green@672),
        #     and composites 2x EN killed calligraphy at (0,1440) before single DXT5 encode.
        # ------------------------------------------------------------------
        print("[UI-EN] Building VID 2100..2105 (6 SP EN 2x HD charaXX_e.lzp, single-encode DXT5 from shared_art)...")
        for sp_idx, (vid, en_eid, fname) in enumerate(SP_CHARA_UI_EN_SPECS):
            t0_png_path = args.shared_art_dir / SHARED_ART_SP_CHARA_T0_FMT.format(idx=sp_idx)
            t1_bin_path = args.shared_art_dir / SHARED_ART_SP_CHARA_T1_FMT.format(idx=sp_idx)
            if not t0_png_path.exists():
                raise FileNotFoundError(f"Missing {t0_png_path}; run build_common_movesets.py first!")
            if not t1_bin_path.exists():
                raise FileNotFoundError(f"Missing {t1_bin_path}; run build_common_movesets.py first!")
            with Image.open(t0_png_path) as im_src:
                im_rgba = im_src.convert("RGBA")
                if im_rgba.size != (2048, 2048):
                    raise ValueError(f"{t0_png_path.name}: unexpected size {im_rgba.size} != (2048, 2048)")
                t0_rgba = bytearray(im_rgba.tobytes())
            t1_blob = _validate_gt1g_tex_blob(
                t1_bin_path.read_bytes(), t1_bin_path.name, expected_fmt=0x01, expected_dims=(512, 512)
            )
            rotate_chara_weapon_cards_tw_to_en_2x(t0_rgba)
            # Clear bottom strip (y=1440..2048) before compositing 2x EN killed calligraphy
            t0_rgba[1440 * 2048 * 4 :] = b"\x00" * ((2048 - 1440) * 2048 * 4)
            blit_rgba(t0_rgba, 2048, 2048, sr_out[f"sp_killed_{vid}"], 784, 224, 0, 1440)
            if args.dump_previews:
                save_rgba_png(
                    args.dump_previews / f"en_vid{vid}_killed.png",
                    784,
                    224,
                    bytes(crop_rgba(t0_rgba, 2048, 0, 1440, 784, 224)),
                )
            t0_dxt5 = texconv_encode_dxt(args.texconv, tmp, f"en_ch_{vid}", 2048, 2048, bytes(t0_rgba), "DXT5")
            t0_blob = make_pc_tex_hdr(0x08, 2048, 2048, 1) + t0_dxt5
            gt1g = build_gt1g_pc([t0_blob, t1_blob], [1, 1])
            lzp = lzp2_compress(gt1g)
            pak_entries[vid] = lzp
            manifest_entries.append({
                "vid": vid,
                "name": f"ui/chara/{fname}",
                "stock_en_eid": en_eid,
                "ntex": 2,
                "card_order": "en_orange_blue_green",
                "killed_sr_mode": sr_mode,
                "single_encode_dxt5": True,
                "uncomp_bytes": len(gt1g),
                "lzp2_bytes": len(lzp),
            })
            print(f"  VID {vid} ({fname}, 2 tex, single-encode EN cards + EN killed): LZP2={len(lzp):,} B")

    # Strict contract assertion: EN[7] (ui/ascii.lzp) must NEVER be overridden
    assert EN_VID_FORBIDDEN_ASCII not in pak_entries, "FORBIDDEN: EN[7] ui/ascii.lzp must never be in ui_en.portpak"

    args.out_pak.parent.mkdir(parents=True, exist_ok=True)
    write_portpak(args.out_pak, pak_entries, use_lz4=False, stock_count=PC_EN_ENTRY_COUNT)
    verified = verify_portpak(args.out_pak, stock_count=PC_EN_ENTRY_COUNT)
    assert verified == len(pak_entries)

    pak_sha = hashlib.sha256(args.out_pak.read_bytes()).hexdigest()
    manifest = {
        "schema": "sm5mod_ui_en_v1",
        "out_pak": str(args.out_pak),
        "out_pak_bytes": args.out_pak.stat().st_size,
        "out_pak_sha256": pak_sha,
        "menghuo_enabled": with_menghuo,
        "total_entries": len(pak_entries),
        "sr_mode": sr_mode,
        "title_font_mode": title_font_mode,
        "btl_title_font_mode": btl_title_font_mode,
        "name_font_mode": str(name_font_path.name),
        "forbidden_ids_checked": [EN_VID_FORBIDDEN_ASCII],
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
