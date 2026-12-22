#!/usr/bin/env python3
"""
build_common_audio_sfx.py - Layer 1 Neutral Battle SFX Multi-Profile Pack Builder

Builds `_sm5mod/packs/audio_sfx.portpak` (10 pure virtual entries, VID 3500..3504 & 3520..3522,
3524..3525; 0 stock overrides, 100% language-neutral, shared zero-copy across TW/EN/JP/SC/EU).
"""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import struct
import sys
import time
from pathlib import Path
from typing import Dict, List, Optional, Tuple, Union

SCRIPT_DIR = Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

from common_constants import (  # noqa: E402
    DEFAULT_PACKS_DIR,
    DEFAULT_PC_TW_DIR,
    DEFAULT_PS2_TW_DIR,
    DEFAULT_PS3_TW_DIR,
    VID_PS2_BANK10_DAT,
    VID_PS2_BANK10_HDR,
    VID_PS2_BANK3_DAT,
    VID_PS2_BANK3_HDR,
    VID_PS2_BANK5_HDR,
    VID_PS3_BANK10_HDR,
    VID_PS3_BANK3_DAT,
    VID_PS3_BANK3_HDR,
    VID_PS3_BANK5_DAT,
    VID_PS3_BANK5_HDR,
)
from common_readers import (  # noqa: E402
    CanonicalPs2LinkData,
    Ps2LinkArchive,
    open_pc_linkdata_canonical,
    open_ps2_linkdata_canonical,
    open_ps3_linkdata_canonical,
    verify_portpak,
    write_portpak,
)
from iso_source import VirtualSource  # noqa: E402

DEFAULT_OUT_PAK = DEFAULT_PACKS_DIR / "audio_sfx.portpak"
DEFAULT_MANIFEST = DEFAULT_PACKS_DIR / "audio_sfx_manifest.json"

PS3_BANK5_REPLACED_WAVES = {6, 7, 18, 19}

VAG_F0 = (0, 60, 115, 98, 122)
VAG_F1 = (0, 0, -52, -55, -60)


def decode_vag_to_s16(data: bytes) -> List[int]:
    """Decode Sony 4-bit VAG ADPCM blocks using SPU2 hardware-accurate integer IIR clamping."""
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
        f0, f1 = VAG_F0[pred], VAG_F1[pred]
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


def _bessel_i0(x: float) -> float:
    acc = 1.0
    term = 1.0
    half_x = 0.5 * x
    for k in range(1, 25):
        term *= (half_x / k) ** 2
        acc += term
        if term < 1e-12 * acc:
            break
    return acc


def _build_kaiser_sinc_3x_kernels(
    half_taps: int = 8, beta: float = 8.0, cutoff: float = 0.94
) -> Tuple[List[float], List[float]]:
    inv_i0 = 1.0 / _bessel_i0(beta)
    radius = float(half_taps)
    k1: List[float] = []
    for k in range(-(half_taps - 1), half_taps + 1):
        d = (1.0 / 3.0) - k
        if abs(d) >= radius:
            w = 0.0
        else:
            r = d / radius
            w = _bessel_i0(beta * math.sqrt(max(0.0, 1.0 - r * r))) * inv_i0
        x = math.pi * cutoff * d
        sinc = 1.0 if abs(x) < 1e-12 else math.sin(x) / x
        k1.append(sinc * w)
    s1 = sum(k1)
    k1 = [v / s1 for v in k1]
    k2 = list(reversed(k1))
    return k1, k2


_KAISER_3X_HALF = 8
_KAISER_3X_K1, _KAISER_3X_K2 = _build_kaiser_sinc_3x_kernels(_KAISER_3X_HALF, beta=7.5, cutoff=0.985)


def upsample_3x_kaiser_sinc(samples: List[int]) -> List[int]:
    """Exact 3x polyphase Kaiser-windowed sinc upsampler (16,000 Hz -> 48,000 Hz)."""
    n = len(samples)
    if n == 0:
        return []
    ht = _KAISER_3X_HALF
    k1 = _KAISER_3X_K1
    k2 = _KAISER_3X_K2
    padded = [0] * (ht - 1) + samples + [0] * ht
    out = [0] * (n * 3)
    t0, t1, t2, t3, t4, t5, t6, t7, t8, t9, t10, t11, t12, t13, t14, t15 = k1
    u0, u1, u2, u3, u4, u5, u6, u7, u8, u9, u10, u11, u12, u13, u14, u15 = k2
    for i in range(n):
        p = padded[i : i + 16]
        out[i * 3] = samples[i]
        v1 = (
            p[0]*t0 + p[1]*t1 + p[2]*t2 + p[3]*t3 + p[4]*t4 + p[5]*t5 + p[6]*t6 + p[7]*t7
            + p[8]*t8 + p[9]*t9 + p[10]*t10 + p[11]*t11 + p[12]*t12 + p[13]*t13 + p[14]*t14 + p[15]*t15
        )
        iv1 = int(round(v1))
        out[i * 3 + 1] = 32767 if iv1 > 32767 else (-32768 if iv1 < -32768 else iv1)
        v2 = (
            p[0]*u0 + p[1]*u1 + p[2]*u2 + p[3]*u3 + p[4]*u4 + p[5]*u5 + p[6]*u6 + p[7]*u7
            + p[8]*u8 + p[9]*u9 + p[10]*u10 + p[11]*u11 + p[12]*u12 + p[13]*u13 + p[14]*u14 + p[15]*u15
        )
        iv2 = int(round(v2))
        out[i * 3 + 2] = 32767 if iv2 > 32767 else (-32768 if iv2 < -32768 else iv2)
    return out


def pcm_rms_db(samples: List[int]) -> float:
    if not samples:
        return -99.0
    acc = 0.0
    for s in samples:
        acc += s * s
    rms = math.sqrt(acc / len(samples))
    if rms <= 0.0:
        return -99.0
    return 20.0 * math.log10(rms / 32768.0)


def envelope_corr(a: List[int], sr_a: int, b: List[int], sr_b: int, win_ms: float = 10.0) -> float:
    if not a or not b or sr_a <= 0 or sr_b <= 0:
        return 0.0
    wa = max(1, int(sr_a * win_ms / 1000.0))
    wb = max(1, int(sr_b * win_ms / 1000.0))
    ea = [math.sqrt(sum(x * x for x in a[i : i + wa]) / wa) for i in range(0, len(a) - wa + 1, wa)]
    eb = [math.sqrt(sum(x * x for x in b[i : i + wb]) / wb) for i in range(0, len(b) - wb + 1, wb)]
    n = min(len(ea), len(eb))
    if n < 3:
        return 0.0
    na = math.sqrt(sum(x * x for x in ea[:n]))
    nb = math.sqrt(sum(x * x for x in eb[:n]))
    if na == 0.0 or nb == 0.0:
        return 0.0
    return sum(ea[i] * eb[i] for i in range(n)) / (na * nb)


def clamp_mb(v: int) -> int:
    if v > 0:
        return 0
    if v < -10000:
        return -10000
    return v


def extract_pc_bank_raw(seidx: bytes, sebin: bytes, bank_idx: int) -> Tuple[bytes, bytes]:
    ho, hs, do, ds = struct.unpack_from("<4I", seidx, 8 + bank_idx * 16)
    hb = sebin[ho : ho + hs]
    db = sebin[do : do + ds]
    if hb[:8] != b"_HBW0000" or db[:8] != b"_DBW0000":
        raise ValueError(f"PC Bank {bank_idx}: unexpected magic {hb[:8]!r} / {db[:8]!r}")
    return hb, db


def parse_ps3_bank(seidx: bytes, sebin: bytes, bank_idx: int) -> dict:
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
        "hb": hb,
        "db": db,
        "pg_off": pg_off,
        "tn_off": tn_off,
        "va_off": va_off,
        "tn_stride": tn_stride,
        "tn_min": tn_min,
        "tn_max": tn_max,
        "va_stride": va_stride,
        "va_min": va_min,
        "va_max": va_max,
    }


def get_ps3_prog_wave(ps3_bank: dict, prog_idx: int) -> Tuple[int, int, List[int]]:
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
    pcm = decode_vag_to_s16(db[12 + voff : 12 + voff + vsz])
    return vsr, ps3_mb, pcm


class Ps2LinkSeReader:
    """Thread-safe VirtualSource-backed PS2 LINKSE reader (.iso, directory, or legacy IDX/BIN pair)."""

    def __init__(
        self,
        source_or_idx: Union[CanonicalPs2LinkData, Ps2LinkArchive, VirtualSource, Path, str],
        bin_path: Optional[Path] = None,
    ):
        if isinstance(source_or_idx, CanonicalPs2LinkData):
            self._arc = source_or_idx.open_se_archive()
            self._owns_arc = True
        elif isinstance(source_or_idx, Ps2LinkArchive):
            self._arc = source_or_idx
            self._owns_arc = False
        elif bin_path is not None:
            self._arc = Ps2LinkArchive(source_or_idx, bin_path)
            self._owns_arc = True
        else:
            self._arc = Ps2LinkArchive.from_source(source_or_idx, "LINKSE")
            self._owns_arc = True
        if self._arc.magic != b"SM4L":
            raise ValueError(f"PS2 LINKSE.IDX bad magic: {self._arc.magic!r}")
        self.entry_count = self._arc.count
        self.total_sectors = self._arc.total_sec
        self.bank_count = self.entry_count // 2

    def close(self) -> None:
        if self._owns_arc:
            self._arc.close()

    def __enter__(self) -> "Ps2LinkSeReader":
        return self

    def __exit__(self, *_exc) -> None:
        self.close()

    def read_bank_raw(self, bank_idx: int) -> Tuple[bytes, bytes]:
        i = bank_idx * 2
        hd, _ = self._arc.read_entry(i, decompress=False)
        bd, _ = self._arc.read_entry(i + 1, decompress=False)
        return hd, bd


def parse_ps2_iecs_bank(hd: bytes, bd: bytes) -> dict:
    chunks: Dict[str, Tuple[int, int]] = {}
    pos = 0
    while pos + 16 <= len(hd) and hd[pos : pos + 4] == b"IECS":
        cname = hd[pos + 4 : pos + 8][::-1].decode("ascii", "replace")
        csz = struct.unpack_from("<I", hd, pos + 8)[0]
        chunks[cname] = (pos, csz)
        pos += csz
    for req in ("Vagi", "Smpl", "Sset", "Prog"):
        if req not in chunks:
            raise ValueError(f"PS2 IECS missing chunk {req!r}")

    vo = chunks["Vagi"][0]
    v_max = struct.unpack_from("<I", hd, vo + 12)[0]
    vagis: List[Optional[dict]] = []
    for k in range(v_max + 1):
        rel = struct.unpack_from("<I", hd, vo + 16 + k * 4)[0]
        if rel == 0xFFFFFFFF:
            vagis.append(None)
        else:
            v_off, sr, attr, _ = struct.unpack_from("<IHBB", hd, vo + rel)
            vagis.append({"off": v_off, "sr": sr, "attr": attr})
    v_offs = sorted(set([v["off"] for v in vagis if v is not None] + [len(bd)]))
    next_off = {v_offs[i]: v_offs[i + 1] for i in range(len(v_offs) - 1)}
    for v in vagis:
        if v is not None:
            v["sz"] = next_off[v["off"]] - v["off"]

    smo = chunks["Smpl"][0]
    sm_max = struct.unpack_from("<I", hd, smo + 12)[0]
    smpls: List[Optional[dict]] = []
    for k in range(sm_max + 1):
        rel = struct.unpack_from("<I", hd, smo + 16 + k * 4)[0]
        if rel == 0xFFFFFFFF:
            smpls.append(None)
        else:
            p = smo + rel
            smpls.append({
                "vagi": struct.unpack_from("<H", hd, p)[0],
                "note": hd[p + 11],
                "vol": hd[p + 15],
            })

    sso = chunks["Sset"][0]
    ss_max = struct.unpack_from("<I", hd, sso + 12)[0]
    ssets: List[Optional[List[int]]] = []
    for k in range(ss_max + 1):
        rel = struct.unpack_from("<I", hd, sso + 16 + k * 4)[0]
        if rel == 0xFFFFFFFF:
            ssets.append(None)
        else:
            p = sso + rel
            nsam = hd[p + 3]
            ssets.append([struct.unpack_from("<H", hd, p + 4 + j * 2)[0] for j in range(nsam)])

    po = chunks["Prog"][0]
    pr_max = struct.unpack_from("<I", hd, po + 12)[0]
    progs: List[Optional[dict]] = []
    for k in range(pr_max + 1):
        rel = struct.unpack_from("<I", hd, po + 16 + k * 4)[0]
        if rel == 0xFFFFFFFF:
            progs.append(None)
        else:
            p = po + rel
            s_addr, nsplit, s_sz, pvol = struct.unpack_from("<IBBB", hd, p)
            splits = []
            for j in range(nsplit):
                sp = p + s_addr + j * s_sz
                splits.append({"sset": struct.unpack_from("<H", hd, sp)[0], "svol": hd[sp + 16]})
            progs.append({"vol": pvol, "splits": splits})

    return {"vagis": vagis, "smpls": smpls, "ssets": ssets, "progs": progs, "bd": bd}


def get_ps2_prog_wave(ps2_bank: dict, prog_idx: int) -> Optional[dict]:
    progs = ps2_bank["progs"]
    if prog_idx >= len(progs) or progs[prog_idx] is None:
        return None
    pr = progs[prog_idx]
    if not pr["splits"]:
        return None
    sp = pr["splits"][0]
    ss_idx = sp["sset"]
    if ss_idx >= len(ps2_bank["ssets"]) or ps2_bank["ssets"][ss_idx] is None:
        return None
    ss = ps2_bank["ssets"][ss_idx]
    if not ss:
        return None
    sm_idx = ss[0]
    if sm_idx >= len(ps2_bank["smpls"]) or ps2_bank["smpls"][sm_idx] is None:
        return None
    sm = ps2_bank["smpls"][sm_idx]
    vi = sm["vagi"]
    if vi >= len(ps2_bank["vagis"]) or ps2_bank["vagis"][vi] is None:
        return None
    vg = ps2_bank["vagis"][vi]
    vag_bytes = ps2_bank["bd"][vg["off"] : vg["off"] + vg["sz"]]
    pcm = decode_vag_to_s16(vag_bytes)
    vol_1000 = ((1000 * sm["vol"]) // 128) * sp["svol"] // 128 * pr["vol"] // 128
    vol_mb = clamp_mb(int(round(2000.0 * math.log10(vol_1000 / 1000.0)))) if vol_1000 > 0 else -10000
    return {
        "sr": vg["sr"],
        "vagi": vi,
        "vol_1000": vol_1000,
        "vol_mb": vol_mb,
        "pvol": pr["vol"],
        "spvol": sp["svol"],
        "smvol": sm["vol"],
        "note": sm["note"],
        "pcm": pcm,
    }


def append_hbw_waves(
    base_hb: bytes,
    extra_waves: List[Tuple[int, int, int, int, int]],
    db_payload_sz: int,
) -> bytes:
    if base_hb[:8] != b"_HBW0000":
        raise ValueError(f"Bad _HBW0000 magic: {base_hb[:8]!r}")
    old_cnt = struct.unpack_from("<H", base_hb, 14)[0]
    old_offs = list(struct.unpack_from(f"<{old_cnt}I", base_hb, 20))
    body_start = 20 + old_cnt * 4
    old_body = base_hb[body_start:]

    add_cnt = len(extra_waves)
    new_cnt = old_cnt + add_cnt
    shift = add_cnt * 4
    new_offs = [o + shift for o in old_offs]

    extra_body = bytearray()
    base_rel = (20 + new_cnt * 4 + len(old_body)) - 12
    for sr_f, nsam, doff, dbytes, vol_mb in extra_waves:
        new_offs.append(base_rel + len(extra_body))
        extra_body.extend(struct.pack("<HBB", 0, 100, 1))
        extra_body.extend(
            struct.pack(
                "<IHHIIIII B B h H h",
                sr_f, 2, 1, 0, nsam, doff, dbytes, 0, 0, 0, clamp_mb(vol_mb), 0x1000, 0,
            )
        )

    total_sz = 20 + new_cnt * 4 + len(old_body) + len(extra_body)
    hdr = bytearray(20)
    hdr[0:8] = b"_HBW0000"
    struct.pack_into("<I", hdr, 8, total_sz)
    hdr[12:14] = base_hb[12:14]
    struct.pack_into("<HI", hdr, 14, new_cnt, db_payload_sz)
    return bytes(hdr) + struct.pack(f"<{new_cnt}I", *new_offs) + old_body + bytes(extra_body)


def build_ps3_bank3(pc_seidx: bytes, pc_sebin: bytes, ps3_seidx: bytes, ps3_sebin: bytes) -> Tuple[bytes, bytes, dict]:
    pc_hb, pc_db = extract_pc_bank_raw(pc_seidx, pc_sebin, 3)
    ps3_b3 = parse_ps3_bank(ps3_seidx, ps3_sebin, 3)
    cnt = struct.unpack_from("<H", pc_hb, 14)[0]
    offs = struct.unpack_from(f"<{cnt}I", pc_hb, 20)

    checked = 0
    max_mb_diff = 0
    for i in range(10, 27):
        wb = 12 + offs[i] + 4
        vol_mb = struct.unpack_from("<h", pc_hb, wb + 30)[0]
        _, ps3_mb, _ = get_ps3_prog_wave(ps3_b3, i)
        diff = abs(ps3_mb - vol_mb)
        if diff > max_mb_diff:
            max_mb_diff = diff
        checked += 1

    if max_mb_diff > 2:
        raise RuntimeError(f"Bank 3 hit SFX header mismatch: max_mb_diff={max_mb_diff}")

    pcm_chunks = bytearray(pc_db[12:])
    extra_waves: List[Tuple[int, int, int, int, int]] = []
    extra_details = []
    for idx, label in ((81, "ZhangHe_Claw_0xF5"), (82, "Yueying_Bladebow_0xF6")):
        sr, ps3_mb, pcm = get_ps3_prog_wave(ps3_b3, idx)
        if not pcm or sr <= 0:
            raise RuntimeError(f"PS3 Bank 3 missing Wave {idx} ({label})!")
        while len(pcm_chunks) & 0xF:
            pcm_chunks.append(0)
        doff = len(pcm_chunks)
        raw = struct.pack(f"<{len(pcm)}h", *pcm)
        pcm_chunks.extend(raw)
        sr_f = (9 << 27) | (sr & 0x07FFFFFF)
        extra_waves.append((sr_f, len(pcm), doff, len(raw), ps3_mb))
        extra_details.append({"idx": idx, "label": label, "sr": sr, "samples": len(pcm), "vol_mb": ps3_mb})

    while len(pcm_chunks) & 0xF:
        pcm_chunks.append(0)

    db_payload_sz = len(pcm_chunks)
    out_db = struct.pack("<4s4sI", b"_DBW", b"0000", 12 + db_payload_sz) + bytes(pcm_chunks)
    out_hb = append_hbw_waves(pc_hb, extra_waves, db_payload_sz)

    return out_hb, out_db, {
        "bank": 3,
        "entries": cnt + len(extra_waves),
        "hit_sfx_verified": checked,
        "max_mb_diff": max_mb_diff,
        "appended_sp_waves": extra_details,
        "hdr_bytes": len(out_hb),
        "dat_bytes": len(out_db),
        "dat_overridden": True,
    }


def build_ps3_bank5(pc_seidx: bytes, pc_sebin: bytes, ps3_seidx: bytes, ps3_sebin: bytes) -> Tuple[bytes, bytes, dict]:
    pc_hb, pc_db = extract_pc_bank_raw(pc_seidx, pc_sebin, 5)
    ps3_b5 = parse_ps3_bank(ps3_seidx, ps3_sebin, 5)
    cnt = struct.unpack_from("<H", pc_hb, 14)[0]
    offs = struct.unpack_from(f"<{cnt}I", pc_hb, 20)

    out_hb = bytearray(pc_hb)
    pcm_chunks = bytearray()
    replaced_info = []
    vol_deltas = []

    for i in range(cnt):
        base = 12 + offs[i]
        _, _, nw = struct.unpack_from("<HBB", pc_hb, base)
        if nw != 1:
            raise ValueError(f"Bank 5 entry {i}: unexpected nWaveCount={nw}")
        wb = base + 4
        sr_f, ba, ch, lstart, nsam, doff, dbytes, llen, lflag, pad, vol_mb, u32, pan = struct.unpack_from(
            "<IHHIIIII B B h H h", pc_hb, wb
        )
        if ba != 2:
            raise ValueError(f"Bank 5 entry {i}: unexpected block_align={ba}")

        pc_raw = pc_db[12 + doff : 12 + doff + dbytes]
        pc_pcm = list(struct.unpack(f"<{len(pc_raw) // 2}h", pc_raw))
        _, ps3_mb, ps3_pcm = get_ps3_prog_wave(ps3_b5, i)

        while len(pcm_chunks) & 0xF:
            pcm_chunks.append(0)
        new_doff = len(pcm_chunks)

        if i in PS3_BANK5_REPLACED_WAVES and ps3_pcm:
            new_raw = struct.pack(f"<{len(ps3_pcm)}h", *ps3_pcm)
            new_nsam = len(ps3_pcm)
            new_dbytes = len(new_raw)
            new_vol_mb = clamp_mb(ps3_mb)
            pcm_chunks.extend(new_raw)
            replaced_info.append({
                "idx": i,
                "se_id": 100 + i,
                "pc_samples": nsam,
                "ps3_samples": new_nsam,
                "pc_vol_mb": vol_mb,
                "ps3_vol_mb": new_vol_mb,
            })
        else:
            pcm_chunks.extend(pc_raw)
            new_nsam = nsam
            new_dbytes = dbytes
            if ps3_pcm and pc_pcm:
                pc_eff = pcm_rms_db(pc_pcm) + vol_mb / 100.0
                ps3_eff = pcm_rms_db(ps3_pcm) + ps3_mb / 100.0
                delta_mb = int(round((ps3_eff - pc_eff) * 100.0))
                new_vol_mb = clamp_mb(vol_mb + delta_mb)
            else:
                new_vol_mb = vol_mb

        vol_deltas.append(new_vol_mb - vol_mb)
        struct.pack_into(
            "<IHHIIIII B B h H h",
            out_hb,
            wb,
            sr_f, ba, ch, lstart, new_nsam, new_doff, new_dbytes, llen, lflag, pad, new_vol_mb, u32, pan,
        )

    while len(pcm_chunks) & 0xF:
        pcm_chunks.append(0)

    db_payload_sz = len(pcm_chunks)
    out_db = struct.pack("<4s4sI", b"_DBW", b"0000", 12 + db_payload_sz) + bytes(pcm_chunks)
    struct.pack_into("<I", out_hb, 16, db_payload_sz)

    return bytes(out_hb), out_db, {
        "bank": 5,
        "entries": cnt,
        "replaced_waves": replaced_info,
        "avg_vol_delta_mb": round(sum(vol_deltas) / len(vol_deltas), 1),
        "min_vol_delta_mb": min(vol_deltas),
        "max_vol_delta_mb": max(vol_deltas),
        "hdr_bytes": len(out_hb),
        "dat_bytes": len(out_db),
    }


def build_ps3_bank10_hdr(pc_seidx: bytes, pc_sebin: bytes, ps3_seidx: bytes, ps3_sebin: bytes) -> Tuple[bytes, dict]:
    pc_hb, _ = extract_pc_bank_raw(pc_seidx, pc_sebin, 10)
    ps3_b10 = parse_ps3_bank(ps3_seidx, ps3_sebin, 10)
    cnt = struct.unpack_from("<H", pc_hb, 14)[0]
    offs = struct.unpack_from(f"<{cnt}I", pc_hb, 20)

    out_hb = bytearray(pc_hb)
    adjusted = []
    for i in (22, 23, 24, 25):
        wb = 12 + offs[i] + 4
        vol_mb = struct.unpack_from("<h", pc_hb, wb + 30)[0]
        _, ps3_mb, _ = get_ps3_prog_wave(ps3_b10, i)
        new_mb = clamp_mb(ps3_mb)
        if new_mb != vol_mb:
            struct.pack_into("<h", out_hb, wb + 30, new_mb)
            adjusted.append({"idx": i, "se_id": 260 + i, "old_mb": vol_mb, "new_mb": new_mb})

    return bytes(out_hb), {
        "bank": 10,
        "entries": cnt,
        "adjusted": adjusted,
        "hdr_bytes": len(out_hb),
        "dat_overridden": False,
    }


def _encode_ps2_pcm_for_pc(pcm: List[int], sr: int, hi5_flags: int) -> Tuple[int, int, bytes]:
    if sr == 16000:
        pcm_out = upsample_3x_kaiser_sinc(pcm)
        out_sr = 48000
    else:
        pcm_out = pcm
        out_sr = sr
    raw = struct.pack(f"<{len(pcm_out)}h", *pcm_out)
    sr_f = (hi5_flags << 27) | (out_sr & 0x07FFFFFF)
    return sr_f, len(pcm_out), raw


def build_ps2_bank3(pc_seidx: bytes, pc_sebin: bytes, ps2_se: Ps2LinkSeReader) -> Tuple[bytes, bytes, dict]:
    pc_hb, pc_db = extract_pc_bank_raw(pc_seidx, pc_sebin, 3)
    ps2_b3 = parse_ps2_iecs_bank(*ps2_se.read_bank_raw(3))
    cnt = struct.unpack_from("<H", pc_hb, 14)[0]
    offs = struct.unpack_from(f"<{cnt}I", pc_hb, 20)

    out_hb = bytearray(pc_hb)
    pcm_chunks = bytearray()
    stats = {
        "bank": 3,
        "entries": cnt,
        "ps2_hit_waves": 0,
        "ps2_combat_waves": 0,
        "pc_kept_calibrated": 0,
        "pc_kept_missing": 0,
        "empty_slots": 0,
        "hit_sfx_details": [],
    }

    for i in range(cnt):
        base = 12 + offs[i]
        _, _, nw = struct.unpack_from("<HBB", pc_hb, base)
        if nw == 0:
            stats["empty_slots"] += 1
            continue
        if nw != 1:
            raise ValueError(f"PS2 Bank 3 entry {i}: unexpected nWaveCount={nw}")
        wb = base + 4
        sr_f, ba, ch, lstart, nsam, doff, dbytes, llen, lflag, pad, vol_mb, u32, pan = struct.unpack_from(
            "<IHHIIIII B B h H h", pc_hb, wb
        )
        pc_sr = sr_f & 0x07FFFFFF
        hi5 = sr_f >> 27
        pc_raw = pc_db[12 + doff : 12 + doff + dbytes]
        pc_pcm = list(struct.unpack(f"<{len(pc_raw) // 2}h", pc_raw))
        pc_dur = nsam / pc_sr if pc_sr else 0.0
        pc_eff = pcm_rms_db(pc_pcm) + vol_mb / 100.0

        while len(pcm_chunks) & 0xF:
            pcm_chunks.append(0)
        new_doff = len(pcm_chunks)

        p2 = get_ps2_prog_wave(ps2_b3, i)
        use_ps2_wave = False
        calibrate_pc = False

        if p2 is not None and p2["pcm"]:
            p2_dur = len(p2["pcm"]) / p2["sr"]
            dur_ratio = p2_dur / pc_dur if pc_dur > 0 else 0.0
            ec = envelope_corr(pc_pcm, pc_sr, p2["pcm"], p2["sr"])
            if 10 <= i <= 26:
                use_ps2_wave = True
            elif lflag == 0 and ec >= 0.80 and 0.85 <= dur_ratio <= 1.15:
                use_ps2_wave = True
            else:
                calibrate_pc = True

        if use_ps2_wave and p2 is not None:
            new_sr_f, new_nsam, new_raw = _encode_ps2_pcm_for_pc(p2["pcm"], p2["sr"], hi5)
            new_dbytes = len(new_raw)
            new_vol_mb = p2["vol_mb"]
            new_lstart, new_llen, new_lflag = 0, 0, 0
            pcm_chunks.extend(new_raw)
            if 10 <= i <= 26:
                stats["ps2_hit_waves"] += 1
                p2_eff = pcm_rms_db(p2["pcm"]) + new_vol_mb / 100.0
                stats["hit_sfx_details"].append({
                    "idx": i,
                    "se_id": 17 + i,
                    "ps2_sr": p2["sr"],
                    "out_sr": new_sr_f & 0x07FFFFFF,
                    "out_samples": new_nsam,
                    "pc_eff_db": round(pc_eff, 2),
                    "ps2_eff_db": round(p2_eff, 2),
                    "delta_db": round(p2_eff - pc_eff, 2),
                    "vol_mb": new_vol_mb,
                })
            else:
                stats["ps2_combat_waves"] += 1
        else:
            new_sr_f, new_nsam, new_dbytes = sr_f, nsam, dbytes
            new_lstart, new_llen, new_lflag = lstart, llen, lflag
            pcm_chunks.extend(pc_raw)
            if calibrate_pc and p2 is not None:
                p2_eff = pcm_rms_db(p2["pcm"]) + p2["vol_mb"] / 100.0
                delta_mb = int(round((p2_eff - pc_eff) * 100.0))
                new_vol_mb = clamp_mb(vol_mb + delta_mb)
                stats["pc_kept_calibrated"] += 1
            else:
                new_vol_mb = vol_mb
                stats["pc_kept_missing"] += 1

        struct.pack_into(
            "<IHHIIIII B B h H h",
            out_hb,
            wb,
            new_sr_f, ba, ch, new_lstart, new_nsam, new_doff, new_dbytes, new_llen, new_lflag, pad, new_vol_mb, u32, pan,
        )

    extra_waves: List[Tuple[int, int, int, int, int]] = []
    extra_details = []
    for idx, label in ((81, "ZhangHe_Claw_0xF5"), (82, "Yueying_Bladebow_0xF6")):
        p2 = get_ps2_prog_wave(ps2_b3, idx)
        if p2 is None or not p2["pcm"]:
            raise RuntimeError(f"PS2 Bank 3 missing Wave {idx} ({label})!")
        while len(pcm_chunks) & 0xF:
            pcm_chunks.append(0)
        doff = len(pcm_chunks)
        new_sr_f, new_nsam, new_raw = _encode_ps2_pcm_for_pc(p2["pcm"], p2["sr"], 9)
        pcm_chunks.extend(new_raw)
        extra_waves.append((new_sr_f, new_nsam, doff, len(new_raw), p2["vol_mb"]))
        extra_details.append({
            "idx": idx,
            "label": label,
            "ps2_sr": p2["sr"],
            "out_sr": new_sr_f & 0x07FFFFFF,
            "out_samples": new_nsam,
            "vol_mb": p2["vol_mb"],
        })

    while len(pcm_chunks) & 0xF:
        pcm_chunks.append(0)

    db_payload_sz = len(pcm_chunks)
    out_db = struct.pack("<4s4sI", b"_DBW", b"0000", 12 + db_payload_sz) + bytes(pcm_chunks)
    final_hb = append_hbw_waves(bytes(out_hb), extra_waves, db_payload_sz)
    stats["entries"] = cnt + len(extra_waves)
    stats["appended_sp_waves"] = extra_details
    stats["hdr_bytes"] = len(final_hb)
    stats["dat_bytes"] = len(out_db)
    return final_hb, out_db, stats


def build_ps2_bank5_hdr(
    ps3_b5_hb: bytes,
    ps3_b5_db: bytes,
    ps2_se: Ps2LinkSeReader,
) -> Tuple[bytes, dict]:
    ps2_b5 = parse_ps2_iecs_bank(*ps2_se.read_bank_raw(5))
    cnt = struct.unpack_from("<H", ps3_b5_hb, 14)[0]
    offs = struct.unpack_from(f"<{cnt}I", ps3_b5_hb, 20)

    out_hb = bytearray(ps3_b5_hb)
    ps2_exact_deltas: List[float] = []
    ps2_eff_map: Dict[int, float] = {}
    for i in range(cnt):
        wb = 12 + offs[i] + 4
        _, _, _, _, _, doff, dbytes, _, _, _, ps3_vol_mb, _, _ = struct.unpack_from("<IHHIIIII B B h H h", ps3_b5_hb, wb)
        raw = ps3_b5_db[12 + doff : 12 + doff + dbytes]
        pcm = list(struct.unpack(f"<{len(raw) // 2}h", raw))
        ps3_eff = pcm_rms_db(pcm) + ps3_vol_mb / 100.0
        p2 = get_ps2_prog_wave(ps2_b5, i)
        if p2 is not None and p2["pcm"] and i not in PS3_BANK5_REPLACED_WAVES:
            p2_eff = pcm_rms_db(p2["pcm"]) + p2["vol_mb"] / 100.0
            ps2_eff_map[i] = p2_eff
            ps2_exact_deltas.append(p2_eff - ps3_eff)

    avg_ps2_vs_ps3_db = sum(ps2_exact_deltas) / len(ps2_exact_deltas) if ps2_exact_deltas else -3.5
    avg_ps2_vs_ps3_mb = int(round(avg_ps2_vs_ps3_db * 100.0))

    vol_deltas_vs_ps3: List[int] = []
    exact_matched = 0
    for i in range(cnt):
        wb = 12 + offs[i] + 4
        _, _, _, _, _, doff, dbytes, _, _, _, ps3_vol_mb, _, _ = struct.unpack_from("<IHHIIIII B B h H h", ps3_b5_hb, wb)
        raw = ps3_b5_db[12 + doff : 12 + doff + dbytes]
        pcm = list(struct.unpack(f"<{len(raw) // 2}h", raw))
        rms = pcm_rms_db(pcm)
        if i in ps2_eff_map:
            new_vol_mb = clamp_mb(int(round((ps2_eff_map[i] - rms) * 100.0)))
            exact_matched += 1
        else:
            new_vol_mb = clamp_mb(ps3_vol_mb + avg_ps2_vs_ps3_mb)
        struct.pack_into("<h", out_hb, wb + 30, new_vol_mb)
        vol_deltas_vs_ps3.append(new_vol_mb - ps3_vol_mb)

    return bytes(out_hb), {
        "bank": 5,
        "entries": cnt,
        "shares_dat_vid": VID_PS3_BANK5_DAT,
        "ps2_exact_matched": exact_matched,
        "avg_delta_vs_ps3_mb": round(sum(vol_deltas_vs_ps3) / len(vol_deltas_vs_ps3), 1),
        "fallback_delta_mb": avg_ps2_vs_ps3_mb,
        "hdr_bytes": len(out_hb),
        "dat_overridden": False,
    }


def build_ps2_bank10(pc_seidx: bytes, pc_sebin: bytes, ps2_se: Ps2LinkSeReader) -> Tuple[bytes, bytes, dict]:
    pc_hb, pc_db = extract_pc_bank_raw(pc_seidx, pc_sebin, 10)
    cnt = struct.unpack_from("<H", pc_hb, 14)[0]
    offs = struct.unpack_from(f"<{cnt}I", pc_hb, 20)

    ps2_union: Dict[int, dict] = {}
    for sb in range(129, min(157, ps2_se.bank_count)):
        bk = parse_ps2_iecs_bank(*ps2_se.read_bank_raw(sb))
        for k in range(cnt):
            if k not in ps2_union:
                w = get_ps2_prog_wave(bk, k)
                if w is not None and w["pcm"]:
                    w["source_bank"] = sb
                    ps2_union[k] = w
        if len(ps2_union) == cnt:
            break

    out_hb = bytearray(pc_hb)
    pcm_chunks = bytearray()
    prop_hit_details = []
    gimmicks_calibrated = 0

    for i in range(cnt):
        base = 12 + offs[i]
        _, _, nw = struct.unpack_from("<HBB", pc_hb, base)
        if nw == 0:
            continue
        wb = base + 4
        sr_f, ba, ch, lstart, nsam, doff, dbytes, llen, lflag, pad, vol_mb, u32, pan = struct.unpack_from(
            "<IHHIIIII B B h H h", pc_hb, wb
        )
        pc_sr = sr_f & 0x07FFFFFF
        hi5 = sr_f >> 27
        pc_raw = pc_db[12 + doff : 12 + doff + dbytes]
        pc_pcm = list(struct.unpack(f"<{len(pc_raw) // 2}h", pc_raw))
        pc_eff = pcm_rms_db(pc_pcm) + vol_mb / 100.0

        while len(pcm_chunks) & 0xF:
            pcm_chunks.append(0)
        new_doff = len(pcm_chunks)

        p2 = ps2_union.get(i)
        if 22 <= i <= 25 and p2 is not None:
            new_sr_f, new_nsam, new_raw = _encode_ps2_pcm_for_pc(p2["pcm"], p2["sr"], hi5)
            new_dbytes = len(new_raw)
            new_vol_mb = p2["vol_mb"]
            new_lstart, new_llen, new_lflag = 0, 0, 0
            pcm_chunks.extend(new_raw)
            p2_eff = pcm_rms_db(p2["pcm"]) + new_vol_mb / 100.0
            prop_hit_details.append({
                "idx": i,
                "se_id": 260 + i,
                "source_bank": p2["source_bank"],
                "ps2_sr": p2["sr"],
                "out_sr": new_sr_f & 0x07FFFFFF,
                "pc_eff_db": round(pc_eff, 2),
                "ps2_eff_db": round(p2_eff, 2),
                "delta_db": round(p2_eff - pc_eff, 2),
                "vol_mb": new_vol_mb,
            })
        else:
            new_sr_f, new_nsam, new_dbytes = sr_f, nsam, dbytes
            new_lstart, new_llen, new_lflag = lstart, llen, lflag
            pcm_chunks.extend(pc_raw)
            if p2 is not None and envelope_corr(pc_pcm, pc_sr, p2["pcm"], p2["sr"]) >= 0.85:
                p2_eff = pcm_rms_db(p2["pcm"]) + p2["vol_mb"] / 100.0
                delta_mb = int(round((p2_eff - pc_eff) * 100.0))
                new_vol_mb = clamp_mb(vol_mb + delta_mb)
                if new_vol_mb != vol_mb:
                    gimmicks_calibrated += 1
            else:
                new_vol_mb = vol_mb

        struct.pack_into(
            "<IHHIIIII B B h H h",
            out_hb,
            wb,
            new_sr_f, ba, ch, new_lstart, new_nsam, new_doff, new_dbytes, new_llen, new_lflag, pad, new_vol_mb, u32, pan,
        )

    while len(pcm_chunks) & 0xF:
        pcm_chunks.append(0)

    db_payload_sz = len(pcm_chunks)
    out_db = struct.pack("<4s4sI", b"_DBW", b"0000", 12 + db_payload_sz) + bytes(pcm_chunks)
    struct.pack_into("<I", out_hb, 16, db_payload_sz)

    return bytes(out_hb), out_db, {
        "bank": 10,
        "entries": cnt,
        "prop_hits": prop_hit_details,
        "gimmicks_calibrated": gimmicks_calibrated,
        "ps2_union_covered": len(ps2_union),
        "hdr_bytes": len(out_hb),
        "dat_bytes": len(out_db),
    }


def main() -> int:
    ap = argparse.ArgumentParser(description="Build Layer 1 neutral audio_sfx.portpak (PS3 + PS2 combat SFX)")
    ap.add_argument("--pc-dir", type=Path, default=DEFAULT_PC_TW_DIR)
    ap.add_argument("--ps3-dir", type=Path, default=DEFAULT_PS3_TW_DIR)
    ap.add_argument("--ps2-dir", type=Path, default=DEFAULT_PS2_TW_DIR)
    ap.add_argument("--out-pak", type=Path, default=DEFAULT_OUT_PAK)
    ap.add_argument("--manifest", type=Path, default=DEFAULT_MANIFEST)
    ap.add_argument("--lz4", action="store_true", help="Compress entries with LZ4 (default: raw zero-CPU)")
    args = ap.parse_args()

    t0 = time.perf_counter()
    with (
        open_pc_linkdata_canonical(args.pc_dir) as pc_ld,
        open_ps3_linkdata_canonical(args.ps3_dir) as ps3_ld,
        open_ps2_linkdata_canonical(args.ps2_dir) as ps2_ld,
        Ps2LinkSeReader(ps2_ld) as ps2_se,
    ):
        print(
            f"[1/5] Reading PC ({pc_ld.region}), PS3 Empires ({ps3_ld.region}) & "
            f"PS2 Special ({ps2_ld.region}) SE archives..."
        )
        pc_seidx, pc_sebin = pc_ld.load(1), pc_ld.load(2)
        ps3_seidx, ps3_sebin = ps3_ld.load(1), ps3_ld.load(2)

        print("[2/5] Building Profile 1 (PS3 Empires: VID 3500..3504; Bank 3 = 83 waves incl. 0xF5/0xF6)...")
        p1_b3_hdr, p1_b3_dat, p1_b3_info = build_ps3_bank3(pc_seidx, pc_sebin, ps3_seidx, ps3_sebin)
        p1_b5_hdr, p1_b5_dat, p1_b5_info = build_ps3_bank5(pc_seidx, pc_sebin, ps3_seidx, ps3_sebin)
        p1_b10_hdr, p1_b10_info = build_ps3_bank10_hdr(pc_seidx, pc_sebin, ps3_seidx, ps3_sebin)

        print("[3/5] Building Profile 2 (PS2 Special [DEFAULT]: VID 3520..3522, 3524..3525)...")
        p2_b3_hdr, p2_b3_dat, p2_b3_info = build_ps2_bank3(pc_seidx, pc_sebin, ps2_se)
        p2_b5_hdr, p2_b5_info = build_ps2_bank5_hdr(p1_b5_hdr, p1_b5_dat, ps2_se)
        p2_b10_hdr, p2_b10_dat, p2_b10_info = build_ps2_bank10(pc_seidx, pc_sebin, ps2_se)

        pak_entries: Dict[int, bytes] = {
            VID_PS3_BANK3_HDR: p1_b3_hdr,
            VID_PS3_BANK3_DAT: p1_b3_dat,
            VID_PS3_BANK5_HDR: p1_b5_hdr,
            VID_PS3_BANK5_DAT: p1_b5_dat,
            VID_PS3_BANK10_HDR: p1_b10_hdr,
            VID_PS2_BANK3_HDR: p2_b3_hdr,
            VID_PS2_BANK3_DAT: p2_b3_dat,
            VID_PS2_BANK5_HDR: p2_b5_hdr,
            VID_PS2_BANK10_HDR: p2_b10_hdr,
            VID_PS2_BANK10_DAT: p2_b10_dat,
        }

        print(f"[4/5] Writing {args.out_pak} ({len(pak_entries)} entries)...")
        args.out_pak.parent.mkdir(parents=True, exist_ok=True)
        write_portpak(args.out_pak, pak_entries, use_lz4=args.lz4)
        verify_portpak(args.out_pak)

        manifest = {
            "built_at": time.strftime("%Y-%m-%d %H:%M:%S"),
            "pak_file": args.out_pak.name,
            "pak_bytes": args.out_pak.stat().st_size,
            "pak_sha256": hashlib.sha256(args.out_pak.read_bytes()).hexdigest(),
            "sources": {
                "pc_region": pc_ld.region,
                "ps2_region": ps2_ld.region,
                "ps3_region": ps3_ld.region,
            },
            "default_profile": 2,
            "profiles": {
                "0": {"name": "Vanilla PC", "vid_range": None},
                "1": {
                    "name": "PS3 Empires",
                    "vid_range": [VID_PS3_BANK3_HDR, VID_PS3_BANK3_DAT],
                    "bank3": p1_b3_info,
                    "bank5": p1_b5_info,
                    "bank10": p1_b10_info,
                },
                "2": {
                    "name": "PS2 Special",
                    "vid_range": [VID_PS2_BANK3_HDR, VID_PS2_BANK10_DAT],
                    "bank5_shared_dat_vid": VID_PS3_BANK5_DAT,
                    "bank3": p2_b3_info,
                    "bank5": p2_b5_info,
                    "bank10": p2_b10_info,
                },
            },
            "entries": [
                {
                    "vid": vid,
                    "bytes": len(blob),
                    "sha256": hashlib.sha256(blob).hexdigest(),
                }
                for vid, blob in sorted(pak_entries.items())
            ],
        }
        args.manifest.parent.mkdir(parents=True, exist_ok=True)
        args.manifest.write_text(json.dumps(manifest, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
        dt = time.perf_counter() - t0
        print(
            f"[5/5] Done in {dt:.2f}s | {args.out_pak.name} = "
            f"{args.out_pak.stat().st_size / (1024*1024):.2f} MB ({len(pak_entries)} entries)"
        )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
