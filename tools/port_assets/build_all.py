#!/usr/bin/env python3
"""
build_all.py - Unified Multi-Language PortPak Asset Pipeline Orchestrator for _sm5mod

Supports two modes:
  1. Public single-language self-contained mode (--lang tw|en):
     Builds Layer 1 (packs/) + Layer 2 (packs_<lang>/) using ONLY that language's
     PC game install + 2 console ISOs (PS2 Special + decrypted PS3 Empires) for a
     41-officer base build (523 entries), or + optional 3rd PSP Special ISO for a
     42-officer full build with Meng Huo (556 entries). Zero cross-language paths,
     zero _ref/_hdmod dependency, automatic Lanczos fallback when CUDA AI-SR is absent.

  2. Developer multi-target mode (--target common|tw|en|all, backward-compatible):
     - --target common : Layer 1 neutral packs (packs/) + work/shared_art/
     - --target tw     : Layer 2 Traditional Chinese packs (packs_tw/)
     - --target en     : Layer 2 English packs (packs_en/ + optional movies_en/)
     - --target all    : common -> tw -> en

Runs a 1-second Preflight self-check before building (Python deps, external tools,
disc region & PS3 decryption validation, AI-SR probe, stale Meng Huo pack check)
and runs verify_packs.py automatically upon completion unless --skip-verify is set.
"""

from __future__ import annotations

import argparse
import importlib
import os
import subprocess
import sys
import time
from pathlib import Path
from typing import Dict, List, Optional, Tuple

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
        GAME_DIR_GUESS,
        PSP_REGION_PROFILES,
        PS3_REGION_PROFILES,
        REPO_ROOT,
        can_run_ai_sr,
        find_tool_binary,
    )
    from .common_readers import (
        open_pc_linkdata_canonical,
        open_ps2_linkdata_canonical,
        open_ps3_linkdata_canonical,
        open_psp_sm4l_optional,
    )
    from .iso_source import EncryptedPs3IsoError, IsoError, VirtualSource, validate_ps3_source_decrypted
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
        GAME_DIR_GUESS,
        PSP_REGION_PROFILES,
        PS3_REGION_PROFILES,
        REPO_ROOT,
        can_run_ai_sr,
        find_tool_binary,
    )
    from common_readers import (  # noqa: E402
        open_pc_linkdata_canonical,
        open_ps2_linkdata_canonical,
        open_ps3_linkdata_canonical,
        open_psp_sm4l_optional,
    )
    from iso_source import (  # noqa: E402
        EncryptedPs3IsoError,
        IsoError,
        VirtualSource,
        validate_ps3_source_decrypted,
    )


REQUIRED_PYTHON_MODULES: Tuple[Tuple[str, str], ...] = (
    ("numpy", "numpy"),
    ("PIL", "Pillow"),
    ("scipy", "scipy"),
    ("cv2", "opencv-python-headless"),
)


def _format_cmd(cmd: List[str]) -> str:
    return " ".join(f'"{c}"' if (" " in c and not c.startswith('"')) else c for c in cmd)


def _default_pc_dir_for_lang(lang: str) -> Path:
    if lang == "en":
        if (GAME_DIR_GUESS / "LINKDATA_UK.BIN").is_file() and (GAME_DIR_GUESS / "LINKDATA_UK.IDX").is_file():
            return GAME_DIR_GUESS
        return DEFAULT_PC_EN_DIR
    return DEFAULT_PC_TW_DIR


def _resolve_runtime_config(args: argparse.Namespace) -> dict:
    """Resolve effective build mode, language scope, source paths, and output directories."""
    is_lang_mode = args.lang is not None

    # Output root override (--out-dir)
    if args.out_dir is not None:
        out_root = args.out_dir
        packs_dir = args.packs_dir if args.packs_dir is not None else (out_root / "packs")
        packs_tw_dir = args.packs_tw_dir if args.packs_tw_dir is not None else (out_root / "packs_tw")
        packs_en_dir = args.packs_en_dir if args.packs_en_dir is not None else (out_root / "packs_en")
        work_dir = args.work_dir if args.work_dir is not None else (out_root / "work")
        shared_art_dir = args.shared_art_dir if args.shared_art_dir is not None else (work_dir / "shared_art")
        movies_tw_dir = args.movies_tw_dir if args.movies_tw_dir is not None else (out_root / "movies_tw")
        movies_en_dir = args.movies_en_dir if args.movies_en_dir is not None else (out_root / "movies_en")
    else:
        packs_dir = args.packs_dir if args.packs_dir is not None else DEFAULT_PACKS_DIR
        packs_tw_dir = args.packs_tw_dir if args.packs_tw_dir is not None else DEFAULT_PACKS_TW_DIR
        packs_en_dir = args.packs_en_dir if args.packs_en_dir is not None else DEFAULT_PACKS_EN_DIR
        work_dir = args.work_dir if args.work_dir is not None else DEFAULT_WORK_DIR
        shared_art_dir = args.shared_art_dir if args.shared_art_dir is not None else DEFAULT_SHARED_ART_DIR
        movies_tw_dir = args.movies_tw_dir if args.movies_tw_dir is not None else (REPO_ROOT / "movies_tw")
        movies_en_dir = args.movies_en_dir if args.movies_en_dir is not None else (REPO_ROOT / "movies_en")

    if is_lang_mode:
        lang = args.lang
        run_common = True
        run_tw = lang == "tw"
        run_en = lang == "en"
        # In --lang mode, 2-ISO is the default unless --psp is provided (and --without-menghuo is not set)
        with_menghuo = (args.psp is not None) and (not args.without_menghuo)
        no_ref = True if (args.ref_linkdata_dir is None) else bool(args.no_ref)
        use_hd_ui_pak = args.hd_ui_pak is not None

        pc_src = args.pc_dir if args.pc_dir is not None else _default_pc_dir_for_lang(lang)
        ps2_src = args.ps2 if args.ps2 is not None else (DEFAULT_PS2_TW_DIR if lang == "tw" else DEFAULT_PS2_EN_DIR)
        ps3_src = args.ps3 if args.ps3 is not None else (DEFAULT_PS3_TW_DIR if lang == "tw" else DEFAULT_PS3_EU_DIR)
        psp_src = args.psp if with_menghuo else None

        l1_pc = pc_src
        l1_ps2 = ps2_src
        l1_ps3 = ps3_src
        l1_psp = psp_src

        pc_tw = pc_src if lang == "tw" else None
        ps2_tw = ps2_src if lang == "tw" else None
        ps3_tw = ps3_src if lang == "tw" else None

        pc_en = pc_src if lang == "en" else None
        ps2_en = ps2_src if lang == "en" else None
        ps3_eu = ps3_src if lang == "en" else None
        psp_shared = psp_src
    else:
        lang = None
        run_common = args.target in ("common", "all")
        run_tw = args.target in ("tw", "all")
        run_en = args.target in ("en", "all")
        with_menghuo = not args.without_menghuo
        no_ref = bool(args.no_ref)
        use_hd_ui_pak = True

        pc_tw = args.pc_tw_dir
        ps2_tw = args.ps2_tw_dir
        ps3_tw = args.ps3_tw_dir
        pc_en = args.pc_en_dir
        ps2_en = args.ps2_en_dir
        ps3_eu = args.ps3_eu_dir
        psp_shared = args.psp if args.psp is not None else args.psp_tw_dir

        l1_pc = pc_tw
        l1_ps2 = ps2_tw
        l1_ps3 = ps3_tw
        l1_psp = psp_shared if with_menghuo else None

    return {
        "is_lang_mode": is_lang_mode,
        "lang": lang,
        "run_common": run_common,
        "run_tw": run_tw,
        "run_en": run_en,
        "with_menghuo": with_menghuo,
        "mode_str": "full" if with_menghuo else "base",
        "no_ref": no_ref,
        "use_hd_ui_pak": use_hd_ui_pak,
        "packs_dir": packs_dir,
        "packs_tw_dir": packs_tw_dir,
        "packs_en_dir": packs_en_dir,
        "work_dir": work_dir,
        "shared_art_dir": shared_art_dir,
        "movies_tw_dir": movies_tw_dir,
        "movies_en_dir": movies_en_dir,
        "l1_pc": l1_pc,
        "l1_ps2": l1_ps2,
        "l1_ps3": l1_ps3,
        "l1_psp": l1_psp,
        "pc_tw": pc_tw,
        "ps2_tw": ps2_tw,
        "ps3_tw": ps3_tw,
        "pc_en": pc_en,
        "ps2_en": ps2_en,
        "ps3_eu": ps3_eu,
        "psp_shared": psp_shared,
    }


def _stale_menghuo_paths(cfg: dict) -> List[Path]:
    """Return existing Meng Huo output/intermediate files that conflict with a 2-ISO base build."""
    candidates: List[Path] = []
    if cfg["run_common"]:
        candidates.extend([
            cfg["packs_dir"] / "menghuo_hd.portpak",
            cfg["packs_dir"] / "menghuo_manifest.json",
        ])
    if cfg["run_tw"]:
        candidates.extend([
            cfg["packs_tw_dir"] / "menghuo_tw.portpak",
            cfg["packs_tw_dir"] / "menghuo_tw_manifest.json",
            cfg["work_dir"] / "tw_station_tex37.bin",
            cfg["work_dir"] / "tw_mh_voices_53.bin",
        ])
    if cfg["run_en"]:
        candidates.extend([
            cfg["packs_en_dir"] / "menghuo_en.portpak",
            cfg["packs_en_dir"] / "menghuo_en_manifest.json",
            cfg["work_dir"] / "en_station_tex41.bin",
            cfg["work_dir"] / "en_mh_voices_53.bin",
        ])
    return [p for p in candidates if p.exists()]


def _resolve_tool(explicit: Path, name: str, env_var: str) -> Optional[Path]:
    if explicit is not None and explicit.is_file():
        return explicit
    return find_tool_binary(name, env_var=env_var)


def run_preflight(args: argparse.Namespace, cfg: dict) -> Tuple[bool, List[str]]:
    """Run fast (~1s) Preflight self-check before starting any build step.

    Validates:
      1. Python 3.9+ & required packages (numpy, Pillow, scipy, cv2) [B-4]
      2. External CLI tools (texconv, ffmpeg, ffprobe)
      3. Optional CUDA AI-SR probe -> auto-enables --no-ai (Lanczos) if unavailable
      4. Disc / directory accessibility, region match, and PS3 payload decryption [B-2]
      5. Stale 3-ISO Meng Huo pack detection/cleanup when building 2-ISO base mode
    """
    t0 = time.perf_counter()
    errors: List[str] = []
    warnings: List[str] = []

    print("=" * 76)
    scope = f"--lang {cfg['lang']}" if cfg["is_lang_mode"] else f"--target {args.target}"
    print(f"[preflight] Checking environment & sources ({scope}, mode={cfg['mode_str']})")
    print("=" * 76)

    # 1. Python version & dependencies [B-4]
    if sys.version_info < (3, 9):
        errors.append(f"Python 3.9+ required, found {sys.version.split()[0]}")
    missing_pkgs: List[str] = []
    for mod_name, pip_name in REQUIRED_PYTHON_MODULES:
        try:
            importlib.import_module(mod_name)
        except Exception:
            missing_pkgs.append(pip_name)
    if missing_pkgs:
        req_path = SCRIPT_DIR / "requirements.txt"
        errors.append(
            f"Missing Python packages: {', '.join(missing_pkgs)}. "
            f"Install with: \"{sys.executable}\" -m pip install -r \"{req_path}\""
        )
    else:
        print(f"  [OK] Python {sys.version.split()[0]} + deps (numpy, Pillow, scipy, cv2)")

    # 2. External CLI tools (build_musou_movie_{tw,en} unconditionally needs ffmpeg + ffprobe for gallery thumbnails)
    need_ffmpeg = (not args.skip_bgm and cfg["run_common"]) or cfg["run_tw"] or cfg["run_en"] or args.build_tw_movies
    need_ffprobe = (not args.skip_bgm and cfg["run_common"]) or cfg["run_tw"] or cfg["run_en"] or args.build_tw_movies

    tool_checks = [("texconv", args.texconv, "SM5_TEXCONV", True)]
    if need_ffmpeg:
        tool_checks.append(("ffmpeg", args.ffmpeg, "SM5_FFMPEG", True))
    if need_ffprobe:
        tool_checks.append(("ffprobe", args.ffprobe, "SM5_FFPROBE", True))

    resolved_tools: Dict[str, Path] = {}
    for tname, explicit_path, env_var, required in tool_checks:
        found = _resolve_tool(explicit_path, tname, env_var)
        if found is None:
            if required:
                errors.append(
                    f"Required tool '{tname}' not found (checked {explicit_path}, "
                    f"_sm5mod/tools/bin/, and PATH). Place {tname}.exe in _sm5mod/tools/bin/ or add to PATH."
                )
        else:
            resolved_tools[tname] = found
            setattr(args, tname, found)
    if len(resolved_tools) == len(tool_checks):
        summary = ", ".join(f"{k}={v.name}" for k, v in resolved_tools.items())
        print(f"  [OK] External tools: {summary}")

    # 3. Optional AI-SR probe (never fails; auto-falls back to --no-ai / Lanczos)
    if args.no_ai:
        print("  [INFO] AI-SR disabled (--no-ai): using Lanczos high-quality upscaling")
    else:
        ai_ok, ai_reason = can_run_ai_sr(args.ai_python, args.ai_model)
        if ai_ok:
            print(f"  [OK] Optional AI-SR ready ({ai_reason})")
        else:
            args.no_ai = True
            print(f"  [INFO] Optional AI-SR unavailable ({ai_reason}) -> auto-fallback to Lanczos (--no-ai)")

    # 4. Disc / directory checks (deduplicated by (kind, path, expected_lang))
    def _check_pc(path: Path, expected_lang: Optional[str]) -> None:
        if not path.exists():
            errors.append(f"PC game directory not found: {path}")
            return
        try:
            with open_pc_linkdata_canonical(path) as pc_ld:
                if expected_lang and pc_ld.region != expected_lang:
                    errors.append(
                        f"PC region mismatch: expected '{expected_lang}' for --lang {expected_lang}, "
                        f"got '{pc_ld.region}' ({pc_ld.profile['display_name']}) at {path}"
                    )
                else:
                    print(f"  [OK] PC source: {pc_ld.profile['display_name']} ({path})")
        except Exception as exc:
            errors.append(f"PC source invalid ({path}): {exc}")

    def _check_ps2(path: Path, expected_lang: Optional[str], need_voice: bool) -> None:
        if not path.exists():
            errors.append(f"PS2 Special ISO/directory not found: {path}")
            return
        try:
            with open_ps2_linkdata_canonical(path) as ps2_ld:
                if expected_lang and ps2_ld.region != expected_lang:
                    errors.append(
                        f"PS2 region mismatch: expected '{expected_lang}' for --lang {expected_lang}, "
                        f"got '{ps2_ld.region}' ({ps2_ld.profile['display_name']}) at {path}"
                    )
                else:
                    vs = ps2_ld.source
                    if need_voice and not (vs.exists("LINKVOI.BIN") and vs.exists("LINKVOI.IDX")):
                        errors.append(f"PS2 source missing LINKVOI.IDX/BIN: {path}")
                    else:
                        print(f"  [OK] PS2 source: {ps2_ld.profile['display_name']} ({path})")
        except (IsoError, Exception) as exc:
            errors.append(f"PS2 source invalid ({path}): {exc}")

    def _check_ps3(path: Path, expected_lang: Optional[str]) -> None:
        if not path.exists():
            errors.append(f"PS3 Empires ISO/directory not found: {path}")
            return
        try:
            dec_info = validate_ps3_source_decrypted(path)
            with open_ps3_linkdata_canonical(path) as ps3_ld:
                ps3_lang = PS3_REGION_PROFILES[ps3_ld.region]["lang"]
                if expected_lang and ps3_lang != expected_lang:
                    errors.append(
                        f"PS3 region mismatch: expected lang '{expected_lang}' for --lang {expected_lang}, "
                        f"got '{ps3_ld.region}' ({ps3_ld.profile['display_name']}) at {path}"
                    )
                else:
                    lba0_note = (
                        f", PS3Dec-decrypted ISO (LBA0 regions={dec_info.get('lba0_regions', 0)})"
                        if dec_info.get("lba0_regions", 0) > 0
                        else ""
                    )
                    print(f"  [OK] PS3 source: {ps3_ld.profile['display_name']} (decrypted{lba0_note}) ({path})")
        except EncryptedPs3IsoError as exc:
            errors.append(f"PS3 ISO is ENCRYPTED ({path}):\n{exc}")
        except (IsoError, Exception) as exc:
            errors.append(f"PS3 source invalid ({path}): {exc}")

    def _check_psp(path: Path, require_cht: bool) -> None:
        if not path.exists():
            errors.append(f"PSP Special ISO/directory not found: {path}")
            return
        try:
            with open_psp_sm4l_optional(path, require_cht=require_cht) as psp_ld:
                if psp_ld is None:
                    errors.append(f"PSP Special archive could not be opened: {path}")
                else:
                    disp = PSP_REGION_PROFILES.get(psp_ld.region, {}).get(
                        "display_name", f"PSP {psp_ld.region} ({psp_ld.archive_name})"
                    )
                    exp_tag = " [experimental]" if psp_ld.experimental else ""
                    print(f"  [OK] PSP source: {disp}{exp_tag} ({path})")
        except (IsoError, Exception) as exc:
            errors.append(f"PSP source invalid ({path}): {exc}")

    checked: set = set()
    if cfg["is_lang_mode"]:
        lang = cfg["lang"]
        _check_pc(cfg["l1_pc"], lang)
        _check_ps2(cfg["l1_ps2"], lang, need_voice=(not args.skip_voice))
        _check_ps3(cfg["l1_ps3"], lang)
        if cfg["with_menghuo"] and cfg["l1_psp"] is not None:
            _check_psp(cfg["l1_psp"], require_cht=(lang == "tw"))
        else:
            print("  [INFO] Mode: 2-ISO Base (41 officers, no Meng Huo — omit PSP ISO)")
    else:
        if cfg["run_common"] or cfg["run_tw"]:
            if ("pc", str(cfg["pc_tw"])) not in checked:
                _check_pc(cfg["pc_tw"], "tw" if cfg["run_tw"] else None)
                checked.add(("pc", str(cfg["pc_tw"])))
            if ("ps2", str(cfg["ps2_tw"])) not in checked:
                _check_ps2(cfg["ps2_tw"], "tw" if cfg["run_tw"] else None, need_voice=(cfg["run_tw"] and not args.skip_voice))
                checked.add(("ps2", str(cfg["ps2_tw"])))
            if ("ps3", str(cfg["ps3_tw"])) not in checked:
                _check_ps3(cfg["ps3_tw"], "tw" if cfg["run_tw"] else None)
                checked.add(("ps3", str(cfg["ps3_tw"])))
        if cfg["run_en"]:
            if ("pc", str(cfg["pc_en"])) not in checked:
                _check_pc(cfg["pc_en"], "en")
                checked.add(("pc", str(cfg["pc_en"])))
            if ("ps2", str(cfg["ps2_en"])) not in checked:
                _check_ps2(cfg["ps2_en"], "en", need_voice=(not args.skip_voice))
                checked.add(("ps2", str(cfg["ps2_en"])))
            if ("ps3", str(cfg["ps3_eu"])) not in checked:
                _check_ps3(cfg["ps3_eu"], "en")
                checked.add(("ps3", str(cfg["ps3_eu"])))
        if cfg["with_menghuo"] and cfg["psp_shared"] is not None:
            _check_psp(cfg["psp_shared"], require_cht=cfg["run_tw"])

    # 5. Stale 3-ISO Meng Huo file check / cleanup when building 2-ISO base mode
    if not cfg["with_menghuo"]:
        stale = _stale_menghuo_paths(cfg)
        if stale:
            if args.clean_stale_menghuo:
                for sp in stale:
                    try:
                        sp.unlink()
                        print(f"  [CLEAN] Removed stale 3-ISO Meng Huo file: {sp}")
                    except OSError as exc:
                        errors.append(f"Failed to remove stale Meng Huo file {sp}: {exc}")
            else:
                stale_paks = [p for p in stale if p.suffix.lower() == ".portpak"]
                if stale_paks:
                    names = ", ".join(str(p) for p in stale_paks)
                    errors.append(
                        f"Stale 3-ISO Meng Huo .portpak file(s) found in 2-ISO base mode: {names}. "
                        "Re-run with --clean-stale-menghuo (or delete them manually) to avoid mixing 2-ISO & 3-ISO packs."
                    )
                else:
                    warnings.append(
                        f"Stale 3-ISO Meng Huo intermediate/manifest files present ({len(stale)} files); "
                        "pass --clean-stale-menghuo to clean them."
                    )

    for w in warnings:
        print(f"  [WARN] {w}")

    dt = round(time.perf_counter() - t0, 2)
    if errors:
        print(f"\n[preflight] FAILED with {len(errors)} error(s) in {dt}s:")
        for idx, err in enumerate(errors, 1):
            print(f"  ({idx}) {err}")
        return False, errors

    print(f"[preflight] ALL CHECKS PASSED in {dt}s")
    return True, []


def _build_plan(args: argparse.Namespace, cfg: dict) -> List[Tuple[str, List[str]]]:
    py = sys.executable
    steps: List[Tuple[str, List[str]]] = []

    run_common = cfg["run_common"]
    run_tw = cfg["run_tw"]
    run_en = cfg["run_en"]
    with_mh = cfg["with_menghuo"]
    packs_dir = cfg["packs_dir"]
    packs_tw_dir = cfg["packs_tw_dir"]
    packs_en_dir = cfg["packs_en_dir"]
    work_dir = cfg["work_dir"]
    shared_art_dir = cfg["shared_art_dir"]
    movies_tw_dir = cfg["movies_tw_dir"]
    movies_en_dir = cfg["movies_en_dir"]

    if run_common:
        if not args.skip_bgm:
            bgm_cmd = [
                py, str(SCRIPT_DIR / "build_common_bgm.py"),
                "--pc-dir", str(cfg["l1_pc"]),
                "--ps3-dir", str(cfg["l1_ps3"]),
                "--out-bgm", str(packs_dir / "BGMLink_ext.g1l"),
                "--manifest", str(packs_dir / "bgm_manifest.json"),
                "--ffmpeg", str(args.ffmpeg),
                "--ffprobe", str(args.ffprobe),
                "--workers", str(args.workers),
            ]
            if args.upgrade_stock_bgm_from_ps3:
                bgm_cmd.append("--upgrade-stock-bgm-from-ps3")
            bgm_tag = "43 tracks (PS3 stock upgrade)" if args.upgrade_stock_bgm_from_ps3 else "43 tracks"
            steps.append((f"L1: BGMLink_ext.g1l ({bgm_tag})", bgm_cmd))

        steps.append((
            "L1: audio_sfx.portpak (10 entries)",
            [
                py, str(SCRIPT_DIR / "build_common_audio_sfx.py"),
                "--pc-dir", str(cfg["l1_pc"]),
                "--ps3-dir", str(cfg["l1_ps3"]),
                "--ps2-dir", str(cfg["l1_ps2"]),
                "--out-pak", str(packs_dir / "audio_sfx.portpak"),
                "--manifest", str(packs_dir / "audio_sfx_manifest.json"),
            ],
        ))

        if not args.skip_maps:
            steps.append((
                "L1: maps_hd.portpak (364 entries, S23..S34 incl. S27 Jieting)",
                [
                    py, str(SCRIPT_DIR / "build_common_maps.py"),
                    "--pc-dir", str(cfg["l1_pc"]),
                    "--ps3-dir", str(cfg["l1_ps3"]),
                    "--ps2-dir", str(cfg["l1_ps2"]),
                    "--texconv", str(args.texconv),
                    "--out", str(packs_dir / "maps_hd.portpak"),
                    "--manifest", str(packs_dir / "maps_manifest.json"),
                ],
            ))

        mv_cmd = [
            py, str(SCRIPT_DIR / "build_common_movesets.py"),
            "--pc-dir", str(cfg["l1_pc"]),
            "--ps3-dir", str(cfg["l1_ps3"]),
            "--ps2-dir", str(cfg["l1_ps2"]),
            "--texconv", str(args.texconv),
            "--ai-python", str(args.ai_python),
            "--ai-model", str(args.ai_model),
            "--card-cache", str(work_dir / "cache" / "wpn_cards"),
            "--shared-art-dir", str(shared_art_dir),
            "--out-pak", str(packs_dir / "movesets_hd.portpak"),
            "--manifest", str(packs_dir / "movesets_manifest.json"),
        ]
        if with_mh and cfg["l1_psp"] is not None:
            mv_cmd.extend(["--psp-dir", str(cfg["l1_psp"])])
        else:
            mv_cmd.append("--without-menghuo")
        if cfg["no_ref"]:
            mv_cmd.append("--no-ref")
        elif args.ref_linkdata_dir is not None:
            mv_cmd.extend(["--ref-linkdata-dir", str(args.ref_linkdata_dir)])
        if cfg["use_hd_ui_pak"] and args.hd_ui_pak is not None:
            mv_cmd.extend(["--hd-ui-pak", str(args.hd_ui_pak)])
        if args.no_ai:
            mv_cmd.append("--no-ai")
        mv_label = (
            "L1: movesets_hd.portpak (59 entries, 299-row BulletData) + 13 SP shared_art"
            if with_mh
            else "L1: movesets_hd.portpak (59 entries, 266-row BulletData, 2-ISO) + 13 SP shared_art"
        )
        steps.append((mv_label, mv_cmd))

        if with_mh and cfg["l1_psp"] is not None:
            mh_cmd = [
                py, str(SCRIPT_DIR / "build_common_menghuo.py"),
                "--pc-dir", str(cfg["l1_pc"]),
                "--ps2-dir", str(cfg["l1_ps2"]),
                "--ps3-dir", str(cfg["l1_ps3"]),
                "--psp-dir", str(cfg["l1_psp"]),
                "--texconv", str(args.texconv),
                "--ai-python", str(args.ai_python),
                "--ai-model", str(args.ai_model),
                "--cache-dir", str(work_dir / "cache" / "mh_common"),
                "--shared-art-dir", str(shared_art_dir),
                "--out-pak", str(packs_dir / "menghuo_hd.portpak"),
                "--manifest", str(packs_dir / "menghuo_manifest.json"),
            ]
            if args.no_ai:
                mh_cmd.append("--no-ai")
            steps.append(("L1: menghuo_hd.portpak (14 entries incl. #17) + 9 MH shared_art", mh_cmd))

    if run_tw:
        tw_camp45 = work_dir / "tw_camp_tex45.bin"
        tw_st37 = work_dir / "tw_station_tex37.bin"
        tw_mh_voi = work_dir / "tw_mh_voices_53.bin"

        tw_mm_cmd = [
            py, str(SCRIPT_DIR / "build_musou_movie_tw.py"),
            "--pc-dir", str(cfg["pc_tw"]),
            "--ps2-dir", str(cfg["ps2_tw"]),
            "--ps3-dir", str(cfg["ps3_tw"]),
            "--shared-art-dir", str(shared_art_dir),
            "--movies-dir", str(movies_tw_dir),
            "--texconv", str(args.texconv),
            "--ffmpeg", str(args.ffmpeg),
            "--ffprobe", str(args.ffprobe),
            "--ai-python", str(args.ai_python),
            "--ai-model", str(args.ai_model),
            "--ai-cache", str(work_dir / "cache" / "tw_musou"),
            "--out-musou-pak", str(packs_tw_dir / "musou_tw.portpak"),
            "--out-musou-manifest", str(packs_tw_dir / "musou_tw_manifest.json"),
            "--out-movie-pak", str(packs_tw_dir / "movie_tw.portpak"),
            "--out-movie-manifest", str(packs_tw_dir / "movie_tw_manifest.json"),
            "--out-tex45", str(tw_camp45),
            "--workers", str(args.workers),
            "--skip-ui-update",
        ]
        if not with_mh:
            tw_mm_cmd.extend(["--without-menghuo", "--no-station-tex37"])
        if args.no_ai:
            tw_mm_cmd.append("--no-ai")
        if args.build_tw_movies:
            tw_mm_cmd.append("--build-movies")
        steps.append(("L2-TW: musou_tw + movie_tw + tw_camp_tex45.bin", tw_mm_cmd))

        if with_mh and cfg["psp_shared"] is not None:
            tw_mh_cmd = [
                py, str(SCRIPT_DIR / "build_menghuo_tw.py"),
                "--pc-dir", str(cfg["pc_tw"]),
                "--ps2-dir", str(cfg["ps2_tw"]),
                "--ps3-dir", str(cfg["ps3_tw"]),
                "--psp-dir", str(cfg["psp_shared"]),
                "--shared-art-dir", str(shared_art_dir),
                "--texconv", str(args.texconv),
                "--ffmpeg", str(args.ffmpeg),
                "--ai-python", str(args.ai_python),
                "--ai-model", str(args.ai_model),
                "--ai-cache", str(work_dir / "cache" / "tw_mh"),
                "--workers", str(args.workers),
                "--out-pak", str(packs_tw_dir / "menghuo_tw.portpak"),
                "--manifest", str(packs_tw_dir / "menghuo_tw_manifest.json"),
                "--out-tex37", str(tw_st37),
                "--out-voices", str(tw_mh_voi),
                "--skip-ui-update",
                "--skip-scen-update",
            ]
            if args.no_ai:
                tw_mh_cmd.append("--no-ai")
            if args.skip_voice:
                tw_mh_cmd.append("--skip-voices")
            steps.append(("L2-TW: menghuo_tw (8 entries) + tw_station_tex37 + 53 voices", tw_mh_cmd))

        tw_sc_cmd = [
            py, str(SCRIPT_DIR / "build_scenarios_tw.py"),
            "--pc-dir", str(cfg["pc_tw"]),
            "--ps2-dir", str(cfg["ps2_tw"]),
            "--ffmpeg", str(args.ffmpeg),
            "--workers", str(args.workers),
            "--out-pak", str(packs_tw_dir / "scenarios_tw.portpak"),
            "--out-voice", str(packs_tw_dir / "voice_ext.bin"),
            "--manifest", str(packs_tw_dir / "scenarios_tw_manifest.json"),
        ]
        if with_mh and cfg["psp_shared"] is not None:
            tw_sc_cmd.extend(["--psp-dir", str(cfg["psp_shared"]), "--append-voices", str(tw_mh_voi)])
        else:
            tw_sc_cmd.extend(["--without-menghuo", "--no-append-voices"])
        if args.skip_voice:
            tw_sc_cmd.append("--skip-voice")
        tw_sc_label = (
            "L2-TW: scenarios_tw (73 entries) + voice_ext.bin (638 clips)"
            if with_mh
            else "L2-TW: scenarios_tw (62 entries, 2-ISO) + voice_ext.bin (585 clips)"
        )
        steps.append((tw_sc_label, tw_sc_cmd))

        tw_ui_cmd = [
            py, str(SCRIPT_DIR / "build_ui_tw.py"),
            "--pc-dir", str(cfg["pc_tw"]),
            "--ps2-dir", str(cfg["ps2_tw"]),
            "--ps3-dir", str(cfg["ps3_tw"]),
            "--shared-art-dir", str(shared_art_dir),
            "--texconv", str(args.texconv),
            "--ai-python", str(args.ai_python),
            "--ai-model", str(args.ai_model),
            "--ai-cache", str(work_dir / "cache" / "tw_ui"),
            "--camp-tex45", str(tw_camp45),
            "--out-pak", str(packs_tw_dir / "ui_tw.portpak"),
            "--manifest", str(packs_tw_dir / "ui_tw_manifest.json"),
        ]
        if cfg["use_hd_ui_pak"] and args.hd_ui_pak is not None:
            tw_ui_cmd.extend(["--hd-ui-pak", str(args.hd_ui_pak)])
        if with_mh:
            tw_ui_cmd.extend(["--station-tex37", str(tw_st37)])
        else:
            tw_ui_cmd.extend(["--without-menghuo", "--no-station-tex37"])
        if args.no_ai:
            tw_ui_cmd.append("--no-ai")
        steps.append(("L2-TW: ui_tw (22 entries, single-pass single-owner)", tw_ui_cmd))

    if run_en:
        en_camp45 = work_dir / "en_camp_tex45.bin"
        en_st41 = work_dir / "en_station_tex41.bin"
        en_mh_voi = work_dir / "en_mh_voices_53.bin"

        if not args.skip_movies:
            steps.append((
                "L2-EN: movies_en/movie193..255.mp4 (63 cutscenes, skips already valid)",
                [
                    py, str(SCRIPT_DIR / "build_movies_en.py"),
                    "--ps2-dir", str(cfg["ps2_en"]),
                    "--out-dir", str(movies_en_dir),
                    "--ffmpeg", str(args.ffmpeg),
                    "--ffprobe", str(args.ffprobe),
                    "--workers", str(min(args.workers, 4)),
                ],
            ))

        en_mm_cmd = [
            py, str(SCRIPT_DIR / "build_musou_movie_en.py"),
            "--pc-dir", str(cfg["pc_en"]),
            "--ps2-dir", str(cfg["ps2_en"]),
            "--ps3-dir", str(cfg["ps3_eu"]),
            "--shared-art-dir", str(shared_art_dir),
            "--movies-dir", str(movies_en_dir),
            "--texconv", str(args.texconv),
            "--ffmpeg", str(args.ffmpeg),
            "--ffprobe", str(args.ffprobe),
            "--ai-python", str(args.ai_python),
            "--ai-model", str(args.ai_model),
            "--ai-cache", str(work_dir / "cache" / "en_musou_sr"),
            "--out-musou-pak", str(packs_en_dir / "musou_en.portpak"),
            "--out-musou-manifest", str(packs_en_dir / "musou_en_manifest.json"),
            "--out-movie-pak", str(packs_en_dir / "movie_en.portpak"),
            "--out-movie-manifest", str(packs_en_dir / "movie_en_manifest.json"),
            "--out-tex45", str(en_camp45),
            "--workers", str(args.workers),
            "--skip-ui-update",
        ]
        if not with_mh:
            en_mm_cmd.extend(["--without-menghuo", "--no-station-tex41"])
        if args.no_ai:
            en_mm_cmd.append("--no-ai")
        steps.append(("L2-EN: musou_en + movie_en + en_camp_tex45.bin", en_mm_cmd))

        if with_mh and cfg["psp_shared"] is not None:
            en_mh_cmd = [
                py, str(SCRIPT_DIR / "build_menghuo_en.py"),
                "--pc-dir", str(cfg["pc_en"]),
                "--ps2-dir", str(cfg["ps2_en"]),
                "--ps3-dir", str(cfg["ps3_eu"]),
                "--psp-dir", str(cfg["psp_shared"]),
                "--shared-art-dir", str(shared_art_dir),
                "--texconv", str(args.texconv),
                "--ffmpeg", str(args.ffmpeg),
                "--ai-python", str(args.ai_python),
                "--ai-model", str(args.ai_model),
                "--ai-cache", str(work_dir / "cache" / "en_mh_sr"),
                "--workers", str(args.workers),
                "--out-pak", str(packs_en_dir / "menghuo_en.portpak"),
                "--manifest", str(packs_en_dir / "menghuo_en_manifest.json"),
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
            "--pc-dir", str(cfg["pc_en"]),
            "--ps2-dir", str(cfg["ps2_en"]),
            "--ffmpeg", str(args.ffmpeg),
            "--workers", str(args.workers),
            "--out-pak", str(packs_en_dir / "scenarios_en.portpak"),
            "--out-voice", str(packs_en_dir / "voice_ext.bin"),
            "--manifest", str(packs_en_dir / "scenarios_en_manifest.json"),
        ]
        if with_mh and cfg["psp_shared"] is not None:
            en_sc_cmd.extend(["--psp-dir", str(cfg["psp_shared"]), "--append-voices", str(en_mh_voi)])
        else:
            en_sc_cmd.extend(["--without-menghuo", "--no-append-voices"])
        if args.skip_voice:
            en_sc_cmd.append("--skip-voice")
        en_sc_label = (
            "L2-EN: scenarios_en (73 entries) + voice_ext.bin (638 clips)"
            if with_mh
            else "L2-EN: scenarios_en (62 entries, 2-ISO) + voice_ext.bin (585 clips)"
        )
        steps.append((en_sc_label, en_sc_cmd))

        en_ui_cmd = [
            py, str(SCRIPT_DIR / "build_ui_en.py"),
            "--pc-dir", str(cfg["pc_en"]),
            "--ps2-dir", str(cfg["ps2_en"]),
            "--ps3-dir", str(cfg["ps3_eu"]),
            "--shared-art-dir", str(shared_art_dir),
            "--texconv", str(args.texconv),
            "--ai-python", str(args.ai_python),
            "--ai-model", str(args.ai_model),
            "--ai-cache", str(work_dir / "cache" / "en_ui_sr"),
            "--camp-tex45", str(en_camp45),
            "--out-pak", str(packs_en_dir / "ui_en.portpak"),
            "--manifest", str(packs_en_dir / "ui_en_manifest.json"),
        ]
        if with_mh:
            en_ui_cmd.extend(["--station-tex41", str(en_st41)])
        else:
            en_ui_cmd.extend(["--without-menghuo", "--no-station-tex41"])
        if args.no_ai:
            en_ui_cmd.append("--no-ai")
        steps.append(("L2-EN: ui_en (22 entries, single-pass single-owner)", en_ui_cmd))

    if not args.skip_verify:
        if cfg["is_lang_mode"]:
            lang = cfg["lang"]
            ver_cmd = [
                py, str(SCRIPT_DIR / "verify_packs.py"),
                "--target", lang,
                "--with-common",
                "--mode", cfg["mode_str"],
                "--packs-dir", str(packs_dir),
                "--shared-art-dir", str(shared_art_dir),
                "--texconv", str(args.texconv),
                "--ffprobe", str(args.ffprobe),
            ]
            if lang == "tw":
                ver_cmd.extend([
                    "--packs-tw-dir", str(packs_tw_dir),
                    "--pc-tw-dir", str(cfg["pc_tw"]),
                    "--movies-tw-dir", str(movies_tw_dir),
                ])
            else:
                ver_cmd.extend([
                    "--packs-en-dir", str(packs_en_dir),
                    "--pc-en-dir", str(cfg["pc_en"]),
                    "--movies-en-dir", str(movies_en_dir),
                ])
            if args.skip_movies:
                ver_cmd.append("--skip-movies")
            steps.append((f"Verify: verify_packs.py --target {lang} --with-common --mode {cfg['mode_str']}", ver_cmd))
        else:
            ver_cmd = [
                py, str(SCRIPT_DIR / "verify_packs.py"),
                "--target", args.target,
                "--mode", cfg["mode_str"],
                "--packs-dir", str(packs_dir),
                "--packs-tw-dir", str(packs_tw_dir),
                "--packs-en-dir", str(packs_en_dir),
                "--shared-art-dir", str(shared_art_dir),
                "--pc-tw-dir", str(cfg["pc_tw"]),
                "--pc-en-dir", str(cfg["pc_en"]),
                "--texconv", str(args.texconv),
                "--ffprobe", str(args.ffprobe),
                "--movies-en-dir", str(movies_en_dir),
                "--movies-tw-dir", str(movies_tw_dir),
            ]
            if args.skip_movies:
                ver_cmd.append("--skip-movies")
            steps.append((f"Verify: verify_packs.py --target {args.target} --mode {cfg['mode_str']}", ver_cmd))

    return steps


def main() -> int:
    ap = argparse.ArgumentParser(
        description="Build & verify _sm5mod PortPak asset packs (2-ISO base or 3-ISO full with Meng Huo)"
    )

    # Public single-language self-contained mode (recommended for end users)
    pub = ap.add_argument_group("Public single-language build (recommended)")
    pub.add_argument(
        "--lang",
        choices=("tw", "en"),
        default=None,
        help="Build Layer 1 + Layer 2 for one language only (zero cross-language paths; defaults to 2-ISO unless --psp is given)",
    )
    pub.add_argument("--pc-dir", type=Path, default=None, help="PC game install directory (containing DW6_WIN.exe or SM5_WIN.exe)")
    pub.add_argument("--ps2", type=Path, default=None, help="PS2 Special .iso file or extracted directory")
    pub.add_argument("--ps3", type=Path, default=None, help="Decrypted PS3 Empires .iso/.iso.dec or extracted directory")
    pub.add_argument("--psp", type=Path, default=None, help="Optional PSP Special .iso or extracted directory (enables 3-ISO Meng Huo)")
    pub.add_argument("--out-dir", type=Path, default=None, help="Optional output root directory (creates packs/, packs_<lang>/, movies_<lang>/, work/)")

    # Feature / mode flags
    ap.add_argument("--target", choices=("common", "tw", "en", "all"), default="all", help="Legacy multi-target mode (ignored when --lang is set)")
    ap.add_argument("--without-menghuo", action="store_true", help="Force 2-ISO base build without Meng Huo (41 officers, 523 entries)")
    ap.add_argument("--upgrade-stock-bgm-from-ps3", action="store_true", help="Upgrade all 40 stock PC BGM tracks (0..39) from PS3 (higher quality, slower)")
    ap.add_argument("--clean-stale-menghuo", action="store_true", help="Automatically delete stale 3-ISO Meng Huo packs when building 2-ISO base mode")
    ap.add_argument("--no-ref", action="store_true", help="Disable optional _ref LINKDATA (default in --lang mode)")
    ap.add_argument("--no-ai", action="store_true", help="Disable optional CUDA AI-SR (Lanczos fallback)")
    ap.add_argument("--skip-maps", action="store_true", help="Skip Layer 1 maps_hd.portpak rebuild")
    ap.add_argument("--skip-bgm", action="store_true", help="Skip Layer 1 BGMLink_ext.g1l rebuild")
    ap.add_argument("--skip-voice", action="store_true", help="Reuse existing voice_ext.bin & 53-clip MH voice streams")
    ap.add_argument("--skip-movies", action="store_true", help="Skip EN 63-movie transcode/verification")
    ap.add_argument("--build-tw-movies", action="store_true", help="Also transcode 63 TW movies into movies_tw/")
    ap.add_argument("--skip-verify", action="store_true", help="Do not run verify_packs.py after building")
    ap.add_argument("--skip-preflight", action="store_true", help="Skip 1-second preflight self-check")
    ap.add_argument("--preflight-only", action="store_true", help="Run preflight self-check and exit without building")
    ap.add_argument("--dry-run", action="store_true", help="Print build plan commands and exit 0")
    ap.add_argument("--workers", type=int, default=max(4, min(12, os.cpu_count() or 4)))

    # Output directory overrides
    ap.add_argument("--packs-dir", type=Path, default=None)
    ap.add_argument("--packs-tw-dir", type=Path, default=None)
    ap.add_argument("--packs-en-dir", type=Path, default=None)
    ap.add_argument("--work-dir", type=Path, default=None)
    ap.add_argument("--shared-art-dir", type=Path, default=None)
    ap.add_argument("--movies-tw-dir", type=Path, default=None)
    ap.add_argument("--movies-en-dir", type=Path, default=None)

    # Legacy multi-target source overrides
    ap.add_argument("--pc-tw-dir", type=Path, default=DEFAULT_PC_TW_DIR)
    ap.add_argument("--pc-en-dir", type=Path, default=DEFAULT_PC_EN_DIR)
    ap.add_argument("--ps2-tw-dir", type=Path, default=DEFAULT_PS2_TW_DIR)
    ap.add_argument("--ps2-en-dir", type=Path, default=DEFAULT_PS2_EN_DIR)
    ap.add_argument("--ps3-tw-dir", type=Path, default=DEFAULT_PS3_TW_DIR)
    ap.add_argument("--ps3-eu-dir", type=Path, default=DEFAULT_PS3_EU_DIR)
    ap.add_argument("--psp-tw-dir", type=Path, default=DEFAULT_PSP_TW_DIR)
    ap.add_argument("--ref-linkdata-dir", type=Path, default=None)
    ap.add_argument("--hd-ui-pak", type=Path, default=None)
    ap.add_argument("--texconv", type=Path, default=DEFAULT_TEXCONV)
    ap.add_argument("--ffmpeg", type=Path, default=DEFAULT_FFMPEG)
    ap.add_argument("--ffprobe", type=Path, default=DEFAULT_FFPROBE)
    ap.add_argument("--ai-python", type=Path, default=DEFAULT_AI_PYTHON)
    ap.add_argument("--ai-model", type=Path, default=DEFAULT_AI_UI_MODEL)
    args = ap.parse_args()

    # Preserve legacy defaults for --ref-linkdata-dir and --hd-ui-pak only in non---lang mode
    if args.lang is None:
        if args.ref_linkdata_dir is None:
            args.ref_linkdata_dir = DEFAULT_REF_LD_DIR
        if args.hd_ui_pak is None:
            args.hd_ui_pak = DEFAULT_HD_UI_PAK

    cfg = _resolve_runtime_config(args)

    if args.preflight_only:
        ok, _ = run_preflight(args, cfg)
        return 0 if ok else 2

    if not args.dry_run and not args.skip_preflight:
        ok, _ = run_preflight(args, cfg)
        if not ok:
            return 2

    steps = _build_plan(args, cfg)
    scope_desc = f"lang={cfg['lang']}" if cfg["is_lang_mode"] else f"target={args.target}"
    print(
        f"[build_all] {scope_desc} | mode={cfg['mode_str']} | steps={len(steps)} | "
        f"no_ai={args.no_ai} | skip_maps={args.skip_maps} | skip_voice={args.skip_voice}"
    )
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
