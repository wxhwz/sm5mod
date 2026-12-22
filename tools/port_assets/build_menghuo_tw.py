#!/usr/bin/env python3
"""
build_menghuo_tw.py - Layer 2 TW Meng Huo (cid=41) Offline Builder (_sm5mod/packs_tw/menghuo_tw.portpak)

Builds self-contained Traditional Chinese Meng Huo assets under _sm5mod/packs_tw/
(100% symmetric with build_menghuo_en.py; 0 _portmod dependency; consumes lossless work/shared_art/):

  1. packs_tw/menghuo_tw.portpak (8 entries, exact TW LINKDATA_T IDs; #17 skill_tree lives in Layer 1!):
     - TW[14]  common/message_t.bin   : +Group 47 Meng Huo 51 official PSP lines -> @04601..@04651
     - TW[32]  ui/charasel_t.lzp      : 10 tex (stock 0..8 verbatim + lossless shared_art/mh_charasel_t9.bin)
     - TW[37]  ui/dictionary_t.bin    : Official PSP1[51] validated (DICH=145, DICC=331, DICB=24,
                                        DICW=55, DICT=155, MAP=175, 0 broken links, 0 missing Big5)
     - TW[38]  ui/dictionary_t.lzp    : 32 tex (stock 0..29 verbatim + lossless shared_art/mh_dict_t30/31.bin)
     - TW[41]  ui/ranking_t.lzp       : 3 tex (stock 0..1 verbatim + lossless shared_art/mh_rank_t2.bin)
     - VID 2121 / 2122                : PS3 CHT Bank 88 official JP battle shouts (15 waves @ 48 kHz)
     - VID 2125 chara41_t.lzp         : SINGLE-ENCODE DXT5 from lossless shared_art/mh_chara41_t0.png
                                        (TW green/orange/blue stone pillar cards) + lossless mh_chara41_t1.bin
                                        + synthesized native-style TW 「孟 獲」 charcoal dry-brush + white glow
                                        defeated calligraphy at (0, 1440, 656, 224) from PSP1[49][238] cell 41!
  2. work/tw_station_tex37.bin (1024x512 DXT5):
     - Loads lossless work/shared_art/mh_station_art.rgba (regions 0/1/3 pre-built), composites 4x AI-SR
       official PSP1[49][238] cell 41 「孟獲」 nameplate into (0, 256, 512, 176), encodes ONCE to DXT5,
       and invokes single-owner build_ui_tw.py --station-tex37 (unless --skip-ui-update).
  3. work/tw_mh_voices_53.bin (53 sequential 16B-aligned JP KOVS clips, 4601..4653):
     - Two-stage transcode from PSP Special LINKVOI00 ATRAC3+ -> 48kHz s16le PCM -> Ogg -> KOVS,
       and invokes build_scenarios_tw.py --skip-voice --append-voices (unless --skip-scen-update).
"""

from __future__ import annotations

import argparse
import concurrent.futures
import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import time
from typing import Dict, List, Optional, Tuple

import numpy as np
from PIL import Image, ImageFilter

SCRIPT_DIR = Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

try:
    from .common_constants import (
        DEFAULT_AI_PYTHON,
        DEFAULT_AI_UI_MODEL,
        DEFAULT_FFMPEG,
        DEFAULT_PACKS_TW_DIR,
        DEFAULT_PC_TW_DIR,
        DEFAULT_PS2_TW_DIR,
        DEFAULT_PS3_TW_DIR,
        DEFAULT_PSP_TW_DIR,
        DEFAULT_SHARED_ART_DIR,
        DEFAULT_TEXCONV,
        DEFAULT_WORK_DIR,
        DICT_SP_BATTLES,
        MENGHUO_PC_VOICE_BASE,
        MENGHUO_PS3_SE_BANK,
        MENGHUO_PSP_TO_PC_VOICE,
        MENGHUO_PSP_VOICE_IDS,
        PC_TW_ENTRY_COUNT,
        PS3_TW_ENTRY_COUNT,
        SHARED_ART_MH_CHARA41_T0,
        SHARED_ART_MH_CHARA41_T1,
        SHARED_ART_MH_CHARASEL_T9,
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
        Ps3LinkArchive,
        PspCanonicalArchive,
        ai_upscale_rgba_tiled_dict,
        blit_rgba,
        build_gt1g_pc,
        crop_rgba,
        decode_psp_tex_8bpp,
        extract_gt1g_textures,
        gt1g_tex_info,
        load_valid_big5_info,
        lzp2_compress,
        make_dds_dxt,
        make_pc_tex_hdr,
        open_ps3_linkdata_canonical,
        open_psp_sm4l_optional,
        parse_str_table,
        reassemble_koei_container,
        rebuild_str_table,
        save_rgba_png,
        texconv_decode_to_rgba,
        texconv_encode_dxt,
        verify_portpak,
        write_portpak,
        wrap_kovs,
    )
    from .build_common_audio_sfx import (
        extract_pc_bank_raw,
        get_ps3_prog_wave,
        parse_ps3_bank,
    )
    from .build_scenarios_tw import (
        _parse_sequential_kovs_stream,
        tokenize_big5_str,
        wrap_big5_two_lines,
    )
except ImportError:
    from common_constants import (
        DEFAULT_AI_PYTHON,
        DEFAULT_AI_UI_MODEL,
        DEFAULT_FFMPEG,
        DEFAULT_PACKS_TW_DIR,
        DEFAULT_PC_TW_DIR,
        DEFAULT_PS2_TW_DIR,
        DEFAULT_PS3_TW_DIR,
        DEFAULT_PSP_TW_DIR,
        DEFAULT_SHARED_ART_DIR,
        DEFAULT_TEXCONV,
        DEFAULT_WORK_DIR,
        DICT_SP_BATTLES,
        MENGHUO_PC_VOICE_BASE,
        MENGHUO_PS3_SE_BANK,
        MENGHUO_PSP_TO_PC_VOICE,
        MENGHUO_PSP_VOICE_IDS,
        PC_TW_ENTRY_COUNT,
        PS3_TW_ENTRY_COUNT,
        SHARED_ART_MH_CHARA41_T0,
        SHARED_ART_MH_CHARA41_T1,
        SHARED_ART_MH_CHARASEL_T9,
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
    from common_readers import (
        PcLinkArchive,
        Ps3LinkArchive,
        PspCanonicalArchive,
        ai_upscale_rgba_tiled_dict,
        blit_rgba,
        build_gt1g_pc,
        crop_rgba,
        decode_psp_tex_8bpp,
        extract_gt1g_textures,
        gt1g_tex_info,
        load_valid_big5_info,
        lzp2_compress,
        make_dds_dxt,
        make_pc_tex_hdr,
        open_ps3_linkdata_canonical,
        open_psp_sm4l_optional,
        parse_str_table,
        reassemble_koei_container,
        rebuild_str_table,
        save_rgba_png,
        texconv_decode_to_rgba,
        texconv_encode_dxt,
        verify_portpak,
        write_portpak,
        wrap_kovs,
    )
    from build_common_audio_sfx import (
        extract_pc_bank_raw,
        get_ps3_prog_wave,
        parse_ps3_bank,
    )
    from build_scenarios_tw import (
        _parse_sequential_kovs_stream,
        tokenize_big5_str,
        wrap_big5_two_lines,
    )


DEFAULT_OUT_PAK = DEFAULT_PACKS_TW_DIR / "menghuo_tw.portpak"
DEFAULT_MANIFEST = DEFAULT_PACKS_TW_DIR / "menghuo_tw_manifest.json"
DEFAULT_OUT_TEX37 = DEFAULT_WORK_DIR / "tw_station_tex37.bin"
DEFAULT_OUT_VOICES = DEFAULT_WORK_DIR / "tw_mh_voices_53.bin"
DEFAULT_AI_CACHE = DEFAULT_WORK_DIR / "cache" / "tw_menghuo"

# Exact TW LINKDATA_T stock IDs
TW_VID_SEIDX = 1
TW_VID_SEBIN = 2
TW_VID_MESSAGE_BIN = 14
TW_VID_CHARASEL_LZP = 32
TW_VID_DICT_BIN = 37
TW_VID_DICT_LZP = 38
TW_VID_RANKING_LZP = 41
TW_VID_CHARA_DONGZHUO = 113 + 35  # Stock cid=35 Dong Zhuo (reference for visual compare)


# ============================================================================
# 1. PS3 CHT Bank 88 -> PC Virtual SE Bank 67 (VID 2121 / 2122)
# ============================================================================

def _resample_pcm_s16_mono(pcm_s16: List[int], src_sr: int, dst_sr: int, ffmpeg_bin: Path) -> bytes:
    raw_in = struct.pack(f"<{len(pcm_s16)}h", *pcm_s16)
    if src_sr == dst_sr:
        return raw_in
    cmd = [
        str(ffmpeg_bin), "-hide_banner", "-loglevel", "error",
        "-f", "s16le", "-ar", str(src_sr), "-ac", "1", "-i", "pipe:0",
        "-ar", str(dst_sr), "-ac", "1", "-f", "s16le", "-acodec", "pcm_s16le", "pipe:1",
    ]
    proc = subprocess.run(cmd, input=raw_in, capture_output=True)
    if proc.returncode != 0 or len(proc.stdout) < 64:
        raise RuntimeError(f"ffmpeg PCM resample failed: {proc.stderr.decode('utf-8', 'replace')}")
    return proc.stdout


def build_menghuo_se_bank_tw(
    pc_arc: PcLinkArchive, ps3_arc: Ps3LinkArchive, ffmpeg_bin: Path
) -> Tuple[bytes, bytes, dict]:
    """Convert PS3 Empires CHT SE Bank 88 (Meng Huo JP shouts) -> PC Virtual SE Bank 67."""
    pc_seidx = pc_arc.read_entry(TW_VID_SEIDX, decompress=False)
    pc_sebin = pc_arc.read_entry(TW_VID_SEBIN, decompress=False)
    ps3_seidx = ps3_arc.read_entry(1, decompress=False)
    ps3_sebin = ps3_arc.read_entry(2, decompress=False)

    tmpl_hb, _ = extract_pc_bank_raw(pc_seidx, pc_sebin, 13)
    cnt = struct.unpack_from("<H", tmpl_hb, 14)[0]
    if cnt != 15 or len(tmpl_hb) != 680:
        raise ValueError(f"Unexpected PC Bank 13 template: cnt={cnt}, len={len(tmpl_hb)}")

    # Golden verify PS3 Bank 87 == PC Bank 53 (Yueying)
    ps3_b87 = parse_ps3_bank(ps3_seidx, ps3_sebin, 87)
    pc_b53_hb, _ = extract_pc_bank_raw(pc_seidx, pc_sebin, 53)
    pc_b53_offs = struct.unpack_from("<15I", pc_b53_hb, 20)
    err_87 = 0.0
    for i in range(15):
        sr_f, _, _, _, nsam = struct.unpack_from("<IHHII", pc_b53_hb, 12 + pc_b53_offs[i] + 4)
        pc_dur = nsam / (sr_f & 0x07FFFFFF)
        vsr, _mb, pcm = get_ps3_prog_wave(ps3_b87, i)
        ps3_dur = len(pcm) / vsr if vsr else 0.0
        err_87 += abs(pc_dur - ps3_dur)
    if err_87 / 15.0 >= 0.015:
        raise RuntimeError(f"PS3 CHT Bank 87 != Yueying (avg_dur_err={err_87 / 15.0:.4f}s)")

    ps3_mh = parse_ps3_bank(ps3_seidx, ps3_sebin, MENGHUO_PS3_SE_BANK)
    out_hb = bytearray(tmpl_hb)
    offs = struct.unpack_from(f"<{cnt}I", out_hb, 20)
    pcm_chunks = bytearray()
    wave_info = []

    for i in range(cnt):
        vsr, ps3_mb, pcm_s16 = get_ps3_prog_wave(ps3_mh, i)
        if not pcm_s16 or vsr == 0:
            raise ValueError(f"PS3 CHT Bank {MENGHUO_PS3_SE_BANK} wave[{i}] is empty!")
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
            out_hb, wb,
            sr_f, 2, 1, 0, nsam_48k, doff, len(pcm_48k), 0, 0, 0, -214, 4096, 0,
        )
        wave_info.append({"idx": i, "src_sr": vsr, "ps3_mb": ps3_mb, "dur_sec": round(nsam_48k / 48000.0, 3)})

    while len(pcm_chunks) & 0xF:
        pcm_chunks.append(0)
    db_payload_sz = len(pcm_chunks)
    out_db = struct.pack("<4s4sI", b"_DBW", b"0000", 12 + db_payload_sz) + bytes(pcm_chunks)
    struct.pack_into("<I", out_hb, 16, db_payload_sz)
    return bytes(out_hb), out_db, {
        "ps3_bank": MENGHUO_PS3_SE_BANK,
        "golden_avg_err_sec": round(err_87 / 15.0, 5),
        "wave_count": cnt,
        "hbw_bytes": len(out_hb),
        "dbw_bytes": len(out_db),
        "waves": wave_info,
    }


# ============================================================================
# 2. TW[14] message_t.bin + 53 PSP LINKVOI00 JP Voices -> work/tw_mh_voices_53.bin
# ============================================================================

def transcode_psp_atrac3p_to_kovs(wav_bytes: bytes, ffmpeg_bin: Path, quality: float) -> bytes:
    """Two-stage transcode (PSP ATRAC3+ -> 48kHz mono s16le PCM -> Ogg -> KOVS) for exact granule_position."""
    p1 = subprocess.run(
        [
            str(ffmpeg_bin), "-hide_banner", "-loglevel", "error",
            "-i", "pipe:0", "-ar", "48000", "-ac", "1", "-f", "s16le", "-acodec", "pcm_s16le", "pipe:1",
        ],
        input=wav_bytes, capture_output=True,
    )
    if p1.returncode != 0 or len(p1.stdout) < 960:
        raise RuntimeError(f"ffmpeg PSP ATRAC3+->PCM failed: {p1.stderr.decode('utf-8', 'replace')}")
    p2 = subprocess.run(
        [
            str(ffmpeg_bin), "-hide_banner", "-loglevel", "error",
            "-f", "s16le", "-ar", "48000", "-ac", "1", "-i", "pipe:0",
            "-c:a", "libvorbis", "-q:a", str(quality), "-f", "ogg", "pipe:1",
        ],
        input=p1.stdout, capture_output=True,
    )
    if p2.returncode != 0 or not p2.stdout.startswith(b"OggS"):
        raise RuntimeError(f"ffmpeg PCM->OGG failed: {p2.stderr.decode('utf-8', 'replace')}")
    return wrap_kovs(p2.stdout, loop_sample=0)


def build_message_t_and_voices_tw(
    pc_arc: PcLinkArchive,
    psp_arc: PspCanonicalArchive,
    valid_big5: set[int],
    out_voices_path: Path,
    ffmpeg_bin: Path,
    quality: float,
    workers: int,
    skip_voices: bool = False,
) -> Tuple[bytes, dict, dict]:
    """Append Group 47 Meng Huo lines to TW[14] message_t.bin & build 53 PSP JP KOVS voices."""
    pc_msg = pc_arc.read_entry(TW_VID_MESSAGE_BIN, decompress=False)
    psp_msg = psp_arc.read_named("message")

    pc_cnt = struct.unpack_from("<I", pc_msg, 0)[0]
    if pc_cnt != 6:
        raise ValueError(f"Expected 6 sub-blocks in TW[14] message_t.bin, got {pc_cnt}")

    new_subs: List[bytes] = []
    remapped_voices: List[int] = []
    sub_counts: Dict[int, int] = {}
    missing_big5: set[int] = set()

    for si in range(pc_cnt):
        co, cs = struct.unpack_from("<2I", pc_msg, 4 + si * 8)
        pc_sub = pc_msg[co : co + cs]
        if si not in (3, 4, 5):
            new_subs.append(pc_sub)
            continue

        po, ps = struct.unpack_from("<2I", psp_msg, 4 + si * 8)
        pc_strs = parse_str_table(pc_sub)
        psp_strs = parse_str_table(psp_msg[po : po + ps])
        stride = 30 if si == 3 else 42
        if len(pc_strs) != 47 * stride or len(psp_strs) != 48 * stride:
            raise ValueError(f"Unexpected message_t sub[{si}] counts: PC={len(pc_strs)}, PSP={len(psp_strs)}")

        mh_strs: List[bytes] = []
        non_empty = 0
        for raw_s in psp_strs[41 * stride : 42 * stride]:
            if not raw_s:
                mh_strs.append(b"")
                continue
            non_empty += 1
            toks = tokenize_big5_str(raw_s)
            out_b = bytearray()
            for kind, rb, txt, _w in toks:
                if kind == "voice":
                    psp_v = int(txt[1:])
                    if psp_v not in MENGHUO_PSP_TO_PC_VOICE:
                        raise ValueError(f"Unexpected Meng Huo PSP voice tag @{psp_v:05d} in sub[{si}]")
                    pc_v = MENGHUO_PSP_TO_PC_VOICE[psp_v]
                    remapped_voices.append(pc_v)
                    out_b.extend(f"@{pc_v:05d}".encode("ascii"))
                else:
                    if kind == "big5":
                        code = (rb[0] << 8) | rb[1]
                        if code not in valid_big5:
                            missing_big5.add(code)
                    out_b.extend(rb)
            wrapped_s, _did, _mw = wrap_big5_two_lines(
                bytes(out_b),
                wrap_threshold=22.0,
                max_line=22.0,
                expand_pct_s=False,
                sentence_break_min_w=20.0,
            )
            mh_strs.append(wrapped_s)
        new_subs.append(rebuild_str_table(pc_strs + mh_strs))
        sub_counts[si] = non_empty

    if missing_big5:
        raise ValueError(f"Missing Big5 glyphs in TW[14] Meng Huo lines: {[hex(c) for c in sorted(missing_big5)]}")
    if sorted(remapped_voices) != list(range(MENGHUO_PC_VOICE_BASE, MENGHUO_PC_VOICE_BASE + 51)):
        raise ValueError(f"Expected 51 contiguous remapped voices 4601..4651, got {len(remapped_voices)}")
    out_msg = reassemble_koei_container(new_subs)

    # Transcode 53 PSP Meng Huo JP voices (51 dialogue 4601..4651 + 2 shouts 4652..4653)
    if skip_voices and out_voices_path.exists():
        stream_bytes = out_voices_path.read_bytes()
        clips = _parse_sequential_kovs_stream(stream_bytes, MENGHUO_PC_VOICE_BASE, str(out_voices_path))
        if len(clips) != len(MENGHUO_PSP_VOICE_IDS):
            raise ValueError(
                f"Existing {out_voices_path.name} has {len(clips)} KOVS clips != expected {len(MENGHUO_PSP_VOICE_IDS)}"
            )
        voi_info = {
            "path": str(out_voices_path),
            "clip_count": len(clips),
            "stream_bytes": len(stream_bytes),
            "sha256": hashlib.sha256(stream_bytes).hexdigest(),
            "reused": True,
        }
    else:
        psp_voi = psp_arc.open_voice_archive()
        raw_items: List[Tuple[int, bytes]] = []
        for i, psp_vid in enumerate(MENGHUO_PSP_VOICE_IDS):
            wav, _meta = psp_voi.read_entry(psp_vid, decompress=False)
            raw_items.append((MENGHUO_PC_VOICE_BASE + i, wav))

        t0 = time.perf_counter()
        kovs_map: Dict[int, bytes] = {}

        def _job(item: Tuple[int, bytes]) -> Tuple[int, bytes]:
            pc_vid, wav = item
            return pc_vid, transcode_psp_atrac3p_to_kovs(wav, ffmpeg_bin, quality)

        with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, workers)) as ex:
            for pc_vid, kbytes in ex.map(_job, raw_items):
                kovs_map[pc_vid] = kbytes

        buf = bytearray()
        for i in range(len(MENGHUO_PSP_VOICE_IDS)):
            kb = kovs_map[MENGHUO_PC_VOICE_BASE + i]
            buf.extend(kb)
            pad = (-len(buf)) & 0xF
            if pad:
                buf.extend(b"\x00" * pad)

        out_voices_path.parent.mkdir(parents=True, exist_ok=True)
        tmp_v = out_voices_path.with_suffix(out_voices_path.suffix + ".tmp")
        tmp_v.write_bytes(bytes(buf))
        os.replace(tmp_v, out_voices_path)
        voi_info = {
            "path": str(out_voices_path),
            "clip_count": len(MENGHUO_PSP_VOICE_IDS),
            "stream_bytes": len(buf),
            "sha256": hashlib.sha256(buf).hexdigest(),
            "transcode_seconds": round(time.perf_counter() - t0, 2),
            "reused": False,
        }

    msg_info = {
        "bytes": len(out_msg),
        "mh_lines_per_sub": sub_counts,
        "remapped_voice_range": [min(remapped_voices), max(remapped_voices)],
        "total_mh_voiced_lines": len(remapped_voices),
    }
    return out_msg, msg_info, voi_info


# ============================================================================
# 3. TW[37] dictionary_t.bin (Official PSP1[51] Strict Validation)
# ============================================================================

def build_dictionary_bin_tw(psp_arc: PspCanonicalArchive, valid_big5: set[int]) -> Tuple[bytes, dict]:
    psp51 = psp_arc.read_named("dictionary")
    offs = struct.unpack_from("<6I", psp51, 0)
    tags = [psp51[offs[i] : offs[i] + 4] for i in range(5)]
    counts = [struct.unpack_from("<I", psp51, offs[i] + 4)[0] for i in range(5)]
    if tags != [b"DICH", b"DICC", b"DICB", b"DICW", b"DICT"]:
        raise ValueError(f"Unexpected PSP1[51] sub-table tags: {tags}")
    if counts != [145, 331, 24, 55, 155]:
        raise ValueError(f"Unexpected PSP1[51] sub-table counts: {counts}")

    so5 = offs[5]
    tbl5 = so5 + struct.unpack_from("<I", psp51, so5 + 4)[0]
    map_cnt = struct.unpack_from("<I", psp51, tbl5)[0]
    if map_cnt != 175:
        raise ValueError(f"Unexpected PSP1[51] map pin count {map_cnt} != 175")

    # Verify Meng Huo at DICC[14]
    so1 = offs[1]
    o0, o1 = struct.unpack_from("<2I", psp51, so1 + 16 + 14 * 20)
    mh_name = psp51[so1 + o1 : psp51.find(b"\x00", so1 + o1)].decode("cp950")
    mh_meta = struct.unpack_from("<4B", psp51, so1 + o0 + 84)
    if mh_name != "孟獲" or mh_meta != (41, 2, 3, 152):
        raise ValueError(f"Unexpected DICC[14]: name={mh_name!r}, meta={mh_meta}")

    # Verify 5 Special battles in DICB
    so2 = offs[2]
    for dicb_idx, exp_b80, exp_name, _ in DICT_SP_BATTLES:
        bo0, bo1 = struct.unpack_from("<2I", psp51, so2 + 16 + dicb_idx * 20)
        bnm = psp51[so2 + bo1 : psp51.find(b"\x00", so2 + bo1)].decode("cp950")
        b80 = psp51[so2 + bo0 + 80]
        b81 = psp51[so2 + bo0 + 81]
        if bnm != exp_name or b80 != exp_b80 or not (170 <= b81 < map_cnt):
            raise ValueError(f"Unexpected DICB[{dicb_idx}]: {bnm!r} b80={b80} b81={b81}")

    # Verify 0 broken hyperlinks
    for sub_i, stride, max_links in [(0, 16, 20), (1, 20, 20), (2, 20, 20), (3, 20, 20), (4, 12, 10)]:
        so = offs[sub_i]
        for idx in range(counts[sub_i]):
            ho = struct.unpack_from("<I", psp51, so + 16 + idx * stride)[0]
            for k in range(max_links):
                lt, lidx = struct.unpack_from("<HH", psp51, so + ho + k * 4)
                if lt == 5:
                    break
                if lt not in (1, 2, 3) or lidx >= counts[lt]:
                    raise ValueError(f"Invalid hyperlink in sub[{sub_i}][{idx}][{k}]: ({lt}, {lidx})")

    # Verify 0 missing Big5 glyphs
    missing: Dict[int, str] = {}

    def _check_big5(raw: bytes) -> None:
        i = 0
        n = len(raw)
        while i < n:
            c = raw[i]
            if c == 0x1B:
                i += 3 if (i + 1 < n and raw[i + 1] in (ord("C"), ord("P"))) else 2
            elif 0x81 <= c <= 0xFE and i + 1 < n:
                code = (c << 8) | raw[i + 1]
                if code not in valid_big5:
                    missing[code] = raw[i : i + 2].decode("cp950", errors="replace")
                i += 2
            else:
                i += 1

    for sub_i, stride, fields in [(0, 16, (1, 2)), (1, 20, (1, 3)), (2, 20, (1, 3)), (3, 20, (1, 3)), (4, 12, (0, 1))]:
        so = offs[sub_i]
        for idx in range(counts[sub_i]):
            vals = struct.unpack_from(f"<{stride // 4}I", psp51, so + 16 + idx * stride)
            for sf in fields:
                pos = so + vals[sf]
                _check_big5(psp51[pos : psp51.find(b"\x00", pos)])
    for idx in range(map_cnt):
        rel = struct.unpack_from("<I", psp51, tbl5 + 4 + idx * 4)[0]
        pos = tbl5 + rel
        _check_big5(psp51[pos : psp51.find(b"\x00", pos)])

    if missing:
        raise ValueError(
            "Missing Big5 glyphs in TW[37] dictionary_t.bin: "
            + ", ".join(f"0x{k:04X}({v})" for k, v in sorted(missing.items()))
        )

    return psp51, {
        "bytes": len(psp51),
        "dich": counts[0], "dicc": counts[1], "dicb": counts[2], "dicw": counts[3], "dict": counts[4],
        "map_pins": map_cnt, "menghuo_dicc_idx": 14, "missing_big5": 0,
    }


# ============================================================================
# 4. PSP1[49][238] Cell 41 '孟獲' Calligraphy Extraction & Dual Usage:
#    - work/tw_station_tex37.bin (olive-gold nameplate over shared_art/mh_station_art.rgba)
#    - VID 2125 chara41_t.lzp (native-style TW charcoal dry-brush + white glow 「孟 獲」)
# ============================================================================

def _extract_psp_menghuo_calligraphy_cell(psp_arc: PspCanonicalArchive) -> Tuple[int, int, bytearray]:
    blob = psp_arc.read_named("calligraphy")
    cnt = struct.unpack_from("<I", blob, 0)[0]
    if cnt <= 238:
        raise ValueError(f"Unexpected PSP LINKDATA01_T[49] sub-count {cnt}")
    off_238 = struct.unpack_from("<I", blob, 4 + 238 * 4)[0]
    w, h, sheet = decode_psp_tex_8bpp(blob, off_238)
    if (w, h) != (384, 440):
        raise ValueError(f"Unexpected PSP nameplate atlas size {w}x{h}")
    return 96, 40, crop_rgba(sheet, w, 96, 400, 96, 40)


def _compose_menghuo_station_nameplate_512x176(
    ups_rgb: bytearray, ups_alp: bytearray, uw: int, uh: int
) -> bytearray:
    rgb_arr = np.frombuffer(ups_rgb, dtype=np.uint8).reshape(uh, uw, 4)
    alp_arr = np.frombuffer(ups_alp, dtype=np.uint8).reshape(uh, uw, 4)[:, :, 0]
    merged = np.empty((uh, uw, 4), dtype=np.uint8)
    merged[:, :, :3] = rgb_arr[:, :, :3]
    merged[:, :, 3] = alp_arr

    ys, xs = np.where(alp_arr > 20)
    if len(xs) == 0:
        raise RuntimeError("Empty Meng Huo calligraphy nameplate after AI upscale!")
    min_x, max_x = int(xs.min()), int(xs.max())
    min_y, max_y = int(ys.min()), int(ys.max())

    cx0 = max(0, min_x - 4)
    cy0 = max(0, min_y - 4)
    cx1 = min(uw, max_x + 5)
    cy1 = min(uh, max_y + 5)
    cw, ch = cx1 - cx0, cy1 - cy0
    cropped = bytearray(merged[cy0:cy1, cx0:cx1, :].copy().tobytes())

    dx = max(0, min(512 - cw, 36 - (min_x - cx0)))
    dy = max(0, min(176 - ch, 164 - (max_y - cy0)))
    plate = bytearray(512 * 176 * 4)
    blit_rgba(plate, 512, 176, cropped, cw, ch, dx, dy)
    return plate


def synthesize_tw_menghuo_killed_656x224(
    ups_rgb: bytearray, ups_alp: bytearray, uw: int, uh: int
) -> Tuple[bytes, dict]:
    """Synthesize authentic 2x HD (656x224) TW StageEnd defeated calligraphy 「孟 獲」
    from AI-4x upscaled official PSP LINKDATA01_T[49][238] cell 41.

    Empirically calibrated against stock TW PC cid=16 呂布 & cid=35 董卓 (1x 328x112 -> 2x 656x224):
      - Dark charcoal ink bbox: w ~354..358 px, h ~144..148 px, cx ≈ 328, cy ≈ 120
      - 2-character horizontal spacing: gap ~74..82 px between 「孟」 and 「獲」
      - Pure achromatic vertical ink gradient: top RGB(86) -> mid RGB(60) -> bottom RGB(12),
        with subtle deterministic dry-brush speckle texture
      - Pure-white outer glow halo extending ~14..18 px around strokes (matching stock a>16 bbox
        w ~386..406 px, h ~174..188 px, cx ≈ 328, cy ≈ 120, max_chroma <= 8)
    """
    rgb_arr = np.frombuffer(ups_rgb, dtype=np.uint8).reshape(uh, uw, 4)[:, :, :3].astype(np.float32)
    alp_arr = np.frombuffer(ups_alp, dtype=np.uint8).reshape(uh, uw, 4)[:, :, 0].astype(np.float32)

    # 1. Isolate solid calligraphy ink interior from PSP olive-gold nameplate:
    #    - Olive-gold top (low B ~20) AND dark-brown bottom (low RGB ~10) both have min(R,G,B) < 120 and alpha > 230.
    #    - White bevel border has min(R,G,B) > 180; outer gray drop shadow has alpha < 175.
    #    - Morphological opening (MinFilter 5 -> MaxFilter 5 at 4x) cleanly strips the 1-2px dark shadow fringe
    #      outside the white bevel without touching any brush stroke.
    mn_rgb = np.min(rgb_arr, axis=2)
    not_white_bevel = np.clip((185.0 - mn_rgb) / (185.0 - 115.0), 0.0, 1.0)
    is_opaque_core = np.clip((alp_arr - 185.0) / (240.0 - 185.0), 0.0, 1.0)
    raw_fg = np.clip(not_white_bevel * is_opaque_core, 0.0, 1.0)
    raw_u8 = np.clip(raw_fg * 255.0 + 0.5, 0, 255).astype(np.uint8)
    opened = Image.fromarray(raw_u8, "L").filter(ImageFilter.MinFilter(size=5)).filter(ImageFilter.MaxFilter(size=5))
    # Dilate opened core slightly (size=3) and intersect with raw_fg to preserve original smooth anti-aliased edges
    keep_zone = np.array(opened.filter(ImageFilter.MaxFilter(size=3)), dtype=np.float32) / 255.0
    fg_mask = raw_fg * np.clip(keep_zone * 2.0, 0.0, 1.0)

    ys, xs = np.where(fg_mask > 0.25)
    if len(xs) == 0:
        raise RuntimeError("Failed extracting foreground glyph mask from PSP Meng Huo calligraphy!")
    x_min, x_max = int(xs.min()), int(xs.max())
    y_min, y_max = int(ys.min()), int(ys.max())

    # 2. Split 「孟」 (left) and 「獲」 (right) at the column-projection minimum in the central band
    col_proj = fg_mask[y_min : y_max + 1, :].sum(axis=0)
    s_lo = x_min + int((x_max - x_min) * 0.42)
    s_hi = x_min + int((x_max - x_min) * 0.64)
    split_x = s_lo + int(np.argmin(col_proj[s_lo : s_hi + 1]))

    def _crop_glyph_mask(x0: int, x1: int) -> np.ndarray:
        sub = fg_mask[:, x0:x1]
        gys, gxs = np.where(sub > 0.12)
        if len(gxs) == 0:
            raise RuntimeError(f"Empty half glyph in x=[{x0}..{x1}]")
        pad = 3
        r0 = max(0, int(gys.min()) - pad)
        r1 = min(uh, int(gys.max()) + pad + 1)
        c0 = max(0, int(gxs.min()) - pad)
        c1 = min(sub.shape[1], int(gxs.max()) + pad + 1)
        return sub[r0:r1, c0:c1]

    m_meng = _crop_glyph_mask(max(0, x_min - 4), split_x)
    m_huo = _crop_glyph_mask(split_x, min(uw, x_max + 5))

    # 3. Scale 「孟」 and 「獲」 independently to match stock 2-char calligraphy proportions (~144 px tall)
    def _resize_mask(m: np.ndarray, target_h: float, aspect_mult: float) -> np.ndarray:
        sy = target_h / float(m.shape[0])
        sx = sy * aspect_mult
        nh = max(16, int(round(m.shape[0] * sy)))
        nw = max(16, int(round(m.shape[1] * sx)))
        if nw > 158:
            scale_down = 158.0 / float(nw)
            nw = 158
            nh = max(16, int(round(nh * scale_down)))
        im = Image.fromarray(np.clip(m * 255.0 + 0.5, 0, 255).astype(np.uint8), "L")
        im_r = im.resize((nw, nh), Image.Resampling.LANCZOS)
        return np.array(im_r, dtype=np.float32) / 255.0

    # Match stock TW 2-char proportions (DongZhuo/LuBu: ~142..146px tall, ~136..152px wide per char)
    g1 = _resize_mask(m_meng, 144.0, 1.00)
    g2 = _resize_mask(m_huo, 142.0, 0.96)

    # 4. Arrange 「孟」 and 「獲」 onto 656x224 canvas centered at (cx=328, cy=119) with stock gap (~76 px)
    canvas_w, canvas_h = 656, 224
    char_gap = 74
    total_w = g1.shape[1] + char_gap + g2.shape[1]
    if total_w > 368:
        char_gap = max(56, 368 - (g1.shape[1] + g2.shape[1]))
        total_w = g1.shape[1] + char_gap + g2.shape[1]

    x_start = int(round((canvas_w - total_w) * 0.5))
    cy_target = 119
    ink_alpha = np.zeros((canvas_h, canvas_w), dtype=np.float32)

    for gx, gm in ((x_start, g1), (x_start + g1.shape[1] + char_gap, g2)):
        gh, gw = gm.shape
        gy = int(round(cy_target - gh * 0.5))
        y0 = max(0, gy)
        y1 = min(canvas_h, gy + gh)
        x0 = max(0, gx)
        x1 = min(canvas_w, gx + gw)
        ink_alpha[y0:y1, x0:x1] = np.maximum(
            ink_alpha[y0:y1, x0:x1], gm[y0 - gy : y1 - gy, x0 - gx : x1 - gx]
        )

    # Crisp brush-ink edge contrast
    ink_alpha = np.clip((ink_alpha - 0.12) / 0.78, 0.0, 1.0)

    # 5. Deterministic charcoal vertical gradient (top ~84 -> mid ~60 -> bot ~10) + dry-brush white flecks
    iys, ixs = np.where(ink_alpha > 0.25)
    iy_min, iy_max = int(iys.min()), int(iys.max())
    y_norm = np.clip((np.arange(canvas_h, dtype=np.float32) - iy_min) / max(1.0, float(iy_max - iy_min)), 0.0, 1.0)
    base_lum = np.where(
        y_norm < 0.50,
        86.0 + (58.0 - 86.0) * (y_norm / 0.50),
        58.0 + (10.0 - 58.0) * ((y_norm - 0.50) / 0.50),
    )[:, None]

    # Multi-scale dry-brush distress flecks matching stock LuBu / DongZhuo charcoal texture
    rng = np.random.default_rng(20260941)
    coarse = rng.normal(0.0, 1.0, size=(canvas_h // 4, canvas_w // 4)).astype(np.float32)
    coarse_im = Image.fromarray(np.clip(coarse * 40.0 + 128.0, 0, 255).astype(np.uint8), "L").filter(
        ImageFilter.GaussianBlur(radius=0.6)
    ).resize((canvas_w, canvas_h), Image.Resampling.BILINEAR)
    c_val = (np.array(coarse_im, dtype=np.float32) - 128.0) / 40.0

    fine = rng.normal(0.0, 1.0, size=(canvas_h // 2, canvas_w // 2)).astype(np.float32)
    fine_im = Image.fromarray(np.clip(fine * 40.0 + 128.0, 0, 255).astype(np.uint8), "L").resize(
        (canvas_w, canvas_h), Image.Resampling.BILINEAR
    )
    f_val = (np.array(fine_im, dtype=np.float32) - 128.0) / 40.0

    # Subtle overall grain + crisp pale dry-brush flecks (stronger on mid/lower strokes like stock)
    speckle_score = 0.55 * c_val + 0.45 * f_val
    fleck = np.clip((speckle_score - 1.15) * 140.0, 0.0, 155.0) * (0.45 + 0.55 * y_norm[:, None])
    ink_gray = np.clip(base_lum + c_val * 9.0 + fleck, 4.0, 215.0)

    # 6. Authentic soft pure-white outer glow halo (matches stock cid=16/35 ~16px 2x white halo)
    ink_u8 = np.clip(ink_alpha * 255.0 + 0.5, 0, 255).astype(np.uint8)
    dilated = Image.fromarray(ink_u8, "L").filter(ImageFilter.MaxFilter(size=13))
    glow_soft = dilated.filter(ImageFilter.GaussianBlur(radius=8.5))
    glow_a = np.clip((np.array(glow_soft, dtype=np.float32) / 255.0) * 1.45, 0.0, 1.0)

    # 7. Porter-Duff composite: charcoal ink OVER pure-white (255,255,255) glow
    out_a = ink_alpha + glow_a * (1.0 - ink_alpha)
    safe_a = np.where(out_a > 1e-4, out_a, 1.0)
    out_gray = np.where(
        out_a > 1e-4,
        (ink_gray * ink_alpha + 255.0 * glow_a * (1.0 - ink_alpha)) / safe_a,
        0.0,
    )
    g_u8 = np.clip(np.floor(out_gray + 0.5), 0.0, 255.0).astype(np.uint8)
    a_u8 = np.clip(np.floor(out_a * 255.0 + 0.5), 0.0, 255.0).astype(np.uint8)

    out_rgba = np.empty((canvas_h, canvas_w, 4), dtype=np.uint8)
    out_rgba[:, :, 0] = g_u8
    out_rgba[:, :, 1] = g_u8
    out_rgba[:, :, 2] = g_u8
    out_rgba[:, :, 3] = a_u8

    # Self-audit geometry & achromaticity
    bys, bxs = np.where(a_u8 > 16)
    dark_mask = (a_u8 > 128) & (g_u8 < 150)
    dys, dxs = np.where(dark_mask)
    stats = {
        "bbox_a16": [int(bxs.min()), int(bys.min()), int(bxs.max()), int(bys.max())],
        "w_a16": int(bxs.max()) - int(bxs.min()) + 1,
        "h_a16": int(bys.max()) - int(bys.min()) + 1,
        "cx_a16": round(0.5 * (int(bxs.min()) + int(bxs.max())), 1),
        "cy_a16": round(0.5 * (int(bys.min()) + int(bys.max())), 1),
        "dark_w": int(dxs.max()) - int(dxs.min()) + 1,
        "dark_h": int(dys.max()) - int(dys.min()) + 1,
        "dark_ink_px": int(dark_mask.sum()),
        "char_gap_2x": char_gap,
        "max_chroma": 0,
    }
    return out_rgba.tobytes(), stats


def build_station_tex37_and_chara41_tw(
    pc_arc: PcLinkArchive,
    psp_arc: PspCanonicalArchive,
    shared_art_dir: Path,
    texconv: Path,
    cache_dir: Path,
    ai_python: Path,
    ai_model: Path,
    out_tex37_path: Path,
    no_ai: bool = False,
    dump_dir: Optional[Path] = None,
) -> Tuple[bytes, dict, dict]:
    """Build both work/tw_station_tex37.bin and VID 2125 chara41_t.lzp (SINGLE-ENCODE DXT5 each!)."""
    st_art_path = shared_art_dir / SHARED_ART_MH_STATION_ART
    ch41_t0_path = shared_art_dir / SHARED_ART_MH_CHARA41_T0
    ch41_t1_path = shared_art_dir / SHARED_ART_MH_CHARA41_T1
    for p in (st_art_path, ch41_t0_path, ch41_t1_path):
        if not p.exists():
            raise FileNotFoundError(f"Missing {p}; run build_common_menghuo.py first!")

    pw, ph, psp_plate_cell = _extract_psp_menghuo_calligraphy_cell(psp_arc)
    plate_pad = 16
    ppw, pph = pw + 2 * plate_pad, ph + 2 * plate_pad  # 128x72
    plate_pad_rgb = bytearray(ppw * pph * 4)
    blit_rgba(plate_pad_rgb, ppw, pph, psp_plate_cell, pw, ph, plate_pad, plate_pad)
    plate_pad_alp = bytearray(ppw * pph * 4)
    for i in range(0, len(plate_pad_rgb), 4):
        a = plate_pad_rgb[i + 3]
        plate_pad_alp[i + 0] = a
        plate_pad_alp[i + 1] = a
        plate_pad_alp[i + 2] = a
        plate_pad_alp[i + 3] = 255
    plate_up_w, plate_up_h = 586, 310

    with tempfile.TemporaryDirectory(prefix="sm5_mh_tw_art_") as td:
        tmp = Path(td)
        upscaled, sr_mode = ai_upscale_rgba_tiled_dict(
            {
                "tw_mh_psp_plate_rgb_v2": (ppw, pph, bytes(plate_pad_rgb), plate_up_w, plate_up_h),
                "tw_mh_psp_plate_alp_v2": (ppw, pph, bytes(plate_pad_alp), plate_up_w, plate_up_h),
            },
            cache_dir, texconv, tmp, ai_python, ai_model, no_ai=no_ai,
        )

        # A) work/tw_station_tex37.bin from lossless work/shared_art/mh_station_art.rgba
        st_canvas = bytearray(st_art_path.read_bytes())
        if len(st_canvas) != STATION_MH_W * STATION_MH_H * 4:
            raise ValueError(f"Unexpected {st_art_path.name} size {len(st_canvas)}")
        plate_512 = _compose_menghuo_station_nameplate_512x176(
            upscaled["tw_mh_psp_plate_rgb_v2"], upscaled["tw_mh_psp_plate_alp_v2"], plate_up_w, plate_up_h
        )
        blit_rgba(st_canvas, STATION_MH_W, STATION_MH_H, plate_512, 512, 176, 0, 256)
        if dump_dir is not None:
            dump_dir.mkdir(parents=True, exist_ok=True)
            save_rgba_png(dump_dir / "tw_station_tex37.png", STATION_MH_W, STATION_MH_H, bytes(st_canvas))
        st_dxt5 = texconv_encode_dxt(texconv, tmp, "tw_mh_st37", STATION_MH_W, STATION_MH_H, bytes(st_canvas), "DXT5")
        tex37_blob = make_pc_tex_hdr(0x08, STATION_MH_W, STATION_MH_H, 1) + st_dxt5
        out_tex37_path.parent.mkdir(parents=True, exist_ok=True)
        out_tex37_path.write_bytes(tex37_blob)

        # B) VID 2125 chara41_t.lzp from lossless work/shared_art/mh_chara41_t0.png + 「孟 獲」 defeated calligraphy
        with Image.open(ch41_t0_path) as im:
            im_rgba = im.convert("RGBA")
            if im_rgba.size != (2048, 2048):
                raise ValueError(f"{ch41_t0_path.name}: unexpected size {im_rgba.size}")
            ch0_rgba = bytearray(im_rgba.tobytes())

        killed_656, killed_stats = synthesize_tw_menghuo_killed_656x224(
            upscaled["tw_mh_psp_plate_rgb_v2"], upscaled["tw_mh_psp_plate_alp_v2"], plate_up_w, plate_up_h
        )
        ch0_rgba[1440 * 2048 * 4 :] = b"\x00" * ((2048 - 1440) * 2048 * 4)
        blit_rgba(ch0_rgba, 2048, 2048, bytearray(killed_656), 656, 224, 0, 1440)

        if dump_dir is not None:
            save_rgba_png(dump_dir / "tw_chara41_killed_656x224.png", 656, 224, killed_656)
            Image.frombytes("RGBA", (2048, 2048), bytes(ch0_rgba)).resize((512, 512), Image.Resampling.LANCZOS).save(
                dump_dir / "tw_chara41_t0_512.png"
            )
            # Side-by-side comparison vs stock TW Dong Zhuo (cid=35) 2x
            dz_blobs, _ = extract_gt1g_textures(pc_arc.read_entry(TW_VID_CHARA_DONGZHUO, decompress=True), False)
            _, _, dz_rgba = texconv_decode_to_rgba(
                texconv, tmp, "dz_ref", make_dds_dxt(1024, 1024, "DXT5", dz_blobs[0][8 : 8 + 1024 * 1024])
            )
            dz_strip = np.frombuffer(dz_rgba, dtype=np.uint8).reshape(1024, 1024, 4)[720:832, 0:328]
            dz_2x = Image.fromarray(dz_strip, "RGBA").resize((656, 224), Image.Resampling.LANCZOS)
            mh_2x = Image.frombytes("RGBA", (656, 224), killed_656)
            cmp_img = Image.new("RGBA", (656, 464), (36, 36, 42, 255))
            cmp_img.alpha_composite(dz_2x, (0, 0))
            cmp_img.alpha_composite(mh_2x, (0, 240))
            cmp_img.save(dump_dir / "tw_killed_compare_dz_vs_mh.png")

        ch0_dxt5 = texconv_encode_dxt(texconv, tmp, "tw_ch41_t0", 2048, 2048, bytes(ch0_rgba), "DXT5")
        t0_rec = make_pc_tex_hdr(0x08, 2048, 2048, 1) + ch0_dxt5
        t1_rec = _load_validated_shared_tex(ch41_t1_path, 0x01, 512, 512)

        ch41_gt1g = build_gt1g_pc([t0_rec, t1_rec], [1, 1])
        ch41_lzp = lzp2_compress(ch41_gt1g)

    tex37_info = {
        "out_path": str(out_tex37_path),
        "bytes": len(tex37_blob),
        "sha256": hashlib.sha256(tex37_blob).hexdigest(),
        "dims": [STATION_MH_W, STATION_MH_H],
        "sr_mode": sr_mode,
    }
    ch41_info = {
        "vid": VID_MH_CHARA_UI,
        "ntex": 2,
        "card_order": "tw_green_orange_blue",
        "sr_mode": sr_mode,
        "killed_stats": killed_stats,
        "uncomp_bytes": len(ch41_gt1g),
        "lzp2_bytes": len(ch41_lzp),
    }
    return ch41_lzp, tex37_info, ch41_info


# ============================================================================
# 5. Zero-Loss Assembly of TW[32], TW[38], TW[41] from work/shared_art/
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
    eid: int,
    expected_stock_ntex: int,
    extra_blobs: List[bytes],
    meta_src_idx: int,
) -> Tuple[bytes, dict]:
    stock_gt1g = pc_arc.read_entry(eid, decompress=True)
    blobs, metas = extract_gt1g_textures(stock_gt1g, big_endian=False)
    if len(blobs) != expected_stock_ntex:
        raise ValueError(f"TW[{eid}] expected {expected_stock_ntex} stock tex, got {len(blobs)}")
    for eb in extra_blobs:
        blobs.append(eb)
        metas.append(metas[meta_src_idx])
    out_gt1g = build_gt1g_pc(blobs, metas)
    out_lzp = lzp2_compress(out_gt1g)
    return out_lzp, {"ntex": len(blobs), "gt1g_bytes": len(out_gt1g), "lzp2_bytes": len(out_lzp)}


# ============================================================================
# CLI Main
# ============================================================================

def main() -> int:
    ap = argparse.ArgumentParser(description="Build Layer 2 TW menghuo_tw.portpak (8 entries) + tex37 + 53 voices")
    ap.add_argument("--pc-dir", type=Path, default=DEFAULT_PC_TW_DIR)
    ap.add_argument("--ps2-dir", type=Path, default=DEFAULT_PS2_TW_DIR, help="PS2 Special TW directory or .iso (forwarded to ui/scenarios)")
    ap.add_argument("--ps3-dir", type=Path, default=DEFAULT_PS3_TW_DIR, help="PS3 Empires Asia directory or decrypted .iso")
    ap.add_argument("--psp-dir", type=Path, default=DEFAULT_PSP_TW_DIR, help="PSP Special Asia (ULAS-42213) directory or .iso")
    ap.add_argument("--shared-art-dir", type=Path, default=DEFAULT_SHARED_ART_DIR)
    ap.add_argument("--hd-ui-pak", type=Path, default=None, help="Forwarded to build_ui_tw.py")
    ap.add_argument("--texconv", type=Path, default=DEFAULT_TEXCONV)
    ap.add_argument("--ffmpeg", type=Path, default=DEFAULT_FFMPEG)
    ap.add_argument("--ai-python", type=Path, default=DEFAULT_AI_PYTHON)
    ap.add_argument("--ai-model", type=Path, default=DEFAULT_AI_UI_MODEL)
    ap.add_argument("--ai-cache", type=Path, default=DEFAULT_AI_CACHE)
    ap.add_argument("--font-file", type=Path, default=None, help="Forwarded to build_ui_tw.py")
    ap.add_argument("--font-face", type=str, default=None, help="Forwarded to build_ui_tw.py")
    ap.add_argument("--strict-font", action="store_true", help="Forwarded to build_ui_tw.py")
    ap.add_argument("--no-ai", action="store_true")
    ap.add_argument("--quality", type=float, default=4.0)
    ap.add_argument("--workers", type=int, default=max(4, min(12, os.cpu_count() or 4)))
    ap.add_argument("--skip-voices", action="store_true", help="Reuse existing work/tw_mh_voices_53.bin")
    ap.add_argument("--out-pak", type=Path, default=DEFAULT_OUT_PAK)
    ap.add_argument("--manifest", type=Path, default=DEFAULT_MANIFEST)
    ap.add_argument("--out-tex37", type=Path, default=DEFAULT_OUT_TEX37)
    ap.add_argument("--out-voices", type=Path, default=DEFAULT_OUT_VOICES)
    c45_grp = ap.add_mutually_exclusive_group()
    c45_grp.add_argument("--camp-tex45", type=Path, default=None, help="Forwarded to build_ui_tw.py")
    c45_grp.add_argument("--no-camp-tex45", action="store_true", help="Forwarded to build_ui_tw.py")
    ap.add_argument("--ui-out-pak", type=Path, default=None, help="Forwarded to build_ui_tw.py")
    ap.add_argument("--ui-manifest", type=Path, default=None, help="Forwarded to build_ui_tw.py")
    ap.add_argument("--scen-out-pak", type=Path, default=None, help="Forwarded to build_scenarios_tw.py")
    ap.add_argument("--scen-out-voice", type=Path, default=None, help="Forwarded to build_scenarios_tw.py")
    ap.add_argument("--scen-manifest", type=Path, default=None, help="Forwarded to build_scenarios_tw.py")
    ap.add_argument("--skip-ui-update", action="store_true")
    ap.add_argument("--skip-scen-update", action="store_true")
    ap.add_argument("--dump-previews", type=Path, default=None)
    args = ap.parse_args()

    t0 = time.perf_counter()
    for p, lbl in ((args.texconv, "texconv.exe"), (args.ffmpeg, "ffmpeg.exe")):
        if not p.exists():
            raise FileNotFoundError(f"Missing {lbl}: {p}")

    pc_arc = PcLinkArchive(args.pc_dir, prefix="LINKDATA_T")
    with open_ps3_linkdata_canonical(args.ps3_dir) as ps3_canon:
        if ps3_canon.region != "asia":
            raise ValueError(
                f"Expected PS3 Empires Asia/CHT ({PS3_TW_ENTRY_COUNT} active entries), got region={ps3_canon.region!r}"
            )
        ps3_arc = Ps3LinkArchive(ps3_canon.source)
    psp_arc = open_psp_sm4l_optional(args.psp_dir, require_cht=True)
    assert psp_arc is not None
    _stock_big5, valid_big5, big5_info = load_valid_big5_info(args.pc_dir)
    print(
        f"[MH-TW] Sources: PC LINKDATA_T={pc_arc.count} | PS3 CHT={ps3_arc.count} | "
        f"PSP={psp_arc.region} ({psp_arc.archive_name}) | Big5={len(valid_big5)} ({big5_info['mode']})"
    )

    pak_entries: Dict[int, bytes] = {}

    # 1. VID 2121 / 2122 Battle Shout SE Bank 67 from PS3 CHT Bank 88
    print("[1/6] Converting TW/JP Meng Huo Battle Shout SE Bank 67 (PS3 CHT Bank 88 -> VID 2121..2122)...")
    se_hbw, se_dbw, se_info = build_menghuo_se_bank_tw(pc_arc, ps3_arc, args.ffmpeg)
    pak_entries[VID_MH_SE_HBW] = se_hbw
    pak_entries[VID_MH_SE_DBW] = se_dbw
    print(f"  VID 2121 _HBW: {len(se_hbw)} B | VID 2122 _DBW: {len(se_dbw):,} B (golden_err={se_info['golden_avg_err_sec']}s)")

    # 2. TW[14] message_t.bin + 53 PSP JP KOVS voices
    print("[2/6] Building TW[14] common/message_t.bin (+Group 47) & 53 PSP JP voices (4601..4653)...")
    msg_bytes, msg_info, voi_info = build_message_t_and_voices_tw(
        pc_arc, psp_arc, valid_big5, args.out_voices,
        args.ffmpeg, args.quality, args.workers, skip_voices=args.skip_voices,
    )
    pak_entries[TW_VID_MESSAGE_BIN] = msg_bytes
    print(
        f"  TW[14] message_t.bin: {len(msg_bytes):,} B (51 lines -> @04601..@04651) | "
        f"{args.out_voices.name}: {voi_info['stream_bytes'] / (1024 * 1024):.2f} MiB ({voi_info['clip_count']} clips)"
    )

    # 3. TW[37] dictionary_t.bin (official PSP1[51])
    print("[3/6] Validating TW[37] ui/dictionary_t.bin from PSP Special LINKDATA01_T[51]...")
    dict_bin, dict_bin_info = build_dictionary_bin_tw(psp_arc, valid_big5)
    pak_entries[TW_VID_DICT_BIN] = dict_bin
    print(f"  TW[37] dictionary_t.bin: {len(dict_bin):,} B (DICC=331, DICB=24, MAP=175, 0 missing Big5)")

    # 4. Lossless shared_art UI LZP assemblies: TW[32], TW[38], TW[41]
    print("[4/6] Assembling TW[32] charasel_t, TW[38] dictionary_t, TW[41] ranking_t from lossless shared_art...")
    csel_t9 = _load_validated_shared_tex(args.shared_art_dir / SHARED_ART_MH_CHARASEL_T9, 0x08, 2048, 1024)
    dict_t30 = _load_validated_shared_tex(args.shared_art_dir / SHARED_ART_MH_DICT_T30, 0x01, 1024, 512)
    dict_t31 = _load_validated_shared_tex(args.shared_art_dir / SHARED_ART_MH_DICT_T31, 0x01, 2048, 256)
    rank_t2 = _load_validated_shared_tex(args.shared_art_dir / SHARED_ART_MH_RANK_T2, 0x06, 512, 128)

    csel_lzp, csel_info = _append_shared_tex_to_lzp(pc_arc, TW_VID_CHARASEL_LZP, 9, [csel_t9], 8)
    dict_lzp, dict_lzp_info = _append_shared_tex_to_lzp(pc_arc, TW_VID_DICT_LZP, 30, [dict_t30, dict_t31], 2)
    rank_lzp, rank_info = _append_shared_tex_to_lzp(pc_arc, TW_VID_RANKING_LZP, 2, [rank_t2], 1)
    pak_entries[TW_VID_CHARASEL_LZP] = csel_lzp
    pak_entries[TW_VID_DICT_LZP] = dict_lzp
    pak_entries[TW_VID_RANKING_LZP] = rank_lzp
    print(f"  TW[32]: 10 tex ({len(csel_lzp):,} B) | TW[38]: 32 tex ({len(dict_lzp):,} B) | TW[41]: 3 tex ({len(rank_lzp):,} B)")

    # 5. work/tw_station_tex37.bin & VID 2125 chara41_t.lzp (with native-style 「孟 獲」 defeated calligraphy!)
    print("[5/6] Building work/tw_station_tex37.bin & VID 2125 chara41_t.lzp (with native 「孟 獲」 defeated banner)...")
    ch41_lzp, tex37_info, ch41_info = build_station_tex37_and_chara41_tw(
        pc_arc, psp_arc, args.shared_art_dir, args.texconv, args.ai_cache,
        args.ai_python, args.ai_model, args.out_tex37, no_ai=args.no_ai, dump_dir=args.dump_previews,
    )
    pak_entries[VID_MH_CHARA_UI] = ch41_lzp
    ks = ch41_info["killed_stats"]
    print(
        f"  work/{args.out_tex37.name}: {tex37_info['bytes']:,} B [{tex37_info['sr_mode']}] | "
        f"VID 2125 chara41_t.lzp: {len(ch41_lzp):,} B | 「孟 獲」 2x a>16={ks['w_a16']}x{ks['h_a16']} "
        f"(cx={ks['cx_a16']}, cy={ks['cy_a16']}, dark={ks['dark_w']}x{ks['dark_h']}, gap={ks['char_gap_2x']})"
    )

    # 6. Write & verify packs_tw/menghuo_tw.portpak (8 entries; #17 skill_tree lives in Layer 1!)
    assert len(pak_entries) == 8, f"Expected 8 entries in menghuo_tw.portpak, got {len(pak_entries)}"
    args.out_pak.parent.mkdir(parents=True, exist_ok=True)
    write_portpak(args.out_pak, pak_entries, use_lz4=False, stock_count=PC_TW_ENTRY_COUNT)
    assert verify_portpak(args.out_pak, stock_count=PC_TW_ENTRY_COUNT) == len(pak_entries)
    pak_sha = hashlib.sha256(args.out_pak.read_bytes()).hexdigest()

    manifest = {
        "schema": "sm5mod_menghuo_tw_v1",
        "out_pak": str(args.out_pak),
        "out_pak_bytes": args.out_pak.stat().st_size,
        "out_pak_sha256": pak_sha,
        "total_entries": len(pak_entries),
        "entry_ids": sorted(pak_entries.keys()),
        "sources": {
            "pc_region": "tw",
            "ps3_region": "asia",
            "psp_region": psp_arc.region,
            "psp_archive": psp_arc.archive_name,
        },
        "big5_validation": big5_info,
        "se_bank67": se_info,
        "message_t": msg_info,
        "voices_53": voi_info,
        "dictionary_bin": dict_bin_info,
        "charasel_lzp": csel_info,
        "dictionary_lzp": dict_lzp_info,
        "ranking_lzp": rank_info,
        "station_tex37": tex37_info,
        "chara41_lzp": ch41_info,
        "elapsed_seconds": round(time.perf_counter() - t0, 2),
    }
    args.manifest.parent.mkdir(parents=True, exist_ok=True)
    args.manifest.write_text(json.dumps(manifest, indent=2, ensure_ascii=False), encoding="utf-8")
    print(
        f"\n[6/6] OK: {args.out_pak.name} ({args.out_pak.stat().st_size / (1024 * 1024):.2f} MiB, "
        f"{len(pak_entries)} entries) built & verified in {manifest['elapsed_seconds']}s!"
    )

    # Single-owner updates: ui_tw.portpak (station tex[37]) & scenarios_tw.portpak (53 voices)
    if not args.skip_ui_update:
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
            "--station-tex37", str(args.out_tex37),
        ]
        if args.hd_ui_pak is not None:
            ui_cmd.extend(["--hd-ui-pak", str(args.hd_ui_pak)])
        if args.font_file is not None:
            ui_cmd.extend(["--font-file", str(args.font_file)])
        if args.font_face is not None:
            ui_cmd.extend(["--font-face", args.font_face])
        if args.strict_font:
            ui_cmd.append("--strict-font")
        if args.camp_tex45 is not None:
            ui_cmd.extend(["--camp-tex45", str(args.camp_tex45)])
        elif args.no_camp_tex45:
            ui_cmd.append("--no-camp-tex45")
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
        print(f"\n[MH-TW] Updating single-owner ui_tw.portpak with --station-tex37 {args.out_tex37.name}...")
        if subprocess.run(ui_cmd, check=False).returncode != 0:
            raise RuntimeError("build_ui_tw.py update failed!")

    if not args.skip_scen_update:
        scen_cmd = [
            sys.executable,
            str(SCRIPT_DIR / "build_scenarios_tw.py"),
            "--pc-dir", str(args.pc_dir),
            "--ps2-dir", str(args.ps2_dir),
            "--psp-dir", str(args.psp_dir),
            "--ffmpeg", str(args.ffmpeg),
            "--quality", str(args.quality),
            "--workers", str(args.workers),
            "--skip-voice",
            "--append-voices", str(args.out_voices),
        ]
        if args.scen_out_pak is not None:
            scen_cmd.extend(["--out-pak", str(args.scen_out_pak)])
            sc_voi_out = (
                args.scen_out_voice
                if args.scen_out_voice is not None
                else args.scen_out_pak.with_name("voice_ext.bin")
            )
            sc_mf_out = (
                args.scen_manifest
                if args.scen_manifest is not None
                else args.scen_out_pak.with_name(f"{args.scen_out_pak.stem}_manifest.json")
            )
            scen_cmd.extend(["--out-voice", str(sc_voi_out), "--manifest", str(sc_mf_out)])
        else:
            if args.scen_out_voice is not None:
                scen_cmd.extend(["--out-voice", str(args.scen_out_voice)])
            if args.scen_manifest is not None:
                scen_cmd.extend(["--manifest", str(args.scen_manifest)])
        print(f"\n[MH-TW] Updating scenarios_tw.portpak & packs_tw/voice_ext.bin with --append-voices {args.out_voices.name}...")
        if subprocess.run(scen_cmd, check=False).returncode != 0:
            raise RuntimeError("build_scenarios_tw.py update failed!")

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
