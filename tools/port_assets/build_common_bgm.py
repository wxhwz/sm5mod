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
import os
import struct
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor, as_completed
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
    PC_REGION_PROFILES,
)
from common_readers import wrap_kovs  # noqa: E402
from iso_source import VirtualSource, validate_ps3_source_decrypted  # noqa: E402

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
    if val is None or not math.isfinite(val) or val <= -69.5:
        # Safe fallback for ultra-short clips where ITU-R BS.1770 gating drops all blocks:
        # ITU-R BS.1770 sums per-channel mean-square powers -> +10*log10(ch) over interleaved RMS.
        a = array.array("f")
        a.frombytes(pcm)
        if not a:
            return -70.0
        rms = math.sqrt(sum(x * x for x in a) / len(a))
        return (20.0 * math.log10(rms) + 10.0 * math.log10(max(1, ch)) - 0.691) if rms > 1e-9 else -70.0
    return val


def _is_iso_image_file(p: Path) -> bool:
    """Return True if regular file p is an ISO9660/PS3Dec disc image (incl. .iso, .iso.dec, .img)."""
    if not p.is_file():
        return False
    if p.suffix.lower() in (".iso", ".dec", ".img"):
        return True
    try:
        sz = p.stat().st_size
        if sz >= 17 * 2048:
            with open(p, "rb") as f:
                f.seek(16 * 2048 + 1)
                if f.read(5) == b"CD001":
                    return True
    except OSError:
        pass
    return False


def _detect_pc_region_shallow(dir_path: Path) -> Optional[str]:
    """Non-recursive, case-insensitive top-level check for PC LINKDATA_<LANG>.IDX/BIN."""
    if not dir_path.is_dir():
        return None
    try:
        names = {ent.name.upper() for ent in os.scandir(dir_path) if ent.is_file()}
    except OSError:
        return None
    for region, prof in PC_REGION_PROFILES.items():
        pref = prof["prefix"].upper()
        if f"{pref}.IDX" in names and f"{pref}.BIN" in names:
            return region
    return None


def _detect_pc_region_from_source(pc_root: VirtualSource) -> Optional[str]:
    if not pc_root.is_iso:
        return _detect_pc_region_shallow(pc_root.root_path)
    for region, prof in PC_REGION_PROFILES.items():
        pref = prof["prefix"]
        if pc_root.exists(f"{pref}.IDX") and pc_root.exists(f"{pref}.BIN"):
            return region
    return None


def resolve_bgm_source(
    src_path: Path,
    *,
    is_ps3: bool,
) -> Tuple[VirtualSource, str, Optional[str]]:
    """Resolve a BGMLink.g1l from a direct .g1l file, directory, or disc image (.iso/.iso.dec).

    Returns (virtual_source, rel_path_in_vs, detected_pc_region_or_None).
    """
    p = Path(src_path)

    # Legacy compatibility: pre-10E build_all.py passed <ps3_dir>/sound/bgm/BGMLink.g1l
    if (
        is_ps3
        and not p.exists()
        and p.name.lower() == "bgmlink.g1l"
        and p.parent.name.lower() == "bgm"
        and p.parent.parent.name.lower() == "sound"
    ):
        base = p.parent.parent.parent
        alt = base / "bgm" / "BGMLink.g1l"
        if alt.is_file():
            p = alt
        elif base.exists():
            p = base

    if p.is_file() and not _is_iso_image_file(p):
        vs = VirtualSource(p.parent)
        pc_region = None
        if not is_ps3:
            pc_region = _detect_pc_region_shallow(p.parent.parent)
            if pc_region is None:
                pc_region = _detect_pc_region_shallow(p.parent)
        return vs, p.name, pc_region

    root_vs = VirtualSource.from_any(p)
    if is_ps3:
        validate_ps3_source_decrypted(root_vs)
        vs = root_vs.resolve_usrdir("ps3")
        pc_region = None
    else:
        vs = root_vs.resolve_usrdir("pc")
        pc_region = _detect_pc_region_from_source(vs)

    for cand in ("bgm/BGMLink.g1l", "sound/bgm/BGMLink.g1l", "BGMLink.g1l"):
        if vs.exists(cand):
            return vs, cand, pc_region

    raise FileNotFoundError(
        f"Could not find BGMLink.g1l inside {vs.display_name} "
        f"(checked bgm/BGMLink.g1l, sound/bgm/BGMLink.g1l, BGMLink.g1l)"
    )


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
    ap.add_argument(
        "--pc-bgm",
        type=Path,
        default=None,
        help="Path to PC BGMLink.g1l or PC game directory (defaults to DEFAULT_PC_BGM unless --upgrade-stock-bgm-from-ps3)",
    )
    ap.add_argument(
        "--ps3-bgm",
        type=Path,
        default=DEFAULT_PS3_BGM,
        help="Path to PS3 BGMLink.g1l, PS3 USRDIR/root directory, or decrypted PS3 .iso/.iso.dec",
    )
    ap.add_argument("--pc-dir", type=Path, default=None, help="Optional PC game directory (overrides --pc-bgm)")
    ap.add_argument(
        "--ps3-dir",
        type=Path,
        default=None,
        help="Optional PS3 directory or decrypted .iso/.iso.dec (overrides --ps3-bgm)",
    )
    ap.add_argument("--out-bgm", type=Path, default=DEFAULT_OUT_BGM)
    ap.add_argument("--manifest", type=Path, default=DEFAULT_MANIFEST)
    ap.add_argument("--ffmpeg", type=Path, default=DEFAULT_FFMPEG)
    ap.add_argument("--ffprobe", type=Path, default=DEFAULT_FFPROBE)
    ap.add_argument("--quality", type=float, default=9.0)
    ap.add_argument("--target-lufs", type=float, default=TARGET_LUFS)
    ap.add_argument("--target-peak-db", type=float, default=TARGET_PEAK_DB)
    ap.add_argument(
        "--upgrade-stock-bgm-from-ps3",
        action="store_true",
        help="Also transcode stock tracks 0..39 from PS3 5.1 AT3+ (replaces PC stock 0..39)",
    )
    ap.add_argument("--workers", type=int, default=4, help="Parallel ffmpeg workers for track transcoding")
    args = ap.parse_args()

    t0 = time.perf_counter()

    ps3_input = args.ps3_dir if args.ps3_dir is not None else args.ps3_bgm

    ps3_vs, ps3_rel, _ = resolve_bgm_source(ps3_input, is_ps3=True)
    ps3_size = ps3_vs.file_size(ps3_rel)
    with ps3_vs.open_file(ps3_rel) as f:
        ps3_hdr24 = f.read(24)
        m3, _v3, _sz3, _h3, _f3, n3 = struct.unpack(">4s4sIIII", ps3_hdr24)
        if m3 != b"G1L_":
            raise ValueError(f"Unexpected PS3 BGMLink magic {m3!r}")
        ps3_offs = list(struct.unpack(f">{n3}I", f.read(n3 * 4)))

    pc_vs: Optional[VirtualSource] = None
    pc_rel: Optional[str] = None
    pc_region: Optional[str] = None
    pc_size = 0
    pc_cnt = 40
    pc_hdr_sz = 184
    ver = b"0000"
    pc_fmt = 0
    pc_offs: List[int] = []

    if not args.upgrade_stock_bgm_from_ps3:
        pc_input = args.pc_dir if args.pc_dir is not None else (args.pc_bgm if args.pc_bgm is not None else DEFAULT_PC_BGM)
        pc_vs, pc_rel, pc_region = resolve_bgm_source(pc_input, is_ps3=False)
        pc_size = pc_vs.file_size(pc_rel)
        with pc_vs.open_file(pc_rel) as f:
            pc_hdr24 = f.read(24)
            magic, ver, _pc_total_sz, pc_hdr_sz, pc_fmt, pc_cnt = struct.unpack("<4s4sIIII", pc_hdr24)
            if magic != b"_L1G" or pc_cnt != 40 or pc_hdr_sz != 184:
                raise ValueError(
                    f"Unexpected PC BGMLink header: magic={magic!r} cnt={pc_cnt} hdr_sz={pc_hdr_sz}"
                )
            pc_offs = list(struct.unpack(f"<{pc_cnt}I", f.read(pc_cnt * 4)))
    else:
        # In --upgrade-stock-bgm-from-ps3 mode, PC BGMLink.g1l is not needed;
        # validate any explicitly supplied --pc-dir / --pc-bgm without leaking DEFAULT_PC_TW_DIR.
        if args.pc_dir is not None:
            if not args.pc_dir.exists():
                raise FileNotFoundError(f"Explicit --pc-dir not found: {args.pc_dir}")
            pc_region = _detect_pc_region_shallow(args.pc_dir)
        elif args.pc_bgm is not None:
            pc_vs, pc_rel, pc_region = resolve_bgm_source(args.pc_bgm, is_ps3=False)
            with pc_vs.open_file(pc_rel) as f:
                pc_hdr24 = f.read(24)
                magic, ver, _pc_total_sz, pc_hdr_sz, pc_fmt, pc_cnt = struct.unpack("<4s4sIIII", pc_hdr24)
                if magic != b"_L1G" or pc_cnt != 40 or pc_hdr_sz != 184:
                    raise ValueError(
                        f"Unexpected PC BGMLink header: magic={magic!r} cnt={pc_cnt} hdr_sz={pc_hdr_sz}"
                    )

    def _transcode_one(pc_id: int, ps3_id: int, title: str) -> Tuple[int, bytes, dict]:
        if ps3_id >= n3:
            raise IndexError(f"PS3 BGMLink track {ps3_id} out of range (n3={n3})")
        off_s = ps3_offs[ps3_id]
        off_e = ps3_offs[ps3_id + 1] if ps3_id + 1 < n3 else ps3_size
        at3 = ps3_vs.read_slice(ps3_rel, off_s, off_e - off_s)
        kovs, meta = transcode_ps3_at3_to_kovs(
            at3, args.ffmpeg, args.quality, args.ffprobe, args.target_lufs, args.target_peak_db
        )
        meta["pc_track_id"] = pc_id
        meta["ps3_track_id"] = ps3_id
        meta["title"] = title
        if meta["out_peak_db"] > args.target_peak_db + 0.01:
            raise RuntimeError(f"track {pc_id} peak {meta['out_peak_db']} dBFS exceeds target")
        return pc_id, kovs, meta

    transcode_jobs: List[Tuple[int, int, str]] = []
    if args.upgrade_stock_bgm_from_ps3:
        for tid in range(40):
            transcode_jobs.append((tid, tid, f"Stock Track #{tid:02d} (PS3 #{tid})"))
    transcode_jobs.extend(DEFAULT_EXTRA_TRACKS)

    transcoded_blobs: Dict[int, bytes] = {}
    transcoded_meta: Dict[int, dict] = {}
    workers = max(1, min(args.workers, len(transcode_jobs)))
    print(
        f"[BGM] Transcoding {len(transcode_jobs)} PS3 tracks from {ps3_vs.display_name}/{ps3_rel} "
        f"(workers={workers}, upgrade_stock={args.upgrade_stock_bgm_from_ps3})..."
    )
    if workers == 1:
        for pc_id, ps3_id, title in transcode_jobs:
            tid, kovs, meta = _transcode_one(pc_id, ps3_id, title)
            transcoded_blobs[tid] = kovs
            transcoded_meta[tid] = meta
    else:
        with ThreadPoolExecutor(max_workers=workers) as ex:
            futs = {
                ex.submit(_transcode_one, pc_id, ps3_id, title): pc_id
                for pc_id, ps3_id, title in transcode_jobs
            }
            for fut in as_completed(futs):
                tid, kovs, meta = fut.result()
                transcoded_blobs[tid] = kovs
                transcoded_meta[tid] = meta

    extra_meta: List[dict] = []
    upgraded_stock_meta: List[dict] = []
    for pc_id, _ps3_id, _title in transcode_jobs:
        meta = transcoded_meta[pc_id]
        if pc_id < 40:
            upgraded_stock_meta.append(meta)
        else:
            extra_meta.append(meta)
            print(
                f"      track {pc_id}: {meta['kovs_bytes'] / (1024*1024):.2f} MB KOVS | "
                f"dur={meta['duration_sec']}s | loop={meta['loop_start_sample']} / {meta['trimmed_samples']} | "
                f"{meta['in_lufs']} -> {meta['out_lufs']} LUFS (gain {meta['applied_gain_db']:+.2f} dB, "
                f"peak {meta['out_peak_db']} dBFS)"
            )
    if upgraded_stock_meta:
        print(
            f"      upgraded {len(upgraded_stock_meta)} stock tracks (0..39) from PS3 AT3+ "
            f"(total {sum(m['kovs_bytes'] for m in upgraded_stock_meta) / (1024*1024):.2f} MB KOVS)"
        )

    new_cnt = max(pc_cnt, max(transcoded_blobs.keys()) + 1)
    new_hdr_sz = 24 + new_cnt * 4
    args.out_bgm.parent.mkdir(parents=True, exist_ok=True)

    if args.upgrade_stock_bgm_from_ps3:
        cursor = (new_hdr_sz + 15) & ~15
        pad_after_hdr = cursor - new_hdr_sz
        new_offs = []
        track_chunks: List[Tuple[int, bytes]] = []
        for tid in range(new_cnt):
            blob = transcoded_blobs[tid]
            new_offs.append(cursor)
            track_chunks.append((cursor, blob))
            cursor = (cursor + len(blob) + 15) & ~15
        total_new_sz = cursor
        print(
            f"[BGM] Writing {args.out_bgm} ({total_new_sz / (1024*1024):.2f} MB, "
            f"{new_cnt} PS3-sourced tracks, hdr_sz={new_hdr_sz}B)..."
        )
        with open(args.out_bgm, "wb") as out_f:
            out_f.write(struct.pack("<4s4sIIII", b"_L1G", ver, total_new_sz, new_hdr_sz, pc_fmt, new_cnt))
            out_f.write(struct.pack(f"<{new_cnt}I", *new_offs))
            if pad_after_hdr:
                out_f.write(b"\x00" * pad_after_hdr)
            for off, blob in track_chunks:
                if out_f.tell() != off:
                    raise RuntimeError(f"BGM write cursor mismatch: {out_f.tell()} != {off}")
                out_f.write(blob)
                pad = (-out_f.tell()) & 0xF
                if pad:
                    out_f.write(b"\x00" * pad)
            if out_f.tell() != total_new_sz:
                raise RuntimeError(f"BGM final size mismatch: {out_f.tell()} != {total_new_sz}")
        stock_tracks_source = "ps3_upgrade"
    else:
        assert pc_vs is not None and pc_rel is not None
        hdr_delta = new_hdr_sz - pc_hdr_sz
        stock_body_sz = pc_size - pc_hdr_sz

        new_offs = [o + hdr_delta for o in pc_offs]
        cursor = new_hdr_sz + stock_body_sz
        pad_after_stock = (-cursor) & 0xF
        cursor += pad_after_stock

        appended_chunks: List[Tuple[int, bytes]] = []
        for tid in range(pc_cnt, new_cnt):
            blob = transcoded_blobs[tid]
            new_offs.append(cursor)
            appended_chunks.append((cursor, blob))
            cursor = (cursor + len(blob) + 15) & ~15

        total_new_sz = cursor
        print(
            f"[BGM] Writing {args.out_bgm} ({total_new_sz / (1024*1024):.2f} MB, "
            f"{new_cnt} tracks, hdr_sz={new_hdr_sz}B)..."
        )
        with open(args.out_bgm, "wb") as out_f:
            out_f.write(struct.pack("<4s4sIIII", b"_L1G", ver, total_new_sz, new_hdr_sz, pc_fmt, new_cnt))
            out_f.write(struct.pack(f"<{new_cnt}I", *new_offs))
            with pc_vs.open_file(pc_rel) as in_f:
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
        stock_tracks_source = f"pc_stock_{pc_region}" if pc_region else "pc_stock"

    with open(args.out_bgm, "rb") as vf:
        vh = vf.read(new_hdr_sz)
        vm, _vv, vsz, vhs, _vfmt, vcnt = struct.unpack_from("<4s4sIIII", vh, 0)
        if vm != b"_L1G" or vsz != total_new_sz or vhs != new_hdr_sz or vcnt != new_cnt:
            raise RuntimeError("BGM self-verify header mismatch")
        voffs = struct.unpack_from(f"<{vcnt}I", vh, 24)
        for tid in range(vcnt):
            vf.seek(voffs[tid])
            if vf.read(4) != b"KOVS":
                raise RuntimeError(f"Track {tid} missing KOVS magic")

    elapsed = round(time.perf_counter() - t0, 2)
    manifest = {
        "out_bgm": str(args.out_bgm),
        "out_bgm_bytes": total_new_sz,
        "header_size": new_hdr_sz,
        "track_count": new_cnt,
        "stock_tracks_source": stock_tracks_source,
        "pc_region": pc_region,
        "loudness_contract": {
            "reference": "stock PC stage BGM tracks 0..11 (mean -13.0 LUFS, peak 0.0 dBFS)",
            "target_lufs": args.target_lufs,
            "target_peak_db": args.target_peak_db,
            "downmix": "explicit ITU 5.1->stereo (0.707 FC/BL/BR), LFE dropped, NO matrix normalization",
        },
        "extra_tracks": extra_meta,
        "elapsed_seconds": elapsed,
    }
    if upgraded_stock_meta:
        manifest["upgraded_stock_tracks"] = upgraded_stock_meta
    args.manifest.parent.mkdir(parents=True, exist_ok=True)
    args.manifest.write_text(json.dumps(manifest, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    print(
        f"OK: {args.out_bgm.name} ({new_cnt} tracks, stock={stock_tracks_source}, "
        f"hdr={new_hdr_sz}B, {total_new_sz / (1024*1024):.2f} MB) built & verified in {elapsed}s!"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
