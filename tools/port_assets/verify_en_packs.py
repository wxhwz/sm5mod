#!/usr/bin/env python3
"""
verify_en_packs.py - Backward-Compatible EN Verification Wrapper -> verify_packs.py --target en

Preserves existing CLI flags (--pc-dir, --packs-dir, --movies-dir, --shared-art-dir,
--require-batch2, --require-batch3, --texconv, --skip-movies) while delegating 100%
of verification logic to verify_packs.py (zero _portmod dependency).
"""

from __future__ import annotations

import argparse
import sys
from pathlib import Path

SCRIPT_DIR = Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

try:
    from .common_constants import (
        DEFAULT_FFPROBE,
        DEFAULT_PACKS_DIR,
        DEFAULT_PACKS_EN_DIR,
        DEFAULT_PACKS_TW_DIR,
        DEFAULT_PC_EN_DIR,
        DEFAULT_SHARED_ART_DIR,
        DEFAULT_TEXCONV,
        REPO_ROOT,
    )
    from .verify_packs import main as verify_packs_main
except ImportError:
    from common_constants import (  # noqa: E402
        DEFAULT_FFPROBE,
        DEFAULT_PACKS_DIR,
        DEFAULT_PACKS_EN_DIR,
        DEFAULT_PACKS_TW_DIR,
        DEFAULT_PC_EN_DIR,
        DEFAULT_SHARED_ART_DIR,
        DEFAULT_TEXCONV,
        REPO_ROOT,
    )
    from verify_packs import main as verify_packs_main  # noqa: E402


def main() -> int:
    ap = argparse.ArgumentParser(description="Verify EN PortPak packs (compat wrapper -> verify_packs.py --target en)")
    ap.add_argument("--pc-dir", type=Path, default=DEFAULT_PC_EN_DIR)
    ap.add_argument("--packs-dir", type=Path, default=DEFAULT_PACKS_EN_DIR)
    ap.add_argument("--l1-packs-dir", type=Path, default=DEFAULT_PACKS_DIR)
    ap.add_argument("--packs-tw-dir", type=Path, default=DEFAULT_PACKS_TW_DIR)
    ap.add_argument("--shared-art-dir", type=Path, default=DEFAULT_SHARED_ART_DIR)
    ap.add_argument("--texconv", type=Path, default=DEFAULT_TEXCONV)
    ap.add_argument("--ffprobe", type=Path, default=DEFAULT_FFPROBE)
    ap.add_argument("--movies-dir", type=Path, default=REPO_ROOT / "movies_en")
    ap.add_argument("--require-batch2", action="store_true", help="Require Batch 2 (musou_en/movie_en/movies_en/tex45)")
    ap.add_argument("--require-batch3", action="store_true", help="Require Batch 3 (menghuo_en/tex41/638 voices)")
    ap.add_argument("--skip-movies", action="store_true", help="Skip 63-MP4 ffprobe/SHA-256 check")
    args = ap.parse_args()

    if args.require_batch3:
        en_batch = 3
    elif args.require_batch2:
        en_batch = 2
    else:
        en_batch = 1

    forwarded = [
        "--target", "en",
        "--pc-en-dir", str(args.pc_dir),
        "--packs-en-dir", str(args.packs_dir),
        "--packs-dir", str(args.l1_packs_dir),
        "--packs-tw-dir", str(args.packs_tw_dir),
        "--shared-art-dir", str(args.shared_art_dir),
        "--texconv", str(args.texconv),
        "--ffprobe", str(args.ffprobe),
        "--movies-en-dir", str(args.movies_dir),
        "--en-batch", str(en_batch),
    ]
    if args.skip_movies:
        forwarded.append("--skip-movies")
    return verify_packs_main(forwarded)


if __name__ == "__main__":
    raise SystemExit(main())
