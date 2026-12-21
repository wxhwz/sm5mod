#!/usr/bin/env python3
"""
build_all.py - Unified Multi-Language PortPak Asset Pipeline Orchestrator for _sm5mod

Orchestrates self-contained offline asset builds with zero _portmod dependency and
zero redundant single-owner rebuilds:
  - --target common : Layer 1 pure neutral packs (packs/: 4 .portpak [447 entries] +
                      43-track BGMLink_ext.g1l) + 22 lossless work/shared_art/ assets
  - --target tw     : Layer 2 Traditional Chinese packs (packs_tw/: 5 .portpak [109 entries] +
                      638-clip voice_ext.bin)
  - --target en     : Layer 2 English packs (packs_en/: 5 .portpak [109 entries] +
                      638-clip voice_ext.bin + optional 63 movies_en/*.mp4) — 100% independent of TW!
  - --target all    : common -> tw -> en

Runs verify_packs.py --target <target> automatically upon completion unless --skip-verify is set.
"""

from __future__ import annotations

import argparse
import os
import subprocess
import sys
import time
from pathlib import Path
from typing import List, Tuple

SCRIPT_DIR = Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

try:
    from .common_constants import (
        DEFAULT_AI_PYTHON,
        DEFAULT_AI_UI_MODEL,
        DEFAULT_FFMPEG,
        DEFAULT_FFPROBE,
        DEFAULT_HD_UI_PAK,
        DEFAULT_PACKS_DIR,
        DEFAULT_PACKS_EN_DIR,
        DEFAULT_PACKS_TW_DIR,
        DEFAULT_PC_EN_DIR,
        DEFAULT_PC_TW_DIR,
        DEFAULT_PS2_EN_DIR,
        DEFAULT_PS2_TW_DIR,
        DEFAULT_PS3_EU_DIR,
        DEFAULT_PS3_TW_DIR,
        DEFAULT_PSP_TW_DIR,
        DEFAULT_REF_LD_DIR,
        DEFAULT_SHARED_ART_DIR,
        DEFAULT_TEXCONV,
        DEFAULT_WORK_DIR,
        REPO_ROOT,
    )
except ImportError:
    from common_constants import (  # noqa: E402
        DEFAULT_AI_PYTHON,
        DEFAULT_AI_UI_MODEL,
        DEFAULT_FFMPEG,
        DEFAULT_FFPROBE,
        DEFAULT_HD_UI_PAK,
        DEFAULT_PACKS_DIR,
        DEFAULT_PACKS_EN_DIR,
        DEFAULT_PACKS_TW_DIR,
        DEFAULT_PC_EN_DIR,
        DEFAULT_PC_TW_DIR,
        DEFAULT_PS2_EN_DIR,
        DEFAULT_PS2_TW_DIR,
        DEFAULT_PS3_EU_DIR,
        DEFAULT_PS3_TW_DIR,
        DEFAULT_PSP_TW_DIR,
        DEFAULT_REF_LD_DIR,
        DEFAULT_SHARED_ART_DIR,
        DEFAULT_TEXCONV,
        DEFAULT_WORK_DIR,
        REPO_ROOT,
    )


def _format_cmd(cmd: List[str]) -> str:
    return " ".join(f'"{c}"' if (" " in c and not c.startswith('"')) else c for c in cmd)


def _build_plan(args: argparse.Namespace) -> List[Tuple[str, List[str]]]:
    py = sys.executable
    steps: List[Tuple[str, List[str]]] = []

    run_common = args.target in ("common", "all")
    run_tw = args.target in ("tw", "all")
    run_en = args.target in ("en", "all")

    if run_common:
        if not args.skip_bgm:
            steps.append((
                "L1: BGMLink_ext.g1l (43 tracks)",
                [
                    py, str(SCRIPT_DIR / "build_common_bgm.py"),
                    "--pc-bgm", str(args.pc_tw_dir / "bgm" / "BGMLink.g1l"),
                    "--ps3-bgm", str(args.ps3_tw_dir / "sound" / "bgm" / "BGMLink.g1l"),
                    "--out-bgm", str(args.packs_dir / "BGMLink_ext.g1l"),
                    "--manifest", str(args.packs_dir / "bgm_manifest.json"),
                    "--ffmpeg", str(args.ffmpeg),
                    "--ffprobe", str(args.ffprobe),
                ],
            ))

        steps.append((
            "L1: audio_sfx.portpak (10 entries)",
            [
                py, str(SCRIPT_DIR / "build_common_audio_sfx.py"),
                "--pc-dir", str(args.pc_tw_dir),
                "--ps3-dir", str(args.ps3_tw_dir),
                "--ps2-dir", str(args.ps2_tw_dir),
                "--out-pak", str(args.packs_dir / "audio_sfx.portpak"),
                "--manifest", str(args.packs_dir / "audio_sfx_manifest.json"),
            ],
        ))

        if not args.skip_maps:
            steps.append((
                "L1: maps_hd.portpak (364 entries, S23..S34 incl. S27 Jieting)",
                [
                    py, str(SCRIPT_DIR / "build_common_maps.py"),
                    "--pc-dir", str(args.pc_tw_dir),
                    "--ps3-dir", str(args.ps3_tw_dir),
                    "--ps2-dir", str(args.ps2_tw_dir),
                    "--texconv", str(args.texconv),
                    "--out", str(args.packs_dir / "maps_hd.portpak"),
                    "--manifest", str(args.packs_dir / "maps_manifest.json"),
                ],
            ))

        mv_cmd = [
            py, str(SCRIPT_DIR / "build_common_movesets.py"),
            "--pc-dir", str(args.pc_tw_dir),
            "--ps3-dir", str(args.ps3_tw_dir),
            "--ps2-dir", str(args.ps2_tw_dir),
            "--psp-dir", str(args.psp_tw_dir),
            "--ref-linkdata-dir", str(args.ref_linkdata_dir),
            "--hd-ui-pak", str(args.hd_ui_pak),
            "--texconv", str(args.texconv),
            "--ai-python", str(args.ai_python),
            "--ai-model", str(args.ai_model),
            "--card-cache", str(args.work_dir / "cache" / "wpn_cards"),
            "--shared-art-dir", str(args.shared_art_dir),
            "--out-pak", str(args.packs_dir / "movesets_hd.portpak"),
            "--manifest", str(args.packs_dir / "movesets_manifest.json"),
        ]
        if args.no_ai:
            mv_cmd.append("--no-ai")
        steps.append(("L1: movesets_hd.portpak (59 entries, 299-row BulletData) + 13 SP shared_art", mv_cmd))

        mh_cmd = [
            py, str(SCRIPT_DIR / "build_common_menghuo.py"),
            "--pc-dir", str(args.pc_tw_dir),
            "--ps2-dir", str(args.ps2_tw_dir),
            "--ps3-dir", str(args.ps3_tw_dir),
            "--psp-dir", str(args.psp_tw_dir),
            "--texconv", str(args.texconv),
            "--ai-python", str(args.ai_python),
            "--ai-model", str(args.ai_model),
            "--cache-dir", str(args.work_dir / "cache" / "mh_common"),
            "--shared-art-dir", str(args.shared_art_dir),
            "--out-pak", str(args.packs_dir / "menghuo_hd.portpak"),
            "--manifest", str(args.packs_dir / "menghuo_manifest.json"),
        ]
        if args.no_ai:
            mh_cmd.append("--no-ai")
        steps.append(("L1: menghuo_hd.portpak (14 entries incl. #17) + 9 MH shared_art", mh_cmd))

    if run_tw:
        tw_camp45 = args.work_dir / "tw_camp_tex45.bin"
        tw_st37 = args.work_dir / "tw_station_tex37.bin"
        tw_mh_voi = args.work_dir / "tw_mh_voices_53.bin"

        tw_mm_cmd = [
            py, str(SCRIPT_DIR / "build_musou_movie_tw.py"),
            "--pc-dir", str(args.pc_tw_dir),
            "--ps2-dir", str(args.ps2_tw_dir),
            "--ps3-dir", str(args.ps3_tw_dir),
            "--shared-art-dir", str(args.shared_art_dir),
            "--movies-dir", str(args.movies_tw_dir),
            "--texconv", str(args.texconv),
            "--ffmpeg", str(args.ffmpeg),
            "--ffprobe", str(args.ffprobe),
            "--ai-python", str(args.ai_python),
            "--ai-model", str(args.ai_model),
            "--ai-cache", str(args.work_dir / "cache" / "tw_musou"),
            "--out-musou-pak", str(args.packs_tw_dir / "musou_tw.portpak"),
            "--out-musou-manifest", str(args.packs_tw_dir / "musou_tw_manifest.json"),
            "--out-movie-pak", str(args.packs_tw_dir / "movie_tw.portpak"),
            "--out-movie-manifest", str(args.packs_tw_dir / "movie_tw_manifest.json"),
            "--out-tex45", str(tw_camp45),
            "--workers", str(args.workers),
            "--skip-ui-update",
        ]
        if args.no_ai:
            tw_mm_cmd.append("--no-ai")
        if args.build_tw_movies:
            tw_mm_cmd.append("--build-movies")
        steps.append(("L2-TW: musou_tw + movie_tw + tw_camp_tex45.bin", tw_mm_cmd))

        tw_mh_cmd = [
            py, str(SCRIPT_DIR / "build_menghuo_tw.py"),
            "--pc-dir", str(args.pc_tw_dir),
            "--ps2-dir", str(args.ps2_tw_dir),
            "--ps3-dir", str(args.ps3_tw_dir),
            "--psp-dir", str(args.psp_tw_dir),
            "--shared-art-dir", str(args.shared_art_dir),
            "--texconv", str(args.texconv),
            "--ffmpeg", str(args.ffmpeg),
            "--ai-python", str(args.ai_python),
            "--ai-model", str(args.ai_model),
            "--ai-cache", str(args.work_dir / "cache" / "tw_mh"),
            "--workers", str(args.workers),
            "--out-pak", str(args.packs_tw_dir / "menghuo_tw.portpak"),
            "--manifest", str(args.packs_tw_dir / "menghuo_tw_manifest.json"),
            "--out-tex37", str(tw_st37),
            "--out-voices", str(tw_mh_voi),
            "--skip-ui-update",
            "--skip-scen-update",
        ]
        if args.no_ai:
            tw_mh_cmd.append("--no-ai")
        if args.skip_voice:
            tw_mh_cmd.append("--skip-voices")
        steps.append(("L2-TW: menghuo_tw (8 entries, 「孟 獲」) + tw_station_tex37 + 53 voices", tw_mh_cmd))

        tw_sc_cmd = [
            py, str(SCRIPT_DIR / "build_scenarios_tw.py"),
            "--pc-dir", str(args.pc_tw_dir),
            "--ps2-dir", str(args.ps2_tw_dir),
            "--psp-dir", str(args.psp_tw_dir),
            "--ffmpeg", str(args.ffmpeg),
            "--workers", str(args.workers),
            "--out-pak", str(args.packs_tw_dir / "scenarios_tw.portpak"),
            "--out-voice", str(args.packs_tw_dir / "voice_ext.bin"),
            "--manifest", str(args.packs_tw_dir / "scenarios_tw_manifest.json"),
            "--append-voices", str(tw_mh_voi),
        ]
        if args.skip_voice:
            tw_sc_cmd.append("--skip-voice")
        steps.append(("L2-TW: scenarios_tw (73 entries) + voice_ext.bin (638 clips)", tw_sc_cmd))

        tw_ui_cmd = [
            py, str(SCRIPT_DIR / "build_ui_tw.py"),
            "--pc-dir", str(args.pc_tw_dir),
            "--ps2-dir", str(args.ps2_tw_dir),
            "--ps3-dir", str(args.ps3_tw_dir),
            "--shared-art-dir", str(args.shared_art_dir),
            "--hd-ui-pak", str(args.hd_ui_pak),
            "--texconv", str(args.texconv),
            "--ai-python", str(args.ai_python),
            "--ai-model", str(args.ai_model),
            "--ai-cache", str(args.work_dir / "cache" / "tw_ui"),
            "--camp-tex45", str(tw_camp45),
            "--station-tex37", str(tw_st37),
            "--out-pak", str(args.packs_tw_dir / "ui_tw.portpak"),
            "--manifest", str(args.packs_tw_dir / "ui_tw_manifest.json"),
        ]
        if args.no_ai:
            tw_ui_cmd.append("--no-ai")
        steps.append(("L2-TW: ui_tw (22 entries, single-pass single-owner)", tw_ui_cmd))

    if run_en:
        en_camp45 = args.work_dir / "en_camp_tex45.bin"
        en_st41 = args.work_dir / "en_station_tex41.bin"
        en_mh_voi = args.work_dir / "en_mh_voices_53.bin"

        if not args.skip_movies:
            steps.append((
                "L2-EN: movies_en/movie193..255.mp4 (63 cutscenes, skips already valid)",
                [
                    py, str(SCRIPT_DIR / "build_movies_en.py"),
                    "--ps2-dir", str(args.ps2_en_dir),
                    "--out-dir", str(args.movies_en_dir),
                    "--ffmpeg", str(args.ffmpeg),
                    "--ffprobe", str(args.ffprobe),
                    "--workers", str(min(args.workers, 4)),
                ],
            ))

        en_mm_cmd = [
            py, str(SCRIPT_DIR / "build_musou_movie_en.py"),
            "--pc-dir", str(args.pc_en_dir),
            "--ps2-dir", str(args.ps2_en_dir),
            "--ps3-dir", str(args.ps3_eu_dir),
            "--shared-art-dir", str(args.shared_art_dir),
            "--movies-dir", str(args.movies_en_dir),
            "--texconv", str(args.texconv),
            "--ffmpeg", str(args.ffmpeg),
            "--ffprobe", str(args.ffprobe),
            "--ai-python", str(args.ai_python),
            "--ai-model", str(args.ai_model),
            "--ai-cache", str(args.work_dir / "cache" / "en_musou_sr"),
            "--out-musou-pak", str(args.packs_en_dir / "musou_en.portpak"),
            "--out-musou-manifest", str(args.packs_en_dir / "musou_en_manifest.json"),
            "--out-movie-pak", str(args.packs_en_dir / "movie_en.portpak"),
            "--out-movie-manifest", str(args.packs_en_dir / "movie_en_manifest.json"),
            "--out-tex45", str(en_camp45),
            "--workers", str(args.workers),
            "--skip-ui-update",
        ]
        if args.no_ai:
            en_mm_cmd.append("--no-ai")
        steps.append(("L2-EN: musou_en + movie_en + en_camp_tex45.bin", en_mm_cmd))

        en_mh_cmd = [
            py, str(SCRIPT_DIR / "build_menghuo_en.py"),
            "--pc-dir", str(args.pc_en_dir),
            "--ps2-dir", str(args.ps2_en_dir),
            "--ps3-dir", str(args.ps3_eu_dir),
            "--shared-art-dir", str(args.shared_art_dir),
            "--texconv", str(args.texconv),
            "--ffmpeg", str(args.ffmpeg),
            "--ai-python", str(args.ai_python),
            "--ai-model", str(args.ai_model),
            "--ai-cache", str(args.work_dir / "cache" / "en_mh_sr"),
            "--workers", str(args.workers),
            "--out-pak", str(args.packs_en_dir / "menghuo_en.portpak"),
            "--manifest", str(args.packs_en_dir / "menghuo_en_manifest.json"),
            "--out-tex41", str(en_st41),
            "--out-voices", str(en_mh_voi),
            "--skip-ui-update",
            "--skip-scen-update",
        ]
        if args.no_ai:
            en_mh_cmd.append("--no-ai")
        if args.skip_voice:
            en_mh_cmd.append("--skip-voices")
        steps.append(("L2-EN: menghuo_en (8 entries, 'Meng Huo') + en_station_tex41 + 53 voices", en_mh_cmd))

        en_sc_cmd = [
            py, str(SCRIPT_DIR / "build_scenarios_en.py"),
            "--pc-dir", str(args.pc_en_dir),
            "--ps2-dir", str(args.ps2_en_dir),
            "--ffmpeg", str(args.ffmpeg),
            "--workers", str(args.workers),
            "--out-pak", str(args.packs_en_dir / "scenarios_en.portpak"),
            "--out-voice", str(args.packs_en_dir / "voice_ext.bin"),
            "--manifest", str(args.packs_en_dir / "scenarios_en_manifest.json"),
            "--append-voices", str(en_mh_voi),
        ]
        if args.skip_voice:
            en_sc_cmd.append("--skip-voice")
        steps.append(("L2-EN: scenarios_en (73 entries) + voice_ext.bin (638 clips)", en_sc_cmd))

        en_ui_cmd = [
            py, str(SCRIPT_DIR / "build_ui_en.py"),
            "--pc-dir", str(args.pc_en_dir),
            "--ps2-dir", str(args.ps2_en_dir),
            "--ps3-dir", str(args.ps3_eu_dir),
            "--shared-art-dir", str(args.shared_art_dir),
            "--texconv", str(args.texconv),
            "--ai-python", str(args.ai_python),
            "--ai-model", str(args.ai_model),
            "--ai-cache", str(args.work_dir / "cache" / "en_ui_sr"),
            "--camp-tex45", str(en_camp45),
            "--station-tex41", str(en_st41),
            "--out-pak", str(args.packs_en_dir / "ui_en.portpak"),
            "--manifest", str(args.packs_en_dir / "ui_en_manifest.json"),
        ]
        if args.no_ai:
            en_ui_cmd.append("--no-ai")
        steps.append(("L2-EN: ui_en (22 entries, single-pass single-owner)", en_ui_cmd))

    if not args.skip_verify:
        ver_cmd = [
            py, str(SCRIPT_DIR / "verify_packs.py"),
            "--target", args.target,
            "--packs-dir", str(args.packs_dir),
            "--packs-tw-dir", str(args.packs_tw_dir),
            "--packs-en-dir", str(args.packs_en_dir),
            "--shared-art-dir", str(args.shared_art_dir),
            "--pc-tw-dir", str(args.pc_tw_dir),
            "--pc-en-dir", str(args.pc_en_dir),
            "--texconv", str(args.texconv),
            "--ffprobe", str(args.ffprobe),
            "--movies-en-dir", str(args.movies_en_dir),
            "--movies-tw-dir", str(args.movies_tw_dir),
        ]
        if args.skip_movies:
            ver_cmd.append("--skip-movies")
        steps.append((f"Verify: verify_packs.py --target {args.target}", ver_cmd))

    return steps


def main() -> int:
    ap = argparse.ArgumentParser(description="Build & verify _sm5mod PortPak asset packs (Layer 1 + Layer 2 TW/EN)")
    ap.add_argument("--target", choices=("common", "tw", "en", "all"), default="all")
    ap.add_argument("--no-ai", action="store_true", help="Disable CUDA AI-SR across all builders (Lanczos fallback)")
    ap.add_argument("--skip-maps", action="store_true", help="Skip Layer 1 maps_hd.portpak rebuild")
    ap.add_argument("--skip-bgm", action="store_true", help="Skip Layer 1 BGMLink_ext.g1l rebuild")
    ap.add_argument("--skip-voice", action="store_true", help="Reuse existing voice_ext.bin & 53-clip MH voice streams")
    ap.add_argument("--skip-movies", action="store_true", help="Skip EN 63-movie transcode/verification")
    ap.add_argument("--build-tw-movies", action="store_true", help="Also transcode 63 TW movies into _sm5mod/movies_tw/")
    ap.add_argument("--skip-verify", action="store_true", help="Do not run verify_packs.py after building")
    ap.add_argument("--dry-run", action="store_true", help="Print build plan commands and exit 0")
    ap.add_argument("--workers", type=int, default=max(4, min(12, os.cpu_count() or 4)))

    ap.add_argument("--packs-dir", type=Path, default=DEFAULT_PACKS_DIR)
    ap.add_argument("--packs-tw-dir", type=Path, default=DEFAULT_PACKS_TW_DIR)
    ap.add_argument("--packs-en-dir", type=Path, default=DEFAULT_PACKS_EN_DIR)
    ap.add_argument("--work-dir", type=Path, default=DEFAULT_WORK_DIR)
    ap.add_argument("--shared-art-dir", type=Path, default=DEFAULT_SHARED_ART_DIR)
    ap.add_argument("--movies-tw-dir", type=Path, default=REPO_ROOT / "movies_tw")
    ap.add_argument("--movies-en-dir", type=Path, default=REPO_ROOT / "movies_en")

    ap.add_argument("--pc-tw-dir", type=Path, default=DEFAULT_PC_TW_DIR)
    ap.add_argument("--pc-en-dir", type=Path, default=DEFAULT_PC_EN_DIR)
    ap.add_argument("--ps2-tw-dir", type=Path, default=DEFAULT_PS2_TW_DIR)
    ap.add_argument("--ps2-en-dir", type=Path, default=DEFAULT_PS2_EN_DIR)
    ap.add_argument("--ps3-tw-dir", type=Path, default=DEFAULT_PS3_TW_DIR)
    ap.add_argument("--ps3-eu-dir", type=Path, default=DEFAULT_PS3_EU_DIR)
    ap.add_argument("--psp-tw-dir", type=Path, default=DEFAULT_PSP_TW_DIR)
    ap.add_argument("--ref-linkdata-dir", type=Path, default=DEFAULT_REF_LD_DIR)
    ap.add_argument("--hd-ui-pak", type=Path, default=DEFAULT_HD_UI_PAK)
    ap.add_argument("--texconv", type=Path, default=DEFAULT_TEXCONV)
    ap.add_argument("--ffmpeg", type=Path, default=DEFAULT_FFMPEG)
    ap.add_argument("--ffprobe", type=Path, default=DEFAULT_FFPROBE)
    ap.add_argument("--ai-python", type=Path, default=DEFAULT_AI_PYTHON)
    ap.add_argument("--ai-model", type=Path, default=DEFAULT_AI_UI_MODEL)
    args = ap.parse_args()

    steps = _build_plan(args)
    print(f"[build_all] target={args.target} | steps={len(steps)} | no_ai={args.no_ai} | skip_maps={args.skip_maps} | skip_voice={args.skip_voice}")
    if args.dry_run:
        for i, (label, cmd) in enumerate(steps, 1):
            print(f"  [{i}/{len(steps)}] {label}")
            print(f"        {_format_cmd(cmd)}")
        return 0

    t_all = time.perf_counter()
    timings: List[Tuple[str, float]] = []
    for i, (label, cmd) in enumerate(steps, 1):
        print("\n" + "=" * 76, flush=True)
        print(f"[{i}/{len(steps)}] {label}", flush=True)
        print("=" * 76, flush=True)
        t0 = time.perf_counter()
        rc = subprocess.run(cmd, check=False).returncode
        dt = round(time.perf_counter() - t0, 2)
        if rc != 0:
            print(f"\n[build_all] FAILED at step [{i}/{len(steps)}] '{label}' (exit={rc}) after {dt}s")
            return rc
        timings.append((label, dt))

    total_dt = round(time.perf_counter() - t_all, 2)
    print("\n" + "=" * 76)
    print(f"[build_all] ALL {len(steps)} STEPS SUCCEEDED in {total_dt}s:")
    for label, dt in timings:
        print(f"  - {dt:7.2f}s | {label}")
    print("=" * 76)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
