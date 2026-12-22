#!/usr/bin/env python3
"""
build_common_menghuo.py - Layer 1 Neutral Meng Huo (cid=41) 3D/Moveset/SkillTree Builder
                          & Lossless Shared Pure-Art Exporter

Builds:
  1. `_sm5mod/packs/menghuo_hd.portpak` (exact 14 pure-neutral entries, 0 localized UI/text/voice):
       - 1 neutral stock override (TW LINKDATA_T ID; runtime remaps #17 -> #18 on EN):
           #17      ui/skill_tree.bin     (42x392 B = 16,464 B; cid 0..40 verified byte-identical to PC #17)
       - 13 pure virtual IDs:
           VID 2110 : N41_Moukaku.g1m     (PS3 #1734 -> _M1G2300, 2x SM1G + LLOC + ONUN cloth)
           VID 2111 : N41_Moukaku_A.g1t   (PS3 #2987 -> GT1G0500, 1P costume)
           VID 2112 : N41_Moukaku_B.g1t   (PS3 #2988 -> GT1G0500, 2P costume)
           VID 2113 : 65Moukaku.bin       (PS3 #4528 -> PC 5-BLK, strip_bone0=True + 33 ATK remaps)
           VID 2114 : 65Moukaku.bin2      (preview idle)
           VID 2115..2117 : W200/W203/W204_Moukaku0..2.g1m (3-tier stone pillar weapons)
           VID 2118..2120 : W200/W203/W204_Moukaku0..2.g1t (3-tier stone pillar textures)
           VID 2123 : W205_Coconut0.g1m   (exploding coconut projectile)
           VID 2124 : W205_Coconut0.g1t   (coconut texture)
  2. Lossless intermediate shared-art files under `_sm5mod/work/shared_art/` (consumed by TW/EN Layer 2):
       - mh_wpncard.bin               (512x1024 DXT5 GT1G tex record for camp tex[52])
       - mh_chara41_t0.png            (2048x2048 lossless RGBA PNG, TW card order, y>=1440 cleared)
       - mh_chara41_t1.bin            (512x512 lossless BGRA8 GT1G tex record)
       - mh_charasel_t9.bin           (2048x1024 DXT5 GT1G tex record)
       - mh_dict_t30.bin              (1024x512 BGRA8 GT1G tex record)
       - mh_dict_t31.bin              (2048x256 BGRA8 GT1G tex record)
       - mh_rank_t2.bin               (512x128 DXT1 GT1G tex record)
       - mh_station_art.rgba          (1024x512 RGBA8 raw pixels: regions 0/1/3, nameplate cleared)
       - mh_dict_map_coords_175.bin   (5,076 B = 175 x 29B + 1B align map pin coordinates)
"""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import struct
import sys
import tempfile
import time
from pathlib import Path
from typing import Dict, List, Tuple

SCRIPT_DIR = Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

from common_constants import (  # noqa: E402
    CHALLENGE_TEX2_H,
    CHALLENGE_TEX2_RECT,
    CHALLENGE_TEX2_W,
    CHARASEL_MH_ANCHOR_X,
    CHARASEL_TEX9_H,
    CHARASEL_TEX9_RECT,
    CHARASEL_TEX9_W,
    DEFAULT_AI_PYTHON,
    DEFAULT_AI_UI_MODEL,
    DEFAULT_PACKS_DIR,
    DEFAULT_PC_TW_DIR,
    DEFAULT_PS2_TW_DIR,
    DEFAULT_PS3_TW_DIR,
    DEFAULT_PSP_TW_DIR,
    DEFAULT_SHARED_ART_DIR,
    DEFAULT_TEXCONV,
    DEFAULT_WORK_DIR,
    DICT_SP_BATTLES,
    DICT_TEX30_H,
    DICT_TEX30_PORTRAIT_RECT,
    DICT_TEX30_W,
    DICT_TEX31_H,
    DICT_TEX31_THUMB_H,
    DICT_TEX31_THUMB_W,
    DICT_TEX31_W,
    MENGHUO_BULLET_REMAP,
    MENGHUO_COCONUT_MODEL_ID,
    MENGHUO_WEAPON_MODEL_IDS,
    PC_PREVIEW_BASE,
    PS3_MH_BODY_G1M,
    PS3_MH_BODY_G1T_A,
    PS3_MH_BODY_G1T_B,
    PS3_MH_CHARA_UI,
    PS3_MH_COCONUT_G1M,
    PS3_MH_COCONUT_G1T,
    PS3_MH_MOVESET,
    PS3_MH_WPN_CARD_T0,
    PS3_MH_WPN_G1M,
    PS3_MH_WPN_G1T,
    PS3_STATION_LZP,
    SHARED_ART_MH_CHARA41_T0,
    SHARED_ART_MH_CHARA41_T1,
    SHARED_ART_MH_CHARASEL_T9,
    SHARED_ART_MH_DICT_COORDS,
    SHARED_ART_MH_DICT_T30,
    SHARED_ART_MH_DICT_T31,
    SHARED_ART_MH_RANK_T2,
    SHARED_ART_MH_STATION_ART,
    SHARED_ART_MH_WPNCARD,
    STATION_MH_H,
    STATION_MH_W,
    VID_MH_BODY_G1M,
    VID_MH_BODY_G1T_A,
    VID_MH_BODY_G1T_B,
    VID_MH_CHARA_UI,
    VID_MH_COCONUT_G1M,
    VID_MH_COCONUT_G1T,
    VID_MH_MOVESET,
    VID_MH_PREVIEW,
    VID_MH_SE_DBW,
    VID_MH_SE_HBW,
    VID_MH_WPN_G1M_BASE,
    VID_MH_WPN_G1T_BASE,
)
from common_readers import (  # noqa: E402
    CanonicalPcLinkData,
    CanonicalPs2LinkData,
    CanonicalPs3LinkData,
    PspCanonicalArchive,
    ai_upscale_rgba_tiled_dict,
    blit_rgba,
    build_preview_bin2,
    convert_g1a,
    convert_g1m_weapon,
    convert_g1t_ps3_to_pc,
    convert_mov_block,
    crop_rgba,
    decode_pc_g1t_tex_rgba,
    decode_ps3_g1t_tex_rgba,
    decode_psp_tex_8bpp,
    decode_tim2_rgba,
    extract_ps3_loadbg_dxt1,
    find_tim2_positions,
    g1a_max_bone_id,
    lzp2_decompress,
    make_dds_dxt,
    make_pc_tex_hdr,
    open_pc_linkdata_canonical,
    open_ps2_linkdata_canonical,
    open_ps3_linkdata_canonical,
    open_psp_sm4l_optional,
    pack_5blk_le,
    pack_anim_block_le,
    rgba_to_bgra,
    save_rgba_png,
    split_5blk,
    split_anim_block,
    split_gt1g_textures,
    texconv_decode_to_rgba,
    texconv_encode_dxt,
    texconv_resize_rgba,
    validate_pc_g1m_strict,
    validate_pc_g1t,
    verify_bullet_converter_golden,
    verify_portpak,
    write_portpak,
)

DEFAULT_MH_CACHE = DEFAULT_WORK_DIR / "cache" / "m7_menghuo_ui"
DEFAULT_OUT_PAK = DEFAULT_PACKS_DIR / "menghuo_hd.portpak"
DEFAULT_MANIFEST = DEFAULT_PACKS_DIR / "menghuo_manifest.json"


# ============================================================================
# Meng Huo Moveset (PS3 #4528 -> VID 2113) + #17 skill_tree.bin (42 officers)
# ============================================================================

def convert_menghuo_atk_block(ps3_b1: bytes, bullet_remap: Dict[int, int]) -> Tuple[bytes, int]:
    """Convert PS3 192x64B ATK block to PC layout while remapping Meng Huo's 33 bullets to u8 slots
    (runtime W-H20 remaps motion_id==65 bullets via LUT to native BulletData rows 266..298)."""
    if len(ps3_b1) != 192 * 64:
        raise ValueError(f"Unexpected ATK block size: {len(ps3_b1)}")
    out = bytearray(len(ps3_b1))
    remapped_hits = 0
    for row in range(192):
        r = ps3_b1[row * 64 : (row + 1) * 64]
        u00, u04 = struct.unpack_from(">II", r, 0)
        u08 = struct.unpack_from(">H", r, 0x08)[0]
        b0a_11 = r[0x0A:0x12]
        u12 = struct.unpack_from(">H", r, 0x12)[0]
        b14_15 = r[0x14:0x16]
        u16 = struct.unpack_from(">H", r, 0x16)[0]
        b18_1f = r[0x18:0x20]
        u20 = struct.unpack_from(">H", r, 0x20)[0]
        b22_23 = r[0x22:0x24]
        u24 = struct.unpack_from(">H", r, 0x24)[0]
        b26_27 = r[0x26:0x28]
        u28 = struct.unpack_from(">H", r, 0x28)[0]
        b2a_2b = r[0x2A:0x2C]
        u2c = struct.unpack_from(">H", r, 0x2C)[0]
        b2e_2f = r[0x2E:0x30]
        tail16 = r[0x30:0x40]

        def map_bid(v: int) -> int:
            nonlocal remapped_hits
            if v in (0x01FF, 0xFFFF):
                return 0xFF
            if v in bullet_remap:
                remapped_hits += 1
                return bullet_remap[v]
            if v >= 255:
                raise ValueError(f"Meng Huo ATK[{row}] references unmapped PS3 bullet {v}")
            return v

        b28 = map_bid(u28)
        b2c = map_bid(u2c)
        struct.pack_into(
            "<IIH8sH2sH8sH2sH2sB2sB2s16s2s",
            out,
            row * 64,
            u00, u04, u08, b0a_11, u12, b14_15, u16, b18_1f,
            u20, b22_23, u24, b26_27, b28, b2a_2b, b2c, b2e_2f,
            tail16, b"\x00\x00",
        )
    return bytes(out), remapped_hits


def convert_menghuo_moveset(ps3_blob: bytes, bullet_remap: Dict[int, int]) -> Tuple[bytes, dict]:
    blks = split_5blk(ps3_blob, big_endian=True)
    pc_b0 = convert_mov_block(blks[0])
    pc_b1, bullet_hits = convert_menghuo_atk_block(blks[1], bullet_remap)

    out_anim_blks: List[bytes] = []
    anim_counts: List[int] = []
    max_body_bone = -1
    min_body_bone = 9999
    max_wpn_bone = -1
    for bi in (2, 3, 4):
        _cnt, items = split_anim_block(blks[bi], big_endian=True)
        strip_b0 = (bi == 2)
        conv_items: List[bytes] = []
        non_empty = 0
        for it in items:
            if it:
                c = convert_g1a(it, strip_bone0=strip_b0)
                mb = g1a_max_bone_id(c)
                if bi == 2:
                    max_body_bone = max(max_body_bone, mb)
                    nb1, _ = struct.unpack_from("<2H", c, 0x30)
                    for k in range(nb1):
                        bid = struct.unpack_from("<I", c, 0x34 + k * 8)[0]
                        if bid < min_body_bone:
                            min_body_bone = bid
                else:
                    max_wpn_bone = max(max_wpn_bone, mb)
                conv_items.append(c)
                non_empty += 1
            else:
                conv_items.append(b"")
        out_anim_blks.append(pack_anim_block_le(conv_items))
        anim_counts.append(non_empty)

    out_blob = pack_5blk_le([pc_b0, pc_b1, *out_anim_blks])
    return out_blob, {
        "bytes": len(out_blob),
        "b2_anims": anim_counts[0],
        "b3_anims": anim_counts[1],
        "b4_anims": anim_counts[2],
        "min_body_bone_id": min_body_bone,
        "max_body_bone_id": max_body_bone,
        "max_wpn_bone_id": max_wpn_bone,
        "atk_bullet_remaps": bullet_hits,
        "strip_bone0": True,
    }


def build_skill_tree_42(pc_ld: CanonicalPcLinkData, psp_arc: PspCanonicalArchive) -> Tuple[bytes, dict]:
    pc_st = pc_ld.load(17)
    psp_st = psp_arc.read_skill_tree_bin()
    if len(pc_st) != 41 * 392 or len(psp_st) != 42 * 392:
        raise ValueError(f"Unexpected skill_tree.bin sizes: PC={len(pc_st)}, PSP={len(psp_st)}")
    if psp_st[: len(pc_st)] != pc_st:
        raise ValueError("PSP skill_tree.bin[0..40] does not match PC #17 byte-for-byte!")
    return psp_st, {"officers": 42, "bytes": len(psp_st), "prefix_41_exact": True}


# ============================================================================
# Lossless Shared Pure-Art Exporters (work/shared_art/)
# ============================================================================

def export_menghuo_dict_map_coords(
    pc_ld: CanonicalPcLinkData,
    psp_arc: PspCanonicalArchive,
    shared_art_dir: Path,
) -> dict:
    """Extract 175x29B + 1B align = 5,076 B language-neutral map pin coordinate block from PSP dictionary sub[5],
    verifying pins 0..169 match PC dictionary (#37 TW / #38 EN) byte-for-byte."""
    pc_dic = pc_ld.load(37)
    so5_pc = struct.unpack_from("<6I", pc_dic, 0)[5]
    h0_pc, _h1_pc = struct.unpack_from("<2I", pc_dic, so5_pc)
    if h0_pc != 8:
        raise ValueError(f"Unexpected PC dictionary sub[5] coord offset: {h0_pc}")

    coords_175 = psp_arc.read_dict_map_coords_175()
    if len(coords_175) != 5076:
        raise ValueError(f"Unexpected coords_175 size {len(coords_175)} != 5076")
    if coords_175[: 170 * 29] != pc_dic[so5_pc + 8 : so5_pc + 8 + 170 * 29]:
        raise ValueError("PSP sub[5] map coords[0..169] mismatch PC stock dictionary!")

    out_path = shared_art_dir / SHARED_ART_MH_DICT_COORDS
    out_path.write_bytes(coords_175)
    return {
        "file": out_path.name,
        "bytes": len(coords_175),
        "pin_count": 175,
        "stock_170_exact": True,
        "sha256": hashlib.sha256(coords_175).hexdigest(),
    }


def export_menghuo_shared_art(
    pc_ld: CanonicalPcLinkData,
    ps3_ld: CanonicalPs3LinkData,
    ps2_ld: CanonicalPs2LinkData,
    psp_arc: PspCanonicalArchive,
    texconv: Path,
    cache_dir: Path,
    ai_python: Path,
    ai_model: Path,
    shared_art_dir: Path,
    no_ai: bool = False,
) -> dict:
    """Export all language-neutral Meng Huo 2D pure-art assets into work/shared_art/."""
    shared_art_dir.mkdir(parents=True, exist_ok=True)

    pc5 = split_gt1g_textures(lzp2_decompress(pc_ld.load(5)), big_endian=False)
    ps3_6 = split_gt1g_textures(lzp2_decompress(ps3_ld.load(PS3_STATION_LZP)), big_endian=True)
    ps3_148 = split_gt1g_textures(lzp2_decompress(ps3_ld.load(PS3_MH_CHARA_UI)), big_endian=True)
    if len(ps3_148) != 2:
        raise ValueError(f"Expected 2 textures in PS3 #148 chara41.lzp, got {len(ps3_148)}")
    wpn_texs = split_gt1g_textures(lzp2_decompress(ps3_ld.load(PS3_MH_WPN_CARD_T0)), big_endian=True)

    psp16 = psp_arc.read_wpncards()
    w1, h1, psp_t1 = decode_psp_tex_8bpp(psp16, 124 * 12288)
    w2, h2, psp_t2 = decode_psp_tex_8bpp(psp16, 125 * 12288)

    # Decode PS2 #1446[23] (408x216) Jieting stage preview for dictionary tex[31]
    ps2_1446 = ps2_ld.load(1446, decompress=True)
    stage_408s = []
    for p in find_tim2_positions(ps2_1446):
        w, h, rgba = decode_tim2_rgba(ps2_1446, p)
        if (w, h) == (408, 216):
            stage_408s.append((w, h, rgba))
    if len(stage_408s) != 24:
        raise ValueError(f"Expected 24 408x216 previews in PS2 #1446, got {len(stage_408s)}")
    jt_w, jt_h, jt_rgba = stage_408s[23]

    with tempfile.TemporaryDirectory(prefix="sm5_mh_art_") as td:
        tmp = Path(td)

        # Decode raw source textures once
        w0, h0, ps3_t0_full = decode_ps3_g1t_tex_rgba(wpn_texs[0], texconv, tmp, "ps3_wpn41")
        if (w0, h0) != (256, 256):
            raise ValueError(f"Unexpected PS3 wpn_041 size {(w0, h0)}")
        ps3_t0 = crop_rgba(ps3_t0_full, 256, 0, 0, 256, 168)

        wc0, hc0, rc0 = decode_ps3_g1t_tex_rgba(ps3_148[0], texconv, tmp, "ch41_t0")
        wc1, hc1, rc1 = decode_ps3_g1t_tex_rgba(ps3_148[1], texconv, tmp, "ch41_t1")
        if (wc0, hc0) != (1024, 1024) or (wc1, hc1) != (256, 256):
            raise ValueError(f"Unexpected PS3 #148 dims: t0={(wc0, hc0)}, t1={(wc1, hc1)}")

        # Region-adaptive PS3 station Meng Huo dialogue portrait (Asia #6 tex[60] / EU #3 tex[58])
        ps3_dlg_idx = ps3_ld.station_mh_dlg_tex_idx
        _w60, _h60, r60 = decode_ps3_g1t_tex_rgba(ps3_6[ps3_dlg_idx], texconv, tmp, f"ps3_st_{ps3_dlg_idx}")
        mh_dlg_256x128 = crop_rgba(r60, 1024, 256, 10 * 128, 256, 128)

        # Region-adaptive PC #5 station diamond frame (TW tex[27] / EN tex[29], cell 60)
        pc_dia_idx = pc_ld.station_diamond_tex_idx
        t27_pix = pc5[pc_dia_idx][8 : 8 + 1024 * 1024 * 4]
        t27_rgba = bytearray(len(t27_pix))
        t27_rgba[0::4] = t27_pix[2::4]
        t27_rgba[1::4] = t27_pix[1::4]
        t27_rgba[2::4] = t27_pix[0::4]
        t27_rgba[3::4] = t27_pix[3::4]
        frame_128 = crop_rgba(t27_rgba, 1024, 512, 896, 128, 128)

        # Region-adaptive PC #5 station capsule alpha template (TW tex[31] / EN tex[33], cell 0: 64x184)
        pc_cap_idx = pc_ld.station_capsule_tex_idx
        w31, _h31, r31 = decode_pc_g1t_tex_rgba(pc5[pc_cap_idx], texconv, tmp, f"pc5_t{pc_cap_idx}")
        t31_cell0 = crop_rgba(r31, w31, 0, 0, 64, 184)

        mh_head_crop = crop_rgba(rc0, 1024, 80, 8, 520, 520)

        strip_src_w, strip_src_h = 154, 442
        strip_raw = bytearray(crop_rgba(rc0, 1024, 256, 74, strip_src_w, strip_src_h))
        for i in range(0, len(strip_raw), 4):
            a = strip_raw[i + 3] / 255.0
            strip_raw[i + 0] = int(strip_raw[i + 0] * a + 34.0 * (1.0 - a))
            strip_raw[i + 1] = int(strip_raw[i + 1] * a + 30.0 * (1.0 - a))
            strip_raw[i + 2] = int(strip_raw[i + 2] * a + 26.0 * (1.0 - a))
            strip_raw[i + 3] = 255

        csel_crop_w, csel_crop_h = 684, 515
        csel_crop = crop_rgba(rc0, 1024, 16, 12, csel_crop_w, csel_crop_h)

        # Ranking/challenge eye-strip source over exact stock slate-gray bg (119, 136, 132)
        bg_r, bg_g, bg_b = 119.0, 136.0, 132.0
        rk_w, rk_h = 900, 180
        ox, oy = 335 - rk_w // 2, 160
        rk_src = bytearray(rk_w * rk_h * 4)
        for y in range(rk_h):
            sy = oy + y
            for x in range(rk_w):
                sx = ox + x
                di = (y * rk_w + x) * 4
                if 0 <= sx < 1024 and 0 <= sy < 1024:
                    si = (sy * 1024 + sx) * 4
                    a = rc0[si + 3] / 255.0
                    rk_src[di + 0] = int(rc0[si + 0] * a + bg_r * (1.0 - a))
                    rk_src[di + 1] = int(rc0[si + 1] * a + bg_g * (1.0 - a))
                    rk_src[di + 2] = int(rc0[si + 2] * a + bg_b * (1.0 - a))
                    rk_src[di + 3] = 255
                else:
                    rk_src[di : di + 4] = bytes((int(bg_r), int(bg_g), int(bg_b), 255))

        dict_pw, dict_ph = DICT_TEX30_PORTRAIT_RECT[2], DICT_TEX30_PORTRAIT_RECT[3]  # 528x448
        dict_crop = crop_rgba(rc0, 1024, 35, 8, 600, 509)

        # Single consolidated CUDA AI-SR batch for all Meng Huo pure-art assets!
        upscaled, sr_mode = ai_upscale_rgba_tiled_dict(
            {
                "mh_wpn_t0_ps3": (256, 168, bytes(ps3_t0), 512, 336),
                "mh_wpn_t1_psp": (w1, h1, bytes(psp_t1), 512, 336),
                "mh_wpn_t2_psp": (w2, h2, bytes(psp_t2), 512, 336),
                "mh_chara41_t0": (1024, 1024, bytes(rc0), 2048, 2048),
                "mh_chara41_t1": (256, 256, bytes(rc1), 512, 512),
                "pc5_diamond_frame": (128, 128, bytes(frame_128), 256, 256),
                "mh_ps3_dlg_face": (256, 128, bytes(mh_dlg_256x128), 512, 256),
                "mh_diamond_head": (520, 520, bytes(mh_head_crop), 256, 256),
                "mh_charasel_strip_v1": (strip_src_w, strip_src_h, bytes(strip_raw), 128, 368),
                "mh_charasel_portrait_2x": (csel_crop_w, csel_crop_h, bytes(csel_crop), 1360, 1024),
                "mh_challenge_eye_2x": (rk_w, rk_h, bytes(rk_src), 400, 80),
                "mh_dict_portrait_528x448": (600, 509, bytes(dict_crop), dict_pw, dict_ph),
                "sp_dict_jieting_384x224": (jt_w, jt_h, bytes(jt_rgba), DICT_TEX31_THUMB_W, DICT_TEX31_THUMB_H),
            },
            cache_dir, texconv, tmp, ai_python, ai_model, no_ai=no_ai,
        )

        # 1) mh_wpncard.bin (512x1024 DXT5 GT1G tex record for camp tex[52])
        card_sheet = bytearray(512 * 1024 * 4)
        blit_rgba(card_sheet, 512, 1024, upscaled["mh_wpn_t0_ps3"], 512, 336, 0, 0)
        blit_rgba(card_sheet, 512, 1024, upscaled["mh_wpn_t1_psp"], 512, 336, 0, 336)
        blit_rgba(card_sheet, 512, 1024, upscaled["mh_wpn_t2_psp"], 512, 336, 0, 672)
        mh_card_dxt5 = texconv_encode_dxt(texconv, tmp, "mh_wpncard", 512, 1024, bytes(card_sheet), "DXT5")
        mh_wpncard_blob = bytes((0x10, 0x08, 0xA9, 0x00, 0x00, 0x10, 0x01, 0x00)) + mh_card_dxt5
        (shared_art_dir / SHARED_ART_MH_WPNCARD).write_bytes(mh_wpncard_blob)

        # 2) mh_chara41_t0.png (lossless 2048x2048 RGBA, TW card order, y>=1440 cleared!) & mh_chara41_t1.bin
        base0 = bytearray(upscaled["mh_chara41_t0"])
        for y in range(1008):
            dst_off = (y * 2048 + 1440) * 4
            src_off = (y * 512) * 4
            base0[dst_off : dst_off + 512 * 4] = card_sheet[src_off : src_off + 512 * 4]
        base0[1440 * 2048 * 4 :] = b"\x00" * ((2048 - 1440) * 2048 * 4)
        save_rgba_png(shared_art_dir / SHARED_ART_MH_CHARA41_T0, 2048, 2048, bytes(base0))

        t1_rec = bytes((0x10, 0x01, 0x99, 0x00, 0x00, 0x10, 0x01, 0x00)) + rgba_to_bgra(bytes(upscaled["mh_chara41_t1"]))
        (shared_art_dir / SHARED_ART_MH_CHARA41_T1).write_bytes(t1_rec)

        # 3) mh_station_art.rgba (1024x512 RGBA8 raw pixels: regions 0/1/3; nameplate cleared to 0!)
        head_256 = upscaled["mh_diamond_head"]
        frm_256 = upscaled["pc5_diamond_frame"]
        diamond_256 = bytearray(256 * 256 * 4)
        for y in range(256):
            for x in range(256):
                dist = abs(x - 127.5) + abs(y - 127.5)
                i = (y * 256 + x) * 4
                in_diamond = dist <= 108.0 or (y < 128 and dist <= 122.0)
                if in_diamond:
                    hr, hg, hb, ha = head_256[i : i + 4]
                    if y >= 128 and dist > 102.0:
                        ha = int(ha * max(0.0, (108.0 - dist) / 6.0))
                    if dist <= 100.0:
                        fa = ha / 255.0
                        r = int(hr * fa + 36.0 * (1.0 - fa))
                        g = int(hg * fa + 36.0 * (1.0 - fa))
                        b = int(hb * fa + 36.0 * (1.0 - fa))
                        a = 255
                    else:
                        r, g, b, a = hr, hg, hb, ha
                    diamond_256[i : i + 4] = bytes((r, g, b, a))
                fr, fg, fb, fa_b = frm_256[i : i + 4]
                if fa_b > 0 and not (y < 52 and head_256[i + 3] > 200):
                    fa = fa_b / 255.0
                    ba = diamond_256[i + 3] / 255.0
                    na = fa + ba * (1.0 - fa)
                    if na > 1e-6:
                        diamond_256[i + 0] = int((fr * fa + diamond_256[i + 0] * ba * (1.0 - fa)) / na)
                        diamond_256[i + 1] = int((fg * fa + diamond_256[i + 1] * ba * (1.0 - fa)) / na)
                        diamond_256[i + 2] = int((fb * fa + diamond_256[i + 2] * ba * (1.0 - fa)) / na)
                        diamond_256[i + 3] = int(min(255, na * 255.0))

        strip_src = upscaled["mh_charasel_strip_v1"]
        strip_128x368 = bytearray(128 * 368 * 4)

        def _sample_t31_alpha(fx: float, fy: float) -> float:
            x0 = max(0, min(63, int(fx)))
            y0 = max(0, min(183, int(fy)))
            x1 = min(63, x0 + 1)
            y1 = min(183, y0 + 1)
            tx = max(0.0, min(1.0, fx - x0))
            ty = max(0.0, min(1.0, fy - y0))
            a00 = t31_cell0[(y0 * 64 + x0) * 4 + 3]
            a10 = t31_cell0[(y0 * 64 + x1) * 4 + 3]
            a01 = t31_cell0[(y1 * 64 + x0) * 4 + 3]
            a11 = t31_cell0[(y1 * 64 + x1) * 4 + 3]
            return (a00 * (1.0 - tx) + a10 * tx) * (1.0 - ty) + (a01 * (1.0 - tx) + a11 * tx) * ty

        cap_x0, cap_x1, cap_y0, cap_y1, cap_r = 12.0, 113.0, 2.0, 353.0, 14.0
        for y in range(368):
            for x in range(128):
                a_ref = _sample_t31_alpha((x + 0.5) * 0.5 - 0.5, (y + 0.5) * 0.5 - 0.5)
                cx = max(cap_x0 + cap_r, min(cap_x1 - cap_r, float(x)))
                cy = max(cap_y0 + cap_r, min(cap_y1 - cap_r, float(y)))
                sd = ((x - cx) ** 2 + (y - cy) ** 2) ** 0.5 - cap_r
                idx = (y * 128 + x) * 4
                if sd <= 0.5:
                    pr, pg, pb = strip_src[idx], strip_src[idx + 1], strip_src[idx + 2]
                    if sd > -2.5:
                        bevel = 0.35 if (x < 64 and y < 184) else 0.20
                        pr = int(min(255, pr * (1.0 - bevel) + 215.0 * bevel))
                        pg = int(min(255, pg * (1.0 - bevel) + 210.0 * bevel))
                        pb = int(min(255, pb * (1.0 - bevel) + 198.0 * bevel))
                    cov = max(0.0, min(1.0, 0.5 - sd))
                    out_a = max(cov * 255.0, a_ref)
                    if cov < 1.0 and out_a > 1e-3:
                        sh_a = max(0.0, a_ref / 255.0) * (1.0 - cov)
                        tot_a = cov + sh_a
                        pr = int((pr * cov + 18.0 * sh_a) / tot_a)
                        pg = int((pg * cov + 16.0 * sh_a) / tot_a)
                        pb = int((pb * cov + 14.0 * sh_a) / tot_a)
                        out_a = min(255.0, tot_a * 255.0)
                    strip_128x368[idx : idx + 4] = bytes((pr, pg, pb, int(min(255.0, out_a))))
                elif a_ref > 1.0:
                    strip_128x368[idx : idx + 4] = bytes((18, 16, 14, int(min(255.0, a_ref))))

        st_canvas = bytearray(STATION_MH_W * STATION_MH_H * 4)
        blit_rgba(st_canvas, STATION_MH_W, STATION_MH_H, diamond_256, 256, 256, 0, 0)
        blit_rgba(st_canvas, STATION_MH_W, STATION_MH_H, upscaled["mh_ps3_dlg_face"], 512, 256, 256, 0)
        blit_rgba(st_canvas, STATION_MH_W, STATION_MH_H, strip_128x368, 128, 368, 768, 0)
        (shared_art_dir / SHARED_ART_MH_STATION_ART).write_bytes(bytes(st_canvas))

        # 4) mh_charasel_t9.bin (2048x1024 DXT5 GT1G tex record)
        port_2x = bytearray(upscaled["mh_charasel_portrait_2x"])
        fade_h = 116
        y_start = 1024 - fade_h
        for y in range(y_start, 1024):
            f = 0.5 * (1.0 + math.cos(math.pi * ((y - y_start) / float(fade_h))))
            row_off = y * 1360 * 4
            for x in range(1360):
                port_2x[row_off + x * 4 + 3] = int(port_2x[row_off + x * 4 + 3] * f)
        csel_canvas = bytearray(CHARASEL_TEX9_W * CHARASEL_TEX9_H * 4)
        blit_rgba(csel_canvas, CHARASEL_TEX9_W, CHARASEL_TEX9_H, port_2x, 1360, 1024, 0, 0)
        csel_dxt5 = texconv_encode_dxt(texconv, tmp, "mh_csel9", CHARASEL_TEX9_W, CHARASEL_TEX9_H, bytes(csel_canvas), "DXT5")
        csel_t9_blob = make_pc_tex_hdr(0x08, CHARASEL_TEX9_W, CHARASEL_TEX9_H, 1) + csel_dxt5
        (shared_art_dir / SHARED_ART_MH_CHARASEL_T9).write_bytes(csel_t9_blob)

        # 5) mh_rank_t2.bin (512x128 DXT1 GT1G tex record)
        rk_canvas = bytearray(CHALLENGE_TEX2_W * CHALLENGE_TEX2_H * 4)
        bg_px = bytes((int(bg_r), int(bg_g), int(bg_b), 255))
        for i in range(0, len(rk_canvas), 4):
            rk_canvas[i : i + 4] = bg_px
        blit_rgba(rk_canvas, CHALLENGE_TEX2_W, CHALLENGE_TEX2_H, upscaled["mh_challenge_eye_2x"], 400, 80, 0, 0)
        rk_dxt1 = texconv_encode_dxt(texconv, tmp, "mh_chal2", CHALLENGE_TEX2_W, CHALLENGE_TEX2_H, bytes(rk_canvas), "DXT1")
        rk_t2_blob = make_pc_tex_hdr(0x06, CHALLENGE_TEX2_W, CHALLENGE_TEX2_H, 1) + rk_dxt1
        (shared_art_dir / SHARED_ART_MH_RANK_T2).write_bytes(rk_t2_blob)

        # 6) mh_dict_t30.bin (1024x512 BGRA8) & mh_dict_t31.bin (2048x256 BGRA8)
        port_src = upscaled["mh_dict_portrait_528x448"]
        port_graded = bytearray(dict_pw * dict_ph * 4)
        cx, cy = dict_pw * 0.50, dict_ph * 0.41
        rx, ry = dict_pw * 0.43, dict_ph * 0.46
        for y in range(dict_ph):
            if y < 34:
                vy = 0.5 * (1.0 - math.cos(math.pi * (y / 34.0)))
            elif y > 280:
                vy = 0.5 * (1.0 + math.cos(math.pi * min(1.0, (y - 280.0) / 140.0)))
            else:
                vy = 1.0
            dy = (y - cy) / ry
            row = y * dict_pw * 4
            for x in range(dict_pw):
                if x < 80:
                    vx = 0.5 * (1.0 - math.cos(math.pi * (x / 80.0)))
                elif x > dict_pw - 80:
                    vx = 0.5 * (1.0 - math.cos(math.pi * ((dict_pw - 1 - x) / 80.0)))
                else:
                    vx = 1.0
                dx = (x - cx) / rx
                r2 = dx * dx + dy * dy
                if r2 <= 0.62:
                    ve = 1.0
                elif r2 >= 1.18:
                    ve = 0.0
                else:
                    ve = 0.5 * (1.0 + math.cos(math.pi * ((r2 - 0.62) / (1.18 - 0.62))))
                si = row + x * 4
                r, g, b, a = port_src[si], port_src[si + 1], port_src[si + 2], port_src[si + 3]
                lum_lifted = min(255.0, (0.299 * r + 0.587 * g + 0.114 * b) * 0.92 + 12.0)
                port_graded[si + 0] = int(max(0.0, min(255.0, 0.84 * (lum_lifted * 1.05) + 0.16 * r)))
                port_graded[si + 1] = int(max(0.0, min(255.0, 0.84 * (lum_lifted * 0.92) + 0.16 * g)))
                port_graded[si + 2] = int(max(0.0, min(255.0, 0.84 * (lum_lifted * 0.68) + 0.16 * b)))
                port_graded[si + 3] = int(max(0.0, min(204.0, a * 0.80 * vx * vy * ve)))

        canvas30 = bytearray(DICT_TEX30_W * DICT_TEX30_H * 4)
        blit_rgba(canvas30, DICT_TEX30_W, DICT_TEX30_H, port_graded, dict_pw, dict_ph, 0, 0)
        tex30_blob = make_pc_tex_hdr(0x01, DICT_TEX30_W, DICT_TEX30_H, 1) + rgba_to_bgra(bytes(canvas30))
        (shared_art_dir / SHARED_ART_MH_DICT_T30).write_bytes(tex30_blob)

        canvas31 = bytearray(DICT_TEX31_W * DICT_TEX31_H * 4)
        for slot_i, (_dicb_idx, b80, _nm, ps3_bg_eid) in enumerate(DICT_SP_BATTLES):
            if ps3_bg_eid is not None:
                dxt1 = extract_ps3_loadbg_dxt1(ps3_ld, ps3_bg_eid)
                _bw, _bh, bg_rgba = texconv_decode_to_rgba(
                    texconv, tmp, f"dict_bg_{b80}", make_dds_dxt(2048, 1024, "DXT1", dxt1)
                )
                crop_bg = crop_rgba(bg_rgba, 2048, 23, 0, 1234, 720)
                thumb = texconv_resize_rgba(
                    texconv, tmp, f"dict_th_{b80}", 1234, 720, crop_bg, DICT_TEX31_THUMB_W, DICT_TEX31_THUMB_H
                )
            else:
                thumb = upscaled["sp_dict_jieting_384x224"]
            thumb_op = bytearray(thumb)
            thumb_op[3::4] = b"\xFF" * (DICT_TEX31_THUMB_W * DICT_TEX31_THUMB_H)
            blit_rgba(
                canvas31, DICT_TEX31_W, DICT_TEX31_H,
                thumb_op, DICT_TEX31_THUMB_W, DICT_TEX31_THUMB_H,
                slot_i * DICT_TEX31_THUMB_W, 0,
            )
        tex31_blob = make_pc_tex_hdr(0x01, DICT_TEX31_W, DICT_TEX31_H, 1) + rgba_to_bgra(bytes(canvas31))
        (shared_art_dir / SHARED_ART_MH_DICT_T31).write_bytes(tex31_blob)

    coords_info = export_menghuo_dict_map_coords(pc_ld, psp_arc, shared_art_dir)

    return {
        "shared_art_dir": str(shared_art_dir),
        "sr_mode": sr_mode,
        "mh_wpncard": {"file": SHARED_ART_MH_WPNCARD, "bytes": len(mh_wpncard_blob)},
        "mh_chara41_t0": {"file": SHARED_ART_MH_CHARA41_T0, "dims": [2048, 2048], "bottom_cleared": True},
        "mh_chara41_t1": {"file": SHARED_ART_MH_CHARA41_T1, "bytes": len(t1_rec)},
        "mh_charasel_t9": {
            "file": SHARED_ART_MH_CHARASEL_T9,
            "bytes": len(csel_t9_blob),
            "portrait_rect": list(CHARASEL_TEX9_RECT),
            "anchor_x": CHARASEL_MH_ANCHOR_X,
        },
        "mh_dict_t30": {"file": SHARED_ART_MH_DICT_T30, "bytes": len(tex30_blob)},
        "mh_dict_t31": {"file": SHARED_ART_MH_DICT_T31, "bytes": len(tex31_blob)},
        "mh_rank_t2": {
            "file": SHARED_ART_MH_RANK_T2,
            "bytes": len(rk_t2_blob),
            "eye_rect": list(CHALLENGE_TEX2_RECT),
        },
        "mh_station_art": {
            "file": SHARED_ART_MH_STATION_ART,
            "bytes": len(st_canvas),
            "dims": [STATION_MH_W, STATION_MH_H],
            "nameplate_cleared": True,
        },
        "mh_dict_map_coords_175": coords_info,
    }


def main() -> int:
    ap = argparse.ArgumentParser(
        description="Build Layer 1 neutral menghuo_hd.portpak (14 entries) & export Meng Huo shared_art"
    )
    ap.add_argument("--pc-dir", type=Path, default=DEFAULT_PC_TW_DIR)
    ap.add_argument("--ps2-dir", type=Path, default=DEFAULT_PS2_TW_DIR)
    ap.add_argument("--ps3-dir", type=Path, default=DEFAULT_PS3_TW_DIR)
    ap.add_argument("--psp-dir", type=Path, default=DEFAULT_PSP_TW_DIR)
    ap.add_argument("--texconv", type=Path, default=DEFAULT_TEXCONV)
    ap.add_argument("--ai-python", type=Path, default=DEFAULT_AI_PYTHON)
    ap.add_argument("--ai-model", type=Path, default=DEFAULT_AI_UI_MODEL)
    ap.add_argument("--cache-dir", type=Path, default=DEFAULT_MH_CACHE)
    ap.add_argument("--shared-art-dir", type=Path, default=DEFAULT_SHARED_ART_DIR)
    ap.add_argument("--no-ai", action="store_true")
    ap.add_argument("--out-pak", type=Path, default=DEFAULT_OUT_PAK)
    ap.add_argument("--manifest", type=Path, default=DEFAULT_MANIFEST)
    ap.add_argument("--lz4", action="store_true")
    args = ap.parse_args()

    t0 = time.perf_counter()
    if args.psp_dir is None or not args.psp_dir.exists():
        raise FileNotFoundError(
            f"build_common_menghuo.py requires --psp-dir (PSP Special directory or .iso), got: {args.psp_dir}"
        )
    with (
        open_pc_linkdata_canonical(args.pc_dir) as pc_ld,
        open_ps3_linkdata_canonical(args.ps3_dir) as ps3_ld,
        open_ps2_linkdata_canonical(args.ps2_dir) as ps2_ld,
        open_psp_sm4l_optional(args.psp_dir, require_cht=False) as psp_arc,
    ):
        assert psp_arc is not None
        print(
            f"Sources: PC={pc_ld.region} ({pc_ld.prefix}), PS3={ps3_ld.region}, "
            f"PS2={ps2_ld.region}, PSP={psp_arc.region} ({psp_arc.archive_name}, "
            f"experimental={psp_arc.experimental})"
        )
        print("[1/7] Running golden self-checks (BulletData PS3->PC converter & PS3 +125 effg1e base)...")
        bd_golden = verify_bullet_converter_golden(pc_ld.load(1564), ps3_ld.load(5067), pc_ld, ps3_ld)
        print(f"  OK: BulletData golden exact on {bd_golden}/6 rows + bul[4] PS3[252]==PC[239]")

        pak_entries: Dict[int, bytes] = {}

        print("[2/7] Converting Meng Huo HD Body G1M (VID 2110) & 1P/2P G1Ts (VID 2111..2112)...")
        body_g1m = convert_g1m_weapon(ps3_ld.load(PS3_MH_BODY_G1M))
        body_info = validate_pc_g1m_strict(body_g1m, "MH_body:VID2110")
        body_g1t_a = convert_g1t_ps3_to_pc(ps3_ld.load(PS3_MH_BODY_G1T_A), is_minimap=False)
        body_g1t_b = convert_g1t_ps3_to_pc(ps3_ld.load(PS3_MH_BODY_G1T_B), is_minimap=False)
        t_a_info = validate_pc_g1t(body_g1t_a, "MH_body_1P:VID2111")
        t_b_info = validate_pc_g1t(body_g1t_b, "MH_body_2P:VID2112")
        pak_entries[VID_MH_BODY_G1M] = body_g1m
        pak_entries[VID_MH_BODY_G1T_A] = body_g1t_a
        pak_entries[VID_MH_BODY_G1T_B] = body_g1t_b

        print("[3/7] Converting Meng Huo 5-BLK Moveset (VID 2113) & Preview .bin2 (VID 2114)...")
        mh_ms, ms_stats = convert_menghuo_moveset(ps3_ld.load(PS3_MH_MOVESET), MENGHUO_BULLET_REMAP)
        if ms_stats["max_body_bone_id"] >= body_info["n_ids"]:
            raise ValueError(f"Meng Huo max_body_bone_id {ms_stats['max_body_bone_id']} >= body n_ids {body_info['n_ids']}")
        mh_prev = build_preview_bin2(mh_ms, pc_ld.load(PC_PREVIEW_BASE + 0))
        pak_entries[VID_MH_MOVESET] = mh_ms
        pak_entries[VID_MH_PREVIEW] = mh_prev
        ms_stats["bin2_bytes"] = len(mh_prev)

        print("[4/7] Converting 3-Tier HD Stone Pillar Weapons (VID 2115..2120) & Coconut (VID 2123..2124)...")
        wpn_reports = []
        for tier_i in range(3):
            g1m = convert_g1m_weapon(ps3_ld.load(PS3_MH_WPN_G1M[tier_i]))
            g1t = convert_g1t_ps3_to_pc(ps3_ld.load(PS3_MH_WPN_G1T[tier_i]), is_minimap=False)
            vid_m = VID_MH_WPN_G1M_BASE + tier_i
            vid_t = VID_MH_WPN_G1T_BASE + tier_i
            m_info = validate_pc_g1m_strict(g1m, f"MH_Wpn_T{tier_i}:VID{vid_m}")
            t_info = validate_pc_g1t(g1t, f"MH_WpnTex_T{tier_i}:VID{vid_t}")
            pak_entries[vid_m] = g1m
            pak_entries[vid_t] = g1t
            wpn_reports.append({
                "tier": tier_i, "model_id": MENGHUO_WEAPON_MODEL_IDS[tier_i],
                "vid_g1m": vid_m, "vid_g1t": vid_t, "g1m": m_info, "g1t": t_info,
            })

        coco_g1m = convert_g1m_weapon(ps3_ld.load(PS3_MH_COCONUT_G1M))
        coco_g1t = convert_g1t_ps3_to_pc(ps3_ld.load(PS3_MH_COCONUT_G1T), is_minimap=False)
        coco_m_info = validate_pc_g1m_strict(coco_g1m, "MH_Coconut:VID2123")
        coco_t_info = validate_pc_g1t(coco_g1t, "MH_CoconutTex:VID2124")
        pak_entries[VID_MH_COCONUT_G1M] = coco_g1m
        pak_entries[VID_MH_COCONUT_G1T] = coco_g1t

        print("[5/7] Extracting neutral #17 ui/skill_tree.bin (42 officers, 16,464 B)...")
        st_bytes, st_info = build_skill_tree_42(pc_ld, psp_arc)
        pak_entries[17] = st_bytes

        print(f"[6/7] Exporting lossless Meng Huo shared_art & 175 map coords to {args.shared_art_dir}...")
        shared_art_info = export_menghuo_shared_art(
            pc_ld,
            ps3_ld,
            ps2_ld,
            psp_arc,
            args.texconv,
            args.cache_dir,
            args.ai_python,
            args.ai_model,
            args.shared_art_dir,
            no_ai=args.no_ai,
        )
        print(f"  OK: Exported 9 shared_art artifacts (sr_mode={shared_art_info['sr_mode']})")

        # Strict Layer 1 purity contract assertions!
        forbidden_ids = (14, 32, 37, 38, 41, VID_MH_SE_HBW, VID_MH_SE_DBW, VID_MH_CHARA_UI)
        for fid in forbidden_ids:
            if fid in pak_entries:
                raise AssertionError(f"Layer 1 purity violation: ID {fid} must NOT be in menghuo_hd.portpak")
        if len(pak_entries) != 14:
            raise AssertionError(f"Expected exactly 14 pure-neutral entries in menghuo_hd.portpak, got {len(pak_entries)}")

        print(f"[7/7] Writing & verifying {args.out_pak} ({len(pak_entries)} entries)...")
        args.out_pak.parent.mkdir(parents=True, exist_ok=True)
        write_portpak(args.out_pak, pak_entries, use_lz4=args.lz4)
        verify_portpak(args.out_pak)
        pak_sha = hashlib.sha256(args.out_pak.read_bytes()).hexdigest()

        elapsed = round(time.perf_counter() - t0, 2)
        manifest = {
            "layer": 1,
            "pure_neutral": True,
            "sources": {
                "pc_region": pc_ld.region,
                "ps2_region": ps2_ld.region,
                "ps3_region": ps3_ld.region,
                "psp_region": psp_arc.region,
                "psp_archive": psp_arc.archive_name,
                "psp_experimental": bool(psp_arc.experimental),
            },
            "out_pak": str(args.out_pak),
            "out_pak_bytes": args.out_pak.stat().st_size,
            "out_pak_sha256": pak_sha,
            "entry_count": len(pak_entries),
            "entry_ids": sorted(pak_entries.keys()),
            "body": {"g1m": body_info, "g1t_1p": t_a_info, "g1t_2p": t_b_info},
            "moveset": ms_stats,
            "weapons": wpn_reports,
            "coconut": {"model_id": MENGHUO_COCONUT_MODEL_ID, "g1m": coco_m_info, "g1t": coco_t_info},
            "skill_tree": st_info,
            "shared_art": shared_art_info,
            "elapsed_seconds": elapsed,
        }
        args.manifest.parent.mkdir(parents=True, exist_ok=True)
        args.manifest.write_text(json.dumps(manifest, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
        print(
            f"OK: {args.out_pak.name} ({args.out_pak.stat().st_size / (1024*1024):.2f} MB, "
            f"{len(pak_entries)} pure-neutral entries, sha256={pak_sha[:16]}...) built & verified in {elapsed}s!"
        )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
