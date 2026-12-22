#!/usr/bin/env python3
"""
verify_packs.py - Unified Multi-Language PortPak Verification Gate (Layer 1 + Layer 2 TW + Layer 2 EN)

Zero dependency on _portmod/. All pure-art cross-checks reference work/shared_art/.
Supports:
  --target common : Gate L1 (4 neutral packs = 447 entries, 299-row native BulletData, 43-track BGM, 22 shared_art)
  --target tw     : Gate L2-TW (5 TW packs = 109 entries, 638 voices, 110 Big5 sync w/ content_ui_save.c, TW 「孟 獲」 banner)
  --target en     : Gate L2-EN (5 EN packs = 109 entries [menghuo_en=8, no EN[18]], 638 voices, EN banners/cards, 63 MP4s)
                    Runs 100% independently of TW (cross-language VID 2122 check is optional when packs_tw exists!)
  --target all    : Gate L1 + Gate L2-TW + Gate L2-EN + exact 447 + 109 = 556 conservation checks.

Exits 0 only on 100% pass.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import re
import struct
import sys
import tempfile
import time
from pathlib import Path
from typing import Dict, List, Optional, Set, Tuple

import numpy as np
from PIL import Image

SCRIPT_DIR = Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

try:
    from .common_constants import (
        BULLET_MH_COUNT,
        BULLET_MH_RELOC_BASE,
        BULLET_MH_RELOC_SLOT7,
        BULLET_NATIVE_ROWS,
        BULLET_ROW_BYTES,
        DEFAULT_FFPROBE,
        DEFAULT_PACKS_DIR,
        DEFAULT_PACKS_EN_DIR,
        DEFAULT_PACKS_TW_DIR,
        DEFAULT_PC_EN_DIR,
        DEFAULT_PC_TW_DIR,
        DEFAULT_SHARED_ART_DIR,
        DEFAULT_TEXCONV,
        EXTRA_BIG5_CODES,
        L1_NEUTRAL_PACK_NAMES,
        MENGHUO_PC_DEAD_BULLETS,
        PC_EN_ENTRY_COUNT,
        PC_TW_ENTRY_COUNT,
        REPO_ROOT,
        SHARED_ART_MH_CHARA41_T0,
        SHARED_ART_MH_CHARA41_T1,
        SHARED_ART_MH_CHARASEL_T9,
        SHARED_ART_MH_DICT_COORDS,
        SHARED_ART_MH_DICT_T30,
        SHARED_ART_MH_DICT_T31,
        SHARED_ART_MH_RANK_T2,
        SHARED_ART_MH_STATION_ART,
        SHARED_ART_MH_WPNCARD,
        SHARED_ART_SP_CHARA_T0_FMT,
        SHARED_ART_SP_CHARA_T1_FMT,
        SHARED_ART_SP_WPNCARDS,
    )
    from .common_readers import (
        PcLinkArchive,
        crop_rgba,
        extract_gt1g_textures,
        gt1g_tex_info,
        lzp2_decompress,
        make_dds_dxt,
        parse_str_table,
        read_all_portpak_entries,
        read_portpak_entry,
        texconv_decode_to_rgba,
        tight_alpha_bbox,
    )
except ImportError:
    from common_constants import (  # noqa: E402
        BULLET_MH_COUNT,
        BULLET_MH_RELOC_BASE,
        BULLET_MH_RELOC_SLOT7,
        BULLET_NATIVE_ROWS,
        BULLET_ROW_BYTES,
        DEFAULT_FFPROBE,
        DEFAULT_PACKS_DIR,
        DEFAULT_PACKS_EN_DIR,
        DEFAULT_PACKS_TW_DIR,
        DEFAULT_PC_EN_DIR,
        DEFAULT_PC_TW_DIR,
        DEFAULT_SHARED_ART_DIR,
        DEFAULT_TEXCONV,
        EXTRA_BIG5_CODES,
        L1_NEUTRAL_PACK_NAMES,
        MENGHUO_PC_DEAD_BULLETS,
        PC_EN_ENTRY_COUNT,
        PC_TW_ENTRY_COUNT,
        REPO_ROOT,
        SHARED_ART_MH_CHARA41_T0,
        SHARED_ART_MH_CHARA41_T1,
        SHARED_ART_MH_CHARASEL_T9,
        SHARED_ART_MH_DICT_COORDS,
        SHARED_ART_MH_DICT_T30,
        SHARED_ART_MH_DICT_T31,
        SHARED_ART_MH_RANK_T2,
        SHARED_ART_MH_STATION_ART,
        SHARED_ART_MH_WPNCARD,
        SHARED_ART_SP_CHARA_T0_FMT,
        SHARED_ART_SP_CHARA_T1_FMT,
        SHARED_ART_SP_WPNCARDS,
    )
    from common_readers import (  # noqa: E402
        PcLinkArchive,
        crop_rgba,
        extract_gt1g_textures,
        gt1g_tex_info,
        lzp2_decompress,
        make_dds_dxt,
        parse_str_table,
        read_all_portpak_entries,
        read_portpak_entry,
        texconv_decode_to_rgba,
        tight_alpha_bbox,
    )


DEFAULT_MOVIES_TW_DIR = REPO_ROOT / "movies_tw"
DEFAULT_MOVIES_EN_DIR = REPO_ROOT / "movies_en"

TW_STOCK_VOICE_BIN_SIZE = 210_385_680
EN_STOCK_VOICE_BIN_SIZE = 168_847_296
STOCK_VOICE_COUNT = 4016
B1_VOICE_COUNT = 4601
B1_EXT_CLIPS = 585
B3_VOICE_COUNT = 4654
B3_EXT_CLIPS = 638

L1_BASE_PACK_NAMES = ("audio_sfx.portpak", "maps_hd.portpak", "movesets_hd.portpak")
BULLET_BASE_ROWS = 266
SKILL_BIN_BASE_BYTES = 2464
SKILL_BIN_FULL_BYTES = 2524

MENG_HUO_OFFICIAL_ROW41 = (41, 3, 54, 73, 65, 48, 296, 290, 300, 240, 155, 130, 90, 1, 15, 4, 6, 0)
SEG1_UNITTYPE_COLS = (2, 4, 6, 8, 10)
SEG2_UNITTYPE_COLS = (0, 1, 12, 13)

REUSED_BTL_MAP: Dict[int, Tuple[int, int]] = {
    2245: (5, 2),
    2246: (9, 1),
    2247: (10, 3),
    2248: (6, 3),
    2249: (16, 3),
    2250: (18, 2),
    2251: (2, 3),
}

SP_CHARA_UI_EN_MAP: Dict[int, int] = {
    2100: 134,  # Zhang He
    2101: 136,  # Cao Pi
    2102: 137,  # Taishi Ci
    2103: 141,  # Ling Tong
    2104: 144,  # Ma Chao
    2105: 154,  # Yue Ying
}

SP_CHARA_UI_TW_MAP: Dict[int, int] = {
    2100: 133,
    2101: 135,
    2102: 136,
    2103: 140,
    2104: 143,
    2105: 153,
}

# Stock & virtual slots that MUST NEVER appear in Layer 1 neutral packs
FORBIDDEN_L1_STOCK_TW: Set[int] = {
    3, 5, 6, 7, 8, 14, 15, 28, 29, 30, 31, 32, 37, 38, 39, 41, 44, 46, 47,
}
FORBIDDEN_L1_VIRTUAL: Set[int] = (
    set(range(2100, 2106))
    | {2121, 2122, 2125}
    | set(range(2240, 2252))
    | set(range(2260, 2273))
    | set(range(3600, 3645))
)


class CheckRunner:
    def __init__(self) -> None:
        self.passed = 0
        self.failures: List[str] = []

    def check(self, cond: bool, msg: str) -> bool:
        if cond:
            self.passed += 1
            print(f"  [PASS] {msg}")
            return True
        print(f"  [FAIL] {msg}")
        self.failures.append(msg)
        return False


def _expected_gt1g_blob_size(fmt: int, w: int, h: int) -> Optional[int]:
    if fmt == 0x01:
        return 8 + w * h * 4
    if fmt == 0x06:
        return 8 + (w // 4) * (h // 4) * 8
    if fmt == 0x08:
        return 8 + (w // 4) * (h // 4) * 16
    return None


def _parse_koei_container(blob: bytes) -> List[bytes]:
    n = struct.unpack_from("<I", blob, 0)[0]
    if n == 0 or n > 64:
        raise ValueError(f"Invalid Koei container seg count: {n}")
    segs: List[bytes] = []
    for i in range(n):
        off, sz = struct.unpack_from("<2I", blob, 4 + i * 8)
        if off + sz > len(blob):
            raise ValueError(f"Container seg {i} OOB ({off}+{sz} > {len(blob)})")
        segs.append(blob[off : off + sz])
    return segs


def _check_seg8_voice_tags(seg8: bytes, max_voice_id: int) -> Tuple[int, List[int]]:
    if len(seg8) < 4:
        return 0, []
    checked = 0
    oob: List[int] = []
    for s in parse_str_table(seg8):
        for m in re.finditer(rb"@(\d{5})", s):
            vid = int(m.group(1))
            checked += 1
            if vid >= max_voice_id:
                oob.append(vid)
    return checked, oob


def _has_big5_leakage(data: bytes) -> bool:
    """Detect any Big5 double-byte CJK sequence (permits isolated CP1252 0xB2 in stock EN)."""
    i = 0
    n = len(data)
    while i + 1 < n:
        b0 = data[i]
        b1 = data[i + 1]
        if 0xA1 <= b0 <= 0xF9 and b0 != 0xB2 and (0x40 <= b1 <= 0x7E or 0xA1 <= b1 <= 0xFE):
            return True
        i += 1
    return False


def _verify_voice_ext_and_idx(
    cr: CheckRunner,
    lang: str,
    stock_vbin_sz_actual: int,
    stock_vbin_sz_expected: int,
    stock_vidx: bytes,
    new_vidx: bytes,
    voice_ext_path: Path,
    exp_voice_total: int,
    exp_ext_clips: int,
) -> bytes:
    cr.check(
        stock_vbin_sz_actual == stock_vbin_sz_expected,
        f"[{lang}] Stock voice.bin size == {stock_vbin_sz_expected:,} (got {stock_vbin_sz_actual:,})",
    )
    vidx_cnt, vidx_res = struct.unpack_from("<2I", new_vidx, 0)
    cr.check(
        len(new_vidx) == 8 + exp_voice_total * 8 and vidx_cnt == exp_voice_total and vidx_res == 0,
        f"[{lang}] voiceidx.bin hdr={vidx_cnt} len={len(new_vidx)} B (expected {8 + exp_voice_total * 8})",
    )
    cr.check(
        new_vidx[8 : 8 + STOCK_VOICE_COUNT * 8] == stock_vidx[8 : 8 + STOCK_VOICE_COUNT * 8],
        f"[{lang}] voiceidx entries 0..4015 bit-for-bit identical to stock PC",
    )

    ext_bytes = voice_ext_path.read_bytes()
    ext_size = len(ext_bytes)
    non_empty = bad_align = bad_oob = bad_kovs = bad_oggs = 0
    for vid in range(STOCK_VOICE_COUNT, min(vidx_cnt, exp_voice_total)):
        off, sz = struct.unpack_from("<2I", new_vidx, 8 + vid * 8)
        if sz == 0:
            continue
        non_empty += 1
        if off < stock_vbin_sz_expected:
            bad_oob += 1
            continue
        rel = off - stock_vbin_sz_expected
        if (rel & 15) != 0:
            bad_align += 1
        if rel + sz > ext_size:
            bad_oob += 1
            continue
        clip = ext_bytes[rel : rel + sz]
        if len(clip) < 36 or clip[:4] != b"KOVS":
            bad_kovs += 1
            continue
        if bytes(clip[32 + i] ^ i for i in range(4)) != b"OggS":
            bad_oggs += 1

    cr.check(non_empty == exp_ext_clips, f"[{lang}] voice_ext.bin has {exp_ext_clips} KOVS clips (got {non_empty})")
    cr.check(bad_align == 0 and (ext_size & 15) == 0, f"[{lang}] voice_ext offsets & total size 16B-aligned (bad={bad_align}, sz={ext_size})")
    cr.check(bad_oob == 0 and bad_kovs == 0 and bad_oggs == 0, f"[{lang}] All {non_empty} clips valid KOVS+XOR->OggS (oob={bad_oob}, kovs={bad_kovs}, oggs={bad_oggs})")
    return ext_bytes


def _verify_chara_card_order_and_killed(
    t0_rgba: bytearray, label: str, lang: str, strict_tw_mh: bool = False
) -> Tuple[bool, str]:
    arr = np.frombuffer(t0_rgba, dtype=np.uint8).reshape(2048, 2048, 4)

    def card_bg_rgb(y0: int) -> Tuple[float, float, float]:
        p1 = arr[y0 + 36 : y0 + 84, 1440 + 350 : 1440 + 440, :3]
        p2 = arr[y0 + 252 : y0 + 300, 1440 + 60 : 1440 + 150, :3]
        comb = np.concatenate([p1.reshape(-1, 3), p2.reshape(-1, 3)], axis=0).astype(np.float32)
        return float(comb[:, 0].mean()), float(comb[:, 1].mean()), float(comb[:, 2].mean())

    r0, g0, b0 = card_bg_rgb(0)
    r1, g1, b1 = card_bg_rgb(336)
    r2, g2, b2 = card_bg_rgb(672)

    if lang == "en":
        # EN order: Orange@0, Blue@336, Green@672 (DW6_WIN.exe 0x00713850..70)
        if not (r0 > b0 + 15.0 and b1 > r1 + 15.0 and g2 > r2 + 8.0 and g2 > b2 + 8.0):
            return False, (
                f"{label}: EN weapon card order mismatch (exp Orange/Blue/Green, got "
                f"c0=({r0:.0f},{g0:.0f},{b0:.0f}) c1=({r1:.0f},{g1:.0f},{b1:.0f}) c2=({r2:.0f},{g2:.0f},{b2:.0f}))"
            )
        k_crop = arr[1440 : 1440 + 224, 0:784]
        a = k_crop[:, :, 3]
        luma = 0.299 * k_crop[:, :, 0] + 0.587 * k_crop[:, :, 1] + 0.114 * k_crop[:, :, 2]
        ink = (a > 120) & (luma < 140)
        cols = np.where(ink.any(axis=0))[0]
        rows = np.where(ink.any(axis=1))[0]
        if len(cols) == 0 or len(rows) == 0:
            return False, f"{label}: KILLED banner (0,1440,784,224) has no dark calligraphy ink"
        kw = int(cols[-1] - cols[0] + 1)
        kc = 0.5 * (float(cols[0]) + float(cols[-1]))
        if kw < 450 or not (340.0 <= kc <= 445.0):
            return False, f"{label}: KILLED banner unexpected geometry (x=[{cols[0]}..{cols[-1]}], w={kw}, cx={kc:.1f})"
        if int(arr[1664:2048, :, 3].max()) > 16:
            return False, f"{label}: leftover non-transparent pixels below KILLED banner (y>=1664)"
        return True, f"ok (w={kw}, cx={kc:.1f})"

    # TW order: Green@0, Orange@336, Blue@672 (SM5_clean_fix7.exe 0x007148E8)
    if not (g0 > r0 + 8.0 and g0 > b0 + 8.0 and r1 > b1 + 15.0 and b2 > r2 + 15.0):
        return False, (
            f"{label}: TW weapon card order mismatch (exp Green/Orange/Blue, got "
            f"c0=({r0:.0f},{g0:.0f},{b0:.0f}) c1=({r1:.0f},{g1:.0f},{b1:.0f}) c2=({r2:.0f},{g2:.0f},{b2:.0f}))"
        )
    k_crop = arr[1440 : 1440 + 224, 0:656]
    a = k_crop[:, :, 3]
    luma = 0.299 * k_crop[:, :, 0] + 0.587 * k_crop[:, :, 1] + 0.114 * k_crop[:, :, 2]
    ink = (a > 120) & (luma < 150)
    cols = np.where(ink.any(axis=0))[0]
    rows = np.where(ink.any(axis=1))[0]
    if len(cols) == 0 or len(rows) == 0:
        return False, f"{label}: TW killed banner (0,1440,656,224) has no dark calligraphy ink"
    kw = int(cols[-1] - cols[0] + 1)
    kh = int(rows[-1] - rows[0] + 1)
    kc = 0.5 * (float(cols[0]) + float(cols[-1]))
    if int(arr[1664:2048, :, 3].max()) > 16:
        return False, f"{label}: leftover non-transparent pixels below TW killed banner (y>=1664)"
    if strict_tw_mh:
        ays, axs = np.where(a > 16)
        aw = int(axs.max() - axs.min() + 1)
        ah = int(ays.max() - ays.min() + 1)
        acx = 0.5 * (float(axs.min()) + float(axs.max()))
        acy = 0.5 * (float(ays.min()) + float(ays.max()))
        rgb_ink = k_crop[ink, :3].astype(np.int32)
        chroma = np.max(rgb_ink, axis=1) - np.min(rgb_ink, axis=1)
        med_ch = float(np.median(chroma))
        p95_ch = float(np.percentile(chroma, 95))
        if not (
            360 <= aw <= 430
            and 155 <= ah <= 205
            and 305.0 <= acx <= 350.0
            and 105.0 <= acy <= 135.0
            and 300 <= kw <= 400
            and 115 <= kh <= 165
            and med_ch <= 8.0
            and p95_ch <= 20.0
        ):
            return False, (
                f"{label}: TW 「孟 獲」 gate failed (a16={aw}x{ah} c=({acx:.1f},{acy:.1f}), "
                f"dark={kw}x{kh}, chroma_med={med_ch:.1f}, p95={p95_ch:.1f})"
            )
        return True, f"ok (a16={aw}x{ah}, c=({acx:.1f},{acy:.1f}), dark={kw}x{kh}, ch_med={med_ch:.1f})"
    if kw < 260 or kh < 90 or not (260.0 <= kc <= 395.0):
        return False, f"{label}: TW killed banner unexpected geometry (w={kw}, h={kh}, cx={kc:.1f})"
    return True, f"ok (dark={kw}x{kh}, cx={kc:.1f})"


def _verify_se_bank67(cr: CheckRunner, lang: str, hbw: bytes, dbw: bytes) -> None:
    hbw_cnt = struct.unpack_from("<H", hbw, 14)[0] if len(hbw) >= 16 else 0
    hbw_db_sz = struct.unpack_from("<I", hbw, 16)[0] if len(hbw) >= 20 else 0
    bad_waves = []
    if len(hbw) == 680 and hbw_cnt == 15:
        w_offs = struct.unpack_from("<15I", hbw, 20)
        for wi in range(15):
            wb = 12 + w_offs[wi] + 4
            sr_f, ba, ch, _ls, nsam, doff, dlen = struct.unpack_from("<IHHIIII", hbw, wb)
            sr = sr_f & 0x07FFFFFF
            if sr != 48000 or ba != 2 or ch != 1 or nsam == 0 or dlen != nsam * 2 or (doff & 15) != 0 or doff + dlen > hbw_db_sz:
                bad_waves.append(wi)
    cr.check(
        len(hbw) == 680
        and hbw[:8] == b"_HBW0000"
        and hbw_cnt == 15
        and dbw[:8] == b"_DBW0000"
        and len(dbw) == 12 + hbw_db_sz
        and (hbw_db_sz & 15) == 0
        and len(bad_waves) == 0,
        f"[{lang}] VID 2121/2122 Bank 67 valid _HBW0000(680B,15w@48kHz,bad={bad_waves}) + _DBW0000({len(dbw):,}B)",
    )


def _check_manifest_pak_parity(
    cr: CheckRunner,
    mf_path: Path,
    pak_path: Path,
    expected_entries: Optional[int] = None,
    required: bool = True,
) -> Optional[dict]:
    if not cr.check(mf_path.exists() or not required, f"Exists: {mf_path.name}"):
        return None
    if not mf_path.exists():
        return None
    mf = json.loads(mf_path.read_text(encoding="utf-8"))
    actual_bytes = pak_path.stat().st_size
    mf_bytes = mf.get("out_pak_bytes", mf.get("pak_bytes", mf.get("file_size")))
    bytes_ok = mf_bytes == actual_bytes
    mf_sha = mf.get("out_pak_sha256", mf.get("pak_sha256"))
    if mf_sha is not None:
        actual_sha = hashlib.sha256(pak_path.read_bytes()).hexdigest()
        sha_ok = mf_sha == actual_sha
        sha_lbl = f"sha256={actual_sha[:12]}..."
    else:
        sha_ok = True
        sha_lbl = "sha256=n/a"
    mf_cnt = mf.get("total_entries", mf.get("entry_count", mf.get("total_pak_entries")))
    if mf_cnt is None and isinstance(mf.get("entries"), (list, dict)):
        mf_cnt = len(mf["entries"])
    ent_ok = (expected_entries is None) or (mf_cnt == expected_entries)
    cr.check(
        bytes_ok and sha_ok and ent_ok,
        f"{mf_path.name} parity (entries={mf_cnt}, bytes={actual_bytes:,}, {sha_lbl})",
    )
    return mf


def _import_movie_helpers():
    try:
        from .build_movies_en import probe_mp4_profile
        from .build_musou_movie_en import parse_super_bin, serialize_super_bin
    except ImportError:
        from build_movies_en import probe_mp4_profile  # noqa: E402
        from build_musou_movie_en import parse_super_bin, serialize_super_bin  # noqa: E402
    return probe_mp4_profile, parse_super_bin, serialize_super_bin


def _read_shared_art_bytes(cr: CheckRunner, shared_art_dir: Path, filename: str, label: str) -> Optional[bytes]:
    p = shared_art_dir / filename
    if not cr.check(p.exists(), f"{label} shared_art exists: {filename}"):
        return None
    return p.read_bytes()


def _verify_super_bin(
    cr: CheckRunner,
    lang: str,
    stock_raw: bytes,
    new_raw: bytes,
    *,
    check_ascii: bool = False,
    check_no_sjis: bool = False,
) -> None:
    _probe, parse_super_bin, serialize_super_bin = _import_movie_helpers()
    stock_sup = parse_super_bin(stock_raw)
    new_sup = parse_super_bin(new_raw)
    sup_secs = [struct.unpack_from("<II", new_raw, 4 + i * 8) for i in range(7)]
    cr.check(serialize_super_bin(new_sup) == new_raw, f"[{lang}] super bin round-trip byte-exact")
    cr.check(
        (len(new_raw) & 3) == 0 and all((o & 3) == 0 for o, _ in sup_secs),
        f"[{lang}] super bin 4B-aligned container & sections (len={len(new_raw):,} B)",
    )
    cr.check(new_sup["n_ent"] == 253, f"[{lang}] super bin n_ent == 253 (got {new_sup['n_ent']})")
    cr.check(
        new_sup["idx_a"][:189] == stock_sup["idx_a"]
        and new_sup["idx_b"][:189] == stock_sup["idx_b"]
        and new_sup["rows_a"][: len(stock_sup["rows_a"])] == stock_sup["rows_a"]
        and new_sup["rows_b"][: len(stock_sup["rows_b"])] == stock_sup["rows_b"]
        and new_sup["pool_a"][: len(stock_sup["pool_a"])] == stock_sup["pool_a"]
        and new_sup["pool_b1"][: len(stock_sup["pool_b1"])] == stock_sup["pool_b1"]
        and new_sup["pool_b2"][: len(stock_sup["pool_b2"])] == stock_sup["pool_b2"],
        f"[{lang}] super bin slots 0..188 all 7 sections bit-for-bit identical to stock PC",
    )
    a_oob = sum(
        1 for na, ba in new_sup["idx_a"]
        if ba + na > len(new_sup["rows_a"]) or ba + na > len(new_sup["pool_a"])
    )
    b_oob = sum(
        1 for nb, bb in new_sup["idx_b"]
        if bb + nb > len(new_sup["rows_b"]) or bb + nb > len(new_sup["pool_b1"]) or bb + nb > len(new_sup["pool_b2"])
    )
    cr.check(a_oob == 0 and b_oob == 0, f"[{lang}] super bin zero index/pool OOB across all 253 slots (a_oob={a_oob}, b_oob={b_oob})")
    empty_sp = [i for i in range(190, 253) if new_sup["idx_a"][i][0] == 0]
    cr.check(
        new_sup["idx_a"][189][0] == 0 and new_sup["idx_b"][189][0] == 0 and len(empty_sp) == 0,
        f"[{lang}] super bin slot 189 empty & all 63 SP slots (190..252) non-empty (empty={empty_sp[:5]})",
    )
    odd_ts = sum(
        1 for t0, t1 in new_sup["rows_a"][len(stock_sup["rows_a"]) :] for t in (t0, t1)
        if t != 0xFFFF and (t & 1) != 0
    ) + sum(
        1 for _sty, f0, f1 in new_sup["rows_b"][len(stock_sup["rows_b"]) :] for t in (f0, f1)
        if t != 0xFFFF and (t & 1) != 0
    )
    max_na = max(n for n, _ in new_sup["idx_a"])
    max_nb = max(n for n, _ in new_sup["idx_b"])
    cr.check(
        odd_ts == 0 and max_na <= 16 and max_nb <= 8,
        f"[{lang}] super bin 60fps even ts & prim limits OK (odd={odd_ts}, max_na={max_na}<=16, max_nb={max_nb}<=8)",
    )
    if check_ascii:
        non_ascii = sum(
            1 for pool in (
                new_sup["pool_a"][len(stock_sup["pool_a"]) :],
                new_sup["pool_b1"][len(stock_sup["pool_b1"]) :],
                new_sup["pool_b2"][len(stock_sup["pool_b2"]) :],
            )
            for s in pool if any(b >= 0x80 for b in s)
        )
        cr.check(non_ascii == 0, f"[{lang}] super bin appended SP subtitles pure ASCII (non_ascii={non_ascii})")
    if check_no_sjis:
        cr.check(bytes.fromhex("8370835ea2778393") not in new_raw, f"[{lang}] super bin 0 Shift-JIS typo bytes")


def _verify_c_big5_sync(cr: CheckRunner) -> None:
    c_path = REPO_ROOT / "src" / "content" / "content_ui_save.c"
    if not c_path.exists():
        print("  [INFO] Source tree not present; skipping content_ui_save.c Big5 sync check.")
        return
    txt = c_path.read_text(encoding="utf-8")
    m = re.search(r"k_ext_big5_codes\s*\[[^\]]*\]\s*=\s*\{([^}]+)\}", txt, re.S)
    if not cr.check(m is not None, "Found k_ext_big5_codes[] in src/content/content_ui_save.c"):
        return
    c_codes = [int(h, 16) for h in re.findall(r"0x[0-9A-Fa-f]{4}", m.group(1))]
    cr.check(
        c_codes == EXTRA_BIG5_CODES,
        f"EXTRA_BIG5_CODES[110] 100% synced with content_ui_save.c:k_ext_big5_codes ({len(c_codes)} codes)",
    )


# ============================================================================
# GATE L1: Neutral Layer 1 Packs (packs/ + work/shared_art/)
# ============================================================================

def _resolve_verify_mode(
    requested_mode: str,
    target: str,
    packs_dir: Path,
    packs_tw_dir: Optional[Path],
    packs_en_dir: Optional[Path],
) -> str:
    if requested_mode in ("base", "full"):
        return requested_mode
    l1_mh = (packs_dir / "menghuo_hd.portpak").exists()
    tw_mh = packs_tw_dir is not None and (packs_tw_dir / "menghuo_tw.portpak").exists()
    en_mh = packs_en_dir is not None and (packs_en_dir / "menghuo_en.portpak").exists()
    if target == "common":
        return "full" if l1_mh else "base"
    if target == "tw":
        if l1_mh != tw_mh:
            print(
                f"  [WARN] Mixed Meng Huo pack state detected for TW: "
                f"menghuo_hd.portpak={l1_mh}, menghuo_tw.portpak={tw_mh} "
                "(re-run with --clean-stale-menghuo for 2-ISO or include --psp for 3-ISO)"
            )
        return "full" if (tw_mh or l1_mh) else "base"
    if target == "en":
        if l1_mh != en_mh:
            print(
                f"  [WARN] Mixed Meng Huo pack state detected for EN: "
                f"menghuo_hd.portpak={l1_mh}, menghuo_en.portpak={en_mh} "
                "(re-run with --clean-stale-menghuo for 2-ISO or include --psp for 3-ISO)"
            )
        return "full" if (en_mh or l1_mh) else "base"
    if len({l1_mh, tw_mh, en_mh}) > 1:
        print(
            f"  [WARN] Mixed Meng Huo pack state detected across L1/TW/EN: "
            f"hd={l1_mh}, tw={tw_mh}, en={en_mh}"
        )
    return "full" if (l1_mh or tw_mh or en_mh) else "base"


def verify_common(
    cr: CheckRunner,
    packs_dir: Path,
    shared_art_dir: Path,
    pc_tw_dir: Optional[Path],
    pc_en_dir: Optional[Path],
    *,
    mode: str = "full",
) -> Optional[Set[int]]:
    is_full = mode == "full"
    exp_l1_total = 447 if is_full else 433
    exp_l1_stock = 28 if is_full else 27
    exp_l1_virt = 419 if is_full else 406
    exp_sa_count = 22 if is_full else 13
    pack_names = L1_NEUTRAL_PACK_NAMES if is_full else L1_BASE_PACK_NAMES

    print("\n" + "=" * 72)
    print(
        f"GATE L1: Neutral Layer 1 Packs [mode={mode}] "
        f"(packs/ = {exp_l1_total} entries + BGM + {exp_sa_count} shared_art)"
    )
    print("=" * 72)

    exp_counts = {
        "audio_sfx.portpak": 10,
        "maps_hd.portpak": 364,
        "movesets_hd.portpak": 59,
    }
    if is_full:
        exp_counts["menghuo_hd.portpak"] = 14
    else:
        cr.check(
            not (packs_dir / "menghuo_hd.portpak").exists(),
            "[L1] base mode: menghuo_hd.portpak absent (no stale 3-ISO pack)",
        )

    pak_maps: Dict[str, Dict[int, bytes]] = {}
    all_l1_ids: Set[int] = set()
    cross_overlaps: List[str] = []

    for pname in pack_names:
        p = packs_dir / pname
        if not cr.check(p.exists(), f"[L1] Exists: {pname}"):
            continue
        entries = read_all_portpak_entries(p, stock_count=PC_TW_ENTRY_COUNT)
        pak_maps[pname] = entries
        cr.check(
            len(entries) == exp_counts[pname],
            f"[L1] {pname} entry count == {exp_counts[pname]} (got {len(entries)})",
        )
        ov = all_l1_ids & set(entries.keys())
        if ov:
            cross_overlaps.append(f"{pname}:{sorted(ov)[:5]}")
        all_l1_ids.update(entries.keys())

    if len(pak_maps) != len(pack_names):
        return None

    stock_ids = {i for i in all_l1_ids if i < PC_TW_ENTRY_COUNT}
    virt_ids = {i for i in all_l1_ids if i >= 2000}
    cr.check(
        len(all_l1_ids) == exp_l1_total and len(stock_ids) == exp_l1_stock and len(virt_ids) == exp_l1_virt,
        f"[L1] Exact entry conservation: {exp_l1_total} total ({exp_l1_stock} stock + {exp_l1_virt} virtual; "
        f"got {len(all_l1_ids)} = {len(stock_ids)} + {len(virt_ids)})",
    )
    cr.check(
        len(cross_overlaps) == 0,
        f"[L1] Zero cross-pack collisions across {len(pack_names)} neutral packs ({cross_overlaps})",
    )

    bad_stock = sorted(all_l1_ids & FORBIDDEN_L1_STOCK_TW)
    bad_virt = sorted(all_l1_ids & FORBIDDEN_L1_VIRTUAL)
    cr.check(
        len(bad_stock) == 0 and len(bad_virt) == 0,
        f"[L1] Zero localized stock/virtual slots in Layer 1 (stock={bad_stock}, virt={bad_virt})",
    )

    # Verify #17 ui/skill_tree.bin in menghuo_hd.portpak (3-ISO full mode only)
    if is_full:
        mh_entries = pak_maps["menghuo_hd.portpak"]
        if cr.check(17 in mh_entries, "[L1] menghuo_hd.portpak contains neutral #17 ui/skill_tree.bin"):
            st17 = mh_entries[17]
            cr.check(len(st17) == 42 * 392, f"[L1] #17 skill_tree.bin == 16,464 B (got {len(st17)})")
            if pc_tw_dir is not None and (pc_tw_dir / "LINKDATA_T.IDX").exists():
                tw_arc = PcLinkArchive(pc_tw_dir, prefix="LINKDATA_T")
                cr.check(
                    st17[: 41 * 392] == tw_arc.read_entry(17, False),
                    "[L1] #17 skill_tree.bin 0..40 byte-exact to stock TW PC #17",
                )
            if pc_en_dir is not None and (pc_en_dir / "LINKDATA_UK.IDX").exists():
                en_arc = PcLinkArchive(pc_en_dir, prefix="LINKDATA_UK")
                cr.check(
                    st17[: 41 * 392] == en_arc.read_entry(18, False),
                    "[L1] #17 skill_tree.bin 0..40 byte-exact to stock EN PC #18",
                )

    # Verify #9 skill.bin & #1564 BulletData.bin in movesets_hd.portpak
    mv_entries = pak_maps["movesets_hd.portpak"]
    if cr.check(9 in mv_entries, "[L1] movesets_hd.portpak contains #9 skill.bin"):
        sk9 = mv_entries[9]
        exp_sk_rows = 42 if is_full else 41
        exp_sk_bytes = SKILL_BIN_FULL_BYTES if is_full else SKILL_BIN_BASE_BYTES
        sk_cnt = struct.unpack_from("<I", sk9, 0)[0] if len(sk9) >= 4 else -1
        cr.check(
            len(sk9) == exp_sk_bytes and sk_cnt == exp_sk_rows,
            f"[L1] #9 skill.bin {exp_sk_rows} rows == {exp_sk_bytes:,} B (got {len(sk9):,} B, cnt={sk_cnt})",
        )

    if cr.check(1564 in mv_entries, "[L1] movesets_hd.portpak contains #1564 BulletData.bin"):
        bd = mv_entries[1564]
        exp_bd_rows = BULLET_NATIVE_ROWS if is_full else BULLET_BASE_ROWS
        exp_bd_bytes = exp_bd_rows * BULLET_ROW_BYTES
        cr.check(
            len(bd) == exp_bd_bytes,
            f"[L1] #1564 BulletData.bin {exp_bd_rows} rows == {exp_bd_bytes:,} B (got {len(bd):,})",
        )
        if len(bd) == exp_bd_bytes:
            cr.check(
                bd[256 * BULLET_ROW_BYTES : 257 * BULLET_ROW_BYTES] == b"\x00" * BULLET_ROW_BYTES,
                "[L1] #1564 Bullet[256] all-zero sentinel intact",
            )
            b7_f40 = struct.unpack_from("<I", bd, 7 * BULLET_ROW_BYTES + 0x40)[0]
            b7_dur = bd[7 * BULLET_ROW_BYTES + 0x0E]
            if is_full:
                b272_f40 = struct.unpack_from("<I", bd, BULLET_MH_RELOC_SLOT7 * BULLET_ROW_BYTES + 0x40)[0]
                b272_dur = bd[BULLET_MH_RELOC_SLOT7 * BULLET_ROW_BYTES + 0x0E]
                cr.check(
                    b7_f40 == 0x00000800 and b7_dur == 0x3C and b272_f40 == 0x00000111 and b272_dur == 0xFF,
                    f"[L1] #1564 positive dual signature OK (B[7]=0x{b7_f40:X}/{b7_dur}, B[272]=0x{b272_f40:X}/{b272_dur})",
                )
                bad_chain = [
                    BULLET_MH_RELOC_BASE + i
                    for i in range(BULLET_MH_COUNT)
                    if bd[(BULLET_MH_RELOC_BASE + i) * BULLET_ROW_BYTES + 0x4E] != 0
                    or bd[(BULLET_MH_RELOC_BASE + i) * BULLET_ROW_BYTES + 0x4F] != 0xFF
                ]
                cr.check(len(bad_chain) == 0, f"[L1] #1564 Meng Huo 266..298 zero chained sub-bullets (bad={bad_chain})")
            else:
                cr.check(
                    b7_f40 == 0x00000800 and b7_dur == 0x3C,
                    f"[L1] #1564 base 266-row stock signature OK (B[7]=0x{b7_f40:X}/{b7_dur})",
                )

            for lbl, pdir, pref, stock_eid in (
                ("TW", pc_tw_dir, "LINKDATA_T", 1564),
                ("EN", pc_en_dir, "LINKDATA_UK", 1565),
            ):
                if pdir is not None and (pdir / f"{pref}.IDX").exists():
                    arc = PcLinkArchive(pdir, prefix=pref)
                    stock_bd = arc.read_entry(stock_eid, False)
                    bad_slots = [
                        s for s in MENGHUO_PC_DEAD_BULLETS
                        if bd[s * BULLET_ROW_BYTES : (s + 1) * BULLET_ROW_BYTES]
                        != stock_bd[s * BULLET_ROW_BYTES : (s + 1) * BULLET_ROW_BYTES]
                    ]
                    cr.check(
                        len(bad_slots) == 0,
                        f"[L1] #1564 all 33 stock slots (#7/#8/#10/#18/#20/#81/...) byte-exact to stock {lbl} #{stock_eid} (bad={bad_slots})",
                    )

    # Verify packs/BGMLink_ext.g1l (43 tracks; PC LE magic b"_L1G0000", cnt at 0x14, offsets at 0x18)
    bgm_path = packs_dir / "BGMLink_ext.g1l"
    if cr.check(bgm_path.exists(), "[L1] Exists: BGMLink_ext.g1l"):
        bgm_sz = bgm_path.stat().st_size
        with open(bgm_path, "rb") as bf:
            hdr = bf.read(0x18 + 43 * 4)
            magic = hdr[:8]
            hdr_fsz, hdr_sz, _z, cnt = struct.unpack_from("<4I", hdr, 0x08)
            offs = struct.unpack_from(f"<{min(cnt, 43)}I", hdr, 0x18) if cnt > 0 else ()
            bad_bgm_kovs = []
            bad_bgm_oggs = []
            for idx, o in enumerate(offs):
                bf.seek(o)
                clip_hdr = bf.read(36)
                if len(clip_hdr) < 36 or clip_hdr[:4] != b"KOVS":
                    bad_bgm_kovs.append(idx)
                elif bytes(clip_hdr[32 + k] ^ k for k in range(4)) != b"OggS":
                    bad_bgm_oggs.append(idx)
        cr.check(
            magic == b"_L1G0000"
            and hdr_fsz == bgm_sz
            and hdr_sz == 0x18 + 43 * 4
            and cnt == 43
            and len(bad_bgm_kovs) == 0
            and len(bad_bgm_oggs) == 0,
            f"[L1] BGMLink_ext.g1l valid _L1G0000 with 43 KOVS+OggS tracks (sz={bgm_sz:,}, cnt={cnt}, bad_kovs={bad_bgm_kovs}, bad_oggs={bad_bgm_oggs})",
        )

        bgm_mf = packs_dir / "bgm_manifest.json"
        bm: Optional[dict] = None
        if cr.check(bgm_mf.exists(), "[L1] Exists: bgm_manifest.json"):
            bm = json.loads(bgm_mf.read_text(encoding="utf-8"))
            bm_tracks = bm.get("track_count", bm.get("total_tracks"))
            cr.check(
                bm_tracks == 43 and bm.get("out_bgm_bytes") == bgm_sz,
                f"[L1] bgm_manifest.json parity (tracks={bm_tracks}, bytes={bgm_sz:,})",
            )

        stock_src = bm.get("stock_tracks_source") if bm is not None else None
        valid_stock_srcs = (None, "ps3_upgrade", "pc_stock_en", "pc_stock_tw", "pc_stock")
        cr.check(
            stock_src in valid_stock_srcs,
            f"[L1] bgm_manifest.json stock_tracks_source valid (got {stock_src!r})",
        )
        if stock_src == "ps3_upgrade":
            upg_list = bm.get("upgraded_stock_tracks", []) if bm is not None else []
            bad_align = [idx for idx, o in enumerate(offs) if (o & 15) != 0]
            cr.check(
                len(upg_list) == 40 and len(bad_align) == 0,
                f"[L1] BGMLink_ext.g1l PS3-upgraded tracks 0..39 verified (upgraded={len(upg_list)}, bad_align={bad_align})",
            )
        else:
            if stock_src == "pc_stock_en":
                cand_dirs = [pc_en_dir, pc_tw_dir]
            elif stock_src == "pc_stock_tw":
                cand_dirs = [pc_tw_dir, pc_en_dir]
            else:
                cand_dirs = [pc_tw_dir, pc_en_dir]
            cand_bgms = [d / "bgm" / "BGMLink.g1l" for d in cand_dirs if d is not None]
            stock_bgm = next((p for p in cand_bgms if p.exists()), None)
            if stock_bgm is not None and cnt == 43:
                stock_sz = stock_bgm.stat().st_size
                mismatched_tracks = []
                with open(stock_bgm, "rb") as sf, open(bgm_path, "rb") as bf:
                    s_hdr = sf.read(0x18 + 40 * 4)
                    s_cnt = struct.unpack_from("<I", s_hdr, 0x14)[0]
                    if s_cnt != 40:
                        mismatched_tracks.append(f"stock_cnt={s_cnt}")
                    else:
                        s_offs = list(struct.unpack_from("<40I", s_hdr, 0x18)) + [stock_sz]
                        e_offs = list(offs) + [bgm_sz]
                        for ti in range(40):
                            s_len = s_offs[ti + 1] - s_offs[ti]
                            e_len = e_offs[ti + 1] - e_offs[ti]
                            pad = e_len - s_len
                            if not (0 <= pad < 16):
                                mismatched_tracks.append(f"t{ti}:len({s_len}!={e_len})")
                                continue
                            sf.seek(s_offs[ti])
                            bf.seek(e_offs[ti])
                            s_data = sf.read(s_len)
                            e_data = bf.read(s_len)
                            e_pad = bf.read(pad) if pad else b""
                            if hashlib.sha256(s_data).digest() != hashlib.sha256(e_data).digest() or any(e_pad):
                                mismatched_tracks.append(f"t{ti}:sha_or_pad")
                cr.check(
                    len(mismatched_tracks) == 0,
                    f"[L1] BGMLink_ext.g1l tracks 0..39 bit-for-bit lossless vs stock {stock_bgm.parent.parent.name} "
                    f"(source={stock_src or 'legacy'}, bad={mismatched_tracks[:5]})",
                )

    # Verify L1 pack manifests
    manifest_pairs = [
        ("audio_sfx.portpak", "audio_sfx_manifest.json"),
        ("maps_hd.portpak", "maps_manifest.json"),
        ("movesets_hd.portpak", "movesets_manifest.json"),
    ]
    if is_full:
        manifest_pairs.append(("menghuo_hd.portpak", "menghuo_manifest.json"))
    for pname, mname in manifest_pairs:
        mf = _check_manifest_pak_parity(cr, packs_dir / mname, packs_dir / pname, expected_entries=exp_counts[pname])
        if pname == "movesets_hd.portpak" and mf is not None:
            if "menghuo_enabled" in mf:
                cr.check(
                    bool(mf["menghuo_enabled"]) == is_full,
                    f"[L1] movesets_manifest.json menghuo_enabled == {is_full} (got {mf['menghuo_enabled']})",
                )
            if "weapon_model_mode" in mf:
                cr.check(
                    mf["weapon_model_mode"] in ("ps3_t0", "ref_hd_mr", "mixed"),
                    f"[L1] movesets_manifest.json weapon_model_mode valid ({mf['weapon_model_mode']})",
                )

    # Verify lossless work/shared_art/ assets (22 in full mode, 13 SP assets in base mode)
    print(f"\n[L1] Checking {exp_sa_count} lossless work/shared_art/ assets...")
    sa_bad: List[str] = []
    if not cr.check(shared_art_dir.is_dir(), f"[L1] Exists dir: {shared_art_dir}"):
        return all_l1_ids

    sp6_p = shared_art_dir / SHARED_ART_SP_WPNCARDS
    if not sp6_p.exists():
        sa_bad.append(f"{SHARED_ART_SP_WPNCARDS}:missing")
    else:
        sb, _ = extract_gt1g_textures(sp6_p.read_bytes(), big_endian=False)
        if len(sb) != 6 or any(gt1g_tex_info(x)[:3] != (0x08, 512, 1024) or len(x) != 8 + 524288 for x in sb):
            sa_bad.append(f"{SHARED_ART_SP_WPNCARDS}:bad_gt1g")

    gt1g_specs = [(SHARED_ART_SP_CHARA_T1_FMT.format(idx=i), 0x01, 512, 512) for i in range(6)]
    if is_full:
        gt1g_specs += [
            (SHARED_ART_MH_WPNCARD, 0x08, 512, 1024),
            (SHARED_ART_MH_CHARA41_T1, 0x01, 512, 512),
            (SHARED_ART_MH_CHARASEL_T9, 0x08, 2048, 1024),
            (SHARED_ART_MH_DICT_T30, 0x01, 1024, 512),
            (SHARED_ART_MH_DICT_T31, 0x01, 2048, 256),
            (SHARED_ART_MH_RANK_T2, 0x06, 512, 128),
        ]
    for fname, efmt, ew, eh in gt1g_specs:
        fp = shared_art_dir / fname
        if not fp.exists():
            sa_bad.append(f"{fname}:missing")
            continue
        raw = fp.read_bytes()
        exp_sz = _expected_gt1g_blob_size(efmt, ew, eh)
        if gt1g_tex_info(raw) != (efmt, ew, eh, 1) or len(raw) != exp_sz:
            sa_bad.append(f"{fname}:bad_hdr_or_sz")

    png_names = [SHARED_ART_SP_CHARA_T0_FMT.format(idx=i) for i in range(6)]
    if is_full:
        png_names.append(SHARED_ART_MH_CHARA41_T0)
    for fname in png_names:
        fp = shared_art_dir / fname
        if not fp.exists():
            sa_bad.append(f"{fname}:missing")
            continue
        with Image.open(fp) as im:
            if im.mode != "RGBA" or im.size != (2048, 2048):
                sa_bad.append(f"{fname}:bad_mode_or_sz({im.mode},{im.size})")
            else:
                arr = np.asarray(im)
                if int(arr[1440:, :, 3].max()) != 0:
                    sa_bad.append(f"{fname}:y>=1440_not_cleared")

    if is_full:
        st_art_p = shared_art_dir / SHARED_ART_MH_STATION_ART
        if not st_art_p.exists() or st_art_p.stat().st_size != 1024 * 512 * 4:
            sa_bad.append(f"{SHARED_ART_MH_STATION_ART}:missing_or_bad_sz")
        else:
            st_arr = np.frombuffer(st_art_p.read_bytes(), dtype=np.uint8).reshape(512, 1024, 4)
            if int(st_arr[256:512, 0:512, 3].max()) != 0:
                sa_bad.append(f"{SHARED_ART_MH_STATION_ART}:nameplate_not_cleared")

        coords_p = shared_art_dir / SHARED_ART_MH_DICT_COORDS
        if not coords_p.exists() or coords_p.stat().st_size != 5076:
            sa_bad.append(f"{SHARED_ART_MH_DICT_COORDS}:missing_or_bad_sz")

    cr.check(len(sa_bad) == 0, f"[L1] All {exp_sa_count} lossless work/shared_art/ assets valid & clean (bad={sa_bad})")
    return all_l1_ids


# ============================================================================
# GATE L2-TW: Traditional Chinese Layer 2 Packs (packs_tw/ = 109 entries)
# ============================================================================

def verify_tw(
    cr: CheckRunner,
    packs_tw_dir: Path,
    shared_art_dir: Path,
    pc_tw_dir: Path,
    texconv: Path,
    movies_tw_dir: Optional[Path] = None,
    ffprobe_bin: Optional[Path] = None,
    l1_ids: Optional[Set[int]] = None,
    skip_movies: bool = False,
    *,
    mode: str = "full",
) -> None:
    is_full = mode == "full"
    exp_tw_total = 109 if is_full else 90
    exp_tw_stock = 30 if is_full else 14
    exp_tw_virt = 79 if is_full else 76
    exp_scen_cnt = 73 if is_full else 62
    exp_merged_total = 556 if is_full else 523
    exp_l1_total = 447 if is_full else 433

    print("\n" + "=" * 72)
    print(f"GATE L2-TW: Traditional Chinese Layer 2 Packs [mode={mode}] (packs_tw/ = {exp_tw_total} entries)")
    print("=" * 72)

    _verify_c_big5_sync(cr)

    tw_paks = {
        "scenarios_tw.portpak": exp_scen_cnt,
        "ui_tw.portpak": 22,
        "musou_tw.portpak": 5,
        "movie_tw.portpak": 1,
    }
    if is_full:
        tw_paks["menghuo_tw.portpak"] = 8
    else:
        cr.check(
            not (packs_tw_dir / "menghuo_tw.portpak").exists(),
            "[TW] base mode: menghuo_tw.portpak absent (no stale 3-ISO pack)",
        )
    voice_ext = packs_tw_dir / "voice_ext.bin"
    all_exist = cr.check(voice_ext.exists(), f"[TW] Exists: {voice_ext.name}")
    for pname in tw_paks:
        if not cr.check((packs_tw_dir / pname).exists(), f"[TW] Exists: {pname}"):
            all_exist = False
    if not all_exist:
        return

    pc_arc = PcLinkArchive(pc_tw_dir, prefix="LINKDATA_T")
    maps: Dict[str, Dict[int, bytes]] = {}
    all_tw_ids: Set[int] = set()
    cross_ov: List[str] = []
    for pname, exp_n in tw_paks.items():
        ent = read_all_portpak_entries(packs_tw_dir / pname, stock_count=PC_TW_ENTRY_COUNT)
        maps[pname] = ent
        cr.check(len(ent) == exp_n, f"[TW] {pname} entry count == {exp_n} (got {len(ent)})")
        ov = all_tw_ids & set(ent.keys())
        if ov:
            cross_ov.append(f"{pname}:{sorted(ov)[:5]}")
        all_tw_ids.update(ent.keys())

    scen_e = maps["scenarios_tw.portpak"]
    ui_e = maps["ui_tw.portpak"]
    musou_e = maps["musou_tw.portpak"]
    movie_e = maps["movie_tw.portpak"]
    mh_e = maps.get("menghuo_tw.portpak", {})

    cr.check(len(cross_ov) == 0, f"[TW] Zero cross-pack collisions across all {len(tw_paks)} TW packs ({cross_ov})")
    cr.check(
        len(all_tw_ids) == exp_tw_total
        and len({i for i in all_tw_ids if i < PC_TW_ENTRY_COUNT}) == exp_tw_stock
        and len({i for i in all_tw_ids if i >= 2000}) == exp_tw_virt,
        f"[TW] Exact {exp_tw_total} entries ({exp_tw_stock} stock + {exp_tw_virt} virtual; got {len(all_tw_ids)})",
    )
    if is_full:
        cr.check(17 not in mh_e, "[TW] menghuo_tw.portpak strictly excludes neutral #17 ui/skill_tree.bin")
        cr.check(
            set(mh_e.keys()) == {14, 32, 37, 38, 41, 2121, 2122, 2125},
            f"[TW] menghuo_tw.portpak exact 8 IDs (got {sorted(mh_e.keys())})",
        )
    cr.check(
        set(ui_e.keys()) == ({5, 7, 30, 39} | set(range(2100, 2106)) | set(range(2240, 2252))),
        f"[TW] ui_tw.portpak exact 22 IDs (got {len(ui_e)})",
    )
    cr.check(set(musou_e.keys()) == {28, 29, 44, 46, 47}, f"[TW] musou_tw exact IDs {{28,29,44,46,47}}")
    cr.check(set(movie_e.keys()) == {15}, f"[TW] movie_tw exact ID {{15}}")

    if l1_ids is not None:
        l1_l2_ov = sorted(l1_ids & all_tw_ids)
        cr.check(
            len(l1_l2_ov) == 0 and len(l1_ids | all_tw_ids) == exp_merged_total,
            f"[TW] L1({exp_l1_total}) + L2-TW({exp_tw_total}) == {exp_merged_total} exact conservation, 0 overlap (ov={l1_l2_ov})",
        )

    # Voice index + voice_ext.bin (638 clips in full mode, 585 clips in base mode)
    exp_voice_total = B3_VOICE_COUNT if is_full else B1_VOICE_COUNT
    exp_ext_clips = B3_EXT_CLIPS if is_full else B1_EXT_CLIPS
    tw_ext_bytes = _verify_voice_ext_and_idx(
        cr, "TW",
        pc_arc.entry_size(1570), TW_STOCK_VOICE_BIN_SIZE,
        pc_arc.read_entry(3, False), scen_e[3], voice_ext,
        exp_voice_total, exp_ext_clips,
    )

    # Scenarios & text tables
    ut_raw = scen_e[8]
    stock_ut = pc_arc.read_entry(8, False)
    cr.check(len(ut_raw) == 467 * 72, f"[TW] TW[8] unittype.bin == 33,624 B (got {len(ut_raw)})")
    if is_full:
        cr.check(struct.unpack_from("<18i", ut_raw, 41 * 72) == MENG_HUO_OFFICIAL_ROW41, "[TW] TW[8] row 41 == Meng Huo")
        sr41 = list(struct.unpack_from("<18i", stock_ut, 41 * 72))
        nr331 = list(struct.unpack_from("<18i", ut_raw, 331 * 72))
        cr.check(nr331[0] == 331 and nr331[1:] == sr41[1:], "[TW] TW[8] row 331 == Yi Ji relocated from 41")
    else:
        cr.check(
            ut_raw[41 * 72 : 42 * 72] == stock_ut[41 * 72 : 42 * 72]
            and ut_raw[331 * 72 : 332 * 72] == stock_ut[331 * 72 : 332 * 72],
            "[TW] TW[8] base mode: row 41 (Yi Ji) & row 331 intact vs stock PC",
        )
    cr.check(len(parse_str_table(scen_e[6])) == 105, "[TW] TW[6] loading_t.mes == 105 entries")
    cr.check(len(parse_str_table(scen_e[31])) == 63, "[TW] TW[31] snsel_t.mes == 63 entries")

    exp_scen_vids = list(range(2260, 2273)) + list(range(3600, 3645))
    pure_pc_vids = sorted(v for v in scen_e if 200 <= v <= 244)
    exp_pure_pc = 11 if is_full else 0
    cr.check(len(pure_pc_vids) == exp_pure_pc, f"[TW] {exp_pure_pc} pure-PC Yi Ji patches in TW[200..244] (got {len(pure_pc_vids)})")
    tot_voi_oob = tot_bad_ut = bad_segs = 0
    forbid_ut = 41 if is_full else 331
    for vid in exp_scen_vids + pure_pc_vids:
        segs = _parse_koei_container(scen_e[vid])
        if len(segs) != 11:
            bad_segs += 1
            continue
        _c, oob = _check_seg8_voice_tags(segs[8], B1_VOICE_COUNT)
        tot_voi_oob += len(oob)
        if len(segs[1]) == 36 * 128:
            for r in range(36):
                for col in SEG1_UNITTYPE_COLS:
                    if struct.unpack_from("<i", segs[1], r * 128 + col * 4)[0] == forbid_ut:
                        tot_bad_ut += 1
        if len(segs[2]) == 100:
            for col in SEG2_UNITTYPE_COLS:
                if struct.unpack_from("<i", segs[2], col * 4)[0] == forbid_ut:
                    tot_bad_ut += 1
    cr.check(
        bad_segs == 0 and tot_voi_oob == 0 and tot_bad_ut == 0,
        f"[TW] All {len(exp_scen_vids) + len(pure_pc_vids)} scenarios valid "
        f"(bad_segs={bad_segs}, voi_oob={tot_voi_oob}, forbidden_ut_{forbid_ut}={tot_bad_ut})",
    )

    # Musou & Movie subtitles
    stsel_mes_s = parse_str_table(pc_arc.read_entry(29, False))
    stsel_mes_n = parse_str_table(musou_e[29])
    narr_mes_s = parse_str_table(pc_arc.read_entry(47, False))
    narr_mes_n = parse_str_table(musou_e[47])
    cr.check(len(stsel_mes_n) == 23 and len(stsel_mes_s) == 17, "[TW] TW[29] stsel_t.mes == 23 rows")
    cr.check(len(narr_mes_n) == 276 and narr_mes_n[:204] == narr_mes_s, "[TW] TW[47] narration_t.mes == 276 rows (204/204 stock prefix intact)")
    _verify_super_bin(cr, "TW", pc_arc.read_entry(15, False), movie_e[15], check_no_sjis=True)

    # Message & Dictionary & SE Bank 67 (3-ISO full mode only)
    if is_full:
        msg_stock = _parse_koei_container(pc_arc.read_entry(14, False))
        msg_new = _parse_koei_container(mh_e[14])
        mh_msg_vids: List[int] = []
        mh_msg_ok = len(msg_new) == 6 and msg_new[:3] == msg_stock[:3]
        for si, stride, exp_ne in ((3, 30, 30), (4, 42, 14), (5, 42, 7)):
            ss_old = parse_str_table(msg_stock[si])
            ss_new = parse_str_table(msg_new[si])
            if len(ss_new) != 48 * stride or ss_new[: 47 * stride] != ss_old:
                mh_msg_ok = False
            ne = 0
            for s in ss_new[47 * stride : 48 * stride]:
                if s:
                    ne += 1
                    for m in re.finditer(rb"@(\d{5})", s):
                        mh_msg_vids.append(int(m.group(1)))
            if ne != exp_ne:
                mh_msg_ok = False
        cr.check(
            mh_msg_ok and sorted(mh_msg_vids) == list(range(4601, 4652)),
            f"[TW] TW[14] message_t.bin Group 47 30/14/7 lines with @04601..@04651",
        )

        dic_raw = mh_e[37]
        d_offs = struct.unpack_from("<6I", dic_raw, 0)
        d_cnts = [struct.unpack_from("<I", dic_raw, d_offs[i] + 4)[0] for i in range(5)]
        d_tbl5 = d_offs[5] + struct.unpack_from("<I", dic_raw, d_offs[5] + 4)[0]
        d_map_cnt = struct.unpack_from("<I", dic_raw, d_tbl5)[0]
        bad_links = 0
        for sub_i, stride, max_l in ((0, 16, 20), (1, 20, 20), (2, 20, 20), (3, 20, 20), (4, 12, 10)):
            so = d_offs[sub_i]
            for idx in range(d_cnts[sub_i]):
                ho = struct.unpack_from("<I", dic_raw, so + 16 + idx * stride)[0]
                for k in range(max_l):
                    lt, lidx = struct.unpack_from("<HH", dic_raw, so + ho + k * 4)
                    if lt == 5:
                        break
                    if lt not in (1, 2, 3) or lidx >= d_cnts[lt]:
                        bad_links += 1
        cr.check(
            d_cnts == [145, 331, 24, 55, 155] and d_map_cnt == 175 and bad_links == 0,
            f"[TW] TW[37] dictionary_t.bin 145/331/24/55/155 + 175 pins, 0 bad links (bad={bad_links})",
        )
        _verify_se_bank67(cr, "TW", mh_e[2121], mh_e[2122])

    # UI textures & lossless shared_art byte-exact checks
    with tempfile.TemporaryDirectory(prefix="sm5_ver_tw_") as td:
        tmp = Path(td)

        # TW[5] station_t.lzp (38 tex in full, 37 tex in base)
        exp_st_cnt = 38 if is_full else 37
        st_stock, _ = extract_gt1g_textures(pc_arc.read_entry(5, True))
        st_new, _ = extract_gt1g_textures(lzp2_decompress(ui_e[5]))
        cr.check(len(st_new) == exp_st_cnt and st_new[:35] == st_stock, f"[TW] TW[5] station_t.lzp {exp_st_cnt} tex (0..34 stock verbatim; got {len(st_new)})")
        if is_full and len(st_new) == 38:
            _, _, st37_rgba = texconv_decode_to_rgba(
                texconv, tmp, "tw_st37", make_dds_dxt(1024, 512, "DXT5", st_new[37][8 : 8 + 524288])
            )
            empty_reg = [
                nm for nm, rx, ry, rw, rh in (
                    ("diamond", 0, 0, 256, 256), ("dialog", 256, 0, 512, 256),
                    ("tw_nameplate", 0, 256, 512, 176), ("strip", 768, 0, 128, 368),
                )
                if tight_alpha_bbox(crop_rgba(st37_rgba, 1024, rx, ry, rw, rh), rw, rh, thresh=16) is None
            ]
            cr.check(len(empty_reg) == 0, f"[TW] TW[5] tex[37] all 4 Meng Huo regions non-empty (empty={empty_reg})")

        # TW[7] ascii.lzp (2 tex, 11-mip 1024x1024 DXT5)
        f_stock, _ = extract_gt1g_textures(pc_arc.read_entry(7, True))
        f_new, _ = extract_gt1g_textures(lzp2_decompress(ui_e[7]))
        cr.check(
            len(f_new) == 2 and f_new[0] == f_stock[0] and gt1g_tex_info(f_new[1]) == (0x08, 1024, 1024, 11),
            f"[TW] TW[7] ascii.lzp 2 tex (tex[0] stock + tex[1] 1024x1024 DXT5 11-mip; got {gt1g_tex_info(f_new[1]) if len(f_new)>=2 else None})",
        )

        # TW[30] snsel_t.lzp (30 tex)
        sn_stock, _ = extract_gt1g_textures(pc_arc.read_entry(30, True))
        sn_new, _ = extract_gt1g_textures(lzp2_decompress(ui_e[30]))
        cr.check(len(sn_new) == 30 and sn_new[:24] == sn_stock and gt1g_tex_info(sn_new[29])[:3] == (0x01, 512, 512), "[TW] TW[30] snsel_t.lzp 30 tex (0..23 stock + tex[29] BGRA8)")

        # TW[39] camp_t.lzp (53 tex in full, 52 tex in base)
        exp_camp_cnt = 53 if is_full else 52
        cp_stock, _ = extract_gt1g_textures(pc_arc.read_entry(39, True))
        cp_new, _ = extract_gt1g_textures(lzp2_decompress(ui_e[39]))
        sp6_raw = _read_shared_art_bytes(cr, shared_art_dir, SHARED_ART_SP_WPNCARDS, "[TW]")
        mh_card_blob = _read_shared_art_bytes(cr, shared_art_dir, SHARED_ART_MH_WPNCARD, "[TW]") if is_full else None
        t45_ok = len(cp_new) == exp_camp_cnt and gt1g_tex_info(cp_new[45])[:3] == (0x06, 4096, 2048) and len(cp_new[45]) == 8 + 4194304
        cr.check(len(cp_new) == exp_camp_cnt and cp_new[:45] == cp_stock and t45_ok, f"[TW] TW[39] camp_t.lzp {exp_camp_cnt} tex (0..44 stock, tex[45] 4096x2048 DXT1)")
        if t45_ok:
            _, _, tw_t45_rgba = texconv_decode_to_rgba(
                texconv, tmp, "tw_camp45", make_dds_dxt(4096, 2048, "DXT1", cp_new[45][8 : 8 + 4194304])
            )
            tw_t45_arr = np.frombuffer(tw_t45_rgba, dtype=np.uint8).reshape(2048, 4096, 4)
            tw_dark_t45 = [
                (r, c) for r in range(6) for c in range(10)
                if float(tw_t45_arr[r * 240 : (r + 1) * 240, c * 368 : (c + 1) * 368, :3].mean()) < 10.0
            ]
            cr.check(len(tw_dark_t45) == 0, f"[TW] TW[39] tex[45] all 60 gallery thumbnails non-dark (dark={tw_dark_t45})")
        if sp6_raw is not None:
            sp6_blobs, _ = extract_gt1g_textures(sp6_raw, big_endian=False)
            if is_full:
                if mh_card_blob is not None:
                    cr.check(
                        cp_new[46:52] == sp6_blobs and cp_new[52] == mh_card_blob,
                        "[TW] TW[39] tex[46..52] bit-for-bit lossless match to work/shared_art/",
                    )
            else:
                cr.check(
                    cp_new[46:52] == sp6_blobs,
                    "[TW] TW[39] tex[46..51] bit-for-bit lossless match to work/shared_art/",
                )

        # VID 2240..2244 (5 new 2-tex TW btl packs) & VID 2245..2251 (7 reused-map 2-tex TW overlays)
        tw_btl_bad: List[str] = []
        for vid in range(2240, 2245):
            blobs, _ = extract_gt1g_textures(lzp2_decompress(ui_e[vid]))
            if len(blobs) != 2 or gt1g_tex_info(blobs[0])[:3] != (0x06, 2048, 1024) or gt1g_tex_info(blobs[1])[:3] != (0x08, 512, 512):
                tw_btl_bad.append(f"VID {vid}:fmt")
                continue
            _, _, t1_rgba = texconv_decode_to_rgba(texconv, tmp, f"tw_btl_{vid}", make_dds_dxt(512, 512, "DXT5", blobs[1][8 : 8 + 262144]))
            if tight_alpha_bbox(crop_rgba(t1_rgba, 512, 0, 448, 392, 64), 392, 64, thresh=16) is None:
                tw_btl_bad.append(f"VID {vid}:title_empty")
            for ri in range(4):
                if tight_alpha_bbox(crop_rgba(t1_rgba, 512, 0, ri * 112, 328, 112), 328, 112, thresh=16) is None:
                    tw_btl_bad.append(f"VID {vid}:row{ri}_empty")
        for vid, (stock_bg, rank_row) in REUSED_BTL_MAP.items():
            st_b, _ = extract_gt1g_textures(pc_arc.read_entry(89 + stock_bg, True))
            blobs, _ = extract_gt1g_textures(lzp2_decompress(ui_e[vid]))
            if len(blobs) != 2 or blobs[0] != st_b[0] or gt1g_tex_info(blobs[1])[:3] != (0x08, 512, 512):
                tw_btl_bad.append(f"VID {vid}:reused_fmt")
                continue
            _, _, t1_rgba = texconv_decode_to_rgba(texconv, tmp, f"tw_rbtl_{vid}", make_dds_dxt(512, 512, "DXT5", blobs[1][8 : 8 + 262144]))
            if tight_alpha_bbox(crop_rgba(t1_rgba, 512, 0, rank_row * 112, 328, 112), 328, 112, thresh=16) is None:
                tw_btl_bad.append(f"VID {vid}:row{rank_row}_empty")
        cr.check(len(tw_btl_bad) == 0, f"[TW] VID 2240..2251 all 12 TW 2-tex btl packs valid & non-empty (bad={tw_btl_bad})")

        # musou_tw textures: TW[28] stsel_t (49 tex), TW[44] stend_t (4 tex), TW[46] narration_t (5 tex)
        tw_stsel_s, _ = extract_gt1g_textures(pc_arc.read_entry(28, True))
        tw_stsel_n, _ = extract_gt1g_textures(lzp2_decompress(musou_e[28]))
        tw_sp_fmt = (
            len(tw_stsel_n) == 49
            and tw_stsel_n[:37] == tw_stsel_s
            and all(
                gt1g_tex_info(tw_stsel_n[37 + k * 2])[:3] == (0x06, 1024, 1024)
                and gt1g_tex_info(tw_stsel_n[38 + k * 2])[:3] == (0x08, 512, 512)
                for k in range(6)
            )
        )
        cr.check(tw_sp_fmt, "[TW] TW[28] stsel_t.lzp 49 tex (0..36 stock + 6x portrait/mask)")
        if tw_sp_fmt:
            tw_bad_pm = []
            for k in range(6):
                _, _, p_rgba = texconv_decode_to_rgba(texconv, tmp, f"tw_sp_p{k}", make_dds_dxt(1024, 1024, "DXT1", tw_stsel_n[37 + k * 2][8 : 8 + 524288]))
                p_arr = np.frombuffer(p_rgba, dtype=np.uint8).reshape(1024, 1024, 4)
                if float((p_arr[:, :, :3].max(axis=2) > 8).mean()) < 0.02:
                    tw_bad_pm.append(f"p{k}")
                _, _, m_rgba = texconv_decode_to_rgba(texconv, tmp, f"tw_sp_m{k}", make_dds_dxt(512, 512, "DXT5", tw_stsel_n[38 + k * 2][8 : 8 + 262144]))
                m_arr = np.frombuffer(m_rgba, dtype=np.uint8).reshape(512, 512, 4)
                if int(m_arr[:, :, :3].max()) != 0 or float((m_arr[:, :, 3] > 16).mean()) < 0.02:
                    tw_bad_pm.append(f"m{k}")
            cr.check(len(tw_bad_pm) == 0, f"[TW] TW[28] all 6 SP portraits non-empty & masks pure black (bad={tw_bad_pm})")

        tw_stend_s, _ = extract_gt1g_textures(pc_arc.read_entry(44, True))
        tw_stend_n, _ = extract_gt1g_textures(lzp2_decompress(musou_e[44]))
        tw_stend_ok = len(tw_stend_n) == 4 and tw_stend_n[:3] == tw_stend_s and gt1g_tex_info(tw_stend_n[3])[:3] == (0x06, 1024, 128)
        if tw_stend_ok:
            _, _, tw_stend_rgba = texconv_decode_to_rgba(texconv, tmp, "tw_stend3", make_dds_dxt(1024, 128, "DXT1", tw_stend_n[3][8 : 8 + 65536]))
            tw_stend_arr = np.frombuffer(tw_stend_rgba, dtype=np.uint8).reshape(128, 1024, 4)
            tw_dark_cards = [i for i in range(5) if float(tw_stend_arr[:112, i * 192 : (i + 1) * 192, :3].mean()) < 15.0]
            tw_stend_ok = len(tw_dark_cards) == 0
        cr.check(tw_stend_ok, "[TW] TW[44] stend_t.lzp 4 tex (0..2 stock + tex[3] 5 SP result cards non-dark)")

        tw_narr_s, _ = extract_gt1g_textures(pc_arc.read_entry(46, True))
        tw_narr_n, _ = extract_gt1g_textures(lzp2_decompress(musou_e[46]))
        tw_narr_ok = len(tw_narr_n) == 5 and tw_narr_n[:4] == tw_narr_s and gt1g_tex_info(tw_narr_n[4])[:3] == (0x01, 512, 512)
        if tw_narr_ok:
            tw_t4 = np.frombuffer(tw_narr_n[4][8 : 8 + 512 * 512 * 4], dtype=np.uint8).reshape(512, 512, 4)
            tw_empty_tags = [r for r in range(5) if not (tw_t4[r * 80 : (r + 1) * 80, :288, 3] > 16).any()]
            tw_pad_oob = int(tw_t4[:, 288:, 3].max()) + int(tw_t4[400:, :, 3].max())
            tw_narr_ok = len(tw_empty_tags) == 0 and tw_pad_oob == 0
        cr.check(tw_narr_ok, "[TW] TW[46] narration_t.lzp 5 tex (0..3 stock + tex[4] 5 288x80 map tags, 0 bleed)")

        # TW[32], TW[38], TW[41] standalone GT1G+pixel checks + byte-exact against shared_art (3-ISO full mode only)
        if is_full:
            cs_stock, _ = extract_gt1g_textures(pc_arc.read_entry(32, True))
            cs_new, _ = extract_gt1g_textures(lzp2_decompress(mh_e[32]))
            sa_cs9 = _read_shared_art_bytes(cr, shared_art_dir, SHARED_ART_MH_CHARASEL_T9, "[TW]")
            cs_ok = (
                len(cs_new) == 10 and cs_new[:9] == cs_stock
                and gt1g_tex_info(cs_new[9])[:3] == (0x08, 2048, 1024) and len(cs_new[9]) == 8 + 2048 * 1024
                and (sa_cs9 is not None and cs_new[9] == sa_cs9)
            )
            if cs_ok:
                _, _, cs9_rgba = texconv_decode_to_rgba(texconv, tmp, "tw_cs9", make_dds_dxt(2048, 1024, "DXT5", cs_new[9][8:]))
                cs_ok = tight_alpha_bbox(crop_rgba(cs9_rgba, 2048, 0, 0, 1360, 1024), 1360, 1024, thresh=16) is not None
            cr.check(cs_ok, "[TW] TW[32] charasel_t.lzp 10 tex (tex[9] decoded non-empty & byte-exact to shared_art)")

            dc_stock, _ = extract_gt1g_textures(pc_arc.read_entry(38, True))
            dc_new, _ = extract_gt1g_textures(lzp2_decompress(mh_e[38]))
            sa_d30 = _read_shared_art_bytes(cr, shared_art_dir, SHARED_ART_MH_DICT_T30, "[TW]")
            sa_d31 = _read_shared_art_bytes(cr, shared_art_dir, SHARED_ART_MH_DICT_T31, "[TW]")
            dc_ok = (
                len(dc_new) == 32 and dc_new[:30] == dc_stock
                and gt1g_tex_info(dc_new[30])[:3] == (0x01, 1024, 512) and len(dc_new[30]) == 8 + 1024 * 512 * 4
                and gt1g_tex_info(dc_new[31])[:3] == (0x01, 2048, 256) and len(dc_new[31]) == 8 + 2048 * 256 * 4
                and sa_d30 is not None and dc_new[30] == sa_d30
                and sa_d31 is not None and dc_new[31] == sa_d31
            )
            if dc_ok:
                d30_a = np.frombuffer(dc_new[30][8:], dtype=np.uint8).reshape(512, 1024, 4)
                d31_a = np.frombuffer(dc_new[31][8:], dtype=np.uint8).reshape(256, 2048, 4)
                dc_ok = bool((d30_a[:448, :528, 3] > 16).any()) and all(
                    float(d31_a[:224, si * 384 : (si + 1) * 384, :3].mean()) >= 15.0 for si in range(5)
                )
            cr.check(dc_ok, "[TW] TW[38] dictionary_t.lzp 32 tex (tex[30..31] non-empty/non-dark & byte-exact to shared_art)")

            rk_stock, _ = extract_gt1g_textures(pc_arc.read_entry(41, True))
            rk_new, _ = extract_gt1g_textures(lzp2_decompress(mh_e[41]))
            sa_rk2 = _read_shared_art_bytes(cr, shared_art_dir, SHARED_ART_MH_RANK_T2, "[TW]")
            rk_ok = (
                len(rk_new) == 3 and rk_new[:2] == rk_stock
                and gt1g_tex_info(rk_new[2])[:3] == (0x06, 512, 128) and len(rk_new[2]) == 8 + 32768
                and sa_rk2 is not None and rk_new[2] == sa_rk2
            )
            if rk_ok:
                _, _, rk2_rgba = texconv_decode_to_rgba(texconv, tmp, "tw_rk2", make_dds_dxt(512, 128, "DXT1", rk_new[2][8:]))
                rk_ok = float(np.frombuffer(rk2_rgba, dtype=np.uint8).reshape(128, 512, 4)[:80, :400, :3].mean()) >= 15.0
            cr.check(rk_ok, "[TW] TW[41] ranking_t.lzp 3 tex (tex[2] decoded non-dark & byte-exact to shared_art)")

        # VID 2100..2105 (6 SP charaXX_t.lzp)
        tw_sp_bad: List[str] = []
        for idx, vid in enumerate(range(2100, 2106)):
            blobs, _ = extract_gt1g_textures(lzp2_decompress(ui_e[vid]))
            exp_t1_p = shared_art_dir / SHARED_ART_SP_CHARA_T1_FMT.format(idx=idx)
            if not exp_t1_p.exists():
                tw_sp_bad.append(f"VID {vid} missing shared_art {exp_t1_p.name}")
                continue
            if len(blobs) != 2 or gt1g_tex_info(blobs[0])[:3] != (0x08, 2048, 2048) or blobs[1] != exp_t1_p.read_bytes():
                tw_sp_bad.append(f"VID {vid} bad GT1G or tex[1] != shared_art")
                continue
            _, _, t0_rgba = texconv_decode_to_rgba(
                texconv, tmp, f"tw_ch_{vid}", make_dds_dxt(2048, 2048, "DXT5", blobs[0][8 : 8 + 2048 * 2048])
            )
            ok_c, msg_c = _verify_chara_card_order_and_killed(t0_rgba, f"TW VID {vid}", lang="tw")
            if not ok_c:
                tw_sp_bad.append(msg_c)
        cr.check(len(tw_sp_bad) == 0, f"[TW] VID 2100..2105 6 SP charaXX_t.lzp TW card order + killed banner + lossless tex[1] (bad={tw_sp_bad})")

        # VID 2125 chara41_t.lzp (strict 「孟 獲」 defeated calligraphy gate; 3-ISO full mode only)
        if is_full:
            ch41_b, _ = extract_gt1g_textures(lzp2_decompress(mh_e[2125]))
            sa_mh_t1 = _read_shared_art_bytes(cr, shared_art_dir, SHARED_ART_MH_CHARA41_T1, "[TW]")
            ch41_ok = len(ch41_b) == 2 and gt1g_tex_info(ch41_b[0])[:3] == (0x08, 2048, 2048) and (sa_mh_t1 is not None and ch41_b[1] == sa_mh_t1)
            ch41_msg = "bad GT1G or tex[1] != shared_art"
            if ch41_ok:
                _, _, ch41_rgba = texconv_decode_to_rgba(
                    texconv, tmp, "tw_ch41", make_dds_dxt(2048, 2048, "DXT5", ch41_b[0][8 : 8 + 2048 * 2048])
                )
                ch41_ok, ch41_msg = _verify_chara_card_order_and_killed(ch41_rgba, "TW VID 2125", lang="tw", strict_tw_mh=True)
            cr.check(ch41_ok, f"[TW] VID 2125 chara41_t.lzp TW cards + 「孟 獲」 defeated calligraphy ({ch41_msg})")

    # Optional movies_tw/ verification when present on disk
    if (not skip_movies) and movies_tw_dir is not None and movies_tw_dir.is_dir() and any(movies_tw_dir.glob("movie*.mp4")):
        probe_mp4_profile, _, _ = _import_movie_helpers()
        tw_missing_mp4 = [mid for mid in range(193, 256) if not (movies_tw_dir / f"movie{mid:03d}.mp4").exists()]
        tw_bad_mp4 = [
            mid for mid in range(193, 256)
            if (movies_tw_dir / f"movie{mid:03d}.mp4").exists()
            and probe_mp4_profile(movies_tw_dir / f"movie{mid:03d}.mp4", ffprobe_bin=ffprobe_bin) is None
        ]
        cr.check(
            len(tw_missing_mp4) == 0 and len(tw_bad_mp4) == 0,
            f"[TW] Optional movies_tw/ 63 MP4s valid (missing={tw_missing_mp4[:5]}, bad={tw_bad_mp4[:5]})",
        )

    # Manifest parity for TW packs (incl. scenarios_tw voice_ext parity!)
    tw_sc_mf = _check_manifest_pak_parity(
        cr, packs_tw_dir / "scenarios_tw_manifest.json", packs_tw_dir / "scenarios_tw.portpak", expected_entries=exp_scen_cnt
    )
    if tw_sc_mf is not None:
        v_mf = tw_sc_mf.get("voice", {})
        v_sha = hashlib.sha256(tw_ext_bytes).hexdigest()
        exp_vrange = [STOCK_VOICE_COUNT, exp_voice_total - 1]
        cr.check(
            v_mf.get("voice_ext_bytes") == len(tw_ext_bytes)
            and v_mf.get("voice_ext_sha256") == v_sha
            and v_mf.get("stock_voice_size") == TW_STOCK_VOICE_BIN_SIZE
            and v_mf.get("pc_voice_range") == exp_vrange,
            f"[TW] scenarios_tw_manifest.json voice_ext parity (vext={len(tw_ext_bytes):,}, range={exp_vrange}, sha={v_sha[:12]}...)",
        )
    tw_mf_pairs = [
        ("ui_tw.portpak", "ui_tw_manifest.json"),
        ("musou_tw.portpak", "musou_tw_manifest.json"),
        ("movie_tw.portpak", "movie_tw_manifest.json"),
    ]
    if is_full:
        tw_mf_pairs.append(("menghuo_tw.portpak", "menghuo_tw_manifest.json"))
    for pname, mname in tw_mf_pairs:
        _check_manifest_pak_parity(cr, packs_tw_dir / mname, packs_tw_dir / pname, expected_entries=tw_paks[pname])


# ============================================================================
# GATE L2-EN: English Layer 2 Packs (packs_en/ = 109 entries, 0 TW/portmod dep)
# ============================================================================

def verify_en(
    cr: CheckRunner,
    packs_en_dir: Path,
    shared_art_dir: Path,
    pc_en_dir: Path,
    texconv: Path,
    movies_en_dir: Path,
    packs_tw_dir: Optional[Path] = None,
    ffprobe_bin: Optional[Path] = None,
    l1_ids: Optional[Set[int]] = None,
    require_batch2: bool = True,
    require_batch3: bool = True,
    skip_movies: bool = False,
    *,
    mode: str = "full",
) -> None:
    is_full = mode == "full"
    exp_en_total = 109 if is_full else 90
    exp_en_stock = 30 if is_full else 14
    exp_en_virt = 79 if is_full else 76
    exp_scen_cnt = 73 if is_full else 62
    exp_merged_total = 556 if is_full else 523
    exp_l1_total = 447 if is_full else 433

    print("\n" + "=" * 72)
    print(f"GATE L2-EN: English Layer 2 Packs [mode={mode}] (packs_en/ = {exp_en_total} entries, 0 _portmod dep)")
    print("=" * 72)

    if not is_full:
        require_batch3 = False
    if require_batch3:
        require_batch2 = True

    scen_pak = packs_en_dir / "scenarios_en.portpak"
    ui_pak = packs_en_dir / "ui_en.portpak"
    voice_ext = packs_en_dir / "voice_ext.bin"
    mh_pak = packs_en_dir / "menghuo_en.portpak"
    if not is_full:
        cr.check(not mh_pak.exists(), "[EN] base mode: menghuo_en.portpak absent (no stale 3-ISO pack)")
    if not (
        cr.check(scen_pak.exists(), f"[EN] Exists: {scen_pak.name}")
        and cr.check(ui_pak.exists(), f"[EN] Exists: {ui_pak.name}")
        and cr.check(voice_ext.exists(), f"[EN] Exists: {voice_ext.name}")
    ):
        return

    pc_arc = PcLinkArchive(pc_en_dir, prefix="LINKDATA_UK")

    # 1. PortPak integrity & ID contracts
    scen_entries = read_all_portpak_entries(scen_pak, stock_count=PC_EN_ENTRY_COUNT)
    ui_entries = read_all_portpak_entries(ui_pak, stock_count=PC_EN_ENTRY_COUNT)
    cr.check(len(scen_entries) == exp_scen_cnt, f"[EN] scenarios_en.portpak entry count == {exp_scen_cnt} (got {len(scen_entries)})")
    exp_ui_ids = {5, 8, 31, 40} | set(range(2100, 2106)) | set(range(2240, 2252))
    cr.check(set(ui_entries.keys()) == exp_ui_ids, f"[EN] ui_en.portpak exact 22 entries (got {len(ui_entries)})")
    cr.check(len(set(scen_entries.keys()) & set(ui_entries.keys())) == 0, "[EN] Zero VID overlap between scenarios_en and ui_en")
    cr.check(7 not in scen_entries and 7 not in ui_entries, "[EN] FORBIDDEN EN[7] (ui/ascii.lzp) absent from scenarios_en & ui_en")
    cr.check(8 not in scen_entries and 30 not in ui_entries and 39 not in ui_entries and 31 not in scen_entries and 200 not in scen_entries, "[EN] Zero unshifted TW IDs in scenarios_en / ui_en")

    # 2. EN[3] voiceidx.bin & voice_ext.bin
    check_b3 = is_full and (require_batch3 or mh_pak.exists())
    exp_voice_total = B3_VOICE_COUNT if check_b3 else B1_VOICE_COUNT
    exp_ext_clips = B3_EXT_CLIPS if check_b3 else B1_EXT_CLIPS

    ext_bytes = _verify_voice_ext_and_idx(
        cr, "EN",
        pc_arc.entry_size(1571), EN_STOCK_VOICE_BIN_SIZE,
        pc_arc.read_entry(3, False), scen_entries[3], voice_ext,
        exp_voice_total, exp_ext_clips,
    )

    # 3. EN[9] unittype.bin, EN[6] loading_e.mes, EN[32] snsel_e.mes
    ut_raw = scen_entries[9]
    stock_ut = pc_arc.read_entry(9, False)
    cr.check(len(ut_raw) == 467 * 72, f"[EN] EN[9] unittype.bin == 33,624 B (got {len(ut_raw)})")
    if is_full:
        cr.check(struct.unpack_from("<18i", ut_raw, 41 * 72) == MENG_HUO_OFFICIAL_ROW41, "[EN] EN[9] row 41 == official Meng Huo stats")
        sr41 = list(struct.unpack_from("<18i", stock_ut, 41 * 72))
        nr331 = list(struct.unpack_from("<18i", ut_raw, 331 * 72))
        cr.check(nr331[0] == 331 and nr331[1:] == sr41[1:], "[EN] EN[9] row 331 == Yi Ji relocated from row 41")
    else:
        cr.check(
            ut_raw[41 * 72 : 42 * 72] == stock_ut[41 * 72 : 42 * 72]
            and ut_raw[331 * 72 : 332 * 72] == stock_ut[331 * 72 : 332 * 72],
            "[EN] EN[9] base mode: row 41 (Yi Ji) & row 331 intact vs stock PC",
        )

    loading_strs = parse_str_table(scen_entries[6])
    stock_loading = parse_str_table(pc_arc.read_entry(6, False))
    cr.check(
        len(loading_strs) == 105
        and loading_strs[:50] == stock_loading[:50]
        and loading_strs[63:105] == stock_loading[50:92]
        and not any(_has_big5_leakage(s) for s in loading_strs),
        f"[EN] EN[6] loading_e.mes 105 entries, stock intact, 0 Big5",
    )
    snsel_strs = parse_str_table(scen_entries[32])
    cr.check(
        len(snsel_strs) == 63 and not any(_has_big5_leakage(s) for s in snsel_strs),
        "[EN] EN[32] snsel_e.mes 63 entries, 0 Big5",
    )

    # 4. EN scenarios (69 in full mode, 58 in base mode)
    expected_vids = list(range(2260, 2273)) + list(range(3600, 3645))
    pure_pc_vids = sorted(v for v in scen_entries if 201 <= v <= 245)
    exp_pure_pc = 11 if is_full else 0
    cr.check(
        all(v in scen_entries for v in expected_vids) and len(pure_pc_vids) == exp_pure_pc,
        f"[EN] All 58 SP/hybrid VIDs + {exp_pure_pc} pure-PC patches present (got {len(pure_pc_vids)})",
    )
    tot_voi_checked = tot_voi_oob = tot_big5 = tot_bad_ut = 0
    forbid_ut = 41 if is_full else 331
    for vid in expected_vids + pure_pc_vids:
        segs = _parse_koei_container(scen_entries[vid])
        if len(segs) != 11:
            cr.check(False, f"[EN] VID {vid} has {len(segs)} segs != 11")
            continue
        cnt, oob = _check_seg8_voice_tags(segs[8], B1_VOICE_COUNT)
        tot_voi_checked += cnt
        tot_voi_oob += len(oob)
        for si in (8, 10):
            if len(segs[si]) >= 4:
                for s in parse_str_table(segs[si]):
                    if _has_big5_leakage(s):
                        tot_big5 += 1
        if len(segs[1]) == 36 * 128:
            for r in range(36):
                for col in SEG1_UNITTYPE_COLS:
                    if struct.unpack_from("<i", segs[1], r * 128 + col * 4)[0] == forbid_ut:
                        tot_bad_ut += 1
        if len(segs[2]) == 100:
            for col in SEG2_UNITTYPE_COLS:
                if struct.unpack_from("<i", segs[2], col * 4)[0] == forbid_ut:
                    tot_bad_ut += 1
    cr.check(tot_voi_oob == 0, f"[EN] Zero OOB voice IDs across {tot_voi_checked} @NNNNN refs")
    cr.check(
        tot_big5 == 0 and tot_bad_ut == 0,
        f"[EN] Zero Big5 leakage & zero forbidden ut=={forbid_ut} across {len(expected_vids) + len(pure_pc_vids)} scenarios",
    )

    # 5. ui_en.portpak GT1G contracts (using work/shared_art/, 0 _portmod!)
    with tempfile.TemporaryDirectory(prefix="sm5_ver_en_") as td:
        tmp = Path(td)

        # EN[5] station_e.lzp (42 tex in full, 41 tex in base)
        exp_st_cnt = 42 if is_full else 41
        st_stock, _ = extract_gt1g_textures(pc_arc.read_entry(5, True))
        st_new, _ = extract_gt1g_textures(lzp2_decompress(ui_entries[5]))
        cr.check(
            len(st_new) == exp_st_cnt and st_new[:39] == st_stock,
            f"[EN] EN[5] station_e.lzp ntex={len(st_new)} == {exp_st_cnt} & 0..38 stock verbatim",
        )
        cr.check(
            gt1g_tex_info(st_new[39])[:3] == (0x08, 1024, 512) and gt1g_tex_info(st_new[40])[:3] == (0x08, 1024, 512),
            "[EN] EN[5] tex[39] & tex[40] == 1024x512 DXT5",
        )
        _, _, st39_rgba = texconv_decode_to_rgba(texconv, tmp, "en_st39", make_dds_dxt(1024, 512, "DXT5", st_new[39][8 : 8 + 524288]))
        _, _, st40_rgba = texconv_decode_to_rgba(texconv, tmp, "en_st40", make_dds_dxt(1024, 512, "DXT5", st_new[40][8 : 8 + 524288]))
        empty_st39 = [r for r in range(5) if tight_alpha_bbox(crop_rgba(st39_rgba, 1024, 0, r * 96, 656, 96), 656, 96, thresh=16) is None]
        empty_st40 = [i for i in range(6) if tight_alpha_bbox(crop_rgba(st40_rgba, 1024, (i & 1) * 320, (i >> 1) * 120, 320, 120), 320, 120, thresh=16) is None]
        cr.check(len(empty_st39) == 0 and len(empty_st40) == 0, f"[EN] EN[5] tex[39] 5 titles & tex[40] 6 SP plates non-empty")

        # EN[8] name_e.lzp (base mode: tex[0] 100% stock verbatim zero re-encode!)
        nm_stock, _ = extract_gt1g_textures(pc_arc.read_entry(8, True))
        nm_new, _ = extract_gt1g_textures(lzp2_decompress(ui_entries[8]))
        if is_full:
            cr.check(len(nm_new) == 6 and all(nm_new[i] == nm_stock[i] for i in (1, 2, 3, 5)), "[EN] EN[8] name_e.lzp 6 tex (tex[1,2,3,5] stock verbatim)")
            _, _, nm0_rgba = texconv_decode_to_rgba(texconv, tmp, "en_nm0", make_dds_dxt(1024, 512, "DXT5", nm_new[0][8 : 8 + 524288]))
            _, _, nm4_rgba = texconv_decode_to_rgba(texconv, tmp, "en_nm4", make_dds_dxt(1024, 512, "DXT5", nm_new[4][8 : 8 + 524288]))
            name_cells = (
                (41, 0, 200, 256, "Meng Huo"), (326, 4, 200, 32, "Hou Xuan"),
                (327, 4, 400, 32, "Cheng Yi"), (328, 4, 600, 32, "Cheng Yin"),
                (329, 4, 800, 32, "Yang Qiu"), (330, 4, 0, 64, "Liang Xing"),
                (331, 4, 200, 64, "Yi Ji"),
            )
        else:
            cr.check(
                len(nm_new) == 6 and all(nm_new[i] == nm_stock[i] for i in (0, 1, 2, 3, 5)),
                "[EN] EN[8] base mode: name_e.lzp tex[0,1,2,3,5] 100% stock verbatim (tex[0] zero re-encode)",
            )
            nm0_rgba = bytearray()
            _, _, nm4_rgba = texconv_decode_to_rgba(texconv, tmp, "en_nm4", make_dds_dxt(1024, 512, "DXT5", nm_new[4][8 : 8 + 524288]))
            name_cells = (
                (326, 4, 200, 32, "Hou Xuan"), (327, 4, 400, 32, "Cheng Yi"),
                (328, 4, 600, 32, "Cheng Yin"), (329, 4, 800, 32, "Yang Qiu"),
                (330, 4, 0, 64, "Liang Xing"),
            )
        empty_cells = []
        for oid, pg, cx, cy, lbl in name_cells:
            buf = nm0_rgba if pg == 0 else nm4_rgba
            if tight_alpha_bbox(crop_rgba(buf, 1024, cx, cy, 200, 32), 200, 32, thresh=16) is None:
                empty_cells.append(f"{oid}:{lbl}")
        cr.check(len(empty_cells) == 0, f"[EN] EN[8] all {len(name_cells)} officer nameplate cells non-empty (empty={empty_cells})")

        # EN[31] snsel_e.lzp
        sn_stock, _ = extract_gt1g_textures(pc_arc.read_entry(31, True))
        sn_new, _ = extract_gt1g_textures(lzp2_decompress(ui_entries[31]))
        cr.check(
            len(sn_new) == 30 and sn_new[:24] == sn_stock
            and all(gt1g_tex_info(sn_new[i])[:3] == (0x06, 1024, 512) for i in range(24, 29))
            and gt1g_tex_info(sn_new[29])[:3] == (0x01, 512, 512),
            "[EN] EN[31] snsel_e.lzp 30 tex (0..23 stock, 24..28 DXT1, 29 BGRA8)",
        )
        t29_bgra = np.frombuffer(sn_new[29][8 : 8 + 512 * 512 * 4], dtype=np.uint8).reshape(512, 512, 4)
        empty_t29 = [r for r in range(5) if not (t29_bgra[r * 80 : (r + 1) * 80, :, 3] > 16).any()]
        cr.check(len(empty_t29) == 0, f"[EN] EN[31] tex[29] all 5 stage title rows non-empty (empty={empty_t29})")

        # EN[40] camp_e.lzp (53 tex in full, 52 tex in base)
        exp_camp_cnt = 53 if is_full else 52
        cp_stock, _ = extract_gt1g_textures(pc_arc.read_entry(40, True))
        cp_new, _ = extract_gt1g_textures(lzp2_decompress(ui_entries[40]))
        cr.check(
            len(cp_new) == exp_camp_cnt and cp_new[:45] == cp_stock,
            f"[EN] EN[40] camp_e.lzp {exp_camp_cnt} tex (0..44 stock verbatim; got {len(cp_new)})",
        )
        sp6_p = shared_art_dir / SHARED_ART_SP_WPNCARDS
        mh_c_p = shared_art_dir / SHARED_ART_MH_WPNCARD
        if is_full:
            if cr.check(sp6_p.exists() and mh_c_p.exists(), "[EN] work/shared_art/ weapon card references exist"):
                sp6_blobs, _ = extract_gt1g_textures(sp6_p.read_bytes(), big_endian=False)
                mh_card_blob = mh_c_p.read_bytes()
                cr.check(
                    cp_new[46:52] == sp6_blobs and cp_new[52] == mh_card_blob,
                    "[EN] EN[40] tex[46..52] bit-for-bit lossless match to work/shared_art/",
                )
        else:
            if cr.check(sp6_p.exists(), "[EN] work/shared_art/ SP weapon card reference exists"):
                sp6_blobs, _ = extract_gt1g_textures(sp6_p.read_bytes(), big_endian=False)
                cr.check(
                    cp_new[46:52] == sp6_blobs,
                    "[EN] EN[40] tex[46..51] bit-for-bit lossless match to work/shared_art/",
                )

        # VID 2240..2244 (5 new 3-tex EN btl packs with stock-calibrated banner metrics)
        new_btl_ok = True
        new_btl_edge_bad: List[str] = []
        new_btl_empty: List[str] = []
        new_btl_metrics_bad: List[str] = []
        for vid in range(2240, 2245):
            blobs, _ = extract_gt1g_textures(lzp2_decompress(ui_entries[vid]))
            if (
                len(blobs) != 3
                or gt1g_tex_info(blobs[0])[:3] != (0x06, 2048, 1024)
                or gt1g_tex_info(blobs[1])[:3] != (0x08, 1024, 64)
                or gt1g_tex_info(blobs[2])[:3] != (0x08, 512, 512)
            ):
                new_btl_ok = False
                continue
            _, _, t1_rgba = texconv_decode_to_rgba(texconv, tmp, f"en_v{vid}_t1", make_dds_dxt(1024, 64, "DXT5", blobs[1][8 : 8 + 65536]))
            if tight_alpha_bbox(t1_rgba, 1024, 64, thresh=16) is None:
                new_btl_empty.append(f"{vid}.tex[1]")
            top_a = max(t1_rgba[x * 4 + 3] for x in range(1024))
            bot_a = max(t1_rgba[(63 * 1024 + x) * 4 + 3] for x in range(1024))
            if top_a > 24 or bot_a > 24:
                new_btl_edge_bad.append(f"{vid}(topA={top_a},botA={bot_a})")
            t1_arr = np.frombuffer(t1_rgba, dtype=np.uint8).reshape(64, 1024, 4)
            t1_lum = t1_arr[:, :, :3].mean(axis=2)
            ink = (t1_arr[:, :, 3] >= 180) & (t1_lum < 95)
            ys_i, xs_i = np.where(ink)
            if len(ys_i) == 0:
                new_btl_metrics_bad.append(f"{vid}:no_dark_ink")
            else:
                x0, x1 = int(xs_i.min()), int(xs_i.max())
                w_ink = x1 - x0 + 1
                y0, y1 = int(ys_i.min()), int(ys_i.max())
                h_ink = y1 - y0 + 1
                rc = ink.sum(axis=1)
                body = np.where(rc >= 0.35 * rc.max())[0]
                b_top, b_bot = int(body[0]), int(body[-1])
                b_h = b_bot - b_top + 1
                yy_grid = np.arange(64)[:, None]
                solid = (t1_arr[:, :, 3] >= 220) & (t1_lum < 100)
                top_b = float(np.median(t1_arr[solid & (yy_grid <= b_top + 4), 2])) if (solid & (yy_grid <= b_top + 4)).any() else 0.0
                bot_b = float(np.median(t1_arr[solid & (yy_grid >= b_bot - 4), 2])) if (solid & (yy_grid >= b_bot - 4)).any() else 0.0
                glow_m = (t1_arr[:, :, 3] >= 20) & (t1_arr[:, :, 3] <= 200) & (t1_lum >= 180)
                glow_rgb = np.median(t1_arr[glow_m, :3], axis=0) if glow_m.any() else np.array([0.0, 0.0, 0.0])
                glow_err = float(np.max(np.abs(glow_rgb - np.array([222.0, 221.0, 222.0]))))
                if not (6 <= x0 <= 12 and 540 <= w_ink <= 668 and 29 <= b_h <= 35 and 41 <= b_bot <= 44 and 39 <= h_ink <= 51 and (bot_b - top_b) >= 20.0 and glow_err <= 12.0):
                    new_btl_metrics_bad.append(f"{vid}(x0={x0},w={w_ink},h={h_ink},body={b_top}..{b_bot}[{b_h}],dB={bot_b-top_b:.1f},gErr={glow_err:.1f})")
            _, _, t2_rgba = texconv_decode_to_rgba(texconv, tmp, f"en_v{vid}_t2", make_dds_dxt(512, 512, "DXT5", blobs[2][8 : 8 + 262144]))
            for row_i in range(4):
                if tight_alpha_bbox(crop_rgba(t2_rgba, 512, 0, row_i * 112, 512, 112), 512, 112, thresh=16) is None:
                    new_btl_empty.append(f"{vid}.tex[2].row{row_i}")
        cr.check(new_btl_ok and len(new_btl_empty) == 0 and len(new_btl_edge_bad) == 0 and len(new_btl_metrics_bad) == 0,
                 f"[EN] VID 2240..2244 3-tex EN btl & stock-calibrated banners (empty={new_btl_empty}, edge={new_btl_edge_bad}, metrics={new_btl_metrics_bad})")

        # VID 2245..2251 (7 reused-map 3-tex EN btl overlays)
        reused_ok = True
        reused_empty: List[str] = []
        for vid, (stock_bg, rank_row) in REUSED_BTL_MAP.items():
            stock_b, _ = extract_gt1g_textures(pc_arc.read_entry(90 + stock_bg, True))
            blobs, _ = extract_gt1g_textures(lzp2_decompress(ui_entries[vid]))
            if len(blobs) != 3 or blobs[0] != stock_b[0] or blobs[1] != stock_b[1] or gt1g_tex_info(blobs[2])[:3] != (0x08, 512, 512):
                reused_ok = False
                continue
            _, _, t2_rgba = texconv_decode_to_rgba(texconv, tmp, f"en_r{vid}_t2", make_dds_dxt(512, 512, "DXT5", blobs[2][8 : 8 + 262144]))
            if tight_alpha_bbox(crop_rgba(t2_rgba, 512, 0, rank_row * 112, 512, 112), 512, 112, thresh=16) is None:
                reused_empty.append(f"{vid}.row{rank_row}")
        cr.check(reused_ok and len(reused_empty) == 0, f"[EN] VID 2245..2251 7 reused-map 3-tex EN btl verbatim & non-empty (empty={reused_empty})")

        # VID 2100..2105 (6 SP EN charaXX_e.lzp: EN card order + stock-matched EN KILLED + lossless shared_art tex[1])
        sp_ch_bad: List[str] = []
        for idx, (vid, stock_eid) in enumerate(SP_CHARA_UI_EN_MAP.items()):
            blobs, _ = extract_gt1g_textures(lzp2_decompress(ui_entries[vid]))
            exp_t1_p = shared_art_dir / SHARED_ART_SP_CHARA_T1_FMT.format(idx=idx)
            if len(blobs) != 2 or gt1g_tex_info(blobs[0])[:3] != (0x08, 2048, 2048) or gt1g_tex_info(blobs[1])[:3] != (0x01, 512, 512):
                sp_ch_bad.append(f"VID {vid} bad GT1G dims")
                continue
            if not exp_t1_p.exists():
                sp_ch_bad.append(f"VID {vid} missing shared_art {exp_t1_p.name}")
                continue
            if blobs[1] != exp_t1_p.read_bytes():
                sp_ch_bad.append(f"VID {vid} tex[1] != shared_art")
                continue
            _, _, t0_rgba = texconv_decode_to_rgba(texconv, tmp, f"en_ch_{vid}", make_dds_dxt(2048, 2048, "DXT5", blobs[0][8 : 8 + 2048 * 2048]))
            ok_ch, msg_ch = _verify_chara_card_order_and_killed(t0_rgba, f"EN VID {vid}", lang="en")
            if not ok_ch:
                sp_ch_bad.append(msg_ch)
                continue
            st_b, _ = extract_gt1g_textures(pc_arc.read_entry(stock_eid, True))
            _, _, st_t0 = texconv_decode_to_rgba(texconv, tmp, f"en_st_{vid}", make_dds_dxt(1024, 1024, "DXT5", st_b[0][8 : 8 + 1024 * 1024]))
            st_a = np.frombuffer(st_t0, dtype=np.uint8).reshape(1024, 1024, 4)[720:832, 0:392, 3].astype(np.float32)
            nw_a = (
                np.frombuffer(t0_rgba, dtype=np.uint8)
                .reshape(2048, 2048, 4)[1440 : 1440 + 224, 0:784, 3]
                .astype(np.float32)
                .reshape(112, 2, 392, 2)
                .mean(axis=(1, 3))
            )
            corr = float(np.corrcoef(st_a.ravel(), nw_a.ravel())[0, 1])
            if not (corr >= 0.90):
                sp_ch_bad.append(f"VID {vid} corr={corr:.4f}<0.90")
        cr.check(len(sp_ch_bad) == 0, f"[EN] VID 2100..2105 6 SP charaXX_e.lzp EN card order + stock-matched KILLED + lossless shared_art tex[1] (bad={sp_ch_bad})")

        ui_mf = _check_manifest_pak_parity(cr, packs_en_dir / "ui_en_manifest.json", ui_pak, expected_entries=22, required=require_batch2)

        # 6-8. Batch 2: musou_en, movie_en, EN[40] tex[45], movies_en
        musou_pak = packs_en_dir / "musou_en.portpak"
        movie_pak = packs_en_dir / "movie_en.portpak"
        musou_entries: Dict[int, bytes] = {}
        movie_entries: Dict[int, bytes] = {}
        check_b2 = require_batch2 or musou_pak.exists() or movie_pak.exists()
        if check_b2:
            probe_mp4_profile, _parse_super_bin, _serialize_super_bin = _import_movie_helpers()

            if cr.check(musou_pak.exists(), f"[EN] Exists: {musou_pak.name}") and cr.check(movie_pak.exists(), f"[EN] Exists: {movie_pak.name}"):
                musou_entries = read_all_portpak_entries(musou_pak, stock_count=PC_EN_ENTRY_COUNT)
                movie_entries = read_all_portpak_entries(movie_pak, stock_count=PC_EN_ENTRY_COUNT)
                cr.check(set(musou_entries.keys()) == {29, 30, 45, 47, 48}, f"[EN] musou_en exact IDs {{29,30,45,47,48}}")
                cr.check(set(movie_entries.keys()) == {16}, f"[EN] movie_en exact ID {{16}}")
                cr.check(7 not in musou_entries and 7 not in movie_entries, "[EN] FORBIDDEN EN[7] absent from musou_en & movie_en")

                # EN[29] stsel_e.lzp (49 tex)
                stsel_stock, _ = extract_gt1g_textures(pc_arc.read_entry(29, True))
                stsel_new, _ = extract_gt1g_textures(lzp2_decompress(musou_entries[29]))
                sp_fmt_ok = (
                    len(stsel_new) == 49
                    and stsel_new[:37] == stsel_stock
                    and all(
                        gt1g_tex_info(stsel_new[37 + k * 2])[:3] == (0x06, 1024, 1024)
                        and gt1g_tex_info(stsel_new[38 + k * 2])[:3] == (0x08, 512, 512)
                        for k in range(6)
                    )
                )
                cr.check(sp_fmt_ok, "[EN] EN[29] stsel_e.lzp 49 tex (0..36 stock + 6x portrait/mask)")
                if sp_fmt_ok:
                    bad_pm = []
                    for k in range(6):
                        _, _, p_rgba = texconv_decode_to_rgba(texconv, tmp, f"en_sp_p{k}", make_dds_dxt(1024, 1024, "DXT1", stsel_new[37 + k * 2][8 : 8 + 524288]))
                        p_arr = np.frombuffer(p_rgba, dtype=np.uint8).reshape(1024, 1024, 4)
                        if float((p_arr[:, :, :3].max(axis=2) > 8).mean()) < 0.02:
                            bad_pm.append(f"p{k}")
                        _, _, m_rgba = texconv_decode_to_rgba(texconv, tmp, f"en_sp_m{k}", make_dds_dxt(512, 512, "DXT5", stsel_new[38 + k * 2][8 : 8 + 262144]))
                        m_arr = np.frombuffer(m_rgba, dtype=np.uint8).reshape(512, 512, 4)
                        if int(m_arr[:, :, :3].max()) != 0 or float((m_arr[:, :, 3] > 16).mean()) < 0.02:
                            bad_pm.append(f"m{k}")
                    cr.check(len(bad_pm) == 0, f"[EN] EN[29] all 6 SP portraits non-empty & masks pure black (bad={bad_pm})")

                # EN[30] & EN[48]
                stsel_mes_s = parse_str_table(pc_arc.read_entry(30, False))
                stsel_mes_n = parse_str_table(musou_entries[30])
                narr_mes_s = parse_str_table(pc_arc.read_entry(48, False))
                narr_mes_n = parse_str_table(musou_entries[48])
                cr.check(
                    len(stsel_mes_n) == 23 and stsel_mes_n[:17] == stsel_mes_s and all(all(b < 0x80 for b in s) for s in stsel_mes_n)
                    and len(narr_mes_n) == 276 and narr_mes_n[:204] == narr_mes_s and all(all(b < 0x80 for b in s) for s in narr_mes_n),
                    "[EN] EN[30] (23) & EN[48] (276) stock prefixes intact & pure ASCII",
                )

                # EN[45] stend_e.lzp & EN[47] narration_e.lzp
                stend_stock, _ = extract_gt1g_textures(pc_arc.read_entry(45, True))
                stend_new, _ = extract_gt1g_textures(lzp2_decompress(musou_entries[45]))
                stend_ok = len(stend_new) == 4 and stend_new[:3] == stend_stock and gt1g_tex_info(stend_new[3])[:3] == (0x06, 1024, 128)
                cr.check(stend_ok, "[EN] EN[45] stend_e.lzp 4 tex (0..2 stock + tex[3] 1024x128 DXT1)")
                if stend_ok:
                    _, _, stend_rgba = texconv_decode_to_rgba(
                        texconv, tmp, "en_stend3", make_dds_dxt(1024, 128, "DXT1", stend_new[3][8 : 8 + 65536])
                    )
                    stend_arr = np.frombuffer(stend_rgba, dtype=np.uint8).reshape(128, 1024, 4)
                    dark_cards = [i for i in range(5) if float(stend_arr[:112, i * 192 : (i + 1) * 192, :3].mean()) < 15.0]
                    cr.check(len(dark_cards) == 0, f"[EN] EN[45] tex[3] all 5 SP result cards non-dark (dark={dark_cards})")

                narr_stock, _ = extract_gt1g_textures(pc_arc.read_entry(47, True))
                narr_new, _ = extract_gt1g_textures(lzp2_decompress(musou_entries[47]))
                cr.check(len(narr_new) == 5 and narr_new[:4] == narr_stock and gt1g_tex_info(narr_new[4])[:3] == (0x01, 512, 512), "[EN] EN[47] narration_e.lzp 5 tex (0..3 stock + tex[4] BGRA8)")
                t4_bgra = np.frombuffer(narr_new[4][8 : 8 + 512 * 512 * 4], dtype=np.uint8).reshape(512, 512, 4)
                bad_tags = []
                for r in range(5):
                    row = t4_bgra[r * 80 : (r + 1) * 80, :480]
                    _ys, xs_r = np.where(row[:, :, 3] > 16)
                    if len(xs_r) == 0:
                        bad_tags.append(f"row{r}:empty")
                    else:
                        cx = 0.5 * (int(xs_r.min()) + int(xs_r.max()))
                        if not (220.0 <= cx <= 260.0):
                            bad_tags.append(f"row{r}:cx={cx:.1f}")
                        ink = (row[:, :, 3] >= 230) & (row[:, :, 2] > 180)
                        if not ink.any():
                            bad_tags.append(f"row{r}:no_orange_ink")
                        else:
                            med_b, med_g, med_r = [float(np.median(row[ink, c])) for c in (0, 1, 2)]
                            if not (med_b < med_g < med_r):
                                bad_tags.append(f"row{r}:bgra_order({med_b:.0f},{med_g:.0f},{med_r:.0f})")
                pad_oob = int(t4_bgra[:, 480:, 3].max()) + int(t4_bgra[400:, :, 3].max())
                cr.check(len(bad_tags) == 0 and pad_oob == 0, f"[EN] EN[47] tex[4] 5 centered 480x80 BGRA orange-peach map tags & 0 alpha bleed (bad={bad_tags})")

                # EN[16] super_e.bin (full 7-section stock parity + 253-slot OOB + 60fps even ts + ASCII)
                _verify_super_bin(cr, "EN", pc_arc.read_entry(16, False), movie_entries[16], check_ascii=True)

                # EN[40] tex[45] (60 gallery movie thumbnails)
                camp_has_t45 = bool(ui_mf and any(e.get("vid") == 40 and e.get("has_camp_tex45") for e in ui_mf.get("entries", [])))
                if require_batch2 or camp_has_t45:
                    t45_info = gt1g_tex_info(cp_new[45])[:3]
                    if cr.check(t45_info == (0x06, 4096, 2048) and len(cp_new[45]) == 8 + 4194304, f"[EN] EN[40] tex[45] == 4096x2048 DXT1"):
                        _, _, t45_rgba = texconv_decode_to_rgba(texconv, tmp, "en_camp45", make_dds_dxt(4096, 2048, "DXT1", cp_new[45][8 : 8 + 4194304]))
                        t45_arr = np.frombuffer(t45_rgba, dtype=np.uint8).reshape(2048, 4096, 4)
                        dark_thumbs = [(r, c) for r in range(6) for c in range(10) if float(t45_arr[r * 240 : (r + 1) * 240, c * 368 : (c + 1) * 368, :3].mean()) < 10.0]
                        cr.check(len(dark_thumbs) == 0, f"[EN] EN[40] tex[45] all 60 gallery thumbnails non-dark (dark={dark_thumbs})")

                _check_manifest_pak_parity(cr, packs_en_dir / "musou_en_manifest.json", musou_pak, expected_entries=5, required=require_batch2)
                _check_manifest_pak_parity(cr, packs_en_dir / "movie_en_manifest.json", movie_pak, expected_entries=1, required=require_batch2)

            if (not skip_movies) and (require_batch2 or (movies_en_dir.exists() and any(movies_en_dir.glob("movie*.mp4")))):
                missing_mp4s: List[int] = []
                bad_mp4s: List[int] = []
                total_mp4_bytes = 0
                for mid in range(193, 256):
                    mp4 = movies_en_dir / f"movie{mid:03d}.mp4"
                    if not mp4.exists():
                        missing_mp4s.append(mid)
                        continue
                    total_mp4_bytes += mp4.stat().st_size
                    if probe_mp4_profile(mp4, ffprobe_bin=ffprobe_bin) is None:
                        bad_mp4s.append(mid)
                cr.check(len(missing_mp4s) == 0 and len(bad_mp4s) == 0, f"[EN] All 63 movies_en/*.mp4 present & valid HEVC+5.1 AAC (missing={missing_mp4s[:5]}, bad={bad_mp4s[:5]})")
                polluted = [mid for mid in range(193, 256) if (pc_en_dir / "movie" / f"movie{mid:03d}.mp4").exists()]
                cr.check(len(polluted) == 0, f"[EN] Stock EN PC movie/ directory zero MP4 pollution (polluted={polluted})")
                mov_mf_p = movies_en_dir / "movies_en_manifest.json"
                if cr.check(mov_mf_p.exists() or not require_batch2, f"[EN] Exists: {mov_mf_p.name}") and mov_mf_p.exists():
                    mvf = json.loads(mov_mf_p.read_text(encoding="utf-8"))
                    by_mid = {int(m["movie_id"]): m for m in mvf.get("movies", []) if "movie_id" in m}
                    bad_sha = [
                        mid for mid in range(193, 256)
                        if (mid not in by_mid)
                        or not (movies_en_dir / f"movie{mid:03d}.mp4").exists()
                        or by_mid[mid].get("mp4_bytes") != (movies_en_dir / f"movie{mid:03d}.mp4").stat().st_size
                        or by_mid[mid].get("sha256") != hashlib.sha256((movies_en_dir / f"movie{mid:03d}.mp4").read_bytes()).hexdigest()
                    ]
                    cr.check(
                        mvf.get("total_movies") == 63 and mvf.get("total_bytes") == total_mp4_bytes and len(bad_sha) == 0,
                        f"[EN] movies_en_manifest.json parity (count={mvf.get('total_movies')}, bytes={total_mp4_bytes:,}, bad_sha={bad_sha[:5]})",
                    )

        # 9-10. Batch 3: menghuo_en.portpak (8 entries, NO EN[18]) & EN[5] tex[41]
        mh_entries: Dict[int, bytes] = {}
        if check_b3:
            if cr.check(mh_pak.exists(), f"[EN] Exists: {mh_pak.name}"):
                mh_entries = read_all_portpak_entries(mh_pak, stock_count=PC_EN_ENTRY_COUNT)
                cr.check(
                    set(mh_entries.keys()) == {15, 33, 38, 39, 42, 2121, 2122, 2125},
                    f"[EN] menghuo_en.portpak exact 8 EN IDs {{15,33,38,39,42,2121,2122,2125}} (got {sorted(mh_entries.keys())})",
                )
                cr.check(18 not in mh_entries, "[EN] menghuo_en.portpak strictly excludes neutral EN[18] ui/skill_tree.bin (owned by Layer 1)")
                cr.check(7 not in mh_entries, "[EN] FORBIDDEN EN[7] (ui/ascii.lzp) absent from menghuo_en.portpak")

                pack_sets = [
                    ("scenarios_en", set(scen_entries.keys())),
                    ("ui_en", set(ui_entries.keys())),
                    ("menghuo_en", set(mh_entries.keys())),
                ]
                if musou_entries:
                    pack_sets.append(("musou_en", set(musou_entries.keys())))
                if movie_entries:
                    pack_sets.append(("movie_en", set(movie_entries.keys())))
                en_overlaps = []
                all_en_ids: Set[int] = set()
                for i in range(len(pack_sets)):
                    all_en_ids.update(pack_sets[i][1])
                    for j in range(i + 1, len(pack_sets)):
                        ov = pack_sets[i][1] & pack_sets[j][1]
                        if ov:
                            en_overlaps.append(f"{pack_sets[i][0]}&{pack_sets[j][0]}={sorted(ov)}")
                cr.check(len(en_overlaps) == 0, f"[EN] Zero cross-pack overlap across all {len(pack_sets)} EN packs ({en_overlaps})")
                if len(pack_sets) == 5:
                    cr.check(
                        len(all_en_ids) == 109
                        and len({i for i in all_en_ids if i < PC_EN_ENTRY_COUNT}) == 30
                        and len({i for i in all_en_ids if i >= 2000}) == 79,
                        f"[EN] Exact 109 entries (30 stock + 79 virtual; got {len(all_en_ids)})",
                    )
                    if l1_ids is not None:
                        remapped_l1 = {
                            (eid + 1 if eid >= 8 else eid) if eid < PC_TW_ENTRY_COUNT else eid
                            for eid in l1_ids
                        }
                        l1_l2_ov = sorted(remapped_l1 & all_en_ids)
                        cr.check(
                            len(l1_l2_ov) == 0 and len(remapped_l1 | all_en_ids) == 556 and 18 in remapped_l1,
                            f"[EN] Remapped L1(447, incl. #17->#18) + L2-EN(109) == 556 exact conservation, 0 overlap (ov={l1_l2_ov})",
                        )

                # EN[15] message_e.bin
                msg_stock = _parse_koei_container(pc_arc.read_entry(15, False))
                msg_new = _parse_koei_container(mh_entries[15])
                mh_msg_vids: List[int] = []
                mh_msg_ok = len(msg_new) == 6 and msg_new[:3] == msg_stock[:3]
                mh_ascii_ok = True
                for si, stride, exp_ne in ((3, 30, 30), (4, 42, 14), (5, 42, 7)):
                    ss_old = parse_str_table(msg_stock[si])
                    ss_new = parse_str_table(msg_new[si])
                    if len(ss_new) != 48 * stride or ss_new[: 47 * stride] != ss_old:
                        mh_msg_ok = False
                    ne = 0
                    for s in ss_new[47 * stride : 48 * stride]:
                        if s:
                            ne += 1
                            if any(b >= 0x80 for b in s):
                                mh_ascii_ok = False
                            for m in re.finditer(rb"@(\d{5})", s):
                                mh_msg_vids.append(int(m.group(1)))
                    if ne != exp_ne:
                        mh_msg_ok = False
                cr.check(
                    mh_msg_ok and mh_ascii_ok and sorted(mh_msg_vids) == list(range(4601, 4652)),
                    "[EN] EN[15] message_e.bin Group 47 30/14/7 pure ASCII lines with @04601..@04651",
                )

                # EN[38] dictionary_e.bin
                dic_new = mh_entries[38]
                d_offs = struct.unpack_from("<6I", dic_new, 0)
                d_tags = [dic_new[d_offs[i] : d_offs[i] + 4] for i in range(5)]
                d_cnts = [struct.unpack_from("<I", dic_new, d_offs[i] + 4)[0] for i in range(5)]
                d_tbl5 = d_offs[5] + struct.unpack_from("<I", dic_new, d_offs[5] + 4)[0]
                d_map_cnt = struct.unpack_from("<I", dic_new, d_tbl5)[0]
                d_so1 = d_offs[1]
                mh_v = struct.unpack_from("<5I", dic_new, d_so1 + 16 + 170 * 20)
                mh_nm = dic_new[d_so1 + mh_v[1] : dic_new.find(b"\x00", d_so1 + mh_v[1])]
                mh_meta = struct.unpack_from("<4B", dic_new, d_so1 + mh_v[0] + 84)
                bad_d_links = bad_d_meta = non_ascii_d = 0
                for sub_i, stride, max_l, sfields in (
                    (0, 16, 20, (1, 2)), (1, 20, 20, (1, 2, 3)),
                    (2, 20, 20, (1, 3)), (3, 20, 20, (1, 3)), (4, 12, 10, (1,)),
                ):
                    so = d_offs[sub_i]
                    for idx in range(d_cnts[sub_i]):
                        vals = struct.unpack_from(f"<{stride // 4}I", dic_new, so + 16 + idx * stride)
                        ho = vals[0]
                        for k in range(max_l):
                            lt, lidx = struct.unpack_from("<HH", dic_new, so + ho + k * 4)
                            if lt == 5:
                                break
                            if lt not in (1, 2, 3) or lidx >= d_cnts[lt]:
                                bad_d_links += 1
                        if sub_i == 1:
                            knd, tb, fc, pn = struct.unpack_from("<4B", dic_new, so + ho + 84)
                            if not (0 <= tb < 10 and 0 <= fc < 4 and pn < 175):
                                bad_d_meta += 1
                            nm_b = dic_new[so + vals[1] : dic_new.find(b"\x00", so + vals[1])]
                            if nm_b in (b"Liang Xing", b"Yang Qiu") and knd != 255:
                                bad_d_meta += 1
                        for sf in sfields:
                            p = so + vals[sf]
                            if any(b >= 0x80 for b in dic_new[p : dic_new.find(b"\x00", p)]):
                                non_ascii_d += 1
                for k in range(d_map_cnt):
                    rel = struct.unpack_from("<I", dic_new, d_tbl5 + 4 + k * 4)[0]
                    if any(b >= 0x80 for b in dic_new[d_tbl5 + rel : dic_new.find(b"\x00", d_tbl5 + rel)]):
                        non_ascii_d += 1
                d_so2 = d_offs[2]
                sp_dicb_ok = all(
                    dic_new[d_so2 + struct.unpack_from("<I", dic_new, d_so2 + 16 + dicb_i * 20)[0] + 80] == exp_b80
                    and dic_new[d_so2 + struct.unpack_from("<I", dic_new, d_so2 + 16 + dicb_i * 20)[0] + 81] == exp_b81
                    for dicb_i, exp_b80, exp_b81 in ((5, 24, 170), (7, 25, 171), (11, 26, 172), (15, 27, 173), (21, 28, 174))
                )
                cr.check(
                    d_tags == [b"DICH", b"DICC", b"DICB", b"DICW", b"DICT"]
                    and d_cnts == [145, 331, 24, 55, 155]
                    and d_map_cnt == 175
                    and mh_nm == b"Meng Huo" and mh_meta == (41, 4, 3, 152)
                    and bad_d_links == 0 and bad_d_meta == 0 and sp_dicb_ok and non_ascii_d == 0,
                    f"[EN] EN[38] dictionary_e.bin 145/331/24/55/155 + 175 pins, MengHuo@170, 0 bad links/meta/non-ASCII",
                )

                # VID 2121/2122 EN Bank 67 (+ OPTIONAL cross-language check ONLY if packs_tw/menghuo_tw.portpak exists!)
                _verify_se_bank67(cr, "EN", mh_entries[2121], mh_entries[2122])
                if packs_tw_dir is not None and (packs_tw_dir / "menghuo_tw.portpak").exists():
                    tw_dbw = read_portpak_entry(packs_tw_dir / "menghuo_tw.portpak", 2122)
                    cr.check(mh_entries[2122] != tw_dbw, "[EN] VID 2122 EN Bank 67 PCM distinct from packs_tw/menghuo_tw.portpak (optional cross-lang check)")

                # EN[33], EN[39], EN[42] standalone GT1G+pixel checks + byte-exact against work/shared_art/
                cs_stock, _ = extract_gt1g_textures(pc_arc.read_entry(33, True))
                cs_new, _ = extract_gt1g_textures(lzp2_decompress(mh_entries[33]))
                sa_cs9 = _read_shared_art_bytes(cr, shared_art_dir, SHARED_ART_MH_CHARASEL_T9, "[EN]")
                cs_ok = (
                    len(cs_new) == 10 and cs_new[:9] == cs_stock
                    and gt1g_tex_info(cs_new[9])[:3] == (0x08, 2048, 1024) and len(cs_new[9]) == 8 + 2048 * 1024
                    and sa_cs9 is not None and cs_new[9] == sa_cs9
                )
                if cs_ok:
                    _, _, cs9_rgba = texconv_decode_to_rgba(texconv, tmp, "en_cs9", make_dds_dxt(2048, 1024, "DXT5", cs_new[9][8:]))
                    cs_ok = tight_alpha_bbox(crop_rgba(cs9_rgba, 2048, 0, 0, 1360, 1024), 1360, 1024, thresh=16) is not None
                cr.check(cs_ok, "[EN] EN[33] charasel_e.lzp 10 tex (0..8 stock + tex[9] decoded non-empty & byte-exact to shared_art)")

                dc_stock, _ = extract_gt1g_textures(pc_arc.read_entry(39, True))
                dc_new, _ = extract_gt1g_textures(lzp2_decompress(mh_entries[39]))
                sa_d30 = _read_shared_art_bytes(cr, shared_art_dir, SHARED_ART_MH_DICT_T30, "[EN]")
                sa_d31 = _read_shared_art_bytes(cr, shared_art_dir, SHARED_ART_MH_DICT_T31, "[EN]")
                dc_ok = (
                    len(dc_new) == 32 and dc_new[:30] == dc_stock
                    and gt1g_tex_info(dc_new[30])[:3] == (0x01, 1024, 512) and len(dc_new[30]) == 8 + 1024 * 512 * 4
                    and gt1g_tex_info(dc_new[31])[:3] == (0x01, 2048, 256) and len(dc_new[31]) == 8 + 2048 * 256 * 4
                    and sa_d30 is not None and dc_new[30] == sa_d30
                    and sa_d31 is not None and dc_new[31] == sa_d31
                )
                if dc_ok:
                    d30_a = np.frombuffer(dc_new[30][8:], dtype=np.uint8).reshape(512, 1024, 4)
                    d31_a = np.frombuffer(dc_new[31][8:], dtype=np.uint8).reshape(256, 2048, 4)
                    dc_ok = bool((d30_a[:448, :528, 3] > 16).any()) and all(
                        float(d31_a[:224, si * 384 : (si + 1) * 384, :3].mean()) >= 15.0 for si in range(5)
                    )
                cr.check(dc_ok, "[EN] EN[39] dictionary_e.lzp 32 tex (0..29 stock + tex[30..31] non-empty/non-dark & byte-exact to shared_art)")

                rk_stock, _ = extract_gt1g_textures(pc_arc.read_entry(42, True))
                rk_new, _ = extract_gt1g_textures(lzp2_decompress(mh_entries[42]))
                sa_rk2 = _read_shared_art_bytes(cr, shared_art_dir, SHARED_ART_MH_RANK_T2, "[EN]")
                rk_ok = (
                    len(rk_new) == 3 and rk_new[:2] == rk_stock
                    and gt1g_tex_info(rk_new[2])[:3] == (0x06, 512, 128) and len(rk_new[2]) == 8 + 32768
                    and sa_rk2 is not None and rk_new[2] == sa_rk2
                )
                if rk_ok:
                    _, _, rk2_rgba = texconv_decode_to_rgba(texconv, tmp, "en_rk2", make_dds_dxt(512, 128, "DXT1", rk_new[2][8:]))
                    rk_ok = float(np.frombuffer(rk2_rgba, dtype=np.uint8).reshape(128, 512, 4)[:80, :400, :3].mean()) >= 15.0
                cr.check(rk_ok, "[EN] EN[42] ranking_e.lzp 3 tex (0..1 stock + tex[2] decoded non-dark & byte-exact to shared_art)")

                # VID 2125 chara41_e.lzp
                ch41_b, _ = extract_gt1g_textures(lzp2_decompress(mh_entries[2125]))
                sa_mh_t1 = _read_shared_art_bytes(cr, shared_art_dir, SHARED_ART_MH_CHARA41_T1, "[EN]")
                ch41_ok = len(ch41_b) == 2 and gt1g_tex_info(ch41_b[0])[:3] == (0x08, 2048, 2048) and (sa_mh_t1 is not None and ch41_b[1] == sa_mh_t1)
                ch41_msg = "bad GT1G or tex[1] != shared_art"
                if ch41_ok:
                    _, _, ch41_t0 = texconv_decode_to_rgba(texconv, tmp, "en_ch41", make_dds_dxt(2048, 2048, "DXT5", ch41_b[0][8 : 8 + 2048 * 2048]))
                    ch41_ok, ch41_msg = _verify_chara_card_order_and_killed(ch41_t0, "EN VID 2125", lang="en")
                cr.check(ch41_ok, f"[EN] VID 2125 chara41_e.lzp EN cards + 'Meng Huo' KILLED + lossless shared_art tex[1] ({ch41_msg})")

                # EN[5] station_e.lzp tex[41]
                cr.check(len(st_new) == 42, f"[EN] EN[5] station_e.lzp ntex == 42 (got {len(st_new)})")
                if len(st_new) >= 42:
                    cr.check(gt1g_tex_info(st_new[41])[:3] == (0x08, 1024, 512), "[EN] EN[5] tex[41] == 1024x512 DXT5")
                    _, _, st41_rgba = texconv_decode_to_rgba(texconv, tmp, "en_st41", make_dds_dxt(1024, 512, "DXT5", st_new[41][8 : 8 + 524288]))
                    empty_mh_reg = [
                        nm for nm, rx, ry, rw, rh in (
                            ("diamond", 0, 0, 256, 256), ("dialog_face", 256, 0, 512, 256),
                            ("en_nameplate", 0, 256, 512, 176), ("charasel_strip", 768, 0, 128, 368),
                        )
                        if tight_alpha_bbox(crop_rgba(st41_rgba, 1024, rx, ry, rw, rh), rw, rh, thresh=16) is None
                    ]
                    cr.check(len(empty_mh_reg) == 0, f"[EN] EN[5] tex[41] all 4 Meng Huo regions non-empty (empty={empty_mh_reg})")

                # Manifest parity for menghuo_en (8 entries, no 18) & ui_en has_tex41
                mh_mf = _check_manifest_pak_parity(cr, packs_en_dir / "menghuo_en_manifest.json", mh_pak, expected_entries=8)
                if mh_mf is not None:
                    cr.check(
                        18 not in mh_mf.get("entry_ids", []) and 2125 in mh_mf.get("entry_ids", []),
                        "[EN] menghuo_en_manifest.json confirms 8 entries (18 absent, 2125 present)",
                    )
                if ui_mf is not None:
                    cr.check(
                        any(e.get("vid") == 5 and e.get("has_tex41") is True for e in ui_mf.get("entries", [])),
                        "[EN] ui_en_manifest.json confirms EN[5] has_tex41 == True",
                    )

        # Base mode cross-pack overlap & L1+L2 conservation (4 packs = 90 entries, L1 433 + L2 90 = 523)
        if not is_full:
            pack_sets = [
                ("scenarios_en", set(scen_entries.keys())),
                ("ui_en", set(ui_entries.keys())),
            ]
            if musou_entries:
                pack_sets.append(("musou_en", set(musou_entries.keys())))
            if movie_entries:
                pack_sets.append(("movie_en", set(movie_entries.keys())))
            en_overlaps = []
            all_en_ids_base: Set[int] = set()
            for i in range(len(pack_sets)):
                all_en_ids_base.update(pack_sets[i][1])
                for j in range(i + 1, len(pack_sets)):
                    ov = pack_sets[i][1] & pack_sets[j][1]
                    if ov:
                        en_overlaps.append(f"{pack_sets[i][0]}&{pack_sets[j][0]}={sorted(ov)}")
            cr.check(len(en_overlaps) == 0, f"[EN] Zero cross-pack overlap across all {len(pack_sets)} EN packs ({en_overlaps})")
            if len(pack_sets) == 4:
                cr.check(
                    len(all_en_ids_base) == exp_en_total
                    and len({i for i in all_en_ids_base if i < PC_EN_ENTRY_COUNT}) == exp_en_stock
                    and len({i for i in all_en_ids_base if i >= 2000}) == exp_en_virt,
                    f"[EN] Exact {exp_en_total} entries ({exp_en_stock} stock + {exp_en_virt} virtual; got {len(all_en_ids_base)})",
                )
                if l1_ids is not None:
                    remapped_l1 = {
                        (eid + 1 if eid >= 8 else eid) if eid < PC_TW_ENTRY_COUNT else eid
                        for eid in l1_ids
                    }
                    l1_l2_ov = sorted(remapped_l1 & all_en_ids_base)
                    cr.check(
                        len(l1_l2_ov) == 0 and len(remapped_l1 | all_en_ids_base) == exp_merged_total,
                        f"[EN] Remapped L1({exp_l1_total}) + L2-EN({exp_en_total}) == {exp_merged_total} exact conservation, 0 overlap (ov={l1_l2_ov})",
                    )

        # Manifest parity for scenarios_en (both full=73/638 and base=62/585)
        sc_mf = _check_manifest_pak_parity(
            cr, packs_en_dir / "scenarios_en_manifest.json", scen_pak, expected_entries=exp_scen_cnt, required=require_batch2
        )
        if sc_mf is not None:
            v_mf = sc_mf.get("voice", {})
            v_sha = hashlib.sha256(ext_bytes).hexdigest()
            cr.check(
                v_mf.get("voice_ext_bytes") == len(ext_bytes)
                and v_mf.get("voice_ext_sha256") == v_sha
                and v_mf.get("voiceidx_total_entries") == exp_voice_total
                and v_mf.get("stock_voice_size") == EN_STOCK_VOICE_BIN_SIZE,
                f"[EN] scenarios_en_manifest.json voice_ext parity (vext={len(ext_bytes):,}, vidx={exp_voice_total}, sha={v_sha[:12]}...)",
            )


def main(argv: Optional[List[str]] = None) -> int:
    ap = argparse.ArgumentParser(description="Verify _sm5mod PortPak packs (Layer 1 + Layer 2 TW/EN; 0 _portmod dependency)")
    ap.add_argument("--target", choices=("common", "tw", "en", "all"), default="all")
    ap.add_argument(
        "--mode",
        choices=("auto", "base", "full"),
        default="auto",
        help="Verification mode: 'base' (2-ISO, 41 officers, 523 entries), 'full' (3-ISO, 42 officers incl. Meng Huo, 556 entries), or 'auto' (detect from packs)",
    )
    ap.add_argument(
        "--with-common",
        action="store_true",
        help="When --target is 'tw' or 'en', also run Gate L1 (common) checks in the same invocation",
    )
    ap.add_argument("--packs-dir", type=Path, default=DEFAULT_PACKS_DIR)
    ap.add_argument("--packs-tw-dir", type=Path, default=None)
    ap.add_argument("--packs-en-dir", type=Path, default=None)
    ap.add_argument("--shared-art-dir", type=Path, default=DEFAULT_SHARED_ART_DIR)
    ap.add_argument("--pc-tw-dir", type=Path, default=None)
    ap.add_argument("--pc-en-dir", type=Path, default=None)
    ap.add_argument("--texconv", type=Path, default=DEFAULT_TEXCONV)
    ap.add_argument("--ffprobe", type=Path, default=DEFAULT_FFPROBE)
    ap.add_argument("--movies-tw-dir", type=Path, default=DEFAULT_MOVIES_TW_DIR)
    ap.add_argument("--movies-en-dir", type=Path, default=DEFAULT_MOVIES_EN_DIR)
    ap.add_argument("--en-batch", type=int, choices=(1, 2, 3), default=3, help="EN required batch level (default: 3)")
    ap.add_argument("--skip-movies", action="store_true", help="Skip 63-MP4 ffprobe/SHA-256 check")
    args = ap.parse_args(argv)

    # Resolve language-specific defaults strictly within the requested target scope
    # so single-language runs (--target en / --target tw) never touch opposite-language paths.
    packs_tw_dir: Optional[Path] = (
        args.packs_tw_dir if args.packs_tw_dir is not None else (DEFAULT_PACKS_TW_DIR if args.target in ("tw", "all") else None)
    )
    packs_en_dir: Optional[Path] = (
        args.packs_en_dir if args.packs_en_dir is not None else (DEFAULT_PACKS_EN_DIR if args.target in ("en", "all") else None)
    )
    pc_tw_dir: Optional[Path] = (
        args.pc_tw_dir if args.pc_tw_dir is not None else (DEFAULT_PC_TW_DIR if args.target in ("tw", "common", "all") else None)
    )
    pc_en_dir: Optional[Path] = (
        args.pc_en_dir if args.pc_en_dir is not None else (DEFAULT_PC_EN_DIR if args.target in ("en", "common", "all") else None)
    )

    mode = _resolve_verify_mode(args.mode, args.target, args.packs_dir, packs_tw_dir, packs_en_dir)
    if args.mode == "auto":
        print(f"[verify_packs] auto-detected mode='{mode}' (target='{args.target}')")

    t0 = time.perf_counter()
    cr = CheckRunner()

    run_common = args.target in ("common", "all") or args.with_common
    l1_pack_names = L1_NEUTRAL_PACK_NAMES if mode == "full" else L1_BASE_PACK_NAMES
    l1_ids: Optional[Set[int]] = None
    if run_common:
        l1_ids = verify_common(cr, args.packs_dir, args.shared_art_dir, pc_tw_dir, pc_en_dir, mode=mode)
    elif all((args.packs_dir / p).exists() for p in l1_pack_names):
        # Load L1 ID set read-only for conservation check when verifying tw or en individually
        l1_ids = set()
        for p in l1_pack_names:
            l1_ids.update(read_all_portpak_entries(args.packs_dir / p, stock_count=PC_TW_ENTRY_COUNT).keys())

    if args.target in ("tw", "all"):
        assert packs_tw_dir is not None and pc_tw_dir is not None
        verify_tw(
            cr,
            packs_tw_dir,
            args.shared_art_dir,
            pc_tw_dir,
            args.texconv,
            movies_tw_dir=args.movies_tw_dir,
            ffprobe_bin=args.ffprobe,
            l1_ids=l1_ids,
            skip_movies=args.skip_movies,
            mode=mode,
        )

    if args.target in ("en", "all"):
        assert packs_en_dir is not None and pc_en_dir is not None
        verify_en(
            cr,
            packs_en_dir,
            args.shared_art_dir,
            pc_en_dir,
            args.texconv,
            args.movies_en_dir,
            packs_tw_dir=packs_tw_dir if (packs_tw_dir is not None and packs_tw_dir.exists()) else None,
            ffprobe_bin=args.ffprobe,
            l1_ids=l1_ids,
            require_batch2=(args.en_batch >= 2),
            require_batch3=(args.en_batch >= 3 and mode == "full"),
            skip_movies=args.skip_movies,
            mode=mode,
        )

    elapsed = round(time.perf_counter() - t0, 2)
    print("\n" + "=" * 72)
    if cr.failures:
        print(f"FAILED: {len(cr.failures)} check(s) failed ({cr.passed} passed) [target='{args.target}', mode='{mode}'] in {elapsed}s:")
        for f in cr.failures:
            print(f"  - {f}")
        return 1
    print(f"ALL {cr.passed} CHECKS PASSED (100%) for target='{args.target}' mode='{mode}' in {elapsed}s!")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
