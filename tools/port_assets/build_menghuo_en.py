#!/usr/bin/env python3
"""
build_menghuo_en.py - Layer 2 EN Meng Huo (cid=41) Offline Asset Builder (DW6_WIN.exe)

Self-contained (0 _portmod dependency; consumes lossless work/shared_art/):
Read-only sources:
  - EN PC Dynasty Warriors 6 directory (LINKDATA_UK.IDX/BIN)
  - PS2 Dynasty Warriors 6 (USA) directory or .iso (LINKDATA.IDX/BIN, #1450 dictionary_e.bin)
  - PS3 Dynasty Warriors 6 - Empires (Europe) directory or decrypted .iso (LINKDATA.IDX/BIN:
      #12 EN battle messages, #36 EN dictionary_e.bin, #673/#674 SE Bank 88 EN shouts,
      #675/#5519 EN ATRAC3+ voice archive)
  - _sm5mod/work/shared_art/ (produced by Layer 1 build_common_menghuo.py:
      mh_chara41_t0.png, mh_chara41_t1.bin, mh_charasel_t9.bin, mh_dict_t30.bin,
      mh_dict_t31.bin, mh_rank_t2.bin, mh_station_art.rgba, mh_dict_map_coords_175.bin)

Outputs (strictly under _sm5mod/packs_en & _sm5mod/work):
  1. packs_en/menghuo_en.portpak (8 exact EN PC LINKDATA_UK / Virtual IDs; 100% symmetric with TW;
     neutral ui/skill_tree.bin lives in Layer 1 packs/menghuo_hd.portpak #17 -> remapped to EN[18]):
       - EN[15]   : common/message_e.bin (stock sub[0..2] & groups 0..46 verbatim +
                    Group 47 Meng Huo 51 official EN lines -> @04601..@04651)
       - EN[33]   : ui/charasel_e.lzp (10 tex: stock 0..8 verbatim + tex[9] lossless shared_art)
       - EN[38]   : ui/dictionary_e.bin (DICH=145, DICC=331 [+Meng Huo @170, kind=41, tab=4,
                    fac=3, pin=152], DICB=24 [5 SP battles b80=24..28, b81=170..174],
                    DICW=55, DICT=155, MAP=175 [EN 0..169 + 5 SP EN pins 170..174])
       - EN[39]   : ui/dictionary_e.lzp (32 tex: stock 0..29 verbatim + tex[30..31] lossless shared_art)
       - EN[42]   : ui/ranking_e.lzp (3 tex: stock 0..1 verbatim + tex[2] lossless shared_art)
       - VID 2121 : MH_VoiceSE_Bank67_EN.hbw (680 B _HBW0000, 15 EN battle shouts @ 48 kHz)
       - VID 2122 : MH_VoiceSE_Bank67_EN.dbw (_DBW0000 16-bit mono 48 kHz PCM from PS3 EU Bank 88)
       - VID 2125 : chara41_e.lzp (2048x2048 DXT5 SINGLE-ENCODE from lossless mh_chara41_t0.png
                    + 512x512 BGRA8: EN Orange/Blue/Green weapon card order + 2x HD native KOEI
                    stitched 'Meng Huo' StageEnd killed calligraphy)
  2. work/en_station_tex41.bin (SINGLE-ENCODE DXT5 from lossless mh_station_art.rgba) ->
     single-owner update of packs_en/ui_en.portpak (EN[5] tex[41], 42 tex total):
       - (  0,   0, 256, 256): 2x HD Diamond Icon
       - (256,   0, 512, 256): 2x HD Battle Dialog Face
       - (  0, 256, 512, 176): 2x HD KOEI-style EN 'Meng Huo' Nameplate (Other olive-gold gradient)
       - (768,   0, 128, 368): 2x HD CharaSel Vertical Eye-Strip
  3. work/en_mh_voices_53.bin -> single-owner update of packs_en/scenarios_en.portpak
     (EN[3] voiceidx.bin 4,654 entries) & packs_en/voice_ext.bin (638 clips: 4016..4653).
  4. packs_en/menghuo_en_manifest.json
"""

from __future__ import annotations

import argparse
import concurrent.futures
import hashlib
import json
import math
import os
import re
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from typing import Dict, List, Optional, Tuple

import numpy as np
from PIL import Image

SCRIPT_DIR = Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

try:
    from .common_constants import (
        DEFAULT_AI_PYTHON,
        DEFAULT_AI_UI_MODEL as DEFAULT_AI_MODEL,
        DEFAULT_FFMPEG,
        DEFAULT_PACKS_EN_DIR,
        DEFAULT_PACKS_TW_DIR,
        DEFAULT_PC_EN_DIR as DEFAULT_PC_DIR,
        DEFAULT_PS2_EN_DIR as DEFAULT_PS2_DIR,
        DEFAULT_PS3_EU_DIR as DEFAULT_PS3_DIR,
        DEFAULT_PSP_TW_DIR,
        DEFAULT_SHARED_ART_DIR,
        DEFAULT_TEXCONV,
        DEFAULT_WORK_DIR,
        PC_EN_ENTRY_COUNT,
        PS2_EN_ENTRY_COUNT,
        PS3_EU_ENTRY_COUNT,
        SHARED_ART_MH_CHARA41_T0,
        SHARED_ART_MH_CHARA41_T1,
        SHARED_ART_MH_CHARASEL_T9,
        SHARED_ART_MH_DICT_COORDS,
        SHARED_ART_MH_DICT_T30,
        SHARED_ART_MH_DICT_T31,
        SHARED_ART_MH_RANK_T2,
        SHARED_ART_MH_STATION_ART,
        STATION_MH_H,
        STATION_MH_W,
        VID_MH_CHARA_UI,
        VID_MH_SE_DBW,
        VID_MH_SE_HBW,
    )
    from .common_readers import (
        PcLinkArchive,
        Ps2LinkArchive,
        Ps3LinkArchive,
        blit_rgba,
        build_gt1g_pc,
        extract_gt1g_textures,
        gt1g_tex_info,
        lzp2_compress,
        make_dds_dxt,
        make_pc_tex_hdr,
        open_ps3_linkdata_canonical,
        parse_str_table,
        read_portpak_entry,
        reassemble_koei_container,
        rebuild_str_table,
        rotate_chara_weapon_cards_tw_to_en_2x,
        texconv_decode_to_rgba,
        texconv_encode_dxt,
        upscale_rgba_batch_ai_or_lanczos,
        verify_portpak,
        wrap_kovs,
        write_portpak,
    )
    from .iso_source import VirtualSource
except ImportError:
    from common_constants import (  # noqa: E402
        DEFAULT_AI_PYTHON,
        DEFAULT_AI_UI_MODEL as DEFAULT_AI_MODEL,
        DEFAULT_FFMPEG,
        DEFAULT_PACKS_EN_DIR,
        DEFAULT_PACKS_TW_DIR,
        DEFAULT_PC_EN_DIR as DEFAULT_PC_DIR,
        DEFAULT_PS2_EN_DIR as DEFAULT_PS2_DIR,
        DEFAULT_PS3_EU_DIR as DEFAULT_PS3_DIR,
        DEFAULT_PSP_TW_DIR,
        DEFAULT_SHARED_ART_DIR,
        DEFAULT_TEXCONV,
        DEFAULT_WORK_DIR,
        PC_EN_ENTRY_COUNT,
        PS2_EN_ENTRY_COUNT,
        PS3_EU_ENTRY_COUNT,
        SHARED_ART_MH_CHARA41_T0,
        SHARED_ART_MH_CHARA41_T1,
        SHARED_ART_MH_CHARASEL_T9,
        SHARED_ART_MH_DICT_COORDS,
        SHARED_ART_MH_DICT_T30,
        SHARED_ART_MH_DICT_T31,
        SHARED_ART_MH_RANK_T2,
        SHARED_ART_MH_STATION_ART,
        STATION_MH_H,
        STATION_MH_W,
        VID_MH_CHARA_UI,
        VID_MH_SE_DBW,
        VID_MH_SE_HBW,
    )
    from common_readers import (  # noqa: E402
        PcLinkArchive,
        Ps2LinkArchive,
        Ps3LinkArchive,
        blit_rgba,
        build_gt1g_pc,
        extract_gt1g_textures,
        gt1g_tex_info,
        lzp2_compress,
        make_dds_dxt,
        make_pc_tex_hdr,
        open_ps3_linkdata_canonical,
        parse_str_table,
        read_portpak_entry,
        reassemble_koei_container,
        rebuild_str_table,
        rotate_chara_weapon_cards_tw_to_en_2x,
        texconv_decode_to_rgba,
        texconv_encode_dxt,
        upscale_rgba_batch_ai_or_lanczos,
        verify_portpak,
        wrap_kovs,
        write_portpak,
    )
    from iso_source import VirtualSource  # noqa: E402

# Default paths (read-only sources; outputs strictly under _sm5mod/packs_en & _sm5mod/work)
DEFAULT_AI_CACHE = DEFAULT_WORK_DIR / "cache" / "en_mh_sr"
DEFAULT_OUT_PAK = DEFAULT_PACKS_EN_DIR / "menghuo_en.portpak"
DEFAULT_MANIFEST = DEFAULT_PACKS_EN_DIR / "menghuo_en_manifest.json"
DEFAULT_OUT_TEX41 = DEFAULT_WORK_DIR / "en_station_tex41.bin"
DEFAULT_OUT_VOICES = DEFAULT_WORK_DIR / "en_mh_voices_53.bin"

# Exact EN PC LINKDATA_UK IDs
EN_VID_SEIDX = 1
EN_VID_SEBIN = 2
EN_VID_STATION_LZP = 5
EN_VID_FORBIDDEN_ASCII = 7
EN_VID_MESSAGE_BIN = 15
EN_VID_NEUTRAL_SKILL_TREE = 18  # Owned by Layer 1 packs/menghuo_hd.portpak (#17 -> EN[18]); MUST NOT be duplicated here
EN_VID_CHARASEL_LZP = 33
EN_VID_DICT_BIN = 38
EN_VID_DICT_LZP = 39
EN_VID_RANKING_LZP = 42

# Stock EN LINKDATA_UK charaXX_e.lzp sources for native KOEI distressed-brush 'Meng Huo' killed banner
EN_VID_CHARA_LUMENG = 138    # cid=24 Lu Meng   -> 'Meng'
EN_VID_CHARA_HUANGGAI = 139  # cid=25 Huang Gai -> 'Hu'
EN_VID_CHARA_DONGZHUO = 149  # cid=35 Dong Zhuo -> 'o'

# PS3 Empires EU LINKDATA indices
PS3_EU_MESSAGE_E = 12
PS3_EU_DICT_E = 36
PS3_EU_SEIDX = 673
PS3_EU_SEBIN = 674
PS3_EU_VOICEIDX_EN = 675
PS3_EU_VOICEBIN_EN = 5519
PS3_EU_MH_SE_BANK = 88  # 47 + 41 (verified: 47=ZhaoYun, 48=GuanYu, 63=LuBu < 0.002s err vs EN PC)
PS3_EU_MH_MSG_BASE = 41 * 48  # 1968..2015 (48 official EN Meng Huo battle dialogue lines)
PS3_EU_MH_VICTORY_VOICE = 3193 + 41 * 2      # 3275 (verified 0.000s formula on ZhaoYun/GuanYu/LuBu)
PS3_EU_MH_DEFEAT_VOICE = 3193 + 41 * 2 + 1   # 3276

# PC voice_ext.bin IDs for Meng Huo (matches content_menghuo.c 4601..4653)
MENGHUO_PC_VOICE_BASE = 4601  # 4601..4630 sub[3], 4631..4644 sub[4], 4645..4651 sub[5], 4652..4653 vic/def

# Semantic mapping of the 51 EN[15] message_e.bin Group 47 slots -> PS3_EU[12] Meng Huo offset [0..47].
# Each entry's official English text & ATRAC3+ English voice clip are paired 1:1 from PS3_EU[12] & [5519].
MH_SUB3_EU_OFFSETS: List[int] = [
    20,  # [ 0] Kill enemy officer           : "Haha! Another one bites the dust."
     6,  # [ 1] Capture base                 : "Haha! This base belongs to me!"
    19,  # [ 2] Tide turns / counterattack   : "Now's the time to push back! Show them their worst nightmare!"
    13,  # [ 3] Outnumbered / play rough     : "We'll have to play rough with these guys. Let's show 'em how it's done!"
    27,  # [ 4] Losing / impossible          : "Me? Losing? Haha! That's impossible!"
    22,  # [ 5] Low HP / comeback            : "I'm back and this time I'm gonna pound you and your pathetic troops!"
    33,  # [ 6] 1000 KOs True Warrior        : "I am a True Warrior of the Three Kingdoms!"
    14,  # [ 7] Retreat                      : "They're not as weak as they look. Everyone retreat!"
    24,  # [ 8] Defeated / dying             : "Arrrgh, what'll my tribe think of me now!?"
    25,  # [ 9] Charge / all-out attack      : "Smash! Crush! Destroy!"
    46,  # [10] Hold defense                 : "Leave the defense to me!"
     0,  # [11] Deal with enemy myself       : "So the enemy's finally here!? Lemme at 'im!"
    16,  # [12] Defend bases                 : "Defend the bases!"
    15,  # [13] Charge enemy main camp       : "All right, everyone attack!"
    17,  # [14] Regroup / rally              : "Everyone get over here!"
     5,  # [15] Enemy trap / ambush          : "A-an enemy!? Why didn't you fools warn me?"
     4,  # [16] Counter-ambush               : "Hah, they're sitting ducks! Crush them!"
     2,  # [17] Enemy underhanded tactics    : "Traitor! You'll pay for this!"
    45,  # [18] Enemy reinforcements         : "What are you doing here!? Stand back or I'll smash you!"
    40,  # [19] Overextended / backup        : "Gimme some backup here!"
    23,  # [20] Enemy fell for trap          : "Ha! That's what you get for taking on Meng Huo!"
     9,  # [21] Supply / hungry              : "A supply base? Great! I was just getting hungry!"
    44,  # [22] Target enemy base            : "All right, let's bash some skulls in!"
    12,  # [23] Advance to victory           : "These guys are pathetic! Let's show 'em how real men fight!"
    34,  # [24] Help front lines             : "Leave it to me!"
    18,  # [25] Strategic defense            : "Fight like you mean it!"
    21,  # [26] Fall back                    : "What just happened!? I'm outta here!"
    32,  # [27] Chasing fleeing enemy        : "Get back here! I'm not finished with you yet!"
    10,  # [28] Charge / Meng Huo arrives    : "You better join our side before you get flattened!"
    41,  # [29] Ally rushing ahead / help    : "Gimme a hand here!"
]
MH_SUB4_EU_OFFSETS: List[int] = [
     8,  # [ 0] Ally skill praise            : "Mwahaha! You got 'em good!"
    29,  # [ 1] Ally rescued me              : "Wahaha! Thanks for getting my back!"
     7,  # [ 2] Ally pushed front lines      : "Nice work on that base!"
    35,  # [ 3] Rescuing ally                : "No problem!"
    31,  # [ 4] Keeping up with me           : "Keep it up! The enemy doesn't stand a chance!"
    42,  # [ 5] No ordinary fighter          : "Take this. I'm feeling generous."
     1,  # [ 6] Fighting alongside ally      : "I'm Meng Huo! I ally with whoever I want!"
    43,  # [ 7] Ally impressed me            : "Here, take this."
    28,  # [ 8] Thanks for assistance        : "Wahaha! Thanks!"
    47,  # [ 9] Ally rushing off             : "Hey you!"
    39,  # [10] Calling out to ally          : "Hey, you there!"
    36,  # [11] Surprised reaction           : "What!?"
     8,  # [12] Enjoyed watching you fight   : "Mwahaha! You got 'em good!"
    18,  # [13] Fight together               : "Fight like you mean it!"
]
MH_SUB5_EU_OFFSETS: List[int] = [
    30,  # [ 0] Face me                      : "You think you can take me on!? Come get some!"
    11,  # [ 1] Arrogant enemy               : "I came all this way and you're too scared to fight? Pathetic!"
     3,  # [ 2] Gone far enough              : "You're no friend of mine anymore! Now move it or lose it!"
    26,  # [ 3] Halt rampage                 : "You want a fight? I'll show you how a real warrior fights!"
    23,  # [ 4] Protect my tribe / Meng Huo  : "Ha! That's what you get for taking on Meng Huo!"
    38,  # [ 5] Beaten in battle 1           : "Rrrgh..."
    37,  # [ 6] Beaten in battle 2           : "Graaa!"
]
assert len(MH_SUB3_EU_OFFSETS) == 30
assert len(MH_SUB4_EU_OFFSETS) == 14
assert len(MH_SUB5_EU_OFFSETS) == 7

# Dictionary constants (PS2_EN[1450] + PS3_EU[36] Meng Huo + 5 SP EN battles/pins)
DICT_MENGHUO_INSERT_IDX = 170  # Alphabetically between Meng Da [169] and Mi Fang [170->171]
DICT_SP_BATTLES_EN: List[Tuple[int, int, int, str]] = [
    # (dicb_idx, b80_thumb_slot, b81_map_pin, expected_battle_name)
    ( 5, 24, 170, "Battle of Jiang Dong"),
    ( 7, 25, 171, "Struggle at He Bei"),
    (11, 26, 172, "Battle of Tong Gate"),
    (15, 27, 173, "Battle of Ru Xu Kou"),
    (21, 28, 174, "Battle of Jie Ting"),
]
DICT_PS3_EU_SP_PIN_INDICES = (102, 103, 104, 105, 106)

# Sony SPU2/PS3 hardware integer 4-bit VAG ADPCM predictor table (fixed-point / 64)
_VAG_F0 = (0, 60, 115, 98, 122)
_VAG_F1 = (0, 0, -52, -55, -60)


# ============================================================================
# Self-Contained PS3 SE Bank (WBH_/WBD_) + VAG ADPCM -> PC _HBW/_DBW Converter
# ============================================================================

def _decode_vag_to_s16(data: bytes) -> List[int]:
    """Decode Sony 4-bit VAG ADPCM blocks using hardware-accurate integer clamping."""
    out: List[int] = []
    s1 = 0
    s2 = 0
    for off in range(0, len(data) - 15, 16):
        hdr = data[off]
        flags = data[off + 1]
        if flags == 7:
            break
        shift = hdr & 0x0F
        pred = (hdr >> 4) & 0x0F
        if pred > 4:
            pred = 0
        if shift > 12:
            shift = 9
        f0, f1 = _VAG_F0[pred], _VAG_F1[pred]
        for i in range(2, 16):
            b = data[off + i]
            for nib in (b & 0x0F, (b >> 4) & 0x0F):
                if nib >= 8:
                    nib -= 16
                d = (nib << 12) >> shift
                s = d + ((s1 * f0 + s2 * f1 + 32) >> 6)
                if s > 32767:
                    s = 32767
                elif s < -32768:
                    s = -32768
                s2, s1 = s1, s
                out.append(s)
        if flags & 1:
            break
    return out


def _extract_pc_se_bank_raw(seidx: bytes, sebin: bytes, bank_idx: int) -> Tuple[bytes, bytes]:
    ho, hs, do, ds = struct.unpack_from("<4I", seidx, 8 + bank_idx * 16)
    hb = sebin[ho : ho + hs]
    db = sebin[do : do + ds]
    if hb[:8] != b"_HBW0000" or db[:8] != b"_DBW0000":
        raise ValueError(f"PC Bank {bank_idx}: unexpected magic {hb[:8]!r} / {db[:8]!r}")
    return hb, db


def _parse_ps3_se_bank(seidx: bytes, sebin: bytes, bank_idx: int) -> dict:
    ho, hs, do, ds = struct.unpack_from(">4I", seidx, 8 + bank_idx * 16)
    hb = sebin[ho : ho + hs]
    db = sebin[do : do + ds]
    if hb[:8] != b"WBH_0000" or db[:8] != b"WBD_0000":
        raise ValueError(f"PS3 Bank {bank_idx}: unexpected magic {hb[:8]!r} / {db[:8]!r}")
    pg_rel, tn_rel, va_rel = struct.unpack_from(">3I", hb, 0x0C + 0x10)
    pg_off = 0x0C + pg_rel
    tn_off = 0x0C + tn_rel
    va_off = 0x0C + va_rel
    tn_stride, _, tn_min, tn_max = struct.unpack_from(">4I", hb, tn_off + 8)
    va_stride, _, va_min, va_max = struct.unpack_from(">4I", hb, va_off + 8)
    return {
        "hb": hb, "db": db, "pg_off": pg_off, "tn_off": tn_off, "va_off": va_off,
        "tn_stride": tn_stride, "tn_min": tn_min, "tn_max": tn_max,
        "va_stride": va_stride, "va_min": va_min, "va_max": va_max,
    }


def _get_ps3_se_prog_wave(ps3_bank: dict, prog_idx: int) -> Tuple[int, int, List[int]]:
    hb = ps3_bank["hb"]
    db = ps3_bank["db"]
    rel = struct.unpack_from(">I", hb, ps3_bank["pg_off"] + 32 + 4 * prog_idx)[0]
    if rel == 0xFFFFFFFF:
        return 0, -10000, []
    p_rec = 0x0C + rel
    ti = struct.unpack_from(">I", hb, p_rec + 16)[0]
    if ti < ps3_bank["tn_min"] or ti > ps3_bank["tn_max"]:
        return 0, -10000, []
    t_off = ps3_bank["tn_off"] + 0x20 + (ti - ps3_bank["tn_min"]) * ps3_bank["tn_stride"]
    tone = struct.unpack_from(">24I", hb, t_off)
    vi, tvol = tone[0], tone[8]
    ps3_mb = int(round(2000.0 * math.log10(tvol / 4096.0))) if tvol > 0 else -10000
    if vi < ps3_bank["va_min"] or vi > ps3_bank["va_max"]:
        return 0, ps3_mb, []
    v_off = ps3_bank["va_off"] + 0x20 + (vi - ps3_bank["va_min"]) * ps3_bank["va_stride"]
    voff, vsr, vsz, _ = struct.unpack_from(">4I", hb, v_off)
    pcm = _decode_vag_to_s16(db[12 + voff : 12 + voff + vsz])
    return vsr, ps3_mb, pcm


def _resample_pcm_s16_mono(pcm_s16: List[int], src_sr: int, dst_sr: int, ffmpeg_bin: Path) -> bytes:
    raw_in = struct.pack(f"<{len(pcm_s16)}h", *pcm_s16)
    if src_sr == dst_sr:
        return raw_in
    cmd = [
        str(ffmpeg_bin), "-hide_banner", "-loglevel", "error",
        "-f", "s16le", "-ar", str(src_sr), "-ac", "1", "-i", "pipe:0",
        "-af", f"aresample={dst_sr}:resampler=soxr:precision=28",
        "-f", "s16le", "-ac", "1", "pipe:1",
    ]
    proc = subprocess.run(cmd, input=raw_in, capture_output=True)
    if proc.returncode != 0 or len(proc.stdout) < 2:
        cmd_fb = [
            str(ffmpeg_bin), "-hide_banner", "-loglevel", "error",
            "-f", "s16le", "-ar", str(src_sr), "-ac", "1", "-i", "pipe:0",
            "-ar", str(dst_sr), "-ac", "1", "-f", "s16le", "pipe:1",
        ]
        proc = subprocess.run(cmd_fb, input=raw_in, capture_output=True)
        if proc.returncode != 0 or len(proc.stdout) < 2:
            raise RuntimeError(f"ffmpeg PCM resample failed: {proc.stderr.decode('utf-8', 'replace')}")
    return proc.stdout


def build_menghuo_se_bank_en(
    pc_arc: PcLinkArchive,
    ps3_arc: Ps3LinkArchive,
    ffmpeg_bin: Path,
) -> Tuple[bytes, bytes, dict]:
    """Convert PS3 Empires EU SE Bank 88 (official English Meng Huo, 15 shouts) -> PC _HBW/_DBW."""
    pc_seidx, pc_sebin = pc_arc.read_entry(EN_VID_SEIDX, False), pc_arc.read_entry(EN_VID_SEBIN, False)
    eu_seidx, eu_sebin = ps3_arc.read_entry(PS3_EU_SEIDX, False), ps3_arc.read_entry(PS3_EU_SEBIN, False)

    tmpl_hb, _ = _extract_pc_se_bank_raw(pc_seidx, pc_sebin, 13)
    cnt = struct.unpack_from("<H", tmpl_hb, 14)[0]
    if cnt != 15 or len(tmpl_hb) != 680:
        raise ValueError(f"Unexpected EN PC Bank 13 template: cnt={cnt}, len={len(tmpl_hb)}")

    # Golden cross-check on 4 stock heroes (ZhaoYun=0, GuanYu=1, LuBu=16, XiaoQiao=39 -> PS3 EU 47/48/63/86 == EN PC 13/14/29/52)
    golden_errs: Dict[str, float] = {}
    for cid, label in ((0, "ZhaoYun"), (1, "GuanYu"), (16, "LuBu"), (39, "XiaoQiao")):
        eu_b = _parse_ps3_se_bank(eu_seidx, eu_sebin, 47 + cid)
        pc_hb, _ = _extract_pc_se_bank_raw(pc_seidx, pc_sebin, 13 + cid)
        pc_offs = struct.unpack_from("<15I", pc_hb, 20)
        tot_err = 0.0
        for i in range(15):
            sr_f, _, _, _, nsam = struct.unpack_from("<IHHII", pc_hb, 12 + pc_offs[i] + 4)
            pc_dur = nsam / (sr_f & 0x07FFFFFF)
            vsr, _, pcm = _get_ps3_se_prog_wave(eu_b, i)
            tot_err += abs(pc_dur - (len(pcm) / vsr if vsr else 0.0))
        avg_err = tot_err / 15.0
        golden_errs[label] = round(avg_err, 5)
        if avg_err >= 0.015:
            raise RuntimeError(f"PS3 EU Bank {47 + cid} != EN PC {label} (avg_err={avg_err:.4f}s)")

    eu_mh = _parse_ps3_se_bank(eu_seidx, eu_sebin, PS3_EU_MH_SE_BANK)
    out_hb = bytearray(tmpl_hb)
    offs = struct.unpack_from(f"<{cnt}I", out_hb, 20)
    pcm_chunks = bytearray()
    waves_info = []

    for i in range(cnt):
        vsr, ps3_mb, pcm_s16 = _get_ps3_se_prog_wave(eu_mh, i)
        if not pcm_s16 or vsr == 0:
            raise ValueError(f"PS3 EU Bank {PS3_EU_MH_SE_BANK} wave[{i}] is empty")
        pcm_48k = _resample_pcm_s16_mono(pcm_s16, vsr, 48000, ffmpeg_bin)
        nsam_48k = len(pcm_48k) // 2

        while len(pcm_chunks) & 0xF:
            pcm_chunks.append(0)
        doff = len(pcm_chunks)
        pcm_chunks.extend(pcm_48k)

        wb = 12 + offs[i] + 4
        sr_f = (9 << 27) | 48000
        struct.pack_into(
            "<IHHIIIII B B h H h",
            out_hb,
            wb,
            sr_f, 2, 1, 0, nsam_48k, doff, len(pcm_48k), 0, 0, 0, -214, 4096, 0,
        )
        waves_info.append({
            "idx": i, "src_sr": vsr, "ps3_mb": ps3_mb,
            "out_samples": nsam_48k, "dur_sec": round(nsam_48k / 48000.0, 3),
        })

    while len(pcm_chunks) & 0xF:
        pcm_chunks.append(0)
    db_payload_sz = len(pcm_chunks)
    out_db = struct.pack("<4s4sI", b"_DBW", b"0000", 12 + db_payload_sz) + bytes(pcm_chunks)
    struct.pack_into("<I", out_hb, 16, db_payload_sz)

    return bytes(out_hb), out_db, {
        "ps3_eu_bank": PS3_EU_MH_SE_BANK,
        "golden_avg_err_sec": golden_errs,
        "wave_count": cnt,
        "sample_rate": 48000,
        "hbw_bytes": len(out_hb),
        "dbw_bytes": len(out_db),
        "waves": waves_info,
    }


# ============================================================================
# EN[15] common/message_e.bin (Group 47 Meng Huo) + 53 EN KOVS Voice Clips
# ============================================================================

def _parse_be_str_table(seg: bytes) -> List[bytes]:
    n = struct.unpack_from(">I", seg, 0)[0]
    offs = struct.unpack_from(f">{n}I", seg, 4)
    res: List[bytes] = []
    for o in offs:
        e = seg.find(b"\x00", o)
        if e < 0:
            raise ValueError(f"Unterminated BE string at {o:#x}")
        res.append(seg[o:e])
    return res


def _transcode_atrac3p_wav_to_kovs(wav_bytes: bytes, ffmpeg_bin: Path, quality: float, tmp_dir: Path, tag: str) -> bytes:
    """Decode PS3 EU ATRAC3+ RIFF/WAV -> clean 48 kHz mono PCM -> Ogg Vorbis -> KOVS+XOR.
    Two-stage PCM pipe avoids ffmpeg ATRAC3+ non-monotonic DTS warnings."""
    src_p = tmp_dir / f"{tag}.wav"
    src_p.write_bytes(wav_bytes)
    p1 = subprocess.run(
        [
            str(ffmpeg_bin), "-hide_banner", "-loglevel", "error",
            "-i", str(src_p), "-ac", "1", "-ar", "48000", "-f", "s16le", "pipe:1",
        ],
        capture_output=True,
    )
    if p1.returncode != 0 or len(p1.stdout) < 64:
        raise RuntimeError(f"ffmpeg ATRAC3+->PCM failed for {tag}: {p1.stderr.decode('utf-8', 'replace')}")
    p2 = subprocess.run(
        [
            str(ffmpeg_bin), "-hide_banner", "-loglevel", "error",
            "-f", "s16le", "-ar", "48000", "-ac", "1", "-i", "pipe:0",
            "-c:a", "libvorbis", "-q:a", str(quality), "-f", "ogg", "pipe:1",
        ],
        input=p1.stdout,
        capture_output=True,
    )
    if p2.returncode != 0 or not p2.stdout.startswith(b"OggS"):
        raise RuntimeError(f"ffmpeg PCM->OGG failed for {tag}: {p2.stderr.decode('utf-8', 'replace')}")
    return wrap_kovs(p2.stdout, loop_sample=0)


def _parse_sequential_kovs_stream(data: bytes, expected_count: int, label: str) -> int:
    """Validate a sequential 16B-aligned KOVS+XOR->OggS stream (used by --skip-voices)."""
    pos = 0
    n = len(data)
    count = 0
    while pos < n:
        if pos + 36 > n or data[pos : pos + 4] != b"KOVS":
            raise ValueError(f"{label}: invalid KOVS header at offset {pos:#x}")
        ogg_sz = struct.unpack_from("<I", data, pos + 4)[0]
        clip_len = 32 + ogg_sz
        if ogg_sz < 4 or pos + clip_len > n:
            raise ValueError(f"{label}: KOVS clip[{count}] OOB (ogg_sz={ogg_sz})")
        ogg_magic = bytes(data[pos + 32 + i] ^ i for i in range(4))
        if ogg_magic != b"OggS":
            raise ValueError(f"{label}: KOVS clip[{count}] bad OggS magic {ogg_magic!r}")
        count += 1
        pos = (pos + clip_len + 15) & ~15
    if count != expected_count:
        raise ValueError(f"{label}: expected {expected_count} KOVS clips, got {count}")
    return count


def build_message_e_and_voices_en(
    pc_arc: PcLinkArchive,
    ps3_arc: Ps3LinkArchive,
    out_voices_path: Path,
    ffmpeg_bin: Path,
    quality: float,
    workers: int,
    skip_voices: bool = False,
) -> Tuple[bytes, dict, dict]:
    """Build EN[15] common/message_e.bin (+Group 47 Meng Huo 51 EN lines) and work/en_mh_voices_53.bin."""
    pc_msg = pc_arc.read_entry(EN_VID_MESSAGE_BIN, False)
    pc_cnt = struct.unpack_from("<I", pc_msg, 0)[0]
    if pc_cnt != 6:
        raise ValueError(f"Expected 6 sub-blocks in EN[15] message_e.bin, got {pc_cnt}")

    eu_msg = ps3_arc.read_entry(PS3_EU_MESSAGE_E, False)
    eu_o3, eu_s3 = struct.unpack_from(">2I", eu_msg, 4 + 3 * 8)
    eu_strs = _parse_be_str_table(eu_msg[eu_o3 : eu_o3 + eu_s3])
    if len(eu_strs) != 66 * 48:
        raise ValueError(f"Unexpected PS3_EU[12] sub[3] count {len(eu_strs)} (expected {66 * 48})")

    mh_eu_lines: List[Tuple[bytes, int]] = []
    for k in range(48):
        raw = eu_strs[PS3_EU_MH_MSG_BASE + k]
        m = re.search(rb"@(\d{5})$", raw)
        if not m:
            raise ValueError(f"Missing trailing @NNNNN voice tag on PS3_EU[12] MH[{k}]: {raw!r}")
        eu_vid = int(m.group(1))
        if eu_vid != PS3_EU_MH_MSG_BASE + k:
            raise ValueError(f"Unexpected PS3_EU voice tag @{eu_vid:05d} != {PS3_EU_MH_MSG_BASE + k}")
        text_only = raw[: m.start()]
        if any(b >= 0x80 for b in text_only):
            raise ValueError(f"Non-ASCII byte in PS3_EU MH[{k}]: {text_only!r}")
        mh_eu_lines.append((text_only, eu_vid))

    # Sanity-verify Meng Huo identity on canonical line [1] & [23]
    if b"Meng Huo" not in mh_eu_lines[1][0] or b"Meng Huo" not in mh_eu_lines[23][0]:
        raise RuntimeError(f"PS3_EU[12] group 41 identity check failed: {mh_eu_lines[1][0]!r}")

    new_subs: List[bytes] = []
    pc_to_eu_voice: Dict[int, int] = {}
    sub_counts: Dict[int, int] = {}
    next_pc_vid = MENGHUO_PC_VOICE_BASE

    sub_specs = {
        3: (30, MH_SUB3_EU_OFFSETS),
        4: (42, MH_SUB4_EU_OFFSETS),
        5: (42, MH_SUB5_EU_OFFSETS),
    }

    for si in range(pc_cnt):
        co, cs = struct.unpack_from("<2I", pc_msg, 4 + si * 8)
        pc_sub = pc_msg[co : co + cs]
        if si not in sub_specs:
            new_subs.append(pc_sub)
            continue

        stride, eu_offsets = sub_specs[si]
        pc_strs = parse_str_table(pc_sub)
        if len(pc_strs) != 47 * stride:
            raise ValueError(f"Unexpected EN[15] sub[{si}] count {len(pc_strs)} (expected {47 * stride})")

        mh_strs: List[bytes] = []
        for idx in range(stride):
            if idx < len(eu_offsets):
                text_only, eu_vid = mh_eu_lines[eu_offsets[idx]]
                pc_vid = next_pc_vid
                next_pc_vid += 1
                pc_to_eu_voice[pc_vid] = eu_vid
                mh_strs.append(text_only + f"@{pc_vid:05d}".encode("ascii"))
            else:
                mh_strs.append(b"")

        new_subs.append(rebuild_str_table(pc_strs + mh_strs))
        sub_counts[si] = len(eu_offsets)

    assert next_pc_vid == MENGHUO_PC_VOICE_BASE + 51  # 4652
    # Victory (4652) & Defeat (4653) col 15/16 shouts
    pc_to_eu_voice[4652] = PS3_EU_MH_VICTORY_VOICE
    pc_to_eu_voice[4653] = PS3_EU_MH_DEFEAT_VOICE

    out_msg = reassemble_koei_container(new_subs)

    # Extract & transcode unique PS3 EU ATRAC3+ English voice clips -> 53 sequential 16B-aligned KOVS
    if skip_voices and out_voices_path.exists():
        stream_bytes = out_voices_path.read_bytes()
        clip_cnt = _parse_sequential_kovs_stream(stream_bytes, 53, out_voices_path.name)
        voi_info = {
            "stream_path": str(out_voices_path),
            "stream_bytes": len(stream_bytes),
            "stream_sha256": hashlib.sha256(stream_bytes).hexdigest(),
            "clip_count": clip_cnt,
            "pc_voice_range": [4601, 4653],
            "unique_eu_clips_transcoded": 0,
            "victory_eu_vid": PS3_EU_MH_VICTORY_VOICE,
            "defeat_eu_vid": PS3_EU_MH_DEFEAT_VOICE,
            "transcode_seconds": 0.0,
            "reused": True,
        }
    else:
        eu_vidx = ps3_arc.read_entry(PS3_EU_VOICEIDX_EN, False)
        eu_vcnt = struct.unpack_from(">I", eu_vidx, 0)[0]
        if eu_vcnt != 3325:
            raise ValueError(f"Unexpected PS3 EU voiceidx count {eu_vcnt} (expected 3325)")

        unique_eu_vids = sorted(set(pc_to_eu_voice.values()))
        raw_wavs: Dict[int, bytes] = {}
        for ev in unique_eu_vids:
            eo, esz = struct.unpack_from(">2I", eu_vidx, 8 + ev * 8)
            if esz < 64:
                raise ValueError(f"PS3 EU voice clip {ev} too small ({esz} B)")
            wb = ps3_arc.read_entry_slice(PS3_EU_VOICEBIN_EN, eo, esz)
            if wb[:4] != b"RIFF" or wb[8:12] != b"WAVE":
                raise ValueError(f"PS3 EU voice clip {ev} bad RIFF/WAVE header: {wb[:12]!r}")
            raw_wavs[ev] = wb

        t0 = time.perf_counter()
        kovs_by_eu: Dict[int, bytes] = {}
        with tempfile.TemporaryDirectory(prefix="sm5_mh_voi_en_") as td:
            tmp = Path(td)

            def _job(ev: int) -> Tuple[int, bytes]:
                return ev, _transcode_atrac3p_wav_to_kovs(raw_wavs[ev], ffmpeg_bin, quality, tmp, f"eu_{ev}")

            with concurrent.futures.ThreadPoolExecutor(max_workers=workers) as ex:
                for ev, kb in ex.map(_job, unique_eu_vids):
                    kovs_by_eu[ev] = kb
        trans_sec = round(time.perf_counter() - t0, 2)

        out_voices_path.parent.mkdir(parents=True, exist_ok=True)
        tmp_v = out_voices_path.with_suffix(out_voices_path.suffix + ".tmp")
        cur_off = 0
        h_voi = hashlib.sha256()
        with open(tmp_v, "wb") as vf:
            for pc_vid in range(MENGHUO_PC_VOICE_BASE, MENGHUO_PC_VOICE_BASE + 53):
                kb = kovs_by_eu[pc_to_eu_voice[pc_vid]]
                vf.write(kb)
                h_voi.update(kb)
                cur_off += len(kb)
                pad = (-cur_off) & 0xF
                if pad:
                    z = b"\x00" * pad
                    vf.write(z)
                    h_voi.update(z)
                    cur_off += pad
        os.replace(tmp_v, out_voices_path)

        voi_info = {
            "stream_path": str(out_voices_path),
            "stream_bytes": cur_off,
            "stream_sha256": h_voi.hexdigest(),
            "clip_count": 53,
            "pc_voice_range": [4601, 4653],
            "unique_eu_clips_transcoded": len(unique_eu_vids),
            "victory_eu_vid": PS3_EU_MH_VICTORY_VOICE,
            "defeat_eu_vid": PS3_EU_MH_DEFEAT_VOICE,
            "transcode_seconds": trans_sec,
            "reused": False,
        }

    msg_info = {
        "bytes": len(out_msg),
        "mh_lines_per_sub": sub_counts,
        "remapped_voice_range": [MENGHUO_PC_VOICE_BASE, MENGHUO_PC_VOICE_BASE + 50],
        "total_mh_voiced_lines": 51,
        "unique_eu_dialogue_clips": len(set(pc_to_eu_voice[v] for v in range(4601, 4652))),
    }
    return out_msg, msg_info, voi_info


# ============================================================================
# EN[38] ui/dictionary_e.bin (145 / 331 / 24 / 55 / 155 / 175)
# ============================================================================

def _check_ascii_only(blob: bytes, ctx: str) -> None:
    bad = [b for b in blob if b >= 0x80]
    if bad:
        raise ValueError(f"Non-ASCII byte(s) {[hex(x) for x in bad[:4]]} in {ctx}: {blob[:60]!r}")


def _patch_subtable_dicc_links(sub_buf: bytearray, stride: int, max_links: int, insert_idx: int) -> int:
    """Shift all (lt == 1, lidx >= insert_idx) hyperlinks by +1 in a little-endian dictionary subtable."""
    cnt = struct.unpack_from("<I", sub_buf, 4)[0]
    shifted = 0
    for idx in range(cnt):
        ho = struct.unpack_from("<I", sub_buf, 16 + idx * stride)[0]
        for k in range(max_links):
            pos = ho + k * 4
            lt, lidx = struct.unpack_from("<HH", sub_buf, pos)
            if lt == 5:
                break
            if lt == 1 and lidx >= insert_idx:
                struct.pack_into("<HH", sub_buf, pos, 1, lidx + 1)
                shifted += 1
    return shifted


def build_dictionary_e_bin(
    pc_arc: PcLinkArchive,
    ps2_arc: Ps2LinkArchive,
    ps3_arc: Ps3LinkArchive,
    shared_art_dir: Path,
) -> Tuple[bytes, dict]:
    """Build official EN[38] ui/dictionary_e.bin (DICH=145, DICC=331, DICB=24, DICW=55, DICT=155, MAP=175).

    Sources:
      - PS2_EN[1450]: official EN Special DICH/DICC(330)/DICB(24)/DICW/DICT (fixes Liang Xing & Yang Qiu kind 0->255)
      - PS3_EU[36]  : official EN Meng Huo biography + 3 hyperlinks (inserted at DICC[170], tab=4, kind=41, fac=3, pin=152)
                      + 5 official EN Special battle map pin names (EU pins 102..106)
      - EN_PC[38]   : stock 170 EN map pin coords & names (0..169)
      - work/shared_art/mh_dict_map_coords_175.bin : 5,076 B neutral 175 map pin coords (0..169 verified exact to EN_PC[38])
    """
    coords_path = shared_art_dir / SHARED_ART_MH_DICT_COORDS
    if not coords_path.exists():
        raise FileNotFoundError(f"Missing {coords_path}; run build_common_menghuo.py first!")
    en_dic = pc_arc.read_entry(EN_VID_DICT_BIN, False)
    ps2_dic, _ = ps2_arc.read_entry(1450, False)
    eu_dic = ps3_arc.read_entry(PS3_EU_DICT_E, False)
    coords_175 = coords_path.read_bytes()

    p2_offs = list(struct.unpack_from("<6I", ps2_dic, 0))
    p2_sub = [
        bytearray(ps2_dic[p2_offs[i] : (p2_offs[i + 1] if i < 5 else len(ps2_dic))])
        for i in range(6)
    ]
    tags = [bytes(p2_sub[i][:4]) for i in range(5)]
    cnts = [struct.unpack_from("<I", p2_sub[i], 4)[0] for i in range(5)]
    if tags != [b"DICH", b"DICC", b"DICB", b"DICW", b"DICT"] or cnts != [145, 330, 24, 55, 155]:
        raise ValueError(f"Unexpected PS2_EN[1450] header: tags={tags} cnts={cnts}")

    # 1. Extract Meng Huo official EN biography & hyperlink target names from PS3_EU[36]
    eu_offs = struct.unpack_from(">6I", eu_dic, 0)
    eu_so1 = eu_offs[1]
    eu_cnt1 = struct.unpack_from(">I", eu_dic, eu_so1 + 4)[0]
    mh_eu_bio: Optional[bytes] = None
    mh_eu_link_names: List[bytes] = []
    for i in range(eu_cnt1):
        v = struct.unpack_from(">5I", eu_dic, eu_so1 + 16 + i * 20)
        nm = eu_dic[eu_so1 + v[1] : eu_dic.find(b"\x00", eu_so1 + v[1])]
        if nm == b"Meng Huo":
            mh_eu_bio = eu_dic[eu_so1 + v[3] : eu_dic.find(b"\x00", eu_so1 + v[3])]
            for k in range(20):
                lt, lidx = struct.unpack_from(">HH", eu_dic, eu_so1 + v[0] + k * 4)
                if lt == 5:
                    break
                if lt != 1:
                    raise ValueError(f"Unexpected non-DICC link ({lt}, {lidx}) on PS3_EU Meng Huo")
                t_v = struct.unpack_from(">2I", eu_dic, eu_so1 + 16 + lidx * 20)
                t_nm = eu_dic[eu_so1 + t_v[1] : eu_dic.find(b"\x00", eu_so1 + t_v[1])]
                mh_eu_link_names.append(t_nm)
            break
    if mh_eu_bio is None:
        raise ValueError("Failed to find Meng Huo in PS3_EU[36] DICC")
    _check_ascii_only(mh_eu_bio, "PS3_EU Meng Huo bio")

    # 2. Rebuild DICC (330 -> 331) inserting Meng Huo at DICT_MENGHUO_INSERT_IDX (170)
    s1 = p2_sub[1]
    dicc_hdr16 = bytes(s1[:16])
    records: List[Tuple[bytearray, bytes, bytes, bytes]] = []
    for i in range(330):
        o0, o1, o2, o3, _u4 = struct.unpack_from("<5I", s1, 16 + i * 20)
        hdr88 = bytearray(s1[o0 : o0 + 88])
        nm = bytes(s1[o1 : s1.find(b"\x00", o1)])
        rd = bytes(s1[o2 : s1.find(b"\x00", o2)])
        bio = bytes(s1[o3 : s1.find(b"\x00", o3)])
        # Fix KOEI PS2 bug: Liang Xing & Yang Qiu had officer_kind=0 (Xiahou Dun portrait) instead of 255
        if nm in (b"Liang Xing", b"Yang Qiu") and hdr88[84] == 0:
            hdr88[84] = 255
        records.append((hdr88, nm, rd, bio))

    if records[DICT_MENGHUO_INSERT_IDX - 1][1] != b"Meng Da" or records[DICT_MENGHUO_INSERT_IDX][1] != b"Mi Fang":
        raise ValueError(
            f"Unexpected DICC neighbors around {DICT_MENGHUO_INSERT_IDX}: "
            f"{records[DICT_MENGHUO_INSERT_IDX - 1][1]!r}, {records[DICT_MENGHUO_INSERT_IDX][1]!r}"
        )

    # Shift existing DICC hyperlinks (lt==1, lidx >= 170) -> +1
    links_shifted = 0
    for hdr88, _nm, _rd, _bio in records:
        for k in range(20):
            lt, lidx = struct.unpack_from("<HH", hdr88, k * 4)
            if lt == 5:
                break
            if lt == 1 and lidx >= DICT_MENGHUO_INSERT_IDX:
                struct.pack_into("<HH", hdr88, k * 4, 1, lidx + 1)
                links_shifted += 1

    # Insert placeholder Meng Huo record so post-insertion name->index lookup is exact
    mh_hdr = bytearray(88)
    mh_hdr[84] = 41   # Meng Huo portrait (dictionary_e.lzp tex[30])
    mh_hdr[85] = 4    # EN alpha tab 4 (M, N) in [0..9]
    mh_hdr[86] = 3    # Other faction
    mh_hdr[87] = 152  # Yi Prov.
    records.insert(DICT_MENGHUO_INSERT_IDX, (mh_hdr, b"Meng Huo", b"", mh_eu_bio))
    assert len(records) == 331

    name_to_idx = {rec[1]: idx for idx, rec in enumerate(records)}
    for k, target_nm in enumerate(mh_eu_link_names):
        if target_nm not in name_to_idx:
            raise ValueError(f"Meng Huo hyperlink target {target_nm!r} not found in DICC")
        struct.pack_into("<HH", mh_hdr, k * 4, 1, name_to_idx[target_nm])
    struct.pack_into("<HH", mh_hdr, len(mh_eu_link_names) * 4, 5, 0)

    # Serialize DICC subtable (16B header + 331*20B index + 4B-aligned entry blobs)
    dicc_tbl_end = 16 + 331 * 20
    dicc_idx_buf = bytearray()
    dicc_body = bytearray()
    for hdr88, nm, rd, bio in records:
        rec_start = dicc_tbl_end + len(dicc_body)
        o0 = rec_start
        dicc_body.extend(hdr88)
        o1 = dicc_tbl_end + len(dicc_body)
        dicc_body.extend(nm + b"\x00")
        o2 = dicc_tbl_end + len(dicc_body)
        dicc_body.extend(rd + b"\x00")
        o3 = dicc_tbl_end + len(dicc_body)
        dicc_body.extend(bio + b"\x00")
        while len(dicc_body) & 3:
            dicc_body.append(0)
        rec_len = (dicc_tbl_end + len(dicc_body)) - rec_start
        dicc_idx_buf.extend(struct.pack("<5I", o0, o1, o2, o3, rec_len))

    new_dicc = bytearray(dicc_hdr16)
    struct.pack_into("<I", new_dicc, 4, 331)
    new_dicc.extend(dicc_idx_buf)
    new_dicc.extend(dicc_body)
    p2_sub[1] = new_dicc

    # 3. Shift DICC hyperlinks in DICH(0), DICB(2), DICW(3), DICT(4)
    for sub_i, stride, max_links in ((0, 16, 20), (2, 20, 20), (3, 20, 20), (4, 12, 10)):
        links_shifted += _patch_subtable_dicc_links(p2_sub[sub_i], stride, max_links, DICT_MENGHUO_INSERT_IDX)

    # 4. Patch DICB (24 battles): set 5 Special battles b80=24..28 & b81=170..174
    s2 = p2_sub[2]
    for dicb_idx, b80, b81, exp_nm in DICT_SP_BATTLES_EN:
        bo0, bo1 = struct.unpack_from("<2I", s2, 16 + dicb_idx * 20)
        bnm = bytes(s2[bo1 : s2.find(b"\x00", bo1)]).decode("ascii")
        if bnm != exp_nm:
            raise ValueError(f"DICB[{dicb_idx}] expected {exp_nm!r}, got {bnm!r}")
        s2[bo0 + 80] = b80
        s2[bo0 + 81] = b81

    # 5. Build sub[5] (175 English map pins):
    #    - Coords: work/shared_art/mh_dict_map_coords_175.bin (5,076 B = 175*29B + 1B align; 0..169 verified exact to EN_PC[38])
    #    - Strings: EN_PC[38] 170 EN strings + PS3_EU[36] 5 EN Special battle strings (pins 102..106)
    so5_en = struct.unpack_from("<6I", en_dic, 0)[5]
    so5_eu = eu_offs[5]
    h1_en = struct.unpack_from("<I", en_dic, so5_en + 4)[0]
    h1_eu = struct.unpack_from(">I", eu_dic, so5_eu + 4)[0]

    coords_170 = en_dic[so5_en + 8 : so5_en + 8 + 170 * 29]
    h1_shared = 8 + len(coords_175)
    if h1_shared != 0x13DC or len(coords_175) != 5076:
        raise ValueError(f"Unexpected {SHARED_ART_MH_DICT_COORDS} size {len(coords_175)} (expected 5076, h1=0x13DC)")
    if coords_175[: 170 * 29] != coords_170:
        raise ValueError(f"EN_PC[38] vs {SHARED_ART_MH_DICT_COORDS} 0..169 map pin coords mismatch")

    tbl5_en = so5_en + h1_en
    mc_en = struct.unpack_from("<I", en_dic, tbl5_en)[0]
    if mc_en != 170:
        raise ValueError(f"Expected 170 EN PC map pins, got {mc_en}")
    pin_strs: List[bytes] = []
    for k in range(170):
        rel = struct.unpack_from("<I", en_dic, tbl5_en + 4 + k * 4)[0]
        s = en_dic[tbl5_en + rel : en_dic.find(b"\x00", tbl5_en + rel)]
        _check_ascii_only(s, f"EN map pin[{k}]")
        pin_strs.append(s)

    tbl5_eu = so5_eu + h1_eu
    sp_pin_names: List[str] = []
    for k in DICT_PS3_EU_SP_PIN_INDICES:
        rel = struct.unpack_from(">I", eu_dic, tbl5_eu + 4 + k * 4)[0]
        s = eu_dic[tbl5_eu + rel : eu_dic.find(b"\x00", tbl5_eu + rel)]
        _check_ascii_only(s, f"PS3_EU SP map pin[{k}]")
        pin_strs.append(s)
        sp_pin_names.append(s.decode("ascii"))
    assert len(pin_strs) == 175

    sub5_str_tbl = rebuild_str_table(pin_strs)
    new_sub5 = bytearray(struct.pack("<2I", 8, h1_shared))
    new_sub5.extend(coords_175)
    new_sub5.extend(sub5_str_tbl)
    while len(new_sub5) & 3:
        new_sub5.append(0)
    p2_sub[5] = new_sub5

    # 6. Assemble final 6-subtable dictionary_e.bin (4B-aligned subtables)
    out = bytearray(24)
    out_offs: List[int] = []
    for i in range(6):
        while len(out) & 3:
            out.append(0)
        out_offs.append(len(out))
        out.extend(p2_sub[i])
    while len(out) & 3:
        out.append(0)
    struct.pack_into("<6I", out, 0, *out_offs)
    out_bytes = bytes(out)

    # 7. Strict round-trip validation of assembled EN[38] dictionary_e.bin
    v_offs = struct.unpack_from("<6I", out_bytes, 0)
    v_cnts = [struct.unpack_from("<I", out_bytes, v_offs[i] + 4)[0] for i in range(5)]
    assert v_cnts == [145, 331, 24, 55, 155], f"Bad rebuilt counts: {v_cnts}"
    for sub_i, stride, max_links, str_fields in [
        (0, 16, 20, (1, 2)),
        (1, 20, 20, (1, 2, 3)),
        (2, 20, 20, (1, 3)),
        (3, 20, 20, (1, 3)),
        (4, 12, 10, (1,)),
    ]:
        so = v_offs[sub_i]
        for idx in range(v_cnts[sub_i]):
            vals = struct.unpack_from(f"<{stride // 4}I", out_bytes, so + 16 + idx * stride)
            ho = vals[0]
            for k in range(max_links):
                lt, lidx = struct.unpack_from("<HH", out_bytes, so + ho + k * 4)
                if lt == 5:
                    break
                if lt not in (1, 2, 3) or lidx >= v_cnts[lt]:
                    raise ValueError(f"Rebuilt bad hyperlink sub[{sub_i}][{idx}][{k}]=({lt},{lidx})")
            if sub_i == 1:
                kind, tab, fac, pin = struct.unpack_from("<4B", out_bytes, so + ho + 84)
                if not (0 <= tab < 10 and 0 <= fac < 4 and pin < 175):
                    raise ValueError(f"Rebuilt DICC[{idx}] bad meta={(kind, tab, fac, pin)}")
            for sf in str_fields:
                pos = so + vals[sf]
                _check_ascii_only(out_bytes[pos : out_bytes.find(b"\x00", pos)], f"sub[{sub_i}][{idx}].f{sf}")

    return out_bytes, {
        "bytes": len(out_bytes),
        "dich": 145,
        "dicc": 331,
        "dicb": 24,
        "dicw": 55,
        "dict": 155,
        "map_pins": 175,
        "menghuo_dicc_idx": DICT_MENGHUO_INSERT_IDX,
        "menghuo_links": [x.decode("ascii") for x in mh_eu_link_names],
        "sp_pin_names": sp_pin_names,
        "links_shifted": links_shifted,
        "non_ascii_bytes": 0,
    }


# ============================================================================
# Pure-Art UI Archives (EN[33] charasel_e, EN[39] dictionary_e, EN[42] ranking_e)
# ============================================================================

def _load_validated_shared_tex(path: Path, exp_fmt: int, exp_w: int, exp_h: int) -> bytes:
    if not path.exists():
        raise FileNotFoundError(f"Missing shared_art texture {path}; run build_common_menghuo.py first!")
    raw = path.read_bytes()
    fmt, w, h, mips = gt1g_tex_info(raw)
    if (fmt, w, h, mips) != (exp_fmt, exp_w, exp_h, 1):
        raise ValueError(
            f"{path.name}: unexpected GT1G header {(fmt, w, h, mips)} != {(exp_fmt, exp_w, exp_h, 1)}"
        )
    if exp_fmt == 0x01:
        exp_sz = 8 + exp_w * exp_h * 4
    elif exp_fmt == 0x06:
        exp_sz = 8 + (exp_w // 4) * (exp_h // 4) * 8
    elif exp_fmt == 0x08:
        exp_sz = 8 + (exp_w // 4) * (exp_h // 4) * 16
    else:
        raise ValueError(f"Unsupported expected fmt 0x{exp_fmt:02X}")
    if len(raw) != exp_sz:
        raise ValueError(f"{path.name}: byte size {len(raw)} != expected {exp_sz}")
    return raw


def _append_shared_tex_to_lzp(
    pc_arc: PcLinkArchive,
    en_eid: int,
    expected_stock_ntex: int,
    extra_blobs: List[bytes],
    meta_ref_idx: int,
) -> Tuple[bytes, dict]:
    stock_gt1g = pc_arc.read_entry(en_eid, decompress=True)
    blobs, metas = extract_gt1g_textures(stock_gt1g, big_endian=False)
    if len(blobs) != expected_stock_ntex:
        raise ValueError(f"EN[{en_eid}] expected {expected_stock_ntex} stock tex, got {len(blobs)}")
    if not extra_blobs:
        raise ValueError(f"No extra textures provided for EN[{en_eid}]")

    for tb in extra_blobs:
        blobs.append(tb)
        metas.append(metas[meta_ref_idx])

    out_gt1g = build_gt1g_pc(blobs, metas)
    out_lzp = lzp2_compress(out_gt1g)
    return out_lzp, {
        "ntex": len(blobs),
        "appended_dims": [list(gt1g_tex_info(tb)[:3]) for tb in extra_blobs],
        "uncomp_bytes": len(out_gt1g),
        "lzp2_bytes": len(out_lzp),
    }


# ============================================================================
# EN[5] station_e.lzp tex[41]: 2x HD Meng Huo Common UI Atlas + EN Nameplate
# ============================================================================

def _recolor_wu_to_other_olive_gold(cell_rgba: np.ndarray) -> np.ndarray:
    """Convert Wu crimson-red faction tint on stock EN[5] tex[35] glyphs to Other olive-gold tint,
    preserving neutral white specular rim, dark charcoal ink core, and soft drop shadow verbatim.

    Empirically calibrated against stock EN[5] tex[35] Dong Zhuo / Zhang Jiao / Lu Bu / Yuan Shao:
      - Wu top/mid ink: R=135..175, G=15..45, B=45..70 (strong R dominance, slight B > G)
      - Other top/mid ink: R=145..152, G=135..150, B=33..45 (olive-gold R ~= G >> B, tapering to warm bronze)
    """
    out = cell_rgba.astype(np.float32).copy()
    r = out[:, :, 0]
    g = out[:, :, 1]
    b = out[:, :, 2]
    a = out[:, :, 3]

    # Measure Wu red chromaticity (R excess over G & B) so neutral white glow & black core stay untouched
    min_gb = np.minimum(g, b)
    chroma = np.maximum(0.0, r - min_gb)
    # Smooth chroma factor w in [0..1]
    w = np.clip((chroma - 12.0) / 55.0, 0.0, 1.0) * (a > 120).astype(np.float32)

    # Vertical Other-faction gradient profile matching stock EN[5] tex[35] y=24..64
    h = out.shape[0]
    yy = np.arange(h, dtype=np.float32)[:, None]
    t = np.clip((yy - 24.0) / 38.0, 0.0, 1.0)
    # Preserve original brightness relative to Wu red channel while shifting hue -> olive-gold -> bronze
    lum_scale = np.clip(r / 150.0, 0.30, 1.35)
    tgt_r = (150.0 * (1.0 - t) + 104.0 * t) * lum_scale
    tgt_g = (148.0 * (1.0 - t) + 74.0 * t) * lum_scale
    tgt_b = (36.0 * (1.0 - t) + 33.0 * t) * lum_scale

    out[:, :, 0] = np.clip(r * (1.0 - w) + tgt_r * w, 0.0, 255.0)
    out[:, :, 1] = np.clip(g * (1.0 - w) + tgt_g * w, 0.0, 255.0)
    out[:, :, 2] = np.clip(b * (1.0 - w) + tgt_b * w, 0.0, 255.0)
    return np.round(out).astype(np.uint8)


def _alpha_over(dst: np.ndarray, src: np.ndarray, dx: int, dy: int) -> None:
    """Premultiplied-equivalent Porter-Duff source-over composite of src RGBA onto dst RGBA."""
    dh, dw = dst.shape[:2]
    sh, sw = src.shape[:2]
    sy0 = max(0, -dy)
    ty0 = max(0, dy)
    ch = min(sh - sy0, dh - ty0)
    sx0 = max(0, -dx)
    tx0 = max(0, dx)
    cw = min(sw - sx0, dw - tx0)
    if ch <= 0 or cw <= 0:
        return
    s = src[sy0 : sy0 + ch, sx0 : sx0 + cw].astype(np.float32)
    d = dst[ty0 : ty0 + ch, tx0 : tx0 + cw].astype(np.float32)
    sa = s[:, :, 3:4] / 255.0
    da = d[:, :, 3:4] / 255.0
    oa = sa + da * (1.0 - sa)
    safe = np.where(oa > 1e-6, oa, 1.0)
    out_rgb = (s[:, :, :3] * sa + d[:, :, :3] * da * (1.0 - sa)) / safe
    res = np.zeros_like(d)
    res[:, :, :3] = np.clip(np.round(out_rgb), 0.0, 255.0)
    res[:, :, 3:4] = np.clip(np.round(oa * 255.0), 0.0, 255.0)
    dst[ty0 : ty0 + ch, tx0 : tx0 + cw] = res.astype(np.uint8)


def build_en_menghuo_nameplate_256x88(en5_tex35_rgba: bytearray) -> bytes:
    """Compose a 100% authentic KOEI-style 256x88 English 'Meng Huo' nameplate directly from stock
    EN[5] tex[35] brush glyphs:
      - 'Meng' from Lu Meng   (row 6, col 0, x=88..220), Wu->Other olive-gold tint-transferred
      - 'Hu'   from Huang Gai (row 6, col 1, x=4..63),   Wu->Other olive-gold tint-transferred
      - 'o'    from Dong Zhuo (row 8, col 3, x=190..222), native Other olive-gold verbatim!
    Aligned to stock Dong Zhuo / Zhang Jiao / Yuan Shao geometry (x=10..218, y=20..75).
    """
    arr = np.frombuffer(en5_tex35_rgba, dtype=np.uint8).reshape(2048, 1024, 4)

    cell_lumeng = arr[6 * 88 : 7 * 88, 0 * 256 : 1 * 256]
    cell_huanggai = arr[6 * 88 : 7 * 88, 1 * 256 : 2 * 256]
    cell_dongzhuo = arr[8 * 88 : 9 * 88, 3 * 256 : 4 * 256]

    # Recolor Wu cells to exact Other olive-gold gradient before cropping
    meng_recol = _recolor_wu_to_other_olive_gold(cell_lumeng)
    hu_recol = _recolor_wu_to_other_olive_gold(cell_huanggai)

    # Extract exact glyph pieces with soft shadow/glow halo preserved:
    # - Lu Meng: 'Lu' ends at x=69, 'Meng' dark core is [94..210], halo [88..219]
    piece_meng = meng_recol[:, 88:220].copy()
    # Clean any stray left shadow from 'Lu' before x=0..2
    piece_meng[:, :2, 3] = 0

    # - Huang Gai: 'Hu' dark core is [11..62], 'a' starts at x=64; soft right feather at x=63..65
    piece_hu = hu_recol[:, 4:67].copy()
    # Gently taper the 3px seam where 'a' begins (x=60..62 in cropped coords -> x=64..66 original)
    for k, scale in enumerate((0.55, 0.25, 0.0)):
        piece_hu[:, 60 + k, 3] = np.round(piece_hu[:, 60 + k, 3].astype(np.float32) * scale).astype(np.uint8)

    # - Dong Zhuo: 'u' ends at x=190, 'o' dark core is [192..213], halo [190..222]
    piece_o = cell_dongzhuo[:, 189:223].copy()
    for k, scale in enumerate((0.0, 0.35, 0.75)):
        piece_o[:, k, 3] = np.round(piece_o[:, k, 3].astype(np.float32) * scale).astype(np.uint8)

    # Composite onto 256x88 canvas matching stock left anchor x=9 & word spacing (15px gap)
    canvas = np.zeros((88, 256, 4), dtype=np.uint8)
    _alpha_over(canvas, piece_meng, 4, 0)       # 'Meng' dark core at x=10..126
    _alpha_over(canvas, piece_hu, 134, 0)       # 'Hu'   dark core at x=141..192 (15px word gap)
    _alpha_over(canvas, piece_o, 189, 0)        # 'o'    dark core at x=192..213 (tight kerning matching Zhuo!)

    return canvas.tobytes()


def build_station_tex41_en(
    pc_arc: PcLinkArchive,
    shared_art_dir: Path,
    texconv: Path,
    cache_dir: Path,
    ai_python: Path,
    ai_model: Path,
    out_tex41_path: Path,
    no_ai: bool = False,
    dump_dir: Optional[Path] = None,
) -> dict:
    """Build work/en_station_tex41.bin (1024x512 DXT5 2x HD Meng Huo common UI atlas — SINGLE-ENCODE DXT5):
      - (  0,   0, 256, 256): Diamond Icon   (lossless work/shared_art/mh_station_art.rgba)
      - (256,   0, 512, 256): Dialog Face    (lossless work/shared_art/mh_station_art.rgba)
      - (  0, 256, 512, 176): EN 'Meng Huo' Nameplate (2x AI-SR from KOEI EN[5] tex[35] glyphs)
      - (768,   0, 128, 368): CharaSel Strip (lossless work/shared_art/mh_station_art.rgba)
    """
    st_art_path = shared_art_dir / SHARED_ART_MH_STATION_ART
    if not st_art_path.exists():
        raise FileNotFoundError(f"Missing {st_art_path}; run build_common_menghuo.py first!")
    st_art_raw = st_art_path.read_bytes()
    if len(st_art_raw) != STATION_MH_W * STATION_MH_H * 4:
        raise ValueError(f"Unexpected {st_art_path.name} byte length {len(st_art_raw)}")

    en5_blobs, _ = extract_gt1g_textures(pc_arc.read_entry(EN_VID_STATION_LZP, True), big_endian=False)
    if len(en5_blobs) != 39:
        raise ValueError(f"Expected 39 stock textures in EN[5], got {len(en5_blobs)}")

    with tempfile.TemporaryDirectory(prefix="sm5_mh_st41_") as td:
        tmp = Path(td)
        _, _, en35_rgba = texconv_decode_to_rgba(
            texconv, tmp, "en5_t35", make_dds_dxt(1024, 2048, "DXT5", en5_blobs[35][8 : 8 + 1024 * 2048])
        )

        # Compose native 256x88 KOEI-style English 'Meng Huo' nameplate & upscale 2x -> 512x176
        plate_256 = build_en_menghuo_nameplate_256x88(en35_rgba)
        sr_out, sr_mode = upscale_rgba_batch_ai_or_lanczos(
            {"mh_en_nameplate_v1": (256, 88, plate_256, 512, 176)},
            cache_dir, texconv, tmp, ai_python, ai_model, no_ai=no_ai,
        )
        plate_512 = sr_out["mh_en_nameplate_v1"]

        # Start from lossless pure-art canvas (nameplate region already cleared), ensure clean (0,256,512,256)
        canvas = bytearray(st_art_raw)
        for y in range(256, 512):
            row_start = (y * 1024) * 4
            canvas[row_start : row_start + 512 * 4] = b"\x00" * (512 * 4)
        blit_rgba(canvas, STATION_MH_W, STATION_MH_H, plate_512, 512, 176, 0, 256)

        if dump_dir is not None:
            dump_dir.mkdir(parents=True, exist_ok=True)
            Image.frombytes("RGBA", (STATION_MH_W, STATION_MH_H), bytes(canvas)).save(dump_dir / "en_station_tex41.png")
            # Side-by-side visual parity sheet: Dong Zhuo (2x) vs Meng Huo (2x)
            arr35 = np.frombuffer(en35_rgba, dtype=np.uint8).reshape(2048, 1024, 4)
            dz = Image.fromarray(arr35[8 * 88 : 9 * 88, 3 * 256 : 4 * 256], "RGBA").resize((512, 176), Image.LANCZOS)
            mh = Image.frombytes("RGBA", (512, 176), bytes(plate_512))
            cmp_img = Image.new("RGBA", (512, 360), (24, 24, 28, 255))
            cmp_img.alpha_composite(dz, (0, 0))
            cmp_img.alpha_composite(mh, (0, 180))
            cmp_img.save(dump_dir / "en_nameplate_compare_dz_vs_mh.png")

        dxt5 = texconv_encode_dxt(texconv, tmp, "en_st41", STATION_MH_W, STATION_MH_H, bytes(canvas), "DXT5")
        tex41_blob = make_pc_tex_hdr(0x08, STATION_MH_W, STATION_MH_H, 1) + dxt5

    out_tex41_path.parent.mkdir(parents=True, exist_ok=True)
    out_tex41_path.write_bytes(tex41_blob)
    return {
        "out_path": str(out_tex41_path),
        "bytes": len(tex41_blob),
        "sha256": hashlib.sha256(tex41_blob).hexdigest(),
        "dims": [STATION_MH_W, STATION_MH_H],
        "fmt": "DXT5",
        "single_encode_dxt5": True,
        "nameplate_sr_mode": sr_mode,
    }


# ============================================================================
# VID 2125 chara41_e.lzp: EN Weapon Card Order + Native KOEI 'Meng Huo' KILLED Banner
# ============================================================================

def _extract_stock_en_killed_strip(pc_arc: PcLinkArchive, en_eid: int, texconv: Path, tmp: Path, tag: str) -> np.ndarray:
    blobs, _ = extract_gt1g_textures(pc_arc.read_entry(en_eid, decompress=True), big_endian=False)
    if len(blobs) < 2 or gt1g_tex_info(blobs[0])[:3] != (0x08, 1024, 1024):
        raise ValueError(f"Stock EN[{en_eid}] unexpected charaXX tex[0] format")
    _, _, rgba = texconv_decode_to_rgba(
        texconv, tmp, tag, make_dds_dxt(1024, 1024, "DXT5", blobs[0][8 : 8 + 1024 * 1024])
    )
    arr = np.frombuffer(rgba, dtype=np.uint8).reshape(1024, 1024, 4)
    return arr[720:832, 0:392].copy()


def build_en_menghuo_killed_392x112(pc_arc: PcLinkArchive, texconv: Path, tmp: Path) -> Tuple[bytes, np.ndarray]:
    """Compose a 100% authentic KOEI-style 392x112 English 'Meng Huo' StageEnd KILLED banner
    directly from stock EN charaXX_e.lzp (0,720,392,112) distressed charcoal brush glyphs
    (all 4 factions share the identical charcoal + white-speckle + white-glow palette):
      - 'Meng' from EN[138] Lu Meng   (x=152..360, ink [167..344], 34px gap after 'Lu')
      - 'Hu'   from EN[139] Huang Gai (x=2..107,   ink [13..101],  5px gap before 'a')
      - 'o'    from EN[149] Dong Zhuo (x=335..390, ink [339..378], 5px gap after 'u')
    Horizontally centered at x=195.5 (matching all 41 stock EN officers' 194.5..196.0 center).
    """
    lumeng = _extract_stock_en_killed_strip(pc_arc, EN_VID_CHARA_LUMENG, texconv, tmp, "mh_k_lm")
    huanggai = _extract_stock_en_killed_strip(pc_arc, EN_VID_CHARA_HUANGGAI, texconv, tmp, "mh_k_hg")
    dongzhuo = _extract_stock_en_killed_strip(pc_arc, EN_VID_CHARA_DONGZHUO, texconv, tmp, "mh_k_dz")

    # 'Meng' with full white outer glow preserved; soft 4px left feather
    piece_meng = lumeng[:, 152:360].copy()
    for k, scale in enumerate((0.0, 0.25, 0.55, 0.85)):
        piece_meng[:, k, 3] = np.round(piece_meng[:, k, 3].astype(np.float32) * scale).astype(np.uint8)

    # 'Hu' with soft 4px right feather across the empty glow seam before 'a'
    piece_hu = huanggai[:, 2:107].copy()
    for k, scale in enumerate((0.80, 0.50, 0.22, 0.0)):
        piece_hu[:, 101 + k, 3] = np.round(piece_hu[:, 101 + k, 3].astype(np.float32) * scale).astype(np.uint8)

    # 'o' with soft 4px left feather across the empty glow seam after 'u'
    piece_o = dongzhuo[:, 335:390].copy()
    for k, scale in enumerate((0.0, 0.22, 0.55, 0.85)):
        piece_o[:, k, 3] = np.round(piece_o[:, k, 3].astype(np.float32) * scale).astype(np.uint8)

    # Composite onto 392x112 centered at x=195.5 (ink x=[27..364], w=338, y=[29..95])
    canvas = np.zeros((112, 392, 4), dtype=np.uint8)
    _alpha_over(canvas, piece_meng, 12, 0)
    _alpha_over(canvas, piece_hu, 221, 0)
    _alpha_over(canvas, piece_o, 321, 0)
    return canvas.tobytes(), dongzhuo


def build_menghuo_chara41_en(
    pc_arc: PcLinkArchive,
    shared_art_dir: Path,
    texconv: Path,
    cache_dir: Path,
    ai_python: Path,
    ai_model: Path,
    no_ai: bool = False,
    dump_dir: Optional[Path] = None,
) -> Tuple[bytes, dict]:
    """Build VID 2125 chara41_e.lzp (2048x2048 DXT5 SINGLE-ENCODE + 512x512 BGRA8) for EN PC:
      - Reads lossless 2048x2048 RGBA PNG & lossless 512x512 BGRA8 tex[1] from work/shared_art/
      - Rotates 3x 512x336 Stone Pillar weapon cards to EN stock order (Orange@0, Blue@336, Green@672)
      - Composites 2x HD (784x224) native KOEI 'Meng Huo' StageEnd KILLED calligraphy at (0, 1440)
    """
    t0_png_path = shared_art_dir / SHARED_ART_MH_CHARA41_T0
    t1_bin_path = shared_art_dir / SHARED_ART_MH_CHARA41_T1
    if not t0_png_path.exists():
        raise FileNotFoundError(f"Missing {t0_png_path}; run build_common_menghuo.py first!")
    t1_blob = _load_validated_shared_tex(t1_bin_path, 0x01, 512, 512)
    with Image.open(t0_png_path) as im_src:
        im_rgba = im_src.convert("RGBA")
        if im_rgba.size != (2048, 2048):
            raise ValueError(f"{t0_png_path.name}: unexpected size {im_rgba.size} != (2048, 2048)")
        t0_rgba = bytearray(im_rgba.tobytes())

    with tempfile.TemporaryDirectory(prefix="sm5_mh_ch41_") as td:
        tmp = Path(td)
        killed_392, dz_ref = build_en_menghuo_killed_392x112(pc_arc, texconv, tmp)
        sr_out, sr_mode = upscale_rgba_batch_ai_or_lanczos(
            {"mh_en_killed_v1": (392, 112, killed_392, 784, 224)},
            cache_dir, texconv, tmp, ai_python, ai_model, no_ai=no_ai,
        )
        killed_784 = sr_out["mh_en_killed_v1"]

        rotate_chara_weapon_cards_tw_to_en_2x(t0_rgba)
        t0_rgba[1440 * 2048 * 4 :] = b"\x00" * ((2048 - 1440) * 2048 * 4)
        blit_rgba(t0_rgba, 2048, 2048, killed_784, 784, 224, 0, 1440)

        if dump_dir is not None:
            dump_dir.mkdir(parents=True, exist_ok=True)
            t0_img = Image.frombytes("RGBA", (2048, 2048), bytes(t0_rgba))
            t0_img.resize((512, 512), Image.LANCZOS).save(dump_dir / "en_chara41_t0_512.png")
            dz_2x = Image.fromarray(dz_ref, "RGBA").resize((784, 224), Image.LANCZOS)
            mh_2x = Image.frombytes("RGBA", (784, 224), bytes(killed_784))
            cmp_img = Image.new("RGBA", (784, 460), (26, 26, 30, 255))
            cmp_img.alpha_composite(dz_2x, (0, 0))
            cmp_img.alpha_composite(mh_2x, (0, 232))
            cmp_img.save(dump_dir / "en_killed_compare_dz_vs_mh.png")

        dxt5 = texconv_encode_dxt(texconv, tmp, "en_ch41_t0", 2048, 2048, bytes(t0_rgba), "DXT5")
        t0_blob = make_pc_tex_hdr(0x08, 2048, 2048, 1) + dxt5
        out_gt1g = build_gt1g_pc([t0_blob, t1_blob], [1, 1])
        out_lzp = lzp2_compress(out_gt1g)

    return out_lzp, {
        "ntex": 2,
        "tex0_dims": [2048, 2048],
        "card_order": "en_orange_blue_green",
        "single_encode_dxt5": True,
        "killed_sr_mode": sr_mode,
        "uncomp_bytes": len(out_gt1g),
        "lzp2_bytes": len(out_lzp),
    }


# ============================================================================
# CLI Main
# ============================================================================

def main() -> int:
    ap = argparse.ArgumentParser(description="Build Layer 2 EN Meng Huo pack (menghuo_en.portpak, 8 entries)")
    ap.add_argument("--pc-dir", type=Path, default=DEFAULT_PC_DIR)
    ap.add_argument("--ps2-dir", type=Path, default=DEFAULT_PS2_DIR, help="PS2 Special EN directory or .iso")
    ap.add_argument("--ps3-dir", type=Path, default=DEFAULT_PS3_DIR, help="PS3 Empires EU directory or decrypted .iso")
    ap.add_argument("--psp-dir", type=Path, default=None, help="PSP Special directory or .iso (forwarded to build_scenarios_en.py)")
    ap.add_argument("--shared-art-dir", type=Path, default=DEFAULT_SHARED_ART_DIR)
    ap.add_argument(
        "--compare-tw-mh-pak",
        type=Path,
        default=None,
        help="Optional packs_tw/menghuo_tw.portpak for cross-language VID 2122 sanity check (skipped if absent)",
    )
    ap.add_argument("--texconv", type=Path, default=DEFAULT_TEXCONV)
    ap.add_argument("--ffmpeg", type=Path, default=DEFAULT_FFMPEG)
    ap.add_argument("--ai-python", type=Path, default=DEFAULT_AI_PYTHON)
    ap.add_argument("--ai-model", type=Path, default=DEFAULT_AI_MODEL)
    ap.add_argument("--ai-cache", type=Path, default=DEFAULT_AI_CACHE)
    ap.add_argument("--no-ai", action="store_true", help="Disable CUDA AI SR (use Lanczos fallback)")
    ap.add_argument("--reisho-font", type=Path, default=None, help="Forward to build_ui_en.py")
    ap.add_argument("--no-reisho", action="store_true", help="Forward to build_ui_en.py")
    ap.add_argument("--chorus-font", type=Path, default=None, help="Forward to build_ui_en.py")
    ap.add_argument("--no-chorus", action="store_true", help="Forward to build_ui_en.py")
    ap.add_argument("--quality", type=float, default=4.0, help="Ogg Vorbis quality for 53 Meng Huo EN voices")
    ap.add_argument("--workers", type=int, default=max(4, min(12, os.cpu_count() or 4)))
    ap.add_argument("--skip-voices", action="store_true", help="Reuse existing work/en_mh_voices_53.bin after KOVS check")
    ap.add_argument("--out-pak", type=Path, default=DEFAULT_OUT_PAK)
    ap.add_argument("--manifest", type=Path, default=DEFAULT_MANIFEST)
    ap.add_argument("--out-tex41", type=Path, default=DEFAULT_OUT_TEX41)
    ap.add_argument("--out-voices", type=Path, default=DEFAULT_OUT_VOICES)
    ap.add_argument("--ui-out-pak", type=Path, default=None, help="Forward --out-pak to build_ui_en.py")
    ap.add_argument("--ui-manifest", type=Path, default=None, help="Forward --manifest to build_ui_en.py")
    c45_grp = ap.add_mutually_exclusive_group()
    c45_grp.add_argument("--camp-tex45", type=Path, default=None, help="Override --camp-tex45 forwarded to build_ui_en.py")
    c45_grp.add_argument("--no-camp-tex45", action="store_true", help="Do not auto-preserve work/en_camp_tex45.bin")
    ap.add_argument("--scen-out-pak", type=Path, default=None, help="Forward --out-pak to build_scenarios_en.py")
    ap.add_argument("--scen-out-voice", type=Path, default=None, help="Forward --out-voice to build_scenarios_en.py")
    ap.add_argument("--scen-manifest", type=Path, default=None, help="Forward --manifest to build_scenarios_en.py")
    ap.add_argument("--skip-ui-update", action="store_true", help="Do not invoke build_ui_en.py")
    ap.add_argument("--skip-scen-update", action="store_true", help="Do not invoke build_scenarios_en.py")
    ap.add_argument("--dump-previews", type=Path, default=None)
    args = ap.parse_args()

    t0 = time.perf_counter()
    for p, lbl in [
        (args.texconv, "texconv.exe"),
        (args.ffmpeg, "ffmpeg.exe"),
    ]:
        if not p.exists():
            raise FileNotFoundError(f"Missing {lbl}: {p}")
    if not args.shared_art_dir.is_dir():
        raise FileNotFoundError(
            f"Missing shared_art directory: {args.shared_art_dir}; run build_common_menghuo.py first!"
        )

    psp_for_scen: Optional[Path] = None
    if not args.skip_scen_update:
        psp_for_scen = args.psp_dir
        if psp_for_scen is None and DEFAULT_PSP_TW_DIR.exists():
            psp_for_scen = DEFAULT_PSP_TW_DIR
        if psp_for_scen is None or not psp_for_scen.exists():
            raise FileNotFoundError(
                f"Updating scenarios_en.portpak in 3-ISO Meng Huo mode requires a valid --psp-dir "
                f"(got {psp_for_scen}; pass --psp-dir <PSP_ISO_or_DIR> or --skip-scen-update)"
            )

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
    print(f"[MH-EN] Sources: PC LINKDATA_UK={pc_arc.count} | PS2 EN={ps2_arc.count} | PS3 EU={ps3_arc.count}")

    pak_entries: Dict[int, bytes] = {}

    # 1. VID 2121/2122 Battle Shout SE Bank 67 from PS3 EU Bank 88 (official English)
    print("[1/6] Converting EN Meng Huo Battle Shout SE Bank 67 from PS3 EU Bank 88 (VID 2121..2122)...")
    se_hbw, se_dbw, se_info = build_menghuo_se_bank_en(pc_arc, ps3_arc, args.ffmpeg)
    cmp_tw_pak = args.compare_tw_mh_pak
    if cmp_tw_pak is None and args.out_pak.resolve() == DEFAULT_OUT_PAK.resolve():
        cand_tw = DEFAULT_PACKS_TW_DIR / "menghuo_tw.portpak"
        if cand_tw.exists():
            cmp_tw_pak = cand_tw
    elif cmp_tw_pak is not None and not cmp_tw_pak.exists():
        raise FileNotFoundError(f"Missing --compare-tw-mh-pak: {cmp_tw_pak}")
    tw_se_compared = False
    if cmp_tw_pak is not None:
        tw_jp_dbw = read_portpak_entry(cmp_tw_pak, VID_MH_SE_DBW)
        if se_dbw == tw_jp_dbw:
            raise RuntimeError(f"EN Bank 67 _DBW unexpectedly identical to TW JP Bank 67 ({cmp_tw_pak.name})!")
        tw_se_compared = True
    se_info["tw_se_dbw_compared"] = tw_se_compared
    pak_entries[VID_MH_SE_HBW] = se_hbw
    pak_entries[VID_MH_SE_DBW] = se_dbw
    print(
        f"  VID 2121 _HBW: {len(se_hbw)} B | VID 2122 _DBW: {len(se_dbw):,} B "
        f"(15 EN shouts @ 48 kHz, golden_err={se_info['golden_avg_err_sec']}, tw_cmp={tw_se_compared})"
    )

    # 2. EN[15] common/message_e.bin (+Group 47 Meng Huo) + work/en_mh_voices_53.bin (53 EN KOVS clips)
    print("[2/6] Building EN[15] common/message_e.bin (+Group 47) & 53 EN Meng Huo KOVS voices (4601..4653)...")
    msg_bytes, msg_info, voi_info = build_message_e_and_voices_en(
        pc_arc, ps3_arc, args.out_voices, args.ffmpeg, args.quality, args.workers, skip_voices=args.skip_voices
    )
    pak_entries[EN_VID_MESSAGE_BIN] = msg_bytes
    print(
        f"  EN[15] message_e.bin: {len(msg_bytes):,} B (+51 EN lines -> @04601..@04651) | "
        f"{args.out_voices.name}: {voi_info['stream_bytes'] / (1024 * 1024):.2f} MiB "
        f"(53 clips, reused={voi_info['reused']}, transcoded={voi_info['unique_eu_clips_transcoded']} in {voi_info['transcode_seconds']}s)"
    )

    # 3. EN[38] ui/dictionary_e.bin (145/331/24/55/155/175)
    print("[3/6] Building EN[38] ui/dictionary_e.bin (PS2_EN[1450] + PS3_EU[36] Meng Huo + 175 EN map pins)...")
    dict_bin_bytes, dict_bin_info = build_dictionary_e_bin(pc_arc, ps2_arc, ps3_arc, args.shared_art_dir)
    pak_entries[EN_VID_DICT_BIN] = dict_bin_bytes
    print(
        f"  EN[38] dictionary_e.bin: {len(dict_bin_bytes):,} B "
        f"(DICC=331, MengHuo@{dict_bin_info['menghuo_dicc_idx']}, DICB=24, MAP=175, shifted={dict_bin_info['links_shifted']})"
    )

    # 4. Pure-art UI archives from lossless shared_art: EN[33] charasel_e, EN[39] dictionary_e, EN[42] ranking_e
    print("[4/6] Assembling EN[33] charasel_e, EN[39] dictionary_e, EN[42] ranking_e from lossless shared_art...")
    csel_t9 = _load_validated_shared_tex(args.shared_art_dir / SHARED_ART_MH_CHARASEL_T9, 0x08, 2048, 1024)
    dict_t30 = _load_validated_shared_tex(args.shared_art_dir / SHARED_ART_MH_DICT_T30, 0x01, 1024, 512)
    dict_t31 = _load_validated_shared_tex(args.shared_art_dir / SHARED_ART_MH_DICT_T31, 0x01, 2048, 256)
    rank_t2 = _load_validated_shared_tex(args.shared_art_dir / SHARED_ART_MH_RANK_T2, 0x06, 512, 128)
    csel_lzp, csel_info = _append_shared_tex_to_lzp(pc_arc, EN_VID_CHARASEL_LZP, 9, [csel_t9], 8)
    dict_lzp, dict_lzp_info = _append_shared_tex_to_lzp(pc_arc, EN_VID_DICT_LZP, 30, [dict_t30, dict_t31], 2)
    rank_lzp, rank_info = _append_shared_tex_to_lzp(pc_arc, EN_VID_RANKING_LZP, 2, [rank_t2], 1)
    pak_entries[EN_VID_CHARASEL_LZP] = csel_lzp
    pak_entries[EN_VID_DICT_LZP] = dict_lzp
    pak_entries[EN_VID_RANKING_LZP] = rank_lzp
    print(f"  EN[33] charasel_e.lzp  : {csel_info['ntex']} tex | LZP2={len(csel_lzp):,} B")
    print(f"  EN[39] dictionary_e.lzp: {dict_lzp_info['ntex']} tex | LZP2={len(dict_lzp):,} B")
    print(f"  EN[42] ranking_e.lzp   : {rank_info['ntex']} tex | LZP2={len(rank_lzp):,} B")

    # 5. Build work/en_station_tex41.bin & VID 2125 chara41_e.lzp (single-encode DXT5 from shared_art!)
    print(f"[5/6] Building {args.out_tex41.name} & VID 2125 chara41_e.lzp (single-encode EN cards + EN 'Meng Huo' KILLED)...")
    tex41_info = build_station_tex41_en(
        pc_arc, args.shared_art_dir, args.texconv, args.ai_cache,
        args.ai_python, args.ai_model, args.out_tex41,
        no_ai=args.no_ai, dump_dir=args.dump_previews,
    )
    print(f"  OK: {args.out_tex41.name} ({tex41_info['bytes']:,} B, sr={tex41_info['nameplate_sr_mode']})")
    ch41_lzp, ch41_info = build_menghuo_chara41_en(
        pc_arc, args.shared_art_dir, args.texconv, args.ai_cache,
        args.ai_python, args.ai_model,
        no_ai=args.no_ai, dump_dir=args.dump_previews,
    )
    pak_entries[VID_MH_CHARA_UI] = ch41_lzp
    print(f"  VID 2125 chara41_e.lzp : {ch41_info['ntex']} tex | LZP2={len(ch41_lzp):,} B (sr={ch41_info['killed_sr_mode']})")

    # 6. Write & verify packs_en/menghuo_en.portpak (8 entries; EN[18] skill_tree lives in Layer 1!)
    assert EN_VID_FORBIDDEN_ASCII not in pak_entries, "FORBIDDEN EN[7] ui/ascii.lzp in menghuo_en.portpak!"
    assert EN_VID_NEUTRAL_SKILL_TREE not in pak_entries, "EN[18] ui/skill_tree.bin belongs in Layer 1 menghuo_hd.portpak!"
    assert set(pak_entries.keys()) == {15, 33, 38, 39, 42, 2121, 2122, 2125}
    print(f"[6/6] Writing & verifying {args.out_pak.name} ({len(pak_entries)} entries)...")
    args.out_pak.parent.mkdir(parents=True, exist_ok=True)
    write_portpak(args.out_pak, pak_entries, use_lz4=False, stock_count=PC_EN_ENTRY_COUNT)
    assert verify_portpak(args.out_pak, stock_count=PC_EN_ENTRY_COUNT) == len(pak_entries)
    pak_sha = hashlib.sha256(args.out_pak.read_bytes()).hexdigest()

    manifest = {
        "schema": "sm5mod_menghuo_en_v2",
        "out_pak": str(args.out_pak),
        "out_pak_bytes": args.out_pak.stat().st_size,
        "out_pak_sha256": pak_sha,
        "total_entries": len(pak_entries),
        "entry_count": len(pak_entries),
        "entry_ids": sorted(pak_entries.keys()),
        "battle_se_bank67_en": se_info,
        "message_e": msg_info,
        "menghuo_voices_en": voi_info,
        "dictionary_e_bin": dict_bin_info,
        "charasel_e": csel_info,
        "dictionary_e_lzp": dict_lzp_info,
        "ranking_e": rank_info,
        "chara41_e": ch41_info,
        "station_tex41": tex41_info,
        "elapsed_seconds": round(time.perf_counter() - t0, 2),
    }
    args.manifest.parent.mkdir(parents=True, exist_ok=True)
    args.manifest.write_text(json.dumps(manifest, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    print(
        f"  OK: {args.out_pak.name} ({args.out_pak.stat().st_size / (1024 * 1024):.2f} MiB, "
        f"{len(pak_entries)} entries, sha256={pak_sha[:16]}...)"
    )

    # Single-owner handoff A: update ui_en.portpak via build_ui_en.py --station-tex41 (preserving --camp-tex45!)
    if not args.skip_ui_update:
        print(f"[MH-EN] Updating ui_en.portpak via build_ui_en.py --station-tex41 {args.out_tex41}...")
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
            "--station-tex41", str(args.out_tex41),
        ]
        camp_tex45 = args.camp_tex45
        if camp_tex45 is not None and not camp_tex45.exists():
            raise FileNotFoundError(f"Missing --camp-tex45 file: {camp_tex45}")
        if args.no_camp_tex45:
            ui_cmd.append("--no-camp-tex45")
        elif camp_tex45 is not None:
            ui_cmd.extend(["--camp-tex45", str(camp_tex45)])
        elif args.ui_out_pak is None:
            default_camp45 = DEFAULT_WORK_DIR / "en_camp_tex45.bin"
            if default_camp45.exists():
                ui_cmd.extend(["--camp-tex45", str(default_camp45)])
                print(f"  [MH-EN] Preserving Phase 9E --camp-tex45 {default_camp45}")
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
        if args.ui_out_pak is not None:
            ui_cmd.extend(["--out-pak", str(args.ui_out_pak)])
            ui_mf_out = args.ui_manifest if args.ui_manifest is not None else args.ui_out_pak.with_name(f"{args.ui_out_pak.stem}_manifest.json")
            ui_cmd.extend(["--manifest", str(ui_mf_out)])
        elif args.ui_manifest is not None:
            ui_cmd.extend(["--manifest", str(args.ui_manifest)])
        r = subprocess.run(ui_cmd)
        if r.returncode != 0:
            raise RuntimeError(f"build_ui_en.py --station-tex41 failed (rc={r.returncode})")

    # Single-owner handoff B: update scenarios_en.portpak (EN[3] voiceidx) & voice_ext.bin (4016..4653)
    if not args.skip_scen_update:
        assert psp_for_scen is not None
        print(f"[MH-EN] Updating scenarios_en.portpak & voice_ext.bin via build_scenarios_en.py --append-voices...")
        sc_cmd = [
            sys.executable,
            str(SCRIPT_DIR / "build_scenarios_en.py"),
            "--pc-dir", str(args.pc_dir),
            "--ps2-dir", str(args.ps2_dir),
            "--psp-dir", str(psp_for_scen),
            "--ffmpeg", str(args.ffmpeg),
            "--quality", str(args.quality),
            "--workers", str(args.workers),
            "--skip-voice",
            "--append-voices", str(args.out_voices),
        ]
        if args.scen_out_pak is not None:
            sc_cmd.extend(["--out-pak", str(args.scen_out_pak)])
            sc_mf_out = args.scen_manifest if args.scen_manifest is not None else args.scen_out_pak.with_name(f"{args.scen_out_pak.stem}_manifest.json")
            sc_voi_out = args.scen_out_voice if args.scen_out_voice is not None else args.scen_out_pak.with_name("voice_ext.bin")
            sc_cmd.extend(["--out-voice", str(sc_voi_out), "--manifest", str(sc_mf_out)])
        else:
            if args.scen_out_voice is not None:
                sc_cmd.extend(["--out-voice", str(args.scen_out_voice)])
            if args.scen_manifest is not None:
                sc_cmd.extend(["--manifest", str(args.scen_manifest)])
        r = subprocess.run(sc_cmd)
        if r.returncode != 0:
            raise RuntimeError(f"build_scenarios_en.py --append-voices failed (rc={r.returncode})")

    print(f"\nALL LAYER 2 EN MENG HUO ASSETS BUILT & VERIFIED in {round(time.perf_counter() - t0, 2)}s!")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
