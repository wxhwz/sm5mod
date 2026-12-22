#!/usr/bin/env python3
"""
build_scenarios_tw.py - Layer 2 TW Scenario, Voice & Text Offline Builder

Builds self-contained Traditional Chinese scenario & voice assets under _sm5mod/packs_tw/
(100% symmetric with build_scenarios_en.py; 0 dependency on _portmod/):

  1. packs_tw/scenarios_tw.portpak (73 entries, exact TW LINKDATA_T IDs):
     - TW[3]    : sound/voice/voiceidx.bin (4,601 stock+PS2, or 4,654 with 53 Meng Huo voices)
     - TW[6]    : ui/loading_t.mes (105 Big5 entries: 0..49 stock + 50..62 Special + 63..104 shifted)
     - TW[8]    : common/unittype.bin (467x72B: [40].u32[1]=0, [41]=MengHuo PSP stats, [331]=YiJi)
     - TW[31]   : ui/snsel_t.mes (63 Big5 scenario descriptions from PS2 TW #1460)
     - 11 pure-PC Yi Ji patched vanilla scenarios (out of TW[200..244]; 34 unchanged pass through)
     - VID 2260..2272 : 13 Special TW scenarios (PS2[115..127] + 53sn Tongguan typo fix)
     - VID 3600..3644 : 45 PC-Enhanced SP hybrid TW scenarios (PS2[65..109] + PC sub-officer
                        restoration + Xiapi EV[43] Cao Pi fix + Chibi/Hefei gimmick remaps +
                        PC-style manual line wrapping)
  2. packs_tw/voice_ext.bin:
     - 585 PS2 Special JP KOVS voices (PC 4016..4600) + optional appended KOVS clips
       (e.g. 53 PSP Meng Huo JP voices 4601..4653 via --append-voices / auto-detected
       work/tw_mh_voices_53.bin -> 638 clips total).
  3. packs_tw/scenarios_tw_manifest.json
"""

from __future__ import annotations

import argparse
import concurrent.futures
import hashlib
import json
import os
from pathlib import Path
import re
import struct
import sys
import time
from typing import Dict, List, Optional, Tuple, Union

SCRIPT_DIR = Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

try:
    from .common_constants import (
        DEFAULT_FFMPEG,
        DEFAULT_PACKS_TW_DIR,
        DEFAULT_PC_TW_DIR,
        DEFAULT_PS2_TW_DIR,
        DEFAULT_WORK_DIR,
        MENGHUO_MODEL_ID,
        MENGHUO_MOTION_ID,
        MENGHUO_NAME_ID,
        MENGHUO_VOICE_GROUP,
        MENGHUO_WEAPON_GROUP,
        PC_TW_ENTRY_COUNT,
        PS2_TW_ENTRY_COUNT,
        YIJI_NEW_NAME_ID,
        YIJI_NEW_UNITTYPE_ROW,
    )
    from .common_readers import (
        PcLinkArchive,
        Ps2LinkArchive,
        PspCanonicalArchive,
        load_valid_big5_info,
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
    from common_constants import (
        DEFAULT_FFMPEG,
        DEFAULT_PACKS_TW_DIR,
        DEFAULT_PC_TW_DIR,
        DEFAULT_PS2_TW_DIR,
        DEFAULT_WORK_DIR,
        MENGHUO_MODEL_ID,
        MENGHUO_MOTION_ID,
        MENGHUO_NAME_ID,
        MENGHUO_VOICE_GROUP,
        MENGHUO_WEAPON_GROUP,
        PC_TW_ENTRY_COUNT,
        PS2_TW_ENTRY_COUNT,
        YIJI_NEW_NAME_ID,
        YIJI_NEW_UNITTYPE_ROW,
    )
    from common_readers import (
        PcLinkArchive,
        Ps2LinkArchive,
        PspCanonicalArchive,
        load_valid_big5_info,
        open_psp_sm4l_optional,
        parse_str_table,
        reassemble_koei_container,
        rebuild_str_table,
        transcode_spu2_to_kovs,
        verify_portpak,
        write_portpak,
    )
    from iso_source import VirtualSource


DEFAULT_OUT_PAK = DEFAULT_PACKS_TW_DIR / "scenarios_tw.portpak"
DEFAULT_OUT_VOICE = DEFAULT_PACKS_TW_DIR / "voice_ext.bin"
DEFAULT_MANIFEST = DEFAULT_PACKS_TW_DIR / "scenarios_tw_manifest.json"
DEFAULT_APPEND_VOICES = DEFAULT_WORK_DIR / "tw_mh_voices_53.bin"

# TW LINKDATA_T exact stock IDs
TW_VID_VOICEIDX = 3
TW_VID_LOADING_MES = 6
TW_VID_UNITTYPE = 8
TW_VID_SNSEL_MES = 31
TW_VID_VANILLA_SCEN_BASE = 200  # 200..244 = 00sn_t.bin .. 44sn_t.bin
TW_VID_VOICE_BIN = 1570         # sound/voice/voice.bin (210,385,680 B)

# Virtual LINKDATA IDs (matches src/content/content_scenario.c)
VID_SCENARIO_BASE = 2260        # 2260..2272 = Special scenarios 50..62
VID_VANILLA_SP_BASE = 3600      # 3600..3644 = PC-Enhanced SP hybrid scenarios 0..44

# Official Koei Big5 typo in 53sn (Tongguan) seg8: 「竟將了孤一君」 -> 「竟將了孤一軍」
TONGGUAN_TYPO_OLD = "竟將了孤一君".encode("cp950")
TONGGUAN_TYPO_NEW = "竟將了孤一軍".encode("cp950")

TW_PC_VOICE_STOCK_SIZE_EXPECTED = 210385680
PC_STOCK_VOICE_KEEP = 4016
PS2_VOICE_TOTAL = 4601
PS2_VOICE_INSERT_START = 3677
PS2_VOICE_INSERT_END = 4189
PS2_VOICE_SHIFT = 513
PS2_VOICE_NEW_TO_PC_DELTA = PC_STOCK_VOICE_KEEP - PS2_VOICE_INSERT_START  # +339
PS2_VOICE_NARR_NEW_START = 4529

# Verified condition & action opcode dword lengths (PC 0x53CED0/0x540070 + PS2 0x2C4A20/0x2BF8D0)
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
    280: 2,
    460: 1,
    470: 1,
    590: 1,
    10002: 3,
    10003: 2,
    10004: 3,
}

_CHIBI_ACT570_REMAP: Dict[int, int] = {
    0: 31, 1: 0, 2: 32, 3: 1, 4: 33, 5: 2,
    6: 3, 7: 4, 9: 6, 10: 7, 12: 24,
    13: 25, 14: 26, 15: 27, 16: 28, 17: 29, 18: 30,
    19: 34, 20: 8,
}
_CHIBI_COND270_REMAP: Dict[int, int] = {
    7: 31,
    10: 10,
}
_HEFEI_NEW_ACT570_REMAP: Dict[int, int] = {
    0: 0, 1: 1, 2: 2, 3: 3, 4: 4,
    6: 4, 7: 5, 8: 6,
}
_HEFEI_NEW_COND270_REMAP: Dict[int, int] = {
    0: 0, 1: 1, 2: 2, 3: 3, 6: 4,
}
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

# CJK punctuation & kinsoku rules for TW PC manual line wrapping
_SENT_END = set("！？。」』")
_CLAUSE_END = set("，、；：")
_ELLIPSIS = "…"
_NO_LINE_START = set("！？。，、；：…‧」』》）】!?.,;:")
_NO_LINE_END = set("「『《（【(")

_PC_TARGET_WRAP_RULES = [
    (re.compile(r"^(玩家於[０-９]+分鐘之內將\x1bC\d%s\x1bR、)(\x1bC\d%s\x1bR.+)$"), r"\1\n\2"),
    (re.compile(r"^(於[０-９]+分鐘之內將\x1bC\d%s\x1bR、)(\x1bC\d%s\x1bR.+)$"), r"\1\n\2"),
    (re.compile(r"^(避免\x1bC\d%s\x1bR、\x1bC\d%s\x1bR、)(\x1bC\d%s\x1bR、\x1bC\d%s\x1bR淪陷)$"), r"\1\n\2"),
    (re.compile(r"^(設法讓我軍存活[０-９]+個軍團以上)(直到取得勝利)$"), r"\1\n\2"),
    (re.compile(r"^(於壓制\x1bC\d%s\x1bR之前，)(.+)$"), r"\1\n\2"),
    (re.compile(r"^(於[０-９]+分鐘之內確保[０-９]+處以上的)(我軍據點)$"), r"\1\n\2"),
    (re.compile(r"^(玩家於[０-９]+分鐘之內擊破敵軍)([０-９]+軍團以上)，並達成(擊破數[０-９]+以上)$"), r"\1\n\2且\3"),
]


# ============================================================================
# Big5 Tokenization, Wrapping & Font Coverage Audit
# ============================================================================

def tokenize_big5_str(blob: bytes) -> List[Tuple[str, bytes, str, float]]:
    """Big5-safe tokenizer: yields (kind, raw_bytes, decoded_char, disp_width)."""
    toks: List[Tuple[str, bytes, str, float]] = []
    i = 0
    n = len(blob)
    while i < n:
        b = blob[i]
        if b == 0:
            break
        if b == 0x1B and i + 1 < n:
            nxt = blob[i + 1]
            ln = 3 if nxt in (ord("C"), ord("P")) else 2
            toks.append(("esc", blob[i : i + ln], "", 0.0))
            i += ln
            continue
        if b == 0x0A:
            toks.append(("nl", b"\n", "\n", 0.0))
            i += 1
            continue
        if b == ord("@") and i + 6 <= n and blob[i + 1 : i + 6].isdigit():
            toks.append(("voice", blob[i : i + 6], blob[i : i + 6].decode("ascii"), 0.0))
            i += 6
            continue
        if 0x81 <= b <= 0xFE and i + 1 < n:
            raw2 = blob[i : i + 2]
            ch = raw2.decode("cp950", "replace")
            toks.append(("big5", raw2, ch, 1.0))
            i += 2
            continue
        raw1 = blob[i : i + 1]
        toks.append(("ascii", raw1, raw1.decode("ascii", "replace"), 0.5))
        i += 1
    return toks


def wrap_big5_two_lines(
    blob: bytes,
    wrap_threshold: float = 20.0,
    max_line: float = 22.0,
    expand_pct_s: bool = False,
    pct_s_width: float = 3.0,
    sentence_break_min_w: float = 0.0,
) -> Tuple[bytes, bool, float]:
    """Insert a single natural '\\n' (0x0A) if display width exceeds wrap_threshold."""
    toks = tokenize_big5_str(blob)
    if any(t[0] == "nl" for t in toks):
        cur = 0.0
        mx = 0.0
        for t in toks:
            if t[0] == "nl":
                mx = max(mx, cur)
                cur = 0.0
            else:
                cur += t[3]
        return blob, False, max(mx, cur)

    voice_tail: List[Tuple[str, bytes, str, float]] = []
    while toks and toks[-1][0] == "voice":
        voice_tail.insert(0, toks.pop())

    widths: List[float] = []
    i = 0
    while i < len(toks):
        if (
            expand_pct_s
            and toks[i][0] == "ascii"
            and toks[i][2] == "%"
            and i + 1 < len(toks)
            and toks[i + 1][2] == "s"
        ):
            widths.append(pct_s_width * 0.5)
            widths.append(pct_s_width * 0.5)
            i += 2
            continue
        widths.append(toks[i][3])
        i += 1

    total_w = sum(widths)
    require_sentence_only = False
    if total_w <= wrap_threshold:
        if sentence_break_min_w > 0.0 and total_w >= sentence_break_min_w:
            require_sentence_only = True
        else:
            return blob, False, total_w

    in_color = [False] * (len(toks) + 1)
    cur_c = False
    for idx, t in enumerate(toks):
        in_color[idx] = cur_c
        if t[0] == "esc":
            if t[1].startswith(b"\x1bC"):
                cur_c = True
            elif t[1] == b"\x1bR":
                cur_c = False
    in_color[len(toks)] = cur_c

    pref = [0.0] * (len(toks) + 1)
    for idx, w in enumerate(widths):
        pref[idx + 1] = pref[idx] + w

    def prev_vis(idx: int) -> str:
        j = idx - 1
        while j >= 0 and toks[j][0] == "esc":
            j -= 1
        return toks[j][2] if j >= 0 else ""

    def next_vis(idx: int) -> str:
        j = idx
        while j < len(toks) and toks[j][0] == "esc":
            j += 1
        return toks[j][2] if j < len(toks) else ""

    best = None
    for idx in range(1, len(toks)):
        if expand_pct_s and toks[idx - 1][2] == "%" and toks[idx][2] == "s":
            continue
        if toks[idx][0] == "esc" and toks[idx][1] == b"\x1bR":
            continue
        if toks[idx - 1][0] == "esc" and toks[idx - 1][1].startswith(b"\x1bC"):
            continue
        w1 = pref[idx]
        w2 = total_w - w1
        if w1 <= 0.0 or w2 <= 0.0 or w1 > max_line or w2 > max_line:
            continue
        pv = prev_vis(idx)
        nv = next_vis(idx)
        if nv in _NO_LINE_START or pv in _NO_LINE_END:
            continue
        if pv in _SENT_END or (pv == _ELLIPSIS and nv != _ELLIPSIS):
            tier = 0
        elif pv in _CLAUSE_END:
            tier = 1
        else:
            tier = 2
        if require_sentence_only and (tier != 0 or in_color[idx] or w1 < 3.0 or w2 < 3.0):
            continue
        color_pen = 1 if in_color[idx] else 0
        cand = (tier, color_pen, abs(w1 - w2), idx)
        if best is None or cand < best:
            best = cand

    if best is None:
        if require_sentence_only:
            return blob, False, total_w
        best_idx = len(toks) // 2
    else:
        best_idx = best[3]
    w1 = pref[best_idx]
    w2 = total_w - w1

    out = bytearray()
    for t in toks[:best_idx]:
        out.extend(t[1])
    out.append(0x0A)
    for t in toks[best_idx:]:
        out.extend(t[1])
    for t in voice_tail:
        out.extend(t[1])
    return bytes(out), True, max(w1, w2)


def wrap_battle_target_pc_style(blob: bytes) -> Tuple[bytes, bool]:
    """Wrap seg10.sub[1][2..4] Battle Target strings matching vanilla TW PC 00..49 templates."""
    if b"\n" in blob:
        return blob, False
    txt = blob.decode("cp950", "strict")
    for pat, repl in _PC_TARGET_WRAP_RULES:
        new_txt, n = pat.subn(repl, txt)
        if n > 0:
            return new_txt.encode("cp950"), True
    est_w = 0.0
    cur_color = ""
    toks = tokenize_big5_str(blob)
    i = 0
    while i < len(toks):
        if toks[i][0] == "esc":
            if toks[i][1].startswith(b"\x1bC"):
                cur_color = toks[i][1][2:3].decode("ascii", "ignore")
            elif toks[i][1] == b"\x1bR":
                cur_color = ""
            i += 1
            continue
        if toks[i][0] == "ascii" and toks[i][2] == "%" and i + 1 < len(toks) and toks[i + 1][2] == "s":
            est_w += 3.5 if cur_color == "4" else 2.3
            i += 2
            continue
        est_w += toks[i][3]
        i += 1
    if est_w <= 15.0:
        return blob, False
    ws, did_w, _ = wrap_big5_two_lines(
        blob, wrap_threshold=15.0, max_line=15.0, expand_pct_s=True, pct_s_width=3.0
    )
    return ws, did_w


def audit_big5_coverage_scenario(blob: bytes, valid_big5: set[int]) -> set[int]:
    """Return any Big5 codes in scenario seg 3/4/6/8/10 absent from valid_big5."""
    missing: set[int] = set()
    segs = [struct.unpack_from("<2I", blob, 4 + i * 8) for i in range(11)]

    def scan(b: bytes) -> None:
        for kind, rb, _ch, _w in tokenize_big5_str(b):
            if kind == "big5":
                code = (rb[0] << 8) | rb[1]
                if code not in valid_big5:
                    missing.add(code)

    for si in (3, 4):
        o, sz = segs[si]
        for s in blob[o : o + sz].split(b"\x00"):
            if s:
                scan(s)
    for si in (6, 8):
        o, sz = segs[si]
        for s in parse_str_table(blob[o : o + sz]):
            scan(s)
    o10, sz10 = segs[10]
    b10 = blob[o10 : o10 + sz10]
    for ssi in (1, 3, 4, 6):
        so, ssz = struct.unpack_from("<2I", b10, 4 + ssi * 8)
        for s in parse_str_table(b10[so : so + ssz]):
            scan(s)
    return missing


# ============================================================================
# Voice ID & Unittype Remapping / Scenario Conversion
# ============================================================================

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


def build_extended_loading_mes_tw(pc_arch: PcLinkArchive, ps2_arch: Ps2LinkArchive) -> bytes:
    """Build TW[6] ui/loading_t.mes (105 Big5 entries)."""
    pc6 = pc_arch.read_entry(TW_VID_LOADING_MES, decompress=False)
    pc_strs = parse_str_table(pc6)
    if len(pc_strs) != 92:
        raise ValueError(f"Expected 92 entries in stock TW[6] loading_t.mes, got {len(pc_strs)}")

    ps2_snsel, _ = ps2_arch.read_entry(1460)
    ps2_strs = parse_str_table(ps2_snsel)
    if len(ps2_strs) != 63:
        raise ValueError(f"Expected 63 entries in PS2 TW #1460 snsel_t.mes, got {len(ps2_strs)}")

    all_strs = pc_strs[:50] + ps2_strs[50:63] + pc_strs[50:]
    assert len(all_strs) == 105
    return rebuild_str_table(all_strs)


def build_patched_unittype_tw(
    pc_arch: PcLinkArchive,
    ps2_arch: Ps2LinkArchive,
    psp_arc: Optional[PspCanonicalArchive] = None,
    *,
    with_menghuo: bool = True,
) -> bytes:
    """Build TW[8] common/unittype.bin (467 x 72B = 33,624 B)."""
    pc_ut = bytearray(pc_arch.read_entry(TW_VID_UNITTYPE, decompress=False))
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
        raise ValueError("unittype[315] Han Sui model mismatch!")
    if struct.unpack_from("<4i", pc_ut, 323 * 72 + 8) != (46, 46, 41, 41):
        raise ValueError("unittype[323] Yang Bai model mismatch!")

    yueying_u1_ps2 = struct.unpack_from("<I", ps2_ut, 40 * 72 + 4)[0]
    if yueying_u1_ps2 != 0:
        raise ValueError(f"Unexpected PS2 unittype[40].u32[1]={yueying_u1_ps2}, expected 0")
    struct.pack_into("<I", pc_ut, 40 * 72 + 4, 0)

    if struct.unpack_from("<i", pc_ut, 41 * 72)[0] != 41:
        raise ValueError("Stock TW unittype[41] name_id != 41 (expected Yi Ji)")
    if struct.unpack_from("<i", pc_ut, YIJI_NEW_UNITTYPE_ROW * 72)[0] != -1:
        raise ValueError("Stock TW unittype[331] name_id != -1 (expected unused dummy slot)")

    if with_menghuo:
        if psp_arc is None:
            raise ValueError("build_patched_unittype_tw requires psp_arc when with_menghuo=True")
        # Relocate Yi Ji (row 41 -> unused row 331)
        yiji_row = bytearray(pc_ut[41 * 72 : 42 * 72])
        struct.pack_into("<i", yiji_row, 0, YIJI_NEW_NAME_ID)
        pc_ut[YIJI_NEW_UNITTYPE_ROW * 72 : (YIJI_NEW_UNITTYPE_ROW + 1) * 72] = yiji_row

        # Populate row 41 with official PSP Special Meng Huo stats + PC zero-collision IDs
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
    """Patch only Yi Ji unittype 41 -> 331 in vanilla PC scenario."""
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
    """Losslessly restore PC named sub-officers (0..344), elite captains (346..349), and Wang Yun."""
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

    # Big5-safe voice tag scan (avoids false positives on Big5 trail bytes 0x40 '@')
    voice_refs = 0
    for s in parse_str_table(blob[o8 : o8 + sz8]):
        for kind, _rb, txt, _w in tokenize_big5_str(s):
            if kind == "voice":
                vid = int(txt[1:])
                if not (0 <= vid < max_voice_id):
                    raise ValueError(f"scen {scen_id}: seg8 voice @{vid:05d} >= {max_voice_id}")
                voice_refs += 1

    return {"n_events": n_ev, "n_conds": n_conds, "n_acts": n_acts, "voice_refs": voice_refs}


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
        raise ValueError("Xiapi EV[43].c1 byte signature mismatch - refusing to patch!")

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


def convert_scenario_tw(
    raw: bytes,
    scen_id: int,
    pc_ref_raw: Optional[bytes] = None,
    fix_xiapi_ev43: bool = True,
    fix_fancheng_ev32: bool = True,
    with_menghuo: bool = True,
) -> Tuple[bytes, dict]:
    buf = bytearray(raw)
    seg_cnt = struct.unpack_from("<I", buf, 0)[0]
    if seg_cnt != 11:
        raise ValueError(f"scen {scen_id}: expected 11 segments, got {seg_cnt}")
    segs = [struct.unpack_from("<2I", buf, 4 + i * 8) for i in range(seg_cnt)]

    stats: dict = {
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
        "seg8_pc_wrap_preserved": 0,
        "seg10_pc_wrap_preserved": 0,
        "voice_ids_ge_4016": [],
        "bgm_ids": [],
        "movie_ids": [],
    }

    # 1. Segment 1: unittype (-2; 43->331 if with_menghuo else 43->41) + optional PC sub-officer restoration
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

    # 3. Segment 5: optional Xiapi EV[43] fix + gimmick/unittype remaps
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

    # Optional vanilla PC reference wrap tables
    pc_s8_wrap_map: Dict[bytes, bytes] = {}
    pc_s10_sub1: List[bytes] = []
    if pc_ref_raw is not None:
        pc_segs = [struct.unpack_from("<2I", pc_ref_raw, 4 + i * 8) for i in range(11)]
        po8, psz8 = pc_segs[8]
        for ps in parse_str_table(pc_ref_raw[po8 : po8 + psz8]):
            ptoks = tokenize_big5_str(ps)
            while ptoks and ptoks[-1][0] == "voice":
                ptoks.pop()
            pbody = b"".join(t[1] for t in ptoks)
            pc_s8_wrap_map[pbody.replace(b"\n", b"")] = pbody
        po10, psz10 = pc_segs[10]
        pb10 = pc_ref_raw[po10 : po10 + psz10]
        pso1, pssz1 = struct.unpack_from("<2I", pb10, 4 + 8)
        pc_s10_sub1 = parse_str_table(pb10[pso1 : pso1 + pssz1])

    # 4. Segment 8: Big5-safe @NNNNN voice remapping + PC-style manual two-line wrapping
    o8, sz8 = segs[8]
    s8_strs = parse_str_table(bytes(buf[o8 : o8 + sz8]))
    typo_fixed = 0
    if scen_id == 53:
        fixed_s8 = []
        for s in s8_strs:
            if TONGGUAN_TYPO_OLD in s:
                typo_fixed += s.count(TONGGUAN_TYPO_OLD)
                s = s.replace(TONGGUAN_TYPO_OLD, TONGGUAN_TYPO_NEW)
            fixed_s8.append(s)
        if typo_fixed != 1:
            raise ValueError(f"53sn Tongguan typo fix expected 1 replacement, got {typo_fixed}")
        s8_strs = fixed_s8
    stats["typo_fixed"] = typo_fixed

    remapped_vids = set()
    v_remapped_cnt = 0
    s8_wrapped_cnt = 0
    s8_pc_preserved = 0
    s8_max_line_w = 0.0
    new_s8_strs: List[bytes] = []
    for raw_s in s8_strs:
        toks = tokenize_big5_str(raw_s)
        voice_bytes = bytearray()
        body_bytes = bytearray()
        for kind, raw_b, txt, _w in toks:
            if kind == "voice":
                ps2_v = int(txt[1:])
                pc_v = remap_ps2_voice_id(ps2_v)
                if pc_v != ps2_v:
                    voice_bytes.extend(f"@{pc_v:05d}".encode("ascii"))
                    v_remapped_cnt += 1
                else:
                    voice_bytes.extend(raw_b)
                if pc_v >= PC_STOCK_VOICE_KEEP:
                    remapped_vids.add(pc_v)
            else:
                body_bytes.extend(raw_b)

        norm_body = bytes(body_bytes).replace(b"\n", b"")
        if pc_s8_wrap_map and norm_body in pc_s8_wrap_map:
            wrapped_s = pc_s8_wrap_map[norm_body] + bytes(voice_bytes)
            s8_pc_preserved += 1
            if b"\n" in pc_s8_wrap_map[norm_body]:
                s8_wrapped_cnt += 1
            cur_w = 0.0
            max_lw = 0.0
            for t in tokenize_big5_str(wrapped_s):
                if t[0] == "nl":
                    max_lw = max(max_lw, cur_w)
                    cur_w = 0.0
                else:
                    cur_w += t[3]
            max_lw = max(max_lw, cur_w)
        else:
            wrapped_s, did_wrap, max_lw = wrap_big5_two_lines(
                bytes(body_bytes) + bytes(voice_bytes),
                wrap_threshold=20.0,
                max_line=22.0,
                expand_pct_s=False,
                sentence_break_min_w=18.0,
            )
            if did_wrap:
                s8_wrapped_cnt += 1
        if max_lw > s8_max_line_w:
            s8_max_line_w = max_lw
        new_s8_strs.append(wrapped_s)
    new_seg8 = rebuild_str_table(new_s8_strs)

    # 5. Segment 10 sub[1]: Win/Lose single-line untouched, Targets PC-style wrapped
    o10, sz10 = segs[10]
    b10 = bytes(buf[o10 : o10 + sz10])
    sub10_cnt = struct.unpack_from("<I", b10, 0)[0]
    sub10_parts: List[bytes] = []
    s10_sub1_wrapped = 0
    s10_pc_preserved = 0
    for si in range(sub10_cnt):
        so, ssz = struct.unpack_from("<2I", b10, 4 + si * 8)
        part = b10[so : so + ssz]
        if si == 1:
            sub1_strs = parse_str_table(part)
            new_sub1: List[bytes] = []
            for idx_s1, s in enumerate(sub1_strs):
                if idx_s1 < 2:
                    new_sub1.append(s)
                elif (
                    idx_s1 < len(pc_s10_sub1)
                    and pc_s10_sub1[idx_s1].replace(b"\n", b"") == s.replace(b"\n", b"")
                ):
                    new_sub1.append(pc_s10_sub1[idx_s1])
                    s10_pc_preserved += 1
                    if pc_s10_sub1[idx_s1] != s:
                        s10_sub1_wrapped += 1
                else:
                    ws, did_w = wrap_battle_target_pc_style(s)
                    if did_w:
                        s10_sub1_wrapped += 1
                    new_sub1.append(ws)
            part = rebuild_str_table(new_sub1)
        sub10_parts.append(part)
    new_seg10 = reassemble_koei_container(sub10_parts) if s10_sub1_wrapped > 0 else b10

    seg_parts: List[bytes] = []
    for i in range(seg_cnt):
        if i == 5:
            seg_parts.append(new_seg5)
        elif i == 8:
            seg_parts.append(new_seg8)
        elif i == 10:
            seg_parts.append(new_seg10)
        else:
            oi, szi = segs[i]
            seg_parts.append(bytes(buf[oi : oi + szi]))
    out_blob = reassemble_koei_container(seg_parts)

    stats["size"] = len(out_blob)
    stats["seg8_voices_remapped"] = v_remapped_cnt
    stats["seg8_lines_wrapped"] = s8_wrapped_cnt
    stats["seg8_pc_wrap_preserved"] = s8_pc_preserved
    stats["seg8_max_line_w"] = s8_max_line_w
    stats["seg10_sub1_wrapped"] = s10_sub1_wrapped
    stats["seg10_pc_wrap_preserved"] = s10_pc_preserved
    stats["voice_ids_ge_4016"] = sorted(remapped_vids)
    stats["bgm_ids"] = sorted(bgm_set)
    stats["movie_ids"] = sorted(mov_set)
    return out_blob, stats


# ============================================================================
# Extended Voice Archive (585 PS2 JP + optional atomic --append-voices)
# ============================================================================

def get_ext_voice_pairs() -> List[Tuple[int, int]]:
    pairs: List[Tuple[int, int]] = []
    for ps2_vid in range(PS2_VOICE_INSERT_START, PS2_VOICE_INSERT_END + 1):
        pairs.append((ps2_vid + PS2_VOICE_NEW_TO_PC_DELTA, ps2_vid))
    for ps2_vid in range(PS2_VOICE_NARR_NEW_START, PS2_VOICE_TOTAL):
        pairs.append((ps2_vid, ps2_vid))
    return pairs


def _parse_sequential_kovs_stream(blob: bytes, start_vid: int, ctx: str) -> List[Tuple[int, bytes]]:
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


def build_voice_ext_and_idx_tw(
    pc_arch: PcLinkArchive,
    ps2_source: Union[VirtualSource, Path, str],
    out_voice_path: Path,
    ffmpeg_bin: Path,
    quality: float,
    workers: int,
    skip_voice: bool = False,
    append_voices_path: Optional[Path] = None,
) -> Tuple[bytes, dict]:
    stock_voice_size = pc_arch.entry_size(TW_VID_VOICE_BIN)
    if stock_voice_size != TW_PC_VOICE_STOCK_SIZE_EXPECTED:
        raise ValueError(
            f"TW[1570] voice.bin size {stock_voice_size} != expected {TW_PC_VOICE_STOCK_SIZE_EXPECTED}"
        )

    pc_vidx = pc_arch.read_entry(TW_VID_VOICEIDX, decompress=False)
    pc_cnt = struct.unpack_from("<I", pc_vidx, 0)[0]
    if pc_cnt != PC_STOCK_VOICE_KEEP:
        raise ValueError(f"Unexpected TW PC voiceidx count {pc_cnt} (expected {PC_STOCK_VOICE_KEEP})")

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
        base_cnt = PS2_VOICE_TOTAL - PC_STOCK_VOICE_KEEP  # 585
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
            raise ValueError(f"Unexpected PS2 TW LINKVOI count {voi_arch.count} (expected {PS2_VOICE_TOTAL})")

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


# ============================================================================
# CLI Entry
# ============================================================================

def main() -> int:
    ap = argparse.ArgumentParser(description="Build Layer 2 TW scenarios_tw.portpak & voice_ext.bin")
    ap.add_argument("--pc-dir", type=Path, default=DEFAULT_PC_TW_DIR)
    ap.add_argument("--ps2-dir", type=Path, default=DEFAULT_PS2_TW_DIR, help="PS2 Special TW directory or .iso")
    ap.add_argument(
        "--psp-dir",
        type=Path,
        default=None,
        help="Optional PSP Special directory or .iso (omitting enables 2-ISO 41-officer base mode)",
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
    ap.add_argument("--skip-voice", action="store_true", help="Reuse existing packs_tw/voice_ext.bin")
    av_grp = ap.add_mutually_exclusive_group()
    av_grp.add_argument(
        "--append-voices",
        type=Path,
        default=None,
        help="Optional sequential 16B-aligned KOVS stream to append after 4600 (3-ISO mode only)",
    )
    av_grp.add_argument("--no-append-voices", action="store_true", help="Do not auto-append work/tw_mh_voices_53.bin")
    args = ap.parse_args()

    with_menghuo = (not args.without_menghuo) and (args.psp_dir is not None)
    if not with_menghuo and args.append_voices is not None:
        raise ValueError(
            "Cannot pass --append-voices in 2-ISO base mode (provide --psp-dir without --without-menghuo)"
        )

    t_start = time.perf_counter()
    pc_arch = PcLinkArchive(args.pc_dir, prefix="LINKDATA_T")
    ps2_vs = VirtualSource.from_any(args.ps2_dir).resolve_usrdir("ps2")
    ps2_arch = Ps2LinkArchive.from_source(ps2_vs, "LINKDATA")
    if ps2_arch.count != PS2_TW_ENTRY_COUNT:
        raise ValueError(
            f"Expected PS2 Special TW LINKDATA ({PS2_TW_ENTRY_COUNT} entries), got {ps2_arch.count} in {ps2_vs.display_name}"
        )
    psp_arc: Optional[PspCanonicalArchive] = (
        open_psp_sm4l_optional(args.psp_dir, require_cht=False) if with_menghuo else None
    )
    _stock_big5, valid_big5, big5_info = load_valid_big5_info(args.pc_dir)
    mode_lbl = "3-ISO full (73 entries, Meng Huo enabled)" if with_menghuo else "2-ISO base (62 entries, 0 PSP)"
    print(
        f"[SCEN-TW] PC LINKDATA_T={pc_arch.count} | PS2 TW LINKDATA={ps2_arch.count} "
        f"| PSP={psp_arc.region if psp_arc else 'disabled'} | Big5={len(valid_big5)} ({big5_info['mode']}) | {mode_lbl}"
    )

    pak_entries: Dict[int, bytes] = {}
    scen_reports: List[dict] = []
    all_req_voices = set()
    missing_big5_all: Dict[int, List[str]] = {}
    vanilla_pc_yiji_ids: List[int] = []
    tot_named_restored = 0
    tot_capt_restored = 0
    tot_chief_restored = 0
    tot_chief_attr_restored = 0
    tot_sub_attr_restored = 0
    tot_dup_skipped = 0

    # 1a. 45 PC-Enhanced SP hybrid TW scenarios (VID 3600..3644) + optional 11 pure-PC Yi Ji patches (3-ISO only)
    print(
        "[SCEN-TW] Building 45 PC-Enhanced SP hybrid scenarios (VID 3600..3644)"
        + (" + pure-PC Yi Ji patches..." if with_menghuo else " (2-ISO: Yi Ji stays at 41, 0 vanilla overrides)...")
    )
    for scen_id in range(45):
        raw, _ = ps2_arch.read_entry(65 + scen_id)
        pc_ref = pc_arch.read_entry(TW_VID_VANILLA_SCEN_BASE + scen_id, decompress=False)

        if with_menghuo:
            pc_patched, yiji_cnt = patch_vanilla_pc_yiji_only(pc_ref, scen_id)
            if yiji_cnt > 0:
                validate_scenario_vm(pc_patched, scen_id, max_voice_id=PS2_VOICE_TOTAL, with_menghuo=True)
                pak_entries[TW_VID_VANILLA_SCEN_BASE + scen_id] = pc_patched
                vanilla_pc_yiji_ids.append(TW_VID_VANILLA_SCEN_BASE + scen_id)

        conv, st = convert_scenario_tw(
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
        for c in audit_big5_coverage_scenario(conv, valid_big5):
            missing_big5_all.setdefault(c, []).append(f"scen{scen_id:02d}")

    print(
        f"  45 hybrid scenarios built | restored named={tot_named_restored}, capt={tot_capt_restored}, "
        f"chief={tot_chief_restored}, chief_attr={tot_chief_attr_restored}, sub_attr={tot_sub_attr_restored} "
        f"(dup_skip={tot_dup_skipped}) | "
        f"pure-PC Yi Ji patches={len(vanilla_pc_yiji_ids)} ({vanilla_pc_yiji_ids})"
    )

    # 1b. 13 Special TW scenarios (PS2[115..127] -> VID 2260..2272)
    print("[SCEN-TW] Converting 13 Special TW scenarios (VID 2260..2272)...")
    for scen_id in range(50, 63):
        raw, _ = ps2_arch.read_entry(65 + scen_id)
        conv, st = convert_scenario_tw(raw, scen_id, with_menghuo=with_menghuo)
        validate_scenario_vm(conv, scen_id, max_voice_id=PS2_VOICE_TOTAL, with_menghuo=with_menghuo)
        vid = VID_SCENARIO_BASE + (scen_id - 50)
        st["vid"] = vid
        pak_entries[vid] = conv
        scen_reports.append(st)
        all_req_voices.update(st["voice_ids_ge_4016"])
        for c in audit_big5_coverage_scenario(conv, valid_big5):
            missing_big5_all.setdefault(c, []).append(f"scen{scen_id:02d}")
        typo_tag = " [53sn-TYPO-FIX]" if st.get("typo_fixed") else ""
        print(
            f"  scen {scen_id} -> VID {vid} ({len(conv):6d} B) | ev={st['n_events']:3d}{typo_tag} "
            f"| ut(-2): s1={st['seg1_remapped']:2d} s2={st['seg2_remapped']} s5={st['seg5_remapped']:2d} "
            f"| wrap: s8={st['seg8_lines_wrapped']:2d}(max={st['seg8_max_line_w']:.1f}) s10={st['seg10_sub1_wrapped']} "
            f"| voi>=4016:{len(st['voice_ids_ge_4016']):2d}"
        )

    # 2. TW[8] common/unittype.bin
    ut_bytes = build_patched_unittype_tw(pc_arch, ps2_arch, psp_arc, with_menghuo=with_menghuo)
    pak_entries[TW_VID_UNITTYPE] = ut_bytes
    print(f"  TW[{TW_VID_UNITTYPE}] common/unittype.bin ({len(ut_bytes)} B, 467 rows, menghuo={with_menghuo})")

    # 3. TW[31] ui/snsel_t.mes (63 entries from PS2 TW #1460)
    snsel_mes, _ = ps2_arch.read_entry(1460)
    snsel_strs = parse_str_table(snsel_mes)
    if len(snsel_strs) != 63:
        raise ValueError(f"Expected 63 entries in PS2 TW #1460 snsel_t.mes, got {len(snsel_strs)}")
    for s in snsel_strs:
        for kind, rb, _ch, _w in tokenize_big5_str(s):
            if kind == "big5":
                code = (rb[0] << 8) | rb[1]
                if code not in valid_big5:
                    missing_big5_all.setdefault(code, []).append("snsel_t.mes")
    pak_entries[TW_VID_SNSEL_MES] = snsel_mes
    print(f"  TW[{TW_VID_SNSEL_MES}] ui/snsel_t.mes ({len(snsel_mes)} B, 63 Big5 entries)")

    # 4. TW[6] ui/loading_t.mes (105 entries)
    loading_mes = build_extended_loading_mes_tw(pc_arch, ps2_arch)
    for s in parse_str_table(loading_mes):
        for kind, rb, _ch, _w in tokenize_big5_str(s):
            if kind == "big5":
                code = (rb[0] << 8) | rb[1]
                if code not in valid_big5:
                    missing_big5_all.setdefault(code, []).append("loading_t.mes")
    pak_entries[TW_VID_LOADING_MES] = loading_mes
    print(f"  TW[{TW_VID_LOADING_MES}] ui/loading_t.mes ({len(loading_mes)} B, 105 Big5 entries)")

    if missing_big5_all:
        detail = ", ".join(
            f"0x{c:04X}({','.join(sorted(set(srcs)))})" for c, srcs in sorted(missing_big5_all.items())
        )
        raise ValueError(f"Missing Big5 glyphs detected ({len(missing_big5_all)}): {detail}")
    print(f"  [FONT CHECK] 0 missing Big5 glyphs across all {len(scen_reports)} scenarios + snsel_t/loading_t.mes!")

    # 5. Voices: TW[3] voiceidx.bin + packs_tw/voice_ext.bin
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
        print(f"  [VOICE] Auto-detected {append_voices_path.name} (appending Meng Huo JP voices 4601..)")
    elif append_voices_path is not None and not append_voices_path.exists():
        raise FileNotFoundError(f"Requested --append-voices not found: {append_voices_path}")

    print(
        f"[SCEN-TW] Building TW[3] voiceidx.bin & {args.out_voice.name} "
        f"(skip_voice={args.skip_voice}, workers={args.workers}, append_mh={append_voices_path is not None})..."
    )
    vidx_bytes, voice_info = build_voice_ext_and_idx_tw(
        pc_arch,
        ps2_vs,
        args.out_voice,
        args.ffmpeg,
        args.quality,
        args.workers,
        skip_voice=args.skip_voice,
        append_voices_path=append_voices_path,
    )
    pak_entries[TW_VID_VOICEIDX] = vidx_bytes
    print(
        f"  voice_ext.bin: {voice_info['voice_ext_bytes'] / (1024 * 1024):.2f} MiB "
        f"({voice_info['voice_count_transcoded']} KOVS clips, {voice_info['voiceidx_total_entries']} total idx)"
    )

    expected_entries = 73 if with_menghuo else 62
    assert len(pak_entries) == expected_entries, (
        f"Expected {expected_entries} entries in scenarios_tw.portpak (menghuo={with_menghuo}), got {len(pak_entries)}"
    )
    args.out_pak.parent.mkdir(parents=True, exist_ok=True)
    write_portpak(args.out_pak, pak_entries, use_lz4=False, stock_count=PC_TW_ENTRY_COUNT)
    assert verify_portpak(args.out_pak, stock_count=PC_TW_ENTRY_COUNT) == len(pak_entries)
    pak_sha = hashlib.sha256(args.out_pak.read_bytes()).hexdigest()

    manifest = {
        "schema": "sm5mod_scenarios_tw_v1",
        "out_pak": str(args.out_pak),
        "out_pak_bytes": args.out_pak.stat().st_size,
        "out_pak_sha256": pak_sha,
        "menghuo_enabled": with_menghuo,
        "total_entries": len(pak_entries),
        "total_pak_entries": len(pak_entries),
        "sources": {
            "pc_region": "tw",
            "ps2_region": "tw",
            "psp_region": psp_arc.region if psp_arc else None,
            "psp_archive": psp_arc.archive_name if psp_arc else None,
            "psp_experimental": bool(psp_arc.experimental) if psp_arc else False,
        },
        "big5_validation": big5_info,
        "vanilla_pc_yiji_patched_ids": vanilla_pc_yiji_ids,
        "m82_seg1_restored": {
            "named": tot_named_restored,
            "captains": tot_capt_restored,
            "chiefs": tot_chief_restored,
            "dup_skipped": tot_dup_skipped,
        },
        "unique_new_battle_voices": len(all_req_voices),
        "missing_big5_count": 0,
        "voice": voice_info,
        "scenarios": scen_reports,
        "elapsed_seconds": round(time.perf_counter() - t_start, 2),
    }
    args.manifest.parent.mkdir(parents=True, exist_ok=True)
    args.manifest.write_text(json.dumps(manifest, indent=2, ensure_ascii=False), encoding="utf-8")
    print(
        f"\nOK: {args.out_pak.name} ({args.out_pak.stat().st_size / 1024:.1f} KB, {len(pak_entries)} entries) "
        f"+ {args.out_voice.name} ({voice_info['voice_ext_bytes'] / (1024 * 1024):.2f} MiB) "
        f"built & verified in {manifest['elapsed_seconds']}s!"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
