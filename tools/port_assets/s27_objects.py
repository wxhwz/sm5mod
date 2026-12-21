#!/usr/bin/env python3
"""
s27_objects.py - P5.2 Offline Builder for S27 (Jieting / 街亭之戰) Objects,
Collision, LODs, Textures, Opl2 Placement, West-Bank DX9 Water (ModelR/Opl2w), & Act.

Architecture (Hybrid Tier-1 HD Reuse + Tier-3 PS2 Unique Conversion):
  1. Tier-1 (PC S00..S22 & PS3 S23..S26 HD Library via 1-to-1 Rosetta Stone):
     - Matches ~85%+ of S27 blocks (including ALL 13 bases, 18 gates, 44 watchtowers,
       27 climbable ladder towers, 16 supply boxes, 6 base structures, 295 base walls/
       tents/banners/palisades, trees, rocks, and tiled cliff rails) 1-to-1 to exact
       PC/PS3 HD templates with full ModelH/M/L/C + Coll + stage_row + model_table.
     - Copies PC Model.g1t sub-textures byte-for-byte verbatim so _hdmod Plan S1 4K
       & BC5 normal caches match with zero inference in P5.4!
  2. Tier-3 (PS2 #1059 sec[3]/sec[5] + #1031 TIM2 Unique Models):
     - Decodes the remaining ~20 Jieting-unique models (5 earthen village huts,
       8 mountain cliffs/terraces, 2 shrubs/grass, 2x9 central cheval-de-frise
       馬防柵 states [125..127] & [138], plus slot 3 invisible cliff colliders).
     - Exact rigid PS2->PC transform: local (x, -y, -z), world (X, -Y, 80000 - Z),
       ry = -ang (det = +1, exact winding & UV verified against PC S11).
     - Generates ModelH (GM1G 0040, STD opaque / STD alpha-cutout + SHADOW), simplified
       ModelL LODs, exact COLK0000 Coll + ModelC, and optimal DXT1 (opaque) / DXT5
       (alpha with RGB bleed) textures (0 wasted opaque DXT5!).
  3. Gameplay Bindings & Calibration:
     - Assigns exact PC prop_type (base_id*100 + {0, 1..5, 6..8, 10}) across all 13
       area27 bases (including base[11] Shu hilltop camp with PC S11 fire anchors
       for P5.3 0x4C2830 burning VFX!), plus 7700 (hidden-on-spawn active 馬防柵)
       & 7701 (initial camouflaged straw mound).
     - Calibrates & verifies all object Y heights against P5.1 stage27.sdf.
  4. West-Bank Valley Water (ModelR + Opl2w, optional via enable_water=True):
     - Builds segmented 4000x4000 DX9 CStreamWaterShader river tiles along the
       west-bank valley (u4==18, X < 21000), cloning PC S11 ModelR[0] shader/material.
"""

from __future__ import annotations

import hashlib
import math
import struct
from collections import Counter, defaultdict
from pathlib import Path
from typing import Dict, List, Optional, Sequence, Tuple

import numpy as np
from PIL import Image, ImageDraw
from scipy.ndimage import (
    binary_dilation,
    gaussian_filter1d,
    label,
    median_filter,
)

try:
    from .common_readers import (
        LinkDataReader,
        convert_coll,
        convert_g1t_ps3_to_pc as convert_g1t,
        convert_mdlk,
        convert_opl2,
        pack_g1t_pc as _pack_g1t_pc,
        pack_kldm as _pack_kldm,
        split_g1t_pc as _split_g1t_pc,
        split_kldm as _split_kldm,
    )
except ImportError:
    from common_readers import (  # noqa: E402
        LinkDataReader,
        convert_coll,
        convert_g1t_ps3_to_pc as convert_g1t,
        convert_mdlk,
        convert_opl2,
        pack_g1t_pc as _pack_g1t_pc,
        pack_kldm as _pack_kldm,
        split_g1t_pc as _split_g1t_pc,
        split_kldm as _split_kldm,
    )


# ============================================================================
# Section A: PS2 #1031 TIM2 & #1059 sec[3]/sec[5]/sec[7] Exact Decoders
# ============================================================================

def decode_tim2_4bpp(raw: bytes) -> np.ndarray:
    """Decode a 4bpp indexed PS2 TIM2 (ityp=4, ctyp=3 RGBA32 CLUT) to (H, W, 4) RGBA u8."""
    assert raw[:4] == b"TIM2", f"Bad TIM2 magic {raw[:4]!r}"
    _tot, clut, img, hdr, _ccnt, _ifmt, _mip, ctyp, ityp, w, h = struct.unpack_from(
        "<IIIHHBBBBHH", raw, 16
    )
    assert ityp == 4 and ctyp == 3, f"Unexpected TIM2 ityp={ityp} ctyp={ctyp}"
    img_data = np.frombuffer(raw[16 + hdr : 16 + hdr + img], dtype=np.uint8)
    pix = np.empty(img_data.size * 2, dtype=np.uint8)
    pix[0::2] = img_data & 0x0F
    pix[1::2] = (img_data >> 4) & 0x0F
    pix = pix[: w * h].reshape(h, w)
    pal = np.frombuffer(
        raw[16 + hdr + img : 16 + hdr + img + clut], dtype=np.uint8
    ).reshape(-1, 4).copy()
    pal[:, 3] = np.clip(pal[:, 3].astype(np.int32) * 2, 0, 255).astype(np.uint8)
    return pal[pix]


def bleed_alpha_rgb(rgba: np.ndarray, iters: int = 8) -> np.ndarray:
    """Bleed RGB from opaque pixels into transparent pixels to prevent dark mip fringes."""
    out = rgba.copy()
    mask = out[:, :, 3] >= 16
    if mask.all() or not mask.any():
        return out
    rgb = out[:, :, :3].astype(np.float32)
    cur_mask = mask.copy()
    h, w = mask.shape
    for _ in range(iters):
        if cur_mask.all():
            break
        m_f = cur_mask.astype(np.float32)
        acc = np.zeros_like(rgb)
        wsum = np.zeros((h, w), dtype=np.float32)
        for dy, dx in ((-1, 0), (1, 0), (0, -1), (0, 1)):
            rp = np.pad(rgb * m_f[:, :, None], ((1, 1), (1, 1), (0, 0)), mode="edge")
            mp = np.pad(m_f, ((1, 1), (1, 1)), mode="edge")
            acc += rp[1 + dy : 1 + dy + h, 1 + dx : 1 + dx + w]
            wsum += mp[1 + dy : 1 + dy + h, 1 + dx : 1 + dx + w]
        upd = (~cur_mask) & (wsum > 0.5)
        if not upd.any():
            break
        rgb[upd] = acc[upd] / wsum[upd, None]
        cur_mask |= upd
    out[:, :, :3] = np.clip(np.round(rgb), 0, 255).astype(np.uint8)
    return out


def decode_ps2_1031_textures(d1031: bytes) -> List[np.ndarray]:
    """Decode all TIM2 textures packed inside PS2 LINKDATA #(1004 + map_id)."""
    cnt = struct.unpack_from("<I", d1031, 0)[0]
    texs: List[np.ndarray] = []
    for i in range(cnt):
        off = struct.unpack_from("<I", d1031, 4 + i * 20 + 4)[0]
        texs.append(decode_tim2_4bpp(d1031[off:]))
    return texs


def decode_ps2_slot_mesh(
    s3: bytes, slot_idx: int
) -> List[Tuple[int, int, bool, List[List[float]], List[Tuple[int, int, int]]]]:
    """Decode one PS2 sec[3] slot into submeshes:
    [(mat_id, blend_flag, has_ps2_normals, verts, tris), ...]
    where each vertex is [x, y, z, nx, ny, nz, r8, g8, b8, a8, u, v] in PC local space (x, -y, -z)
    and each triangle (i0, i1, i2) is oriented for PC GM1G (+normal winding)."""
    o0 = struct.unpack_from("<I", s3, slot_idx * 48)[0]
    if o0 == 0:
        return []
    submeshes = []
    cur = o0
    while True:
        nxt, mat_id, n_pkt, blend = struct.unpack_from("<iIII", s3, cur)
        verts: List[List[float]] = []
        raw_tris: List[Tuple[int, int, int, bool]] = []
        has_ps2_normals = False
        p = cur + 16
        for _ in range(n_pkt):
            pkt_qw = struct.unpack_from("<I", s3, p + 16)[0]
            pkt_end = p + pkt_qw * 16
            n_strips = struct.unpack_from("<I", s3, p + 4)[0]
            gt0 = struct.unpack_from("<4I", s3, p + 20)
            q = p + 36
            cur_cnt = gt0[0] & 0x7FFF
            cur_prim = (gt0[1] >> 15) & 0x7
            strip_idx = 0
            cur_v3 = cur_v4 = cur_v2 = None

            def flush_strip(cnt, prim, v3_rec, v4_rec, v2_rec):
                nonlocal has_ps2_normals
                assert v3_rec is not None and v4_rec is not None and v2_rec is not None
                n3, off3 = v3_rec
                n4, off4 = v4_rec
                n2, off2 = v2_rec
                assert n4 == cnt and n2 == cnt and n3 in (cnt, 2 * cnt)
                lit = n3 == 2 * cnt
                if lit:
                    has_ps2_normals = True
                base_v = len(verts)
                for k in range(cnt):
                    px, py, pz = struct.unpack_from("<3f", s3, off3 + k * 12)
                    if lit:
                        nx, ny, nz = struct.unpack_from("<3f", s3, off3 + (cnt + k) * 12)
                        nx, ny, nz = nx, -ny, -nz
                    else:
                        nx, ny, nz = 0.0, 0.0, 0.0
                    cr, cg, cb, ca = struct.unpack_from("<4f", s3, off4 + k * 16)
                    u, v = struct.unpack_from("<2f", s3, off2 + k * 8)
                    r8 = max(0, min(255, int(round(cr))))
                    g8 = max(0, min(255, int(round(cg))))
                    b8 = max(0, min(255, int(round(cb))))
                    a8 = max(0, min(255, int(round(ca * 2.0))))
                    verts.append([px, -py, -pz, nx, ny, nz, r8, g8, b8, a8, u, v])
                # PS2 GS triangle winding under PC rigid transform (x, -y, -z) (det=+1) is
                # strictly opposite to PC DX9 D3DCULL_CCW front-face convention (proven
                # 1,380/1,380 = 100.0% across all lit PS2 meshes & all unlit terrain/barricade
                # meshes): flip (i1, i2) on TRILIST and on EVEN k of TRISTRIP!
                if prim == 3:
                    for k in range(0, cnt - 2, 3):
                        raw_tris.append((base_v + k, base_v + k + 2, base_v + k + 1, lit))
                else:
                    for k in range(cnt - 2):
                        i0, i1, i2 = base_v + k, base_v + k + 1, base_v + k + 2
                        if not (k & 1):
                            i1, i2 = i2, i1
                        raw_tris.append((i0, i1, i2, lit))

            while q + 4 <= pkt_end:
                code = struct.unpack_from("<I", s3, q)[0]
                q += 4
                cmd = (code >> 24) & 0x7F
                num = (code >> 16) & 0xFF
                if 0x60 <= cmd <= 0x7F:
                    vn = ((cmd >> 2) & 3) + 1
                    bits = {0: 32, 1: 16, 2: 8, 3: 32}[cmd & 3]
                    nb = num * vn * (bits // 8)
                    if vn == 3 and bits == 32:
                        cur_v3 = (num, q)
                    elif vn == 4 and bits == 32:
                        if cur_v3 is not None and cur_v4 is None and num == cur_cnt:
                            cur_v4 = (num, q)
                        elif (
                            num == 1
                            and cur_v3 is not None
                            and cur_v4 is not None
                            and cur_v2 is not None
                        ):
                            flush_strip(cur_cnt, cur_prim, cur_v3, cur_v4, cur_v2)
                            cur_v3 = cur_v4 = cur_v2 = None
                            gt = struct.unpack_from("<4I", s3, q)
                            cur_cnt = gt[0] & 0x7FFF
                            cur_prim = (gt[1] >> 15) & 0x7
                            strip_idx += 1
                    elif vn == 2 and bits == 32:
                        cur_v2 = (num, q)
                    q += nb
                elif cmd == 0x14:
                    if cur_v3 is not None and cur_v4 is not None and cur_v2 is not None:
                        flush_strip(cur_cnt, cur_prim, cur_v3, cur_v4, cur_v2)
                        cur_v3 = cur_v4 = cur_v2 = None
                        strip_idx += 1
                elif cmd == 0x31:
                    q += num * 8
                elif cmd in (0x50, 0x51):
                    q += num * 16
            assert strip_idx == n_strips, f"slot {slot_idx}: strip count {strip_idx} != {n_strips}"
            p = pkt_end

        clean_tris: List[Tuple[int, int, int]] = []
        nrm_acc = [[0.0, 0.0, 0.0] for _ in range(len(verts))]
        for i0, i1, i2, lit in raw_tris:
            p0, p1, p2 = verts[i0], verts[i1], verts[i2]
            e1 = (p1[0] - p0[0], p1[1] - p0[1], p1[2] - p0[2])
            e2 = (p2[0] - p0[0], p2[1] - p0[1], p2[2] - p0[2])
            cx = e1[1] * e2[2] - e1[2] * e2[1]
            cy = e1[2] * e2[0] - e1[0] * e2[2]
            cz = e1[0] * e2[1] - e1[1] * e2[0]
            if cx * cx + cy * cy + cz * cz < 1e-6:
                continue
            if lit:
                anx = p0[3] + p1[3] + p2[3]
                any_ = p0[4] + p1[4] + p2[4]
                anz = p0[5] + p1[5] + p2[5]
                if cx * anx + cy * any_ + cz * anz < 0.0:
                    i1, i2 = i2, i1
            else:
                # PS2 prelit strips are already wound consistently; accumulate smooth normals
                for idx in (i0, i1, i2):
                    nrm_acc[idx][0] += cx
                    nrm_acc[idx][1] += cy
                    nrm_acc[idx][2] += cz
            clean_tris.append((i0, i1, i2))

        if not has_ps2_normals:
            for idx, v in enumerate(verts):
                nx, ny, nz = nrm_acc[idx]
                ln = math.sqrt(nx * nx + ny * ny + nz * nz)
                if ln > 1e-6:
                    v[3], v[4], v[5] = nx / ln, ny / ln, nz / ln
                else:
                    v[3], v[4], v[5] = 0.0, 1.0, 0.0

        submeshes.append((mat_id, blend, has_ps2_normals, verts, clean_tris))
        if nxt == -1:
            break
        cur += nxt
    return submeshes


def parse_ps2_sec5_hulls(s5: bytes) -> Dict[int, Tuple[List[Tuple[float, float, float]], List[Tuple[float, float, float]]]]:
    """Parse PS2 sec[5] collision hulls into offset -> (planes_n3_pc, pts_3_pc)."""
    hulls = {}
    p = 0
    while p + 48 <= len(s5):
        np_, npt = struct.unpack_from("<II", s5, p + 32)
        if np_ == 0:
            break
        planes = []
        for k in range(np_):
            nx, ny, nz, _ = struct.unpack_from("<4f", s5, p + 48 + k * 32)
            planes.append((nx, -ny, -nz))
        pts = []
        pt_base = p + 48 + np_ * 32
        for k in range(npt):
            x, y, z, _ = struct.unpack_from("<4f", s5, pt_base + k * 16)
            pts.append((x, -y, -z))
        hulls[p] = (planes, pts)
        p += 48 + np_ * 32 + npt * 16
    return hulls


def parse_ps2_stage_objects(d_stage: bytes):
    """Parse PS2 #(1032 + map_id) sec[0/2/3/5/7] into PC-oriented blocks & slot metadata."""
    offs = struct.unpack_from("<13I", d_stage, 0)
    s0 = d_stage[offs[0] : offs[1]]
    s2 = d_stage[offs[2] : offs[3]]
    s3 = d_stage[offs[3] : offs[4]]
    s5 = d_stage[offs[5] : offs[6]]
    s7 = d_stage[offs[7] : offs[8]]
    _gw, gh = struct.unpack_from("<II", s0, 0)
    map_z_size = gh * 500.0
    n_slots = struct.unpack_from("<I", s3, 0)[0] // 48

    mat_to_tex = {
        m: struct.unpack_from("<I", s2, m * 64 + 0x30)[0]
        for m in range(len(s2) // 64)
    }

    hull_bb: Dict[int, Tuple[Tuple[float, float, float], Tuple[float, float, float]]] = {}
    p = 0
    while p + 48 <= len(s5):
        np_, npt = struct.unpack_from("<II", s5, p + 32)
        if np_ == 0:
            break
        bmin = struct.unpack_from("<3f", s5, p)
        bmax = struct.unpack_from("<3f", s5, p + 16)
        hull_bb[p] = ((bmin[0], -bmax[1], -bmax[2]), (bmax[0], -bmin[1], -bmin[2]))
        p += 48 + np_ * 32 + npt * 16

    slot_hash: Dict[int, str] = {}
    slot_bbox_pc: Dict[int, Tuple[Tuple[float, float, float], Tuple[float, float, float]]] = {}
    for s in range(n_slots):
        o0 = struct.unpack_from("<I", s3, s * 48)[0]
        bmin = struct.unpack_from("<3f", s3, s * 48 + 16)
        bmax = struct.unpack_from("<3f", s3, s * 48 + 32)
        slot_bbox_pc[s] = (
            (bmin[0], -bmax[1], -bmax[2]),
            (bmax[0], -bmin[1], -bmin[2]),
        )
        if o0 == 0:
            slot_hash[s] = "EMPTY"
            continue
        h = hashlib.md5()
        cur = o0
        while True:
            nxt, _mat_id, n_pkt, _blend = struct.unpack_from("<iIII", s3, cur)
            q = cur + 16
            for _ in range(n_pkt):
                qw = struct.unpack_from("<I", s3, q + 16)[0]
                h.update(s3[q : q + qw * 16])
                q += qw * 16
            if nxt == -1:
                break
            cur += nxt
        slot_hash[s] = h.hexdigest()[:12]

    blocks = []
    pos = 0
    while pos + 48 <= len(s7):
        n = struct.unpack_from("<I", s7, pos + 32)[0]
        if n == 0:
            break
        b36, b40, b44 = struct.unpack_from("<III", s7, pos + 36)
        ip0 = pos + 48
        x0, y0, z0, _ = struct.unpack_from("<4f", s7, ip0 + 0x50)
        ang0 = struct.unpack_from("<f", s7, ip0 + 0x74)[0]
        x0_pc, y0_pc, z0_pc, ry0 = x0, -y0, map_z_size - z0, -ang0
        lmin = [1e9, 1e9, 1e9]
        lmax = [-1e9, -1e9, -1e9]
        insts = []
        for i in range(n):
            ip = pos + 48 + i * 144
            x, y, z, _ = struct.unpack_from("<4f", s7, ip + 0x50)
            ang = struct.unpack_from("<f", s7, ip + 0x74)[0]
            h_off, m_idx = struct.unpack_from("<II", s7, ip + 0x80)
            u88, u8a, u8c, u8e = struct.unpack_from("<HHHH", s7, ip + 0x88)
            x_pc, y_pc, z_pc, ry_pc = x, -y, map_z_size - z, -ang
            insts.append((x_pc, y_pc, z_pc, ry_pc, h_off, m_idx, u8e, slot_hash[m_idx]))
            bb = slot_bbox_pc[m_idx]
            if slot_hash[m_idx] == "EMPTY" and h_off in hull_bb:
                bb = hull_bb[h_off]
            dx, dy, dz = x_pc - x0_pc, y_pc - y0_pc, z_pc - z0_pc
            c, sn = math.cos(-ry0), math.sin(-ry0)
            lx = dx * c - dz * sn
            lz = dx * sn + dz * c
            for k in range(3):
                off_k = (lx, dy, lz)[k]
                lmin[k] = min(lmin[k], bb[0][k] + off_k)
                lmax[k] = max(lmax[k], bb[1][k] + off_k)
        sig = (b36 & 0x7FFFFFFF, tuple((ins[7], ins[6]) for ins in insts))
        blocks.append((b36, b40, sig, insts, (tuple(lmin), tuple(lmax))))
        pos += 48 + n * 144

    # Parse PS2 sec[9] authoritative player-only keepout barrier segments
    # (verified in SLAJ_350.07 sub_1747B0 / sub_177370 / sub_179290:
    #  9999.0-terminated lists of 32B line segments (p0, p1) with p0.w==p1.w==1.0
    #  and p0.y < 0.0; Z_pc = map_z_size - Z_ps2; exact 1:1 match to PC S00/S11 mt[240]!).
    s9 = d_stage[offs[9] : offs[10]]
    sec9_uniq: Dict[Tuple[float, float, float, float], Tuple[Tuple[float, float], Tuple[float, float]]] = {}
    off9 = 0
    while off9 + 32 <= len(s9):
        x0, y0, z0, w0 = struct.unpack_from("<4f", s9, off9)
        if w0 == 9999.0:
            off9 += 16
            continue
        x1, y1, z1, w1 = struct.unpack_from("<4f", s9, off9 + 16)
        if abs(w0 - 1.0) < 1e-3 and abs(w1 - 1.0) < 1e-3 and y0 < 0.0:
            p0 = (x0, map_z_size - z0)
            p1 = (x1, map_z_size - z1)
            key = (round(p0[0], 1), round(p0[1], 1), round(p1[0], 1), round(p1[1], 1))
            if key not in sec9_uniq:
                sec9_uniq[key] = (p0, p1)
            off9 += 32
        else:
            off9 += 16

    return {
        "map_z_size": map_z_size,
        "s2": s2,
        "s3": s3,
        "s5": s5,
        "mat_to_tex": mat_to_tex,
        "slot_hash": slot_hash,
        "slot_bbox_pc": slot_bbox_pc,
        "hull_bb": hull_bb,
        "blocks": blocks,
        "sec9_segments": list(sec9_uniq.values()),
    }


# ============================================================================
# Section B: PC GM1G 0040, ModelL LOD, COLK0000 & ModelC Builders
# ============================================================================

def _tris_to_degenerate_strip(tris: Sequence[Tuple[int, int, int]]) -> List[int]:
    """Convert oriented triangle list [(i0,i1,i2), ...] into a parity-preserving
    D3DPT_TRIANGLESTRIP index buffer (every non-degenerate triangle sits at even parity!)."""
    if not tris:
        return []
    out: List[int] = [tris[0][0], tris[0][1], tris[0][2]]
    for a, b, c in tris[1:]:
        # Ensure we start (a, b, c) at an EVEN index k!
        # Current len(out) = L:
        #   if L is odd (e.g. 3): append [prev, a, a] -> len becomes L+3 (even!), next 3 are [a, b, c]?
        #   Wait: let's trace carefully!
        #   Suppose out = [i0, i1, i2] (len=3, last=i2).
        #   Append [i2, a, a, b, c]:
        #     k=0: (i0,i1,i2) even -> tri 0
        #     k=1: (i1,i2,i2) degen
        #     k=2: (i2,i2,a)  degen
        #     k=3: (i2,a,a)   degen
        #     k=4: (a,a,b)    degen
        #     k=5: (a,b,c)    ODD!! (wrong parity!)
        #   Instead append [i2, i2, a, a, b, c] (when len is odd):
        #     k=3: (i2,i2,i2) degen
        #     k=4: (i2,i2,a)  degen
        #     k=5: (i2,a,a)   degen
        #     k=6: (a,a,b)    degen... wait:
        #     index 0:i0, 1:i1, 2:i2, 3:i2, 4:a, 5:a, 6:b, 7:c -> tri (a,b,c) starts at index 5 (ODD)!
        #     index 0:i0, 1:i1, 2:i2, 3:i2, 4:i2, 5:a, 6:a, 7:b, 8:c -> tri (a,b,c) starts at index 6 (EVEN)!!
        #   CHECK index 6: out[6]=a, out[7]=b, out[8]=c!
        #     k=0: (i0,i1,i2) EVEN
        #     k=1: (i1,i2,i2) degen
        #     k=2: (i2,i2,i2) degen
        #     k=3: (i2,i2,a)  degen
        #     k=4: (i2,a,a)   degen
        #     k=5: (a,a,b)    degen
        #     k=6: (a,b,c)    EVEN!!
        #   And new len = 9 (ODD again!). So EVERY triangle starts at EVEN index and ALL bridge tris are degenerate!
        prev = out[-1]
        if len(out) & 1:
            out.extend((prev, prev, a, a, b, c))
        else:
            out.extend((prev, a, a, b, c))
    return out


def _extract_gm1g_tex_ids(m_blob: bytes) -> List[int]:
    """Return all unique 0x10002 tex_ids referenced by a PC _M1G/GM1G model."""
    p = m_blob.find(b"GM1G")
    if p < 0:
        return []
    nsub = struct.unpack_from("<I", m_blob, p + 44)[0]
    spos = p + 48
    tids = []
    for _ in range(nsub):
        st, ssz, scnt = struct.unpack_from("<III", m_blob, spos)
        if st == 0x10002:
            body = m_blob[spos + 12 : spos + ssz]
            q = 0
            for _ in range(scnt):
                _u0, n_tex, _f14, _f2 = struct.unpack_from("<IIII", body, q)
                q += 16
                for _ in range(n_tex):
                    tid = struct.unpack_from("<H", body, q)[0]
                    tids.append(tid)
                    q += 12
        spos += ssz
    return tids


def _remap_gm1g_tex_ids(m_blob: bytes, tid_map: Dict[int, int]) -> bytes:
    """Return a copy of PC _M1G/GM1G model with 0x10002 tex_ids remapped via tid_map."""
    p = m_blob.find(b"GM1G")
    if p < 0:
        return m_blob
    out = bytearray(m_blob)
    nsub = struct.unpack_from("<I", out, p + 44)[0]
    spos = p + 48
    for _ in range(nsub):
        st, ssz, scnt = struct.unpack_from("<III", out, spos)
        if st == 0x10002:
            q = spos + 12
            for _ in range(scnt):
                _u0, n_tex, _f14, _f2 = struct.unpack_from("<IIII", out, q)
                q += 16
                for _ in range(n_tex):
                    old_tid = struct.unpack_from("<H", out, q)[0]
                    if old_tid in tid_map:
                        struct.pack_into("<H", out, q, tid_map[old_tid])
                    q += 12
        spos += ssz
    return bytes(out)


def calc_m1g_alloc_size(p: Sequence[int]) -> int:
    """Exact replica of PC GG_KsgModelData_CalcAllocSize (0x0066B0E0).
    Takes 32 uint32 FM1G 0200 parameters and returns the 16-byte-aligned CModelData pool allocation size."""
    v1 = p[6]
    v2 = p[13]
    v3 = p[2]
    v4 = p[16]
    v5 = p[29] + v3 * p[1] + 2 * p[22]
    inner = (
        p[9]
        + ((31 * v3 + 2 * (p[0] + p[31] - v3)) & 0xFFFFFFF0)
        + 4 * (
            v1 + v2 + v4 + p[12] + p[15] + p[20] + p[24] + p[27] + p[30]
            + 7 * (v1 + 2 * v4)
            + 5 * (p[17] + 2 * p[18] - v4)
            + 3 * (
                p[11] + p[14] + p[21]
                + 2 * (p[28] + p[7] + p[19] + 3 * (p[23] - 1) - v1)
                - v2 - 1
            )
            + 2 * (p[10] + 13 * (p[26] + p[5] - 2) + 2 * v2)
            - 2
        )
        + p[8]
        + 495
    )
    return (16 * ((inner >> 4) + v5 + p[28] + 2 * v5 + 2 * (p[25] + 2 * (p[3] + p[4]) - 4) + 10)) & 0xFFFFFFFF


def recompute_m1g_fm1g(m1g_blob: bytes) -> bytes:
    """Recompute the 32-uint32 FM1G 0200 parameter block of a PC _M1G 2300 model from its actual
    SM1G / MM1G / GM1G 0040 chunks and verify that GG_KsgModelData_LoadFrom_M1G_S210 (0x00667640)
    bottom-up (lo) + top-down (hi) bump cursors strictly fit within GG_KsgModelData_CalcAllocSize."""
    out = bytearray(m1g_blob)
    m_magic, m_ver, m_size, m_hdrsz, _unk, m_nchunks = struct.unpack_from("<4s4sIIII", out, 0)
    assert m_magic == b"_M1G" and m_ver == b"2300", f"Bad _M1G header {m_magic!r}/{m_ver!r}"
    assert m_size == len(out), f"_M1G size mismatch: {m_size} != {len(out)}"

    fm1g_off = -1
    sm1g_cnt = sm1g_bones = sm1g_h1hi = sm1g_h2lo = 0
    mm1g_rec = 0
    t1 = t2 = t3 = t3p = t3_nbytes = t3_vbytes = 0
    t4 = t5 = t5s = t6 = t6j = t7 = t8 = t8d = t9 = t9s = t9r = 0
    lo = 0x78
    hi_used = 0

    cpos = m_hdrsz
    for _ in range(m_nchunks):
        cm, _cv, csz = struct.unpack_from("<4s4sI", out, cpos)
        if cm == b"FM1G":
            assert csz == 140, f"Unexpected FM1G size {csz}"
            fm1g_off = cpos + 12
        elif cm == b"SM1G":
            sm1g_cnt += 1
            _h0, h1, h2 = struct.unpack_from("<III", out, cpos + 16)
            bones = h1 & 0xFFFF
            h1hi = (h1 >> 16) & 0xFFFF
            h2lo = h2 & 0xFFFF
            sm1g_bones += bones
            sm1g_h1hi += h1hi
            sm1g_h2lo += h2lo
            payload = 2 * (h2lo + h1hi)
            hi_used += 16 * ((payload + 27) >> 4) + 48 * bones
        elif cm == b"MM1G":
            n_rec = struct.unpack_from("<I", out, cpos + 12)[0]
            mm1g_rec += n_rec
            hi_used += 16 + 64 * n_rec
        elif cm == b"GM1G":
            gm_ver = struct.unpack_from("<I", out, cpos + 4)[0]
            nsub = struct.unpack_from("<I", out, cpos + 44)[0]
            spos = cpos + 48
            for _ in range(nsub):
                st, ssz, scnt = struct.unpack_from("<III", out, spos)
                t = st & 0xFFFF
                p = spos + 12
                if t == 1:
                    t1 = scnt
                    hi_used += 16 + 64 * scnt
                elif t == 2:
                    t2 = scnt
                    lo += 4 + 104 * scnt
                elif t == 3:
                    t3 = scnt
                    lo += 4 + 4 * scnt
                    rp = p
                    for _ in range(scnt):
                        np_cnt = struct.unpack_from("<I", out, rp)[0]
                        rp += 4
                        t3p += np_cnt
                        lo += 4 + 24 * np_cnt
                        for _ in range(np_cnt):
                            rsz, nsz = struct.unpack_from("<II", out, rp)
                            t3_nbytes += nsz
                            t3_vbytes += rsz - 16 - nsz
                            lo += rsz - 16
                            rp += rsz
                elif t == 4:
                    t4 = scnt
                    lo += 4 + 8 * scnt
                elif t == 5:
                    t5 = scnt
                    lo += 4 + 4 * scnt
                    rp = p
                    for _ in range(scnt):
                        n_str = struct.unpack_from("<I", out, rp)[0]
                        rp += 4 + 4 * n_str
                        n_el = struct.unpack_from("<I", out, rp)[0]
                        rp += 4 + 8 * n_el
                        t5s += n_str
                        lo += 8 + 4 * n_str
                elif t == 6:
                    t6 = scnt
                    lo += 4 + 4 * scnt
                    rp = p
                    for _ in range(scnt):
                        nj = struct.unpack_from("<I", out, rp)[0]
                        rp += 4 + 12 * nj
                        t6j += nj
                        lo += 4 + 12 * nj
                elif t == 7:
                    t7 = scnt
                    lo += 4 + 4 * scnt
                elif t == 8:
                    t8 = scnt
                    lo += 4 + 4 * scnt
                    rp = p
                    for _ in range(scnt):
                        nd = struct.unpack_from("<I", out, rp + 32)[0]
                        t8d += nd
                        lo += 36 + 20 * nd
                        rp += 36 + 20 * nd
                elif t == 9:
                    t9 = scnt
                    lo += 20 + 4 * scnt
                    rp = p
                    hsz = 36 if gm_ver > 0x30303431 else 20
                    for _ in range(scnt):
                        n_op, n_al = struct.unpack_from("<II", out, rp + 12)
                        rp += hsz
                        t9s += n_op + n_al
                        lo += 36 + 4 * (n_op + n_al)
                        for _ in range(n_op + n_al):
                            n_idx = struct.unpack_from("<I", out, rp + 24)[0]
                            rp += 28 + 4 * n_idx
                            t9r += n_idx
                            lo += 20 + 4 * n_idx
                spos += ssz
        cpos += csz

    assert fm1g_off >= 0, "_M1G missing FM1G chunk"
    fm1g = (
        sm1g_h1hi, sm1g_bones, sm1g_cnt, mm1g_rec,
        t1, t2, t3, t3p, t3_nbytes, t3_vbytes,
        t4, t5, t5s, t6, t6j, t7,
        t8, t8d, t9, t9s, t9r,
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, sm1g_h2lo,
    )
    alloc_sz = calc_m1g_alloc_size(fm1g)
    assert lo + hi_used <= alloc_sz, (
        f"FM1G alloc underflow: alloc=0x{alloc_sz:x} < lo(0x{lo:x})+hi(0x{hi_used:x})=0x{lo+hi_used:x}"
    )
    struct.pack_into("<32I", out, fm1g_off, *fm1g)
    return bytes(out)


def _get_gm1g_template_parts(template_m1g: bytes):
    """Extract prefix (before GM1G), 0x10001 lighting record, and 0x10006 joint palette from a PC ModelH."""
    p = template_m1g.find(b"GM1G")
    assert p > 0, "Template missing GM1G"
    prefix = template_m1g[:p]
    unk16 = struct.unpack_from("<I", template_m1g, p + 16)[0]
    nsub = struct.unpack_from("<I", template_m1g, p + 44)[0]
    subs = {}
    spos = p + 48
    for _ in range(nsub):
        st, ssz, scnt = struct.unpack_from("<III", template_m1g, spos)
        subs[st] = (scnt, template_m1g[spos + 12 : spos + ssz])
        spos += ssz
    # 0x10001: 4B header + 64B lighting record
    s1_hdr4 = subs[0x10001][1][:4]
    s1_rec64 = subs[0x10001][1][4:68]
    s6_cnt, s6_body = subs[0x10006]
    return prefix, unk16, s1_hdr4, s1_rec64, s6_cnt, s6_body


def build_pc_gm1g_model(
    template_m1g: bytes,
    submeshes: List[Tuple[int, bool, List[List[float]], List[Tuple[int, int, int]]]],
) -> bytes:
    """Build a 100% native PC _M1G 2300 / GM1G 0040 ('DX9\\0') model from submeshes:
    submeshes = [(tex_id, is_alpha, verts[x,y,z,nx,ny,nz,r,g,b,a,u,v], tris[(i0,i1,i2)]), ...].
    Stride-36 meshes ALWAYS use 'STD' / 'SHADOW' for BOTH opaque (flags=0x37) and alpha-cutout
    (flags=0x3F) submeshes — verified 205/205 across PC vanilla S00/S08/S11!
    ('STD-B0'/'SM-B0' are strictly stride-48 camera-facing billboard shaders requiring PSIZE v4.)"""
    prefix, unk16, s1_hdr4, s1_rec64, s6_cnt, s6_body = _get_gm1g_template_parts(template_m1g)
    valid_subs = [s for s in submeshes if s[2] and s[3]]
    assert valid_subs, "build_pc_gm1g_model called with 0 non-empty submeshes"

    # Compute overall bbox
    xs = [v[0] for s in valid_subs for v in s[2]]
    ys = [v[1] for s in valid_subs for v in s[2]]
    zs = [v[2] for s in valid_subs for v in s[2]]
    bbox = (min(xs), min(ys), min(zs), max(xs), max(ys), max(zs))

    n_sub = len(valid_subs)
    # 0x10001: 1 standard lighting record
    b1 = s1_hdr4 + s1_rec64
    # 0x10002: n_sub material records (28B each)
    b2 = bytearray()
    for tid, _is_alpha, _verts, _tris in valid_subs:
        b2.extend(struct.pack("<IIIIHHHHHH", 0, 1, 1, 0, tid, 0, 1, 4, 4, 4))
    # 0x10003: 1 empty shader param block
    b3 = struct.pack("<I", 0)
    # 0x10004 (VB), 0x10005 (VDecl), 0x10007 (IB), 0x10008 (Submeshes)
    b4 = bytearray()
    b5 = bytearray()
    b7 = bytearray()
    b8 = bytearray()
    opaque_idxs: List[int] = []
    alpha_idxs: List[int] = []

    # CRITICAL (P5.3 Bugfix 5 — verified via CE + IDA 0x66AEB0 / 0x48FD20 / 0x668F60 / 0x666C10):
    # GG_KsgModelData_ComputeBatchMatrixOffsets (0x66AEB0) writes batch[k]+0x0C = nMatrixOffset
    # BEFORE checking (joint_idx != prev_joint_idx), and only increments p_group[4] (total matrix
    # slots allocated by 0x48FD20 & written by 0x668F60) when joint_idx changes.
    # Therefore, matching PC S11 40/40 vanilla dual-batch models, when both opaque (batch[0]) and
    # alpha (batch[1]) batches exist, 0x10006 MUST provide 2 palette entries (s6_cnt = 2) with
    # opaque submeshes using joint_idx=0 and alpha submeshes using joint_idx=1!
    has_opaque = any(not s[1] for s in valid_subs)
    has_alpha = any(s[1] for s in valid_subs)
    n_op = 1 if has_opaque else 0
    n_al = 1 if has_alpha else 0
    n_batches = n_op + n_al
    assert s6_cnt == 1 and len(s6_body) == 16, f"Unexpected template 0x10006: cnt={s6_cnt} len={len(s6_body)}"

    for si, (tid, is_alpha, verts, tris) in enumerate(valid_subs):
        nv = len(verts)
        assert nv <= 65535, f"Submesh vertex overflow: {nv}"
        # 0x10004 VB (12B hdr + nv * 36B)
        b4.extend(struct.pack("<III", 0, 36, nv))
        for v in verts:
            # DX9 UBYTE4N color order: in PC S11 GM1G 0x0D sem 0x0A, bytes are RGBA8
            b4.extend(
                struct.pack(
                    "<fff fff BBBB ff",
                    v[0], v[1], v[2],
                    v[3], v[4], v[5],
                    int(v[6]), int(v[7]), int(v[8]), int(v[9]),
                    v[10], v[11],
                )
            )
        # 0x10005 VDecl (36B stride: POS FLOAT3, NRM FLOAT3, COL UBYTE4N, UV0 FLOAT2)
        b5.extend(struct.pack("<III", 1, si, 4))
        b5.extend(struct.pack("<HHBBBB", 0, 0x00, 0x02, 0, 0x00, 0))
        b5.extend(struct.pack("<HHBBBB", 0, 0x0C, 0x02, 0, 0x03, 0))
        b5.extend(struct.pack("<HHBBBB", 0, 0x18, 0x0D, 0, 0x0A, 0))
        b5.extend(struct.pack("<HHBBBB", 0, 0x1C, 0x01, 0, 0x05, 0))
        # 0x10007 IB (degenerate-stitched D3DPT_TRIANGLESTRIP, u16, 4B padded)
        strip = _tris_to_degenerate_strip(tris)
        n_idx = len(strip)
        b7.extend(struct.pack("<II", n_idx, 16))
        b7.extend(struct.pack(f"<{n_idx}H", *strip))
        if n_idx & 1:
            b7.extend(b"\x00\x00")
        # 0x10008 Submesh (56B) — verified against PC S11 ModelH[1, 5, 7, 330, 331]:
        #   u0=flags(0x37/0x3F), u1=vdecl_idx(10005), u2=joint_idx(10006: 0 for batch[0], 1 for batch[1]),
        #   u3=light_idx(10001), u4=0, u5=shader_idx(10003), u6=mat_idx(10002), u7=ib_idx(10007),
        #   u8=n_draw(1), u9=prim(4=TRISTRIP), u10=v_start(0), u11=nv, u12=i_start(0), u13=n_idx
        flags = 0x3F if is_alpha else 0x37
        joint_idx = 1 if (is_alpha and has_opaque) else 0
        b8.extend(
            struct.pack(
                "<IIIIIIIIIIIIII",
                flags, si, joint_idx, 0, 0, 0, si, si,
                1, 4, 0, nv, 0, n_idx,
            )
        )
        if is_alpha:
            alpha_idxs.append(si)
        else:
            opaque_idxs.append(si)

    # 0x10009 MeshGroups: scnt=2 matching PC S11 stride=36 opaque+alpha models byte-for-byte:
    #   group[0] = main render pass (0, 0, 0, n_op, n_al): "STD" (opaque) + "STD" (alpha)
    #   group[1] = shadow map pass  (0, 1, 0, n_op, n_al): "SHADOW" (opaque) + "SHADOW" (alpha)
    # CRITICAL: NEVER assign "STD-B0"/"SM-B0" to stride=36 meshes (those are stride=48
    # camera-billboard shaders reading dcl_psize v4; missing v4 reads stale GPU attribute data,
    # displacing alpha submeshes along CamRight/CamUp/CamForward into mid-air or into the camera!).
    b9 = bytearray()
    # Group 0: Main pass
    b9.extend(struct.pack("<5I", 0, 0, 0, n_op, n_al))
    if opaque_idxs:
        b9.extend(b"STD".ljust(16, b"\x00"))
        b9.extend(struct.pack("<III", 0, 0xFFFFFFFF, len(opaque_idxs)))
        b9.extend(struct.pack(f"<{len(opaque_idxs)}I", *opaque_idxs))
    if alpha_idxs:
        b9.extend(b"STD".ljust(16, b"\x00"))
        b9.extend(struct.pack("<III", 0, 0xFFFFFFFF, len(alpha_idxs)))
        b9.extend(struct.pack(f"<{len(alpha_idxs)}I", *alpha_idxs))
    # Group 1: Shadow pass
    b9.extend(struct.pack("<5I", 0, 1, 0, n_op, n_al))
    if opaque_idxs:
        b9.extend(b"SHADOW".ljust(16, b"\x00"))
        b9.extend(struct.pack("<III", 0, 0xFFFFFFFF, len(opaque_idxs)))
        b9.extend(struct.pack(f"<{len(opaque_idxs)}I", *opaque_idxs))
    if alpha_idxs:
        b9.extend(b"SHADOW".ljust(16, b"\x00"))
        b9.extend(struct.pack("<III", 0, 0xFFFFFFFF, len(alpha_idxs)))
        b9.extend(struct.pack(f"<{len(alpha_idxs)}I", *alpha_idxs))

    sub_chunks = [
        (0x10001, 1, bytes(b1)),
        (0x10002, n_sub, bytes(b2)),
        (0x10003, 1, bytes(b3)),
        (0x10004, n_sub, bytes(b4)),
        (0x10005, n_sub, bytes(b5)),
        (0x10006, n_batches, s6_body * n_batches),
        (0x10007, n_sub, bytes(b7)),
        (0x10008, n_sub, bytes(b8)),
        (0x10009, 2, bytes(b9)),
    ]
    gm1g_body = bytearray()
    for st, scnt, body in sub_chunks:
        gm1g_body.extend(struct.pack("<III", st, 12 + len(body), scnt))
        gm1g_body.extend(body)

    gm1g_sz = 48 + len(gm1g_body)
    gm1g = bytearray()
    gm1g.extend(struct.pack("<4s4sI4sI6fI", b"GM1G", b"0400", gm1g_sz, b"DX9\x00", unk16, *bbox, len(sub_chunks)))
    gm1g.extend(gm1g_body)

    out = bytearray(prefix)
    out.extend(gm1g)
    # Patch outer _M1G total size (+8) and recompute exact 32-uint32 FM1G allocation parameters
    # (prevents GG_KsgPool heap corruption when n_sub > 1 or both opaque+alpha passes exist!).
    struct.pack_into("<I", out, 8, len(out))
    return recompute_m1g_fm1g(bytes(out))


def simplify_submeshes_lod(
    submeshes: List[Tuple[int, bool, List[List[float]], List[Tuple[int, int, int]]]],
    cell_frac: float = 0.065,
) -> Optional[List[Tuple[int, bool, List[List[float]], List[Tuple[int, int, int]]]]]:
    """Generate a clean vertex-clustered ModelL LOD (~40-55% triangles) preserving material
    and UV seams. Returns None if model is already tiny (<60 tris)."""
    tot_tris = sum(len(s[3]) for s in submeshes)
    if tot_tris < 60:
        return None
    all_pts = np.array([[v[0], v[1], v[2]] for s in submeshes for v in s[2]], dtype=np.float64)
    span = float(np.linalg.norm(all_pts.max(axis=0) - all_pts.min(axis=0)))
    cell = max(12.0, span * cell_frac)

    out_subs = []
    for tid, is_alpha, verts, tris in submeshes:
        # Cluster vertices by (quantized pos, quantized uv_bucket) so UV seams stay crisp!
        buckets: Dict[Tuple[int, int, int, int, int], List[int]] = defaultdict(list)
        for vi, v in enumerate(verts):
            key = (
                int(math.floor(v[0] / cell)),
                int(math.floor(v[1] / cell)),
                int(math.floor(v[2] / cell)),
                int(math.floor(v[10] * 2.0)),
                int(math.floor(v[11] * 2.0)),
            )
            buckets[key].append(vi)
        new_verts: List[List[float]] = []
        old_to_new: Dict[int, int] = {}
        for _k, vis in buckets.items():
            ni = len(new_verts)
            for vi in vis:
                old_to_new[vi] = ni
            n = float(len(vis))
            ax = sum(verts[i][0] for i in vis) / n
            ay = sum(verts[i][1] for i in vis) / n
            az = sum(verts[i][2] for i in vis) / n
            nx = sum(verts[i][3] for i in vis)
            ny = sum(verts[i][4] for i in vis)
            nz = sum(verts[i][5] for i in vis)
            nl = math.sqrt(nx * nx + ny * ny + nz * nz)
            if nl > 1e-6:
                nx, ny, nz = nx / nl, ny / nl, nz / nl
            else:
                nx, ny, nz = 0.0, 1.0, 0.0
            r8 = int(round(sum(verts[i][6] for i in vis) / n))
            g8 = int(round(sum(verts[i][7] for i in vis) / n))
            b8 = int(round(sum(verts[i][8] for i in vis) / n))
            a8 = int(round(sum(verts[i][9] for i in vis) / n))
            au = sum(verts[i][10] for i in vis) / n
            av = sum(verts[i][11] for i in vis) / n
            new_verts.append([ax, ay, az, nx, ny, nz, r8, g8, b8, a8, au, av])

        new_tris: List[Tuple[int, int, int]] = []
        seen_t = set()
        for i0, i1, i2 in tris:
            a, b, c = old_to_new[i0], old_to_new[i1], old_to_new[i2]
            if a == b or b == c or a == c:
                continue
            va, vb, vc_ = new_verts[a], new_verts[b], new_verts[c]
            e1 = (vb[0] - va[0], vb[1] - va[1], vb[2] - va[2])
            e2 = (vc_[0] - va[0], vc_[1] - va[1], vc_[2] - va[2])
            cx = e1[1] * e2[2] - e1[2] * e2[1]
            cy = e1[2] * e2[0] - e1[0] * e2[2]
            cz = e1[0] * e2[1] - e1[1] * e2[0]
            if cx * cx + cy * cy + cz * cz < 1e-6:
                continue
            anx = va[3] + vb[3] + vc_[3]
            any_ = va[4] + vb[4] + vc_[4]
            anz = va[5] + vb[5] + vc_[5]
            if cx * anx + cy * any_ + cz * anz < 0.0:
                b, c = c, b
            tk = (a, b, c)
            if tk in seen_t:
                continue
            seen_t.add(tk)
            new_tris.append(tk)
        if new_tris:
            out_subs.append((tid, is_alpha, new_verts, new_tris))

    if not out_subs:
        return None
    new_tot = sum(len(s[3]) for s in out_subs)
    if new_tot >= int(tot_tris * 0.90):
        # Retry once with coarser grid
        if cell_frac < 0.11:
            return simplify_submeshes_lod(submeshes, cell_frac=cell_frac * 1.65)
        return None
    return out_subs


def build_colk_subbody_and_modelc(
    planes_n3: List[Tuple[float, float, float]],
    pts_3: List[Tuple[float, float, float]],
    template_modelc: bytes,
) -> Tuple[bytes, bytes]:
    """Build 100% PC-verified COLK0000 sub-body + matching ModelC _M1G from a PS2 sec[5] hull!
    Verified against PC 0x4B9D20 (RG_Grid_RayTerrainHit_maybe):
      - +0x20: MAX (max_x, max_y, max_z, 1.0)
      - +0x30: MIN (min_x, min_y, min_z, 1.0)
      - v6[1]: exact strip index count; v6[2]: n_planes (== n_non_degen_tris); v6[3]: padded u16 count
      - plane = (nx, ny, nz, d) where d = -dot(n, v0) and dot(n, p_out) + d > 0."""
    n_raw = min(len(planes_n3), len(pts_3) // 3)
    # Deduplicate vertices cleanly (quantized to 0.1u)
    vtx_map: Dict[Tuple[int, int, int], int] = {}
    verts: List[Tuple[float, float, float]] = []

    def add_v(pt: Tuple[float, float, float]) -> int:
        k = (int(round(pt[0] * 10)), int(round(pt[1] * 10)), int(round(pt[2] * 10)))
        if k in vtx_map:
            return vtx_map[k]
        idx = len(verts)
        vtx_map[k] = idx
        verts.append(pt)
        return idx

    tris: List[Tuple[int, int, int]] = []
    out_planes: List[Tuple[float, float, float, float]] = []
    for k in range(n_raw):
        p0, p1, p2 = pts_3[3 * k], pts_3[3 * k + 1], pts_3[3 * k + 2]
        nx, ny, nz = planes_n3[k]
        nl = math.sqrt(nx * nx + ny * ny + nz * nz)
        if nl < 1e-6:
            continue
        nx, ny, nz = nx / nl, ny / nl, nz / nl
        i0, i1, i2 = add_v(p0), add_v(p1), add_v(p2)
        if i0 == i1 or i1 == i2 or i0 == i2:
            continue
        # Ensure (p1-p0)x(p2-p0) . n > 0
        e1 = (p1[0] - p0[0], p1[1] - p0[1], p1[2] - p0[2])
        e2 = (p2[0] - p0[0], p2[1] - p0[1], p2[2] - p0[2])
        cx = e1[1] * e2[2] - e1[2] * e2[1]
        cy = e1[2] * e2[0] - e1[0] * e2[2]
        cz = e1[0] * e2[1] - e1[1] * e2[0]
        if cx * cx + cy * cy + cz * cz < 1e-6:
            continue
        if cx * nx + cy * ny + cz * nz < 0.0:
            i1, i2 = i2, i1
        d = -(nx * p0[0] + ny * p0[1] + nz * p0[2])
        tris.append((i0, i1, i2))
        out_planes.append((nx, ny, nz, d))

    assert verts and tris and len(tris) == len(out_planes)
    xs = [v[0] for v in verts]
    ys = [v[1] for v in verts]
    zs = [v[2] for v in verts]
    bmax = (max(xs), max(ys), max(zs), 1.0)
    bmin = (min(xs), min(ys), min(zs), 1.0)

    strip = _tris_to_degenerate_strip(tris)
    # Verify non-degenerate count inside strip == len(out_planes)!
    nd_cnt = sum(
        1 for i in range(len(strip) - 2)
        if strip[i] != strip[i + 1] and strip[i] != strip[i + 2] and strip[i + 1] != strip[i + 2]
    )
    assert nd_cnt == len(out_planes), f"COLK strip non-degen {nd_cnt} != planes {len(out_planes)}"

    n_vtx = len(verts)
    n_strip = len(strip)
    n_planes = len(out_planes)
    # Pad strip index count to multiple of 8 u16 (=16B alignment for off_planes!)
    n_idx_pad = (n_strip + 7) & ~7

    off_bbox = 32
    off_vtx = 64
    off_idx = off_vtx + n_vtx * 16
    off_planes = off_idx + n_idx_pad * 2
    assert (off_planes & 15) == 0

    colk_sub = bytearray()
    colk_sub.extend(
        struct.pack(
            "<8I",
            n_vtx, n_strip, n_planes, n_idx_pad,
            off_bbox, off_vtx, off_idx, off_planes,
        )
    )
    colk_sub.extend(struct.pack("<4f", *bmax))
    colk_sub.extend(struct.pack("<4f", *bmin))
    for vx, vy, vz in verts:
        colk_sub.extend(struct.pack("<4f", vx, vy, vz, 1.0))
    colk_sub.extend(struct.pack(f"<{n_strip}H", *strip))
    if n_idx_pad > n_strip:
        colk_sub.extend(b"\x00\x00" * (n_idx_pad - n_strip))
    for nx, ny, nz, d in out_planes:
        colk_sub.extend(struct.pack("<4f", nx, ny, nz, d))
    assert len(colk_sub) == off_planes + n_planes * 16

    # Also build matching ModelC _M1G (cloning template_modelc header, 28B or 36B stride)
    # Use standard 36B model builder with dummy tex_id=0 (ModelC is collision-debug wireframe only)
    mc_verts = [[vx, vy, vz, 0.0, 1.0, 0.0, 255, 255, 255, 255, 0.0, 0.0] for vx, vy, vz in verts]
    modelc_blob = build_pc_gm1g_model(template_modelc, [(0, False, mc_verts, tris)])
    return bytes(colk_sub), modelc_blob


def _pack_colk(sub_bodies: List[bytes]) -> bytes:
    """Pack list of COLK0000 sub-bodies into a 16-byte aligned COLK0000 container."""
    cnt = len(sub_bodies)
    hdr_end = (16 + cnt * 4 + 15) & ~15
    offs = []
    cur = hdr_end
    for sb in sub_bodies:
        offs.append(cur)
        cur += (len(sb) + 15) & ~15
    out = bytearray(hdr_end)
    out[0:8] = b"COLK0000"
    struct.pack_into("<II", out, 8, cnt, hdr_end)
    struct.pack_into(f"<{cnt}I", out, 16, *offs)
    for sb in sub_bodies:
        out.extend(sb)
        pad = (-len(sb)) & 15
        if pad:
            out.extend(b"\x00" * pad)
    return bytes(out)


# ============================================================================
# Section C: Hybrid Tier-1 HD + Tier-3 PS2-Unique S27 Object Assembler
# ============================================================================

def _parse_pc_opl2(opl: bytes):
    """Parse a PC-LE Opl2.bin into all its sections."""
    n_a = struct.unpack_from("<I", opl, 16)[0]
    p_a = 32
    p_bc = p_a + 48 * n_a
    n_b = struct.unpack_from("<I", opl, p_bc)[0]
    p_b = p_bc + 16
    p_ic = p_b + 48 * n_b
    n_off, off_tbl_sz, off_data_sz = struct.unpack_from("<III", opl, p_ic)
    p_off = p_ic + 16
    p_rec = p_off + off_tbl_sz
    p_sc = p_rec + off_data_sz
    n_sr = struct.unpack_from("<I", opl, p_sc)[0]
    p_sr = p_sc + 16
    p_aux = p_sr + n_sr * 960
    n_aux, n_aux_idx = struct.unpack_from("<II", opl, p_aux)
    aux_idx_bytes = opl[p_aux + 8 : p_aux + 8 + n_aux_idx * 4]
    p_mt = p_aux + 8 + n_aux_idx * 4
    n_mt = struct.unpack_from("<I", opl, p_mt)[0]
    mt_bytes = opl[p_mt + 4 : p_mt + 4 + n_mt * 100]

    rec_offs = struct.unpack_from(f"<{n_off}I", opl, p_off)
    gi_bbox = {}
    for k in range(n_a):
        amin = struct.unpack_from("<3f", opl, p_a + k * 48)
        amax = struct.unpack_from("<3f", opl, p_a + k * 48 + 16)
        gi_id, cnt = struct.unpack_from("<II", opl, p_a + k * 48 + 32)
        gi_bbox[gi_id] = (amin, amax)

    gi_info = {}
    for gi in range(n_off):
        ro = rec_offs[gi]
        rec_hdr = opl[p_rec + ro : p_rec + ro + 48]
        nsub = struct.unpack_from("<I", opl, p_rec + ro + 0x24)[0]
        subs = []
        for k in range(nsub):
            sp = p_rec + ro + 48 + k * 64
            sr = struct.unpack_from("<I", opl, sp)[0]
            sub_raw64 = opl[sp : sp + 64]
            subs.append((sr, sub_raw64))
        has_coll = any(
            struct.unpack_from("<i", opl, p_sr + sr * 960 + 12)[0] != -1
            for sr, _ in subs
        )
        amin, amax = gi_bbox.get(gi, ((0.0, 0.0, 0.0), (0.0, 0.0, 0.0)))
        gi_info[gi] = (nsub, amin, amax, has_coll, rec_hdr, subs)

    rows_b = []
    grid = defaultdict(list)
    for i in range(n_b):
        x, y, z, _ = struct.unpack_from("<4f", opl, p_b + i * 48)
        _rx, ry, _rz, _ = struct.unpack_from("<4f", opl, p_b + i * 48 + 16)
        pt, gi = struct.unpack_from("<iI", opl, p_b + i * 48 + 32)
        nsub, amin, amax, has_coll, _rh, _subs = gi_info[gi]
        rows_b.append((i, x, y, z, ry, pt, gi, nsub, amin, amax, has_coll))
        grid[(int(x // 500), int(z // 500))].append(i)

    stage_rows = [opl[p_sr + r * 960 : p_sr + (r + 1) * 960] for r in range(n_sr)]
    return {
        "n_a": n_a,
        "n_b": n_b,
        "n_off": n_off,
        "gi_info": gi_info,
        "rows_b": rows_b,
        "grid": grid,
        "stage_rows": stage_rows,
        "n_aux": n_aux,
        "n_aux_idx": n_aux_idx,
        "aux_idx_bytes": aux_idx_bytes,
        "n_mt": n_mt,
        "mt_bytes": mt_bytes,
    }


def _bbox_dist(b1, b2):
    sz1 = [max(25.0, b1[1][k] - b1[0][k]) for k in range(3)]
    sz2 = [max(25.0, b2[1][k] - b2[0][k]) for k in range(3)]
    cd = max(max(abs(b1[0][k] - b2[0][k]), abs(b1[1][k] - b2[1][k])) for k in range(3))
    sr = max(max(sz1[k] / sz2[k], sz2[k] / sz1[k]) for k in range(3))
    return cd, sr


def _build_base_boxes_from_p51(
    bases: List[dict],
) -> Dict[int, Tuple[float, float, float, float, float, float]]:
    """Convert P5.1 area27 bases list -> {base_id: (x0, x1, z0, z1, cx, cz)} in PC world units."""
    boxes = {}
    for b in bases:
        idx = int(b["idx"])
        cx = float(b["cx"])
        cz = float(b["cz"])
        hw = 4000.0 if int(b["bt"]) == 3 else 2500.0
        boxes[idx] = (cx - hw, cx + hw, cz - hw, cz + hw, cx, cz)
    assert len(boxes) == 13, f"Expected 13 bases in area27, got {len(boxes)}"
    return boxes


def _sample_sdf_bilinear(y_321: np.ndarray, x: float, z: float) -> float:
    """Exact bilinear sample of 321x321 (250u step) terrain heightfield at PC (x, z)."""
    fx = max(0.0, min(320.0, x / 250.0))
    fz = max(0.0, min(320.0, z / 250.0))
    ix = min(319, int(fx))
    iz = min(319, int(fz))
    tx = fx - ix
    tz = fz - iz
    h00 = float(y_321[iz, ix])
    h10 = float(y_321[iz, ix + 1])
    h01 = float(y_321[iz + 1, ix])
    h11 = float(y_321[iz + 1, ix + 1])
    return (1 - tx) * (1 - tz) * h00 + tx * (1 - tz) * h10 + (1 - tx) * tz * h01 + tx * tz * h11


def build_s27_objects_and_water(
    pc: LinkDataReader,
    ps3: LinkDataReader,
    ps2,
    terrain: Dict[str, np.ndarray],
    bases: List[dict],
    texconv: Path,
    encode_dxt_fn,
    enable_water: bool = True,
    preview_dir: Optional[Path] = None,
) -> Tuple[Dict[str, bytes], Dict[str, object]]:
    """Build all 9 P5.2 object/water families + S27-Act.bin for map_id=27.
    Returns (family_bytes_dict, stats_dict)."""
    d1059 = ps2.load(1059)
    d1031 = ps2.load(1031)
    s27 = parse_ps2_stage_objects(d1059)
    s27_blocks = s27["blocks"]
    s27_hulls = parse_ps2_sec5_hulls(s27["s5"])
    s27_texs = decode_ps2_1031_textures(d1031)
    mat_to_tex = s27["mat_to_tex"]
    y_321 = terrain["y_321"]

    # Map slot -> sec[5] hull offset from sec[7] instances
    slot_hull_off: Dict[int, int] = {}
    for _b36, _b40, _sig, insts, _lbb in s27_blocks:
        for ins in insts:
            slot_hull_off[ins[5]] = ins[4]

    # ------------------------------------------------------------------
    # 1. Run 1-to-1 Rosetta Stone HD Template Matching across S00..S26
    # ------------------------------------------------------------------
    sig_counts = Counter(b[2] for b in s27_blocks)
    sig_slots: Dict[tuple, List[int]] = {}
    sig_lbb: Dict[tuple, Tuple[Tuple[float, float, float], Tuple[float, float, float]]] = {}
    for _b36, _b40, sig, insts, lbb in s27_blocks:
        if sig not in sig_slots:
            sig_slots[sig] = [ins[5] for ins in insts]
            sig_lbb[sig] = lbb

    search_order = [
        11, 8, 0, 1, 2, 3, 4, 5, 6, 7, 9, 10, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22,
        23, 24, 25, 26,
    ]
    needed_sigs = set(sig_counts.keys())
    # Exclude non-placed/marker/off-map signatures from Rosetta Stone & PS2-unique mesh conversion:
    #   b36=12 (9 rockfall spawn markers), b36=117 (3 invisible trigger markers),
    #   slot 124 (20 PS2 base garrison troop spawn markers -> explicitly mapped to PC S11 gi=51/sr=81 in Step 3c2!),
    #   slots 139..152 (off-map PS2 debris templates)
    SKIP_SLOTS_FIRST = {124, 129, 135, 139, 143, 147}
    sig_to_hd: Dict[tuple, Tuple[int, int, int, float, float]] = {}  # sig -> (mid, gi, nsub, cd, sr)
    parsed_opl_cache: Dict[int, dict] = {}

    def get_hd_opl(mid: int) -> dict:
        if mid not in parsed_opl_cache:
            raw = pc.load(456 + mid) if mid < 23 else convert_opl2(ps3.load(920 + mid))
            parsed_opl_cache[mid] = _parse_pc_opl2(raw)
        return parsed_opl_cache[mid]

    # Always parse PC S11 first (base templates, model_table, ModelR water shader)
    s11_opl = get_hd_opl(11)

    for mid in search_order:
        rem = {s for s in needed_sigs if s not in sig_to_hd and sig_slots[s][0] not in SKIP_SLOTS_FIRST}
        if not rem:
            break
        st = parse_ps2_stage_objects(ps2.load(1032 + mid))
        blks = st["blocks"]
        if not any(b[2] in rem for b in blks):
            continue
        opl = get_hd_opl(mid)
        rows_b = opl["rows_b"]
        grid = opl["grid"]

        pairs = []
        for bi, (b36, _b40, sig, insts, lbb) in enumerate(blks):
            x, y, z, ry = insts[0][:4]
            n_ps2 = len(insts)
            ps2_coll = any(ins[4] != 0x80000000 for ins in insts)
            for dx in (-1, 0, 1):
                for dz in (-1, 0, 1):
                    for pi in grid.get((int(x // 500) + dx, int(z // 500) + dz), ()):
                        _i, px, py, pz, pry, pt, gi, nsub, amin, amax, pc_coll = rows_b[pi]
                        d_xz = math.hypot(px - x, pz - z)
                        if d_xz > 40.0:
                            continue
                        da = abs((pry - ry + math.pi) % (2 * math.pi) - math.pi)
                        if da > 0.35:
                            continue
                        cd, sr = _bbox_dist(lbb, (amin, amax))
                        if cd > 600.0 and sr > 2.2:
                            continue
                        if n_ps2 >= 10:
                            nsub_pen = 0.0 if nsub >= 10 else 20000.0
                        elif n_ps2 > 1:
                            nsub_pen = abs(nsub - n_ps2) * 1500.0
                        else:
                            nsub_pen = (nsub - 1) * 500.0
                        coll_pen = 0.0 if (ps2_coll == pc_coll) else 1000.0
                        cost = (
                            d_xz * 20.0 + abs(py - y) * 1.0 + da * 500.0
                            + cd * 2.0 + (sr - 1.0) * 800.0 + nsub_pen + coll_pen
                        )
                        pairs.append((cost, bi, pi, gi, nsub, cd, sr))

        pairs.sort(key=lambda t: t[0])
        used_b, used_p = set(), set()
        votes = defaultdict(Counter)
        st_acc = defaultdict(list)
        for _cost, bi, pi, gi, nsub, cd, sr in pairs:
            if bi in used_b or pi in used_p:
                continue
            used_b.add(bi)
            used_p.add(pi)
            sig = blks[bi][2]
            if sig in rem:
                votes[sig][(gi, nsub)] += 1
                st_acc[sig].append((gi, nsub, cd, sr))

        for sig, vc in votes.items():
            top, _cnt = vc.most_common(1)[0]
            matching = [e for e in st_acc[sig] if (e[0], e[1]) == top]
            avg_cd = sum(e[2] for e in matching) / len(matching)
            avg_sr = sum(e[3] for e in matching) / len(matching)
            sig_to_hd[sig] = (mid, top[0], top[1], avg_cd, avg_sr)

    # Also detect 2x/4x tiled PC S11 cliff rails (slots 76, 77, 78, 79, 80, 81, 83, 85)!
    # Check each of the 6 sr~2.0 rails + 2 unmatched 2000u rails (77, 80):
    #   76 (1000u Z) -> 2x S11 gi=33 along (0,0,+500)
    #   77 (2000u Z) -> 4x S11 gi=33 along (0,0,+500)
    #   79 (1000u Z) -> 2x S11 gi=40 along (0,0,+500)
    #   80 (2000u Z) -> 4x S11 gi=40 along (0,0,+500)
    #   78, 81, 83, 85 (1000u diag X/Z) -> 2x S11 gi=31/38/41/43 along (-500,0,+500)
    RAIL_TILE_SPECS = {
        76: (11, 33, [(0.0, 0.0, 0.0), (0.0, 0.0, 500.0)]),
        77: (11, 33, [(0.0, 0.0, 0.0), (0.0, 0.0, 500.0), (0.0, 0.0, 1000.0), (0.0, 0.0, 1500.0)]),
        79: (11, 40, [(0.0, 0.0, 0.0), (0.0, 0.0, 500.0)]),
        80: (11, 40, [(0.0, 0.0, 0.0), (0.0, 0.0, 500.0), (0.0, 0.0, 1000.0), (0.0, 0.0, 1500.0)]),
        78: (11, 31, [(0.0, 0.0, 0.0), (-500.0, 0.0, 500.0)]),
        81: (11, 38, [(0.0, 0.0, 0.0), (-500.0, 0.0, 500.0)]),
        83: (11, 41, [(0.0, 0.0, 0.0), (-500.0, 0.0, 500.0)]),
        85: (11, 43, [(0.0, 0.0, 0.0), (-500.0, 0.0, 500.0)]),
    }
    sig_rail_tile: Dict[tuple, Tuple[int, int, List[Tuple[float, float, float]]]] = {}
    for sig, slots in sig_slots.items():
        if len(slots) == 1 and slots[0] in RAIL_TILE_SPECS:
            mid_r, gi_r, offsets_r = RAIL_TILE_SPECS[slots[0]]
            # Verify tiled bbox matches PS2 local bbox within 90u!
            _ns, amin, amax, _hc, _rh, _subs = s11_opl["gi_info"][gi_r]
            tmin = [min(amin[k] + o[k] for o in offsets_r) for k in range(3)]
            tmax = [max(amax[k] + o[k] for o in offsets_r) for k in range(3)]
            cd_t, sr_t = _bbox_dist(sig_lbb[sig], (tuple(tmin), tuple(tmax)))
            if cd_t < 120.0:
                sig_rail_tile[sig] = (mid_r, gi_r, offsets_r)
                sig_to_hd.pop(sig, None)

    # P5.3 Bugfix 14 + Bugfix 16: Replace PS2-unique flat cross-card grass/shrub slots directly with
    # matching native PC 3D multi-cluster STD-B1 + SM-B1c foliage templates (mt=114, C_stat):
    #   - slot 128 (67x Jieting wild grass, lbb=(77..949,-30..175,-434..38))
    #     -> PC S05 (XuDu, G1-day) gi=122 / sr=160 / vh=210 (15-cluster STD-B1 + SM-B1c,
    #        bb=(0..955,-19..140,-338..0), grounded corner_y=-18.8u, warm sunlit yellow-green
    #        RGB=(96.2,103.2,51.1), sat=0.51, G/R=1.07, G/B=2.02! Replaces Bugfix 14's S07 gi=85
    #        which was actually ChiBi G5-night pale moonlit reeds RGB=(105.6,96.0,75.6), sat=0.30,
    #        causing washed-out gray grass under S27's G0-clear blue-sky daylight!)
    #   - slot 108 (7x low green shrub sharing PS2 tid=94 with slot 114, lbb=(-288..286,0..125,-288..288))
    #     -> PC S10 gi=122 / sr=175 / vh=226 (14-cluster STD-B1 + SM-B1c,
    #        bb=(-260..260,0..112,-252..217), exact same template as slot 114 — zero extra VRAM!)
    # Native PC STD-B1 + SM-B1c models natively support shadow casting/receiving, _gfxmod P2 GTAO/CS,
    # P3 Foliage PBR (foliage_wrap=0.22), and _hdmod Plan S1 4K+BC5 caches with ~60% fewer verts!
    PC_VEG_SWAP_SPECS = {
        128: (5, 122),
        108: (10, 122),
    }
    for sig, slots in sig_slots.items():
        if sig not in sig_to_hd and sig not in sig_rail_tile and len(slots) == 1 and slots[0] in PC_VEG_SWAP_SPECS:
            mid_v, gi_v = PC_VEG_SWAP_SPECS[slots[0]]
            opl_v = get_hd_opl(mid_v)
            nsub_v, amin_v, amax_v, _hc_v, _rh_v, _subs_v = opl_v["gi_info"][gi_v]
            cd_v, sr_v = _bbox_dist(sig_lbb[sig], (amin_v, amax_v))
            sig_to_hd[sig] = (mid_v, gi_v, nsub_v, cd_v, sr_v)

    # ------------------------------------------------------------------
    # 2. Load Source HD Asset Pools (cached per source map_id)
    # ------------------------------------------------------------------
    used_hd_maps = {11}
    for mid, _gi, _ns, _cd, _sr in sig_to_hd.values():
        used_hd_maps.add(mid)

    src_assets: Dict[int, dict] = {}
    for mid in sorted(used_hd_maps):
        if mid < 23:
            mh_hdr, mh_list = _split_kldm(pc.load(318 + mid))
            mm_hdr, mm_list = _split_kldm(pc.load(341 + mid))
            ml_hdr, ml_list = _split_kldm(pc.load(364 + mid))
            mc_hdr, mc_list = _split_kldm(pc.load(387 + mid))
            g1t_hdr, g1t_list = _split_g1t_pc(pc.load(433 + mid))
            coll_raw = pc.load(502 + mid)
        else:
            mh_hdr, mh_list = _split_kldm(convert_mdlk(ps3.load(710 + mid)))
            mm_hdr, mm_list = _split_kldm(convert_mdlk(ps3.load(745 + mid)))
            ml_hdr, ml_list = _split_kldm(convert_mdlk(ps3.load(780 + mid)))
            mc_hdr, mc_list = _split_kldm(convert_mdlk(ps3.load(815 + mid)))
            g1t_hdr, g1t_list = _split_g1t_pc(convert_g1t(ps3.load(885 + mid)))
            coll_raw = convert_coll(ps3.load(990 + mid))

        # Split COLK0000 sub-bodies
        c_cnt = struct.unpack_from("<I", coll_raw, 8)[0]
        c_offs = list(struct.unpack_from(f"<{c_cnt}I", coll_raw, 16))
        c_subs = []
        for ci in range(c_cnt):
            s0 = c_offs[ci]
            s1 = c_offs[ci + 1] if ci + 1 < c_cnt else len(coll_raw)
            c_subs.append(coll_raw[s0:s1])

        src_assets[mid] = {
            "mh_hdr": mh_hdr, "mh": mh_list,
            "mm_hdr": mm_hdr, "mm": mm_list,
            "ml_hdr": ml_hdr, "ml": ml_list,
            "mc_hdr": mc_hdr, "mc": mc_list,
            "g1t_hdr": g1t_hdr, "g1t": g1t_list,
            "coll": c_subs,
        }

    # ------------------------------------------------------------------
    # 3. Unified Deduplicated S27 Asset Pools
    # ------------------------------------------------------------------
    out_mh: List[bytes] = []
    out_mm: List[bytes] = []
    out_ml: List[bytes] = []
    out_mc: List[bytes] = []
    out_coll: List[bytes] = []
    out_g1t: List[bytes] = []
    out_g1t_flags: List[int] = []
    out_sr: List[bytes] = []

    g1t_hash_to_idx: Dict[bytes, int] = {}
    mh_hash_to_idx: Dict[bytes, int] = {}
    mm_hash_to_idx: Dict[bytes, int] = {}
    ml_hash_to_idx: Dict[bytes, int] = {}
    coll_hash_to_idx: Dict[bytes, int] = {}
    sr_key_to_idx: Dict[Tuple[int, int], int] = {}

    n_pc_tex = 0
    n_ps2_tex_dxt1 = 0
    n_ps2_tex_dxt5 = 0

    def add_g1t_verbatim(blob: bytes, flag_u32: int) -> int:
        nonlocal n_pc_tex
        h = hashlib.sha256(blob).digest()
        if h in g1t_hash_to_idx:
            return g1t_hash_to_idx[h]
        idx = len(out_g1t)
        out_g1t.append(blob)
        out_g1t_flags.append(flag_u32)
        g1t_hash_to_idx[h] = idx
        n_pc_tex += 1
        return idx

    def import_hd_model_blob(mid: int, pool_name: str, old_idx: int) -> int:
        if old_idx < 0:
            return -1
        blob = src_assets[mid][pool_name][old_idx]
        # Import all textures referenced by this model & remap tex_ids!
        tids = _extract_gm1g_tex_ids(blob)
        tid_map = {}
        src_g1t = src_assets[mid]["g1t"]
        src_g1t_flags = src_assets[mid]["g1t_hdr"]
        for t in tids:
            if 0 <= t < len(src_g1t):
                tid_map[t] = add_g1t_verbatim(src_g1t[t], src_g1t_flags[t])
        remapped = _remap_gm1g_tex_ids(blob, tid_map)
        h = hashlib.sha256(remapped).digest()
        if pool_name == "mh":
            mp, lst = mh_hash_to_idx, out_mh
        elif pool_name == "mm":
            mp, lst = mm_hash_to_idx, out_mm
        else:
            mp, lst = ml_hash_to_idx, out_ml
        if h in mp:
            return mp[h]
        ni = len(lst)
        lst.append(remapped)
        mp[h] = ni
        return ni

    def import_hd_coll_pair(mid: int, old_cid: int) -> int:
        if old_cid < 0:
            return -1
        c_blob = src_assets[mid]["coll"][old_cid]
        mc_blob = src_assets[mid]["mc"][old_cid]
        # ModelC has no real textures (or dummy 0); keep tex_id=0 safe
        h = hashlib.sha256(c_blob + mc_blob).digest()
        if h in coll_hash_to_idx:
            return coll_hash_to_idx[h]
        ni = len(out_coll)
        out_coll.append(c_blob)
        out_mc.append(mc_blob)
        coll_hash_to_idx[h] = ni
        return ni

    def import_hd_stage_row(mid: int, old_sr: int) -> int:
        key = (mid, old_sr)
        if key in sr_key_to_idx:
            return sr_key_to_idx[key]
        raw_sr = bytearray(get_hd_opl(mid)["stage_rows"][old_sr])
        vh, vm, vl, vc = struct.unpack_from("<4i", raw_sr, 0)
        new_vh = import_hd_model_blob(mid, "mh", vh)
        new_vm = import_hd_model_blob(mid, "mm", vm)
        new_vl = import_hd_model_blob(mid, "ml", vl)
        new_vc = import_hd_coll_pair(mid, vc)
        struct.pack_into("<4i", raw_sr, 0, new_vh, new_vm, new_vl, new_vc)
        ni = len(out_sr)
        out_sr.append(bytes(raw_sr))
        sr_key_to_idx[key] = ni
        return ni

    # Build Opl2 template records for each unique S27 signature!
    # Each template entry: (amin3, amax3, rec_hdr48, subs_list[(new_sr, raw64)])
    sig_to_new_gi: Dict[tuple, int] = {}
    new_templates: List[Tuple[Tuple[float, float, float], Tuple[float, float, float], bytes, List[bytes]]] = []

    # 3a. Import all Tier-1 HD-matched templates
    for sig, (mid, old_gi, _nsub, _cd, _sr) in sorted(sig_to_hd.items(), key=lambda kv: -sig_counts[kv[0]]):
        _ns, amin, amax, _hc, rec_hdr, subs = get_hd_opl(mid)["gi_info"][old_gi]
        new_subs = []
        for old_sr, raw64 in subs:
            nsr = import_hd_stage_row(mid, old_sr)
            b64 = bytearray(raw64)
            struct.pack_into("<I", b64, 0, nsr)
            new_subs.append(bytes(b64))
        new_gi = len(new_templates)
        new_templates.append((amin, amax, rec_hdr, new_subs))
        sig_to_new_gi[sig] = new_gi

    # 3b. Import all 8 Tier-1 HD-tiled cliff rails (2x / 4x PC S11 HD rail!)
    for sig, (mid_r, old_gi, offsets_r) in sig_rail_tile.items():
        _ns, amin, amax, _hc, rec_hdr, subs = get_hd_opl(mid_r)["gi_info"][old_gi]
        new_subs = []
        for ox, oy, oz in offsets_r:
            for old_sr, raw64 in subs:
                nsr = import_hd_stage_row(mid_r, old_sr)
                b64 = bytearray(raw64)
                struct.pack_into("<I", b64, 0, nsr)
                tx, ty, tz, tw = struct.unpack_from("<4f", b64, 0x30)
                struct.pack_into("<4f", b64, 0x30, tx + ox, ty + oy, tz + oz, tw)
                new_subs.append(bytes(b64))
        tmin = tuple(min(amin[k] + o[k] for o in offsets_r) for k in range(3))
        tmax = tuple(max(amax[k] + o[k] for o in offsets_r) for k in range(3))
        rh = bytearray(rec_hdr)
        struct.pack_into("<I", rh, 0x24, len(new_subs))
        new_gi = len(new_templates)
        new_templates.append((tmin, tmax, bytes(rh), new_subs))
        sig_to_new_gi[sig] = new_gi

    # 3b2. Upgrade PS2 slot 118 (5 SW forest-grove clusters, shared across 9 PS2 maps
    #      S06/07/09/11/13/15/17/23/26 where PC replaced it with multi-tree HD mt=235 groves)
    #      directly to a 100% native PC S11 4-tree lush HD grove!
    #      Uses S11 sr=217 (vh=342, 18m lush tree), sr=218 (vh=343, 15m lush tree), and
    #      sr=205 (vh=330, 12m lush tree) — ALL full-foliage 3D trunks + stride=48 STD-B0
    #      fine leaf billboards + ModelM + COLK0000 trunk colliders (zero bare trunks,
    #      zero blurry m=236 backdrop walls, 100% _hdmod Plan S1 4K+BC5 compatible!).
    HD_GROVE_SPECS = {
        118: (
            11,
            142,  # clean rec_hdr template from S11 gi=142
            [
                # (s11_sr, ox, oy, oz, dry) aligned to PS2 slot 118's exact 4 trunk bases
                (217, -500.0, 0.0, -500.0, 0.40),
                (218,  500.0, 0.0, -500.0, 2.10),
                (205,  500.0, 0.0,    0.0, -1.20),
                (217,    0.0, 0.0,  500.0, 3.50),
            ],
        ),
    }
    for sig, slots in sig_slots.items():
        if sig in sig_to_new_gi or len(slots) != 1 or slots[0] not in HD_GROVE_SPECS:
            continue
        mid_g, tpl_gi, tree_specs = HD_GROVE_SPECS[slots[0]]
        opl_g = get_hd_opl(mid_g)
        rec_hdr = opl_g["gi_info"][tpl_gi][4]
        new_subs = []
        gmin = [1e9, 1e9, 1e9]
        gmax = [-1e9, -1e9, -1e9]
        for old_sr, ox, oy, oz, dry in tree_specs:
            nsr = import_hd_stage_row(mid_g, old_sr)
            b64 = struct.pack(
                "<IIII 4f 4f 4f",
                nsr, 0, 0, 0,
                1.0, 1.0, 1.0, 0.0,
                0.0, dry, 0.0, 0.0,
                ox, oy, oz, 1.0,
            )
            new_subs.append(b64)
            # Accumulate exact rotated ModelH local AABB into grove template bbox
            vh_g = struct.unpack_from("<i", opl_g["stage_rows"][old_sr], 0)[0]
            mh_b = src_assets[mid_g]["mh"][vh_g]
            p_gm = mh_b.find(b"GM1G")
            bb = struct.unpack_from("<6f", mh_b, p_gm + 20)
            c_d, s_d = math.cos(dry), math.sin(dry)
            for bx in (bb[0], bb[3]):
                for bz in (bb[2], bb[5]):
                    rx = ox + bx * c_d + bz * s_d
                    rz = oz - bx * s_d + bz * c_d
                    gmin[0] = min(gmin[0], rx)
                    gmax[0] = max(gmax[0], rx)
                    gmin[2] = min(gmin[2], rz)
                    gmax[2] = max(gmax[2], rz)
            gmin[1] = min(gmin[1], oy + bb[1])
            gmax[1] = max(gmax[1], oy + bb[4])
        rh = bytearray(rec_hdr)
        struct.pack_into("<I", rh, 0x24, len(new_subs))
        new_gi = len(new_templates)
        new_templates.append((tuple(gmin), tuple(gmax), bytes(rh), new_subs))
        sig_to_new_gi[sig] = new_gi

    # 3c. Convert Tier-3 PS2-Unique Models (village huts, cliffs, shrubs, 2x9 馬防柵, slot 3 colliders)
    ps2_tid_to_g1t: Dict[int, int] = {}
    ps2_tid_uv_bounds: Dict[int, List[float]] = {}

    def get_ps2_tex_g1t_idx(ps2_tid: int, verts: Optional[List[List[float]]] = None) -> Tuple[int, bool]:
        """Encode PS2 #1031 TIM2 texture into PC-native DXT5 (0x08) with true Koei vSAMap split-alpha!
        CRITICAL (#298 STD / #302 STD-B0 / #310 STD ps_2_0 + CE verified):
          vSAMap = (-128/127, 255/128, 0, 255/127):
            - tex.a in [0..128]   -> out_alpha = tex.a / 128.0 (cutout/translucent), spec_mask = 0.0
            - tex.a in [128..255] -> out_alpha = 1.0 (opaque), spec_mask = (tex.a - 128) / 127.0
        DX9 sampling DXT1 (0x06) ALWAYS returns tex.a = 1.0 -> spec_mask = 1.0 (plastic mirror glare!),
        which is why 6,419 / 6,419 (100.00%) of official PC S00..S17 & PS3 S23..S26 Model.g1t textures
        are strictly DXT5 (0x08) with opaque alpha ~130..158 (mean ~138..149).

        P5.3 Bugfix 13 (UV Wrap-Bleed): For alpha-cutout textures whose non-tiling axis stays within
        [-0.05..1.05] and has asymmetric transparent/opaque opposite edges (e.g., grass tips at u=0 vs
        opaque roots at u=1), set DX9 D3DTADDRESS_CLAMP on that axis via GT1G sampler_state_word byte 4
        (b4=0x01 CLAMP U/WRAP V, 0x10 WRAP U/CLAMP V, 0x11 CLAMP U/V — verified via 0x62A160 & 0x627730
        LUT 0x70F494 = [1:WRAP, 3:CLAMP, 2:MIRROR, 4:BORDER]). Prevents crisp white dashed wrap lines!"""
        nonlocal n_ps2_tex_dxt1, n_ps2_tex_dxt5
        rgba = s27_texs[ps2_tid]
        is_alpha = bool((rgba[:, :, 3] < 250).any())

        if verts:
            us = [v[10] for v in verts]
            vs = [v[11] for v in verts]
            if ps2_tid not in ps2_tid_uv_bounds:
                ps2_tid_uv_bounds[ps2_tid] = [min(us), max(us), min(vs), max(vs)]
            else:
                b = ps2_tid_uv_bounds[ps2_tid]
                b[0] = min(b[0], min(us))
                b[1] = max(b[1], max(us))
                b[2] = min(b[2], min(vs))
                b[3] = max(b[3], max(vs))

        def _compute_addr_byte() -> int:
            if not is_alpha or ps2_tid not in ps2_tid_uv_bounds:
                return 0x00
            umin, umax, vmin, vmax = ps2_tid_uv_bounds[ps2_tid]
            col0 = rgba[:, 0, 3].astype(np.float32)
            col1 = rgba[:, -1, 3].astype(np.float32)
            row0 = rgba[0, :, 3].astype(np.float32)
            row1 = rgba[-1, :, 3].astype(np.float32)
            u_asym = (
                abs(float(col0.mean()) - float(col1.mean())) > 10.0
                or (float(col0.max()) < 30.0 and float(col1.max()) > 100.0)
                or (float(col1.max()) < 30.0 and float(col0.max()) > 100.0)
            )
            v_asym = (
                abs(float(row0.mean()) - float(row1.mean())) > 10.0
                or (float(row0.max()) < 30.0 and float(row1.max()) > 100.0)
                or (float(row1.max()) < 30.0 and float(row0.max()) > 100.0)
            )
            clamp_u = u_asym and (umin >= -0.05 and umax <= 1.05)
            clamp_v = v_asym and (vmin >= -0.05 and vmax <= 1.05)
            return (0x10 if clamp_v else 0x00) | (0x01 if clamp_u else 0x00)

        if ps2_tid in ps2_tid_to_g1t:
            idx = ps2_tid_to_g1t[ps2_tid]
            if is_alpha:
                b4 = _compute_addr_byte()
                if out_g1t[idx][4] != b4:
                    out_g1t[idx] = out_g1t[idx][:4] + bytes((b4,)) + out_g1t[idx][5:]
            return idx, is_alpha

        h, w = rgba.shape[:2]
        # Ensure minimum 4x4 for DXT
        if w < 4 or h < 4:
            rgba = np.array(Image.fromarray(rgba, "RGBA").resize((max(4, w), max(4, h)), Image.NEAREST))
            h, w = rgba.shape[:2]
        # Bleed opaque RGB into transparent pixels BEFORE remapping alpha to vSAMap (prevents dark mip fringes)
        rgba_enc = bleed_alpha_rgb(rgba, iters=8) if is_alpha else rgba.copy()
        # Remap standard [0..255] alpha -> Koei vSAMap split-alpha:
        #   - Transparent/cutout pixels (a < 250): exact PS2 half-range [0..124] so vSAMap*255/128 matches PS2 1:1
        #   - Opaque pixels (a >= 250): matte-to-gentle specular [130..156] matching PC S11 Model.g1t (mean ~140)
        a_std = rgba_enc[:, :, 3].astype(np.float32)
        luma = 0.299 * rgba_enc[:, :, 0] + 0.587 * rgba_enc[:, :, 1] + 0.114 * rgba_enc[:, :, 2]
        a_cutout = np.clip(np.rint(a_std * (128.0 / 255.0)), 0.0, 124.0)
        a_opaque = np.clip(np.rint(130.0 + 0.14 * luma), 130.0, 156.0)
        rgba_enc[:, :, 3] = np.where(a_std < 250.0, a_cutout, a_opaque).astype(np.uint8)
        fmt_str, fmt_byte = "DXT5", 0x08
        n_ps2_tex_dxt5 += 1

        # PC GG_KsgCDX9TexContext_UploadTexture2D_R194 (0x62A2C0) assumes every DXT mip has w>=4 and h>=4
        # (sub-4x4 mips mismatch D3D9 LockRect Pitch -> buffer overflow + stream desync!).
        # Match vanilla PC S11 Model.g1t: stop mip chain at min(w, h) == 4 -> mips = max(1, log2(min(w,h)) - 1).
        mips = max(1, int(math.floor(math.log2(min(w, h)))) - 1)
        payload = encode_dxt_fn(rgba_enc, fmt_str, mips, texconv)
        lw = int(round(math.log2(w)))
        lh = int(round(math.log2(h)))
        b4_addr = _compute_addr_byte()
        # GT1G 0500 8B texture header (verified via 0x627360 & 0x62A160 + PC S11 Model.g1t):
        #   b0 = (mips << 4) | 0x00  (low nibble: 0=2D, 1=Cube, 2=3D Volume!)
        #   b1 = fmt_byte            (0x06=DXT1, 0x08=DXT5)
        #   b2 = (lh << 4) | lw
        #   b3 = 0x00
        #   b4..b7 = b4_addr 10 21 00 (sampler_state_word: U/V address mode in b4, LINEAR MAG/MIN, LINEAR MIP;
        #                              preserves _hdmod 16x AF upgrade while clamping non-tiling alpha axes!)
        tex_hdr = bytes((
            ((mips & 0xF) << 4) | 0x00,
            fmt_byte,
            ((lh & 0xF) << 4) | (lw & 0xF),
            0x00,
            b4_addr, 0x10, 0x21, 0x00,
        ))
        blob = tex_hdr + payload
        idx = len(out_g1t)
        out_g1t.append(blob)
        out_g1t_flags.append(2)
        ps2_tid_to_g1t[ps2_tid] = idx
        return idx, is_alpha

    # Clean S11 template models & stage_rows for Tier-3 conversion
    # Verified via PC IDA (0x495030, 0x4962A0, 0x487D00, 0x4B17C0, 0x4B2800, 0x4D9530) + live CE:
    #   - S11 stage_rows[68] (mt=69) was an INVISIBLE collider wall (vh=-1, t0=0, mk=0). Using mt=69
    #     on visible PS2 models gave them t0=0 (grass <2000u near-hide + 5000u cull) and mk=0 (NO shadow!).
    #   - S11 stage_rows[39] (mt=39) was a flat ground pad (t0=5 LargeList, mk=0 NO shadow!).
    #   - Outside +0x00..+0x13 and +0x200..+0x21F, S11 sr[68]/sr[39]/sr[145] are byte-identical clean
    #     960B stage_rows (zero fire/spawn flags). We clone tpl_sr_clean and assign the exact native
    #     PC S11 250-row model_table index per semantic object category!
    tpl_modelh = src_assets[11]["mh"][1]
    tpl_modelc = src_assets[11]["mc"][0]
    tpl_sr_clean = s11_opl["stage_rows"][68]      # clean 960B B_stat stage_row template (no fire/spawn flags)
    tpl_sr_hidden77 = s11_opl["stage_rows"][178]  # mt=218: solid + link=1 (hidden on spawn for Act 77!)
    tpl_rec_hdr_1 = s11_opl["gi_info"][9][4]      # clean 48B record header

    # Native PC S11 model_table indices (all in [0..249], B_stat u[20]=0, u[21]=0):
    #   mt= 69: t0=0, g10=2, g14=2, mk=0, u23=1  (invisible solid cliff collider, vh=-1)
    #   mt= 43: t0=4(20k, grid), g10=2, g14=2, mk=3(shadow), u12=1, u23=1  (PC #1 building/house mt, 1457 insts)
    #   mt=142: t0=6(30k+, large), g10=2, g14=2, mk=3(shadow), u12=0, u23=1 (giant solid landmark cliff, 4 insts)
    #   mt=242: t0=2(10k, grid), g10=2, g14=2, mk=3(shadow), u12=0, u23=1  (PC #1 solid rock/mound mt, 812 insts)
    #   mt=118: t0=4(20k, grid), g10=0, g14=0, mk=3(shadow), u23=1         (huge non-solid cliff, 20k spatial grid)
    #   mt=149: t0=3(15k, grid), g10=0, g14=0, mk=3(shadow), u23=1         (non-solid pines/rocks/barricade, 15k grid)
    #   mt= 66: t0=2(10k, grid), u3=1, g10=0, g14=0, mk=0                  (flat 38u ground mat under straw mound)
    PS2_VILLAGE_HOUSE_SLOTS = {54, 55, 56, 57, 58}
    PS2_GIANT_SOLID_CLIFF_SLOTS = {37, 38}
    PS2_HUGE_NONSOLID_CLIFF_SLOTS = {39, 40}
    PS2_FLAT_GROUND_MAT_SLOTS = {127}
    # Skip coarse vertex-clustering ModelL on:
    #   - double-sided pine cards (slot 46: clustering collapses front+back faces)
    #   - 5 village houses (slots 54..58: already 90..446 tris in ModelH; clustering loses 10-13% wall/roof area
    #     and degrades 0x4962A0 shadow silhouettes which pick ModelL when present!)
    #   - 2 giant solid cliffs (slots 37, 38: already 74..76 tris in ModelH; clustering shrinks Y by 69..118.5u!)
    PS2_NO_CLUSTER_LOD_SLOTS = {46} | PS2_VILLAGE_HOUSE_SLOTS | PS2_GIANT_SOLID_CLIFF_SLOTS

    ps2_slot_to_sr: Dict[Tuple[int, bool], int] = {}  # (slot_idx, is_hidden_barricade) -> new_sr
    n_ps2_unique_models = 0
    n_ps2_unique_lods = 0
    n_ps2_unique_colls = 0

    def convert_ps2_slot_to_sr(slot_idx: int, is_hidden_barricade: bool = False) -> Optional[int]:
        nonlocal n_ps2_unique_models, n_ps2_unique_lods, n_ps2_unique_colls
        key = (slot_idx, is_hidden_barricade)
        if key in ps2_slot_to_sr:
            return ps2_slot_to_sr[key]

        raw_subs = decode_ps2_slot_mesh(s27["s3"], slot_idx)
        h_off = slot_hull_off.get(slot_idx, 0x80000000)
        # Slot 125 is the hidden lying-down wooden barricade tucked inside slot 126's
        # smooth walkable straw-mound ramp (prop_type=7701); omit slot 125's internal
        # vertical side walls so players/horses traverse the camouflaged mound smoothly
        # before ACT[9] deploys slot 138 (which keeps its full solid blocking COLK).
        has_hull = (h_off in s27_hulls) and (slot_idx != 125)

        if not raw_subs and not has_hull:
            return None

        vh_idx = -1
        vl_idx = -1
        vc_idx = -1

        if raw_subs:
            # PS2 GS renders open thin vegetation cross-cards double-sided (no backface culling),
            # whereas PC DX9 B_stat/C_stat always uses D3DRS_CULLMODE = D3DCULL_CW.
            # Emit reversed-winding back-face triangles with softly upward-biased foliage normals
            # for remaining open vegetation cross-card slots (46=mountain pines/trees; slots 108/128
            # are now upgraded directly to native PC STD-B1 + SM-B1c models via PC_VEG_SWAP_SPECS)
            # so they never vanish from behind and stay evenly lit from all 360 degrees.
            DOUBLE_SIDED_VEG_SLOTS = {46}
            is_dbl_veg = slot_idx in DOUBLE_SIDED_VEG_SLOTS
            gm_subs = []
            for mat_id, _blend, _lit, verts, tris in raw_subs:
                if not verts or not tris:
                    continue
                ps2_tid = mat_to_tex[mat_id]
                g1t_idx, is_alpha = get_ps2_tex_g1t_idx(ps2_tid, verts=verts)
                if is_dbl_veg and is_alpha:
                    front_v = []
                    back_v = []
                    for v in verts:
                        nx, ny, nz = v[3], v[4], v[5]
                        # Soft upward bias (0.55*n + 0.45*+Y) prevents dark flat backfaces on thin leaves
                        fnx, fny, fnz = 0.55 * nx, 0.55 * ny + 0.45, 0.55 * nz
                        fl = math.sqrt(fnx * fnx + fny * fny + fnz * fnz)
                        if fl > 1e-6:
                            fnx, fny, fnz = fnx / fl, fny / fl, fnz / fl
                        bnx, bny, bnz = -0.55 * nx, -0.55 * ny + 0.45, -0.55 * nz
                        bl = math.sqrt(bnx * bnx + bny * bny + bnz * bnz)
                        if bl > 1e-6:
                            bnx, bny, bnz = bnx / bl, bny / bl, bnz / bl
                        else:
                            bnx, bny, bnz = 0.0, 1.0, 0.0
                        front_v.append([v[0], v[1], v[2], fnx, fny, fnz, v[6], v[7], v[8], v[9], v[10], v[11]])
                        back_v.append([v[0], v[1], v[2], bnx, bny, bnz, v[6], v[7], v[8], v[9], v[10], v[11]])
                    base_b = len(front_v)
                    dbl_verts = front_v + back_v
                    dbl_tris = list(tris) + [(base_b + i0, base_b + i2, base_b + i1) for (i0, i1, i2) in tris]
                    gm_subs.append((g1t_idx, is_alpha, dbl_verts, dbl_tris))
                else:
                    gm_subs.append((g1t_idx, is_alpha, verts, tris))

            if gm_subs:
                mh_blob = build_pc_gm1g_model(tpl_modelh, gm_subs)
                vh_idx = len(out_mh)
                out_mh.append(mh_blob)
                n_ps2_unique_models += 1
                # Skip coarse vertex-clustering LOD on double-sided veg cards, village houses,
                # and ultra-low-poly solid cliffs so 0x4962A0 casts watertight 1:1 ModelH shadows!
                lod_subs = None if (slot_idx in PS2_NO_CLUSTER_LOD_SLOTS) else simplify_submeshes_lod(gm_subs)
                if lod_subs is not None:
                    ml_blob = build_pc_gm1g_model(tpl_modelh, lod_subs)
                    vl_idx = len(out_ml)
                    out_ml.append(ml_blob)
                    n_ps2_unique_lods += 1

        if has_hull:
            planes_n3, pts_3 = s27_hulls[h_off]
            colk_sub, mc_blob = build_colk_subbody_and_modelc(planes_n3, pts_3, tpl_modelc)
            vc_idx = len(out_coll)
            out_coll.append(colk_sub)
            out_mc.append(mc_blob)
            n_ps2_unique_colls += 1

        if is_hidden_barricade:
            sr_buf = bytearray(tpl_sr_hidden77)
            struct.pack_into("<4i", sr_buf, 0, vh_idx, -1, vl_idx, vc_idx)
        else:
            sr_buf = bytearray(tpl_sr_clean)
            if vh_idx == -1:
                mt_idx = 69   # Invisible solid cliff collider (slot 3)
            elif vc_idx != -1:
                if slot_idx in PS2_VILLAGE_HOUSE_SLOTS:
                    mt_idx = 43   # Solid village house (t0=4 20k grid, mk=3 shadow, u12=1, u23=1)
                elif slot_idx in PS2_GIANT_SOLID_CLIFF_SLOTS:
                    mt_idx = 142  # Giant 35m solid cliff (t0=6 30k+, mk=3 shadow, u23=1)
                else:
                    mt_idx = 242  # Solid rock / walkable straw mound (t0=2 10k grid, mk=3 shadow, u23=1)
            else:
                if slot_idx in PS2_HUGE_NONSOLID_CLIFF_SLOTS:
                    mt_idx = 118  # Huge 31..57m non-solid cliff (t0=4 20k grid, mk=3 shadow, u23=1)
                elif slot_idx in PS2_FLAT_GROUND_MAT_SLOTS:
                    mt_idx = 66   # Flat 38u straw-mound base mat (t0=2 10k grid, mk=0)
                else:
                    mt_idx = 149  # Non-solid tall pines / rock terraces / lying barricade (t0=3 15k grid, mk=3 shadow)
            struct.pack_into("<4iI", sr_buf, 0, vh_idx, -1, vl_idx, vc_idx, mt_idx)
        # Update local bbox (+0x200 min, +0x210 max)
        bb = s27["slot_bbox_pc"][slot_idx]
        if not raw_subs and h_off in s27["hull_bb"]:
            bb = s27["hull_bb"][h_off]
        struct.pack_into("<4f", sr_buf, 0x200, bb[0][0], bb[0][1], bb[0][2], 1.0)
        struct.pack_into("<4f", sr_buf, 0x210, bb[1][0], bb[1][1], bb[1][2], 1.0)

        nsr = len(out_sr)
        out_sr.append(bytes(sr_buf))
        ps2_slot_to_sr[key] = nsr
        return nsr

    # Convert all remaining placed S27 signatures (except SKIP_SLOTS_FIRST); deterministic tie-break on sig!
    for sig in sorted(set(sig_counts.keys()) - set(sig_to_new_gi.keys()), key=lambda s: (-sig_counts[s], s)):
        slots = sig_slots[sig]
        if slots[0] in SKIP_SLOTS_FIRST:
            continue
        b36_lo = sig[0]
        is_hidden_barricade = (b36_lo == 25 and slots == [138])
        new_subs = []
        # Find representative block to get exact relative sub-instance offsets
        rep_blk = next(b for b in s27_blocks if b[2] == sig)
        x0, y0, z0, ry0 = rep_blk[3][0][:4]
        c0, s0 = math.cos(-ry0), math.sin(-ry0)
        for ins in rep_blk[3]:
            nsr = convert_ps2_slot_to_sr(ins[5], is_hidden_barricade=is_hidden_barricade)
            if nsr is None:
                continue
            dx, dy, dz = ins[0] - x0, ins[1] - y0, ins[2] - z0
            lx = dx * c0 - dz * s0
            lz = dx * s0 + dz * c0
            dry = (ins[3] - ry0 + math.pi) % (2 * math.pi) - math.pi
            b64 = struct.pack(
                "<II II 4f 4f 4f",
                nsr, 0, 0, 0,
                1.0, 1.0, 1.0, 0.0,
                0.0, dry, 0.0, 0.0,
                lx, dy, lz, 1.0,
            )
            new_subs.append(b64)
        if not new_subs:
            continue
        rh = bytearray(tpl_rec_hdr_1)
        struct.pack_into("<I", rh, 0x24, len(new_subs))
        amin, amax = sig_lbb[sig]
        new_gi = len(new_templates)
        new_templates.append((amin, amax, bytes(rh), new_subs))
        sig_to_new_gi[sig] = new_gi

    # ------------------------------------------------------------------
    # 3c2. Import PC S11 Base Garrison Spawn Marker Template (gi=51 / sr=81)
    #      for PS2 slot 124 (20 invisible base troop spawn point markers)!
    # ------------------------------------------------------------------
    # Verified via CE live memory + PC IDA (0x4C2320 RG_Base_RegisterGateObject_R234
    # -> 0x4C22B0 RG_COpl_GetStageRowField1C_i16_R213 -> 0x425D90 BuildGeometryAndSpawns)
    # + PS2 eeMemory.bin (街亭之战_魏军/蜀军):
    #   - PC S11 gi=51 (sr=81: vh/vm/vl=-1, vc=73 dummy underground quad, mt=75, +0x1C=1)
    #     is registered into CStageBaseManager[base_id].+48..+64 (n_spawn_objs at +68).
    #   - For type=3 main camps (B[0] 魏軍本陣, B[3] 街亭中央陣地, B[11] 蜀軍本陣), these
    #     markers are the ONLY source of kind=1 (tpl=366 Base Guard Captain + infantry)
    #     garrison spawns! Without them, main camps only spawn 3 tower archer squads
    #     (kind=2), never reinforce ground troops, and their capture count stays frozen
    #     at 120 after defeating Ma Su / Sima Yi.
    sig_base_spawn = next((s for s, sl in sig_slots.items() if sl == [124]), None)
    assert sig_base_spawn is not None, "PS2 #1059 missing slot 124 base spawn markers!"
    _ns_sp, amin_sp, amax_sp, _hc_sp, rec_hdr_sp, subs_sp = s11_opl["gi_info"][51]
    assert len(subs_sp) == 1 and struct.unpack_from("<h", s11_opl["stage_rows"][subs_sp[0][0]], 0x1C)[0] == 1
    new_subs_sp = []
    for old_sr_sp, raw64_sp in subs_sp:
        nsr_sp = import_hd_stage_row(11, old_sr_sp)
        b64_sp = bytearray(raw64_sp)
        struct.pack_into("<I", b64_sp, 0, nsr_sp)
        new_subs_sp.append(bytes(b64_sp))
    gi_base_spawn = len(new_templates)
    new_templates.append((amin_sp, amax_sp, rec_hdr_sp, new_subs_sp))
    sig_to_new_gi[sig_base_spawn] = gi_base_spawn

    # ------------------------------------------------------------------
    # 3c3. Import PC S11 Player-Only Edge Entry-Gate Barrier Template
    #      (gi=157 / sr=235 / Coll[179] / mt=240) for PS2 #1059 sec[9]!
    # ------------------------------------------------------------------
    # P5.3 Bugfix 19: Verified via PC IDA (0x4B1B10 -> 0x4D8FA0 -> 0x4E1200 -> 0x75D5C8)
    # + PS2 SLAJ_350.07 (0x1747B0 -> 0x177370 -> 0x179290 on #1059 sec[9]):
    #   - PS2 stores player-only invisible keepout segments in #1059 sec[9] (22 total:
    #     12 internal base backwalls + 10 battlefield-edge reinforcement entry gaps).
    #   - PC represents them as invisible COLK0000 vertical quads on mt[240] (u38=1,
    #     coll14=2): AI units (vf66==0) pass freely, while players (vf66==1) are blocked
    #     and 0x4E1200 triggers the native floating "No Entry" HUD icon (0x75D5C8)!
    #   - Importing PC S11 gi=157 (sr=235: vh/vm/vl=-1, vc=179 [-500..500, -100..2000, 0]
    #     normal (0,0,+1), mt=240) verbatim keeps 0 runtime hooks, 0 GPU overhead, and
    #     100% native PC collision + HUD icon behavior!
    _ns_eb, amin_eb, amax_eb, _hc_eb, rec_hdr_eb, subs_eb = s11_opl["gi_info"][157]
    assert len(subs_eb) == 1
    eb_sr0 = subs_eb[0][0]
    eb_vh, eb_vm, eb_vl, eb_vc, eb_mt = struct.unpack_from("<4iI", s11_opl["stage_rows"][eb_sr0], 0)
    assert eb_vh == -1 and eb_vm == -1 and eb_vl == -1 and eb_vc >= 0 and eb_mt == 240, (
        f"Unexpected PC S11 gi=157 sr={eb_sr0}: vh={eb_vh} vm={eb_vm} vl={eb_vl} vc={eb_vc} mt={eb_mt}"
    )
    assert struct.unpack_from("<I", s11_opl["mt_bytes"], eb_mt * 100 + 0x38)[0] == 1
    new_subs_eb = []
    for old_sr_eb, raw64_eb in subs_eb:
        nsr_eb = import_hd_stage_row(11, old_sr_eb)
        b64_eb = bytearray(raw64_eb)
        struct.pack_into("<I", b64_eb, 0, nsr_eb)
        new_subs_eb.append(bytes(b64_eb))
    gi_edge_barrier = len(new_templates)
    new_templates.append((amin_eb, amax_eb, rec_hdr_eb, new_subs_eb))

    # ------------------------------------------------------------------
    # 3d. Import Mandatory System Debris stage_rows (mt = 2, 12..19) &
    #     Rebuild/Remap aux_idx_bytes (p_stage_row_aux_index) Cleanly!
    # ------------------------------------------------------------------
    # Verified via crash dump SM5_hd_laa.exe.10652.dmp @ 0x004BBF03 + IDA:
    #   - 0x4BB9D0 (called from 0x4FB693 on arrow/fire-arrow/boulder impact &
    #     0x4D3D29..0x4D5319 on siege destruction) searches p_stage_rows[] for
    #     n_model_row_index in {12..19}; missing mt leaves nOplIndex=0x7FFFFFFF
    #     and crashes 0x4BBED0 @ 0x004BBF03 (null deref +0x10)!
    #   - 0x4BBBF0 scans p_stage_row_aux_index ({sr_key, cnt, modelH_idx[cnt]})
    #     up to n_stage_row_aux_count entries, and 0x496A70 indexes ModelH[modelH_idx]
    #     directly. Copying S11's raw aux_idx_bytes verbatim leaves OOB ModelH indices!
    MANDATORY_SYSTEM_MTS = (2, 12, 13, 14, 15, 16, 17, 18, 19)
    existing_mts = {struct.unpack_from("<I", sr, 16)[0] for sr in out_sr}
    for old_sr_i, sr_bytes in enumerate(s11_opl["stage_rows"]):
        mt_val = struct.unpack_from("<I", sr_bytes, 16)[0]
        if mt_val in MANDATORY_SYSTEM_MTS and mt_val not in existing_mts:
            import_hd_stage_row(11, old_sr_i)
            existing_mts.add(mt_val)
    missing_sys_mts = [m for m in MANDATORY_SYSTEM_MTS if m not in existing_mts]
    assert not missing_sys_mts, f"Missing mandatory system stage_rows mt={missing_sys_mts}"

    # Parse aux_idx_bytes from all used source HD maps and remap every imported stage_row!
    src_aux_by_map: Dict[int, Dict[int, List[int]]] = {}
    for mid in used_hd_maps:
        opl_m = get_hd_opl(mid)
        ab = opl_m["aux_idx_bytes"]
        mp_aux: Dict[int, List[int]] = {}
        p_a = 0
        while p_a + 8 <= len(ab):
            sr_k, p_cnt = struct.unpack_from("<II", ab, p_a)
            p_a += 8
            if p_a + 4 * p_cnt > len(ab):
                break
            mp_aux[sr_k] = list(struct.unpack_from(f"<{p_cnt}I", ab, p_a))
            p_a += 4 * p_cnt
        src_aux_by_map[mid] = mp_aux

    s27_aux_entries: List[Tuple[int, List[int]]] = []
    seen_aux_new_sr: set = set()
    for (mid, old_sr), new_sr in sorted(sr_key_to_idx.items(), key=lambda kv: kv[1]):
        if new_sr in seen_aux_new_sr:
            continue
        old_pieces = src_aux_by_map.get(mid, {}).get(old_sr)
        if not old_pieces:
            continue
        new_pieces = [import_hd_model_blob(mid, "mh", old_mh) for old_mh in old_pieces]
        assert all(0 <= mhi < len(out_mh) for mhi in new_pieces)
        s27_aux_entries.append((new_sr, new_pieces))
        seen_aux_new_sr.add(new_sr)

    # Supply jars strictly follow PS2 Special S27 (5x k=20 -> mid=140 Chicken Leg +200 HP; 0x k=21 Huatuo Balm).
    s27_aux_bytes = bytearray()
    for sr_k, pieces in s27_aux_entries:
        s27_aux_bytes.extend(struct.pack("<II", sr_k, len(pieces)))
        s27_aux_bytes.extend(struct.pack(f"<{len(pieces)}I", *pieces))
    s27_n_aux = len(s27_aux_entries)  # Exact entry count for 0x4BBBF0 loop bound (never walks into model_table!)
    s27_n_aux_idx = len(s27_aux_bytes) // 4

    # ------------------------------------------------------------------
    # 4. Build rows48_b (with 13-Base prop_type & Ground-Snap Calibration!)
    # ------------------------------------------------------------------
    base_boxes = _build_base_boxes_from_p51(bases)
    gate_seq_per_base: Counter = Counter()
    tower_seq_per_base: Counter = Counter()
    prop_type_counts: Counter = Counter()
    base11_props: Counter = Counter()

    def nearest_base(x: float, z: float, max_margin: float) -> int:
        best_b = -1
        best_d = 1e9
        for b, (x0, x1, z0, z1, _cx, _cz) in base_boxes.items():
            dx = max(x0 - x, 0.0, x - x1)
            dz = max(z0 - z, 0.0, z - z1)
            d = math.hypot(dx, dz)
            if d < best_d:
                best_d = d
                best_b = b
        return best_b if best_d <= max_margin else -1

    rows48_b: List[Tuple[float, float, float, float, int, int]] = []
    gi_use_counts: Counter = Counter()
    base_spawn_per_base: Counter = Counter()
    snap_diffs: List[float] = []
    n_snapped = 0
    outliers: List[Tuple[int, int, float, float, float, float]] = []

    for b36, _b40, sig, insts, _lbb in s27_blocks:
        if sig not in sig_to_new_gi:
            continue
        gi = sig_to_new_gi[sig]
        b36_lo = b36 & 0x7FFFFFFF
        slots = sig_slots[sig]
        x, y, z, ry = insts[0][:4]

        # Ground-snap audit against bilinear P5.1 stage27.sdf
        h_sdf = _sample_sdf_bilinear(y_321, x, z)
        dy_sdf = y - h_sdf
        snap_diffs.append(abs(dy_sdf))
        # Large cliff rocks/bridges/hanging structures legitimately differ from SDF;
        # small ground props sitting on repaired void holes (abs(dy_sdf) > 120) snap cleanly
        # ONLY if their PS2 raw vertex was inside a repaired void pit!
        ix_161 = max(0, min(160, int(round(x / 500.0))))
        iz_161 = max(0, min(160, int(round(z / 500.0))))
        if abs(dy_sdf) > 250.0 and terrain["vis_161"][iz_161, ix_161] != 0 and b36_lo in (5, 13, 20, 25, 29, 100):
            y = h_sdf
            n_snapped += 1
        elif abs(dy_sdf) > 800.0:
            outliers.append((b36_lo, slots[0], x, z, y, h_sdf))

        # Assign PC prop_type (+0x20)!
        pt = -1
        if b36_lo == 0 and slots == [124]:
            # 20 PS2 Base Garrison Troop Spawn Markers (PC S11 gi=51 / sr=81 v1C=1, mt=75)
            # -> base_id * 100 + 0 (registered by 0x4C2320 into CStageBaseManager[bid].+48..+64)
            bid = nearest_base(x, z, 2500.0)
            if bid >= 0:
                pt = bid * 100 + 0
                base_spawn_per_base[bid] += 1
        elif b36_lo == 6:  # 18 Base Gates -> base_id * 100 + (1, 2, 3...)
            bid = nearest_base(x, z, 3000.0)
            if bid >= 0:
                gate_seq_per_base[bid] += 1
                pt = bid * 100 + gate_seq_per_base[bid]
        elif b36_lo == 13:  # 44 Archer Watchtowers -> base_id * 100 + 0
            bid = nearest_base(x, z, 2200.0)
            if bid >= 0:
                pt = bid * 100 + 0
        elif b36_lo == 4 or (b36_lo == 0 and slots == [21, 22, 23, 24]):
            # 13 HQ towers + 27 ladder wall towers -> base_id * 100 + {6, 7, 8}
            bid = nearest_base(x, z, 2500.0)
            if bid >= 0:
                seq = tower_seq_per_base[bid]
                tower_seq_per_base[bid] += 1
                pt = bid * 100 + (6 + (seq % 3))
        elif b36_lo == 5:  # 6 Base structures -> base_id * 100 + 10
            bid = nearest_base(x, z, 2500.0)
            if bid >= 0:
                pt = bid * 100 + 10
        elif b36_lo == 100:  # 295 Base walls / tents / banners / palisades
            bid = nearest_base(x, z, 2500.0)
            if bid >= 0:
                if slots == [26]:
                    pt = bid * 100 + 5
                else:
                    pt = bid * 100 + 10
        elif b36_lo == 25:  # 2x9 Central 馬防柵!
            if slots == [138]:
                pt = 7700  # Active standing spiked barricade (hidden on spawn, shown by ACT[9])
            else:
                pt = 7701  # Initial camouflaged straw mound (shown on spawn, hidden by ACT[9])

        rows48_b.append((x, y, z, ry, pt, gi))
        gi_use_counts[gi] += 1
        prop_type_counts[pt if pt < 0 or pt >= 7000 else (pt % 100)] += 1
        if 1100 <= pt < 1200:
            base11_props[pt] += 1

    # Repair Koei's original PS2 #1059 omission on B[4] (中央北據點, type=2, center 37500,29500):
    # PS2 #1059 placed 20 slot-124 markers in total, with (42500,13000) physically inside B[1]
    # (erroneously bound to B[4] on PS2) and 4 markers inside B[3], leaving B[4] with 0 local
    # kind=1 markers. Adding 1 marker inside B[4]'s open courtyard (37500, 28000; 1500u north of
    # the flag tower, clear of all walls/gates) gives all 13/13 bases valid local kind=1/2 spawns!
    if base_spawn_per_base[4] == 0:
        bx4, bz4 = 37500.0, 28000.0
        by4 = _sample_sdf_bilinear(y_321, bx4, bz4)
        rows48_b.append((bx4, by4, bz4, 0.0, 400, gi_base_spawn))
        gi_use_counts[gi_base_spawn] += 1
        prop_type_counts[0] += 1
        base_spawn_per_base[4] += 1

    for bid_chk in range(13):
        c_sp = base_spawn_per_base[bid_chk]
        assert 1 <= c_sp <= 5, f"S27 base[{bid_chk}] has invalid spawn marker count {c_sp} (expected 1..5)"

    # ------------------------------------------------------------------
    # 4b. Place Player-Only Edge Entry-Gate Barriers from PS2 #1059 sec[9]
    # ------------------------------------------------------------------
    # Collect world-space centers of the 12 already-placed internal base mt[240]
    # backwalls (gi=38 regular bases + gi=67 main camps) so we never duplicate them.
    base_240_centers: List[Tuple[float, float]] = []
    for x, _y, z, ry, _pt, gi in rows48_b:
        _amin, _amax, _rh, subs = new_templates[gi]
        if len(subs) <= 1:
            continue
        c_r, s_r = math.cos(ry), math.sin(ry)
        for b64 in subs:
            sr_i = struct.unpack_from("<I", b64, 0)[0]
            _vh, _vm, _vl, vc, mt_idx = struct.unpack_from("<4iI", out_sr[sr_i], 0)
            if mt_idx != 240 or vc < 0:
                continue
            sb_c = out_coll[vc]
            off_bb = struct.unpack_from("<I", sb_c, 16)[0]
            c_max = struct.unpack_from("<3f", sb_c, off_bb)
            c_min = struct.unpack_from("<3f", sb_c, off_bb + 16)
            _rx, dry, _rz = struct.unpack_from("<3f", b64, 32)
            tx, _ty, tz = struct.unpack_from("<3f", b64, 48)
            c_l, s_l = math.cos(dry), math.sin(dry)
            cx_l = 0.5 * (c_min[0] + c_max[0])
            cz_l = 0.5 * (c_min[2] + c_max[2])
            lx = tx + cx_l * c_l + cz_l * s_l
            lz = tz - cx_l * s_l + cz_l * c_l
            wx = x + lx * c_r + lz * s_r
            wz = z - lx * s_r + lz * c_r
            base_240_centers.append((wx, wz))

    n_sec9_base_matched = 0
    n_sec9_edge_segs = 0
    n_edge_barriers_placed = 0
    for (p0x, p0z), (p1x, p1z) in s27["sec9_segments"]:
        mx = 0.5 * (p0x + p1x)
        mz = 0.5 * (p0z + p1z)
        if base_240_centers and min(math.hypot(bx - mx, bz - mz) for bx, bz in base_240_centers) < 50.0:
            n_sec9_base_matched += 1
            continue
        n_sec9_edge_segs += 1
        seg_len = math.hypot(p1x - p0x, p1z - p0z)
        # Exact PS2 sec[9] -> PC gi[157] orientation (12/12 verified on PC S00 & S11):
        # local +Z normal (0,0,+1) faces inward into the playable battlefield!
        ry_pc = math.atan2(p1z - p0z, p0x - p1x)
        if seg_len <= 1050.0:
            centers = [(mx, mz)]
        else:
            # Wide gap (e.g. NW river-mouth 1500u gap at X=11000, Z=12000..13500):
            # tile overlapping 1000u S11 Coll[179] quads end-to-end with 0 seam!
            n_tiles = max(2, int(math.ceil(seg_len / 1000.0)))
            ux = (p1x - p0x) / seg_len
            uz = (p1z - p0z) / seg_len
            span = seg_len - 1000.0
            centers = [
                (p0x + ux * (500.0 + span * k / (n_tiles - 1)),
                 p0z + uz * (500.0 + span * k / (n_tiles - 1)))
                for k in range(n_tiles)
            ]
        for bx, bz in centers:
            by = _sample_sdf_bilinear(y_321, bx, bz)
            rows48_b.append((bx, by, bz, ry_pc, -1, gi_edge_barrier))
            gi_use_counts[gi_edge_barrier] += 1
            prop_type_counts[-1] += 1
            n_edge_barriers_placed += 1

    assert n_sec9_base_matched == 12, (
        f"Expected 12/22 PS2 #1059 sec[9] segments matched to existing base mt[240] walls, got {n_sec9_base_matched}"
    )
    assert n_sec9_edge_segs == 10 and n_edge_barriers_placed == 11, (
        f"Expected 10 S27 edge-gate segments (11 placed quads), got {n_sec9_edge_segs} segs / {n_edge_barriers_placed} quads"
    )

    # Verify base[11] (Shu Main Camp on hilltop) has burnable buildings with a_opl_type < 12!
    base11_fire_anchor_objs = 0
    for x, y, z, ry, pt, gi in rows48_b:
        if 1100 <= pt < 1200:
            _, _, _, subs = new_templates[gi]
            for b64 in subs:
                sr_i = struct.unpack_from("<I", b64, 0)[0]
                sr_bytes = out_sr[sr_i]
                n_opl_val = struct.unpack_from("<H", sr_bytes, 0x1A)[0]
                types = struct.unpack_from("<16I", sr_bytes, 0x380)
                if n_opl_val > 0 and any(t < 12 for t in types[:n_opl_val]):
                    base11_fire_anchor_objs += 1

    # ------------------------------------------------------------------
    # 5. Pack S27-Opl2.bin (exact PC RG_COpl_ParseResource_R193 layout!)
    # ------------------------------------------------------------------
    n_a = len(new_templates)
    n_b = len(rows48_b)
    n_off = n_a

    # Build record area & offset table
    rec_area = bytearray()
    rec_offs: List[int] = []
    for _amin, _amax, rec_hdr, subs in new_templates:
        rec_offs.append(len(rec_area))
        rec_area.extend(rec_hdr)
        for b64 in subs:
            rec_area.extend(b64)
    # Pad offset table to 16B alignment (matches PC S11!)
    off_tbl_raw = struct.pack(f"<{n_off}I", *rec_offs)
    off_tbl_pad = (-len(off_tbl_raw)) & 15
    off_tbl_bytes = off_tbl_raw + (b"\x00" * off_tbl_pad)

    opl2 = bytearray()
    # 32B header (placeholder total_size at +8)
    opl2.extend(struct.pack("<4sIIIIIII", b"MDL ", 0, 0, 0, n_a, 0, 0, 0))
    # rows48_a: n_a * 48B (min3,0 | max3,0 | gi, count, 0, 0)
    for gi, (amin, amax, _rh, _subs) in enumerate(new_templates):
        opl2.extend(
            struct.pack(
                "<4f 4f IIII",
                amin[0], amin[1], amin[2], 0.0,
                amax[0], amax[1], amax[2], 0.0,
                gi, gi_use_counts[gi], 0, 0,
            )
        )
    # rows48_b header (16B) + data (n_b * 48B)
    opl2.extend(struct.pack("<IIII", n_b, 0, 0, 0))
    for x, y, z, ry, pt, gi in rows48_b:
        opl2.extend(
            struct.pack(
                "<4f 4f iIII",
                x, y, z, 1.0,
                0.0, ry, 0.0, 0.0,
                pt, gi, 0, 0,
            )
        )
    # offset table header (16B) + table + record area
    opl2.extend(struct.pack("<IIII", n_off, len(off_tbl_bytes), len(rec_area), 0))
    opl2.extend(off_tbl_bytes)
    opl2.extend(rec_area)
    # stage_row header (16B) + n_sr * 960B
    opl2.extend(struct.pack("<IIII", len(out_sr), 0, 0, 0))
    for sr_b in out_sr:
        assert len(sr_b) == 960
        opl2.extend(sr_b)
    # Remapped aux debris table + PC S11 model_table
    opl2.extend(struct.pack("<II", s27_n_aux, s27_n_aux_idx))
    opl2.extend(s27_aux_bytes)
    opl2.extend(struct.pack("<I", s11_opl["n_mt"]))
    opl2.extend(s11_opl["mt_bytes"])
    # Patch header +8 (size of rows48_a + rows48_b + offsets + records, matching PC S11!)
    # Note: RG_COpl_ParseResource_R193 ignores +8, write len(opl2) cleanly
    struct.pack_into("<I", opl2, 8, len(opl2))

    # Pack KLDM0060 & GT1G 0500 & COLK0000 containers!
    assert len(out_mc) == len(out_coll), f"ModelC ({len(out_mc)}) != Coll ({len(out_coll)})"
    s27_mh = _pack_kldm(src_assets[11]["mh_hdr"], out_mh)
    s27_mm = _pack_kldm(src_assets[11]["mm_hdr"], out_mm)
    s27_ml = _pack_kldm(src_assets[11]["ml_hdr"], out_ml)
    s27_mc = _pack_kldm(src_assets[11]["mc_hdr"], out_mc)
    s27_g1t = _pack_g1t_pc(out_g1t_flags, out_g1t)
    s27_coll = _pack_colk(out_coll)

    # ------------------------------------------------------------------
    # 5b. Compute Exact Per-Sub-Object COLK-Aware BurnedCell Bitmask:
    #     - bit 1 (0x02): vertical walkable floor/stair/bridge/ramp height query
    #                     (RG_Stage_QueryGroundHeightAndNormal_R168 @ 0x4D9530 -> 0x4B13C0)
    #     - bit 2 (0x04): horizontal wall movement collision & raycast
    #                     (RG_Terrain_FindCellHit_S225 @ 0x4B1B10 / 0x4861C0 / 0x485F84)
    #     - bit 4 (0x10): destructible prop melee/projectile hit-raycast gate (P5.3 Bugfix 12)
    #                     (RG_Grid_TraceAttackSegment_R264 @ 0x4852C0 -> RG_Cell_BitTestPair_R215(..., 4)
    #                      -> RG_Grid_RasterizeLine_R264(..., 625.0f) -> RG_StageObjGrid_FindPropOnSegment_R264 @ 0x4B2DC0;
    #                      requires mt+0x14 != 0 && mt+0x2C != 0)
    #     - bit 6 (0x40): overhead ceiling height check
    #                     (RG_MoveCollision_CheckCeilingHeight_S176 @ 0x4D90AC)
    #     Note: bit 1 MUST be set for ALL walkable COLK sub-objects regardless of
    #     prop_type (stairs gi=59, ramparts gi=30, bridges gi=49/60, ramps gi=58 all have pt=-1!).
    # ------------------------------------------------------------------
    colk_meta: List[Tuple[Tuple[float, float, float], Tuple[float, float, float], bool, bool]] = []
    for sb in out_coll:
        _nv, _ns, n_pl, _nip, off_bb, _ov, _oi, off_pl = struct.unpack_from("<8I", sb, 0)
        c_max = struct.unpack_from("<3f", sb, off_bb)
        c_min = struct.unpack_from("<3f", sb, off_bb + 16)
        has_up = False
        has_dn = False
        for k in range(n_pl):
            ny = struct.unpack_from("<f", sb, off_pl + k * 16 + 4)[0]
            if ny > 0.30:
                has_up = True
            elif ny < -0.30:
                has_dn = True
        colk_meta.append((c_min, c_max, has_up, has_dn))

    prop_coll_mask = np.zeros((320, 320), dtype=np.uint8)
    mt_bytes_s11 = s11_opl["mt_bytes"]
    for x, _y, z, ry, pt, gi in rows48_b:
        _amin, _amax, _rh, subs = new_templates[gi]
        c_r, s_r = math.cos(ry), math.sin(ry)
        is_base_gate = (0 <= pt < 7000) and (1 <= (pt % 100) <= 4)
        for b64 in subs:
            sr_i = struct.unpack_from("<I", b64, 0)[0]
            _vh, _vm, _vl, vc, mt_idx = struct.unpack_from("<4iI", out_sr[sr_i], 0)
            if vc < 0:
                continue
            mt_coll_mode = struct.unpack_from("<I", mt_bytes_s11, mt_idx * 100 + 0x14)[0]
            if mt_coll_mode == 0:
                continue
            mt_destr_cat = struct.unpack_from("<I", mt_bytes_s11, mt_idx * 100 + 0x2C)[0]
            c_min, c_max, has_up, has_dn = colk_meta[vc]
            _rx, dry, _rz = struct.unpack_from("<3f", b64, 32)
            tx, _ty, tz = struct.unpack_from("<3f", b64, 48)
            c_l, s_l = math.cos(dry), math.sin(dry)
            corners = [
                (c_min[0], c_min[2]), (c_max[0], c_min[2]),
                (c_min[0], c_max[2]), (c_max[0], c_max[2]),
            ]
            wxs = []
            wzs = []
            for cx, cz in corners:
                lx = tx + cx * c_l + cz * s_l
                lz = tz - cx * s_l + cz * c_l
                wxs.append(x + lx * c_r + lz * s_r)
                wzs.append(z - lx * s_r + lz * c_r)
            bits = 0x04
            if has_up or mt_coll_mode == 1:
                bits |= 0x02
            if mt_destr_cat != 0:
                bits |= 0x10
            if has_dn:
                bits |= 0x40
            if is_base_gate:
                # M8.3 C3: Exact un-inflated 2-cell (500u) gate footprint matching PC S01 so
                # players stand well within vanilla 300.0f gate-open radius without spilling 0x04!
                # Trim tiny (<=0.4u) COLK face overshoot past the 250u cell boundary (e.g. mid=38 max_z=+0.4).
                ex = 5.0 if (max(wxs) - min(wxs)) > 15.0 else 0.0
                ez = 5.0 if (max(wzs) - min(wzs)) > 15.0 else 0.0
                ix0 = max(0, int(math.floor((min(wxs) + ex) / 250.0)))
                ix1 = min(319, int(math.floor((max(wxs) - ex) / 250.0)))
                iz0 = max(0, int(math.floor((min(wzs) + ez) / 250.0)))
                iz1 = min(319, int(math.floor((max(wzs) - ez) / 250.0)))
                prop_coll_mask[iz0 : iz1 + 1, ix0 : ix1 + 1] |= bits
                if mt_destr_cat != 0:
                    # Keep full ±1 cell bit4 (0x10) attack-raycast halo ONLY (never 0x04 wall!)
                    hx0 = max(0, int(math.floor(min(wxs) / 250.0)) - 1)
                    hx1 = min(319, int(math.floor(max(wxs) / 250.0)) + 1)
                    hz0 = max(0, int(math.floor(min(wzs) / 250.0)) - 1)
                    hz1 = min(319, int(math.floor(max(wzs) / 250.0)) + 1)
                    prop_coll_mask[hz0 : hz1 + 1, hx0 : hx1 + 1] |= 0x10
            else:
                ix0 = max(0, int(math.floor(min(wxs) / 250.0)) - 1)
                ix1 = min(319, int(math.floor(max(wxs) / 250.0)) + 1)
                iz0 = max(0, int(math.floor(min(wzs) / 250.0)) - 1)
                iz1 = min(319, int(math.floor(max(wzs) / 250.0)) + 1)
                prop_coll_mask[iz0 : iz1 + 1, ix0 : ix1 + 1] |= bits

    # ------------------------------------------------------------------
    # 6. West-Bank Valley Water (S27-ModelR.bin + S27-Opl2w.bin)
    # ------------------------------------------------------------------
    water_stats = {"enabled": False, "n_tiles": 0, "y_min": 0.0, "y_max": 0.0}
    if enable_water:
        s27_mr, s27_opl2w, water_stats = build_s27_west_valley_water(pc, terrain)
    else:
        s27_mr = b"KLDM0060" + struct.pack("<II", 0, 0x00005249)
        s27_opl2w = b""

    # ------------------------------------------------------------------
    # 7. Clean 10-entry S27-Act.bin (40B metadata ready for P5.3)
    # ------------------------------------------------------------------
    # PC SNN-Act.bin format: 4B per ACT entry (act_id, 0xFF, 0xFF, 0xFF) — P5.3's
    # port_scenario.c map==27 dispatcher executes all 10 gimmicks natively!
    s27_act = b"".join(struct.pack("<BBBB", i, 0xFF, 0xFF, 0xFF) for i in range(10))

    # ------------------------------------------------------------------
    # 8. Optional Visual Previews (Object Map + Water Valley)
    # ------------------------------------------------------------------
    if preview_dir is not None:
        preview_dir.mkdir(parents=True, exist_ok=True)
        _render_p52_previews(
            preview_dir, terrain, base_boxes, rows48_b, sig_to_hd, sig_rail_tile,
            s27_blocks, sig_to_new_gi, water_stats,
        )

    families = {
        "model_h": s27_mh,
        "model_m": s27_mm,
        "model_l": s27_ml,
        "model_c": s27_mc,
        "model_r": s27_mr,
        "model_g1t": s27_g1t,
        "opl2": bytes(opl2),
        "opl2w": s27_opl2w,
        "coll": s27_coll,
        "act": s27_act,
        "prop_coll_mask": prop_coll_mask,
    }
    stats = {
        "n_blocks_placed": n_b,
        "n_templates": n_a,
        "n_stage_rows": len(out_sr),
        "n_hd_sigs": len(sig_to_hd),
        "n_rail_tiled_sigs": len(sig_rail_tile),
        "n_ps2_unique_models": n_ps2_unique_models,
        "n_ps2_unique_lods": n_ps2_unique_lods,
        "n_ps2_unique_colls": n_ps2_unique_colls,
        "model_h_cnt": len(out_mh),
        "model_m_cnt": len(out_mm),
        "model_l_cnt": len(out_ml),
        "model_c_cnt": len(out_mc),
        "coll_cnt": len(out_coll),
        "g1t_cnt": len(out_g1t),
        "g1t_pc_verbatim": n_pc_tex,
        "g1t_ps2_dxt1": n_ps2_tex_dxt1,
        "g1t_ps2_dxt5": n_ps2_tex_dxt5,
        "base11_props": dict(base11_props),
        "base11_fire_anchor_objs": base11_fire_anchor_objs,
        "base_spawn_per_base": dict(sorted(base_spawn_per_base.items())),
        "edge_barriers_segs": n_sec9_edge_segs,
        "edge_barriers_placed": n_edge_barriers_placed,
        "gates_per_base": dict(sorted(gate_seq_per_base.items())),
        "barricade_7700": sum(1 for r in rows48_b if r[4] == 7700),
        "barricade_7701": sum(1 for r in rows48_b if r[4] == 7701),
        "snap_median": float(np.median(snap_diffs)) if snap_diffs else 0.0,
        "n_snapped": n_snapped,
        "n_outliers_gt800": len(outliers),
        "outliers_sample": outliers[:8],
        "water": water_stats,
    }
    return families, stats


# ============================================================================
# Section D: West-Bank Valley DX9 Water (ModelR + Opl2w)
# ============================================================================

def compute_s27_west_river_profile_and_mask(
    terrain: Dict[str, np.ndarray],
) -> Tuple[np.ndarray, int, int, np.ndarray, np.ndarray]:
    """Compute S27 west-bank river monotonic elevation profile water_y_z[0..211]
    and true 2D flood-filled wet basin mask wet_321 (shape (212, 120), 250u step).

    Root-cause guarantee (P5.3 Bugfix 10 + 11):
      - PS2 #1059 u4_161 == 18 is a surface-material ID shared by riverbed gravel
        and dry rocky mountain ridges (e.g. X=14500..16500, Z=34000..35500 at Y=5050u).
      - Seeding strictly on submerged riverbed cells (u4==18 & y_321 < water_y_z),
        dilating a 750u corridor to bridge the narrow iz=98..99 ford gap, and taking
        the single 4-connected submerged river component (depth <= 175u) prevents the
        water mesh from ever crossing a riverbank ridge into adjacent dry valleys.
    """
    y_321 = terrain["y_321"]       # (321, 321), step 250u
    u4_161 = terrain["u4_161"]     # (161, 161), step 500u

    iz_g, ix_g = np.meshgrid(np.arange(161), np.arange(161), indexing="ij")
    west_161 = (u4_161 == 18) & (ix_g * 500 < 20500) & (iz_g * 500 <= 52500)

    def _pava_nondecreasing(vals: np.ndarray) -> np.ndarray:
        """Pool Adjacent Violators Algorithm: exact L2-optimal monotonic non-decreasing fit."""
        blocks: List[List[float]] = []
        for v in vals:
            blocks.append([float(v), 1.0])
            while len(blocks) >= 2 and (blocks[-2][0] / blocks[-2][1]) > (blocks[-1][0] / blocks[-1][1]):
                b = blocks.pop()
                blocks[-1][0] += b[0]
                blocks[-1][1] += b[1]
        out = np.empty(len(vals), dtype=np.float64)
        idx = 0
        for s, c in blocks:
            ci = int(c)
            out[idx : idx + ci] = s / c
            idx += ci
        return out

    water_y_z = np.full(321, np.nan, dtype=np.float64)
    bed_raw_z = np.full(212, np.nan, dtype=np.float64)

    for iz in range(212):  # Z = 0..52750
        iz16 = min(160, iz // 2)
        xs = np.where(west_161[iz16])[0]
        if xs.size == 0:
            continue
        x_cells = np.unique(np.concatenate([xs * 2, np.minimum(320, xs * 2 + 1)]))
        bed_raw_z[iz] = float(np.percentile(y_321[iz, x_cells], 20))

    valid_z = np.where(~np.isnan(bed_raw_z))[0]
    assert valid_z.size >= 20, f"West-bank river too small: {valid_z.size} slices"
    z_start, z_end = int(valid_z[0]), int(valid_z[-1])
    zs_idx = np.arange(z_start, z_end + 1)

    bed_interp = np.interp(zs_idx, valid_z, bed_raw_z[valid_z])
    bed_clean = median_filter(bed_interp, size=5, mode="nearest")
    bed_mono = _pava_nondecreasing(bed_clean)

    wy_smooth = gaussian_filter1d(bed_mono + 45.0, sigma=0.5, mode="nearest")
    wy_smooth = np.clip(wy_smooth, bed_mono + 35.0, bed_mono + 65.0)
    wy_smooth = np.maximum.accumulate(wy_smooth)

    # Fill full 212-entry Z profile (clamp-extended at ends so WPRF has zero NaNs)
    water_y_z[z_start : z_end + 1] = wy_smooth
    water_y_z[:z_start] = wy_smooth[0]
    water_y_z[z_end + 1 : 212] = wy_smooth[-1]

    # Build 2D connected river basin mask on (212, 120) -> Z=[0..52750], X=[0..29750]
    iz_idx = np.minimum(160, np.arange(212) // 2)
    ix_idx = np.minimum(160, np.arange(120) // 2)
    u4_321 = west_161[iz_idx[:, None], ix_idx[None, :]]

    wy_212 = water_y_z[:212]
    depth_2d = np.full((212, 120), -999.0, dtype=np.float64)
    depth_2d[z_start : z_end + 1, :] = wy_212[z_start : z_end + 1, None] - y_321[z_start : z_end + 1, :120]

    sub = depth_2d > 0.0
    seed = u4_321 & sub  # strictly submerged riverbed cells (excludes dry Y=5050u ridges!)

    # 750u radial corridor bridges the 2-slice (500u) iz=98..99 shallow ford u4==0 gap
    yy, xx = np.ogrid[-3:4, -3:4]
    disk3 = (yy * yy + xx * xx) <= 10
    corridor = binary_dilation(seed, structure=disk3)

    cand = sub & corridor & (depth_2d <= 175.0)
    lbl, ncomp = label(cand)  # 4-connected: cannot jump across any riverbank ridge!
    assert ncomp >= 1, "No connected west-bank river basin found!"
    best_c = max(range(1, ncomp + 1), key=lambda c: int((seed & (lbl == c)).sum()))
    wet_321 = lbl == best_c
    return water_y_z, z_start, z_end, wet_321, depth_2d


def build_s27_west_valley_water(
    pc: LinkDataReader,
    terrain: Dict[str, np.ndarray],
) -> Tuple[bytes, bytes, Dict[str, object]]:
    """Build segmented-elevation DX9 CStreamWaterShader river tiles (ModelR + Opl2w)
    strictly clipped to the 2D flood-filled Jieting west-bank river basin."""
    water_y_z, z_start, z_end, wet_321, depth_2d = compute_s27_west_river_profile_and_mask(terrain)

    # Clone S11 ModelR[0] exact DX9 CStreamWaterShader prefix + 0x10001..0x10003/0x10005..0x10006/0x10008..0x10009!
    mr_hdr_s11, mr_list_s11 = _split_kldm(pc.load(410 + 11))
    tpl_mr = mr_list_s11[0]
    p_gm = tpl_mr.find(b"GM1G")
    assert p_gm > 0
    mr_prefix = tpl_mr[:p_gm]
    mr_unk16 = struct.unpack_from("<I", tpl_mr, p_gm + 16)[0]
    mr_nsub = struct.unpack_from("<I", tpl_mr, p_gm + 44)[0]
    mr_subs = {}
    sp = p_gm + 48
    for _ in range(mr_nsub):
        st, ssz, scnt = struct.unpack_from("<III", tpl_mr, sp)
        mr_subs[st] = (scnt, tpl_mr[sp + 12 : sp + ssz])
        sp += ssz
    swspd_pos = mr_subs[0x10003][1].find(b"swSpd\x00")
    assert swspd_pos >= 0 and swspd_pos + 24 <= len(mr_subs[0x10003][1]), "Missing swSpd in S11 0x10003"

    # Collect 250u x 250u quads strictly touching the connected river basin wet_321.
    # Each quad (iz, ix) belongs to exactly one 4000x4000 tile (zero double-blended overlaps,
    # zero cracks at tile seams, and zero protrusions through hillsides into dry valleys!).
    tile_quads: Dict[Tuple[int, int], List[Tuple[int, int]]] = defaultdict(list)
    for iz in range(z_start, z_end):
        for ix in range(119):
            if not (wet_321[iz, ix] or wet_321[iz + 1, ix] or wet_321[iz, ix + 1] or wet_321[iz + 1, ix + 1]):
                continue
            if max(depth_2d[iz, ix], depth_2d[iz + 1, ix], depth_2d[iz, ix + 1], depth_2d[iz + 1, ix + 1]) > 175.0:
                continue
            tx_tile = (ix // 16) * 4000
            tz_tile = (iz // 16) * 4000
            tile_quads[(tz_tile, tx_tile)].append((iz, ix))

    # Build one GM1G0400 tile per non-empty 4000x4000 cell (sorted by tz, tx)
    water_models: List[bytes] = []
    opl2w_recs: List[bytes] = []
    tile_bboxes: List[Tuple[float, float, float, float, float]] = []

    for tz_tile, tx_tile in sorted(tile_quads.keys()):
        q_list = tile_quads[(tz_tile, tx_tile)]
        # Deduplicate shared vertices inside this tile
        v_map: Dict[Tuple[int, int], int] = {}
        verts: List[Tuple[float, float, float, float, float]] = []

        def _get_vert(viz: int, vix: int) -> int:
            key = (viz, vix)
            idx = v_map.get(key)
            if idx is not None:
                return idx
            wx = vix * 250.0
            wz = viz * 250.0
            wy = float(water_y_z[viz])
            idx = len(verts)
            v_map[key] = idx
            verts.append((wx - tx_tile, wy, wz - tz_tile, wx / 1200.0, wz / 1200.0))
            return idx

        # Group quads by row iz into contiguous X-runs and emit parity-preserving row strips!
        # Each run of K quads emits 2*K+2 indices (even length); stitching runs with [last, first]
        # keeps every run starting at an EVEN index -> CW +Y normal ((d-a)x(b-a) = +Y) everywhere!
        by_iz: Dict[int, List[int]] = defaultdict(list)
        for iz, ix in q_list:
            by_iz[iz].append(ix)

        strip: List[int] = []
        for iz in sorted(by_iz.keys()):
            ixs = sorted(by_iz[iz])
            run_start = ixs[0]
            run_end = ixs[0]
            runs: List[Tuple[int, int]] = []
            for ix in ixs[1:]:
                if ix == run_end + 1:
                    run_end = ix
                else:
                    runs.append((run_start, run_end))
                    run_start = run_end = ix
            runs.append((run_start, run_end))

            for r0, r1 in runs:
                run_idx: List[int] = []
                for vx in range(r0, r1 + 2):
                    run_idx.append(_get_vert(iz, vx))
                    run_idx.append(_get_vert(iz + 1, vx))
                if strip:
                    strip.append(strip[-1])
                    strip.append(run_idx[0])
                strip.extend(run_idx)

        nv = len(verts)
        n_idx = len(strip)
        if nv < 3 or n_idx < 3:
            continue

        # Build 60B-stride VB matching S11 ModelR[0] 0x10005 VDecl:
        #   0x00 POS(3f), 0x0C NRM(3f), 0x18 COL(4B), 0x1C UV0(2f), 0x24 UV1(2f), 0x2C TANGENT(4f)
        b4 = bytearray(struct.pack("<III", 0, 60, nv))
        for lx, ly, lz, u, v in verts:
            b4.extend(
                struct.pack(
                    "<3f 3f 4B 2f 2f 4f",
                    lx, ly, lz,
                    0.0, 1.0, 0.0,
                    255, 255, 255, 200,
                    u, v,
                    u * 0.5, v * 0.5,
                    1.0, 0.0, 0.0, 1.0,
                )
            )
        b7 = bytearray(struct.pack("<II", n_idx, 16))
        b7.extend(struct.pack(f"<{n_idx}H", *strip))
        if n_idx & 1:
            b7.extend(b"\x00\x00")
        # Patch 0x10008 v_count & i_count
        b8 = bytearray(mr_subs[0x10008][1])
        struct.pack_into("<I", b8, 44, nv)
        struct.pack_into("<I", b8, 52, n_idx)

        lxs = [v[0] for v in verts]
        lys = [v[1] for v in verts]
        lzs = [v[2] for v in verts]
        bbox = (min(lxs), min(lys), min(lzs), max(lxs), max(lys), max(lzs))

        # Patch 0x10003 swSpd (CStreamWaterShader @ 0x67A270 + LINKDATA[311] vs_3_0):
        #   o4.y = swSpd.y * v + frac(swSpd.z * t) -> dZ/dt = -1200 * (swSpd.z / swSpd.y).
        #   River drops from high Z (50500, Y=5500) to low Z (1500, Y=3100), so positive
        #   swSpd.y=1.0 and swSpd.z/w > 0 drives visible downhill flow (-Z), faster on ramps!
        tile_dy = bbox[4] - bbox[1]
        b3 = bytearray(mr_subs[0x10003][1])
        if tile_dy > 80.0:
            struct.pack_into("<4f", b3, swspd_pos + 8, 1.0, 1.0, 0.38, 0.46)
        else:
            struct.pack_into("<4f", b3, swspd_pos + 8, 1.0, 1.0, 0.22, 0.28)

        gm_body = bytearray()
        for st in (0x10001, 0x10002, 0x10003, 0x10004, 0x10005, 0x10006, 0x10007, 0x10008, 0x10009):
            if st == 0x10003:
                scnt, body = mr_subs[0x10003][0], bytes(b3)
            elif st == 0x10004:
                scnt, body = 1, bytes(b4)
            elif st == 0x10007:
                scnt, body = 1, bytes(b7)
            elif st == 0x10008:
                scnt, body = 1, bytes(b8)
            else:
                scnt, body = mr_subs[st]
            gm_body.extend(struct.pack("<III", st, 12 + len(body), scnt))
            gm_body.extend(body)

        gm1g = bytearray(
            struct.pack("<4s4sI4sI6fI", b"GM1G", b"0400", 48 + len(gm_body), b"DX9\x00", mr_unk16, *bbox, 9)
        )
        gm1g.extend(gm_body)
        m_blob = bytearray(mr_prefix)
        m_blob.extend(gm1g)
        struct.pack_into("<I", m_blob, 8, len(m_blob))

        tile_key = len(water_models)
        water_models.append(bytes(m_blob))
        # 80B Opl2w record (verified against PC 0x4947B0 RG_Oplw_InitSceneModels_R15 & S11 Opl2w!)
        rec80 = struct.pack(
            "<4f 4f 4f 4f IIII",
            float(tx_tile), 0.0, float(tz_tile), 1.0,
            0.0, 0.0, 0.0, 0.0,
            bbox[0], bbox[1], bbox[2], 1.0,
            bbox[3], bbox[4], bbox[5], 1.0,
            tile_key, 0xFFFFFFFF, 0, 0,
        )
        opl2w_recs.append(rec80)
        tile_bboxes.append((tx_tile + bbox[0], tx_tile + bbox[3], tz_tile + bbox[2], tz_tile + bbox[5], 0.5 * (bbox[1] + bbox[4])))

    s27_mr = _pack_kldm(mr_hdr_s11, water_models)
    head_sz = 32 + len(opl2w_recs) * 80
    # Emit WPRF v1 1D water elevation profile in the CFervr tail (mounted at *(RVG_CFervrPtr+4) by 0x48B190).
    # Read by sm5port.dll M-T10 mode 2 (RG_Water_SampleSurfaceHeight_S209 @ 0x485392) for exact sloped-river height!
    wprf_n = 212
    wprf_tail = (
        struct.pack("<IIffI", 0x46525057, 1, 0.0, 1.0 / 250.0, wprf_n)
        + struct.pack(f"<{wprf_n}f", *[float(v) for v in water_y_z[:wprf_n]])
        + b"\x00" * 12  # pad 868B -> 880B (16B aligned)
    )
    s27_opl2w = (
        struct.pack("<8I", head_sz, 0, 0, 0, len(opl2w_recs), 0, 0, 0)
        + b"".join(opl2w_recs)
        + wprf_tail
    )
    w_stats = {
        "enabled": True,
        "n_tiles": len(water_models),
        "y_min": round(float(np.min(water_y_z[z_start : z_end + 1])), 1),
        "y_max": round(float(np.max(water_y_z[z_start : z_end + 1])), 1),
        "z_range": (z_start * 250, z_end * 250),
        "tile_bboxes": tile_bboxes,
    }
    return s27_mr, s27_opl2w, w_stats


# ============================================================================
# Section E: Visual Verification Previews
# ============================================================================

def _render_p52_previews(
    preview_dir: Path,
    terrain: Dict[str, np.ndarray],
    base_boxes: Dict[int, Tuple[float, float, float, float, float, float]],
    rows48_b: List[Tuple[float, float, float, float, int, int]],
    sig_to_hd: dict,
    sig_rail_tile: dict,
    s27_blocks: list,
    sig_to_new_gi: dict,
    water_stats: dict,
) -> None:
    """Render top-down object placement + base/gimmick/water verification map."""
    y321 = terrain["y_321"]
    W = 960
    # Background shaded relief
    gy, gx = np.gradient(y321, 250.0)
    shade = np.clip(0.55 + 0.45 * ((-gx * 0.5 - gy * 0.5 + 1.0) / np.sqrt(gx * gx + gy * gy + 1.0)), 0.15, 1.0)
    h_norm = np.clip((y321 - y321.min()) / max(1.0, y321.max() - y321.min()), 0.0, 1.0)
    bg = np.zeros((321, 321, 3), dtype=np.uint8)
    bg[:, :, 0] = np.clip((75 + 110 * h_norm) * shade, 0, 255).astype(np.uint8)
    bg[:, :, 1] = np.clip((90 + 95 * h_norm) * shade, 0, 255).astype(np.uint8)
    bg[:, :, 2] = np.clip((65 + 65 * h_norm) * shade, 0, 255).astype(np.uint8)
    im = Image.fromarray(bg, "RGB").resize((W, W), Image.BILINEAR)
    draw = ImageDraw.Draw(im, "RGBA")

    def to_px(wx: float, wz: float) -> Tuple[int, int]:
        return int(round(wx / 80000.0 * (W - 1))), int(round(wz / 80000.0 * (W - 1)))

    # Draw west-bank water tiles (translucent cyan)
    if water_stats.get("enabled"):
        for x0, x1, z0, z1, _wy in water_stats.get("tile_bboxes", []):
            p0 = to_px(x0, z0)
            p1 = to_px(x1, z1)
            draw.rectangle([p0, p1], fill=(30, 150, 255, 120), outline=(80, 220, 255, 220))

    # Draw 13 base boxes
    for b, (x0, x1, z0, z1, cx, cz) in base_boxes.items():
        p0 = to_px(x0, z0)
        p1 = to_px(x1, z1)
        col = (255, 60, 40, 255) if b == 11 else (255, 230, 80, 220)
        draw.rectangle([p0, p1], outline=col, width=2)
        draw.text((p0[0] + 3, p0[1] + 2), f"B{b}", fill=col)

    # Classify gi -> tier color
    hd_gis = {sig_to_new_gi[s] for s in sig_to_hd if s in sig_to_new_gi}
    rail_gis = {sig_to_new_gi[s] for s in sig_rail_tile if s in sig_to_new_gi}

    for x, y, z, _ry, pt, gi in rows48_b:
        px, py = to_px(x, z)
        if pt in (7700, 7701):
            # Central 馬防柵 -> bright magenta diamond
            draw.rectangle([px - 4, py - 4, px + 4, py + 4], fill=(255, 40, 255, 255))
        elif 1100 <= pt < 1200:
            # Base[11] hilltop burnable camp -> bright orange-red
            draw.ellipse([px - 3, py - 3, px + 3, py + 3], fill=(255, 110, 20, 255))
        elif pt >= 0 and (pt % 100) in (1, 2, 3, 4):
            # 18 Gates -> bright yellow
            draw.rectangle([px - 3, py - 3, px + 3, py + 3], fill=(255, 255, 40, 255))
        elif gi in rail_gis:
            draw.ellipse([px - 2, py - 2, px + 2, py + 2], fill=(120, 255, 200, 220))
        elif gi in hd_gis:
            draw.ellipse([px - 2, py - 2, px + 2, py + 2], fill=(60, 220, 80, 200))
        else:
            # Tier-3 PS2 unique -> bright blue-white
            draw.rectangle([px - 2, py - 2, px + 2, py + 2], fill=(100, 170, 255, 240))

    draw.rectangle([8, 8, 520, 112], fill=(15, 18, 24, 210))
    draw.text((16, 14), "S27 Jieting P5.2 Objects + 13 Bases + West-Bank Water Verification", fill=(255, 255, 255))
    draw.text((16, 34), "Green: Tier-1 PC/PS3 HD Reuse | Mint: Tiled HD Rails | Blue: Tier-3 PS2 Unique", fill=(160, 240, 180))
    draw.text((16, 54), "Yellow: 18 Base Gates | Orange: Base[11] Hilltop Camp (Fire Attack)", fill=(255, 210, 100))
    draw.text((16, 74), "Magenta: 2x9 Central Barricades (7700/7701) | Cyan: West-Bank DX9 Water Tiles", fill=(255, 160, 255))
    draw.text((16, 92), f"Total placed blocks: {len(rows48_b)} | Water tiles: {water_stats.get('n_tiles', 0)}", fill=(210, 220, 235))
    im.save(preview_dir / "s27_p52_objects_water_map.png")
