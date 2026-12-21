#!/usr/bin/env python3
"""
s27_jieting.py - P5 High-Quality Offline Asset Builder for S27 (Jieting / 街亭之戰)

P5.1 builds all 17 terrain, far-landscape, navigation, cell-grid, minimap, 3D briefing
diorama, ambient sound, and victory camera families for map_id = 27 (80k x 80k):
  - Terrain & Far (5): stage27.sdf (2787), stage27far.sdf (2827), stage27.g1t (2867),
                       low27.g1t (2907), far27.g1t (2947)
  - Navigation (2):    area27.bin (2227, seg3.r 0..11 -> 10..21),
                       alg27.bin (2347, seg0/seg1 Z-flipped into PC coords)
  - Cell Grids (5):    NoEnter (2987), SoukaArea (3027), BurnedCell (3067),
                       SlopeCell (3107), step (3147) — all 320x320
  - Minimap (1):       mm27.lzp (2387, 512x512 BGRA8 + 13 100% solid white base masks)
  - 3D Briefing (5):   BriefBase27 (3187), BriefGnd27 (3227), BriefBase27.g1t (3267),
                       BriefGnd27.g1t (3307), BriefHeight27 (3347)
  - Audio & Cam (2):   sndstg27.bin (3427), WinCamera27.bin (3467)
  (Wait: 5 + 2 + 5 + 1 + 5 + 2 = 20 families! P5.2 adds the remaining 9 object/water
   families + Act.bin to complete all 26+4 families and merge into packs/maps_hd.portpak.)

Requires Python environment with numpy, Pillow, opencv-python, scipy (F:\\CondaEnvs\\sm5hd_ai\\python.exe)
and DirectXTex texconv.exe (F:\\Games\\Shin Sangoku Musou 5\\_hdmod\\tools\\bin\\texconv.exe).
"""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import os
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from typing import Dict, List, Optional, Tuple

import cv2
import numpy as np
from PIL import Image
from scipy.ndimage import gaussian_filter, zoom

SCRIPT_DIR = Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

from common_constants import (  # noqa: E402
    DEFAULT_PACKS_DIR,
    DEFAULT_PC_TW_DIR as DEFAULT_PC_DIR,
    DEFAULT_PS2_TW_DIR as DEFAULT_PS2_DIR,
    DEFAULT_PS3_TW_DIR as DEFAULT_PS3_DIR,
    DEFAULT_TEXCONV,
    DEFAULT_WORK_DIR,
    MINIMAP_BASE_MASK_SPECS,
    PC_TW_ENTRY_COUNT as PC_ENTRY_COUNT,
    PS3_TW_ENTRY_COUNT as PS3_ENTRY_COUNT,
    VID_ACT_BASE,
    VID_ALG_BASE,
    VID_AREA_BASE,
    VID_BRIEF_BASE_BIN,
    VID_BRIEF_BASE_G1T,
    VID_BRIEF_GND_BIN,
    VID_BRIEF_GND_G1T,
    VID_BRIEF_HEIGHT,
    VID_CELL_BURNED_BASE,
    VID_CELL_NOENTER_BASE,
    VID_CELL_SLOPE_BASE,
    VID_CELL_SOUKA_BASE,
    VID_CELL_STEP_BASE,
    VID_COLL_BASE,
    VID_FAR_G1T_BASE,
    VID_FAR_SDF_BASE,
    VID_GND_G1T_BASE,
    VID_GND_SDF_BASE,
    VID_LOW_G1T_BASE,
    VID_MINIMAP_BASE,
    VID_MODEL_C_BASE,
    VID_MODEL_G1T_BASE,
    VID_MODEL_H_BASE,
    VID_MODEL_L_BASE,
    VID_MODEL_M_BASE,
    VID_MODEL_R_BASE,
    VID_OPL2_BASE,
    VID_OPL2W_BASE,
    VID_SNDSTG_BASE,
    VID_WINCAM_BASE,
)
from common_readers import (  # noqa: E402
    LinkDataReader,
    bswap32_bytes,
    lzp2_compress_lz77 as lzp2_compress,
    lzp2_decompress,
    pack_g1t_pc as _pack_g1t_pc,
    pack_kldm as _pack_kldm,
    read_all_portpak_entries,
    split_g1t_pc as _split_g1t_pc,
    split_kldm as _split_kldm,
    verify_portpak,
    write_portpak,
)
from s27_objects import build_s27_objects_and_water  # noqa: E402

MAP_ID = 27
DEFAULT_OUT_PAK = DEFAULT_WORK_DIR / "tmp" / "s27_p51.portpak"
DEFAULT_PREVIEW_DIR = DEFAULT_WORK_DIR / "tmp" / "s27_p51_preview"

# Single-source-of-truth S27 minimap base masks (imported from common_constants.py, synced 1:1 with src/content/content_map.c)
S27_MINIMAP_BASE_MASKS: List[Tuple[int, int, int, int, int, int, bool]] = MINIMAP_BASE_MASK_SPECS[MAP_ID][2]


# ============================================================================
# PS2 LINKDATA & TIM2 / DXT Helpers
# ============================================================================

class Ps2LinkDataReader:
    def __init__(self, ps2_dir: Path):
        self.ps2_dir = ps2_dir
        idx = (ps2_dir / "LINKDATA.IDX").read_bytes()
        magic, n_ent, _n_sec, _unk = struct.unpack_from("<4sIII", idx, 0)
        assert magic == b"SM4L", f"Unexpected PS2 IDX magic {magic!r}"
        self.entries: List[Tuple[int, int]] = []
        for i in range(n_ent):
            lba, _nsec, sz, _ = struct.unpack_from("<IIII", idx, 16 + i * 16)
            self.entries.append((lba * 2048, sz))
        self.bin_f = open(ps2_dir / "LINKDATA.BIN", "rb")

    def close(self) -> None:
        self.bin_f.close()

    def __enter__(self) -> "Ps2LinkDataReader":
        return self

    def __exit__(self, *_exc) -> None:
        self.close()

    def load(self, entry_id: int) -> bytes:
        off, sz = self.entries[entry_id]
        self.bin_f.seek(off)
        return self.bin_f.read(sz)


def decode_tim2_8bpp(raw: bytes) -> np.ndarray:
    """Decode an 8bpp indexed PS2 TIM2 (with CSM1 CLUT unswizzle) to (H, W, 4) RGBA uint8."""
    assert raw[:4] == b"TIM2", f"Bad TIM2 magic {raw[:4]!r}"
    _tot, clut, img, hdr, _ccnt, _ifmt, _mip, _ctyp, ityp, w, h = struct.unpack_from(
        "<IIIHHBBBBHH", raw, 16
    )
    assert ityp == 5, f"Expected 8bpp TIM2 (ityp=5), got {ityp}"
    pix = np.frombuffer(raw[16 + hdr : 16 + hdr + img], dtype=np.uint8).reshape(h, w)
    pal_raw = np.frombuffer(raw[16 + hdr + img : 16 + hdr + img + clut], dtype=np.uint8).reshape(256, 4)
    pal = pal_raw.copy()
    for blk in range(0, 256, 32):
        pal[blk + 8 : blk + 16] = pal_raw[blk + 16 : blk + 24]
        pal[blk + 16 : blk + 24] = pal_raw[blk + 8 : blk + 16]
    pal[:, 3] = np.clip(pal[:, 3].astype(np.int32) * 2, 0, 255).astype(np.uint8)
    return pal[pix]


def decode_dxt_mip0(raw: bytes, w: int, h: int, fmt: int) -> np.ndarray:
    """Fast vectorized DXT1 (0x06) / DXT3 (0x07) / DXT5 (0x08) mip0 decoder -> (H, W, 4) RGBA u8."""
    bx, by = w // 4, h // 4
    nblk = bx * by
    if fmt == 0x06:
        blk = np.frombuffer(raw[: nblk * 8], dtype=np.uint8).reshape(by, bx, 8)
        c0 = blk[..., 0].astype(np.uint16) | (blk[..., 1].astype(np.uint16) << 8)
        c1 = blk[..., 2].astype(np.uint16) | (blk[..., 3].astype(np.uint16) << 8)
        code = (
            blk[..., 4].astype(np.uint32)
            | (blk[..., 5].astype(np.uint32) << 8)
            | (blk[..., 6].astype(np.uint32) << 16)
            | (blk[..., 7].astype(np.uint32) << 24)
        )
        a_out = np.full((by, bx, 4, 4), 255, dtype=np.uint8)
    else:
        blk = np.frombuffer(raw[: nblk * 16], dtype=np.uint8).reshape(by, bx, 16)
        c0 = blk[..., 8].astype(np.uint16) | (blk[..., 9].astype(np.uint16) << 8)
        c1 = blk[..., 10].astype(np.uint16) | (blk[..., 11].astype(np.uint16) << 8)
        code = (
            blk[..., 12].astype(np.uint32)
            | (blk[..., 13].astype(np.uint32) << 8)
            | (blk[..., 14].astype(np.uint32) << 16)
            | (blk[..., 15].astype(np.uint32) << 24)
        )
        if fmt == 0x07:
            ab = blk[..., :8]
            a_out = np.zeros((by, bx, 4, 4), dtype=np.uint8)
            for py in range(4):
                a_out[..., py, 0] = (ab[..., py * 2] & 0xF) * 17
                a_out[..., py, 1] = (ab[..., py * 2] >> 4) * 17
                a_out[..., py, 2] = (ab[..., py * 2 + 1] & 0xF) * 17
                a_out[..., py, 3] = (ab[..., py * 2 + 1] >> 4) * 17
        else:
            a0 = blk[..., 0].astype(np.int32)
            a1 = blk[..., 1].astype(np.int32)
            bits = np.zeros((by, bx), dtype=np.uint64)
            for k in range(6):
                bits |= blk[..., 2 + k].astype(np.uint64) << (8 * k)
            pal = np.zeros((by, bx, 8), dtype=np.uint8)
            pal[..., 0] = a0
            pal[..., 1] = a1
            gt = a0 > a1
            for k in range(2, 8):
                v_gt = ((8 - k) * a0 + (k - 1) * a1 + 3) // 7
                v_le = ((6 - k) * a0 + (k - 1) * a1 + 2) // 5 if k < 6 else (0 if k == 6 else 255)
                pal[..., k] = np.where(gt, v_gt, v_le)
            a_out = np.zeros((by, bx, 4, 4), dtype=np.uint8)
            for pi in range(16):
                ai = ((bits >> (3 * pi)) & 7).astype(np.int32)
                a_out[..., pi // 4, pi % 4] = np.take_along_axis(pal, ai[..., None], axis=-1)[..., 0]

    def rgb565(c: np.ndarray) -> np.ndarray:
        r = ((c >> 11) & 31) * 255 // 31
        g = ((c >> 5) & 63) * 255 // 63
        b = (c & 31) * 255 // 31
        return np.stack([r, g, b], axis=-1).astype(np.int32)

    p0 = rgb565(c0)
    p1 = rgb565(c1)
    p2 = (2 * p0 + p1 + 1) // 3
    p3 = (p0 + 2 * p1 + 1) // 3
    cpal = np.stack([p0, p1, p2, p3], axis=-2).astype(np.uint8)
    rgb = np.zeros((by, bx, 4, 4, 3), dtype=np.uint8)
    for pi in range(16):
        ci = ((code >> (2 * pi)) & 3).astype(np.int32)
        for ch in range(3):
            rgb[..., pi // 4, pi % 4, ch] = np.take_along_axis(cpal[..., ch], ci[..., None], axis=-1)[..., 0]
    rgba = np.concatenate([rgb, a_out[..., None]], axis=-1)
    return rgba.transpose(0, 2, 1, 3, 4).reshape(h, w, 4)


def encode_dxt_payload(rgba_u8: np.ndarray, fmt_str: str, mips: int, texconv: Path) -> bytes:
    """Encode (H, W, 4) RGBA uint8 to raw DXT1/DXT3/DXT5 payload (all mip levels, no DDS header)."""
    assert texconv.exists(), f"Missing texconv.exe at {texconv}"
    h, w = rgba_u8.shape[:2]
    with tempfile.TemporaryDirectory(prefix="s27_tc_") as td:
        tdp = Path(td)
        in_png = tdp / "in.png"
        out_dds = tdp / "in.dds"
        Image.fromarray(rgba_u8, mode="RGBA").save(in_png, compress_level=1)
        cmd = [
            str(texconv),
            "-nologo",
            "-y",
            "-f", fmt_str,
            "-m", str(mips),
            "-if", "FANT",
            "-o", str(tdp),
            str(in_png),
        ]
        res = subprocess.run(cmd, capture_output=True)
        if res.returncode != 0 or not out_dds.exists():
            raise RuntimeError(
                f"texconv failed ({res.returncode}): "
                f"{res.stdout.decode('mbcs', 'replace')}\n{res.stderr.decode('mbcs', 'replace')}"
            )
        dds = out_dds.read_bytes()
    assert dds[:4] == b"DDS ", "Invalid DDS output from texconv"
    ddsh, ddsw = struct.unpack_from("<II", dds, 12)
    ddsm = struct.unpack_from("<I", dds, 28)[0] or 1
    assert ddsw == w and ddsh == h and ddsm == mips, (
        f"texconv mismatch: got {ddsw}x{ddsh} m={ddsm}, expected {w}x{h} m={mips}"
    )
    return dds[128:]


# ============================================================================
# Step 1: Parse PS2 #1059 sec[0] & Build High-Precision 321x321 Terrain Data
# ============================================================================

def load_ps2_s27_terrain_grid(ps2: Ps2LinkDataReader) -> Dict[str, np.ndarray]:
    """Decode PS2 #1059 sec[0] (161x161, 500u step) into PC orientation (Z_pc = (160 - iz) * 500).
    Repairs all 567 void zero-height holes via harmonic neighbor diffusion and edge-preserving
    bicubic upsamples to PC native 321x321 (250u step, covering 0..80000 x 0..80000)."""
    d1059 = ps2.load(1059)
    offs = list(struct.unpack_from("<13I", d1059, 0))
    s0 = d1059[offs[0] : offs[1]]
    gw, gh = struct.unpack_from("<2I", s0, 0)
    assert gw == 160 and gh == 160, f"Unexpected PS2 S27 sec[0] grid {gw}x{gh}"

    v = np.frombuffer(
        s0[28 : 28 + 161 * 161 * 24],
        dtype=np.dtype([
            ("y", "<f4"), ("u4", "<u4"), ("u8", "<u4"), ("vis", "<u4"),
            ("c1", "4u1"), ("c2", "4u1"),
        ]),
    ).reshape(161, 161)

    # Flip axis 0: Z_pc = (160 - iz_ps2) * 500; negate Y: Y_pc = -y_ps2
    y_raw = (-v["y"][::-1, :]).astype(np.float64)
    u4_lo = (v["u4"][::-1, :] & 0xFF).astype(np.uint8)
    # Exact 160x160 quad cells (row/col 160 in PS2 #1059 sec[0] are dummy 0 padding for 161st vertex).
    # Quad (iz_ps2, ix) spans Z_pc in [(159-iz_ps2)*500 .. (160-iz_ps2)*500], so flip [159::-1, :160]!
    u4_cells_160 = v["u4"][159::-1, :160].copy()
    c2_cells_160 = v["c2"][159::-1, :160, :].copy()
    # Authoritative PS2 NoEnter wall grid (byte +19 = c1.a & 0x7F; verified in SLAJ 0x175380/0x175EF0/off_370CD0):
    # 0=walkable, 1=blocked, 2/3/4/5=45-deg diagonal walls (same code numbering as PC NoEnter after Z-flip!).
    noenter_ps2_160 = (v["c1"][159::-1, :160, 3] & 0x7F).astype(np.uint8)
    assert int(noenter_ps2_160.max()) <= 5, f"Unexpected PS2 sec[0] b19 wall code max={noenter_ps2_160.max()}"
    u8 = v["u8"][::-1, :].copy()
    vis = v["vis"][::-1, :].copy()
    c1 = v["c1"][::-1, :, :].copy()

    # 1. Repair zero-height void pits (567 vertices where y_raw <= 1.0) via harmonic relaxation
    holes = y_raw <= 1.0
    n_holes = int(holes.sum())
    assert n_holes == 567, f"Expected 567 zero-height void holes in PS2 #1059, got {n_holes}"

    # Seed holes via nearest valid neighbor first, then run 96 harmonic Laplace iterations
    y_rep = y_raw.copy()
    valid = ~holes
    # Iterative frontier fill so every hole starts from valid perimeter heights
    filled = valid.copy()
    while not filled.all():
        f_float = filled.astype(np.float64)
        ysum = np.zeros_like(y_rep)
        wsum = np.zeros_like(y_rep)
        for dz, dx, wt in [(-1, 0, 1.0), (1, 0, 1.0), (0, -1, 1.0), (0, 1, 1.0),
                           (-1, -1, 0.7), (-1, 1, 0.7), (1, -1, 0.7), (1, 1, 0.7)]:
            yp = np.pad(y_rep * f_float, ((1, 1), (1, 1)), mode="edge")
            wp = np.pad(f_float, ((1, 1), (1, 1)), mode="edge")
            ysum += wt * yp[1 + dz : 1 + dz + 161, 1 + dx : 1 + dx + 161]
            wsum += wt * wp[1 + dz : 1 + dz + 161, 1 + dx : 1 + dx + 161]
        newly = (~filled) & (wsum > 1e-6)
        y_rep[newly] = ysum[newly] / wsum[newly]
        filled |= newly

    # Harmonic Laplace smoothing strictly inside original holes
    for _ in range(96):
        yp = np.pad(y_rep, ((1, 1), (1, 1)), mode="edge")
        avg = 0.25 * (yp[:-2, 1:-1] + yp[2:, 1:-1] + yp[1:-1, :-2] + yp[1:-1, 2:])
        y_rep[holes] = avg[holes]

    # Also detect & fix any extreme vis==0 deep drop spikes (>1800u below all 4 cardinal neighbors)
    yp = np.pad(y_rep, ((1, 1), (1, 1)), mode="edge")
    nbr_min = np.minimum.reduce([yp[:-2, 1:-1], yp[2:, 1:-1], yp[1:-1, :-2], yp[1:-1, 2:]])
    nbr_max = np.maximum.reduce([yp[:-2, 1:-1], yp[2:, 1:-1], yp[1:-1, :-2], yp[1:-1, 2:]])
    spikes = (vis == 0) & ((y_rep < nbr_min - 1800.0) | (y_rep > nbr_max + 1800.0))
    n_spikes = int(spikes.sum())
    if n_spikes > 0:
        avg4 = 0.25 * (yp[:-2, 1:-1] + yp[2:, 1:-1] + yp[1:-1, :-2] + yp[1:-1, 2:])
        y_rep[spikes] = avg4[spikes]

    # 2. Edge-preserving clamped bicubic upsampling 161x161 -> 321x321 (exact 250u step)
    y_cubic = zoom(y_rep, 321.0 / 161.0, order=3)
    # Build local 2x2 cell min/max bounds from original 161x161 to eliminate all Gibbs overshoot!
    cmin = np.minimum.reduce([y_rep[:-1, :-1], y_rep[1:, :-1], y_rep[:-1, 1:], y_rep[1:, 1:]])
    cmax = np.maximum.reduce([y_rep[:-1, :-1], y_rep[1:, :-1], y_rep[:-1, 1:], y_rep[1:, 1:]])
    y_321 = y_cubic.copy()
    # Lock exact original grid vertices at even coordinates (0, 2, ..., 320)
    y_321[0::2, 0::2] = y_rep
    # Clamp horizontal edge midpoints to [min(left, right), max(left, right)]
    h_lo = np.minimum(y_rep[:, :-1], y_rep[:, 1:])
    h_hi = np.maximum(y_rep[:, :-1], y_rep[:, 1:])
    y_321[0::2, 1::2] = np.clip(y_321[0::2, 1::2], h_lo, h_hi)
    # Clamp vertical edge midpoints to [min(top, bot), max(top, bot)]
    v_lo = np.minimum(y_rep[:-1, :], y_rep[1:, :])
    v_hi = np.maximum(y_rep[:-1, :], y_rep[1:, :])
    y_321[1::2, 0::2] = np.clip(y_321[1::2, 0::2], v_lo, v_hi)
    # Clamp cell center midpoints to local 2x2 [cmin, cmax]
    y_321[1::2, 1::2] = np.clip(y_321[1::2, 1::2], cmin, cmax)

    # 3. Compute smooth unit normals (nx, ny, nz) at 250u spacing
    gx = np.gradient(y_321, 250.0, axis=1)
    gz = np.gradient(y_321, 250.0, axis=0)
    inv_len = 1.0 / np.sqrt(gx * gx + 1.0 + gz * gz)
    nx = (-gx * inv_len).astype(np.float32)
    ny = (inv_len).astype(np.float32)
    nz = (-gz * inv_len).astype(np.float32)

    # 4. Multi-scale 8-direction Horizon Ambient Occlusion (radii 1, 2, 4, 8, 14 cells)
    ao_acc = np.zeros((321, 321), dtype=np.float64)
    dirs = [(-1, 0), (1, 0), (0, -1), (0, 1), (-1, -1), (-1, 1), (1, -1), (1, 1)]
    radii = [1, 2, 4, 8, 14]
    for dz, dx in dirs:
        step_dist = 250.0 * math.hypot(dx, dz)
        max_sin = np.zeros((321, 321), dtype=np.float64)
        for r in radii:
            yp = np.pad(y_321, ((r, r), (r, r)), mode="edge")
            y_far = yp[r + dz * r : r + dz * r + 321, r + dx * r : r + dx * r + 321]
            dh = np.maximum(0.0, y_far - y_321)
            dist = step_dist * r
            sin_h = dh / np.sqrt(dh * dh + dist * dist)
            max_sin = np.maximum(max_sin, sin_h)
        ao_acc += 1.0 - max_sin
    ao_321 = np.clip(ao_acc / len(dirs), 0.35, 1.0)
    # Soften AO slightly so shadows look natural and rich
    ao_321 = gaussian_filter(ao_321, sigma=0.7)

    # 5. Fuse Horizon-AO with PS2 sec[0] c1 vertex color, calibrated to PC SDFV RGB (mean ~190, [95..238])
    #    Apply gentle warm loess balance (1.05, 1.00, 0.88) to compensate for PC G0's cold cyan-blue ambient
    #    (Amb=(0.25,0.33,0.50), R/B=0.50) vs PS2 #1059 sec[4] neutral-warm ambient (Amb=(0.76,0.81,0.88), R/B=0.86),
    #    keeping sky/characters/props under authentic G0 daylight with zero runtime shader overhead.
    c1_321 = cv2.resize(c1[:, :, :3].astype(np.float32), (321, 321), interpolation=cv2.INTER_LINEAR)
    # Normalize c1 luminance around 1.0 so we preserve PS2's artistic light/shadow contrast without darkening
    c1_norm = np.clip(c1_321 / 160.0, 0.65, 1.20)
    warm_bal = np.array([1.05, 1.00, 0.88], dtype=np.float32)[None, None, :]
    vcol_rgb = np.clip(
        np.rint(212.0 * (0.45 + 0.55 * ao_321[:, :, None]) * (0.55 + 0.45 * c1_norm) * warm_bal),
        90, 240,
    ).astype(np.uint8)
    vcol_rgba = np.concatenate([vcol_rgb, np.full((321, 321, 1), 255, dtype=np.uint8)], axis=-1)

    print(
        f"  [Terrain] PS2 #1059 decoded: repaired {n_holes} void holes + {n_spikes} spikes; "
        f"y_321=[{y_321.min():.1f}, {y_321.max():.1f}], ny_min={ny.min():.3f}, "
        f"vcol_mean={vcol_rgb.mean(axis=(0,1)).round(1).tolist()}"
    )
    return {
        "y_161": y_rep,
        "y_321": y_321.astype(np.float32),
        "nx": nx,
        "ny": ny,
        "nz": nz,
        "ao_321": ao_321.astype(np.float32),
        "vcol_rgba": vcol_rgba,
        "u4_161": u4_lo,
        "u4_cells_160": u4_cells_160,
        "c2_cells_160": c2_cells_160,
        "noenter_ps2_160": noenter_ps2_160,
        "u8_161": u8,
        "vis_161": vis,
        "c1_161": c1,
    }


# ============================================================================
# Step 2: Material Weight Map (sWMap[0..3]), stage27.g1t & low27.g1t
# ============================================================================

def build_swmap_and_terrain_textures(
    terr: Dict[str, np.ndarray],
    pc: LinkDataReader,
    ps2: Ps2LinkDataReader,
    texconv: Path,
) -> Tuple[np.ndarray, bytes, bytes, np.ndarray]:
    """Build:
      - W_play (640, 640, 12) float32 layer weights over playable [0..80000, 0..80000]
      - stage27.g1t (VID 2867): S11 layers [0..11] verbatim + 4x 1024x1024 DXT3 sWMap [12..15]
      - low27.g1t   (VID 2907): 2048x2048 DXT5 baked from tiled S11[0..11] * W_play * vcol
      - ref975_rgb  (256, 256, 3): official PS2 #975 briefing map RGB (reused for BriefGnd27.g1t)"""
    # Load official PS2 #975 (256x256 TIM2 with blue west river & green west / golden east palette)
    b975 = ps2.load(975)
    k975 = b975.find(b"TIM2")
    assert k975 >= 0, "Missing TIM2 in PS2 #975"
    ref975_rgba = decode_tim2_8bpp(b975[k975:])
    ref975_rgb = ref975_rgba[:, :, :3].copy()

    # Load PC S15 stage15.g1t (#586, Yellow Turban — authored for G0 blue-sky lighting matching
    # PS2 #1059 sec[4] Col0=(1.10,1.06,0.88), Amb=(0.76,0.81,0.88)!) — reuse layers [0..11] verbatim!
    # Also paired with _hdmod virtual alias 2867 -> 586[0..11] for 4K ai_3d_dat2 + BC5 normal maps.
    s15_flags, s15_blobs = _split_g1t_pc(pc.load(571 + 15))
    assert len(s15_blobs) == 16

    # Exact PS2 #1059 sec[0] 160x160 2-layer terrain shader decode:
    #   mat0   = u4 & 0xFF           (0..18, index into 19-entry tail material table -> #1031 tex u0)
    #   mat1   = (u4 >> 16) & 0xFF   (0..18, 2nd-pass overlay material when bit 31 is set)
    #   has_m1 = (u4 & 0x80000000) != 0 (8,213 / 25,600 cells)
    #   c2[0..3] in {0, 128}: 4-corner Gouraud alpha for pass-2 (PC-oriented: 0=SW, 1=NW, 2=SE, 3=NE)
    #
    # PC S15 (#586) 12-layer palette (all calibrated for G0 blue-sky lighting, matte specA 6..17):
    #   L0: compacted loess dirt/gravel (116,105,79)   L1: rich golden loess dirt   (109,96,60)
    #   L2: warm brown earth/soil       (93,84,54)     L3: dark green mtn slope 1K  (61,73,52)
    #   L4: warm loess hillside 1K      (97,87,54)     L5: lush green grass         (57,70,43)
    #   L6: grey cliff rock             (93,91,81)     L7: warm rocky strata/cliff  (90,80,54)
    #   L8: deep forest moss            (48,60,45)     L9: light stone/pebbles      (111,103,87)
    #   L10: bright warm sandy road     (173,149,103)  L11: dark damp earth/rock    (61,54,43)
    #
    # 20-entry palette table (0..18 = PS2 u4 mat IDs, 19 = u4==18 east scree vs 18 = west river):
    pal = np.zeros((20, 12), dtype=np.float32)
    def set_pal(mid: int, weights: Dict[int, float]) -> None:
        for li, wv in weights.items():
            pal[mid, li] = wv

    set_pal(0,  {3: 0.60, 5: 0.40})             # u0=1  (57,71,44)  dark green mountain slope
    set_pal(1,  {0: 0.40, 6: 0.35, 2: 0.25})    # u0=0  (95,92,77)  earthy brown-grey dirt/rock
    set_pal(2,  {1: 0.48, 4: 0.36, 10: 0.16})   # u0=5  (152,135,106) warm golden loess hillside
    set_pal(3,  {2: 0.45, 7: 0.30, 1: 0.25})    # u0=4  (106,90,78) brown earth / rocky soil
    set_pal(4,  {1: 0.40, 5: 0.38, 10: 0.22})   # u0=7  (118,119,85) yellow-green dry grass
    set_pal(5,  {5: 0.45, 2: 0.35, 8: 0.20})    # u0=10 (85,87,61)  olive mossy grass
    set_pal(6,  {10: 0.48, 1: 0.37, 0: 0.15})   # u0=6  (198,183,147) warm sandy loess road (no HDR blowout)
    set_pal(7,  {1: 0.62, 2: 0.26, 10: 0.12})   # u0=3  (158,139,115) rich golden loess highland dirt
    for bm in range(8, 16):
        set_pal(bm, {1: 0.45, 0: 0.35, 10: 0.20})  # u0=8 13 base plazas
    set_pal(16, {5: 0.72, 1: 0.28})             # u0=11 (101,119,68) bright green grass
    set_pal(17, {11: 0.75, 2: 0.25})            # u0=9  (63,56,47)  dark damp earth/rock
    set_pal(18, {9: 0.65, 11: 0.35})            # u0=2  west valley riverbed pebbles + damp bank
    set_pal(19, {9: 0.50, 6: 0.30, 7: 0.20})    # u0=2  east rockfall scree pebbles + rock

    u4_cells = terr["u4_cells_160"]
    c2_cells = terr["c2_cells_160"]
    x_160 = (np.arange(160, dtype=np.float32) * 500.0 + 250.0)[None, :]
    is_east_160 = x_160 >= 21000.0

    m0 = np.clip((u4_cells & 0xFF).astype(np.int32), 0, 18)
    m1 = np.clip(((u4_cells >> 16) & 0xFF).astype(np.int32), 0, 18)
    has_m1 = ((u4_cells & 0x80000000) != 0).astype(np.float32)
    m0 = np.where((m0 == 18) & is_east_160, 19, m0)
    m1 = np.where((m1 == 18) & is_east_160, 19, m1)

    W0_160 = pal[m0]  # (160, 160, 12)
    W1_160 = pal[m1]  # (160, 160, 12)

    # Rasterize 160x160 PS2 cells -> 640x640 (4x4 sWMap pixels/cell) using exact 4-corner c2 bilinear alpha
    a_sw = (c2_cells[:, :, 0] >= 128).astype(np.float32) * has_m1
    a_nw = (c2_cells[:, :, 1] >= 128).astype(np.float32) * has_m1
    a_se = (c2_cells[:, :, 2] >= 128).astype(np.float32) * has_m1
    a_ne = (c2_cells[:, :, 3] >= 128).astype(np.float32) * has_m1
    sub = np.array([0.125, 0.375, 0.625, 0.875], dtype=np.float32)
    sv = sub[None, :, None, None]
    su = sub[None, None, None, :]
    alpha_640 = (
        (1.0 - sv) * (1.0 - su) * a_nw[:, None, :, None]
        + (1.0 - sv) * su * a_ne[:, None, :, None]
        + sv * (1.0 - su) * a_sw[:, None, :, None]
        + sv * su * a_se[:, None, :, None]
    ).reshape(640, 640)

    W0_640 = np.repeat(np.repeat(W0_160, 4, axis=0), 4, axis=1)
    W1_640 = np.repeat(np.repeat(W1_160, 4, axis=0), 4, axis=1)
    W_play = W0_640 * (1.0 - alpha_640[:, :, None]) + W1_640 * alpha_640[:, :, None]

    # Very light Gaussian anti-aliasing (sigma=0.85) preserves PS2's crisp c2 transitions without stair-stepping
    for li in range(12):
        W_play[:, :, li] = gaussian_filter(W_play[:, :, li], sigma=0.85)

    # Add subtle deterministic macro variation noise on flat dirt/loess regions (prevents flat look)
    rng = np.random.default_rng(27057)
    n_lo = gaussian_filter(rng.standard_normal((640, 640)).astype(np.float32), sigma=10.0)
    n_lo = np.clip(n_lo / (np.std(n_lo) + 1e-6) * 0.08, -0.15, 0.15)
    delta = np.clip(n_lo, -0.12, 0.12) * np.minimum(W_play[:, :, 1], W_play[:, :, 10])
    W_play[:, :, 1] = np.maximum(0.0, W_play[:, :, 1] + delta)
    W_play[:, :, 10] = np.maximum(0.0, W_play[:, :, 10] - delta)

    # High-resolution steep cliff rock override from 321x321 surface normal ny!
    ref_161 = cv2.resize(ref975_rgb.astype(np.float32), (161, 161), interpolation=cv2.INTER_AREA)
    green_excess = ref_161[:, :, 1] - 0.5 * (ref_161[:, :, 0] + ref_161[:, :, 2])
    greenness = gaussian_filter(np.clip((green_excess + 2.0) / 14.0, 0.0, 1.0), sigma=1.5)
    ny_640 = cv2.resize(terr["ny"], (640, 640), interpolation=cv2.INTER_LINEAR)
    g_640 = cv2.resize(greenness.astype(np.float32), (640, 640), interpolation=cv2.INTER_LINEAR)
    cliff_t = np.clip((0.82 - ny_640) / 0.25, 0.0, 0.88)
    # Keep roads (mat0==6) clear on moderate inclines
    road_640 = np.repeat(np.repeat((m0 == 6).astype(np.float32), 4, axis=0), 4, axis=1)
    cliff_t = cliff_t * (1.0 - 0.60 * road_640)
    W_play *= (1.0 - cliff_t[:, :, None])
    W_play[:, :, 7] += cliff_t * (0.55 - 0.15 * g_640)  # Warm rocky cliff strata
    W_play[:, :, 6] += cliff_t * (0.25 - 0.05 * g_640)  # Grey cliff rock
    W_play[:, :, 3] += cliff_t * (0.20 + 0.20 * g_640)  # Dark green mountain slope on west

    # Strict normalization: sum(W_play, axis=-1) == 1.0 everywhere
    wsum = np.maximum(W_play.sum(axis=-1, keepdims=True), 1e-6)
    W_play /= wsum

    # Embed playable [0:640, 0:640] into 1024x1024 sWMap (grid_span = 512 -> 1024px, playable = 320 -> 640px)
    W_full = np.zeros((1024, 1024, 12), dtype=np.float32)
    W_full[:640, :640, :] = W_play
    # Replicate outer edge 8px to avoid bilinear border artifacts at gx=320 / gz=320
    W_full[:640, 640:648, :] = W_play[:, 639:640, :]
    W_full[640:648, :648, :] = W_full[639:640, :648, :]
    # Fill remaining padding with layer 0 = 1.0 (matches PC convention)
    W_full[:648, 648:, 0] = 1.0
    W_full[648:, :, 0] = 1.0

    # Pack into 4 RGBA sWMap textures using exact shader formula: w_{k,c} = RGB_{k,c} * A_k
    sw_rgbas: List[np.ndarray] = []
    recon_sum = np.zeros((1024, 1024), dtype=np.float32)
    for k in range(4):
        wk = W_full[:, :, k * 3 : k * 3 + 3]
        ak = np.clip(wk.sum(axis=-1, keepdims=True), 0.0, 1.0)
        rgbk = np.where(ak > 1e-5, np.clip(wk / np.maximum(ak, 1e-5), 0.0, 1.0), 0.0)
        rgba = np.zeros((1024, 1024, 4), dtype=np.uint8)
        rgba[:, :, :3] = np.clip(np.rint(rgbk * 255.0), 0, 255).astype(np.uint8)
        rgba[:, :, 3] = np.clip(np.rint(ak[:, :, 0] * 255.0), 0, 255).astype(np.uint8)
        sw_rgbas.append(rgba)
        recon_sum += (rgba[:, :, :3].astype(np.float32).sum(axis=-1) * rgba[:, :, 3].astype(np.float32)) / 255.0
    sw_err = np.abs(recon_sum - 255.0)
    print(
        f"  [sWMap] Packed 4x 1024x1024 RGBA (PS2 2-layer u4/c2 + S15 G0): effective sum mean={recon_sum.mean():.2f}, "
        f"|err|<=2: {(sw_err <= 2.0).mean()*100:.2f}%, max_err={sw_err.max():.1f}"
    )

    # Encode 4 sWMap textures to DXT3 (9 mips) via texconv & prepend exact S11 1024x1024 sWMap 8B header (addr=0x11!)
    # (S15's own sWMap is 512x512; S11's sWMap header is 1024x1024 DXT3 9-mip matching our 1024x1024 sWMap!)
    _, s11_blobs_hdr = _split_g1t_pc(pc.load(571 + 11))
    sw_hdr8 = s11_blobs_hdr[12][:8]
    assert sw_hdr8[1] == 0x07 and sw_hdr8[4] == 0x11, f"Unexpected 1024x1024 sWMap hdr {sw_hdr8.hex()}"
    out_blobs = list(s15_blobs[:12])
    for k in range(4):
        dxt3_raw = encode_dxt_payload(sw_rgbas[k], "DXT3", 9, texconv)
        blob = sw_hdr8 + dxt3_raw
        assert len(blob) == len(s11_blobs_hdr[12 + k]), (
            f"sWMap[{k}] size mismatch: {len(blob)} != {len(s11_blobs_hdr[12 + k])}"
        )
        out_blobs.append(blob)
    stage_g1t = _pack_g1t_pc(s15_flags, out_blobs)

    # Build 2048x2048 low27.g1t by compositing actual decoded S15[0..11] RGBA tiled textures * W_play * vcol!
    # SDFX repeats for PC S15 (#540): L3=(8,8), L4=(8,8), all others=(3,3) per 32-cell tile -> 30 or 80 across 320 cells.
    sdfx_reps = [30, 30, 30, 80, 80, 30, 30, 30, 30, 30, 30, 30]
    low_rgba_f = np.zeros((2048, 2048, 4), dtype=np.float32)
    for li in range(12):
        w_li = cv2.resize(W_play[:, :, li], (2048, 2048), interpolation=cv2.INTER_LINEAR)
        if w_li.max() < 1e-4:
            continue
        b = s15_blobs[li]
        tw = 1 << (b[2] & 0xF)
        th = 1 << (b[2] >> 4)
        tex_rgba = decode_dxt_mip0(b[8:], tw, th, b[1])
        # Tile cleanly at ~2048 / reps resolution
        rep = sdfx_reps[li]
        tile_px = max(32, int(round(2048.0 / rep)))
        tile_sm = cv2.resize(tex_rgba, (tile_px, tile_px), interpolation=cv2.INTER_AREA)
        nt = (2048 + tile_px - 1) // tile_px
        tiled = np.tile(tile_sm, (nt, nt, 1))[:2048, :2048, :].astype(np.float32)
        low_rgba_f += tiled * w_li[:, :, None]

    # Multiply RGB by Horizon-AO + PS2 c1 shading, and modulate specular Alpha lightly by AO so shadowed ravines stay matte.
    vcol_2048 = cv2.resize(terr["vcol_rgba"][:, :, :3].astype(np.float32) / 215.0, (2048, 2048), interpolation=cv2.INTER_LINEAR)
    low_rgb_u8 = np.clip(np.rint(low_rgba_f[:, :, :3] * np.clip(vcol_2048, 0.50, 1.15)), 0, 255).astype(np.uint8)
    ao_2048 = cv2.resize(terr["ao_321"].astype(np.float32), (2048, 2048), interpolation=cv2.INTER_LINEAR)
    low_a_u8 = np.clip(np.rint(low_rgba_f[:, :, 3] * np.clip(ao_2048, 0.45, 1.05)), 0, 180).astype(np.uint8)
    low_rgba = np.concatenate([low_rgb_u8, low_a_u8[:, :, None]], axis=-1)

    low15_flags, low15_blobs = _split_g1t_pc(pc.load(594 + 15))
    low_hdr8 = low15_blobs[0][:8]
    assert low_hdr8[1] == 0x08 and low_hdr8[4] == 0x11
    low_dxt5 = encode_dxt_payload(low_rgba, "DXT5", 10, texconv)
    low_blob = low_hdr8 + low_dxt5
    assert len(low_blob) == len(low15_blobs[0]), f"low27 size {len(low_blob)} != S15 {len(low15_blobs[0])}"
    low_g1t = _pack_g1t_pc(low15_flags, [low_blob])

    print(
        f"  [G1T] stage27.g1t={len(stage_g1t):,} B (12 S15 G0 + 4 DXT3 sWMap), "
        f"low27.g1t={len(low_g1t):,} B (2048x2048 DXT5, mean_RGB={low_rgb_u8.mean(axis=(0,1)).round(1).tolist()}, "
        f"spec_A={float(low_a_u8.mean()):.1f})"
    )
    return W_play, stage_g1t, low_g1t, ref975_rgb, low_rgb_u8


# ============================================================================
# Step 3: stage27.sdf (VID 2787) & stage27far.sdf (VID 2827) + far27.g1t
# ============================================================================

def _build_tile_strip_cw(subdiv: int, step: int) -> List[int]:
    """Generate a single parity-preserving CW triangle strip covering a (subdiv x subdiv)
    tile grid at stride `step` (step=1 -> 32x32 quads; step=2 -> 16x16 quads).
    Verified CW winding: first triangle (row1_col0, row0_col0, row1_col1) ->
      p1-p0 = (0, 0, -dz), p2-p0 = (+dx, 0, 0) -> cross(p1-p0, p2-p0) = (0, -dx*dz, 0)?
    WAIT: verify exact cross product!
      If p0=(x, z), p1=(x, z+dz), p2=(x+dx, z):
        p1-p0 = (0, 0, +dz), p2-p0 = (+dx, 0, 0) -> cross = (0, +dx*dz, 0) > 0 (+Y UP)!
    Let's verify for all rows using degenerate connectors preserving even parity!"""
    coords = list(range(0, subdiv, step))
    strips: List[List[int]] = []
    for rz in range(len(coords) - 1):
        z0 = coords[rz]
        z1 = coords[rz + 1]
        row: List[int] = []
        for cx in coords:
            # First 3 vertices: (cx0, z0), (cx0, z1), (cx1, z0)
            # p1 - p0 = (0, 0, +step), p2 - p0 = (+step, 0, 0)
            # cross(p1-p0, p2-p0) = (0*0 - step*0, step*step - 0, 0) = (0, +step^2, 0) -> +Y UP!
            row.append(z0 * subdiv + cx)
            row.append(z1 * subdiv + cx)
        strips.append(row)

    out = list(strips[0])
    for s in strips[1:]:
        if len(out) & 1:
            out.extend((out[-1], s[0], s[0]))
        else:
            out.extend((out[-1], s[0]))
        out.extend(s)
    return out


def _extract_sdf_chunks(data: bytes) -> List[Tuple[bytes, bytes, bytes]]:
    pos = 20
    chunks = []
    while pos < len(data):
        ct, cv, csz = struct.unpack_from("<4s4sI", data, pos)
        chunks.append((ct, cv, data[pos : pos + csz]))
        pos += csz
    assert pos == len(data)
    return chunks


def build_stage27_sdf(
    terr: Dict[str, np.ndarray],
    W_play: np.ndarray,
    pc: LinkDataReader,
) -> Tuple[bytes, float]:
    """Build native PC SDF_0050 stage27.sdf (320x320 cells, 321x321 verts, 10x10 tiles)."""
    s11_chunks = _extract_sdf_chunks(pc.load(525 + 11))
    s11_by_tag: Dict[bytes, bytes] = {}
    s11_sdfi: List[bytes] = []
    for ct, _cv, blob in s11_chunks:
        if ct == b"SDFI":
            s11_sdfi.append(blob)
        else:
            s11_by_tag[ct] = blob

    # 1. SDFL: exact copy of S11 (512,512,320,320,250.0,33,2) with calibrated height_scale
    y_321 = terr["y_321"]
    max_y = float(y_321.max())
    height_scale = math.ceil((max_y / 4094.0) * 100.0) / 100.0  # ~2.48 -> max_h <= 4094 (0 truncation!)
    sdfl = bytearray(s11_by_tag[b"SDFL"])
    struct.pack_into("<f", sdfl, 48, height_scale)

    # 2. SDFX from S15 (#540, matches stage15.g1t[0..11] L3/L4 1024^2 rep=8.0, others rep=3.0);
    #    SDFB, SDFM verbatim from S11 (1024x1024 sWMap, standard material)
    s15_chunks = _extract_sdf_chunks(pc.load(525 + 15))
    sdfx = next(b for ct, _, b in s15_chunks if ct == b"SDFX")
    sdfb = s11_by_tag[b"SDFB"]
    sdfm = s11_by_tag[b"SDFM"]

    # 3. SDFT: 100 tiles (10x10), listing every layer 0..11 with max weight > 0.012 in that 64x64 sWMap block
    sdft_body = bytearray()
    for tz in range(10):
        for tx in range(10):
            patch = W_play[tz * 64 : (tz + 1) * 64, tx * 64 : (tx + 1) * 64, :]
            active = [li for li in range(12) if float(patch[:, :, li].max()) > 0.012]
            if not active:
                active = [0]
            sdft_body.extend(struct.pack("<I", len(active)))
            sdft_body.extend(struct.pack(f"<{len(active)}I", *active))
    sdft = struct.pack("<4s4sIII", b"SDFT", b"0010", 20 + len(sdft_body), 0, 100) + bytes(sdft_body)

    # 4. SDFC: 320x320 u16 (0x4000 valid cell bit | 12-bit active layer mask from 2x2 sWMap block)
    w_cells = W_play.reshape(320, 2, 320, 2, 12).max(axis=(1, 3))  # (320, 320, 12)
    sdfc_arr = np.full((320, 320), 0x4000, dtype=np.uint16)
    for li in range(12):
        sdfc_arr |= np.where(w_cells[:, :, li] > 0.012, np.uint16(1 << li), np.uint16(0))
    sdfc_bytes = sdfc_arr.astype("<u2").tobytes()
    sdfc = struct.pack("<4s4sIIIH", b"SDFC", b"0050", 22 + len(sdfc_bytes), 0, 320 * 320, 0) + sdfc_bytes

    # 5. SDFV: 321x321 vertices {i16 h, u16 flg=0, f32 nx, f32 ny, f32 nz, 4B RGBA8}
    h_i16 = np.clip(np.rint(y_321 / height_scale), 0, 4095).astype("<i2")
    assert int(h_i16.max()) <= 4095 and int(h_i16.min()) >= 0
    v_dtype = np.dtype([
        ("h", "<i2"), ("flg", "<u2"), ("nx", "<f4"), ("ny", "<f4"), ("nz", "<f4"), ("rgba", "4u1"),
    ])
    v_arr = np.zeros((321, 321), dtype=v_dtype)
    v_arr["h"] = h_i16
    v_arr["flg"] = 0
    v_arr["nx"] = terr["nx"]
    v_arr["ny"] = terr["ny"]
    v_arr["nz"] = terr["nz"]
    v_arr["rgba"] = terr["vcol_rgba"]
    sdfv_bytes = v_arr.tobytes()
    sdfv = struct.pack("<4s4sIII", b"SDFV", b"0010", 20 + len(sdfv_bytes), 0, 321 * 321) + sdfv_bytes

    # 6. SDFI: 600 chunks = 2 levels x (100x(B0 strip, B1 empty list) + 100x(C skirt))
    def pack_sdfi(idxs: List[int], typ: int) -> bytes:
        n = len(idxs)
        hdr = struct.pack("<4s4sIIII", b"SDFI", b"0010", 24 + n * 4, 0, n, typ)
        return hdr + (struct.pack(f"<{n}I", *idxs) if n else b"")

    strip_lvl0 = pack_sdfi(_build_tile_strip_cw(33, 2), 0)  # Coarse LOD (16x16 quads)
    strip_lvl1 = pack_sdfi(_build_tile_strip_cw(33, 1), 0)  # Full detail (32x32 quads)
    empty_list = pack_sdfi([], 1)

    # Reuse S11's verified full-edge 280-idx skirt chunk (tile 11 in Level 1) for Level 1,
    # and S11 Level 0 full-edge skirt (or same 280-idx skirt, all valid vertices 1089..1352!)
    lvl1_skirts = s11_sdfi[500:600]
    best_skirt_l1 = max(lvl1_skirts, key=len)
    lvl0_skirts = s11_sdfi[200:300]
    best_skirt_l0 = max(lvl0_skirts, key=len)

    sdfi_all = bytearray()
    # Level 0 (coarse): 100 x (B0, B1) + 100 x C
    for _ in range(100):
        sdfi_all.extend(strip_lvl0)
        sdfi_all.extend(empty_list)
    for _ in range(100):
        sdfi_all.extend(best_skirt_l0)
    # Level 1 (full): 100 x (B0, B1) + 100 x C
    for _ in range(100):
        sdfi_all.extend(strip_lvl1)
        sdfi_all.extend(empty_list)
    for _ in range(100):
        sdfi_all.extend(best_skirt_l1)

    body = bytes(sdfl) + sdfx + sdft + sdfb + sdfm + sdfc + sdfv + bytes(sdfi_all)
    total_sz = 20 + len(body)
    out = struct.pack("<4s4sIII", b"SDF_", b"0050", total_sz, 20, 0) + body
    print(
        f"  [SDF] stage27.sdf={len(out):,} B (321x321, h_scale={height_scale:.2f}, "
        f"h=[{int(h_i16.min())}..{int(h_i16.max())}], 600 SDFI chunks)"
    )
    return out, height_scale


def build_stage27_far_sdf(terr: Dict[str, np.ndarray], pc: LinkDataReader) -> Tuple[bytes, bytes]:
    """Build 80k x 80k seamlessly stitched stage27far.sdf (VID 2827) from PC S15 stage15far.sdf
    (#563, 128x128, cell=2000, origin=(-88000,-88000), inner cutout [44..84]x[44..84]),
    plus verbatim PC S15 far15.g1t (#632) as far27.g1t (VID 2947) for G0-matched distant hills."""
    far_g1t = pc.load(617 + 15)
    s15_far_raw = pc.load(548 + 15)
    chunks = _extract_sdf_chunks(s15_far_raw)

    # Extract S15 far heightfield (129x129)
    sdfl_b = next(b for ct, _, b in chunks if ct == b"SDFL")
    sdfv_b = next(b for ct, _, b in chunks if ct == b"SDFV")
    s15_hscale = struct.unpack_from("<f", sdfl_b, 48)[0]
    v_dtype = np.dtype([
        ("h", "<i2"), ("flg", "<u2"), ("nx", "<f4"), ("ny", "<f4"), ("nz", "<f4"), ("rgba", "4u1"),
    ])
    fv = np.frombuffer(sdfv_b[20:], dtype=v_dtype).reshape(129, 129).copy()
    H_s15 = fv["h"].astype(np.float64) * s15_hscale

    # Sample stage27.sdf exact height on the [44..84]x[44..84] inner box perimeter (step 2000u = 8 cells of 250u)
    y_321 = terr["y_321"].astype(np.float64)
    # Build (41, 41) sampled grid for fx in [44..84], fz in [44..84]
    y_inner41 = y_321[::8, ::8]  # exact 41x41 at 0, 2000, ..., 80000!
    perim_mean = float(np.concatenate([y_inner41[0, :], y_inner41[-1, :], y_inner41[:, 0], y_inner41[:, -1]]).mean())
    s15_ring = np.concatenate([H_s15[43, 43:86], H_s15[85, 43:86], H_s15[43:86, 43], H_s15[43:86, 85]])
    s15_ring_mean = float(s15_ring.mean())
    # Lift S15 outer mountains smoothly so their base elevation matches Jieting's elevated plateau (~4500u)
    base_lift = max(0.0, perim_mean - s15_ring_mean - 600.0)

    H_new = np.zeros((129, 129), dtype=np.float64)
    for fz in range(129):
        for fx in range(129):
            # Strictly inside [45..83]x[45..83]: keep 0 (hidden under playable terrain, zero z-fighting!)
            if 45 <= fx <= 83 and 45 <= fz <= 83:
                H_new[fz, fx] = 0.0
                continue
            # Clamp (fx, fz) to nearest point on [44..84]x[44..84] perimeter
            cx = min(max(fx, 44), 84)
            cz = min(max(fz, 44), 84)
            h_edge = y_inner41[cz - 44, cx - 44]
            dist = math.hypot(fx - cx, fz - cz)
            if dist <= 1e-6:
                # Exact perimeter seam: tuck 40u below main terrain edge to avoid z-fighting crack
                H_new[fz, fx] = max(0.0, h_edge - 40.0)
            else:
                # Smooth cosine blend over 16 far-cells (32,000u) into S15 mountain backdrop
                h_outer = H_s15[fz, fx] + base_lift
                if dist < 16.0:
                    w = 0.5 * (1.0 + math.cos(math.pi * dist / 16.0))
                    H_new[fz, fx] = w * (h_edge - 40.0) + (1.0 - w) * h_outer
                else:
                    H_new[fz, fx] = h_outer

    # Smooth outer seam lightly (strictly outside inner cutout)
    H_sm = gaussian_filter(H_new, sigma=0.7)
    for fz in range(129):
        for fx in range(129):
            if 45 <= fx <= 83 and 45 <= fz <= 83:
                continue
            if (fx in (44, 84) and 44 <= fz <= 84) or (fz in (44, 84) and 44 <= fx <= 84):
                continue
            H_new[fz, fx] = H_sm[fz, fx]

    # Quantize & recompute normals
    far_hscale = math.ceil((float(H_new.max()) / 4094.0) * 100.0) / 100.0
    gx = np.gradient(H_new, 2000.0, axis=1)
    gz = np.gradient(H_new, 2000.0, axis=0)
    inv_l = 1.0 / np.sqrt(gx * gx + 1.0 + gz * gz)
    fv["h"] = np.clip(np.rint(H_new / far_hscale), 0, 4095).astype("<i2")
    fv["nx"] = (-gx * inv_l).astype(np.float32)
    fv["ny"] = inv_l.astype(np.float32)
    fv["nz"] = (-gz * inv_l).astype(np.float32)

    out_chunks = bytearray()
    for ct, _cv, blob in chunks:
        if ct == b"SDFL":
            sb = bytearray(blob)
            struct.pack_into("<f", sb, 48, far_hscale)
            out_chunks.extend(sb)
        elif ct == b"SDFV":
            vb = fv.tobytes()
            out_chunks.extend(struct.pack("<4s4sIII", b"SDFV", b"0010", 20 + len(vb), 0, 129 * 129))
            out_chunks.extend(vb)
        else:
            out_chunks.extend(blob)

    far_sdf = struct.pack("<4s4sIII", b"SDF_", b"0050", 20 + len(out_chunks), 20, 0) + bytes(out_chunks)
    assert len(far_sdf) == len(s15_far_raw)
    print(
        f"  [Far] stage27far.sdf={len(far_sdf):,} B (h_scale={far_hscale:.2f}, max_H={H_new.max():.0f}, "
        f"base_lift={base_lift:.0f}), far27.g1t={len(far_g1t):,} B (S15 verbatim)"
    )
    return far_sdf, far_g1t


# ============================================================================
# Step 4: area27.bin (VID 2227), alg27.bin (VID 2347) & 5 Cell Grids (320x320)
# ============================================================================

def build_area27_and_alg27(ps2: Ps2LinkDataReader) -> Tuple[bytes, bytes, List[dict], np.ndarray, np.ndarray]:
    """Build area27.bin (seg3.r 0..11 -> 10..21) and alg27.bin (seg0/seg1 Z-flipped to PC coords)."""
    # 1. area27.bin (#64)
    area = bytearray(ps2.load(64))
    assert len(area) == 50176
    segs = [struct.unpack_from("<II", area, 4 + i * 8) for i in range(5)]
    o2, _ = segs[2]
    o3, _ = segs[3]
    o4, _ = segs[4]
    seg4 = list(area[o4 : o4 + 24])
    assert seg4[:22] == list(range(1, 11)) + list(range(86, 98)), f"Unexpected area27 seg4: {seg4}"

    # Compute node cell lists from seg2 (96x96x5B)
    node_cells: Dict[int, List[Tuple[int, int]]] = {}
    for z in range(96):
        for x in range(96):
            n0, n1, _b2, _b3, b4 = area[o2 + (z * 96 + x) * 5 : o2 + (z * 96 + x) * 5 + 5]
            if b4 != 6:
                if n0 < 128:
                    node_cells.setdefault(n0, []).append((x, z))
                if n1 < 128:
                    node_cells.setdefault(n1, []).append((x, z))

    bases: List[dict] = []
    max_adj_dist = 0.0
    for b in range(20):
        bt, nid, r_old = area[o3 + b * 3 : o3 + b * 3 + 3]
        if bt == 7:
            continue
        r_new = r_old
        if b < 12:
            assert r_old == b, f"Expected area27 base[{b}].r == {b}, got {r_old}"
            r_new = b + 10
            area[o3 + b * 3 + 2] = r_new
        pts = node_cells[nid]
        xs = [p[0] for p in pts]
        zs = [p[1] for p in pts]
        cx = sum(xs) / len(xs) * 1000.0 + 500.0
        cz = sum(zs) / len(zs) * 1000.0 + 500.0
        adj_dist = -1.0
        if r_new < 24 and seg4[r_new] in node_cells:
            npts = node_cells[seg4[r_new]]
            nx_c = sum(p[0] for p in npts) / len(npts) * 1000.0 + 500.0
            nz_c = sum(p[1] for p in npts) / len(npts) * 1000.0 + 500.0
            adj_dist = math.hypot(cx - nx_c, cz - nz_c) / 1000.0
            max_adj_dist = max(max_adj_dist, adj_dist)
        bases.append({
            "idx": b, "bt": bt, "nid": nid, "r": r_new,
            "cx": cx, "cz": cz,
            "mm_ox": min(xs) * 4, "mm_oy": min(zs) * 4,
            "mm_w": (max(xs) - min(xs) + 1) * 4, "mm_h": (max(zs) - min(zs) + 1) * 4,
            "adj_dist": adj_dist,
        })
    assert len(bases) == 13 and max_adj_dist <= 5.0, (
        f"area27 base count={len(bases)} max_adj_dist={max_adj_dist:.2f}"
    )

    # 2. alg27.bin (#156): Z-flip seg0 (off=36) & seg1 (off=18468) within [0:320, 0:320]!
    # Empirically proven on S00 (98.8%) & S11 (97.8%): PS2 alg stores Z south-to-north while PC is north-to-south!
    alg = bytearray(ps2.load(156))
    assert len(alg) == 37256
    seg0_pc = np.ones((384, 384), dtype=np.uint8)
    seg1_pc = np.ones((384, 384), dtype=np.uint8)
    raw0 = np.unpackbits(np.frombuffer(alg[36 : 36 + 18432], dtype=np.uint8), bitorder="little").reshape(384, 384)
    raw1 = np.unpackbits(np.frombuffer(alg[18468 : 18468 + 18432], dtype=np.uint8), bitorder="little").reshape(384, 384)
    seg0_pc[:320, :320] = raw0[:320, :320][::-1, :]
    seg1_pc[:320, :320] = raw1[:320, :320][::-1, :]
    alg[36 : 36 + 18432] = np.packbits(seg0_pc.ravel(), bitorder="little").tobytes()
    alg[18468 : 18468 + 18432] = np.packbits(seg1_pc.ravel(), bitorder="little").tobytes()

    print(
        f"  [Nav] area27: 13 bases verified, seg3.r fixed 0..11->10..21 (max_adj_dist={max_adj_dist:.1f} cells); "
        f"alg27: seg0/seg1 Z-flipped (walkable={(seg1_pc[:320,:320]==0).sum()}/{320*320})"
    )
    return bytes(area), bytes(alg), bases, seg0_pc[:320, :320].copy(), seg1_pc[:320, :320].copy()


def _apply_diagonal_corners(bin_blocked: np.ndarray) -> np.ndarray:
    """Convert binary blocked grid (0=walkable, 1=blocked) into Koei PC cell grid with
    45-degree diagonal corner codes (2, 3, 4, 5) verified on PC S00 & S11:
      2: N & E walkable, S & W blocked (SW triangle blocked)
      3: S & W walkable, N & E blocked (NE triangle blocked)
      4: S & E walkable, N & W blocked (NW triangle blocked)
      5: N & W walkable, S & E blocked (SE triangle blocked)"""
    out = bin_blocked.astype(np.uint8).copy()
    b = bin_blocked.astype(bool)
    # Interior cells only [1:-1, 1:-1]
    c = b[1:-1, 1:-1]
    n_w = ~b[:-2, 1:-1]
    s_w = ~b[2:, 1:-1]
    w_w = ~b[1:-1, :-2]
    e_w = ~b[1:-1, 2:]
    sub = out[1:-1, 1:-1]
    sub[c & n_w & e_w & (~s_w) & (~w_w)] = 2
    sub[c & s_w & w_w & (~n_w) & (~e_w)] = 3
    sub[c & s_w & e_w & (~n_w) & (~w_w)] = 4
    sub[c & n_w & w_w & (~s_w) & (~e_w)] = 5
    return out


def _expand_ps2_noenter_160_to_320(noenter_160: np.ndarray) -> np.ndarray:
    """Exact geometric 2x subdivision of PS2 sec[0] byte+19 (c1.a & 0x7F, 500u cells, Z-flipped)
    into PC native 250u NoEnter (320x320) preserving exact 45-degree diagonal wall line equations:
      0 -> [[0,0],[0,0]]  (open)
      1 -> [[1,1],[1,1]]  (solid wall)
      2 -> [[2,0],[1,2]]  (SW blocked, NE open, normal +X/-Z; SLAJ 0x1769E0 == PC 0x4B4470)
      3 -> [[3,1],[0,3]]  (NE blocked, SW open, normal -X/+Z; SLAJ 0x176670 == PC 0x4B43A0)
      4 -> [[1,4],[4,0]]  (NW blocked, SE open, normal +X/+Z; SLAJ 0x176330 == PC 0x4B41E0)
      5 -> [[0,5],[5,1]]  (SE blocked, NW open, normal -X/-Z; SLAJ 0x175FC0 == PC 0x4B42C0)
    Cross-validated against PC official NoEnter00 (98.99% exact / 99.32% binary) & NoEnter11 (98.38% / 98.84%)."""
    h, w = noenter_160.shape
    out = np.zeros((h * 2, w * 2), dtype=np.uint8)
    tbl = {
        0: ((0, 0), (0, 0)),
        1: ((1, 1), (1, 1)),
        2: ((2, 0), (1, 2)),
        3: ((3, 1), (0, 3)),
        4: ((1, 4), (4, 0)),
        5: ((0, 5), (5, 1)),
    }
    for code, ((tl, tr), (bl, br)) in tbl.items():
        m = noenter_160 == code
        out[0::2, 0::2][m] = tl
        out[0::2, 1::2][m] = tr
        out[1::2, 0::2][m] = bl
        out[1::2, 1::2][m] = br
    return out


def build_cell_grids(
    terr: Dict[str, np.ndarray],
    alg_seg0: np.ndarray,
    alg_seg1: np.ndarray,
    bases: List[dict],
    mm_alpha_320: Optional[np.ndarray] = None,
) -> Dict[int, bytes]:
    """Build all 5 320x320 PC cell grids: NoEnter, SoukaArea, BurnedCell, SlopeCell, step."""
    # 1. SlopeCell: directly from Z-flipped alg27 seg1 (99.57% exact match on PC S11!) + diagonal corners
    slope_bin = alg_seg1.copy()
    # Keep 2-cell outer rim blocked
    slope_bin[:2, :] = 1
    slope_bin[-2:, :] = 1
    slope_bin[:, :2] = 1
    slope_bin[:, -2:] = 1
    slope_grid = _apply_diagonal_corners(slope_bin)

    # 2. NoEnter: directly from authoritative PS2 #1059 sec[0] byte+19 (c1.a & 0x7F, P5.3 Bugfix 18)!
    #    Replaces the old P5.1 minimap+u4==18 river_guard heuristic which created false invisible walls
    #    on dry u4==18 cliff ridges (e.g. west cliff jump-down cx=68, cz=135..137 & NW headwaters cx=72..80,
    #    cz=32..39) and accidentally erased 992 real PS2 wall cells (main-camp backs, village huts, cliffs).
    u4_320 = cv2.resize(terr["u4_161"], (320, 320), interpolation=cv2.INTER_NEAREST)
    noenter_grid = _expand_ps2_noenter_160_to_320(terr["noenter_ps2_160"])
    # Outer 2-cell rim is already 100% blocked in PS2 #1059; enforce defensively so units never clip outside 0..80000
    noenter_grid[:2, :] = 1
    noenter_grid[-2:, :] = 1
    noenter_grid[:, :2] = 1
    noenter_grid[:, -2:] = 1
    n_conflict = int(((noenter_grid != 0) & (alg_seg1 == 0)).sum())
    assert n_conflict == 0, f"PS2 NoEnter conflicts with walkable alg27 seg1 on {n_conflict} cells!"
    jump_ledges = (alg_seg1 == 1) & (noenter_grid == 0)

    # 3. SoukaArea: 320x320 all 1 (matching PC S00 & S11 99.5%+)
    souka_grid = np.ones((320, 320), dtype=np.uint8)

    # 4. BurnedCell: 320x320 (bit 3 = 0x08 west valley river water; bit 1/2/4/6 exact per-prop masks merged in P5.2)
    # Use exact 2D flood-filled wet basin (P5.3 Bugfix 11) so dry u4==18 mountain ridges (e.g. Y=5050u)
    # never trigger false water-splash bits/footsteps while the iz=98..99 shallow ford is properly wet!
    from s27_objects import compute_s27_west_river_profile_and_mask

    _, _, _, wet_212_120, _ = compute_s27_west_river_profile_and_mask(terr)
    wet_320 = np.zeros((320, 320), dtype=bool)
    wet_320[:212, :120] = wet_212_120

    burned_grid = np.zeros((320, 320), dtype=np.uint8)
    burned_grid[wet_320] |= 0x08  # water splash / shallow river flag
    # Note (P5.3 Bugfix 12): Do NOT pre-paint coarse base rectangles with bit 4 (0x10) here;
    # P5.2 Section 5b rasterizes exact COLK world AABB (+-1 cell) bit 4 for every destructible
    # sub-object (mt+0x2C != 0), covering both base structures and off-base supply crates/jars
    # while eliminating ~13,000 false-positive bit-4 cells (~12x fewer melee raycasts).

    # 5. step (PETS): 320x320 footstep surface materials (0=dirt/road, 17=grass/rock, 153=water/riverbed)
    step_grid = np.full((320, 320), 17, dtype=np.uint8)  # default grass/mountain rock
    dirt_u4 = (u4_320 == 6) | (u4_320 == 7) | ((u4_320 >= 8) & (u4_320 <= 15)) | (u4_320 == 2) | (u4_320 == 4)
    step_grid[dirt_u4] = 0
    step_grid[wet_320] = 153  # wet riverbed / water footsteps

    hdr4 = struct.pack("<2H", 320, 320)
    step_hdr = b"PETS" + struct.pack("<2H", 320, 320) + b"\x00" * 8

    print(
        f"  [Cells] 320x320: NoEnter walk={(noenter_grid==0).sum()} (+{int(jump_ledges.sum())} cliff-jump cells) "
        f"diag={((noenter_grid>=2)&(noenter_grid<=5)).sum()}, Slope walk={(slope_grid==0).sum()}, "
        f"Burned water={wet_320.sum()}"
    )
    return {
        VID_CELL_NOENTER_BASE + MAP_ID: hdr4 + noenter_grid.tobytes(),
        VID_CELL_SOUKA_BASE + MAP_ID: hdr4 + souka_grid.tobytes(),
        VID_CELL_BURNED_BASE + MAP_ID: burned_grid.tobytes(),
        VID_CELL_SLOPE_BASE + MAP_ID: hdr4 + slope_grid.tobytes(),
        VID_CELL_STEP_BASE + MAP_ID: step_hdr + step_grid.tobytes(),
    }


# ============================================================================
# Step 5: mm27.lzp (VID 2387) — 512x512 BGRA8 + 13 Solid White Base Masks
# ============================================================================

def build_mm27_lzp(ps2: Ps2LinkDataReader) -> Tuple[bytes, np.ndarray]:
    """Build mm27.lzp from official PS2 #1445 MMAP[27] (160x160 -> crisp 320x320)
    + 13 100% solid white base masks matching S27_MINIMAP_BASE_MASKS (zero gaps, zero void spill!)."""
    mm_pack = ps2.load(1445)
    offs = []
    p = 0
    while True:
        k = mm_pack.find(b"TIM2", p)
        if k < 0:
            break
        offs.append(k)
        p = k + 4
    assert len(offs) == 28, f"Expected 28 TIM2s in PS2 #1445, got {len(offs)}"

    raw256 = decode_tim2_8bpp(mm_pack[offs[27] :])
    # Crop exact 160x160 Jieting minimap at x=[0..160), y=[96..256) (verified against MMAP[11] vs PC mm11!)
    crop160 = raw256[96:256, 0:160, :].copy()

    # Alpha-dilate RGB before Lanczos4 2x upscale to eliminate dark border halos
    rgb_f = crop160[:, :, :3].astype(np.float32)
    mask = crop160[:, :, 3] >= 16
    ker = np.array([[1, 2, 1], [2, 0, 2], [1, 2, 1]], dtype=np.float32)
    for _ in range(4):
        inv = ~mask
        if not inv.any():
            break
        w = mask.astype(np.float32)
        ws = cv2.filter2D(w, -1, ker, borderType=cv2.BORDER_REPLICATE)
        fill = inv & (ws > 1e-4)
        for c in range(3):
            cs = cv2.filter2D(rgb_f[:, :, c] * w, -1, ker, borderType=cv2.BORDER_REPLICATE)
            rgb_f[:, :, c] = np.where(fill, cs / np.maximum(ws, 1e-4), rgb_f[:, :, c])
        mask |= fill

    rgb320 = cv2.resize(rgb_f, (320, 320), interpolation=cv2.INTER_LANCZOS4)
    # Gentle unsharp mask for crisp roads, river & dark base outlines
    blur320 = cv2.GaussianBlur(rgb320, (3, 3), 0.7)
    rgb320 = np.clip(np.rint(rgb320 + 0.35 * (rgb320 - blur320)), 0, 255).astype(np.uint8)

    a320 = cv2.resize(crop160[:, :, 3].astype(np.float32), (320, 320), interpolation=cv2.INTER_LINEAR)
    a320 = np.where(a320 >= 110.0, 255, 0).astype(np.uint8)
    # Zero RGB on transparent pixels for clean LZP2 compression
    rgb320[a320 == 0] = 0

    canvas = np.zeros((512, 512, 4), dtype=np.uint8)
    canvas[:320, :320, :3] = rgb320
    canvas[:320, :320, 3] = a320

    # Paint all 13 100% solid white base masks & strictly assert zero overlap / zero void spill!
    for i, (ux, uy, uw, uh, ox, oy, fill_solid) in enumerate(S27_MINIMAP_BASE_MASKS):
        assert 0 <= ux and ux + uw <= 512 and 0 <= uy and uy + uh <= 512
        assert not (ux < 320 and uy < 320), f"Mask {i} overlaps base map!"
        assert 0 <= ox and ox + uw <= 320 and 0 <= oy and oy + uh <= 320
        for j in range(i + 1, len(S27_MINIMAP_BASE_MASKS)):
            ux2, uy2, uw2, uh2, _, _, _ = S27_MINIMAP_BASE_MASKS[j]
            assert not (ux < ux2 + uw2 and ux2 < ux + uw and uy < uy2 + uh2 and uy2 < uy + uh), (
                f"Masks {i} and {j} overlap!"
            )
        void_cnt = int((a320[oy : oy + uh, ox : ox + uw] == 0).sum())
        assert void_cnt == 0, f"S27 mm27 mask[{i}] at ({ox},{oy} {uw}x{uh}) spills {void_cnt} px onto void!"
        assert fill_solid
        canvas[uy : uy + uh, ux : ux + uw, :] = 255

    # Pack GT1G 0500 (1x 512x512 BGRA8 fmt=0x01, matching PC mm00..mm26 header verbatim)
    bgra = np.ascontiguousarray(canvas[:, :, [2, 1, 0, 3]], dtype=np.uint8)
    tex_hdr = bytes([0x10, 0x01, 0x99, 0x00, 0x00, 0x10, 0x01, 0x00])  # mips=1, fmt=0x01, 512x512
    g1t = _pack_g1t_pc([0x00000001], [tex_hdr + bgra.tobytes()])
    mm_lzp = lzp2_compress(g1t)
    print(f"  [Minimap] mm27.lzp={len(mm_lzp):,} B (512x512 BGRA8, 320x320 map + 13 solid white masks, 0 void spill)")
    return mm_lzp, canvas


# ============================================================================
# Step 6: 3D Briefing Diorama 5 Families (BriefGnd, BriefBase, BriefHeight)
# ============================================================================

def _translate_brief_base_m1g(src_m1g: bytes, dst_cx: float, dst_y: float, dst_cz: float) -> bytes:
    """Clone a PC S11 BriefBase _M1G template and translate all vertex positions & GM1G bbox
    to center (dst_cx, dst_y, dst_cz) in briefing coordinates (world / 100)."""
    out = bytearray(src_m1g)
    nc = struct.unpack_from("<I", out, 20)[0]
    pos = 24
    for _ in range(nc):
        cm, _cv, csz = struct.unpack_from("<4s4sI", out, pos)
        if cm == b"GM1G":
            bx = struct.unpack_from("<6f", out, pos + 20)
            old_cx = (bx[0] + bx[3]) * 0.5
            old_y0 = bx[1]
            old_cz = (bx[2] + bx[5]) * 0.5
            dx = dst_cx - old_cx
            dy = dst_y - old_y0
            dz = dst_cz - old_cz
            struct.pack_into(
                "<6f", out, pos + 20,
                bx[0] + dx, bx[1] + dy, bx[2] + dz,
                bx[3] + dx, bx[4] + dy, bx[5] + dz,
            )
            nsub = struct.unpack_from("<I", out, pos + 44)[0]
            sp = pos + 48
            for _ in range(nsub):
                st, ssz, scnt = struct.unpack_from("<III", out, sp)
                if st == 0x10004:
                    p4 = sp + 12
                    for _ in range(scnt):
                        _u, stride, nv = struct.unpack_from("<III", out, p4)
                        p4 += 12
                        for vi in range(nv):
                            vp = p4 + vi * stride
                            x, y, z = struct.unpack_from("<3f", out, vp)
                            struct.pack_into("<3f", out, vp, x + dx, y + dy, z + dz)
                        p4 += stride * nv
                sp += ssz
            break
        pos += csz
    return bytes(out)


def _build_brief_gnd_m1g(y_81: np.ndarray, ao_81: np.ndarray, pc: LinkDataReader) -> bytes:
    """Build a clean 2-submesh PC GM1G 0040 BriefGnd27.bin (0 residual water planes!):
      - Submesh 0 (mat=0 -> BriefGnd27.g1t[1] 1024x1024): 81x81 terrain mesh (x,z in 0..800, y=y_81/120)
        with baked Horizon-AO vertex colors (mean ~215, matching PC S11 BriefGnd11 mean=214.1!).
      - Submesh 1 (mat=1 -> BriefGnd27.g1t[0] 256x128):  4-sided perimeter diorama skirt down to y=0
        with full-bright vcol=255, proportional height-based V UV (matching PC S11 submesh[3]),
        and slight upward normal tilt so the warm rock wall catches sunlight naturally.
    Clones FM1G/SM1G/MM1G and GM1G material/shader header templates directly from PC S11 BriefGnd11."""
    _, bg11 = _split_kldm(pc.load(805 + 11))
    src = bg11[0]
    # Extract FM1G, SM1G, MM1G chunks and template GM1G subchunks 0x10001/3/5/6/8/9
    prefix_chunks = bytearray()
    src_gm1g = None
    pos = 24
    for _ in range(struct.unpack_from("<I", src, 20)[0]):
        cm, _cv, csz = struct.unpack_from("<4s4sI", src, pos)
        if cm == b"GM1G":
            src_gm1g = src[pos : pos + csz]
        else:
            prefix_chunks.extend(src[pos : pos + csz])
        pos += csz
    assert src_gm1g is not None

    src_subs: Dict[int, Tuple[int, bytes]] = {}
    sp = 48
    for _ in range(struct.unpack_from("<I", src_gm1g, 44)[0]):
        st, ssz, scnt = struct.unpack_from("<III", src_gm1g, sp)
        src_subs[st] = (scnt, src_gm1g[sp + 12 : sp + ssz])
        sp += ssz

    # Build terrain vertices (81x81 = 6,561 verts) + 4-side skirt vertices (4 * 81 * 2 = 648 verts)
    # Vertex layout: 36B {3f pos, 3f normal, 4B RGBA8, 2f uv}
    h81 = (y_81 / 120.0).astype(np.float32)
    gx = np.gradient(h81, 10.0, axis=1)
    gz = np.gradient(h81, 10.0, axis=0)
    il = 1.0 / np.sqrt(gx * gx + 1.0 + gz * gz)
    nx81, ny81, nz81 = (-gx * il), il, (-gz * il)

    # Bake Horizon-AO vertex colors matching PC S11 BriefGnd11 (min~145, mean~215, max=255)
    ao_lo, ao_hi = np.percentile(ao_81, [2, 98])
    ao_t = np.clip((ao_81 - ao_lo) / max(float(ao_hi - ao_lo), 1e-4), 0.0, 1.0)
    vcol_81 = np.clip(np.rint(145.0 + 110.0 * (ao_t ** 0.80)), 140, 255).astype(np.uint8)

    vb = bytearray()
    # 0 .. 6560: terrain top surface
    for iz in range(81):
        for ix in range(81):
            vc = int(vcol_81[iz, ix])
            vb.extend(struct.pack(
                "<6f4B2f",
                ix * 10.0, float(h81[iz, ix]), iz * 10.0,
                float(nx81[iz, ix]), float(ny81[iz, ix]), float(nz81[iz, ix]),
                vc, vc, vc, 255,
                ix / 80.0, iz / 80.0,
            ))

    # Terrain strip indices (prim_type=4 D3DPT_TRIANGLESTRIP, CW cross_y > 0 verified on S11!)
    ib_terr = _build_tile_strip_cw(81, 1)

    # Skirt vertices & strip indices (4 edges: North z=0, East x=800, South z=800, West x=0)
    # Match PC S11 submesh[3]: full-bright vcol=255, proportional height-based V UV (1:1 texel aspect),
    # and gentle +0.20 Y normal tilt (within S11 skirt ny in [-0.44..+0.75]) for natural side lighting.
    skirt_base = 81 * 81
    ib_skirt_strips: List[List[int]] = []
    n_horiz = 1.0 / math.hypot(1.0, 0.20)
    n_up = 0.20 * n_horiz
    edges = [
        # (points [(ix, iz)...], outward tilted normal (nx, ny, nz))
        ([(ix, 0) for ix in range(81)], (0.0, n_up, -n_horiz)),            # North
        ([(80, iz) for iz in range(81)], (n_horiz, n_up, 0.0)),            # East
        ([(ix, 80) for ix in range(80, -1, -1)], (0.0, n_up, n_horiz)),    # South
        ([(0, iz) for iz in range(80, -1, -1)], (-n_horiz, n_up, 0.0)),    # West
    ]
    v_cur = skirt_base
    for pts, (enx, eny, enz) in edges:
        strip: List[int] = []
        for k, (ix, iz) in enumerate(pts):
            u_s = (k / 80.0) * 4.0
            y_top = float(h81[iz, ix])
            v_top = max(0.0, 1.0 - y_top / 100.0)
            # Top vertex, then bottom vertex at y=0
            vb.extend(struct.pack("<6f4B2f", ix * 10.0, y_top, iz * 10.0, enx, eny, enz, 255, 255, 255, 255, u_s, v_top))
            vb.extend(struct.pack("<6f4B2f", ix * 10.0, 0.0, iz * 10.0, enx, eny, enz, 255, 255, 255, 255, u_s, 1.0))
            strip.append(v_cur)
            strip.append(v_cur + 1)
            v_cur += 2
        ib_skirt_strips.append(strip)

    ib_skirt = list(ib_skirt_strips[0])
    for s in ib_skirt_strips[1:]:
        if len(ib_skirt) & 1:
            ib_skirt.extend((ib_skirt[-1], s[0], s[0]))
        else:
            ib_skirt.extend((ib_skirt[-1], s[0]))
        ib_skirt.extend(s)

    n_verts_total = v_cur
    ib_all = ib_terr + ib_skirt
    i_start_terr = 0
    i_cnt_terr = len(ib_terr)
    i_start_skirt = len(ib_terr)
    i_cnt_skirt = len(ib_skirt)

    # Assemble GM1G 0040 subchunks:
    # 0x10001: keep 1 material lighting record (record 2 from S11 = terrain matte lighting!)
    s1_body = src_subs[0x10001][1]
    mat_rec2 = s1_body[4 + 2 * 64 : 4 + 3 * 64]
    sub1_b = s1_body[:4] + mat_rec2  # cnt=1

    # 0x10002: 2 texture bindings (mat 0 -> tex 1 [1024x1024 map], mat 1 -> tex 0 [256x128 skirt])
    # Copy exact 16B+12B record format from S11 BriefGnd11 mat[2] (terrain) & mat[3] (skirt)
    s2_raw = src_subs[0x10002][1]
    # S11 had 5 mats, each 28B (16B hdr + 1x12B texref): mat[2] uses tex 3, mat[3] uses tex 2
    m_terr = bytearray(s2_raw[2 * 28 : 3 * 28])
    struct.pack_into("<H", m_terr, 16, 1)  # tex_idx = 1 (1024x1024 map)
    m_skirt = bytearray(s2_raw[3 * 28 : 4 * 28])
    struct.pack_into("<H", m_skirt, 16, 0)  # tex_idx = 0 (256x128 skirt)
    sub2_b = bytes(m_terr) + bytes(m_skirt)  # cnt=2

    # 0x10003: verbatim from S11 (cnt=1, 0 params)
    sub3_cnt, sub3_b = src_subs[0x10003]

    # 0x10004: 1 VB (stride=36, n_verts_total)
    sub4_b = struct.pack("<III", 0, 36, n_verts_total) + bytes(vb)

    # 0x10005: 1 VDecl (first VDecl from S11: pos/norm/color/uv, 44B)
    sub5_b = struct.pack("<II", 1, 0) + struct.pack("<I", 4) + (
        struct.pack("<HHBBBB", 0, 0, 2, 0, 0, 0)
        + struct.pack("<HHBBBB", 0, 12, 2, 0, 3, 0)
        + struct.pack("<HHBBBB", 0, 24, 13, 0, 10, 0)
        + struct.pack("<HHBBBB", 0, 28, 1, 0, 5, 0)
    )

    # 0x10006: 1 JointPalette (first entry from S11)
    s6_raw = src_subs[0x10006][1]
    n_j0 = struct.unpack_from("<I", s6_raw, 0)[0]
    sub6_b = s6_raw[: 4 + n_j0 * 12] if len(s6_raw) >= 4 + n_j0 * 12 else s6_raw[:16]
    # Verify exact S11 0x10006 layout: sz=44 -> body=32B for cnt=2 => 16B per entry!
    assert len(s6_raw) == 32, f"Unexpected S11 0x10006 body len {len(s6_raw)}"
    sub6_b = s6_raw[:16]  # cnt=1

    # 0x10007: 1 IB (16-bit indices, 4B aligned)
    ib_bytes = struct.pack(f"<{len(ib_all)}H", *ib_all)
    ib_pad = (-len(ib_bytes)) & 3
    sub7_b = struct.pack("<II", len(ib_all), 16) + ib_bytes + b"\x00" * ib_pad

    # 0x10008: 2 submeshes (both mat_light=0, vd=0, jp=0, ib=0; mat_tex=0 & mat_tex=1)
    # Matches S11 submesh[2] hdr = (55, 0, 0, mat_light, 0, 0, mat_tex, ib_idx, 1)
    sm0 = struct.pack("<9I", 55, 0, 0, 0, 0, 0, 0, 0, 1) + struct.pack("<5I", 4, 0, 81 * 81, i_start_terr, i_cnt_terr)
    sm1 = struct.pack("<9I", 55, 0, 0, 0, 0, 0, 1, 0, 1) + struct.pack("<5I", 4, skirt_base, n_verts_total - skirt_base, i_start_skirt, i_cnt_skirt)
    sub8_b = sm0 + sm1  # cnt=2

    # 0x10009: 1 MeshGroup with 1 STD entry referencing submeshes (0, 1)
    sub9_b = (
        struct.pack("<5I", 0, 0, 0, 1, 0)
        + b"STD".ljust(16, b"\x00")
        + struct.pack("<III", 0, 0xFFFFFFFF, 2)
        + struct.pack("<2I", 0, 1)
    )

    def pack_sub(st: int, scnt: int, body: bytes) -> bytes:
        return struct.pack("<III", st, 12 + len(body), scnt) + body

    gm1g_body = (
        pack_sub(0x10001, 1, sub1_b)
        + pack_sub(0x10002, 2, sub2_b)
        + pack_sub(0x10003, sub3_cnt, sub3_b)
        + pack_sub(0x10004, 1, sub4_b)
        + pack_sub(0x10005, 1, sub5_b)
        + pack_sub(0x10006, 1, sub6_b)
        + pack_sub(0x10007, 1, sub7_b)
        + pack_sub(0x10008, 2, sub8_b)
        + pack_sub(0x10009, 1, sub9_b)
    )
    unk16 = struct.unpack_from("<I", src_gm1g, 16)[0]
    gm1g_hdr = struct.pack(
        "<4s4sI4sI6fI",
        b"GM1G", b"0400", 48 + len(gm1g_body), b"DX9\x00", unk16,
        0.0, 0.0, 0.0, 800.0, float(h81.max()), 800.0,
        9,
    )
    gm1g = gm1g_hdr + gm1g_body

    # Re-pack _M1G 2300 container
    m1g_payload = bytes(prefix_chunks) + gm1g
    m1g_hdr = bytearray(src[:24])
    struct.pack_into("<I", m1g_hdr, 8, 24 + len(m1g_payload))
    return bytes(m1g_hdr) + m1g_payload


def build_briefing_5_families(
    terr: Dict[str, np.ndarray],
    low_rgb_u8: np.ndarray,
    ref975_rgb: np.ndarray,
    bases: List[dict],
    pc: LinkDataReader,
    texconv: Path,
) -> Tuple[Dict[int, bytes], np.ndarray]:
    """Build all 5 3D briefing diorama families for S27 (80k x 80k, 13 bases, zero water planes)."""
    # 1. BriefHeight27.bin (VID 3347): 81x81 HIMP (scale=10.0)
    y_81 = terr["y_321"][::4, ::4]  # exact 81x81 at 0, 1000, ..., 80000
    bh_u8 = np.clip(np.rint(y_81 / 120.0), 0, 255).astype(np.uint8)
    brief_height = b"HIMP" + struct.pack("<HHfI", 81, 81, 10.0, 0) + bh_u8.tobytes()

    # 2. BriefGnd27.g1t (VID 3307): [0]=256x128 warm loess-rock skirt from PC S05 (BriefGnd05[8], RGB ~97,91,68,
    #    matching Jieting's golden highlands with valid vSAMap alpha), [1]=1024x1024 crisp Jieting briefing map
    _, s05_bgt = _split_g1t_pc(pc.load(841 + 5))
    _, s11_bgt = _split_g1t_pc(pc.load(841 + 11))
    skirt_blob = s05_bgt[8]  # 256x128 DXT5 mips=1 warm golden-earth rock (verbatim PC official!)
    map_hdr8 = s11_bgt[3][:8]  # 1024x1024 DXT5 mips=1

    # Blend high-detail low27 (1024x1024) with official PS2 #975 (vivid blue west river + emerald west / golden east)
    low_1024 = cv2.resize(low_rgb_u8, (1024, 1024), interpolation=cv2.INTER_AREA).astype(np.float32)
    ref_1024 = cv2.resize(ref975_rgb, (1024, 1024), interpolation=cv2.INTER_LANCZOS4).astype(np.float32)
    # On blue river pixels (B > R + 8 in ref975), pull strongly toward official blue river hue
    blue_w = np.clip((ref_1024[:, :, 2] - ref_1024[:, :, 0] - 8.0) / 28.0, 0.0, 0.90)[:, :, None]
    brief_f = (1.0 - blue_w) * (0.50 * low_1024 + 0.50 * ref_1024) + blue_w * ref_1024
    # Gentle chroma saturation lift (1.15x around luma) so lush west forests & golden highlands pop richly
    luma_b = (0.299 * brief_f[:, :, 0] + 0.587 * brief_f[:, :, 1] + 0.114 * brief_f[:, :, 2])[:, :, None]
    brief_sat = luma_b + (brief_f - luma_b) * 1.15
    # Calibrate mean luminance to PC BriefGnd sweet spot (~88, between S11=81.4 & S00/S17=96..106) with NO +18 washout!
    # Under #317 STD lighting (diffuse ~0.95 + ambient ~0.53 = 1.48x) and AO vcol (~0.84x), mean ~88 renders cleanly
    # around ~115..125 with 0% clipped white peaks.
    scale_luma = 88.0 / max(float(luma_b.mean()), 1.0)
    brief_rgb = np.clip(np.rint(brief_sat * scale_luma), 0, 255).astype(np.uint8)
    # CRITICAL (#317 STD ps_2_0 + CE 0x03427C88 verified): vSAMap = (-128/127, 255/128, 0, 255/127)!
    #   out_alpha = saturate(A * 255/128) -> A >= 128 is 100% opaque
    #   spec_mask = saturate((A - 128) / 127) -> ALL 22 official PC/PS3 maps use A ~ 132 + 0.20*luma (mean ~150)!
    #   Hardcoding A=255 caused spec_mask=1.0 (5.77x excess specular -> snow-white glare across the entire diorama!).
    luma_out = 0.299 * brief_rgb[:, :, 0] + 0.587 * brief_rgb[:, :, 1] + 0.114 * brief_rgb[:, :, 2]
    brief_alpha = np.clip(np.rint(132.0 + 0.20 * luma_out + 22.0 * blue_w[:, :, 0]), 132, 188).astype(np.uint8)
    brief_rgba = np.concatenate([brief_rgb, brief_alpha[:, :, None]], axis=-1)
    brief_dxt5 = encode_dxt_payload(brief_rgba, "DXT5", 1, texconv)
    brief_gnd_g1t = _pack_g1t_pc([1, 1], [skirt_blob, map_hdr8 + brief_dxt5])

    # 3. BriefGnd27.bin (VID 3227): clean 2-submesh KLDM0060 with baked Horizon-AO vertex colors
    bg_hdr, _ = _split_kldm(pc.load(805 + 11))
    ao_81 = terr["ao_321"][::4, ::4]
    brief_gnd_m1g = _build_brief_gnd_m1g(y_81, ao_81, pc)
    brief_gnd_bin = _pack_kldm(bg_hdr, [brief_gnd_m1g])

    # 4. BriefBase27.g1t (VID 3267): verbatim from S11 (3x 8x8 owner colors)
    brief_base_g1t = pc.load(823 + 11)

    # 5. BriefBase27.bin (VID 3187): 13 bases x 3 owners = 39 _M1G models, 1:1 indexed to area27 base[0..12]
    bb_hdr, bb11 = _split_kldm(pc.load(787 + 11))
    tmpl_80 = bb11[0:3]  # 80x80 main camp (bt=3)
    tmpl_50 = bb11[3:6]  # 50x50 regular / supply base (bt=1,2)
    out_bb_models: List[bytes] = []
    for b in bases:
        tmpl = tmpl_80 if b["bt"] == 3 else tmpl_50
        gx = min(max(b["cx"] / 250.0, 0.0), 320.0)
        gz = min(max(b["cz"] / 250.0, 0.0), 320.0)
        # Bilinear terrain height at base center
        ix0, iz0 = int(gx), int(gz)
        fx, fz = gx - ix0, gz - iz0
        ix1, iz1 = min(ix0 + 1, 320), min(iz0 + 1, 320)
        y_c = (
            (1 - fx) * (1 - fz) * float(terr["y_321"][iz0, ix0])
            + fx * (1 - fz) * float(terr["y_321"][iz0, ix1])
            + (1 - fx) * fz * float(terr["y_321"][iz1, ix0])
            + fx * fz * float(terr["y_321"][iz1, ix1])
        )
        dst_y = y_c / 120.0 + 0.5
        for owner in range(3):
            out_bb_models.append(_translate_brief_base_m1g(tmpl[owner], b["cx"] / 100.0, dst_y, b["cz"] / 100.0))
    brief_base_bin = _pack_kldm(bb_hdr, out_bb_models)

    print(
        f"  [Brief] Gnd={len(brief_gnd_bin):,} B, GndT={len(brief_gnd_g1t):,} B, "
        f"Base={len(brief_base_bin):,} B ({len(out_bb_models)} models = 13x3), "
        f"Height={len(brief_height):,} B (81x81, max={int(bh_u8.max())})"
    )
    return {
        VID_BRIEF_BASE_BIN + MAP_ID: brief_base_bin,
        VID_BRIEF_GND_BIN + MAP_ID: brief_gnd_bin,
        VID_BRIEF_BASE_G1T + MAP_ID: brief_base_g1t,
        VID_BRIEF_GND_G1T + MAP_ID: brief_gnd_g1t,
        VID_BRIEF_HEIGHT + MAP_ID: brief_height,
    }, brief_rgb


# ============================================================================
# Step 7: sndstg27.bin (VID 3427) & WinCamera27.bin (VID 3467)
# ============================================================================

def build_sndstg27(terr: Dict[str, np.ndarray]) -> bytes:
    """Build native PC sndstg27.bin (matches PC S11/S08 container format):
      - type 28 (SE 288: mountain stream / river water) along west valley riverbed (u4==18, X<21000)
      - type 36 (SE 296: highland wind / mountain birds) on high ridges, hilltop camp & west forests."""
    u4 = terr["u4_161"]
    y161 = terr["y_161"]
    recs: List[Tuple[int, int, int, int]] = []

    # 1. West valley river stream emitters (type=28, sampled every 3 cells = 1500u)
    for iz in range(0, 161, 3):
        for ix in range(0, 44, 3):
            if u4[iz, ix] == 18:
                recs.append((ix * 500, int(round(y161[iz, ix])), iz * 500, 28))

    # 2. Highland wind & wooded slope bird cues (type=36, sampled every 14 cells = 7000u on ridges/groves)
    for iz in range(8, 156, 14):
        for ix in range(8, 156, 14):
            if y161[iz, ix] >= 5000.0 or u4[iz, ix] in (1, 3):
                recs.append((ix * 500, int(round(y161[iz, ix])), iz * 500, 36))

    # Ensure Ma Su's SW hilltop camp (11877, 68172) has crisp highland wind coverage
    recs.append((11877, int(round(y161[136, 24])), 68172, 36))

    n_water = sum(1 for r in recs if r[3] == 28)
    n_wind = sum(1 for r in recs if r[3] == 36)
    payload = b"".join(struct.pack("<iiii", x, y, z, t) for x, y, z, t in recs)
    sub_hdr = struct.pack("<III", 1, 12, len(payload))
    sub_blk = sub_hdr + payload
    root_hdr = struct.pack("<III", 1, 12, len(sub_blk))
    out = root_hdr + sub_blk
    print(f"  [Audio] sndstg27.bin={len(out):,} B ({len(recs)} emitters: {n_water} river[28] + {n_wind} highland[36])")
    return out


# ============================================================================
# Visual Verification Preview Renderer
# ============================================================================

def write_preview_images(
    out_dir: Path,
    terr: Dict[str, np.ndarray],
    W_play: np.ndarray,
    low_rgb_u8: np.ndarray,
    mm_canvas: np.ndarray,
    brief_rgb: np.ndarray,
    cells: Dict[int, bytes],
    bases: List[dict],
) -> None:
    out_dir.mkdir(parents=True, exist_ok=True)

    # 1. Heightmap + Shaded Relief (Hillshade + AO)
    y = terr["y_321"]
    h_norm = np.clip((y - y.min()) / max(1.0, y.max() - y.min()) * 255.0, 0, 255).astype(np.uint8)
    # Sun from NW-up (-0.3, 0.85, -0.43)
    shade = np.clip((-0.3 * terr["nx"] + 0.85 * terr["ny"] - 0.43 * terr["nz"]) * terr["ao_321"], 0.15, 1.0)
    relief = np.clip(shade * 255.0, 0, 255).astype(np.uint8)
    Image.fromarray(np.hstack([h_norm, relief])).save(out_dir / "s27_height_and_relief.png")

    # 2. low27.g1t (512x512 preview) + BriefGnd27 (512x512 preview with 13 base boxes overlaid!)
    low_512 = cv2.resize(low_rgb_u8, (512, 512), interpolation=cv2.INTER_AREA)
    brief_512 = cv2.resize(brief_rgb, (512, 512), interpolation=cv2.INTER_AREA).copy()
    for b in bases:
        x0 = int((b["cx"] - (4000 if b["bt"] == 3 else 2500)) * 512 / 80000)
        x1 = int((b["cx"] + (4000 if b["bt"] == 3 else 2500)) * 512 / 80000)
        z0 = int((b["cz"] - (4000 if b["bt"] == 3 else 2500)) * 512 / 80000)
        z1 = int((b["cz"] + (4000 if b["bt"] == 3 else 2500)) * 512 / 80000)
        col = (255, 60, 60) if b["idx"] == 11 else ((60, 140, 255) if b["idx"] in (0, 3) else (255, 230, 80))
        cv2.rectangle(brief_512, (x0, z0), (x1, z1), col, 2)
    Image.fromarray(np.hstack([low_512, brief_512])).save(out_dir / "s27_low27_and_brief.png")

    # 3. Minimap composite (showing 320x320 base map with 13 tinted base masks overlaid + full 512x512 atlas)
    mm_comp = mm_canvas[:320, :320, :3].copy()
    for i, (ux, uy, uw, uh, ox, oy, _) in enumerate(S27_MINIMAP_BASE_MASKS):
        # Tint Wei bases blue, Shu hilltop red, neutral yellow
        tint = np.array([60, 130, 255] if i in (0, 1, 3, 4, 6) else ([255, 65, 65] if i in (5, 7, 8, 9, 11, 12) else [240, 220, 70]), dtype=np.float32)
        roi = mm_comp[oy : oy + uh, ox : ox + uw].astype(np.float32)
        mm_comp[oy : oy + uh, ox : ox + uw] = np.clip(roi * 0.55 + tint * 0.45, 0, 255).astype(np.uint8)
    mm_vis = np.zeros((512, 840, 3), dtype=np.uint8)
    mm_vis[:512, :512] = mm_canvas[:, :, :3]
    mm_vis[:320, 520:840] = mm_comp
    Image.fromarray(mm_vis).save(out_dir / "s27_minimap_check.png")

    # 4. Cell grids visualization (NoEnter, SlopeCell, BurnedCell water, step)
    ne = np.frombuffer(cells[VID_CELL_NOENTER_BASE + MAP_ID][4:], dtype=np.uint8).reshape(320, 320)
    sl = np.frombuffer(cells[VID_CELL_SLOPE_BASE + MAP_ID][4:], dtype=np.uint8).reshape(320, 320)
    bu = np.frombuffer(cells[VID_CELL_BURNED_BASE + MAP_ID], dtype=np.uint8).reshape(320, 320)
    cell_vis = np.zeros((320, 640, 3), dtype=np.uint8)
    # Left: NoEnter (white=walkable, green=diag 2..5, dark=blocked, blue=water)
    cell_vis[:, :320][ne == 0] = [220, 220, 220]
    cell_vis[:, :320][(ne >= 2) & (ne <= 5)] = [80, 230, 80]
    cell_vis[:, :320][(bu & 0x08) != 0] = [60, 140, 255]
    # Right: SlopeCell
    cell_vis[:, 320:][sl == 0] = [220, 220, 220]
    cell_vis[:, 320:][(sl >= 2) & (sl <= 5)] = [80, 230, 80]
    Image.fromarray(cell_vis).save(out_dir / "s27_cells_check.png")
    print(f"  [Preview] Wrote 4 visual verification PNGs to {out_dir}")


# ============================================================================
# Entry Point
# ============================================================================


def build_s27_p51_entries(
    pc: LinkDataReader,
    ps3: LinkDataReader,
    ps2: Ps2LinkDataReader,
    texconv: Path,
    preview_dir: Optional[Path] = None,
    include_p52: bool = True,
    enable_water: bool = True,
) -> Dict[int, bytes]:
    entries: Dict[int, bytes] = {}
    terr = load_ps2_s27_terrain_grid(ps2)
    W_play, stage_g1t, low_g1t, ref975_rgb, low_rgb_u8 = build_swmap_and_terrain_textures(terr, pc, ps2, texconv)
    stage_sdf, _hscale = build_stage27_sdf(terr, W_play, pc)
    far_sdf, far_g1t = build_stage27_far_sdf(terr, pc)
    area_b, alg_b, bases, alg_seg0, alg_seg1 = build_area27_and_alg27(ps2)
    mm_lzp, mm_canvas = build_mm27_lzp(ps2)
    cells = build_cell_grids(terr, alg_seg0, alg_seg1, bases, mm_canvas[:320, :320, 3])
    brief_map, brief_rgb = build_briefing_5_families(terr, low_rgb_u8, ref975_rgb, bases, pc, texconv)
    sndstg_b = build_sndstg27(terr)
    wincam_b = bswap32_bytes(ps3.load(5031 + MAP_ID))
    assert len(wincam_b) == 96

    entries[VID_AREA_BASE + MAP_ID] = area_b
    entries[VID_ALG_BASE + MAP_ID] = alg_b
    entries[VID_MINIMAP_BASE + MAP_ID] = mm_lzp
    entries[VID_GND_SDF_BASE + MAP_ID] = stage_sdf
    entries[VID_FAR_SDF_BASE + MAP_ID] = far_sdf
    entries[VID_GND_G1T_BASE + MAP_ID] = stage_g1t
    entries[VID_LOW_G1T_BASE + MAP_ID] = low_g1t
    entries[VID_FAR_G1T_BASE + MAP_ID] = far_g1t
    entries.update(cells)
    entries.update(brief_map)
    entries[VID_SNDSTG_BASE + MAP_ID] = sndstg_b
    entries[VID_WINCAM_BASE + MAP_ID] = wincam_b

    if preview_dir is not None:
        write_preview_images(preview_dir, terr, W_play, low_rgb_u8, mm_canvas, brief_rgb, cells, bases)

    if include_p52:
        p52_fams, p52_stats = build_s27_objects_and_water(
            pc=pc,
            ps3=ps3,
            ps2=ps2,
            terrain=terr,
            bases=bases,
            texconv=texconv,
            encode_dxt_fn=encode_dxt_payload,
            enable_water=enable_water,
            preview_dir=preview_dir,
        )
        entries[VID_MODEL_H_BASE + MAP_ID] = p52_fams["model_h"]
        entries[VID_MODEL_M_BASE + MAP_ID] = p52_fams["model_m"]
        entries[VID_MODEL_L_BASE + MAP_ID] = p52_fams["model_l"]
        entries[VID_MODEL_C_BASE + MAP_ID] = p52_fams["model_c"]
        entries[VID_MODEL_R_BASE + MAP_ID] = p52_fams["model_r"]
        entries[VID_MODEL_G1T_BASE + MAP_ID] = p52_fams["model_g1t"]
        entries[VID_OPL2_BASE + MAP_ID] = p52_fams["opl2"]
        entries[VID_OPL2W_BASE + MAP_ID] = p52_fams["opl2w"]
        entries[VID_COLL_BASE + MAP_ID] = p52_fams["coll"]
        entries[VID_ACT_BASE + MAP_ID] = p52_fams["act"]
        # OR solid/destructible-object collision flags (bit 1/2/4/6 = 0x02/0x04/0x10/0x40) into BurnedCell so PC
        # RG_Collision_TracePropRay_S225 (0x4861C0) & RG_Grid_TraceAttackSegment_R264 (0x4852C0) raycast every placed prop!
        burned_arr = np.frombuffer(entries[VID_CELL_BURNED_BASE + MAP_ID], dtype=np.uint8).reshape(320, 320).copy()
        burned_arr |= p52_fams["prop_coll_mask"]
        entries[VID_CELL_BURNED_BASE + MAP_ID] = burned_arr.tobytes()
        print(
            f"  [Objects] Placed={p52_stats['n_blocks_placed']} blocks ({p52_stats['n_templates']} templates: "
            f"{p52_stats['n_hd_sigs']} HD + {p52_stats['n_rail_tiled_sigs']} tiled-HD rails + "
            f"{p52_stats['n_ps2_unique_models']} PS2-unique models, {p52_stats['n_ps2_unique_lods']} LODs, "
            f"{p52_stats['n_ps2_unique_colls']} PS2-hulls)"
        )
        print(
            f"  [Pools]   ModelH={p52_stats['model_h_cnt']} ModelM={p52_stats['model_m_cnt']} "
            f"ModelL={p52_stats['model_l_cnt']} ModelC={p52_stats['model_c_cnt']} Coll={p52_stats['coll_cnt']} "
            f"Model.g1t={p52_stats['g1t_cnt']} ({p52_stats['g1t_pc_verbatim']} PC-verbatim + "
            f"{p52_stats['g1t_ps2_dxt1']} PS2-DXT1 + {p52_stats['g1t_ps2_dxt5']} PS2-DXT5, "
            f"{len(p52_fams['model_g1t'])/(1024*1024):.2f} MiB)"
        )
        print(
            f"  [Gimmick] base[11] props={p52_stats['base11_props']} (fire_anchor_objs={p52_stats['base11_fire_anchor_objs']}); "
            f"gates_per_base={p52_stats['gates_per_base']}; "
            f"barricades 7700={p52_stats['barricade_7700']} / 7701={p52_stats['barricade_7701']}"
        )
        print(
            f"  [Snap]    median|y-h_sdf|={p52_stats['snap_median']:.1f}u, snapped={p52_stats['n_snapped']}, "
            f"outliers(>800u)={p52_stats['n_outliers_gt800']}"
        )
        w = p52_stats["water"]
        print(
            f"  [Water]   enabled={w['enabled']} tiles={w['n_tiles']} "
            f"y=[{w['y_min']}..{w['y_max']}] ModelR={len(p52_fams['model_r']):,} B Opl2w={len(p52_fams['opl2w']):,} B"
        )
    return entries


def main() -> int:
    ap = argparse.ArgumentParser(description="Build P5.1+P5.2 S27 Jieting full 30-family HD map assets")
    ap.add_argument("--pc-dir", type=Path, default=DEFAULT_PC_DIR)
    ap.add_argument("--ps3-dir", type=Path, default=DEFAULT_PS3_DIR)
    ap.add_argument("--ps2-dir", type=Path, default=DEFAULT_PS2_DIR)
    ap.add_argument("--texconv", type=Path, default=DEFAULT_TEXCONV)
    ap.add_argument("--out", type=Path, default=DEFAULT_WORK_DIR / "tmp" / "s27_full.portpak")
    ap.add_argument("--merge-maps-hd", action="store_true", help="Merge all 30 S27 entries into packs/maps_hd.portpak")
    ap.add_argument("--p51-only", action="store_true", help="Build only P5.1 20 terrain/nav/ui families")
    ap.add_argument("--no-water", action="store_true", help="Disable west-bank valley DX9 water (ModelR/Opl2w empty)")
    ap.add_argument("--preview-dir", type=Path, default=DEFAULT_PREVIEW_DIR)
    ap.add_argument("--no-preview", action="store_true")
    args = ap.parse_args()

    t0 = time.perf_counter()
    print("=== Building S27 (Jieting / 街亭之戰) Full HD Map Assets (P5.1 + P5.2) ===")
    with (
        LinkDataReader(args.pc_dir / "LINKDATA_T.IDX", args.pc_dir / "LINKDATA_T.BIN", PC_ENTRY_COUNT, False) as pc,
        LinkDataReader(args.ps3_dir / "LINKDATA.IDX", args.ps3_dir / "LINKDATA.BIN", PS3_ENTRY_COUNT, True) as ps3,
        Ps2LinkDataReader(args.ps2_dir) as ps2,
    ):
        entries = build_s27_p51_entries(
            pc, ps3, ps2, args.texconv,
            preview_dir=None if args.no_preview else args.preview_dir,
            include_p52=not args.p51_only,
            enable_water=not args.no_water,
        )
        args.out.parent.mkdir(parents=True, exist_ok=True)
        info = write_portpak(args.out, entries, use_lz4=False)
        cnt = verify_portpak(args.out)
        print(
            f"DONE in {time.perf_counter() - t0:.2f}s: {args.out} "
            f"({cnt} entries, {info['total_uncomp'] / (1024*1024):.2f} MiB, VERIFY OK)"
        )
        if args.merge_maps_hd:
            maps_hd_pak = DEFAULT_PACKS_DIR / "maps_hd.portpak"
            if not maps_hd_pak.exists():
                raise FileNotFoundError(f"Missing {maps_hd_pak}")
            existing = read_all_portpak_entries(maps_hd_pak)
            existing.update(entries)
            tmp_pak = maps_hd_pak.with_suffix(".portpak.tmp")
            m_info = write_portpak(tmp_pak, existing, use_lz4=False)
            m_cnt = verify_portpak(tmp_pak)
            tmp_pak.replace(maps_hd_pak)
            manifest_path = DEFAULT_PACKS_DIR / "maps_manifest.json"
            if manifest_path.exists():
                m_doc = json.loads(manifest_path.read_text(encoding="utf-8"))
                m_maps = sorted(set(m_doc.get("maps", [])) | {27})
                m_doc["maps"] = m_maps
                m_doc["entry_count"] = m_cnt
                m_doc["total_uncomp"] = m_info["total_uncomp"]
                m_doc["file_size"] = m_info["file_size"]
                m_doc["lz4"] = False
                m_doc["entries"] = {
                    str(vid): {
                        "size": len(existing[vid]),
                        "sha256": hashlib.sha256(existing[vid]).hexdigest(),
                    }
                    for vid in sorted(existing.keys())
                }
                manifest_path.write_text(json.dumps(m_doc, indent=2), encoding="utf-8")
            print(
                f"MERGED into {maps_hd_pak}: {m_cnt} entries "
                f"({m_info['total_uncomp'] / (1024*1024):.2f} MiB, VERIFY OK)"
            )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
