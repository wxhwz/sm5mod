#!/usr/bin/env python3
"""
build_movies_en.py - Phase 9E Offline 63-Movie EN PS2 Special -> H.265 MP4 Pipeline

Extracts all 63 official English-dubbed PS2 Special cutscenes (movie193..255):
  - 193..232 -> LINKMOV1[id - 93]  (entries 100..139: Zhang He, Cao Pi, Taishi Ci, Ling Tong)
  - 233..252 -> LINKMOV0[id - 140] (entries  93..112: Ma Chao, Yueying)
  - 253..255 -> LINKMOV0[id - 140] (entries 113..115: 3 Special in-battle cutscenes)

Demuxes the native PS2 0xBD Private Stream 1 substream 0xFF 0x90 0x00 0x00
(16-bit byte-swapped 48 kHz 5.1 448 kbps Dolby Digital AC-3 -> ATSC A/52 0x0B77)
and transcodes to compact, high-fidelity HEVC (640x336 anamorphic DAR 16:9 via
SAR 14/15, BT.601 -> BT.709, 60000/1001 fps, libx265 slow crf 20) + 5.1 AAC 320k.

Outputs strictly under _sm5mod/movies_en/movie193..255.mp4 (and movies_en_manifest.json).
NEVER writes to <EN_PC_DIR>/movie/ (preserves stock movie194..203.wmv).

Usage:
  python tools/port_assets/build_movies_en.py [--workers 4] [--force] [--ids 193-255]
"""

from __future__ import annotations

import argparse
import concurrent.futures
import hashlib
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from typing import Dict, List, Optional, Tuple, Union

SCRIPT_DIR = Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

try:
    from .common_constants import (
        DEFAULT_FFMPEG,
        DEFAULT_FFPROBE,
        DEFAULT_PC_EN_DIR,
        DEFAULT_PS2_EN_DIR as DEFAULT_PS2_DIR,
        REPO_ROOT,
    )
    from .iso_source import VirtualSource
except ImportError:
    from common_constants import (  # noqa: E402
        DEFAULT_FFMPEG,
        DEFAULT_FFPROBE,
        DEFAULT_PC_EN_DIR,
        DEFAULT_PS2_EN_DIR as DEFAULT_PS2_DIR,
        REPO_ROOT,
    )
    from iso_source import VirtualSource  # noqa: E402

DEFAULT_OUT_DIR = REPO_ROOT / "movies_en"
DEFAULT_MANIFEST = DEFAULT_OUT_DIR / "movies_en_manifest.json"


def resolve_tool_bin(pref: Optional[Path], fallback_name: str) -> str:
    if pref is not None and pref.exists():
        return str(pref)
    found = shutil.which(fallback_name)
    if found:
        return found
    raise FileNotFoundError(f"Missing {fallback_name} (checked {pref} and PATH)")

# ============================================================================
# Single source of truth: SP movie encode profile (matches TW M5 native-res)
# ============================================================================
MOVIE_NATIVE_RES = True
MOVIE_SRC_W, MOVIE_SRC_H = 640, 336
MOVIE_TARGET_W, MOVIE_TARGET_H = 1280, 720
MOVIE_SAR = "14/15"
MOVIE_SAR_PROBE = "14:15"
MOVIE_X265_PRESET = "slow"
MOVIE_X265_CRF = "20"
MOVIE_X265_PARAMS = "aq-mode=3:strong-intra-smoothing=0:log-level=error"
MOVIE_AUDIO_BITRATE = "320k"
MOVIE_AUDIO_TARGET_BPS = 320_000


def movie_expected_size() -> Tuple[int, int]:
    return (MOVIE_SRC_W, MOVIE_SRC_H) if MOVIE_NATIVE_RES else (MOVIE_TARGET_W, MOVIE_TARGET_H)


class Ps2MovieArchives:
    """Thread-safe read-only PS2 SM4L LINKMOV0 / LINKMOV1 archive reader (.iso DVD9 or directory)."""

    def __init__(self, ps2_source: Union[VirtualSource, Path, str]):
        self.source = VirtualSource.from_any(ps2_source).resolve_usrdir("ps2")
        self.ps2_dir = self.source.root_path
        self.arcs: Dict[int, Tuple[str, List[Tuple[int, int, int]]]] = {}
        for arc_id, base in ((0, "LINKMOV0"), (1, "LINKMOV1")):
            idx_name = f"{base}.IDX"
            bin_name = f"{base}.BIN"
            idx_raw = self.source.read_bytes(idx_name)
            magic, cnt, tot_sec, _unk = struct.unpack_from("<4sIII", idx_raw, 0)
            if magic != b"SM4L":
                raise ValueError(f"{self.source.display_name}/{idx_name}: bad magic {magic!r}")
            if len(idx_raw) != 16 + cnt * 16:
                raise ValueError(f"{self.source.display_name}/{idx_name}: size {len(idx_raw)} != {16 + cnt * 16}")
            bin_sz = self.source.file_size(bin_name)
            if bin_sz != tot_sec * 2048:
                raise ValueError(f"{self.source.display_name}/{bin_name}: size {bin_sz} != {tot_sec * 2048}")
            entries: List[Tuple[int, int, int]] = []
            sum_sec = 0
            for i in range(cnt):
                st, nsec, nb, _ = struct.unpack_from("<4I", idx_raw, 16 + i * 16)
                entries.append((st, nsec, nb))
                sum_sec += nsec
            if sum_sec != tot_sec:
                raise ValueError(f"{self.source.display_name}/{idx_name}: sum_sec {sum_sec} != tot_sec {tot_sec}")
            self.arcs[arc_id] = (bin_name, entries)

    @staticmethod
    def map_movie_id(movie_id: int) -> Tuple[int, int]:
        """Exact PS2 Special DVD-9 dual-layer interleaved dispatch."""
        if movie_id < 3:
            return (0, movie_id)
        if movie_id < 103:
            return (1, movie_id - 3)
        if movie_id < 193:
            return (0, movie_id - 100)
        if movie_id < 233:
            return (1, movie_id - 93)
        if movie_id < 256:
            return (0, movie_id - 140)
        raise ValueError(f"Unsupported movie_id {movie_id}")

    def read_pss(self, movie_id: int) -> Tuple[int, int, bytes]:
        arc_id, entry_idx = self.map_movie_id(movie_id)
        bin_name, entries = self.arcs[arc_id]
        st, _nsec, nb = entries[entry_idx]
        data = self.source.read_slice(bin_name, st * 2048, nb)
        if len(data) != nb or data[:4] != b"\x00\x00\x01\xba":
            raise ValueError(f"movie {movie_id} (MOV{arc_id}[{entry_idx}]): invalid MPEG-PS pack header")
        return arc_id, entry_idx, data


def demux_pss_ac3_51(pss_data: bytes, movie_id: int) -> bytes:
    """Demux PS2 0xBD private stream 1 substream 0xFF 0x90 0x00 0x00 and 16-bit byte-swap -> AC-3 5.1."""
    raw = bytearray()
    pos = 0
    n = len(pss_data)
    while True:
        p = pss_data.find(b"\x00\x00\x01\xbd", pos)
        if p < 0 or p + 9 > n:
            break
        pes_len = struct.unpack_from(">H", pss_data, p + 4)[0]
        hlen = pss_data[p + 8]
        pay_off = p + 9 + hlen
        pay_end = p + 6 + pes_len
        if pay_end > n:
            break
        if pay_off + 4 <= pay_end and pss_data[pay_off : pay_off + 4] == b"\xff\x90\x00\x00":
            raw.extend(pss_data[pay_off + 4 : pay_end])
        pos = pay_end
    if len(raw) < 2048:
        raise ValueError(f"movie {movie_id}: missing 0xFF900000 5.1 AC-3 audio stream (got {len(raw)} B)")
    even_len = len(raw) & ~1
    swapped = bytearray(even_len)
    swapped[0::2] = raw[1:even_len:2]
    swapped[1::2] = raw[0:even_len:2]
    if swapped[:2] != b"\x0b\x77":
        raise ValueError(f"movie {movie_id}: byte-swapped AC-3 bad syncword {swapped[:4].hex()}")
    return bytes(swapped)


def probe_mp4_profile(mp4_path: Path, ffprobe_bin: Optional[Path] = None) -> Optional[dict]:
    """Validate an MP4 against the exact target HEVC + 5.1 AAC encode profile via ffprobe."""
    if not mp4_path.exists() or mp4_path.stat().st_size < 400_000:
        return None
    ffprobe_cmd = resolve_tool_bin(ffprobe_bin if ffprobe_bin is not None else DEFAULT_FFPROBE, "ffprobe")
    pr = subprocess.run(
        [
            ffprobe_cmd,
            "-v", "error",
            "-show_entries",
            "format=duration:stream=codec_type,codec_name,codec_tag_string,pix_fmt,color_space,color_primaries,color_transfer,width,height,sample_aspect_ratio,r_frame_rate,channels,sample_rate,bit_rate",
            "-of", "json",
            str(mp4_path),
        ],
        capture_output=True,
        text=True,
    )
    if pr.returncode != 0:
        return None
    try:
        info = json.loads(pr.stdout)
    except json.JSONDecodeError:
        return None
    streams = info.get("streams", [])
    vstreams = [s for s in streams if s.get("codec_type") == "video"]
    astreams = [s for s in streams if s.get("codec_type") == "audio"]
    if len(vstreams) != 1 or len(astreams) != 1:
        return None
    vs, as_ = vstreams[0], astreams[0]
    ew, eh = movie_expected_size()
    if vs.get("codec_name") != "hevc" or vs.get("width") != ew or vs.get("height") != eh:
        return None
    if vs.get("pix_fmt") != "yuv420p" or vs.get("codec_tag_string") != "hvc1":
        return None
    if vs.get("color_space") != "bt709":
        return None
    if MOVIE_NATIVE_RES and vs.get("sample_aspect_ratio") != MOVIE_SAR_PROBE:
        return None
    if vs.get("r_frame_rate") != "60000/1001":
        return None
    if as_.get("codec_name") != "aac" or as_.get("channels") != 6 or str(as_.get("sample_rate")) != "48000":
        return None
    try:
        abps = int(as_.get("bit_rate", 0))
    except (TypeError, ValueError):
        return None
    if abs(abps - MOVIE_AUDIO_TARGET_BPS) > 50_000:
        return None
    dur = float(info.get("format", {}).get("duration", 0.0))
    if dur <= 1.0:
        return None
    return {
        "width": ew,
        "height": eh,
        "sar": vs.get("sample_aspect_ratio"),
        "fps": vs.get("r_frame_rate"),
        "channels": as_.get("channels"),
        "sample_rate": int(as_.get("sample_rate")),
        "audio_bps": abps,
        "duration_sec": round(dur, 3),
    }


def transcode_one_movie(
    movie_id: int,
    ps2_dir: Union[VirtualSource, Path, str],
    out_dir: Path,
    force: bool = False,
    ffmpeg_bin: Optional[Path] = None,
    ffprobe_bin: Optional[Path] = None,
    ps2_archives: Optional[Ps2MovieArchives] = None,
) -> dict:
    out_mp4 = out_dir / f"movie{movie_id:03d}.mp4"
    arc_id, entry_idx = Ps2MovieArchives.map_movie_id(movie_id)

    if not force:
        existing = probe_mp4_profile(out_mp4, ffprobe_bin=ffprobe_bin)
        if existing is not None:
            return {
                "movie_id": movie_id,
                "file": out_mp4.name,
                "src": f"LINKMOV{arc_id}[{entry_idx}]",
                "mp4_bytes": out_mp4.stat().st_size,
                "sha256": hashlib.sha256(out_mp4.read_bytes()).hexdigest(),
                "skipped": True,
                **existing,
            }

    ffmpeg_cmd = resolve_tool_bin(ffmpeg_bin if ffmpeg_bin is not None else DEFAULT_FFMPEG, "ffmpeg")
    arcs = ps2_archives if ps2_archives is not None else Ps2MovieArchives(ps2_dir)
    arc_id, entry_idx, pss_data = arcs.read_pss(movie_id)
    ac3_bytes = demux_pss_ac3_51(pss_data, movie_id)

    with tempfile.TemporaryDirectory(prefix=f"sm5en_mov{movie_id}_") as td:
        tdp = Path(td)
        pss_p = tdp / f"m{movie_id:03d}.pss"
        ac3_p = tdp / f"m{movie_id:03d}.ac3"
        tmp_mp4 = out_dir / f"movie{movie_id:03d}.tmp.mp4"
        pss_p.write_bytes(pss_data)
        ac3_p.write_bytes(ac3_bytes)

        if MOVIE_NATIVE_RES:
            vf = (
                f"scale={MOVIE_SRC_W}:{MOVIE_SRC_H}:flags=neighbor:"
                "in_color_matrix=bt601:out_color_matrix=bt709,"
                f"fps=60000/1001,setsar={MOVIE_SAR}"
            )
        else:
            vf = (
                f"scale={MOVIE_TARGET_W}:{MOVIE_TARGET_H}:flags=lanczos:"
                "in_color_matrix=bt601:out_color_matrix=bt709,"
                "unsharp=3:3:0.35:3:3:0.0,"
                "fps=60000/1001,setsar=1"
            )

        cmd = [
            ffmpeg_cmd, "-y", "-v", "error",
            "-i", str(pss_p),
            "-f", "ac3", "-i", str(ac3_p),
            "-map", "0:v:0", "-map", "1:a:0",
            "-vf", vf,
            "-c:v", "libx265",
            "-preset", MOVIE_X265_PRESET,
            "-crf", MOVIE_X265_CRF,
            "-pix_fmt", "yuv420p",
            "-x265-params", MOVIE_X265_PARAMS,
            "-tag:v", "hvc1",
            "-color_primaries", "bt709",
            "-color_trc", "bt709",
            "-colorspace", "bt709",
            "-c:a", "aac", "-b:a", MOVIE_AUDIO_BITRATE, "-ar", "48000", "-ac", "6",
            "-shortest",
            "-movflags", "+faststart",
            str(tmp_mp4),
        ]
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode != 0:
            if tmp_mp4.exists():
                tmp_mp4.unlink()
            raise RuntimeError(f"ffmpeg failed on movie{movie_id:03d}: {r.stderr.strip()}")
        os.replace(tmp_mp4, out_mp4)

    probed = probe_mp4_profile(out_mp4, ffprobe_bin=ffprobe_bin)
    if probed is None:
        raise RuntimeError(f"Post-encode ffprobe validation failed for {out_mp4}")

    return {
        "movie_id": movie_id,
        "file": out_mp4.name,
        "src": f"LINKMOV{arc_id}[{entry_idx}]",
        "pss_bytes": len(pss_data),
        "ac3_bytes": len(ac3_bytes),
        "mp4_bytes": out_mp4.stat().st_size,
        "sha256": hashlib.sha256(out_mp4.read_bytes()).hexdigest(),
        "skipped": False,
        **probed,
    }


def parse_id_spec(spec: str) -> List[int]:
    ids: List[int] = []
    for part in spec.split(","):
        part = part.strip()
        if not part:
            continue
        if "-" in part:
            lo, hi = part.split("-", 1)
            ids.extend(range(int(lo), int(hi) + 1))
        else:
            ids.append(int(part))
    return sorted(set(ids))


def main() -> int:
    ap = argparse.ArgumentParser(description="Build 63 EN PS2 Special cutscenes (movies_en/movie193..255.mp4)")
    ap.add_argument("--pc-dir", type=Path, default=DEFAULT_PC_EN_DIR, help="EN PC directory (used to guard against overwriting stock movie/)")
    ap.add_argument("--ps2-dir", type=Path, default=DEFAULT_PS2_DIR, help="PS2 Special EN directory or DVD9 .iso")
    ap.add_argument("--out-dir", type=Path, default=DEFAULT_OUT_DIR)
    ap.add_argument("--manifest", type=Path, default=None, help="Manifest path (default: <out-dir>/movies_en_manifest.json)")
    ap.add_argument("--ffmpeg", type=Path, default=DEFAULT_FFMPEG)
    ap.add_argument("--ffprobe", type=Path, default=DEFAULT_FFPROBE)
    ap.add_argument("--workers", type=int, default=4)
    ap.add_argument("--ids", type=str, default="193-255", help="Movie IDs to encode (default: 193-255)")
    ap.add_argument("--force", action="store_true", help="Re-encode even if valid MP4 already exists")
    args = ap.parse_args()

    manifest_path = args.manifest if args.manifest is not None else (args.out_dir / "movies_en_manifest.json")
    out_resolved = args.out_dir.resolve()
    manifest_resolved = manifest_path.resolve()
    stock_resolved = (args.pc_dir / "movie").resolve()
    if out_resolved.is_relative_to(stock_resolved):
        raise ValueError(f"REFUSING to write into stock EN PC movie directory: {out_resolved}")
    if manifest_resolved.is_relative_to(stock_resolved):
        raise ValueError(f"REFUSING to write manifest into stock EN PC movie directory: {manifest_resolved}")

    ids = parse_id_spec(args.ids)
    for mid in ids:
        if not (193 <= mid <= 255):
            raise ValueError(f"Movie ID {mid} outside Special range [193..255]")

    args.out_dir.mkdir(parents=True, exist_ok=True)
    t0 = time.perf_counter()
    print(f"[MOVIES-EN] Encoding {len(ids)} EN PS2 Special cutscenes -> {args.out_dir} (workers={args.workers})...")

    shared_arcs: Optional[Ps2MovieArchives] = None
    if args.force or any(probe_mp4_profile(args.out_dir / f"movie{mid:03d}.mp4", ffprobe_bin=args.ffprobe) is None for mid in ids):
        shared_arcs = Ps2MovieArchives(args.ps2_dir)

    results: List[dict] = []
    done = 0
    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, args.workers)) as pool:
        futs = {
            pool.submit(
                transcode_one_movie,
                mid,
                args.ps2_dir,
                args.out_dir,
                args.force,
                args.ffmpeg,
                args.ffprobe,
                shared_arcs,
            ): mid
            for mid in ids
        }
        for fut in concurrent.futures.as_completed(futs):
            res = fut.result()
            results.append(res)
            done += 1
            tag = "SKIP" if res["skipped"] else "ENC "
            print(
                f"  [{done:2d}/{len(ids)}] {tag} {res['file']} ({res['src']}) "
                f"{res['mp4_bytes'] / (1024 * 1024):5.2f} MB | {res['duration_sec']:5.1f}s"
            )

    results.sort(key=lambda r: r["movie_id"])
    total_bytes = sum(r["mp4_bytes"] for r in results)
    elapsed = round(time.perf_counter() - t0, 2)

    if ids == list(range(193, 256)) or manifest_path.exists():
        merged_by_id: Dict[int, dict] = {}
        if ids != list(range(193, 256)) and manifest_path.exists():
            prev = json.loads(manifest_path.read_text(encoding="utf-8"))
            for item in prev.get("movies", []):
                if "movie_id" in item:
                    merged_by_id[int(item["movie_id"])] = item
        for r in results:
            merged_by_id[int(r["movie_id"])] = r
        final_movies = [merged_by_id[k] for k in sorted(merged_by_id)]
        final_total_bytes = sum(int(m["mp4_bytes"]) for m in final_movies)
        manifest = {
            "schema": "sm5mod_movies_en_v1",
            "ps2_source": str(args.ps2_dir),
            "out_dir": str(args.out_dir),
            "profile": {
                "native_res": MOVIE_NATIVE_RES,
                "size": list(movie_expected_size()),
                "sar": MOVIE_SAR,
                "fps": "60000/1001",
                "vcodec": "libx265",
                "preset": MOVIE_X265_PRESET,
                "crf": MOVIE_X265_CRF,
                "acodec": "aac",
                "audio_bitrate": MOVIE_AUDIO_BITRATE,
                "channels": 6,
                "sample_rate": 48000,
            },
            "total_movies": len(final_movies),
            "total_bytes": final_total_bytes,
            "elapsed_seconds": elapsed,
            "movies": final_movies,
        }
        manifest_path.parent.mkdir(parents=True, exist_ok=True)
        manifest_path.write_text(json.dumps(manifest, indent=2, ensure_ascii=False), encoding="utf-8")

    print(
        f"\nOK: {len(results)} movies ({total_bytes / (1024 * 1024):.1f} MiB) "
        f"ready in {args.out_dir} ({elapsed}s)!"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
