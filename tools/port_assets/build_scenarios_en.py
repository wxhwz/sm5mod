#!/usr/bin/env python3
"""
build_scenarios_en.py - PS2 Special EN -> EN PC (DW6_WIN) Scenario, Voice & Text Offline Builder

Builds:
  1. packs_en/scenarios_en.portpak (exact EN PC LINKDATA_UK entry IDs + virtual IDs):
     - EN[3]       : Extended voiceidx.bin (4,601 entries: 0..4015 stock EN PC voice.bin offsets;
                     4016..4600 virtual offsets >= 168,847,296 into packs_en/voice_ext.bin).
     - EN[6]       : Extended ui/loading_e.mes (105 entries: 0..49 stock EN + 50..62 PS2 EN Special
                     + 63..103 EN officer bios + 104 'From OFFICERS').
     - EN[9]       : Patched common/unittype.bin (467 x 72B: rows 315/323/326..330 from PS2 EN #4,
                     Yueying [40].u32[1]=0, Yi Ji relocated 41->331, Meng Huo official stats at [41]).
     - EN[32]      : Extended ui/snsel_e.mes (63 official EN scenario descriptions from PS2 EN #1460).
     - EN[201..245]: Minimal pure-PC Yi Ji (41->331) patch on the 11 vanilla EN scenarios that reference Yi Ji.
     - VID 3600..3644 : 45 PC-Enhanced SP hybrid EN scenarios (PS2 EN[65..109] + M8.2 seg1 officer restore
                        + Chibi/Hefei gimmick remap + Xiapi EV[43] fix + voice remap).
     - VID 2260..2272 : 13 Special EN scenarios (PS2 EN[115..127] + unittype/voice remap).
  2. packs_en/voice_ext.bin:
     - 585 transcoded KOVS clips (48kHz mono Ogg Vorbis + 32B KOVS + 256B XOR) from PS2 Special EN
       LINKVOI.BIN (513 battle lines PS2 3677..4189 -> PC 4016..4528 + 72 Musou narrations 4529..4600).
  3. packs_en/scenarios_en_manifest.json:
     - Full SHA-256 and per-scenario audit summary.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import hashlib
import json
import os
import re
import struct
import sys
import time
from pathlib import Path
from typing import Dict, List, Optional, Tuple, Union

SCRIPT_DIR = Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

try:
    from .common_constants import (
        DEFAULT_FFMPEG,
        DEFAULT_PACKS_EN_DIR,
        DEFAULT_PC_EN_DIR as DEFAULT_EN_PC_DIR,
        DEFAULT_PS2_EN_DIR,
        DEFAULT_WORK_DIR,
        MENGHUO_MODEL_ID,
        MENGHUO_MOTION_ID,
        MENGHUO_NAME_ID,
        MENGHUO_VOICE_GROUP,
        MENGHUO_WEAPON_GROUP,
        PC_EN_ENTRY_COUNT,
        PS2_EN_ENTRY_COUNT,
        YIJI_NEW_NAME_ID,
        YIJI_NEW_UNITTYPE_ROW,
    )
    from .common_readers import (
        PcLinkArchive,
        Ps2LinkArchive,
        PspCanonicalArchive,
        open_psp_sm4l_optional,
        parse_str_table,
        reassemble_koei_container,
        rebuild_str_table,
        transcode_spu2_to_kovs,
        verify_portpak,
        write_portpak,
    )
    from .iso_source import VirtualSource
except ImportError:
    from common_constants import (  # noqa: E402
        DEFAULT_FFMPEG,
        DEFAULT_PACKS_EN_DIR,
        DEFAULT_PC_EN_DIR as DEFAULT_EN_PC_DIR,
        DEFAULT_PS2_EN_DIR,
        DEFAULT_WORK_DIR,
        MENGHUO_MODEL_ID,
        MENGHUO_MOTION_ID,
        MENGHUO_NAME_ID,
        MENGHUO_VOICE_GROUP,
        MENGHUO_WEAPON_GROUP,
        PC_EN_ENTRY_COUNT,
        PS2_EN_ENTRY_COUNT,
        YIJI_NEW_NAME_ID,
        YIJI_NEW_UNITTYPE_ROW,
    )
    from common_readers import (  # noqa: E402
        PcLinkArchive,
        Ps2LinkArchive,
        PspCanonicalArchive,
        open_psp_sm4l_optional,
        parse_str_table,
        reassemble_koei_container,
        rebuild_str_table,
        transcode_spu2_to_kovs,
        verify_portpak,
        write_portpak,
    )
    from iso_source import VirtualSource  # noqa: E402

DEFAULT_OUT_PAK = DEFAULT_PACKS_EN_DIR / "scenarios_en.portpak"
DEFAULT_OUT_VOICE = DEFAULT_PACKS_EN_DIR / "voice_ext.bin"
DEFAULT_MANIFEST = DEFAULT_PACKS_EN_DIR / "scenarios_en_manifest.json"
DEFAULT_APPEND_VOICES = DEFAULT_WORK_DIR / "en_mh_voices_53.bin"

# Exact EN PC LINKDATA_UK entry IDs (Layer 2 stores exact target EXE IDs, no shift)
EN_VID_VOICEIDX = 3
EN_VID_LOADING_MES = 6
EN_VID_UNITTYPE = 9
EN_VID_SNSEL_MES = 32
EN_VID_VANILLA_SCEN_BASE = 201  # EN[201..245] = 00sn_e.bin .. 44sn_e.bin
EN_VID_VOICE_BIN = 1571         # EN[1571] = sound/voice/voice.bin (168,847,296 B)

# Language-independent virtual IDs
VID_SCENARIO_BASE = 2260        # scen 50..62 -> 2260..2272 (13 Special scenarios)
VID_VANILLA_SP_BASE = 3600      # scen 0..44  -> 3600..3644 (45 PC-Enhanced SP hybrid packs)

EN_PC_VOICE_STOCK_SIZE_EXPECTED = 168847296
PC_STOCK_VOICE_KEEP = 4016      # EN PC stock voiceidx has 4,016 entries (0..4015)
PS2_VOICE_TOTAL = 4601          # PS2 Special EN LINKVOI.IDX has 4,601 entries (0..4600)

# Verified EN PC vs PS2 Special EN LINKVOI layout (identical to TW):
#   PS2[   0..3676] == PC[   0..3676] (0 shift)
#   PS2[3677..4189] == 513 NEW Special battle voices -> mapped to PC[4016..4528] (+339)
#   PS2[4190..4528] == PC[3677..4015] (+513 shifted original unit/narration voices)
#   PS2[4529..4600] == 72 NEW Special Musou narrations -> mapped to PC[4529..4600]
PS2_VOICE_INSERT_START = 3677
PS2_VOICE_INSERT_END = 4189
PS2_VOICE_SHIFT = 513
PS2_VOICE_NEW_TO_PC_DELTA = PC_STOCK_VOICE_KEEP - PS2_VOICE_INSERT_START  # +339
PS2_VOICE_NARR_NEW_START = 4529

# Verified condition & action opcode dword lengths
COND_LEN: Dict[int, int] = {
    0: 4, 10: 6, 20: 5, 30: 4, 40: 2, 50: 4, 60: 3, 70: 4, 80: 4, 90: 5,
    100: 6, 110: 8, 120: 4, 130: 7, 140: 6, 150: 8, 160: 7, 170: 6, 180: 4, 190: 4,
    270: 4, 290: 4, 300: 5, 310: 4, 320: 5, 330: 2,
    340: 6, 350: 4, 360: 8, 370: 7, 380: 5,
    10000: 4, 10001: 6,
}

ACT_LEN: Dict[int, int] = {
    0: 2, 10: 3, 20: 6, 30: 3, 40: 3, 50: 2, 60: 2, 70: 2, 90: 2, 100: 2,
    110: 2, 120: 3, 130: 3, 140: 3, 150: 2, 160: 2, 170: 2, 190: 2, 200: 2, 210: 4,
    220: 12, 230: 4, 240: 2, 250: 3, 260: 4, 270: 3, 280: 3, 290: 3, 300: 5, 310: 4,
    320: 9, 330: 3, 340: 4, 350: 3, 380: 2, 390: 4, 400: 3, 410: 2, 420: 2, 430: 5,
    440: 3, 450: 3, 460: 3, 470: 3, 480: 3, 490: 3, 500: 3, 510: 3, 520: 3, 530: 2,
    540: 2, 550: 2, 560: 3, 570: 2, 580: 1, 590: 3, 600: 3,
    620: 3, 630: 3, 640: 2, 650: 4, 660: 12, 670: 4, 680: 5, 690: 4, 700: 3, 710: 3,
    720: 3, 730: 2, 740: 2,
    10000: 8, 10001: 5, 10002: 4, 10003: 4, 10004: 5,
}

ACT_UNITTYPE_PARAM: Dict[int, int] = {
    280: 2, 460: 1, 470: 1, 590: 1,
    10002: 3, 10003: 2, 10004: 3,
}

_CHIBI_ACT570_REMAP: Dict[int, int] = {
    0: 31, 1: 0, 2: 32, 3: 1, 4: 33, 5: 2,
    6: 3, 7: 4, 9: 6, 10: 7, 12: 24,
    13: 25, 14: 26, 15: 27, 16: 28, 17: 29, 18: 30,
    19: 34, 20: 8,
}
_CHIBI_COND270_REMAP: Dict[int, int] = {7: 31, 10: 10}
_HEFEI_NEW_ACT570_REMAP: Dict[int, int] = {0: 0, 1: 1, 2: 2, 3: 3, 4: 4, 6: 4, 7: 5, 8: 6}
_HEFEI_NEW_COND270_REMAP: Dict[int, int] = {0: 0, 1: 1, 2: 2, 3: 3, 6: 4}

SCEN_ACT570_REMAP: Dict[int, Dict[int, int]] = {
    15: _CHIBI_ACT570_REMAP,
    16: _CHIBI_ACT570_REMAP,
    17: _CHIBI_ACT570_REMAP,
    41: _HEFEI_NEW_ACT570_REMAP,
    42: _HEFEI_NEW_ACT570_REMAP,
}
SCEN_COND270_REMAP: Dict[int, Dict[int, int]] = {
    15: _CHIBI_COND270_REMAP,
    16: _CHIBI_COND270_REMAP,
    17: _CHIBI_COND270_REMAP,
    41: _HEFEI_NEW_COND270_REMAP,
    42: _HEFEI_NEW_COND270_REMAP,
}

SEG1_UNITTYPE_COLS = (12, 14, 16, 18, 20, 22, 24, 26, 28, 30)
SEG2_UNITTYPE_COLS = (0, 1)


def remap_ps2_voice_id(ps2_vid: int) -> int:
    if ps2_vid < PS2_VOICE_INSERT_START:
        return ps2_vid
    if ps2_vid <= PS2_VOICE_INSERT_END:
        return ps2_vid + PS2_VOICE_NEW_TO_PC_DELTA  # 3677..4189 -> 4016..4528
    if ps2_vid < PS2_VOICE_NARR_NEW_START:
        return ps2_vid - PS2_VOICE_SHIFT            # 4190..4528 -> 3677..4015
    return ps2_vid                                  # 4529..4600 -> 4529..4600


def remap_unittype_id(val: int, ctx: str, with_menghuo: bool = True) -> Tuple[int, bool]:
    if val in (41, 42):
        raise ValueError(f"Unexpected PS2-only inserted unittype_id={val} at {ctx}")
    if val == 43:
        return (YIJI_NEW_UNITTYPE_ROW if with_menghuo else 41), True
    if 44 <= val < 469:
        return val - 2, True
    return val, False


def build_extended_loading_mes_en(pc_arch: PcLinkArchive, ps2_arch: Ps2LinkArchive) -> bytes:
    """Build extended EN[6] ui/loading_e.mes (105 entries):
      0..49   : stock EN PC loading_e.mes[0..49]
      50..62  : PS2 Special EN #1460 snsel_e.mes[50..62]
      63..103 : stock EN PC loading_e.mes[50..90] (41 officer bios, shifted +13)
      104     : stock EN PC loading_e.mes[91] ('From OFFICERS', shifted +13)
    """
    pc6 = pc_arch.read_entry(EN_VID_LOADING_MES)
    pc_strs = parse_str_table(pc6)
    if len(pc_strs) != 92:
        raise ValueError(f"Expected 92 entries in stock EN[6] loading_e.mes, got {len(pc_strs)}")

    ps2_snsel, _ = ps2_arch.read_entry(1460)
    ps2_strs = parse_str_table(ps2_snsel)
    if len(ps2_strs) != 63:
        raise ValueError(f"Expected 63 entries in PS2 EN #1460 snsel_e.mes, got {len(ps2_strs)}")

    all_strs = pc_strs[:50] + ps2_strs[50:63] + pc_strs[50:]
    assert len(all_strs) == 105
    return rebuild_str_table(all_strs)


def build_patched_unittype_en(
    pc_arch: PcLinkArchive,
    ps2_arch: Ps2LinkArchive,
    psp_arc: Optional[PspCanonicalArchive] = None,
    *,
    with_menghuo: bool = True,
) -> bytes:
    """Build patched EN[9] common/unittype.bin (strictly 467 x 72B = 33,624 B)."""
    pc_ut = bytearray(pc_arch.read_entry(EN_VID_UNITTYPE))
    ps2_ut, _ = ps2_arch.read_entry(4)
    if len(pc_ut) != 467 * 72 or len(ps2_ut) != 469 * 72:
        raise ValueError(f"Unexpected unittype sizes: PC={len(pc_ut)}, PS2={len(ps2_ut)}")

    for pc_row in (315, 323, *range(326, 331)):
        ps2_row = pc_row + 2
        row_bytes = ps2_ut[ps2_row * 72 : (ps2_row + 1) * 72]
        name_id = struct.unpack_from("<i", row_bytes, 0)[0]
        if name_id != pc_row:
            raise ValueError(f"PS2 unittype[{ps2_row}] name_id={name_id} != expected {pc_row}")
        pc_ut[pc_row * 72 : (pc_row + 1) * 72] = row_bytes

    if struct.unpack_from("<4i", pc_ut, 315 * 72 + 8) != (42, 42, 42, 42):
        raise ValueError("unittype[315] Han Sui model mismatch")
    if struct.unpack_from("<4i", pc_ut, 323 * 72 + 8) != (46, 46, 41, 41):
        raise ValueError("unittype[323] Yang Bai model mismatch")

    # Sync Yueying (cid=40) u32[1] -> 0 to match PS2 Special
    yueying_u1_ps2 = struct.unpack_from("<I", ps2_ut, 40 * 72 + 4)[0]
    if yueying_u1_ps2 != 0:
        raise ValueError(f"Unexpected PS2 unittype[40].u32[1]={yueying_u1_ps2}, expected 0")
    struct.pack_into("<I", pc_ut, 40 * 72 + 4, 0)

    if struct.unpack_from("<i", pc_ut, 41 * 72)[0] != 41:
        raise ValueError("Stock EN PC unittype[41] name_id != 41 (expected Yi Ji)")
    if struct.unpack_from("<i", pc_ut, YIJI_NEW_UNITTYPE_ROW * 72)[0] != -1:
        raise ValueError("Stock EN PC unittype[331] name_id != -1 (expected unused dummy slot)")

    if with_menghuo:
        if psp_arc is None:
            raise ValueError("build_patched_unittype_en requires psp_arc when with_menghuo=True")
        # Relocate Yi Ji (stock row 41) -> unused row 331
        yiji_row = bytearray(pc_ut[41 * 72 : 42 * 72])
        struct.pack_into("<i", yiji_row, 0, YIJI_NEW_NAME_ID)
        pc_ut[YIJI_NEW_UNITTYPE_ROW * 72 : (YIJI_NEW_UNITTYPE_ROW + 1) * 72] = yiji_row

        # Populate row 41 dynamically from official PSP Special unittype[41] + PC zero-collision IDs
        psp_row41 = psp_arc.read_unittype_row41()
        mh_vals = list(struct.unpack_from("<18i", psp_row41, 0))
        if mh_vals[0] != 41 or mh_vals[6] != 296 or mh_vals[8] != 300:
            raise ValueError(f"Unexpected PSP unittype[41] Meng Huo values: {mh_vals}")
        mh_vals[0] = MENGHUO_NAME_ID
        mh_vals[2] = MENGHUO_VOICE_GROUP
        mh_vals[3] = MENGHUO_MODEL_ID
        mh_vals[4] = MENGHUO_MOTION_ID
        mh_vals[5] = MENGHUO_WEAPON_GROUP
        struct.pack_into("<18i", pc_ut, 41 * 72, *mh_vals)

    assert len(pc_ut) == 467 * 72
    return bytes(pc_ut)


def patch_vanilla_pc_yiji_only(pc_raw: bytes, scen_id: int) -> Tuple[bytes, int]:
    """Keep pure vanilla EN PC scenario intact except remapping Yi Ji unittype 41 -> 331."""
    buf = bytearray(pc_raw)
    seg_cnt = struct.unpack_from("<I", buf, 0)[0]
    if seg_cnt != 11:
        raise ValueError(f"vanilla scen {scen_id}: expected 11 segments, got {seg_cnt}")
    segs = [struct.unpack_from("<2I", buf, 4 + i * 8) for i in range(seg_cnt)]
    patched = 0

    o1, sz1 = segs[1]
    if sz1 != 36 * 128:
        raise ValueError(f"vanilla scen {scen_id}: bad seg1 size {sz1}")
    for row in range(36):
        row_off = o1 + row * 128
        for col in SEG1_UNITTYPE_COLS:
            pos = row_off + col * 4
            if struct.unpack_from("<i", buf, pos)[0] == 41:
                struct.pack_into("<i", buf, pos, YIJI_NEW_UNITTYPE_ROW)
                patched += 1

    o2, sz2 = segs[2]
    if sz2 != 100:
        raise ValueError(f"vanilla scen {scen_id}: bad seg2 size {sz2}")
    for col in SEG2_UNITTYPE_COLS:
        pos = o2 + col * 4
        if struct.unpack_from("<i", buf, pos)[0] == 41:
            struct.pack_into("<i", buf, pos, YIJI_NEW_UNITTYPE_ROW)
            patched += 1

    o5, _sz5 = segs[5]
    n_ev = struct.unpack_from("<I", buf, o5)[0]
    ev_offs = struct.unpack_from(f"<{n_ev}I", buf, o5 + 4)
    for eo in ev_offs:
        _fl, _bk, _c1, _c2, na1, a1, na2, a2 = struct.unpack_from("<8I", buf, o5 + eo)
        for base, cnt in ((a1, na1), (a2, na2)):
            if not base or not cnt:
                continue
            cur = base
            for _ in range(cnt):
                op = struct.unpack_from("<i", buf, o5 + cur)[0]
                ln = ACT_LEN.get(op)
                if ln is None:
                    raise ValueError(f"vanilla scen {scen_id}: unknown act op={op}")
                if op in ACT_UNITTYPE_PARAM:
                    ppos = o5 + cur + ACT_UNITTYPE_PARAM[op] * 4
                    if struct.unpack_from("<i", buf, ppos)[0] == 41:
                        struct.pack_into("<i", buf, ppos, YIJI_NEW_UNITTYPE_ROW)
                        patched += 1
                cur += ln * 4

    return bytes(buf), patched


def restore_pc_seg1_officers(
    buf: bytearray,
    o1: int,
    pc_ref_raw: bytes,
    scen_id: int,
    with_menghuo: bool = True,
) -> dict:
    """Losslessly restore PC named sub-officers (0..344), elite captains (346..349),
    and Hulao Gate Wang Yun (SC#01 row 11: 141 -> 257) into PS2 Special seg1."""
    o1p, sz1p = struct.unpack_from("<2I", pc_ref_raw, 4 + 8)
    if sz1p != 36 * 128:
        raise ValueError(f"scen {scen_id}: pc_ref seg1 size {sz1p} != {36 * 128}")

    pc_rows = []
    for r in range(36):
        row = list(struct.unpack_from("<32i", pc_ref_raw, o1p + r * 128))
        if with_menghuo:
            for c in SEG1_UNITTYPE_COLS:
                if row[c] == 41:
                    row[c] = YIJI_NEW_UNITTYPE_ROW
        pc_rows.append(row)

    sp_rows = [list(struct.unpack_from("<32i", buf, o1 + r * 128)) for r in range(36)]

    sp_used_named = set()
    for r in range(36):
        for c in SEG1_UNITTYPE_COLS:
            v = sp_rows[r][c]
            if 0 <= v < 332:
                sp_used_named.add(v)

    pc_by_chief: Dict[int, List[List[int]]] = {}
    for r in range(36):
        ch = pc_rows[r][12]
        if 0 <= ch < 332:
            pc_by_chief.setdefault(ch, []).append(pc_rows[r])

    restored_named = 0
    restored_capt = 0
    restored_chief = 0
    restored_chief_attr = 0
    restored_sub_attr = 0
    skipped_dup = 0

    if scen_id == 1 and sp_rows[11][12] == 141 and pc_rows[11][12] == 257 and 257 not in sp_used_named:
        sp_rows[11][12] = 257
        sp_used_named.add(257)
        restored_chief += 1

    for r in range(36):
        sp_ch = sp_rows[r][12]
        if sp_ch == -1:
            continue
        pc_r = None
        if pc_rows[r][12] == sp_ch:
            pc_r = pc_rows[r]
        elif sp_ch in pc_by_chief:
            pc_r = pc_by_chief[sp_ch][0]
        elif pc_rows[r][12] != -1 and pc_rows[r][0] == sp_rows[r][0]:
            for c in SEG1_UNITTYPE_COLS[1:]:
                pv, sv = pc_rows[r][c], sp_rows[r][c]
                if sv == 345 and 346 <= pv <= 349:
                    sp_rows[r][c] = pv
                    sp_rows[r][c + 1] = pc_rows[r][c + 1]
                    restored_capt += 1
            continue

        if pc_r is None:
            continue

        if sp_rows[r][13] != pc_r[13]:
            sp_rows[r][13] = pc_r[13]
            restored_chief_attr += 1

        for c in SEG1_UNITTYPE_COLS[1:]:
            pv, sv = pc_r[c], sp_rows[r][c]
            if sv >= 345 and 0 <= pv < 332:
                if pv in sp_used_named:
                    skipped_dup += 1
                else:
                    sp_rows[r][c] = pv
                    sp_rows[r][c + 1] = pc_r[c + 1]
                    sp_used_named.add(pv)
                    restored_named += 1
            elif sv >= 345 and 332 <= pv < 345:
                sp_rows[r][c] = pv
                sp_rows[r][c + 1] = pc_r[c + 1]
                restored_capt += 1
            elif sv == 345 and 346 <= pv <= 349:
                sp_rows[r][c] = pv
                sp_rows[r][c + 1] = pc_r[c + 1]
                restored_capt += 1
            elif sv != -1 and sv == pv and sp_rows[r][c + 1] != pc_r[c + 1]:
                sp_rows[r][c + 1] = pc_r[c + 1]
                restored_sub_attr += 1

    for r in range(36):
        struct.pack_into("<32i", buf, o1 + r * 128, *sp_rows[r])

    return {
        "named_restored": restored_named,
        "capt_restored": restored_capt,
        "chief_restored": restored_chief,
        "chief_attr_restored": restored_chief_attr,
        "sub_attr_restored": restored_sub_attr,
        "dup_skipped": skipped_dup,
    }


def patch_xiapi_ev43_caopi_bug(seg5: bytes) -> bytes:
    """Fix Koei's official PS2 Special copy-paste bug in 03sn (Xiapi) EV[43]."""
    n_ev = struct.unpack_from("<I", seg5, 0)[0]
    if n_ev != 61:
        raise ValueError(f"Xiapi EV[43] fix: expected n_ev=61, got {n_ev}")
    ev_offs = list(struct.unpack_from(f"<{n_ev}I", seg5, 4))
    eo43 = ev_offs[43]
    _fl, _bk, c1, c2, _na1, a1, _na2, a2 = struct.unpack_from("<8I", seg5, eo43)

    exp_c1 = struct.pack(
        "<20i",
        99998, 0, 3, 16,
        80, 0, 13, 0,
        80, 0, 14, 2,
        99998, 0, 1, 4,
        50, 1, 22, 0,
    )
    if seg5[c1 : c1 + 80] != exp_c1:
        raise ValueError("Xiapi EV[43].c1 byte signature mismatch - refusing to patch")

    cut_start = c1 + 48
    cut_end = c1 + 80
    delta = 32

    out = bytearray(seg5[:cut_start] + seg5[cut_end:])
    struct.pack_into("<4i", out, c1, 99998, 0, 2, 8)
    for field_idx, val in ((2, c1), (3, c2), (5, a1), (7, a2)):
        if val >= cut_end:
            struct.pack_into("<I", out, eo43 + field_idx * 4, val - delta)
    for i in range(n_ev):
        old_eo = ev_offs[i]
        if old_eo >= cut_end:
            new_eo = old_eo - delta
            struct.pack_into("<I", out, 4 + i * 4, new_eo)
            hdr = list(struct.unpack_from("<8I", out, new_eo))
            for field_idx in (2, 3, 5, 7):
                if hdr[field_idx] >= cut_end:
                    hdr[field_idx] -= delta
            struct.pack_into("<8I", out, new_eo, *hdr)
    return bytes(out)


def validate_scenario_vm(
    blob: bytes,
    scen_id: int,
    max_voice_id: int = PS2_VOICE_TOTAL,
    with_menghuo: bool = True,
) -> dict:
    """Strict static VM & container validator for any converted or vanilla PC scenario."""
    if len(blob) < 4 + 11 * 8:
        raise ValueError(f"scen {scen_id}: blob too short ({len(blob)} B)")
    seg_cnt = struct.unpack_from("<I", blob, 0)[0]
    if seg_cnt != 11:
        raise ValueError(f"scen {scen_id}: seg_cnt={seg_cnt} != 11")
    segs = [struct.unpack_from("<2I", blob, 4 + i * 8) for i in range(seg_cnt)]
    for i, (o, sz) in enumerate(segs):
        if o + sz > len(blob):
            raise ValueError(f"scen {scen_id}: seg[{i}] OOB ({o}+{sz} > {len(blob)})")

    forbidden_ut = 41 if with_menghuo else YIJI_NEW_UNITTYPE_ROW
    forbidden_reason = (
        "stale Yi Ji ut=41 (must be 331!)"
        if with_menghuo
        else "unexpected relocated Yi Ji ut=331 in 2-ISO mode (must be 41!)"
    )

    o1, sz1 = segs[1]
    if sz1 != 36 * 128:
        raise ValueError(f"scen {scen_id}: seg1 size {sz1} != {36 * 128}")
    for r in range(36):
        for c in SEG1_UNITTYPE_COLS:
            v = struct.unpack_from("<i", blob, o1 + r * 128 + c * 4)[0]
            if v != -1 and not (0 <= v < 467):
                raise ValueError(f"scen {scen_id}: seg1[{r}][{c}] unittype OOB={v}")
            if v == forbidden_ut:
                raise ValueError(f"scen {scen_id}: seg1[{r}][{c}] {forbidden_reason}")

    o2, sz2 = segs[2]
    if sz2 != 100:
        raise ValueError(f"scen {scen_id}: seg2 size {sz2} != 100")
    for c in SEG2_UNITTYPE_COLS:
        v = struct.unpack_from("<i", blob, o2 + c * 4)[0]
        if v != -1 and not (0 <= v < 467):
            raise ValueError(f"scen {scen_id}: seg2[{c}] unittype OOB={v}")
        if v == forbidden_ut:
            raise ValueError(f"scen {scen_id}: seg2[{c}] {forbidden_reason}")

    o5, sz5 = segs[5]
    s5 = blob[o5 : o5 + sz5]
    o6, _sz6 = segs[6]
    n_seg6 = struct.unpack_from("<I", blob, o6)[0]
    o8, sz8 = segs[8]
    n_ev = struct.unpack_from("<I", s5, 0)[0]
    if 4 + n_ev * 4 > sz5:
        raise ValueError(f"scen {scen_id}: seg5 event offset table OOB")
    ev_offs = struct.unpack_from(f"<{n_ev}I", s5, 4)
    n_conds = 0
    n_acts = 0

    def walk_c(rel: int) -> int:
        nonlocal n_conds
        if rel < 0 or rel + 4 > sz5:
            raise ValueError(f"scen {scen_id}: cond offset OOB {rel:#x}")
        op = struct.unpack_from("<i", s5, rel)[0]
        if op in (99998, 99999):
            if rel + 16 > sz5:
                raise ValueError(f"scen {scen_id}: chain header OOB {rel:#x}")
            _op, _neg, n_sub, n_words = struct.unpack_from("<4i", s5, rel)
            end = rel + 16 + n_words * 4
            if n_sub < 0 or n_words < 0 or end > sz5:
                raise ValueError(f"scen {scen_id}: chain bounds invalid @ {rel:#x}")
            cur = rel + 16
            for _ in range(n_sub):
                cur = walk_c(cur)
            if cur != end:
                raise ValueError(f"scen {scen_id}: chain length mismatch {cur:#x} != {end:#x}")
            return end
        ln = COND_LEN.get(op)
        if ln is None:
            raise ValueError(f"scen {scen_id}: unknown cond op={op} @ {rel:#x}")
        if rel + ln * 4 > sz5:
            raise ValueError(f"scen {scen_id}: cond op={op} truncated @ {rel:#x}")
        n_conds += 1
        if op == 0:
            ev_ref = struct.unpack_from("<i", s5, rel + 8)[0]
            if not (0 <= ev_ref < n_ev):
                raise ValueError(f"scen {scen_id}: C0 event ref {ev_ref} OOB (n_ev={n_ev})")
        elif op == 150:
            vals = struct.unpack_from("<8i", s5, rel)
            for v in vals[3:7]:
                if not (0 <= v <= 23):
                    raise ValueError(f"scen {scen_id}: C150 grid coord {v} OOB [0..23]")
        return rel + ln * 4

    def walk_a(rel: int, cnt: int) -> int:
        nonlocal n_acts
        cur = rel
        for _ in range(cnt):
            if cur < 0 or cur + 4 > sz5:
                raise ValueError(f"scen {scen_id}: act offset OOB {cur:#x}")
            op = struct.unpack_from("<i", s5, cur)[0]
            ln = ACT_LEN.get(op)
            if ln is None:
                raise ValueError(f"scen {scen_id}: unknown act op={op} @ {cur:#x}")
            if cur + ln * 4 > sz5:
                raise ValueError(f"scen {scen_id}: act op={op} truncated @ {cur:#x}")
            n_acts += 1
            if op == 0:
                msg_id = struct.unpack_from("<i", s5, cur + 4)[0]
                if not (0 <= msg_id < n_seg6):
                    raise ValueError(f"scen {scen_id}: A0 seg6 idx {msg_id} OOB (n_seg6={n_seg6})")
            elif op == 330:
                side = struct.unpack_from("<i", s5, cur + 8)[0]
                if side not in (0, 1, 2):
                    raise ValueError(f"scen {scen_id}: A330 side {side} not in {{0,1,2}}")
            elif op in ACT_UNITTYPE_PARAM:
                ut_v = struct.unpack_from("<i", s5, cur + ACT_UNITTYPE_PARAM[op] * 4)[0]
                if not (0 <= ut_v < 467) or ut_v == forbidden_ut:
                    raise ValueError(f"scen {scen_id}: A{op} invalid unittype={ut_v} ({forbidden_reason})")
            cur += ln * 4
        return cur

    for eo in ev_offs:
        if eo + 32 > sz5:
            raise ValueError(f"scen {scen_id}: event header OOB {eo:#x}")
        _fl, _bk, c1, c2, na1, a1, na2, a2 = struct.unpack_from("<8I", s5, eo)
        if c1:
            walk_c(c1)
        if c2:
            walk_c(c2)
        if a1 and na1:
            walk_a(a1, na1)
        if a2 and na2:
            walk_a(a2, na2)

    voice_refs = 0
    for m in re.finditer(rb"@(\d{5})", blob[o8 : o8 + sz8]):
        vid = int(m.group(1))
        if not (0 <= vid < max_voice_id):
            raise ValueError(f"scen {scen_id}: seg8 voice @{vid:05d} >= {max_voice_id}")
        voice_refs += 1

    return {"n_events": n_ev, "n_conds": n_conds, "n_acts": n_acts, "voice_refs": voice_refs}


def patch_fancheng_ev32_act410(seg5: bytes) -> bytes:
    """Inject missing PC act 410(11) & act 410(10) into SC#29 (Fan Castle) EV[32].a1."""
    n_ev = struct.unpack_from("<I", seg5, 0)[0]
    if n_ev != 103:
        raise ValueError(f"Fancheng EV[32] fix: expected n_ev=103, got {n_ev}")
    ev_offs = struct.unpack_from(f"<{n_ev}I", seg5, 4)
    eo32 = ev_offs[32]
    if eo32 + 32 > len(seg5):
        raise ValueError(f"Fancheng EV[32] fix: eo32 OOB ({eo32:#x})")
    _fl, _bk, _c1, _c2, na1, a1, _na2, _a2 = struct.unpack_from("<8I", seg5, eo32)
    if not a1 or not na1:
        raise ValueError("Fancheng EV[32] fix: empty a1 action list")

    acts: List[Tuple[int, bytes]] = []
    cur = a1
    for _ in range(na1):
        if cur + 4 > len(seg5):
            raise ValueError(f"Fancheng EV[32] fix: a1 op OOB @ {cur:#x}")
        op = struct.unpack_from("<i", seg5, cur)[0]
        ln = ACT_LEN.get(op)
        if ln is None or ln <= 0:
            raise ValueError(f"Fancheng EV[32] fix: unknown act op={op}")
        if cur + ln * 4 > len(seg5):
            raise ValueError(f"Fancheng EV[32] fix: a1 payload OOB @ {cur:#x} (len={ln * 4})")
        acts.append((op, seg5[cur : cur + ln * 4]))
        cur += ln * 4

    ins_410_11 = struct.pack("<2i", 410, 11)
    ins_410_10 = struct.pack("<2i", 410, 10)
    has_11 = any(op == 410 and raw == ins_410_11 for op, raw in acts)
    has_10 = any(op == 410 and raw == ins_410_10 for op, raw in acts)
    if has_11 and has_10:
        return seg5
    if has_11 != has_10:
        raise ValueError(f"Fancheng EV[32] fix: partial act 410 state (has_11={has_11}, has_10={has_10})")

    pat_420_0 = (420, struct.pack("<2i", 420, 0))
    pat_420_1 = (420, struct.pack("<2i", 420, 1))
    pat_340 = (340, struct.pack("<4i", 340, 0, 0, 40))
    matches = [
        i for i in range(len(acts) - 2)
        if acts[i] == pat_420_0 and acts[i + 1] == pat_420_1 and acts[i + 2] == pat_340
    ]
    if len(matches) != 1:
        raise ValueError(
            f"Fancheng EV[32] fix: expected 1 anchor (420(0),420(1),340(0,0,40)), got {len(matches)}"
        )

    idx = matches[0] + 2
    new_a1_bytes = (
        b"".join(raw for _, raw in acts[:idx])
        + ins_410_11
        + ins_410_10
        + b"".join(raw for _, raw in acts[idx:])
    )
    out = bytearray(seg5)
    while len(out) & 3:
        out.append(0)
    new_a1_off = len(out)
    out.extend(new_a1_bytes)
    struct.pack_into("<2I", out, eo32 + 16, na1 + 2, new_a1_off)
    return bytes(out)


def convert_scenario_en(
    raw: bytes,
    scen_id: int,
    pc_ref_raw: Optional[bytes] = None,
    fix_xiapi_ev43: bool = True,
    fix_fancheng_ev32: bool = True,
    with_menghuo: bool = True,
) -> Tuple[bytes, dict]:
    """Convert a PS2 Special EN scenario blob to EN PC format (zero CJK line-wrapping)."""
    buf = bytearray(raw)
    seg_cnt = struct.unpack_from("<I", buf, 0)[0]
    if seg_cnt != 11:
        raise ValueError(f"scen {scen_id}: expected 11 segments, got {seg_cnt}")
    segs = [struct.unpack_from("<2I", buf, 4 + i * 8) for i in range(seg_cnt)]

    stats = {
        "scenario_id": scen_id,
        "size": len(buf),
        "seg1_remapped": 0,
        "seg2_remapped": 0,
        "seg5_remapped": 0,
        "gimmick_remapped": 0,
        "xiapi_ev43_fixed": False,
        "fancheng_ev32_fixed": False,
        "n_events": 0,
        "seg8_voices_remapped": 0,
        "voice_ids_ge_4016": [],
        "bgm_ids": [],
        "movie_ids": [],
    }

    # 1. Segment 1: unittype (-2; 43->331 if with_menghuo else 43->41) + optional M8.2 PC sub-officer restoration
    o1, sz1 = segs[1]
    if sz1 != 36 * 128:
        raise ValueError(f"scen {scen_id}: seg1 size {sz1} != {36 * 128}")
    for row in range(36):
        row_off = o1 + row * 128
        for col in SEG1_UNITTYPE_COLS:
            pos = row_off + col * 4
            val = struct.unpack_from("<i", buf, pos)[0]
            new_val, changed = remap_unittype_id(
                val, f"scen{scen_id}.seg1[{row}][{col}]", with_menghuo=with_menghuo
            )
            if changed:
                struct.pack_into("<i", buf, pos, new_val)
                stats["seg1_remapped"] += 1

    if pc_ref_raw is not None:
        r_info = restore_pc_seg1_officers(buf, o1, pc_ref_raw, scen_id, with_menghuo=with_menghuo)
        stats["seg1_named_restored"] = r_info["named_restored"]
        stats["seg1_capt_restored"] = r_info["capt_restored"]
        stats["seg1_chief_restored"] = r_info["chief_restored"]
        stats["seg1_chief_attr_restored"] = r_info["chief_attr_restored"]
        stats["seg1_sub_attr_restored"] = r_info["sub_attr_restored"]
        stats["seg1_dup_skipped"] = r_info["dup_skipped"]
    else:
        stats["seg1_named_restored"] = 0
        stats["seg1_capt_restored"] = 0
        stats["seg1_chief_restored"] = 0
        stats["seg1_chief_attr_restored"] = 0
        stats["seg1_sub_attr_restored"] = 0
        stats["seg1_dup_skipped"] = 0

    # 2. Segment 2: 1P/2P replacement unittype
    o2, sz2 = segs[2]
    if sz2 != 100:
        raise ValueError(f"scen {scen_id}: seg2 size {sz2} != 100")
    for col in SEG2_UNITTYPE_COLS:
        pos = o2 + col * 4
        val = struct.unpack_from("<i", buf, pos)[0]
        new_val, changed = remap_unittype_id(
            val, f"scen{scen_id}.seg2[{col}]", with_menghuo=with_menghuo
        )
        if changed:
            struct.pack_into("<i", buf, pos, new_val)
            stats["seg2_remapped"] += 1

    # 3. Segment 5: Xiapi EV[43] fix + gimmick remap + unittype remap
    o5, sz5 = segs[5]
    seg5_raw = bytes(buf[o5 : o5 + sz5])
    if scen_id == 3 and fix_xiapi_ev43:
        seg5_raw = patch_xiapi_ev43_caopi_bug(seg5_raw)
        stats["xiapi_ev43_fixed"] = True
    if scen_id == 29 and fix_fancheng_ev32:
        seg5_raw = patch_fancheng_ev32_act410(seg5_raw)
        stats["fancheng_ev32_fixed"] = True
    seg5_buf = bytearray(seg5_raw)

    n_ev = struct.unpack_from("<I", seg5_buf, 0)[0]
    stats["n_events"] = n_ev
    ev_offs = struct.unpack_from(f"<{n_ev}I", seg5_buf, 4)

    bgm_set = set()
    mov_set = set()
    act570_map = SCEN_ACT570_REMAP.get(scen_id)
    cond270_map = SCEN_COND270_REMAP.get(scen_id)

    def walk_cond(rel_off: int) -> int:
        op = struct.unpack_from("<i", seg5_buf, rel_off)[0]
        if op in (99998, 99999):
            _op, _neg, n_sub, n_words = struct.unpack_from("<4i", seg5_buf, rel_off)
            cur = rel_off + 16
            end = rel_off + 16 + n_words * 4
            for _ in range(n_sub):
                cur = walk_cond(cur)
            if cur != end:
                raise ValueError(f"scen {scen_id}: cond chain mismatch {cur} != {end}")
            return end
        ln = COND_LEN.get(op)
        if ln is None:
            raise ValueError(f"scen {scen_id}: UNKNOWN cond op={op} @ rel {rel_off:#x}")
        if op == 270 and cond270_map is not None:
            old_gid = struct.unpack_from("<i", seg5_buf, rel_off + 8)[0]
            if old_gid not in cond270_map:
                raise ValueError(f"scen {scen_id}: unmapped C270 gimmick id={old_gid}")
            new_gid = cond270_map[old_gid]
            if new_gid != old_gid:
                struct.pack_into("<i", seg5_buf, rel_off + 8, new_gid)
                stats["gimmick_remapped"] += 1
        return rel_off + ln * 4

    def walk_acts(rel_off: int, count: int) -> int:
        cur = rel_off
        for _ in range(count):
            op = struct.unpack_from("<i", seg5_buf, cur)[0]
            ln = ACT_LEN.get(op)
            if ln is None:
                raise ValueError(f"scen {scen_id}: UNKNOWN act op={op} @ rel {cur:#x}")
            if op == 70:
                bgm_set.add(struct.unpack_from("<i", seg5_buf, cur + 4)[0])
            elif op == 60:
                mov_set.add(struct.unpack_from("<i", seg5_buf, cur + 4)[0])
            elif op == 570 and act570_map is not None:
                old_gid = struct.unpack_from("<i", seg5_buf, cur + 4)[0]
                if old_gid not in act570_map:
                    raise ValueError(f"scen {scen_id}: unmapped A570 gimmick id={old_gid}")
                new_gid = act570_map[old_gid]
                if new_gid != old_gid:
                    struct.pack_into("<i", seg5_buf, cur + 4, new_gid)
                    stats["gimmick_remapped"] += 1
            elif op in ACT_UNITTYPE_PARAM:
                pidx = ACT_UNITTYPE_PARAM[op]
                ppos = cur + pidx * 4
                val = struct.unpack_from("<i", seg5_buf, ppos)[0]
                new_val, changed = remap_unittype_id(
                    val, f"scen{scen_id}.seg5.act{op}[{pidx}]", with_menghuo=with_menghuo
                )
                if changed:
                    struct.pack_into("<i", seg5_buf, ppos, new_val)
                    stats["seg5_remapped"] += 1
            cur += ln * 4
        return cur

    for eo in ev_offs:
        _fl, _bk, c1, c2, na1, a1, na2, a2 = struct.unpack_from("<8I", seg5_buf, eo)
        if c1:
            walk_cond(c1)
        if c2:
            walk_cond(c2)
        if a1 and na1:
            walk_acts(a1, na1)
        if a2 and na2:
            walk_acts(a2, na2)
    new_seg5 = bytes(seg5_buf)

    # 4. Segment 8: @NNNNN voice tag remapping ONLY (EN PC auto-wraps on spaces)
    o8, sz8 = segs[8]
    s8_strs = parse_str_table(bytes(buf[o8 : o8 + sz8]))
    remapped_vids = set()
    v_remapped_cnt = 0

    def _repl_voice(m: re.Match) -> bytes:
        nonlocal v_remapped_cnt
        ps2_v = int(m.group(1))
        pc_v = remap_ps2_voice_id(ps2_v)
        if pc_v != ps2_v:
            v_remapped_cnt += 1
        if pc_v >= PC_STOCK_VOICE_KEEP:
            remapped_vids.add(pc_v)
        return f"@{pc_v:05d}".encode("ascii")

    new_s8_strs = [re.sub(rb"@(\d{5})", _repl_voice, s) for s in s8_strs]
    new_seg8 = rebuild_str_table(new_s8_strs)

    # 5. Reassemble 11-segment container (seg10 preserved verbatim; EN PC wraps automatically)
    seg_parts: List[bytes] = []
    for i in range(seg_cnt):
        if i == 5:
            seg_parts.append(new_seg5)
        elif i == 8:
            seg_parts.append(new_seg8)
        else:
            oi, szi = segs[i]
            seg_parts.append(bytes(buf[oi : oi + szi]))
    out_blob = reassemble_koei_container(seg_parts)

    stats["size"] = len(out_blob)
    stats["seg8_voices_remapped"] = v_remapped_cnt
    stats["voice_ids_ge_4016"] = sorted(remapped_vids)
    stats["bgm_ids"] = sorted(bgm_set)
    stats["movie_ids"] = sorted(mov_set)
    return out_blob, stats


def get_ext_voice_pairs() -> List[Tuple[int, int]]:
    """Return ordered (pc_vid, ps2_vid) for all 585 PS2 Special EN extended voice clips:
       - PC 4016..4528 <- PS2 3677..4189 (513 Special battle voices)
       - PC 4529..4600 <- PS2 4529..4600 (72 Special Musou narrations)
    """
    pairs: List[Tuple[int, int]] = []
    for ps2_vid in range(PS2_VOICE_INSERT_START, PS2_VOICE_INSERT_END + 1):
        pairs.append((ps2_vid + PS2_VOICE_NEW_TO_PC_DELTA, ps2_vid))
    for ps2_vid in range(PS2_VOICE_NARR_NEW_START, PS2_VOICE_TOTAL):
        pairs.append((ps2_vid, ps2_vid))
    return pairs


def _parse_sequential_kovs_stream(blob: bytes, start_vid: int, ctx: str) -> List[Tuple[int, bytes]]:
    """Parse a 16B-aligned sequential KOVS clip stream into [(pc_vid, raw_kovs_bytes), ...]."""
    clips: List[Tuple[int, bytes]] = []
    cur = 0
    pc_vid = start_vid
    n = len(blob)
    while cur < n:
        if cur + 32 > n or blob[cur : cur + 4] != b"KOVS":
            raise ValueError(f"Invalid KOVS header in {ctx} at vid={pc_vid} off={cur:#x}")
        ogg_sz = struct.unpack_from("<I", blob, cur + 4)[0]
        kovs_len = 32 + ogg_sz
        if cur + kovs_len > n:
            raise ValueError(f"Truncated KOVS clip in {ctx} at vid={pc_vid} ({cur}+{kovs_len} > {n})")
        clips.append((pc_vid, blob[cur : cur + kovs_len]))
        cur = (cur + kovs_len + 15) & ~15
        pc_vid += 1
    return clips


def _write_kovs_stream_atomic(
    out_voice_path: Path, clips: List[Tuple[int, bytes]]
) -> Tuple[Dict[int, Tuple[int, int]], int, str]:
    out_voice_path.parent.mkdir(parents=True, exist_ok=True)
    tmp_voice = out_voice_path.with_suffix(out_voice_path.suffix + ".tmp")
    ext_offsets: Dict[int, Tuple[int, int]] = {}
    cur_off = 0
    h_voice = hashlib.sha256()
    try:
        with open(tmp_voice, "wb") as vf:
            for pc_vid, blob in clips:
                ext_offsets[pc_vid] = (cur_off, len(blob))
                vf.write(blob)
                h_voice.update(blob)
                cur_off += len(blob)
                pad = (-cur_off) & 0xF
                if pad:
                    z = b"\x00" * pad
                    vf.write(z)
                    h_voice.update(z)
                    cur_off += pad
        os.replace(tmp_voice, out_voice_path)
    except Exception:
        if tmp_voice.exists():
            tmp_voice.unlink()
        raise
    return ext_offsets, cur_off, h_voice.hexdigest()


def build_voice_ext_and_idx_en(
    pc_arch: PcLinkArchive,
    ps2_source: Union[VirtualSource, Path, str],
    out_voice_path: Path,
    ffmpeg_bin: Path,
    quality: float,
    workers: int,
    skip_voice: bool = False,
    append_voices_path: Optional[Path] = None,
) -> Tuple[bytes, dict]:
    stock_voice_size = pc_arch.entry_size(EN_VID_VOICE_BIN)
    if stock_voice_size != EN_PC_VOICE_STOCK_SIZE_EXPECTED:
        raise ValueError(
            f"EN[1571] voice.bin size {stock_voice_size} != expected {EN_PC_VOICE_STOCK_SIZE_EXPECTED}"
        )

    pc_vidx = pc_arch.read_entry(EN_VID_VOICEIDX)
    pc_cnt = struct.unpack_from("<I", pc_vidx, 0)[0]
    if pc_cnt != PC_STOCK_VOICE_KEEP:
        raise ValueError(f"Unexpected EN PC voiceidx count {pc_cnt} (expected {PC_STOCK_VOICE_KEEP})")

    extra_clips: List[Tuple[int, bytes]] = []
    if append_voices_path is not None:
        extra_clips = _parse_sequential_kovs_stream(
            append_voices_path.read_bytes(), PS2_VOICE_TOTAL, str(append_voices_path)
        )
        if not extra_clips:
            raise ValueError(f"Empty --append-voices KOVS stream: {append_voices_path}")

    ext_offsets: Dict[int, Tuple[int, int]] = {}
    total_cnt = PS2_VOICE_TOTAL + len(extra_clips)
    elapsed = 0.0

    if skip_voice and out_voice_path.exists():
        existing_clips = _parse_sequential_kovs_stream(
            out_voice_path.read_bytes(), PC_STOCK_VOICE_KEEP, str(out_voice_path)
        )
        base_cnt = PS2_VOICE_TOTAL - PC_STOCK_VOICE_KEEP
        if len(existing_clips) < base_cnt:
            raise ValueError(
                f"Existing {out_voice_path} has only {len(existing_clips)} clips (< {base_cnt})"
            )
        desired_clips = existing_clips[:base_cnt] + extra_clips
        need_rewrite = bool(extra_clips) or (len(existing_clips) != len(desired_clips))
        if need_rewrite:
            ext_offsets, voice_bytes, voice_sha = _write_kovs_stream_atomic(out_voice_path, desired_clips)
            total_cnt = PC_STOCK_VOICE_KEEP + len(desired_clips)
        else:
            raw_v = out_voice_path.read_bytes()
            cur = 0
            for pc_vid, blob in existing_clips:
                ext_offsets[pc_vid] = (cur, len(blob))
                cur = (cur + len(blob) + 15) & ~15
            total_cnt = PC_STOCK_VOICE_KEEP + len(existing_clips)
            voice_bytes = len(raw_v)
            voice_sha = hashlib.sha256(raw_v).hexdigest()
    else:
        ps2_vs = VirtualSource.from_any(ps2_source).resolve_usrdir("ps2")
        voi_arch = Ps2LinkArchive.from_source(ps2_vs, "LINKVOI")
        if voi_arch.count != PS2_VOICE_TOTAL:
            raise ValueError(f"Unexpected PS2 EN LINKVOI count {voi_arch.count} (expected {PS2_VOICE_TOTAL})")

        pairs = get_ext_voice_pairs()
        raw_items: List[Tuple[int, bytes, int]] = []
        for pc_vid, ps2_vid in pairs:
            adpcm, sr = voi_arch.read_entry(ps2_vid, decompress=False)
            raw_items.append((pc_vid, adpcm, sr))

        t0 = time.perf_counter()
        kovs_map: Dict[int, bytes] = {}

        def _job(item: Tuple[int, bytes, int]) -> Tuple[int, bytes]:
            pc_vid, adpcm, sr = item
            return pc_vid, transcode_spu2_to_kovs(adpcm, sr, ffmpeg_bin, quality)

        with concurrent.futures.ThreadPoolExecutor(max_workers=workers) as ex:
            for pc_vid, kbytes in ex.map(_job, raw_items):
                kovs_map[pc_vid] = kbytes
        elapsed = time.perf_counter() - t0

        all_clips: List[Tuple[int, bytes]] = [
            (pc_vid, kovs_map[pc_vid]) for pc_vid in range(PC_STOCK_VOICE_KEEP, PS2_VOICE_TOTAL)
        ] + extra_clips
        ext_offsets, voice_bytes, voice_sha = _write_kovs_stream_atomic(out_voice_path, all_clips)

    vidx_out = bytearray(8 + total_cnt * 8)
    struct.pack_into("<2I", vidx_out, 0, total_cnt, 0)
    vidx_out[8 : 8 + PC_STOCK_VOICE_KEEP * 8] = pc_vidx[8 : 8 + PC_STOCK_VOICE_KEEP * 8]
    for pc_vid in range(PC_STOCK_VOICE_KEEP, total_cnt):
        eoff, esz = ext_offsets[pc_vid]
        struct.pack_into("<2I", vidx_out, 8 + pc_vid * 8, stock_voice_size + eoff, esz)

    info = {
        "voice_ext_path": str(out_voice_path),
        "voice_ext_bytes": voice_bytes,
        "voice_ext_sha256": voice_sha,
        "stock_voice_size": stock_voice_size,
        "pc_voice_range": [PC_STOCK_VOICE_KEEP, total_cnt - 1],
        "ps2_battle_range": [PS2_VOICE_INSERT_START, PS2_VOICE_INSERT_END],
        "ps2_narr_range": [PS2_VOICE_NARR_NEW_START, PS2_VOICE_TOTAL - 1],
        "menghuo_voice_count": max(0, total_cnt - PS2_VOICE_TOTAL),
        "voice_count_transcoded": total_cnt - PC_STOCK_VOICE_KEEP,
        "voiceidx_total_entries": total_cnt,
        "transcode_seconds": round(elapsed, 2),
    }
    return bytes(vidx_out), info


def check_no_big5_bytes(blob: bytes, ctx: str) -> None:
    """Assert zero Big5 CJK double-byte sequences in EN text payloads."""
    i = 0
    n = len(blob)
    while i < n:
        b = blob[i]
        if 0xA1 <= b <= 0xF9 and i + 1 < n:
            b2 = blob[i + 1]
            if (0x40 <= b2 <= 0x7E) or (0xA1 <= b2 <= 0xFE):
                # Allow single CP1252 superscript 0xB2 followed by ASCII space/digit/punct if isolated,
                # otherwise reject any CJK-like high-byte pair.
                if b != 0xB2:
                    raise ValueError(
                        f"Potential Big5/CJK byte sequence 0x{b:02X}{b2:02X} in {ctx} @ {i}"
                    )
        i += 1


def main() -> int:
    ap = argparse.ArgumentParser(description="Build EN scenarios_en.portpak & voice_ext.bin")
    ap.add_argument("--pc-dir", type=Path, default=DEFAULT_EN_PC_DIR)
    ap.add_argument("--ps2-dir", type=Path, default=DEFAULT_PS2_EN_DIR, help="PS2 Special EN directory or .iso")
    ap.add_argument(
        "--psp-dir",
        type=Path,
        default=None,
        help="Optional PSP Special directory or .iso for Meng Huo unittype[41] (omitting enables 2-ISO base mode)",
    )
    ap.add_argument(
        "--without-menghuo",
        action="store_true",
        help="Force 2-ISO 41-officer Special mode (0 PSP reads, 62 entries, 585 voices, Yi Ji stays at 41)",
    )
    ap.add_argument("--out-pak", type=Path, default=DEFAULT_OUT_PAK)
    ap.add_argument("--out-voice", type=Path, default=DEFAULT_OUT_VOICE)
    ap.add_argument("--manifest", type=Path, default=DEFAULT_MANIFEST)
    ap.add_argument("--ffmpeg", type=Path, default=DEFAULT_FFMPEG)
    ap.add_argument("--quality", type=float, default=4.0)
    ap.add_argument("--workers", type=int, default=max(4, min(12, os.cpu_count() or 4)))
    ap.add_argument("--skip-voice", action="store_true", help="Reuse existing packs_en/voice_ext.bin")
    av_grp = ap.add_mutually_exclusive_group()
    av_grp.add_argument(
        "--append-voices",
        type=Path,
        default=None,
        help="Optional sequential 16B-aligned KOVS stream to append after 4600 (3-ISO mode only)",
    )
    av_grp.add_argument("--no-append-voices", action="store_true", help="Do not auto-append work/en_mh_voices_53.bin")
    args = ap.parse_args()

    with_menghuo = (not args.without_menghuo) and (args.psp_dir is not None)
    if not with_menghuo and args.append_voices is not None:
        raise ValueError(
            "Cannot pass --append-voices in 2-ISO base mode (provide --psp-dir without --without-menghuo)"
        )

    t_start = time.perf_counter()
    pc_arch = PcLinkArchive(args.pc_dir, prefix="LINKDATA_UK")
    ps2_vs = VirtualSource.from_any(args.ps2_dir).resolve_usrdir("ps2")
    ps2_arch = Ps2LinkArchive.from_source(ps2_vs, "LINKDATA")
    if ps2_arch.count != PS2_EN_ENTRY_COUNT:
        raise ValueError(
            f"Expected PS2 Special EN LINKDATA ({PS2_EN_ENTRY_COUNT} entries), got {ps2_arch.count} in {ps2_vs.display_name}"
        )
    psp_arc: Optional[PspCanonicalArchive] = (
        open_psp_sm4l_optional(args.psp_dir, require_cht=False) if with_menghuo else None
    )
    mode_lbl = "3-ISO full (73 entries, Meng Huo enabled)" if with_menghuo else "2-ISO base (62 entries, 0 PSP)"
    print(
        f"[EN] PC LINKDATA_UK={pc_arch.count} | PS2 EN LINKDATA={ps2_arch.count} "
        f"| PSP={psp_arc.region if psp_arc else 'disabled'} | {mode_lbl}"
    )

    pak_entries: Dict[int, bytes] = {}
    scen_reports: List[dict] = []
    all_req_voices = set()
    vanilla_pc_yiji_ids: List[int] = []
    tot_named_restored = 0
    tot_capt_restored = 0
    tot_chief_restored = 0
    tot_chief_attr_restored = 0
    tot_sub_attr_restored = 0
    tot_dup_skipped = 0

    # 1a. 45 PC-Enhanced SP hybrid EN scenarios (VID 3600..3644) + optional 11 minimal pure-PC Yi Ji patches (3-ISO only)
    print(
        "[EN] Building 45 PC-Enhanced SP hybrid scenarios (VID 3600..3644)"
        + (" + minimal Yi Ji patches..." if with_menghuo else " (2-ISO: Yi Ji stays at 41, 0 vanilla overrides)...")
    )
    for scen_id in range(45):
        raw, _ = ps2_arch.read_entry(65 + scen_id)
        pc_ref = pc_arch.read_entry(EN_VID_VANILLA_SCEN_BASE + scen_id)

        if with_menghuo:
            pc_patched, yiji_cnt = patch_vanilla_pc_yiji_only(pc_ref, scen_id)
            if yiji_cnt > 0:
                validate_scenario_vm(pc_patched, scen_id, max_voice_id=PS2_VOICE_TOTAL, with_menghuo=True)
                pak_entries[EN_VID_VANILLA_SCEN_BASE + scen_id] = pc_patched
                vanilla_pc_yiji_ids.append(EN_VID_VANILLA_SCEN_BASE + scen_id)

        conv, st = convert_scenario_en(
            raw, scen_id, pc_ref_raw=pc_ref, fix_xiapi_ev43=True, with_menghuo=with_menghuo
        )
        validate_scenario_vm(conv, scen_id, max_voice_id=PS2_VOICE_TOTAL, with_menghuo=with_menghuo)
        vid = VID_VANILLA_SP_BASE + scen_id
        st["vid"] = vid
        pak_entries[vid] = conv
        scen_reports.append(st)
        all_req_voices.update(st["voice_ids_ge_4016"])
        tot_named_restored += st["seg1_named_restored"]
        tot_capt_restored += st["seg1_capt_restored"]
        tot_chief_restored += st["seg1_chief_restored"]
        tot_chief_attr_restored += st["seg1_chief_attr_restored"]
        tot_sub_attr_restored += st["seg1_sub_attr_restored"]
        tot_dup_skipped += st["seg1_dup_skipped"]

    print(
        f"  45 hybrid scenarios built | restored named={tot_named_restored}, capt={tot_capt_restored}, "
        f"chief={tot_chief_restored}, chief_attr={tot_chief_attr_restored}, sub_attr={tot_sub_attr_restored} "
        f"(dup_skip={tot_dup_skipped}) | "
        f"pure-PC Yi Ji patches={len(vanilla_pc_yiji_ids)} ({vanilla_pc_yiji_ids})"
    )

    # 1b. 13 Special EN scenarios (PS2[115..127] -> VID 2260..2272)
    print("[EN] Converting 13 Special EN scenarios (VID 2260..2272)...")
    for scen_id in range(50, 63):
        raw, _ = ps2_arch.read_entry(65 + scen_id)
        conv, st = convert_scenario_en(raw, scen_id, with_menghuo=with_menghuo)
        validate_scenario_vm(conv, scen_id, max_voice_id=PS2_VOICE_TOTAL, with_menghuo=with_menghuo)
        vid = VID_SCENARIO_BASE + (scen_id - 50)
        st["vid"] = vid
        pak_entries[vid] = conv
        scen_reports.append(st)
        all_req_voices.update(st["voice_ids_ge_4016"])
        print(
            f"  scen {scen_id} -> VID {vid} ({len(conv):6d} B) | ev={st['n_events']:3d} "
            f"| ut(-2): s1={st['seg1_remapped']:2d} s2={st['seg2_remapped']} s5={st['seg5_remapped']:2d} "
            f"| voi_remap={st['seg8_voices_remapped']:2d} (>=4016:{len(st['voice_ids_ge_4016']):2d}) | bgm={st['bgm_ids']}"
        )

    # 2. EN[9] common/unittype.bin
    ut_bytes = build_patched_unittype_en(pc_arch, ps2_arch, psp_arc, with_menghuo=with_menghuo)
    pak_entries[EN_VID_UNITTYPE] = ut_bytes
    print(f"  EN[{EN_VID_UNITTYPE}] common/unittype.bin ({len(ut_bytes)} B, 467 rows, menghuo={with_menghuo})")

    # 3. EN[32] ui/snsel_e.mes (63 entries from PS2 EN #1460)
    snsel_mes, _ = ps2_arch.read_entry(1460)
    snsel_strs = parse_str_table(snsel_mes)
    if len(snsel_strs) != 63:
        raise ValueError(f"Expected 63 entries in PS2 EN #1460 snsel_e.mes, got {len(snsel_strs)}")
    for idx_s, s in enumerate(snsel_strs):
        check_no_big5_bytes(s, f"snsel_e.mes[{idx_s}]")
    pak_entries[EN_VID_SNSEL_MES] = snsel_mes
    print(f"  EN[{EN_VID_SNSEL_MES}] ui/snsel_e.mes ({len(snsel_mes)} B, 63 EN entries)")

    # 4. EN[6] ui/loading_e.mes (105 entries)
    loading_mes = build_extended_loading_mes_en(pc_arch, ps2_arch)
    for idx_s, s in enumerate(parse_str_table(loading_mes)):
        check_no_big5_bytes(s, f"loading_e.mes[{idx_s}]")
    pak_entries[EN_VID_LOADING_MES] = loading_mes
    print(f"  EN[{EN_VID_LOADING_MES}] ui/loading_e.mes ({len(loading_mes)} B, 105 EN entries)")

    # 5. Voice check + EN[3] voiceidx.bin + packs_en/voice_ext.bin
    missing_v = [v for v in sorted(all_req_voices) if not (PC_STOCK_VOICE_KEEP <= v < PS2_VOICE_TOTAL)]
    if missing_v:
        raise ValueError(f"Mapped scenario voices out of range [{PC_STOCK_VOICE_KEEP}..{PS2_VOICE_TOTAL - 1}]: {missing_v}")

    append_voices_path = args.append_voices if with_menghuo else None
    if (
        with_menghuo
        and append_voices_path is None
        and (not args.no_append_voices)
        and args.out_pak.resolve() == DEFAULT_OUT_PAK.resolve()
        and DEFAULT_APPEND_VOICES.exists()
    ):
        append_voices_path = DEFAULT_APPEND_VOICES
        print(f"  [EN] Auto-preserving Phase 9F appended voices: {append_voices_path}")
    elif append_voices_path is not None and not append_voices_path.exists():
        raise FileNotFoundError(f"Missing --append-voices file: {append_voices_path}")

    print(
        f"[EN] Building voice_ext.bin & EN[{EN_VID_VOICEIDX}] voiceidx.bin "
        f"(skip_voice={args.skip_voice}, workers={args.workers}, append_mh={append_voices_path is not None})..."
    )
    vidx_bytes, voice_info = build_voice_ext_and_idx_en(
        pc_arch,
        ps2_vs,
        args.out_voice,
        args.ffmpeg,
        args.quality,
        args.workers,
        skip_voice=args.skip_voice,
        append_voices_path=append_voices_path,
    )
    pak_entries[EN_VID_VOICEIDX] = vidx_bytes
    print(
        f"  voice_ext.bin: {voice_info['voice_ext_bytes'] / (1024 * 1024):.2f} MiB "
        f"({voice_info['voice_count_transcoded']} KOVS clips in {voice_info['transcode_seconds']}s)"
    )

    # 6. Write & verify packs_en/scenarios_en.portpak
    assert 7 not in pak_entries, "EN[7] ui/ascii.lzp must never be in scenarios_en.portpak"
    expected_entries = 73 if with_menghuo else 62
    assert len(pak_entries) == expected_entries, (
        f"Expected {expected_entries} entries in scenarios_en.portpak (menghuo={with_menghuo}), got {len(pak_entries)}"
    )
    args.out_pak.parent.mkdir(parents=True, exist_ok=True)
    write_portpak(args.out_pak, pak_entries, use_lz4=False, stock_count=PC_EN_ENTRY_COUNT)
    verify_portpak(args.out_pak, stock_count=PC_EN_ENTRY_COUNT)
    pak_sha = hashlib.sha256(args.out_pak.read_bytes()).hexdigest()

    manifest = {
        "out_pak": str(args.out_pak),
        "out_pak_bytes": args.out_pak.stat().st_size,
        "out_pak_sha256": pak_sha,
        "menghuo_enabled": with_menghuo,
        "total_entries": len(pak_entries),
        "sources": {
            "pc_region": "en",
            "ps2_region": "en",
            "psp_region": psp_arc.region if psp_arc else None,
            "psp_archive": psp_arc.archive_name if psp_arc else None,
            "psp_experimental": bool(psp_arc.experimental) if psp_arc else False,
        },
        "vanilla_45_included": True,
        "vanilla_sp_vid_base": VID_VANILLA_SP_BASE,
        "vanilla_pc_yiji_patched_ids": vanilla_pc_yiji_ids,
        "m82_seg1_restored": {
            "named": tot_named_restored,
            "captains": tot_capt_restored,
            "chiefs": tot_chief_restored,
            "dup_skipped": tot_dup_skipped,
        },
        "total_pak_entries": len(pak_entries),
        "unique_new_battle_voices": len(all_req_voices),
        "voice": voice_info,
        "scenarios": scen_reports,
        "elapsed_seconds": round(time.perf_counter() - t_start, 2),
    }
    args.manifest.parent.mkdir(parents=True, exist_ok=True)
    args.manifest.write_text(json.dumps(manifest, indent=2, ensure_ascii=False), encoding="utf-8")
    print(
        f"\nOK: {args.out_pak.name} ({args.out_pak.stat().st_size / 1024:.1f} KiB, {len(pak_entries)} entries) "
        f"+ {args.out_voice.name} ({voice_info['voice_ext_bytes'] / (1024 * 1024):.2f} MiB) "
        f"built & verified in {manifest['elapsed_seconds']}s!"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
