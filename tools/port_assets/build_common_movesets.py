#!/usr/bin/env python3
"""
build_common_movesets.py - Layer 1 Neutral Movesets, 18 HD Weapons, VFX, Native 299-Row BulletData
                           & Lossless Shared SP Artwork Exporter

Builds:
  1. `_sm5mod/packs/movesets_hd.portpak` (exact 59 pure-neutral entries, 0 localized UI/text):
       - 23 neutral stock overrides (TW LINKDATA_T IDs; runtime remaps +1 on EN):
           #9      common/skill.bin            (42 officers: SP Zhang He/Ling Tong + Meng Huo 49-node)
           #20     camera/wlview.bin           (68 PS3 G1A win/lose cameras)
           #21/#22 effect/effg1tidx + effg1t   (125 textures)
           #24/#25/#26 effect/efffix + effg1e  (291 slots: 8 SP/Yueying + 19 Meng Huo G1FX)
           #1210,#1212,#1213,#1217,#1220,#1230 (6 SP movesets .bin)
           #1275,#1277,#1278,#1282,#1285,#1295 (6 SP preview .bin2)
           #1296   motion/PtnData.bin          (2,784 B)
           #1538   common/WeaponData.bin       (181 rows, 2,896 B)
           #1539   common/WeaponModelData.bin  (6,176 B)
           #1564   common/BulletData.bin       (NATIVE CLEAN 299 rows = 28,704 B:
                                                all 33 stock slots incl. #7/#8/#10/#18/#20/#81 intact;
                                                19 SP rows + 9 Yueying elem 257..265 + 33 Meng Huo 266..298!)
       - 36 pure virtual IDs:
           VID 2000..2017 : 18 3-tier HD weapon G1M (_M1G2300, SM1G strictly validated)
           VID 2050..2067 : 18 3-tier HD weapon G1T (GT1G0500)
  2. Lossless intermediate shared-art files under `_sm5mod/work/shared_art/` (consumed by TW/EN Layer 2
     so each language encodes DXT5 only ONCE with zero generational loss):
       - sp_wpncards_6.bin         (PC GT1G container: 6x 512x1024 DXT5 SP weapon cards for camp tex[46..51])
       - sp_chara_{0..5}_t0.png    (2048x2048 lossless RGBA PNG, TW card order, y>=1440 cleared)
       - sp_chara_{0..5}_t1.bin    (512x512 lossless BGRA8 GT1G tex record)
"""

from __future__ import annotations

import argparse
import hashlib
import json
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from typing import Dict, List, Optional, Tuple

SCRIPT_DIR = Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

from common_constants import (  # noqa: E402
    BULLET_LEGACY_MOD_ROWS,
    BULLET_MH_COUNT,
    BULLET_MH_RELOC_BASE,
    BULLET_MH_RELOC_SLOT7,
    BULLET_NATIVE_ROWS,
    BULLET_ROW_BYTES,
    BULLET_STOCK_ROWS,
    CAMP_STOCK_TEX_IDS,
    DEFAULT_AI_PYTHON,
    DEFAULT_AI_UI_MODEL,
    DEFAULT_PACKS_DIR,
    DEFAULT_PC_TW_DIR,
    DEFAULT_PS2_TW_DIR,
    DEFAULT_PS3_TW_DIR,
    DEFAULT_SHARED_ART_DIR,
    DEFAULT_TEXCONV,
    DEFAULT_WORK_DIR,
    MENGHUO_BULLET_REMAP,
    MENGHUO_COCONUT_MODEL_ID,
    MENGHUO_G1FX_SLOTS,
    MENGHUO_NATIVE_BULLET_SLOTS,
    MENGHUO_OVERRIDE_WEAPON_IDS,
    MENGHUO_PC_DEAD_BULLETS,
    MENGHUO_PROP_BREAK_PS3_BULLETS,
    MENGHUO_PS3_TO_PC_EFF,
    MENGHUO_WEAPON_IDS,
    MENGHUO_WEAPON_MODEL_IDS,
    PC_BODY_G1M_BASE,
    PC_MOVESET_BASE,
    PC_PREVIEW_BASE,
    SHARED_ART_SP_CHARA_T0_FMT,
    SHARED_ART_SP_CHARA_T1_FMT,
    SHARED_ART_SP_WPNCARDS,
    SP_BULLET_EFF_MAP,
    SP_G1FX_SLOTS,
    SP_OFFICERS,
    VID_CHARA_UI_BASE,
    VID_WEAPON_G1M_BASE,
    VID_WEAPON_G1T_BASE,
    YUEYING_ELEM_BULLET_SLOTS,
)
from common_readers import (  # noqa: E402
    CanonicalPcLinkData,
    CanonicalPs2LinkData,
    CanonicalPs3LinkData,
    LinkDataReader,
    PspCanonicalArchive,
    ai_upscale_rgba_tiled_dict,
    blit_rgba,
    build_preview_bin2,
    convert_g1a,
    convert_g1fx_0017_to_0016,
    convert_g1m_weapon,
    convert_g1t_ps3_to_pc,
    convert_moveset_5blk,
    convert_ps3_bullet_row_general,
    crop_rgba,
    decode_ps3_g1t_tex_rgba,
    decode_tim2_rgba,
    find_tim2_positions,
    lzp2_decompress,
    make_dds_dxt,
    open_pc_linkdata_canonical,
    open_ps2_linkdata_canonical,
    open_ps3_linkdata_canonical,
    open_psp_sm4l_optional,
    pack_5blk_le,
    pack_gt1g_0500_le,
    read_hdmod_sm5pak_entry,
    save_rgba_png,
    split_5blk,
    split_anim_block,
    split_gt1g_textures,
    texconv_decode_to_rgba,
    texconv_encode_dxt,
    texconv_resize_rgba,
    validate_pc_g1m_strict,
    validate_pc_g1t,
    validate_pc_xf1g_strict,
    verify_bullet_converter_golden,
    verify_portpak,
    write_portpak,
)

# PS2 LINKDATA[24] weapon card TIM2 images are 128x88 with active card pixels on y=1..80
# and pure transparent padding on y=81..87. Cropping to 128x83 trims 5px of transparent
# bottom padding so T1/T2 align to PS3's 256x168 T0 card (active y=1..164) within <=1-3px
# at 512x336 (zero vertical clipping and zero 7% aspect squish).
PS2_WPNCARD_CROP_W = 128
PS2_WPNCARD_CROP_H = 83
PS3_WPNCARD_BASE_EID = 158  # PS3 canonical TW ID: 158 + cid (256x256 -> crop 256x168)

DEFAULT_CARD_CACHE = DEFAULT_WORK_DIR / "cache" / "m2_wpn_cards_512x1024"
DEFAULT_OUT_PAK = DEFAULT_PACKS_DIR / "movesets_hd.portpak"
DEFAULT_MANIFEST = DEFAULT_PACKS_DIR / "movesets_manifest.json"


# ============================================================================
# wlview.bin (68 PS3 G1A cameras) & Neutral Combat Parameter Tables
# ============================================================================

def build_wlview_68(pc_ld: LinkDataReader, ps3_ld: LinkDataReader) -> Tuple[bytes, dict]:
    pc_wl = pc_ld.load(20)
    ps3_wl = ps3_ld.load(21)

    pc_cnt = struct.unpack_from("<I", pc_wl, 0)[0]
    ps3_cnt = struct.unpack_from(">I", ps3_wl, 0)[0]
    if pc_cnt != 56 or ps3_cnt != 68:
        raise ValueError(f"Unexpected wlview counts: PC={pc_cnt}, PS3={ps3_cnt}")

    conv_entries: List[bytes] = []
    for i in range(ps3_cnt):
        off, sz = struct.unpack_from(">2I", ps3_wl, 4 + i * 8)
        conv_entries.append(convert_g1a(ps3_wl[off : off + sz], strip_bone0=False))

    exact_matches = 0
    for pi in range(pc_cnt):
        if pi in (42, 43):
            continue
        si = pi if pi < 34 else pi + 10
        po, psz = struct.unpack_from("<2I", pc_wl, 4 + pi * 8)
        if conv_entries[si] != pc_wl[po : po + psz]:
            raise ValueError(f"wlview golden mismatch: PC[{pi}] != converted PS3[{si}]")
        exact_matches += 1

    hdr_sz = 4 + ps3_cnt * 8
    out = bytearray(hdr_sz)
    struct.pack_into("<I", out, 0, ps3_cnt)
    cur = hdr_sz
    for i, ent in enumerate(conv_entries):
        struct.pack_into("<2I", out, 4 + i * 8, cur, len(ent))
        out.extend(ent)
        cur += len(ent)
        pad = (-cur) & 3
        if pad:
            out.extend(b"\x00" * pad)
            cur += pad

    return bytes(out), {"count": ps3_cnt, "bytes": len(out), "golden_exact_matches": exact_matches}


def build_ptndata(pc_ld: LinkDataReader, ps3_ld: LinkDataReader) -> bytes:
    pc_blks = [bytearray(b) for b in split_5blk(pc_ld.load(1296), big_endian=False)]
    ps3_blks = split_5blk(ps3_ld.load(4676), big_endian=True)

    if pc_blks[2][10 * 16 + 3] != 22 or ps3_blks[2][10 * 16 + 3] != 41:
        raise ValueError(
            f"Unexpected PtnData b2[10][3]: PC={pc_blks[2][10 * 16 + 3]}, PS3={ps3_blks[2][10 * 16 + 3]}"
        )
    pc_blks[2][10 * 16 + 3] = 41

    for cid, *_ in SP_OFFICERS:
        pc_blks[3][cid * 16 : (cid + 1) * 16] = ps3_blks[3][cid * 16 : (cid + 1) * 16]

    out = pack_5blk_le([bytes(b) for b in pc_blks])
    if len(out) != 2784:
        raise ValueError(f"Unexpected PtnData output size: {len(out)}")
    return out


def build_weapondata(
    pc_ld: CanonicalPcLinkData,
    ps2_ld: CanonicalPs2LinkData,
    *,
    with_menghuo: bool = True,
) -> bytes:
    pc_wd = bytearray(pc_ld.load(1538))
    ps2_wd = ps2_ld.load(14)
    if len(pc_wd) != 2784 or len(ps2_wd) != 2784:
        raise ValueError(f"Unexpected WeaponData sizes: PC={len(pc_wd)}, PS2={len(ps2_wd)}")

    for _cid, name, *_, row_base, model_ids, grip, dual in SP_OFFICERS:
        for t in range(3):
            row = row_base + t
            mid = model_ids[t]
            ps2_row = ps2_wd[row * 16 : (row + 1) * 16]
            exp_l = mid if dual else 0xFF
            exp_r = mid
            if ps2_row[0] != exp_l or ps2_row[1] != exp_r or ps2_row[2] != grip:
                raise ValueError(
                    f"WeaponData[{row}] ({name} T{t}) PS2 mismatch: got {ps2_row[:3].hex()}, "
                    f"expected {bytes((exp_l, exp_r, grip)).hex()}"
                )
            pc_wd[row * 16 + 0] = exp_l
            pc_wd[row * 16 + 1] = exp_r
            pc_wd[row * 16 + 2] = grip

    if not with_menghuo:
        return bytes(pc_wd)

    for t in range(3):
        row = MENGHUO_WEAPON_IDS[t]
        pc_wd[row * 16 + 0] = 0xFF
        pc_wd[row * 16 + 1] = MENGHUO_WEAPON_MODEL_IDS[0]
        pc_wd[row * 16 + 2] = 1

    empty_row = bytes((0xFF, 0xFF)) + b"\x00" * 14
    pc_wd.extend(empty_row * (181 - 174))
    for ov_wid, ov_mid in [
        (MENGHUO_OVERRIDE_WEAPON_IDS[0], MENGHUO_WEAPON_MODEL_IDS[2]),  # 177 -> 149 (Mushroom)
        (MENGHUO_OVERRIDE_WEAPON_IDS[1], MENGHUO_WEAPON_MODEL_IDS[1]),  # 180 -> 148 (Palm Tree)
    ]:
        pc_wd[ov_wid * 16 + 0] = 0xFF
        pc_wd[ov_wid * 16 + 1] = ov_mid
        pc_wd[ov_wid * 16 + 2] = 1
        pc_wd[ov_wid * 16 + 3] = 60
    return bytes(pc_wd)


def build_weaponmodeldata(
    pc_ld: CanonicalPcLinkData,
    ps2_ld: CanonicalPs2LinkData,
    ps3_ld: CanonicalPs3LinkData,
    *,
    with_menghuo: bool = True,
) -> bytes:
    pc_wmd = bytearray(pc_ld.load(1539))
    ps2_wmd = ps2_ld.load(15)
    ps3_wmd = ps3_ld.load(5030)
    if len(pc_wmd) != 6176 or len(ps2_wmd) != 6176:
        raise ValueError(f"Unexpected WeaponModelData sizes: PC={len(pc_wmd)}, PS2={len(ps2_wmd)}")

    for _cid, name, *_, model_ids, _grip, _dual in SP_OFFICERS:
        for t, mid in enumerate(model_ids):
            ps2_row = ps2_wmd[mid * 32 : (mid + 1) * 32]
            if t == 0:
                f_ps2 = struct.unpack_from("<8f", ps2_row, 0)
                f_ps3 = struct.unpack_from(">8f", ps3_wmd, mid * 32)
                if f_ps2 != f_ps3:
                    raise ValueError(f"WeaponModelData[{mid}] ({name} T0) PS2 != PS3: {f_ps2} vs {f_ps3}")
            pc_wmd[mid * 32 : (mid + 1) * 32] = ps2_row

    if with_menghuo:
        for pc_mid, ps3_mid in [
            (MENGHUO_WEAPON_MODEL_IDS[0], 126),
            (MENGHUO_WEAPON_MODEL_IDS[1], 127),
            (MENGHUO_WEAPON_MODEL_IDS[2], 128),
            (MENGHUO_COCONUT_MODEL_ID, 204),
        ]:
            floats = struct.unpack_from(">8f", ps3_wmd, ps3_mid * 32)
            struct.pack_into("<8f", pc_wmd, pc_mid * 32, *floats)

    return bytes(pc_wmd)


def build_skill_bin(
    pc_ld: CanonicalPcLinkData,
    ps2_ld: CanonicalPs2LinkData,
    psp_arc: Optional[PspCanonicalArchive],
    *,
    with_menghuo: bool = True,
) -> bytes:
    pc_sk = bytearray(pc_ld.load(9))
    ps2_sk = ps2_ld.load(5)
    if len(pc_sk) != 2464 or len(ps2_sk) != 2464:
        raise ValueError(f"Unexpected skill.bin sizes: PC={len(pc_sk)}, PS2={len(ps2_sk)}")

    for cid, slot_idx, exp_old, exp_new in [(20, 9, 16, 20), (27, 13, 16, 27)]:
        off, _sz = struct.unpack_from("<2I", pc_sk, 4 + cid * 8)
        if pc_sk[off + slot_idx] != exp_old or ps2_sk[off + slot_idx] != exp_new:
            raise ValueError(
                f"skill[{cid}][{slot_idx}] mismatch: PC={pc_sk[off + slot_idx]}, PS2={ps2_sk[off + slot_idx]}"
            )
        pc_sk[off + slot_idx] = exp_new

    if not with_menghuo:
        return bytes(pc_sk)

    if psp_arc is None:
        raise ValueError("build_skill_bin(with_menghuo=True) requires a valid PSP Special archive")

    psp_sk = psp_arc.read_skill_bin()
    if len(psp_sk) != 2524 or struct.unpack_from("<I", psp_sk, 0)[0] != 42:
        raise ValueError(f"Unexpected PSP skill.bin: len={len(psp_sk)}")
    mh_off, mh_sz = struct.unpack_from("<2I", psp_sk, 4 + 41 * 8)
    if mh_sz != 49:
        raise ValueError(f"Unexpected Meng Huo skill count {mh_sz} != 49")
    mh_row = psp_sk[mh_off : mh_off + 52]

    out = bytearray(4 + 42 * 8 + 42 * 52)
    struct.pack_into("<I", out, 0, 42)
    data_base = 4 + 42 * 8
    for cid in range(41):
        old_off, old_sz = struct.unpack_from("<2I", pc_sk, 4 + cid * 8)
        new_off = data_base + cid * 52
        struct.pack_into("<2I", out, 4 + cid * 8, new_off, old_sz)
        out[new_off : new_off + 52] = pc_sk[old_off : old_off + 52]
    mh_new_off = data_base + 41 * 52
    struct.pack_into("<2I", out, 4 + 41 * 8, mh_new_off, mh_sz)
    out[mh_new_off : mh_new_off + 52] = mh_row
    return bytes(out)


# ============================================================================
# Particle VFX (#21/#22, #24/#25/#26) & Native Clean 299-Row BulletData (#1564)
# ============================================================================

def build_effg1t_and_idx(pc_ld: LinkDataReader, ps3_ld: LinkDataReader) -> Tuple[bytes, bytes, dict]:
    pc_tidx = pc_ld.load(21)
    pc_g1t = pc_ld.load(22)
    ps3_tidx = ps3_ld.load(22)
    ps3_g1t = ps3_ld.load(23)

    po0, ps0 = struct.unpack_from("<2I", pc_tidx, 8)
    po1, ps1 = struct.unpack_from("<2I", pc_tidx, 16)
    so0, ss0 = struct.unpack_from(">2I", ps3_tidx, 8)

    pc_sub0_texs = split_gt1g_textures(pc_g1t[po0 : po0 + ps0], big_endian=False)
    pc_sub1_raw = pc_g1t[po1 : po1 + ps1]
    ps3_sub0_texs = split_gt1g_textures(ps3_g1t[so0 : so0 + ss0], big_endian=True)
    if len(pc_sub0_texs) != 122 or len(ps3_sub0_texs) != 125:
        raise ValueError(f"Unexpected effg1t sub[0] counts: PC={len(pc_sub0_texs)}, PS3={len(ps3_sub0_texs)}")

    appended = []
    for idx in range(122, 125):
        t = ps3_sub0_texs[idx]
        mips_ps3 = t[0] & 0xF
        fmt = t[1]
        dim = t[2]
        pc_hdr = bytes(((mips_ps3 << 4), fmt, dim, 0x00, 0x11, 0x11, 0x21, 0x00))
        appended.append(pc_hdr + t[8:])

    new_sub0 = pack_gt1g_0500_le(pc_sub0_texs + appended)
    pad0 = (-len(new_sub0)) & 0xF
    sub1_off = len(new_sub0) + pad0
    new_g1t = new_sub0 + (b"\x00" * pad0) + pc_sub1_raw
    pad_end = (-len(new_g1t)) & 0xF
    if pad_end:
        new_g1t += b"\x00" * pad_end

    new_tidx = struct.pack("<8I", 2, 0, 0, len(new_sub0), sub1_off, len(pc_sub1_raw), 0, 0)
    return new_tidx, new_g1t, {
        "sub0_count": 125,
        "sub0_bytes": len(new_sub0),
        "sub1_off": sub1_off,
        "sub1_bytes": len(pc_sub1_raw),
        "total_bytes": len(new_g1t),
    }


def build_effg1e_and_efffix(pc_ld: LinkDataReader, ps3_ld: LinkDataReader) -> Tuple[bytes, bytes, bytes, dict]:
    pc_fidx = pc_ld.load(23)
    pc_fix = bytearray(pc_ld.load(24))
    pc_eidx = pc_ld.load(25)
    pc_g1e = pc_ld.load(26)
    ps3_fix = ps3_ld.load(25)
    ps3_eidx = ps3_ld.load(26)
    ps3_g1e = ps3_ld.load(27)

    pc_cnt = struct.unpack_from("<I", pc_eidx, 0)[0]
    if pc_cnt != 291:
        raise ValueError(f"Expected PC effg1e count=291, got {pc_cnt}")

    seg1_off = struct.unpack_from("<I", pc_fidx, 16)[0]
    if seg1_off != 512:
        raise ValueError(f"Unexpected efffix seg1 offset {seg1_off}")

    slots: List[bytes] = []
    for s in range(pc_cnt):
        o, sz = struct.unpack_from("<2I", pc_eidx, 8 + s * 8)
        slots.append(pc_g1e[o : o + sz])

    slot_reports = []
    used_target_slots = set()
    for pc_slot, ps3_slot, (pool_cnt, pool_flags), eff_id, label in SP_G1FX_SLOTS:
        cur_cnt, _cur_fl = struct.unpack_from("<2I", pc_fix, seg1_off + pc_slot * 8)
        if cur_cnt != 0:
            raise ValueError(f"Target PC effg1e slot {pc_slot} ({label}) has stock pool_cnt={cur_cnt} != 0!")
        po, psz = struct.unpack_from(">2I", ps3_eidx, 8 + ps3_slot * 8)
        conv = convert_g1fx_0017_to_0016(ps3_g1e[po : po + psz])
        validate_pc_xf1g_strict(conv, f"SP:{label}:PC{pc_slot}")
        slots[pc_slot] = conv
        struct.pack_into("<2I", pc_fix, seg1_off + pc_slot * 8, pool_cnt, pool_flags)
        used_target_slots.add(pc_slot)
        slot_reports.append({
            "pc_slot": pc_slot, "ps3_slot": ps3_slot, "bullet_eff_id": eff_id,
            "pool": [pool_cnt, pool_flags], "bytes": len(conv), "label": label,
        })

    for pc_slot, ps3_slot, label in MENGHUO_G1FX_SLOTS:
        if pc_slot in used_target_slots:
            raise ValueError(f"Meng Huo G1FX slot {pc_slot} collides with SP!")
        cur_cnt, _cur_fl = struct.unpack_from("<2I", pc_fix, seg1_off + pc_slot * 8)
        if cur_cnt != 0:
            raise ValueError(f"Target Meng Huo effg1e slot {pc_slot} has stock pool_cnt={cur_cnt} != 0!")
        ps3_pool_cnt, ps3_pool_fl = struct.unpack_from(">2I", ps3_fix, 512 + ps3_slot * 8)
        if ps3_pool_cnt == 0:
            raise ValueError(f"PS3 G1FX slot {ps3_slot} ({label}) has pool_cnt=0 in PS3 efffix!")
        po, psz = struct.unpack_from(">2I", ps3_eidx, 8 + ps3_slot * 8)
        conv = convert_g1fx_0017_to_0016(ps3_g1e[po : po + psz])
        validate_pc_xf1g_strict(conv, f"MH:{label}:PC{pc_slot}")
        slots[pc_slot] = conv
        struct.pack_into("<2I", pc_fix, seg1_off + pc_slot * 8, ps3_pool_cnt, ps3_pool_fl)
        used_target_slots.add(pc_slot)
        slot_reports.append({
            "pc_slot": pc_slot, "ps3_slot": ps3_slot, "bullet_eff_id": pc_slot - 124,
            "pool": [ps3_pool_cnt, ps3_pool_fl], "bytes": len(conv), "label": label,
        })

    new_eidx = bytearray(8 + pc_cnt * 8)
    struct.pack_into("<2I", new_eidx, 0, pc_cnt, 0)
    new_g1e = bytearray()
    for s, blob in enumerate(slots):
        off = len(new_g1e)
        struct.pack_into("<2I", new_eidx, 8 + s * 8, off, len(blob))
        new_g1e.extend(blob)
        pad = (-len(new_g1e)) & 0xF
        if pad:
            new_g1e.extend(b"\x00" * pad)

    return bytes(pc_fix), bytes(new_eidx), bytes(new_g1e), {
        "slot_count": pc_cnt,
        "effg1e_bytes": len(new_g1e),
        "injected_slots": slot_reports,
    }


def build_bulletdata_native(
    pc_ld: CanonicalPcLinkData,
    ps2_ld: CanonicalPs2LinkData,
    ps3_ld: CanonicalPs3LinkData,
    *,
    with_menghuo: bool = True,
    yueying_pierce_light: bool = False,
) -> Tuple[bytes, dict]:
    """Build zero-collision #1564 BulletData.bin:
      - with_menghuo=True  (3-ISO): 299 rows (28,704 B):
          0..255 stock (all 33 legacy MH slots intact + 19 SP rows) + 256 sentinel +
          257..265 9 Yueying elem + 266..298 33 Meng Huo PS3 rows (row 272 == PS3[258]).
      - with_menghuo=False (2-ISO): 266 rows (25,536 B):
          0..255 stock (all 33 legacy MH slots intact + 19 SP rows) + 256 sentinel +
          257..265 9 Yueying elem (0 Meng Huo rows).
    """
    pc_bd_stock = pc_ld.load(1564)
    ps2_bd = ps2_ld.load(919)
    ps3_bd = ps3_ld.load(5067)
    if len(pc_bd_stock) != BULLET_STOCK_ROWS * BULLET_ROW_BYTES or len(ps2_bd) != BULLET_STOCK_ROWS * BULLET_ROW_BYTES:
        raise ValueError(f"Unexpected BulletData sizes: PC={len(pc_bd_stock)}, PS2={len(ps2_bd)}")

    total_rows = BULLET_NATIVE_ROWS if with_menghuo else BULLET_LEGACY_MOD_ROWS
    pc_bd = bytearray(total_rows * BULLET_ROW_BYTES)
    pc_bd[: len(pc_bd_stock)] = pc_bd_stock

    # 1) 19 M2 SP rows (strictly disjoint from all 33 MENGHUO_PC_DEAD_BULLETS!)
    for row, target_eff in sorted(SP_BULLET_EFF_MAP.items()):
        if row in MENGHUO_PC_DEAD_BULLETS:
            raise RuntimeError(f"SP bullet {row} unexpectedly overlaps MENGHUO_PC_DEAD_BULLETS")
        if row == 139:
            new_row = bytearray(
                convert_ps3_bullet_row_general(
                    ps3_bd[row * 96 : (row + 1) * 96],
                    eff_slot_map={274: 271},
                )
            )
            if new_row[0x28:0x33] != bytes.fromhex("ff0000ff0000ffffff0aff"):
                raise ValueError(f"B[139] alignment self-check failed: {new_row[0x28:0x33].hex()}")
        else:
            new_row = bytearray(ps2_bd[row * 96 : (row + 1) * 96])
        new_row[81] = target_eff
        if yueying_pierce_light and row in (12, 58):
            f40 = struct.unpack_from("<I", new_row, 0x40)[0]
            struct.pack_into("<I", new_row, 0x40, f40 | 0x20)
        pc_bd[row * 96 : (row + 1) * 96] = new_row

    # 2) 9 Yueying elemental bladebow rows at 257..265
    elem_rows = []
    for pc_slot, ps2_src, target_eff, _label in YUEYING_ELEM_BULLET_SLOTS:
        if not (257 <= pc_slot < BULLET_MH_RELOC_BASE):
            raise ValueError(f"Invalid Yueying elemental bullet slot {pc_slot}")
        new_row = bytearray(ps2_bd[ps2_src * 96 : (ps2_src + 1) * 96])
        new_row[81] = target_eff
        if yueying_pierce_light and pc_slot in (257, 258, 259):
            f40 = struct.unpack_from("<I", new_row, 0x40)[0]
            struct.pack_into("<I", new_row, 0x40, f40 | 0x20)
        pc_bd[pc_slot * 96 : (pc_slot + 1) * 96] = new_row
        elem_rows.append(pc_slot)

    # 3) Optional 33 Meng Huo PS3 bullets natively placed at 266..298 (zero collision with 0..255!)
    mh_native_rows = []
    if with_menghuo:
        for native_slot, ps3_b, _legacy_b in MENGHUO_NATIVE_BULLET_SLOTS:
            conv_row = bytearray(
                convert_ps3_bullet_row_general(
                    ps3_bd[ps3_b * 96 : (ps3_b + 1) * 96],
                    eff_slot_map=MENGHUO_PS3_TO_PC_EFF,
                    bullet_remap=MENGHUO_BULLET_REMAP,
                )
            )
            if conv_row[0x4E] != 0x00 or conv_row[0x4F] != 0xFF:
                raise ValueError(
                    f"Meng Huo PS3[{ps3_b}] -> native[{native_slot}] has unexpected chain bullets "
                    f"({conv_row[0x4E]:#x}, {conv_row[0x4F]:#x})"
                )
            if ps3_b in MENGHUO_PROP_BREAK_PS3_BULLETS:
                f40_cur = struct.unpack_from("<I", conv_row, 0x40)[0]
                struct.pack_into("<I", conv_row, 0x40, f40_cur | 0x2000)
            pc_bd[native_slot * 96 : (native_slot + 1) * 96] = conv_row
            mh_native_rows.append(native_slot)

    # Strict self-checks matching src/content/content_moveset.c positive dual-signature fast path!
    if len(pc_bd) != total_rows * BULLET_ROW_BYTES:
        raise RuntimeError(f"Expected {total_rows * BULLET_ROW_BYTES} B, got {len(pc_bd)}")
    for dead_slot in MENGHUO_PC_DEAD_BULLETS:
        if pc_bd[dead_slot * 96 : (dead_slot + 1) * 96] != pc_bd_stock[dead_slot * 96 : (dead_slot + 1) * 96]:
            raise RuntimeError(f"Stock bullet slot #{dead_slot} was unexpectedly modified!")

    bul7_f40 = struct.unpack_from("<I", pc_bd, 7 * 96 + 0x40)[0]
    bul7_dur = pc_bd[7 * 96 + 0x0E]
    if bul7_f40 != 0x00000800 or bul7_dur != 0x3C:
        raise RuntimeError(f"Stock Bullet[7] signature unexpected: f40={bul7_f40:#010x} dur={bul7_dur:#x}")

    bul272_sig = None
    if with_menghuo:
        bul272_f40 = struct.unpack_from("<I", pc_bd, BULLET_MH_RELOC_SLOT7 * 96 + 0x40)[0]
        bul272_dur = pc_bd[BULLET_MH_RELOC_SLOT7 * 96 + 0x0E]
        if bul272_f40 != 0x00000111 or bul272_dur != 0xFF:
            raise RuntimeError(f"Meng Huo Bullet[272] signature unexpected: f40={bul272_f40:#010x} dur={bul272_dur:#x}")
        bul272_sig = {"f40": f"0x{bul272_f40:08X}", "dur": bul272_dur}

    return bytes(pc_bd), {
        "row_count": total_rows,
        "menghuo_enabled": bool(with_menghuo),
        "native_299_clean": bool(with_menghuo),
        "clean_266_base": not bool(with_menghuo),
        "stock_33_intact": True,
        "bul7_sig": {"f40": f"0x{bul7_f40:08X}", "dur": bul7_dur},
        "bul272_sig": bul272_sig,
        "updated_sp_rows": sorted(SP_BULLET_EFF_MAP.keys()),
        "yueying_elem_rows": sorted(elem_rows),
        "menghuo_native_rows": [BULLET_MH_RELOC_BASE, BULLET_MH_RELOC_BASE + BULLET_MH_COUNT - 1] if with_menghuo else [],
        "yueying_pierce_light": bool(yueying_pierce_light),
        "bytes": len(pc_bd),
    }


def build_bulletdata_299_native(
    pc_ld: CanonicalPcLinkData,
    ps2_ld: CanonicalPs2LinkData,
    ps3_ld: CanonicalPs3LinkData,
    yueying_pierce_light: bool = False,
) -> Tuple[bytes, dict]:
    return build_bulletdata_native(
        pc_ld, ps2_ld, ps3_ld, with_menghuo=True, yueying_pierce_light=yueying_pierce_light
    )


# ============================================================================
# Lossless Shared SP Artwork Exporter (work/shared_art/)
# ============================================================================

def _upscale_weapon_cards_2x(
    src_rgba_map: Dict[str, bytes],
    cache_dir: Path,
    texconv: Path,
    ai_python: Path,
    ai_model: Path,
    no_ai: bool = False,
    card_source: str = "ref_39_new_weapons",
) -> Tuple[Dict[str, bytes], str]:
    cache_dir.mkdir(parents=True, exist_ok=True)
    all_cached = True
    src_hashes = {k: hashlib.sha256(v).hexdigest()[:16] for k, v in src_rgba_map.items()}
    meta_path = cache_dir / "cache_meta.json"
    if (not no_ai) and meta_path.exists():
        try:
            meta = json.loads(meta_path.read_text(encoding="utf-8"))
        except (OSError, ValueError):
            meta = {}
        if (
            isinstance(meta, dict)
            and meta.get("src_hashes") == src_hashes
            and meta.get("mode") == "ai_dat2_2x"
            and meta.get("card_source") == card_source
        ):
            expected_bytes = 512 * 1024 * 4
            for k in src_rgba_map:
                cpath = cache_dir / f"{k}_512x1024.rgba"
                if (not cpath.is_file()) or cpath.stat().st_size != expected_bytes:
                    all_cached = False
                    break
        else:
            all_cached = False
    else:
        all_cached = False

    if all_cached:
        return {k: (cache_dir / f"{k}_512x1024.rgba").read_bytes() for k in src_rgba_map}, "ai_dat2_2x(cached)"

    if (not no_ai) and ai_python.exists() and ai_model.exists():
        with tempfile.TemporaryDirectory() as td:
            tdp = Path(td)
            for k, rgba in src_rgba_map.items():
                (tdp / f"{k}_in.rgba").write_bytes(rgba)
            helper = tdp / "run_sr.py"
            helper.write_text(
                """import sys
from pathlib import Path
import numpy as np
import torch
from PIL import Image
import spandrel

td = Path(sys.argv[1])
out_dir = Path(sys.argv[2])
model_path = Path(sys.argv[3])
names = sys.argv[4:]

desc = spandrel.ModelLoader(device="cuda").load_from_file(model_path)
model = desc.model.eval().float().cuda()

for name in names:
    raw = (td / f"{name}_in.rgba").read_bytes()
    arr = np.frombuffer(raw, dtype=np.uint8).reshape(512, 256, 4)
    rgb = arr[:, :, :3].copy()
    alpha = arr[:, :, 3].copy()
    mask = alpha > 0
    for _ in range(4):
        h, w, _ = rgb.shape
        for dy, dx in [(-1, 0), (1, 0), (0, -1), (0, 1)]:
            sy = slice(max(0, -dy), h - max(0, dy))
            sx = slice(max(0, -dx), w - max(0, dx))
            dy_s = slice(max(0, dy), h - max(0, -dy))
            dx_s = slice(max(0, dx), w - max(0, -dx))
            fill = (~mask[dy_s, dx_s]) & mask[sy, sx]
            rgb[dy_s, dx_s][fill] = rgb[sy, sx][fill]
            mask[dy_s, dx_s] |= fill
    with torch.no_grad():
        ten = torch.from_numpy(rgb).permute(2, 0, 1).unsqueeze(0).float().cuda() / 255.0
        out4 = model(ten).clamp(0, 1).squeeze(0).permute(1, 2, 0).cpu().numpy()
    if not np.isfinite(out4).all():
        raise RuntimeError(f"Non-finite AI SR output on {name}")
    u8 = (out4 * 255.0 + 0.5).astype(np.uint8)
    rgb2 = Image.fromarray(u8, "RGB").resize((512, 1024), Image.Resampling.LANCZOS)
    alp2 = Image.fromarray(alpha, "L").resize((512, 1024), Image.Resampling.BICUBIC)
    rgba2 = Image.merge("RGBA", (*rgb2.split(), alp2)).tobytes()
    (out_dir / f"{name}_512x1024.rgba").write_bytes(rgba2)
""",
                encoding="utf-8",
            )
            proc = subprocess.run(
                [str(ai_python), str(helper), str(tdp), str(cache_dir), str(ai_model), *src_rgba_map.keys()],
                capture_output=True,
                text=True,
            )
            if proc.returncode == 0:
                meta_path.write_text(
                    json.dumps(
                        {"mode": "ai_dat2_2x", "card_source": card_source, "src_hashes": src_hashes},
                        indent=2,
                    ),
                    encoding="utf-8",
                )
                return {k: (cache_dir / f"{k}_512x1024.rgba").read_bytes() for k in src_rgba_map}, "ai_dat2_2x"
            print(f"  WARN: AI SR failed ({proc.stderr.strip()[:200]}), falling back to texconv CUBIC")

    out_map: Dict[str, bytes] = {}
    with tempfile.TemporaryDirectory() as td:
        tdp = Path(td)
        for k, rgba in src_rgba_map.items():
            out_map[k] = bytes(texconv_resize_rgba(texconv, tdp, k, 256, 512, rgba, 512, 1024))
    return out_map, "texconv_cubic_2x"


def _build_official_sp_weapon_cards(
    ps2_ld: CanonicalPs2LinkData,
    ps3_ld: CanonicalPs3LinkData,
    texconv: Path,
    cache_dir: Path,
    ai_python: Path,
    ai_model: Path,
    no_ai: bool = False,
) -> Tuple[Dict[str, bytes], str]:
    """Synthesize all 6 SP 512x1024 weapon card sheets strictly from official retail discs:
      - T0 (y=0..336)   : PS3 Empires LINKDATA[158 + cid] (256x168 HD crop) -> 512x336
      - T1 (y=336..672) : PS2 Special LINKDATA[24][cid*3 + 1] (128x88 -> crop 128x83) -> 512x336
      - T2 (y=672..1008): PS2 Special LINKDATA[24][cid*3 + 2] (128x88 -> crop 128x83) -> 512x336
    Each tier is upscaled independently via ai_upscale_rgba_tiled_dict (content-hashed cache
    isolated under cache_dir/'ps3_ps2_official') or texconv CUBIC when AI is unavailable.
    """
    ps2_24 = ps2_ld.load(24)
    tim2_pos = find_tim2_positions(ps2_24)
    if len(tim2_pos) != 123:
        raise ValueError(f"Expected 123 TIM2 weapon cards in PS2 LINKDATA[24], got {len(tim2_pos)}")

    sr_items: Dict[str, Tuple[int, int, bytes, int, int]] = {}
    with tempfile.TemporaryDirectory(prefix="sm5_sp_official_cards_") as td:
        tdp = Path(td)
        for cid, name, *_ in SP_OFFICERS:
            ps3_texs = split_gt1g_textures(lzp2_decompress(ps3_ld.load(PS3_WPNCARD_BASE_EID + cid)), big_endian=True)
            w0, h0, r0_full = decode_ps3_g1t_tex_rgba(ps3_texs[0], texconv, tdp, f"ps3_wpn_{cid}")
            if (w0, h0) != (256, 256):
                raise ValueError(f"Unexpected PS3[{PS3_WPNCARD_BASE_EID + cid}] card dim {(w0, h0)} for {name}")
            t0_crop = crop_rgba(r0_full, 256, 0, 0, 256, 168)
            sr_items[f"sp_off_{name}_t0"] = (256, 168, bytes(t0_crop), 512, 336)

            for tier in (1, 2):
                w2, h2, r2_full = decode_tim2_rgba(ps2_24, tim2_pos[cid * 3 + tier])
                if (w2, h2) != (128, 88):
                    raise ValueError(f"Unexpected PS2[24][{cid * 3 + tier}] card dim {(w2, h2)} for {name} T{tier}")
                # Guard: ensure no visible pixels are clipped below PS2_WPNCARD_CROP_H
                clipped_a = max(
                    r2_full[(y * w2 + x) * 4 + 3]
                    for y in range(PS2_WPNCARD_CROP_H, h2)
                    for x in range(w2)
                )
                if clipped_a != 0:
                    raise ValueError(
                        f"PS2[24][{cid * 3 + tier}] ({name} T{tier}) has non-zero alpha={clipped_a} below y={PS2_WPNCARD_CROP_H}"
                    )
                tk_crop = crop_rgba(r2_full, 128, 0, 0, PS2_WPNCARD_CROP_W, PS2_WPNCARD_CROP_H)
                sr_items[f"sp_off_{name}_t{tier}"] = (
                    PS2_WPNCARD_CROP_W,
                    PS2_WPNCARD_CROP_H,
                    bytes(tk_crop),
                    512,
                    336,
                )

        upscaled, sr_mode = ai_upscale_rgba_tiled_dict(
            sr_items,
            cache_dir / "ps3_ps2_official",
            texconv,
            tdp,
            ai_python,
            ai_model,
            no_ai=no_ai,
        )

    cards_512: Dict[str, bytes] = {}
    for _cid, name, *_ in SP_OFFICERS:
        sheet = bytearray(512 * 1024 * 4)
        blit_rgba(sheet, 512, 1024, upscaled[f"sp_off_{name}_t0"], 512, 336, 0, 0)
        blit_rgba(sheet, 512, 1024, upscaled[f"sp_off_{name}_t1"], 512, 336, 0, 336)
        blit_rgba(sheet, 512, 1024, upscaled[f"sp_off_{name}_t2"], 512, 336, 0, 672)
        cards_512[name] = bytes(sheet)
    return cards_512, sr_mode


def export_sp_shared_art(
    pc_ld: CanonicalPcLinkData,
    ps2_ld: CanonicalPs2LinkData,
    ps3_ld: CanonicalPs3LinkData,
    ref_ld_dir: Optional[Path],
    hd_ui_pak: Optional[Path],
    texconv: Path,
    cache_dir: Path,
    ai_python: Path,
    ai_model: Path,
    shared_art_dir: Path,
    no_ai: bool = False,
    no_ref: bool = False,
) -> dict:
    """Export pure-art SP weapon cards & lossless 2048x2048 RGBA chara bases into work/shared_art/:
      - sp_wpncards_6.bin      : PC GT1G container of 6x 512x1024 DXT5 weapon cards (camp tex[46..51])
      - sp_chara_{0..5}_t0.png : 2048x2048 lossless RGBA PNG (portrait + TW-order cards; y>=1440 cleared!)
      - sp_chara_{0..5}_t1.bin : 512x512 lossless BGRA8 GT1G texture record (1,048,584 B)
    """
    shared_art_dir.mkdir(parents=True, exist_ok=True)

    ref39_path = (ref_ld_dir / "39.bin") if (ref_ld_dir is not None and not no_ref) else None
    if ref39_path is not None and ref39_path.is_file():
        src39_texs = split_gt1g_textures(lzp2_decompress(ref39_path.read_bytes()), big_endian=False)
        card_src_lbl = "ref_39_new_weapons"
        src_rgba_map: Dict[str, bytes] = {}
        with tempfile.TemporaryDirectory(prefix="sm5_sp_cards_") as td:
            tdp = Path(td)
            for o_idx, (_cid, name, *_) in enumerate(SP_OFFICERS):
                t = src39_texs[CAMP_STOCK_TEX_IDS[o_idx]]
                dds = make_dds_dxt(256, 512, "DXT5", t[8:])
                w, h, rgba = texconv_decode_to_rgba(texconv, tdp, f"card_{name}", dds)
                if (w, h) != (256, 512):
                    raise ValueError(f"Unexpected weapon card dim {(w, h)} for {name}")
                src_rgba_map[name] = bytes(rgba)
        cards_512, sr_mode = _upscale_weapon_cards_2x(
            src_rgba_map,
            cache_dir,
            texconv,
            ai_python,
            ai_model,
            no_ai=no_ai,
            card_source=card_src_lbl,
        )
    else:
        card_src_lbl = "ps3_ps2_official"
        cards_512, sr_mode = _build_official_sp_weapon_cards(
            ps2_ld,
            ps3_ld,
            texconv,
            cache_dir,
            ai_python,
            ai_model,
            no_ai=no_ai,
        )

    # 1) Encode 6x 512x1024 DXT5 SP weapon cards -> sp_wpncards_6.bin (PC GT1G container)
    card_tex_records: List[bytes] = []
    with tempfile.TemporaryDirectory(prefix="sm5_sp_camp_") as td:
        tdp = Path(td)
        for _cid, name, *_ in SP_OFFICERS:
            dxt5 = texconv_encode_dxt(texconv, tdp, f"camp_{name}", 512, 1024, cards_512[name], "DXT5")
            hdr = bytes((0x10, 0x08, 0xA9, 0x00, 0x00, 0x10, 0x01, 0x00))
            card_tex_records.append(hdr + dxt5)

    wpncards_gt1g = pack_gt1g_0500_le(card_tex_records)
    wpncards_path = shared_art_dir / SHARED_ART_SP_WPNCARDS
    wpncards_path.write_bytes(wpncards_gt1g)

    # 2) Export 6x lossless 2048x2048 RGBA PNG (y>=1440 cleared!) + 512x512 lossless BGRA8 tex[1]
    use_hd_pak = hd_ui_pak is not None and hd_ui_pak.is_file()
    chara_reports = []
    with tempfile.TemporaryDirectory(prefix="sm5_sp_chara_") as td:
        tdp = Path(td)
        for o_idx, (cid, name, *_) in enumerate(SP_OFFICERS):
            stock_eid = 113 + cid
            vid = VID_CHARA_UI_BASE + o_idx
            stock_texs = split_gt1g_textures(lzp2_decompress(pc_ld.load(stock_eid)), big_endian=False)

            hd0 = read_hdmod_sm5pak_entry(hd_ui_pak, stock_eid, 0) if use_hd_pak else None
            if hd0 and hd0[0] == 2048 and hd0[1] == 2048 and hd0[2] == 1:
                bgra0 = hd0[3][: 2048 * 2048 * 4]
                base0_rgba = bytearray(len(bgra0))
                base0_rgba[0::4] = bgra0[2::4]
                base0_rgba[1::4] = bgra0[1::4]
                base0_rgba[2::4] = bgra0[0::4]
                base0_rgba[3::4] = bgra0[3::4]
                p0_src = "hdmod_2048_ai"
            else:
                dds0 = make_dds_dxt(1024, 1024, "DXT5", stock_texs[0][8:])
                _w, _h, r0 = texconv_decode_to_rgba(texconv, tdp, f"ch0_{name}", dds0)
                base0_rgba = texconv_resize_rgba(texconv, tdp, f"ch0r_{name}", 1024, 1024, bytes(r0), 2048, 2048)
                p0_src = "pc_cubic_2048"

            # Composite 512x1008 weapon cards (TW green/orange/blue order) into (1440..1952, 0..1008)
            card_buf = cards_512[name]
            for y in range(1008):
                dst_off = (y * 2048 + 1440) * 4
                src_off = (y * 512) * 4
                base0_rgba[dst_off : dst_off + 512 * 4] = card_buf[src_off : src_off + 512 * 4]

            # Clear bottom killed-banner calligraphy strip (y=1440..2048) for 100% language neutrality!
            base0_rgba[1440 * 2048 * 4 :] = b"\x00" * ((2048 - 1440) * 2048 * 4)

            t0_png_path = shared_art_dir / SHARED_ART_SP_CHARA_T0_FMT.format(idx=o_idx)
            save_rgba_png(t0_png_path, 2048, 2048, bytes(base0_rgba))

            hd1 = read_hdmod_sm5pak_entry(hd_ui_pak, stock_eid, 1) if use_hd_pak else None
            if hd1 and hd1[0] == 1024 and hd1[1] == 1024 and hd1[2] == 1:
                bgra1 = hd1[3][: 1024 * 1024 * 4]
                rgba1 = bytearray(len(bgra1))
                rgba1[0::4] = bgra1[2::4]
                rgba1[1::4] = bgra1[1::4]
                rgba1[2::4] = bgra1[0::4]
                rgba1[3::4] = bgra1[3::4]
                rgba1_512 = texconv_resize_rgba(texconv, tdp, f"ch1_{name}", 1024, 1024, bytes(rgba1), 512, 512)
                p1_src = "hdmod_1024_to_512_bgra"
            else:
                bgra1 = stock_texs[1][8 : 8 + 256 * 256 * 4]
                rgba1 = bytearray(len(bgra1))
                rgba1[0::4] = bgra1[2::4]
                rgba1[1::4] = bgra1[1::4]
                rgba1[2::4] = bgra1[0::4]
                rgba1[3::4] = bgra1[3::4]
                rgba1_512 = texconv_resize_rgba(texconv, tdp, f"ch1_{name}", 256, 256, bytes(rgba1), 512, 512)
                p1_src = "pc_256_to_512_bgra"

            bgra1_512 = bytearray(len(rgba1_512))
            bgra1_512[0::4] = rgba1_512[2::4]
            bgra1_512[1::4] = rgba1_512[1::4]
            bgra1_512[2::4] = rgba1_512[0::4]
            bgra1_512[3::4] = rgba1_512[3::4]
            t1_rec = bytes((0x10, 0x01, 0x99, 0x00, 0x00, 0x10, 0x01, 0x00)) + bytes(bgra1_512)
            t1_path = shared_art_dir / SHARED_ART_SP_CHARA_T1_FMT.format(idx=o_idx)
            t1_path.write_bytes(t1_rec)

            chara_reports.append({
                "idx": o_idx,
                "cid": cid,
                "name": name,
                "target_vid": vid,
                "t0_png": t0_png_path.name,
                "t0_src": p0_src,
                "t0_bottom_cleared": True,
                "t1_bin": t1_path.name,
                "t1_src": p1_src,
                "t1_bytes": len(t1_rec),
            })

    return {
        "shared_art_dir": str(shared_art_dir),
        "card_source": card_src_lbl,
        "sr_mode": sr_mode,
        "sp_wpncards_6": {
            "file": wpncards_path.name,
            "bytes": len(wpncards_gt1g),
            "sha256": hashlib.sha256(wpncards_gt1g).hexdigest(),
            "count": len(card_tex_records),
        },
        "sp_chara": chara_reports,
    }


# ============================================================================
# Golden Self-Test
# ============================================================================

def run_golden_self_check(pc_ld: LinkDataReader, ps3_ld: LinkDataReader) -> dict:
    g1m_checks = {}
    for label, pc_id, ps3_id in [
        ("ZhaoYun", 1307, 4687),
        ("XiahouDun", 1316, 4696),
        ("HuangZhong", 1328, 4708),
        ("CaoCao", 1337, 4717),
    ]:
        pm = pc_ld.load(pc_id)
        cm = convert_g1m_weapon(ps3_ld.load(ps3_id))
        info = validate_pc_g1m_strict(cm, f"golden:{label}")

        def get_chunks(b: bytes) -> Dict[bytes, bytes]:
            _, _, _, h, _, nc = struct.unpack_from("<4s4sIIII", b, 0)
            p, d = h, {}
            for _ in range(nc):
                t, _v, s = struct.unpack_from("<4s4sI", b, p)
                d[t] = b[p : p + s]
                p += s
            return d

        pd, cd = get_chunks(pm), get_chunks(cm)
        if pd[b"FM1G"] != cd[b"FM1G"]:
            raise ValueError(f"Golden {label} FM1G mismatch")
        if b"LLOC" in pd and pd[b"LLOC"] != cd[b"LLOC"]:
            raise ValueError(f"Golden {label} LLOC mismatch")
        if b"ONUN" in pd and pd[b"ONUN"] != cd[b"ONUN"]:
            raise ValueError(f"Golden {label} ONUN mismatch")
        p_info = validate_pc_g1m_strict(pm, f"pc:{label}")
        if info["submesh_flags"] != p_info["submesh_flags"]:
            raise ValueError(f"Golden {label} 0x10008 flags mismatch")
        g1m_checks[label] = {"chunks": info["chunks"], "submesh_flags": info["submesh_flags"]}

    pc0_b2 = split_anim_block(split_5blk(pc_ld.load(1190), False)[2], False)[1]
    ps30_b2 = split_anim_block(split_5blk(ps3_ld.load(4487), True)[2], True)[1]
    if convert_g1a(ps30_b2[0], strip_bone0=True) != pc0_b2[0]:
        raise ValueError("Golden Zhao Yun B2 anim[0] G1A mismatch after bone[0] strip!")
    exact_g1a = sum(
        1 for i in range(512)
        if pc0_b2[i] and ps30_b2[i] and convert_g1a(ps30_b2[i], strip_bone0=True) == pc0_b2[i]
    )

    pc_eidx, pc_g1e = pc_ld.load(25), pc_ld.load(26)
    ps3_eidx, ps3_g1e = ps3_ld.load(26), ps3_ld.load(27)
    g1fx_exact = 0
    for s in (0, 1, 3, 14, 15, 19):
        po, ps = struct.unpack_from("<2I", pc_eidx, 8 + s * 8)
        so, ss = struct.unpack_from(">2I", ps3_eidx, 8 + s * 8)
        conv_fx = convert_g1fx_0017_to_0016(ps3_g1e[so : so + ss])
        if conv_fx != pc_g1e[po : po + ps]:
            raise ValueError(f"Golden G1FX slot {s} mismatch!")
        validate_pc_xf1g_strict(conv_fx, f"golden:PC{s}")
        g1fx_exact += 1

    bd_golden = verify_bullet_converter_golden(pc_ld.load(1564), ps3_ld.load(5067), pc_ld, ps3_ld)
    return {
        "g1m_golden": g1m_checks,
        "zhaoyun_g1a_exact_matches": exact_g1a,
        "g1fx_golden_exact": g1fx_exact,
        "bullet_golden_exact": bd_golden,
    }


def main() -> int:
    ap = argparse.ArgumentParser(
        description="Build Layer 1 neutral movesets_hd.portpak (59 entries; 266-row base or 299-row Meng Huo) & export SP shared_art"
    )
    ap.add_argument("--pc-dir", type=Path, default=DEFAULT_PC_TW_DIR)
    ap.add_argument("--ps3-dir", type=Path, default=DEFAULT_PS3_TW_DIR)
    ap.add_argument("--ps2-dir", type=Path, default=DEFAULT_PS2_TW_DIR)
    ap.add_argument(
        "--psp-dir",
        type=Path,
        default=None,
        help="Optional PSP Special directory or .iso (omitting enables 2-ISO base mode without Meng Huo)",
    )
    ap.add_argument(
        "--without-menghuo",
        action="store_true",
        help="Force 2-ISO 41-officer Special mode (0 PSP reads, 41-row skill.bin, 266-row BulletData)",
    )
    ap.add_argument(
        "--ref-linkdata-dir",
        type=Path,
        default=None,
        help="Optional external _ref linkdata dir (default: None -> official PS3+PS2 cards & PS3 HD T0 models)",
    )
    ap.add_argument(
        "--no-ref",
        action="store_true",
        help="Ignore --ref-linkdata-dir even if provided; strictly use official PS3/PS2 disc assets",
    )
    ap.add_argument(
        "--hd-ui-pak",
        type=Path,
        default=None,
        help="Optional _hdmod 00_core_ui_font.sm5pak for pre-upscaled 2048x2048 portrait base",
    )
    ap.add_argument("--texconv", type=Path, default=DEFAULT_TEXCONV)
    ap.add_argument("--ai-python", type=Path, default=DEFAULT_AI_PYTHON)
    ap.add_argument("--ai-model", type=Path, default=DEFAULT_AI_UI_MODEL)
    ap.add_argument("--card-cache", type=Path, default=DEFAULT_CARD_CACHE)
    ap.add_argument("--shared-art-dir", type=Path, default=DEFAULT_SHARED_ART_DIR)
    ap.add_argument("--no-ai", action="store_true")
    ap.add_argument("--fallback-t0", action="store_true")
    ap.add_argument("--yueying-pierce-light", action="store_true")
    ap.add_argument("--out-pak", type=Path, default=DEFAULT_OUT_PAK)
    ap.add_argument("--manifest", type=Path, default=DEFAULT_MANIFEST)
    ap.add_argument("--lz4", action="store_true")
    args = ap.parse_args()

    with_menghuo = (not args.without_menghuo) and (args.psp_dir is not None)
    use_ref_models = (not args.no_ref) and (not args.fallback_t0) and (args.ref_linkdata_dir is not None)

    t0 = time.perf_counter()
    with (
        open_pc_linkdata_canonical(args.pc_dir) as pc_ld,
        open_ps3_linkdata_canonical(args.ps3_dir) as ps3_ld,
        open_ps2_linkdata_canonical(args.ps2_dir) as ps2_ld,
    ):
        psp_arc: Optional[PspCanonicalArchive] = (
            open_psp_sm4l_optional(args.psp_dir, require_cht=False) if with_menghuo else None
        )
        try:
            mode_lbl = "3-ISO full (42 officers incl. Meng Huo)" if with_menghuo else "2-ISO base (41 officers, 0 PSP)"
            print(
                f"Sources: PC={pc_ld.region} ({pc_ld.prefix}), PS3={ps3_ld.region}, "
                f"PS2={ps2_ld.region}, PSP={psp_arc.region if psp_arc else 'disabled'} | Mode: {mode_lbl}"
            )
            print("[1/7] Running golden benchmark self-checks (PC vs PS3)...")
            golden_info = run_golden_self_check(pc_ld, ps3_ld)
            print(
                f"  OK: G1M exact 4/4; ZhaoYun B2 G1A exact={golden_info['zhaoyun_g1a_exact_matches']}; "
                f"G1FX exact={golden_info['g1fx_golden_exact']}/6; BulletData exact={golden_info['bullet_golden_exact']}/6"
            )

            pak_entries: Dict[int, bytes] = {}
            officer_reports = []
            weapon_reports = []

            print("[2/7] Converting 6 Special officer PS3 HD movesets & .bin2 previews...")
            pc_bin2_template = pc_ld.load(PC_PREVIEW_BASE + 0)
            for cid, name, ps3_ms_id, *_ in SP_OFFICERS:
                pc_body = pc_ld.load(PC_BODY_G1M_BASE + cid)
                pc_body_info = validate_pc_g1m_strict(pc_body, f"pc_body:{name}")

                pc_ms, ms_stats = convert_moveset_5blk(ps3_ld.load(ps3_ms_id))
                if ms_stats["max_body_bone_id"] >= pc_body_info["n_ids"]:
                    raise ValueError(
                        f"{name}: max_body_bone_id {ms_stats['max_body_bone_id']} >= PC body n_ids {pc_body_info['n_ids']}"
                    )
                pc_prev = build_preview_bin2(pc_ms, pc_bin2_template)
                pak_entries[PC_MOVESET_BASE + cid] = pc_ms
                pak_entries[PC_PREVIEW_BASE + cid] = pc_prev
                ms_stats["cid"] = cid
                ms_stats["name"] = name
                ms_stats["pc_body_n_ids"] = pc_body_info["n_ids"]
                ms_stats["bin2_bytes"] = len(pc_prev)
                officer_reports.append(ms_stats)

            print("[3/7] Converting & SM1G-validating 18 3-tier HD weapons (VID 2000..2017 / 2050..2067)...")
            ref_t12_used = 0
            ps3_t0_fallback_used = 0
            for o_idx, (cid, name, _ms, ps3_m, ps3_t, r_m1, r_m2, r_t1, r_t2, _wrow, mids, _grip, _dual) in enumerate(SP_OFFICERS):
                t0_g1m = convert_g1m_weapon(ps3_ld.load(ps3_m))
                t0_g1t = convert_g1t_ps3_to_pc(ps3_ld.load(ps3_t), is_minimap=False)
                tier_specs = [(0, "T0(PS3)", t0_g1m, t0_g1t)]
                for tier_i, (rm_id, rt_id) in enumerate([(r_m1, r_t1), (r_m2, r_t2)], start=1):
                    rm_path = (args.ref_linkdata_dir / f"{rm_id}.bin") if use_ref_models else None
                    rt_path = (args.ref_linkdata_dir / f"{rt_id}.bin") if use_ref_models else None
                    if rm_path is not None and rt_path is not None and rm_path.is_file() and rt_path.is_file():
                        tier_specs.append((tier_i, f"T{tier_i}(HD_MR)", rm_path.read_bytes(), rt_path.read_bytes()))
                        ref_t12_used += 1
                    else:
                        tier_specs.append((tier_i, f"T{tier_i}(PS3_T0_FALLBACK)", t0_g1m, t0_g1t))
                        ps3_t0_fallback_used += 1

                for tier_i, src_lbl, g1m_bytes, g1t_bytes in tier_specs:
                    vid_m = VID_WEAPON_G1M_BASE + o_idx * 3 + tier_i
                    vid_t = VID_WEAPON_G1T_BASE + o_idx * 3 + tier_i
                    m_info = validate_pc_g1m_strict(g1m_bytes, f"{name}:T{tier_i}:VID{vid_m}")
                    t_info = validate_pc_g1t(g1t_bytes, f"{name}:T{tier_i}:VID{vid_t}")
                    pak_entries[vid_m] = g1m_bytes
                    pak_entries[vid_t] = g1t_bytes
                    weapon_reports.append({
                        "cid": cid, "name": name, "tier": tier_i, "model_id": mids[tier_i],
                        "source": src_lbl, "vid_g1m": vid_m, "vid_g1t": vid_t,
                        "g1m": m_info, "g1t": t_info,
                    })

            if ref_t12_used == 12:
                weapon_model_mode = "ref_hd_mr"
            elif ref_t12_used == 0:
                weapon_model_mode = "ps3_t0"
            else:
                weapon_model_mode = "mixed"

            print("[4/7] Building neutral tables (#9 skill, #20 wlview, #1296 PtnData, #1538 WeaponData, #1539 WeaponModelData)...")
            wl_bytes, wl_info = build_wlview_68(pc_ld, ps3_ld)
            pak_entries[9] = build_skill_bin(pc_ld, ps2_ld, psp_arc, with_menghuo=with_menghuo)
            pak_entries[20] = wl_bytes
            pak_entries[1296] = build_ptndata(pc_ld, ps3_ld)
            pak_entries[1538] = build_weapondata(pc_ld, ps2_ld, with_menghuo=with_menghuo)
            pak_entries[1539] = build_weaponmodeldata(pc_ld, ps2_ld, ps3_ld, with_menghuo=with_menghuo)

            bd_label = "NATIVE CLEAN 299-row" if with_menghuo else "CLEAN 266-row base"
            print(f"[5/7] Building VFX (#21/22/24/25/26) & {bd_label} #1564 BulletData...")
            tidx_bytes, effg1t_bytes, effg1t_info = build_effg1t_and_idx(pc_ld, ps3_ld)
            efffix_bytes, eidx_bytes, effg1e_bytes, effg1e_info = build_effg1e_and_efffix(pc_ld, ps3_ld)
            bd_bytes, bd_info = build_bulletdata_native(
                pc_ld, ps2_ld, ps3_ld,
                with_menghuo=with_menghuo,
                yueying_pierce_light=args.yueying_pierce_light,
            )
            pak_entries[21] = tidx_bytes
            pak_entries[22] = effg1t_bytes
            pak_entries[24] = efffix_bytes
            pak_entries[25] = eidx_bytes
            pak_entries[26] = effg1e_bytes
            pak_entries[1564] = bd_bytes
            print(
                f"  #1564 BulletData.bin: {len(bd_bytes):,} B ({bd_info['row_count']} rows; "
                f"stock #7={bd_info['bul7_sig']}, MH #272={bd_info['bul272_sig']})"
            )

            print(f"[6/7] Exporting lossless SP shared_art to {args.shared_art_dir}...")
            shared_art_info = export_sp_shared_art(
                pc_ld,
                ps2_ld,
                ps3_ld,
                args.ref_linkdata_dir,
                args.hd_ui_pak,
                args.texconv,
                args.card_cache,
                args.ai_python,
                args.ai_model,
                args.shared_art_dir,
                no_ai=args.no_ai,
                no_ref=args.no_ref,
            )
            print(
                f"  OK: sp_wpncards_6.bin ({shared_art_info['sp_wpncards_6']['bytes']:,} B, "
                f"src={shared_art_info['card_source']}, {shared_art_info['sr_mode']}) "
                f"+ 6x lossless 2048^2 RGBA sp_chara_{{0..5}}_t0.png + 6x 512^2 BGRA t1.bin"
            )

            # Strict Layer 1 purity contract assertions!
            if 39 in pak_entries:
                raise AssertionError("Layer 1 purity violation: #39 camp_t.lzp must NOT be in movesets_hd.portpak")
            for vid in range(VID_CHARA_UI_BASE, VID_CHARA_UI_BASE + 6):
                if vid in pak_entries:
                    raise AssertionError(f"Layer 1 purity violation: VID {vid} must NOT be in movesets_hd.portpak")
            if len(pak_entries) != 59:
                raise AssertionError(f"Expected exactly 59 pure-neutral entries in movesets_hd.portpak, got {len(pak_entries)}")

            print(f"[7/7] Writing & verifying {args.out_pak} ({len(pak_entries)} entries)...")
            args.out_pak.parent.mkdir(parents=True, exist_ok=True)
            write_portpak(args.out_pak, pak_entries, use_lz4=args.lz4)
            verify_portpak(args.out_pak)
            pak_sha = hashlib.sha256(args.out_pak.read_bytes()).hexdigest()

            elapsed = round(time.perf_counter() - t0, 2)
            manifest = {
                "layer": 1,
                "pure_neutral": True,
                "menghuo_enabled": bool(with_menghuo),
                "weapon_card_source": shared_art_info["card_source"],
                "weapon_model_mode": weapon_model_mode,
                "sources": {
                    "pc_region": pc_ld.region,
                    "ps2_region": ps2_ld.region,
                    "ps3_region": ps3_ld.region,
                    "psp_region": psp_arc.region if psp_arc else None,
                    "psp_archive": psp_arc.archive_name if psp_arc else None,
                    "psp_experimental": bool(psp_arc.experimental) if psp_arc else False,
                },
                "out_pak": str(args.out_pak),
                "out_pak_bytes": args.out_pak.stat().st_size,
                "out_pak_sha256": pak_sha,
                "entry_count": len(pak_entries),
                "entry_ids": sorted(pak_entries.keys()),
                "golden": golden_info,
                "officers": officer_reports,
                "weapons": weapon_reports,
                "wlview": wl_info,
                "vfx": {"effg1t": effg1t_info, "effg1e": effg1e_info, "bulletdata": bd_info},
                "shared_art": shared_art_info,
                "elapsed_seconds": elapsed,
            }
            args.manifest.parent.mkdir(parents=True, exist_ok=True)
            args.manifest.write_text(json.dumps(manifest, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
            print(
                f"OK: {args.out_pak.name} ({args.out_pak.stat().st_size / (1024*1024):.2f} MB, "
                f"{len(pak_entries)} pure-neutral entries, mh={with_menghuo}, cards={shared_art_info['card_source']}, "
                f"models={weapon_model_mode}, sha256={pak_sha[:16]}...) built & verified in {elapsed}s!"
            )
        finally:
            if psp_arc is not None:
                psp_arc.close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
