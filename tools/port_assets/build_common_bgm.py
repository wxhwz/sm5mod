#!/usr/bin/env python3
"""
build_common_bgm.py - Layer 1 Neutral Extended BGM Builder (_sm5mod/packs/BGMLink_ext.g1l)

Preserves all 40 stock PC tracks (0..39) verbatim (zero re-encoding) and appends
3 PS3 Empires Special stage tracks (ATRAC3plus 5.1 -> explicit non-normalized ITU 5.1->stereo
-> 48 kHz stereo Ogg Vorbis -> PC KOVS with sample-exact loop points from RIFF fact + smpl):
  - Track 40 <- PS3 Track 40 : Tongguan (Battle of Tongguan)
  - Track 41 <- PS3 Track 41 : Ruxukou (Battle of Ruxukou)
  - Track 42 <- PS3 Track 42 : Jieting (Battle of Jieting / THE CREST OF THIRST)

Language-neutral: shared zero-copy by TW, EN, and all future language EXEs.
"""

from __future__ import annotations

import argparse
import array
import json
import math
import struct
import subprocess
import sys
import time
from pathlib import Path
from typing import Dict, List, Optional, Tuple

SCRIPT_DIR = Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

from common_constants import (  # noqa: E402
    DEFAULT_FFMPEG,
    DEFAULT_FFPROBE,
    DEFAULT_PACKS_DIR,
    DEFAULT_PC_TW_DIR,
    DEFAULT_PS3_TW_DIR,
)
from common_readers import wrap_kovs  # noqa: E402

DEFAULT_PC_BGM = DEFAULT_PC_TW_DIR / "bgm" / "BGMLink.g1l"
DEFAULT_PS3_BGM = DEFAULT_PS3_TW_DIR / "bgm" / "BGMLink.g1l"
DEFAULT_OUT_BGM = DEFAULT_PACKS_DIR / "BGMLink_ext.g1l"
DEFAULT_MANIFEST = DEFAULT_PACKS_DIR / "bgm_manifest.json"

TARGET_LUFS = -13.0
TARGET_PEAK_DB = -0.3
MIN_GAIN_DB = -24.0
MAX_GAIN_DB = 12.0
DMX_C = 0.70710678

DEFAULT_EXTRA_TRACKS: List[Tuple[int, int, str]] = [
    (40, 40, "Tongguan (PS3 #40)"),
    (41, 41, "Ruxukou (PS3 #41)"),
    (42, 42, "Jieting (PS3 #42)"),
]


def parse_at3_loop_info(at3_blob: bytes) -> Tuple[int, int, int]:
    """Return (total_samples, encoder_delay, loop_start_adjusted) from RIFF fact + smpl."""
    if len(at3_blob) < 64 or at3_blob[:4] != b"RIFF" or at3_blob[8:12] != b"WAVE":
        raise ValueError("Invalid RIFF/WAVE header in PS3 BGM track")
    p = 12
    fact = None
    smpl = None
    while p + 8 <= len(at3_blob):
        cid = at3_blob[p : p + 4]
        csz = struct.unpack_from("<I", at3_blob, p + 4)[0]
        if cid == b"fact" and csz >= 12:
            fact = struct.unpack_from("<3I", at3_blob, p + 8)
        elif cid == b"smpl" and csz >= 52:
            nloops = struct.unpack_from("<I", at3_blob, p + 8 + 28)[0]
            if nloops >= 1:
                smpl = struct.unpack_from("<2I", at3_blob, p + 8 + 36 + 8)
        elif cid == b"data":
            break
        p += 8 + ((csz + 1) & ~1)
    if not fact:
        raise ValueError("Missing RIFF `fact` chunk in PS3 AT3 track")
    total_samples, _unk, enc_delay = fact
    loop_start = max(0, smpl[0] - enc_delay) if smpl else 0
    return total_samples, enc_delay, loop_start


def probe_ps3_track(at3_blob: bytes, ffprobe_bin: Path) -> Dict[str, str]:
    p = subprocess.run(
        [
            str(ffprobe_bin), "-hide_banner", "-loglevel", "error",
            "-select_streams", "a:0",
            "-show_entries", "stream=codec_name,sample_rate,channels,channel_layout",
            "-of", "default=noprint_wrappers=1",
            "-i", "pipe:0",
        ],
        input=at3_blob,
        capture_output=True,
    )
    if p.returncode != 0 or not p.stdout:
        raise RuntimeError(f"ffprobe failed on PS3 track: {p.stderr.decode('utf-8', 'replace')}")
    info: Dict[str, str] = {}
    for line in p.stdout.decode("utf-8", "replace").splitlines():
        if "=" in line:
            k, v = line.split("=", 1)
            info[k.strip()] = v.strip()
    return info


def build_pan_expr(info: Dict[str, str]) -> Optional[str]:
    try:
        channels = int(info.get("channels", "0"))
    except ValueError:
        return None
    if channels != 6:
        return None
    layout = info.get("channel_layout", "")
    if "5.1" not in layout and layout not in ("", "unknown"):
        return None
    bl, br = ("SL", "SR") if "side" in layout else ("BL", "BR")
    c = DMX_C
    return f"pan=stereo|c0=FL+{c:.8f}*FC+{c:.8f}*{bl}|c1=FR+{c:.8f}*FC+{c:.8f}*{br}"


def decode_to_stereo_f32(at3_blob: bytes, ffmpeg_bin: Path, pan_expr: Optional[str]) -> Tuple[bytes, str]:
    base = [str(ffmpeg_bin), "-hide_banner", "-loglevel", "error", "-i", "pipe:0"]
    tail = ["-ac", "2", "-ar", "48000", "-f", "f32le", "pipe:1"]

    if pan_expr:
        p = subprocess.run(base + ["-af", pan_expr] + tail, input=at3_blob, capture_output=True)
        if p.returncode == 0 and len(p.stdout) > 0:
            return p.stdout, "itu-5.1-no-norm"
        print(
            f"      ! pan downmix failed ({p.stderr.decode('utf-8', 'replace').strip()[:120]}), "
            f"falling back to -ac 2"
        )

    p = subprocess.run(base + tail, input=at3_blob, capture_output=True)
    if p.returncode != 0 or len(p.stdout) == 0:
        raise RuntimeError(f"ffmpeg AT3 decode failed: {p.stderr.decode('utf-8', 'replace')}")
    return p.stdout, "default-ac2"


def measure_integrated_lufs(pcm: bytes, ffmpeg_bin: Path, sr: int = 48000, ch: int = 2) -> float:
    p = subprocess.run(
        [
            str(ffmpeg_bin), "-hide_banner", "-nostats",
            "-f", "f32le", "-ar", str(sr), "-ac", str(ch), "-i", "pipe:0",
            "-af", "ebur128=peak=true",
            "-f", "null", "-",
        ],
        input=pcm,
        capture_output=True,
    )
    if p.returncode != 0:
        raise RuntimeError(f"ffmpeg ebur128 failed: {p.stderr.decode('utf-8', 'replace')}")
    val = None
    for line in p.stderr.decode("utf-8", "replace").splitlines():
        if "I:" in line and "LUFS" in line:
            try:
                val = float(line.split("I:")[1].split("LUFS")[0].strip())
            except ValueError:
                pass
    if val is None:
        raise RuntimeError("could not parse integrated loudness from ffmpeg ebur128 output")
    return val


def measure_sample_peak_db(pcm: bytes) -> float:
    a = array.array("f")
    a.frombytes(pcm)
    if not a:
        return -120.0
    peak = max(max(a), -min(a))
    return 20.0 * math.log10(peak) if peak > 0.0 else -120.0


def encode_ogg_f32(
    pcm: bytes, gain_db: float, ffmpeg_bin: Path, quality: float, sr: int = 48000, ch: int = 2
) -> bytes:
    cmd = [
        str(ffmpeg_bin), "-hide_banner", "-loglevel", "error",
        "-f", "f32le", "-ar", str(sr), "-ac", str(ch), "-i", "pipe:0",
    ]
    if abs(gain_db) >= 0.001:
        cmd += ["-af", f"volume={gain_db:.3f}dB:precision=double"]
    cmd += ["-c:a", "libvorbis", "-q:a", str(quality), "-f", "ogg", "pipe:1"]
    p = subprocess.run(cmd, input=pcm, capture_output=True)
    if p.returncode != 0 or not p.stdout.startswith(b"OggS"):
        raise RuntimeError(f"ffmpeg OGG encode failed: {p.stderr.decode('utf-8', 'replace')}")
    return p.stdout


def transcode_ps3_at3_to_kovs(
    at3_blob: bytes,
    ffmpeg_bin: Path,
    quality: float,
    ffprobe_bin: Path,
    target_lufs: float,
    target_peak_db: float,
) -> Tuple[bytes, dict]:
    total_samples, enc_delay, loop_start = parse_at3_loop_info(at3_blob)
    info = probe_ps3_track(at3_blob, ffprobe_bin)
    pan_expr = build_pan_expr(info)

    pcm_raw, downmix = decode_to_stereo_f32(at3_blob, ffmpeg_bin, pan_expr)
    frame_bytes = 8
    dec_samples = len(pcm_raw) // frame_bytes
    start_b = enc_delay * frame_bytes
    end_b = (enc_delay + total_samples) * frame_bytes
    if end_b > len(pcm_raw):
        end_b = len(pcm_raw)
        total_samples = (end_b - start_b) // frame_bytes
    pcm_trimmed = pcm_raw[start_b:end_b]

    in_lufs = measure_integrated_lufs(pcm_trimmed, ffmpeg_bin)
    in_peak = measure_sample_peak_db(pcm_trimmed)
    gain = min(target_lufs - in_lufs, target_peak_db - in_peak)
    gain = max(MIN_GAIN_DB, min(MAX_GAIN_DB, gain))

    ogg = encode_ogg_f32(pcm_trimmed, gain, ffmpeg_bin, quality)
    kovs = wrap_kovs(ogg, loop_start)
    meta = {
        "decoded_raw_samples": dec_samples,
        "encoder_delay": enc_delay,
        "trimmed_samples": total_samples,
        "loop_start_sample": loop_start,
        "duration_sec": round(total_samples / 48000.0, 2),
        "kovs_bytes": len(kovs),
        "ps3_codec": info.get("codec_name", "?"),
        "ps3_channels": info.get("channels", "?"),
        "ps3_channel_layout": info.get("channel_layout", "?"),
        "downmix": downmix,
        "in_lufs": round(in_lufs, 2),
        "in_peak_db": round(in_peak, 2),
        "applied_gain_db": round(gain, 2),
        "out_lufs": round(in_lufs + gain, 2),
        "out_peak_db": round(in_peak + gain, 2),
        "target_lufs": target_lufs,
        "target_peak_db": target_peak_db,
        "ogg_quality": quality,
    }
    return kovs, meta


def main() -> int:
    ap = argparse.ArgumentParser(description="Build Layer 1 neutral extended BGMLink_ext.g1l (43 tracks)")
    ap.add_argument("--pc-bgm", type=Path, default=DEFAULT_PC_BGM)
    ap.add_argument("--ps3-bgm", type=Path, default=DEFAULT_PS3_BGM)
    ap.add_argument("--out-bgm", type=Path, default=DEFAULT_OUT_BGM)
    ap.add_argument("--manifest", type=Path, default=DEFAULT_MANIFEST)
    ap.add_argument("--ffmpeg", type=Path, default=DEFAULT_FFMPEG)
    ap.add_argument("--ffprobe", type=Path, default=DEFAULT_FFPROBE)
    ap.add_argument("--quality", type=float, default=9.0)
    ap.add_argument("--target-lufs", type=float, default=TARGET_LUFS)
    ap.add_argument("--target-peak-db", type=float, default=TARGET_PEAK_DB)
    args = ap.parse_args()

    t0 = time.perf_counter()

    pc_size = args.pc_bgm.stat().st_size
    with open(args.pc_bgm, "rb") as f:
        pc_hdr24 = f.read(24)
        magic, ver, _pc_total_sz, pc_hdr_sz, pc_fmt, pc_cnt = struct.unpack("<4s4sIIII", pc_hdr24)
        if magic != b"_L1G" or pc_cnt != 40 or pc_hdr_sz != 184:
            raise ValueError(f"Unexpected PC BGMLink header: magic={magic!r} cnt={pc_cnt} hdr_sz={pc_hdr_sz}")
        pc_offs = list(struct.unpack(f"<{pc_cnt}I", f.read(pc_cnt * 4)))

    ps3_size = args.ps3_bgm.stat().st_size
    with open(args.ps3_bgm, "rb") as f:
        ps3_hdr24 = f.read(24)
        m3, _v3, _sz3, _h3, _f3, n3 = struct.unpack(">4s4sIIII", ps3_hdr24)
        if m3 != b"G1L_":
            raise ValueError(f"Unexpected PS3 BGMLink magic {m3!r}")
        ps3_offs = list(struct.unpack(f">{n3}I", f.read(n3 * 4)))

        extra_blobs: Dict[int, bytes] = {}
        extra_meta = []
        for pc_id, ps3_id, title in DEFAULT_EXTRA_TRACKS:
            off_s = ps3_offs[ps3_id]
            off_e = ps3_offs[ps3_id + 1] if ps3_id + 1 < n3 else ps3_size
            f.seek(off_s)
            at3 = f.read(off_e - off_s)
            print(f"[BGM] Transcoding track {pc_id} <- PS3 #{ps3_id} {title} ({len(at3) / (1024*1024):.2f} MB AT3)...")
            kovs, meta = transcode_ps3_at3_to_kovs(
                at3, args.ffmpeg, args.quality, args.ffprobe, args.target_lufs, args.target_peak_db
            )
            extra_blobs[pc_id] = kovs
            meta["pc_track_id"] = pc_id
            meta["ps3_track_id"] = ps3_id
            meta["title"] = title
            extra_meta.append(meta)
            print(
                f"      -> {len(kovs) / (1024*1024):.2f} MB KOVS | dur={meta['duration_sec']}s "
                f"| loop_start={meta['loop_start_sample']} / {meta['trimmed_samples']}"
            )
            print(
                f"         {meta['ps3_codec']} {meta['ps3_channels']}ch ({meta['ps3_channel_layout']}) "
                f"-> {meta['downmix']} | in {meta['in_lufs']} LUFS / peak {meta['in_peak_db']} dBFS "
                f"| gain {meta['applied_gain_db']:+.2f} dB -> {meta['out_lufs']} LUFS / peak {meta['out_peak_db']} dBFS"
            )
            if meta["out_peak_db"] > args.target_peak_db + 0.01:
                raise RuntimeError(f"track {pc_id} peak {meta['out_peak_db']} dBFS exceeds target")

    new_cnt = max(pc_cnt, max(extra_blobs.keys()) + 1)
    new_hdr_sz = 24 + new_cnt * 4
    hdr_delta = new_hdr_sz - pc_hdr_sz
    stock_body_sz = pc_size - pc_hdr_sz

    new_offs: List[int] = [o + hdr_delta for o in pc_offs]
    cursor = new_hdr_sz + stock_body_sz
    pad_after_stock = (-cursor) & 0xF
    cursor += pad_after_stock

    appended_chunks: List[Tuple[int, bytes]] = []
    for tid in range(pc_cnt, new_cnt):
        blob = extra_blobs[tid]
        new_offs.append(cursor)
        appended_chunks.append((cursor, blob))
        cursor = (cursor + len(blob) + 15) & ~15

    total_new_sz = cursor
    args.out_bgm.parent.mkdir(parents=True, exist_ok=True)
    print(f"[BGM] Writing {args.out_bgm} ({total_new_sz / (1024*1024):.2f} MB, {new_cnt} tracks, hdr_sz={new_hdr_sz}B)...")

    with open(args.out_bgm, "wb") as out_f:
        out_f.write(struct.pack("<4s4sIIII", b"_L1G", ver, total_new_sz, new_hdr_sz, pc_fmt, new_cnt))
        out_f.write(struct.pack(f"<{new_cnt}I", *new_offs))
        with open(args.pc_bgm, "rb") as in_f:
            in_f.seek(pc_hdr_sz)
            rem = stock_body_sz
            while rem > 0:
                chunk = in_f.read(min(4 * 1024 * 1024, rem))
                if not chunk:
                    raise EOFError("Unexpected EOF copying stock BGMLink.g1l")
                out_f.write(chunk)
                rem -= len(chunk)
        if pad_after_stock:
            out_f.write(b"\x00" * pad_after_stock)
        for off, blob in appended_chunks:
            if out_f.tell() != off:
                raise RuntimeError(f"BGM write cursor mismatch: {out_f.tell()} != {off}")
            out_f.write(blob)
            pad = (-out_f.tell()) & 0xF
            if pad:
                out_f.write(b"\x00" * pad)
        if out_f.tell() != total_new_sz:
            raise RuntimeError(f"BGM final size mismatch: {out_f.tell()} != {total_new_sz}")

    with open(args.out_bgm, "rb") as vf:
        vh = vf.read(new_hdr_sz)
        vm, _vv, vsz, vhs, _vfmt, vcnt = struct.unpack_from("<4s4sIIII", vh, 0)
        if vm != b"_L1G" or vsz != total_new_sz or vhs != new_hdr_sz or vcnt != new_cnt:
            raise RuntimeError("BGM self-verify header mismatch")
        voffs = struct.unpack_from(f"<{vcnt}I", vh, 24)
        for tid in (0, 39, 40, 41, 42):
            vf.seek(voffs[tid])
            if vf.read(4) != b"KOVS":
                raise RuntimeError(f"Track {tid} missing KOVS magic")

    elapsed = round(time.perf_counter() - t0, 2)
    manifest = {
        "out_bgm": str(args.out_bgm),
        "out_bgm_bytes": total_new_sz,
        "header_size": new_hdr_sz,
        "track_count": new_cnt,
        "loudness_contract": {
            "reference": "stock PC stage BGM tracks 0..11 (mean -13.0 LUFS, peak 0.0 dBFS)",
            "target_lufs": args.target_lufs,
            "target_peak_db": args.target_peak_db,
            "downmix": "explicit ITU 5.1->stereo (0.707 FC/BL/BR), LFE dropped, NO matrix normalization",
        },
        "extra_tracks": extra_meta,
        "elapsed_seconds": elapsed,
    }
    args.manifest.parent.mkdir(parents=True, exist_ok=True)
    args.manifest.write_text(json.dumps(manifest, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    print(f"OK: {args.out_bgm.name} ({new_cnt} tracks, hdr={new_hdr_sz}B, {total_new_sz / (1024*1024):.2f} MB) built & verified in {elapsed}s!")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
