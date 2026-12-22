#!/usr/bin/env python3
"""
common_readers.py - Shared, self-contained archive, texture, audio & container
primitives for _sm5mod multi-language PortMod offline asset builders.

Zero write access to _portmod/ or original game directories.
"""

from __future__ import annotations

import hashlib
import json
import struct
import subprocess
import threading
import zlib
from pathlib import Path
from typing import Dict, List, Optional, Tuple, Union

try:
    from .common_constants import (
        EXTRA_BIG5_CODES,
        PC_REGION_PROFILES,
        PC_TW_ENTRY_COUNT,
        PS2_REGION_PROFILES,
        PS3_BULLET_MODEL_TO_PC,
        PS3_REGION_PROFILES,
        PS3_TW_ENTRY_COUNT,
        PSP_REGION_PROFILES,
        TW_STOCK_BIG5_COUNT,
        TW_STOCK_BIG5_TABLE_RVA,
        map_pc_tw_id_to_region,
        map_ps3_tw_id_to_region,
    )
    from .iso_source import (
        EncryptedPs3IsoError,
        IsoError,
        VirtualSource,
        validate_ps3_source_decrypted,
    )
except ImportError:
    from common_constants import (
        EXTRA_BIG5_CODES,
        PC_REGION_PROFILES,
        PC_TW_ENTRY_COUNT,
        PS2_REGION_PROFILES,
        PS3_BULLET_MODEL_TO_PC,
        PS3_REGION_PROFILES,
        PS3_TW_ENTRY_COUNT,
        PSP_REGION_PROFILES,
        TW_STOCK_BIG5_COUNT,
        TW_STOCK_BIG5_TABLE_RVA,
        map_pc_tw_id_to_region,
        map_ps3_tw_id_to_region,
    )
    from iso_source import (
        EncryptedPs3IsoError,
        IsoError,
        VirtualSource,
        validate_ps3_source_decrypted,
    )

# ============================================================================
# .portpak v1 format (matches src/vfs/vfs_portpak.c byte-for-byte)
# ============================================================================

PORT_PAK_MAGIC = b"SM5PPAK1"
PORT_PAK_VERSION = 1
PORT_PAK_HEADER_FMT = "<8sIIIIQ"
PORT_PAK_ENTRY_FMT = "<IIIIQII"
PORT_PAK_HEADER_SIZE = struct.calcsize(PORT_PAK_HEADER_FMT)
PORT_PAK_ENTRY_SIZE = struct.calcsize(PORT_PAK_ENTRY_FMT)

PORT_PAK_FLAG_RAW = 0
PORT_PAK_FLAG_LZ4 = 1

RESERVED_LO = 1571
RESERVED_HI = 1999
MAX_SLOTS = 4096

assert PORT_PAK_HEADER_SIZE == 32
assert PORT_PAK_ENTRY_SIZE == 32


def validate_virtual_id(vid: int, stock_count: int = RESERVED_LO) -> None:
    """Validate a .portpak entry ID against target EXE stock_count (TW=1571, EN=1572)."""
    if not (0 <= vid < MAX_SLOTS):
        raise ValueError(f"virtual_id {vid} out of range [0, {MAX_SLOTS - 1}]")
    if stock_count <= vid <= RESERVED_HI:
        raise ValueError(
            f"virtual_id {vid} is in reserved native tail range [{stock_count}..{RESERVED_HI}]"
        )


def lz4_compress_raw_block(data: bytes) -> bytes:
    """Pure-Python LZ4 raw block encoder decodable by port_lz4_decompress_safe."""
    n = len(data)
    if n == 0:
        return b""
    out = bytearray()
    ht: Dict[bytes, int] = {}
    anchor = 0
    i = 0
    mflimit = n - 12
    matchlimit = n - 5

    def emit_len(val: int) -> None:
        while val >= 255:
            out.append(255)
            val -= 255
        out.append(val)

    while i < mflimit:
        key = data[i : i + 4]
        prev = ht.get(key)
        ht[key] = i
        if prev is not None and 0 < (i - prev) <= 0xFFFF and data[prev : prev + 4] == key:
            mlen = 4
            while i + mlen < matchlimit and data[prev + mlen] == data[i + mlen]:
                mlen += 1
            lit_len = i - anchor
            lit_tok = 15 if lit_len >= 15 else lit_len
            mat_tok = 15 if (mlen - 4) >= 15 else (mlen - 4)
            out.append((lit_tok << 4) | mat_tok)
            if lit_len >= 15:
                emit_len(lit_len - 15)
            if lit_len:
                out.extend(data[anchor:i])
            off = i - prev
            out.append(off & 0xFF)
            out.append((off >> 8) & 0xFF)
            if (mlen - 4) >= 15:
                emit_len((mlen - 4) - 15)
            i += mlen
            anchor = i
        else:
            i += 1

    lit_len = n - anchor
    lit_tok = 15 if lit_len >= 15 else lit_len
    out.append(lit_tok << 4)
    if lit_len >= 15:
        emit_len(lit_len - 15)
    out.extend(data[anchor:n])
    return bytes(out)


def lz4_decompress_raw_block(src: bytes, uncomp_size: int) -> bytes:
    """Pure-Python LZ4 raw block decoder for self-verification."""
    out = bytearray()
    ip = 0
    n = len(src)
    while ip < n:
        token = src[ip]
        ip += 1
        lit_len = token >> 4
        if lit_len == 15:
            while True:
                s = src[ip]
                ip += 1
                lit_len += s
                if s != 255:
                    break
        out.extend(src[ip : ip + lit_len])
        ip += lit_len
        if ip >= n:
            break
        off = src[ip] | (src[ip + 1] << 8)
        ip += 2
        if off == 0 or off > len(out):
            raise ValueError(f"LZ4 corrupt offset {off}")
        mlen = (token & 0x0F) + 4
        if (token & 0x0F) == 15:
            while True:
                s = src[ip]
                ip += 1
                mlen += s
                if s != 255:
                    break
        start = len(out) - off
        for k in range(mlen):
            out.append(out[start + k])
    if len(out) != uncomp_size:
        raise ValueError(f"LZ4 size mismatch: got {len(out)}, expected {uncomp_size}")
    return bytes(out)


def write_portpak(
    out_path: Path,
    entries: Dict[int, bytes],
    use_lz4: bool = False,
    stock_count: int = RESERVED_LO,
) -> dict:
    """Write a sorted .portpak v1 archive from {virtual_id: raw_bytes}."""
    for vid in entries:
        validate_virtual_id(vid, stock_count=stock_count)

    sorted_ids = sorted(entries.keys())
    entry_count = len(sorted_ids)
    index_offset = PORT_PAK_HEADER_SIZE
    data_cursor = (index_offset + entry_count * PORT_PAK_ENTRY_SIZE + 15) & ~15

    records: List[Tuple[int, int, int, int, int, int, int]] = []
    payloads: List[Tuple[int, bytes]] = []
    total_uncomp = 0
    total_stored = 0

    for vid in sorted_ids:
        raw = entries[vid]
        uncomp_sz = len(raw)
        crc = zlib.crc32(raw) & 0xFFFFFFFF
        flags = PORT_PAK_FLAG_RAW
        stored = raw

        if use_lz4 and uncomp_sz >= 64:
            comp = lz4_compress_raw_block(raw)
            if len(comp) + 16 < uncomp_sz:
                flags = PORT_PAK_FLAG_LZ4
                stored = comp

        comp_sz = len(stored)
        off = data_cursor
        records.append((vid, flags, uncomp_sz, comp_sz, off, crc, 0))
        payloads.append((off, stored))
        data_cursor = (off + comp_sz + 15) & ~15
        total_uncomp += uncomp_sz
        total_stored += comp_sz

    out_path.parent.mkdir(parents=True, exist_ok=True)
    with open(out_path, "wb") as f:
        f.write(
            struct.pack(
                PORT_PAK_HEADER_FMT,
                PORT_PAK_MAGIC,
                PORT_PAK_VERSION,
                0,
                entry_count,
                index_offset,
                total_uncomp,
            )
        )
        for rec in records:
            f.write(struct.pack(PORT_PAK_ENTRY_FMT, *rec))
        for off, blob in payloads:
            cur = f.tell()
            if cur < off:
                f.write(b"\x00" * (off - cur))
            f.write(blob)

    return {
        "path": str(out_path),
        "entry_count": entry_count,
        "total_uncomp": total_uncomp,
        "total_stored": total_stored,
        "file_size": out_path.stat().st_size,
    }


def read_portpak_index(pak_path: Path) -> Tuple[tuple, List[tuple]]:
    with open(pak_path, "rb") as f:
        hdr_bytes = f.read(PORT_PAK_HEADER_SIZE)
        if len(hdr_bytes) != PORT_PAK_HEADER_SIZE:
            raise ValueError(f"File too small for .portpak header: {pak_path}")
        hdr = struct.unpack(PORT_PAK_HEADER_FMT, hdr_bytes)
        magic, ver, _flags, entry_count, index_offset, _total_uncomp = hdr
        if magic != PORT_PAK_MAGIC or ver != PORT_PAK_VERSION:
            raise ValueError(f"Bad magic/version in {pak_path}: {magic!r} v{ver}")
        f.seek(index_offset)
        entries = []
        for _ in range(entry_count):
            eb = f.read(PORT_PAK_ENTRY_SIZE)
            if len(eb) != PORT_PAK_ENTRY_SIZE:
                raise ValueError(f"Truncated entry table in {pak_path}")
            entries.append(struct.unpack(PORT_PAK_ENTRY_FMT, eb))
        return hdr, entries


def read_portpak_entry(pak_path: Path, target_vid: int) -> bytes:
    """Read and decompress a single entry by virtual_id from a .portpak archive."""
    _hdr, entries = read_portpak_index(pak_path)
    for vid, eflags, uncomp_sz, comp_sz, off, crc, _res in entries:
        if vid == target_vid:
            with open(pak_path, "rb") as f:
                f.seek(off)
                blob = f.read(comp_sz)
            raw = lz4_decompress_raw_block(blob, uncomp_sz) if (eflags & PORT_PAK_FLAG_LZ4) else blob
            calc_crc = zlib.crc32(raw) & 0xFFFFFFFF
            if calc_crc != crc:
                raise ValueError(f"{pak_path} id={vid} CRC mismatch: {calc_crc:#010x} != {crc:#010x}")
            return raw
    raise KeyError(f"virtual_id {target_vid} not found in {pak_path}")


def read_all_portpak_entries(pak_path: Path, stock_count: int = RESERVED_LO) -> Dict[int, bytes]:
    """Read, verify CRC32, and return {vid: raw_bytes} for all entries in a .portpak."""
    _hdr, entries = read_portpak_index(pak_path)
    fsz = pak_path.stat().st_size
    prev_vid = -1
    out: Dict[int, bytes] = {}
    with open(pak_path, "rb") as f:
        for idx, (vid, eflags, uncomp_sz, comp_sz, off, crc, _res) in enumerate(entries):
            validate_virtual_id(vid, stock_count=stock_count)
            if vid <= prev_vid:
                raise ValueError(f"{pak_path}: entries not strictly sorted at {idx}: {vid} <= {prev_vid}")
            prev_vid = vid
            if off + comp_sz > fsz:
                raise ValueError(f"{pak_path}: entry {vid} payload OOB ({off}+{comp_sz} > {fsz})")
            f.seek(off)
            blob = f.read(comp_sz)
            if eflags & PORT_PAK_FLAG_LZ4:
                raw = lz4_decompress_raw_block(blob, uncomp_sz)
            else:
                if comp_sz != uncomp_sz:
                    raise ValueError(f"{pak_path}: RAW entry {vid} comp_sz != uncomp_sz")
                raw = blob
            calc_crc = zlib.crc32(raw) & 0xFFFFFFFF
            if calc_crc != crc:
                raise ValueError(f"{pak_path}: CRC mismatch on id={vid}: {calc_crc:#010x} != {crc:#010x}")
            out[vid] = raw
    return out


def verify_portpak(pak_path: Path, stock_count: int = RESERVED_LO) -> int:
    return len(read_all_portpak_entries(pak_path, stock_count=stock_count))


# ============================================================================
# LZP2 compression / decompression
# ============================================================================

def lzp2_decompress(src: bytes) -> bytes:
    if len(src) < 16 or src[:4] != b"LZP2":
        return src
    _ver, uncomp_sz, _comp_sz = struct.unpack_from("<III", src, 4)
    out = bytearray()
    ip = 16
    n = len(src)
    while ip < n:
        ctrl = src[ip]
        ip += 1
        if ctrl == 0:
            break
        if ctrl & 0x80:
            nxt = src[ip]
            ip += 1
            dist = (nxt | ((ctrl & 7) << 8)) + 1
            cnt = ((ctrl >> 3) & 0xF) + 3
            s = len(out) - dist
            if s < 0:
                raise ValueError(f"LZP2 corrupt back-ref dist={dist} out_len={len(out)}")
            if cnt <= dist:
                out.extend(out[s : s + cnt])
            else:
                for k in range(cnt):
                    out.append(out[s + k])
        elif ctrl & 0x40:
            low = src[ip]
            fill = src[ip + 1]
            ip += 2
            run = ((ctrl & 0x3F) << 8) + low + 4
            out.extend(bytes([fill]) * run)
        else:
            out.extend(src[ip : ip + ctrl])
            ip += ctrl
    if len(out) != uncomp_sz:
        raise ValueError(f"LZP2 size mismatch: got {len(out)}, expected {uncomp_sz}")
    return bytes(out)


def lzp2_compress(data: bytes) -> bytes:
    """Fast, exact LZP2 encoder (RLE + literals) compatible with DW6/SM5 LZP2 decoder."""
    n = len(data)
    out = bytearray()
    i = 0
    while i < n:
        b = data[i]
        if i + 3 < n and data[i + 1] == b and data[i + 2] == b and data[i + 3] == b:
            j = i + 4
            limit = min(n, i + 16387)
            while j < limit and data[j] == b:
                j += 1
            run = j - i - 4
            out.append(0x40 | ((run >> 8) & 0x3F))
            out.append(run & 0xFF)
            out.append(b)
            i = j
        else:
            start = i
            limit = min(n, i + 63)
            i += 1
            while i < limit:
                c = data[i]
                if i + 3 < n and data[i + 1] == c and data[i + 2] == c and data[i + 3] == c:
                    break
                i += 1
            ln = i - start
            out.append(ln)
            out.extend(data[start:i])
    out.append(0x00)
    hdr_and_body_len = 16 + len(out)
    pad = (-hdr_and_body_len) & 0xF
    if pad:
        out.extend(b"\x00" * pad)
    total_comp = 16 + len(out)
    hdr = struct.pack("<4sIII", b"LZP2", 0x3F8147AE, n, total_comp)
    res = hdr + bytes(out)
    check = lzp2_decompress(res)
    if check != data:
        raise RuntimeError(f"LZP2 round-trip verification failed: got {len(check)} != {len(data)}")
    return res


# ============================================================================
# PC / PS2 / PS3 LINKDATA archive readers (read-only, VirtualSource-enabled)
# ============================================================================

class PcLinkArchive:
    """Read-only reader for PC LINKDATA_<LANG>.IDX/BIN (e.g. LINKDATA_UK, LINKDATA_T)."""

    def __init__(self, game_source: Union[VirtualSource, Path, str], prefix: str = "LINKDATA_UK"):
        self.source = VirtualSource.from_any(game_source)
        self.prefix = prefix
        self.idx_name = f"{prefix}.IDX"
        self.bin_name = f"{prefix}.BIN"
        self.idx_path = self.source.local_path(self.idx_name)
        self.bin_path = self.source.local_path(self.bin_name)
        idx = self.source.read_bytes(self.idx_name)
        self.count = len(idx) // 12
        self.entries: List[Tuple[int, int, int, int]] = []
        off = 0
        for i in range(self.count):
            u, c, b = struct.unpack_from("<3I", idx, i * 12)
            self.entries.append((off, u, c, b))
            off += ((c if c else u) + 0x7FF) & ~0x7FF

    def _check_id(self, entry_id: int) -> None:
        if not (0 <= entry_id < self.count):
            raise IndexError(f"PcLinkArchive entry_id {entry_id} out of range [0, {self.count})")

    def entry_size(self, entry_id: int) -> int:
        self._check_id(entry_id)
        _off, u, _c, _b = self.entries[entry_id]
        return u

    def read_entry(self, entry_id: int, decompress: bool = True) -> bytes:
        self._check_id(entry_id)
        off, u, c, _b = self.entries[entry_id]
        sz = c if c else u
        if sz == 0:
            return b""
        raw = self.source.read_slice(self.bin_name, off, sz)
        if decompress and raw[:4] == b"LZP2":
            return lzp2_decompress(raw)
        return raw

    def read_entry_slice(self, entry_id: int, rel_off: int, size: int) -> bytes:
        """Read a byte slice [rel_off, rel_off+size) directly from an uncompressed entry."""
        self._check_id(entry_id)
        off, u, c, _b = self.entries[entry_id]
        if c != 0:
            raise ValueError(f"PcLinkArchive.read_entry_slice cannot slice compressed entry #{entry_id}")
        if rel_off < 0 or size < 0 or rel_off + size > u:
            raise ValueError(
                f"PcLinkArchive.read_entry_slice OOB on #{entry_id}: {rel_off}+{size} > {u}"
            )
        return self.source.read_slice(self.bin_name, off + rel_off, size)

    def close(self) -> None:
        pass

    def __enter__(self) -> "PcLinkArchive":
        return self

    def __exit__(self, *_exc) -> None:
        self.close()


class Ps2LinkArchive:
    """Read-only, thread-safe reader for PS2 SM4L / LNKV archives (LINKDATA / LINKVOI / LINKSE / LINKMOV)."""

    def __init__(
        self,
        idx_or_source: Union[VirtualSource, Path, str],
        bin_or_name: Union[Path, str] = "LINKDATA",
    ):
        if isinstance(idx_or_source, VirtualSource):
            self.source = idx_or_source
            archive_name = str(bin_or_name)
            self.idx_name = f"{archive_name}.IDX"
            self.bin_name = f"{archive_name}.BIN"
            self.bin_path = self.source.local_path(self.bin_name)
        else:
            p0 = Path(idx_or_source)
            is_legacy_idx_pair = (
                p0.is_file()
                and p0.suffix.lower() == ".idx"
                and isinstance(bin_or_name, (str, Path))
                and str(bin_or_name).upper().endswith(".BIN")
            )
            if is_legacy_idx_pair:
                # Legacy call: Ps2LinkArchive(ps2_dir / "LINKDATA.IDX", ps2_dir / "LINKDATA.BIN")
                bin_p = Path(bin_or_name)
                if p0.parent.resolve() != bin_p.parent.resolve():
                    # Separate directories: keep direct source for BIN, read IDX directly
                    self.source = VirtualSource(bin_p.parent)
                    self.idx_name = p0.name
                    self.bin_name = bin_p.name
                    self.bin_path = bin_p
                    raw = p0.read_bytes()
                    self._init_from_idx_bytes(raw, str(p0))
                    return
                self.source = VirtualSource(p0.parent)
                self.idx_name = p0.name
                self.bin_name = bin_p.name
                self.bin_path = bin_p
            else:
                # VirtualSource-compatible call: Ps2LinkArchive(iso_or_dir, "LINKDATA")
                self.source = VirtualSource.from_any(p0)
                archive_name = str(bin_or_name)
                if archive_name.upper().endswith(".BIN"):
                    archive_name = archive_name[:-4]
                self.idx_name = f"{archive_name}.IDX"
                self.bin_name = f"{archive_name}.BIN"
                self.bin_path = self.source.local_path(self.bin_name)

        raw = self.source.read_bytes(self.idx_name)
        self._init_from_idx_bytes(raw, f"{self.source.display_name}/{self.idx_name}")

    @classmethod
    def from_source(
        cls, source: Union[VirtualSource, Path, str], archive_name: str = "LINKDATA"
    ) -> "Ps2LinkArchive":
        return cls(VirtualSource.from_any(source), archive_name)

    def _init_from_idx_bytes(self, raw: bytes, label: str) -> None:
        if len(raw) < 16:
            raise ValueError(f"PS2 IDX too small ({len(raw)} B) in {label}")
        magic, count, total_sec, extra = struct.unpack_from("<4sIII", raw, 0)
        if magic not in (b"SM4L", b"LNKV"):
            raise ValueError(f"Unexpected PS2 IDX magic {magic!r} in {label}")
        if 16 + count * 16 > len(raw):
            raise ValueError(f"Truncated PS2 IDX table ({count} entries) in {label}")
        self.magic = magic
        self.count = count
        self.total_sec = total_sec
        self.extra = extra
        self.entries: List[Tuple[int, int, int, int]] = [
            struct.unpack_from("<4I", raw, 16 + i * 16) for i in range(count)
        ]

    def _check_id(self, idx: int) -> None:
        if not (0 <= idx < self.count):
            raise IndexError(f"Ps2LinkArchive entry {idx} out of range [0, {self.count})")

    def read_entry(self, idx: int, decompress: bool = True) -> Tuple[bytes, int]:
        self._check_id(idx)
        lba, _nsec, sz, meta = self.entries[idx]
        if sz == 0:
            return b"", meta
        raw = self.source.read_slice(self.bin_name, lba * 2048, sz)
        if decompress and raw[:4] == b"LZP2":
            return lzp2_decompress(raw), meta
        return raw, meta

    def read_entry_slice(self, idx: int, rel_off: int, size: int) -> bytes:
        """Thread-safe slice read [rel_off, rel_off+size) within a PS2 archive entry."""
        self._check_id(idx)
        lba, _nsec, sz, _meta = self.entries[idx]
        if rel_off < 0 or size < 0 or rel_off + size > sz:
            raise ValueError(f"Ps2LinkArchive.read_entry_slice OOB on #{idx}: {rel_off}+{size} > {sz}")
        return self.source.read_slice(self.bin_name, lba * 2048 + rel_off, size)

    def close(self) -> None:
        pass

    def __enter__(self) -> "Ps2LinkArchive":
        return self

    def __exit__(self, *_exc) -> None:
        self.close()


class Ps3LinkArchive:
    """Read-only, thread-safe reader for PS3 big-endian LINKDATA.IDX/BIN (.iso or directory)."""

    def __init__(self, ps3_source: Union[VirtualSource, Path, str]):
        self.source = VirtualSource.from_any(ps3_source).resolve_usrdir("ps3")
        self.idx_name = "LINKDATA.IDX"
        self.bin_name = "LINKDATA.BIN"
        self.idx_path = self.source.local_path(self.idx_name)
        self.bin_path = self.source.local_path(self.bin_name)
        idx = self.source.read_bytes(self.idx_name)
        self.count = len(idx) // 12
        self.entries: List[Tuple[int, int, int, int]] = []
        off = 0
        for i in range(self.count):
            u, c, b = struct.unpack_from(">3I", idx, i * 12)
            self.entries.append((off, u, c, b))
            off += ((c if c else u) + 0x7FF) & ~0x7FF

    def _check_id(self, entry_id: int) -> None:
        if not (0 <= entry_id < self.count):
            raise IndexError(f"Ps3LinkArchive entry_id {entry_id} out of range [0, {self.count})")

    def read_entry(self, entry_id: int, decompress: bool = True) -> bytes:
        self._check_id(entry_id)
        off, u, c, _b = self.entries[entry_id]
        sz = c if c else u
        if sz == 0:
            return b""
        raw = self.source.read_slice(self.bin_name, off, sz)
        if decompress and raw[:4] == b"LZP2":
            return lzp2_decompress(raw)
        return raw

    def read_entry_slice(self, entry_id: int, rel_off: int, size: int) -> bytes:
        """Thread-safe byte slice [rel_off, rel_off+size) from an uncompressed PS3 entry (e.g. voice.bin)."""
        self._check_id(entry_id)
        off, u, c, _b = self.entries[entry_id]
        if c != 0:
            raise ValueError(f"Ps3LinkArchive.read_entry_slice cannot slice compressed entry #{entry_id}")
        if rel_off < 0 or size < 0 or rel_off + size > u:
            raise ValueError(
                f"Ps3LinkArchive.read_entry_slice OOB on #{entry_id}: {rel_off}+{size} > {u}"
            )
        return self.source.read_slice(self.bin_name, off + rel_off, size)

    def close(self) -> None:
        pass

    def __enter__(self) -> "Ps3LinkArchive":
        return self

    def __exit__(self, *_exc) -> None:
        self.close()


# ============================================================================
# Koei container & string table helpers
# ============================================================================

def parse_str_table(seg: bytes) -> List[bytes]:
    n = struct.unpack_from("<I", seg, 0)[0]
    offs = struct.unpack_from(f"<{n}I", seg, 4)
    res: List[bytes] = []
    for o in offs:
        e = seg.find(b"\x00", o)
        if e < 0:
            raise ValueError(f"Unterminated string at offset {o:#x}")
        res.append(seg[o:e])
    return res


def rebuild_str_table(strings: List[bytes]) -> bytes:
    n = len(strings)
    hdr_sz = 4 + 4 * n
    offs: List[int] = []
    body = bytearray()
    for s in strings:
        offs.append(hdr_sz + len(body))
        body.extend(s)
        body.append(0)
    out = bytearray()
    out.extend(struct.pack("<I", n))
    if n:
        out.extend(struct.pack(f"<{n}I", *offs))
    out.extend(body)
    return bytes(out)


def reassemble_koei_container(parts: List[bytes]) -> bytes:
    n = len(parts)
    cur = (4 + 8 * n + 3) & ~3
    hdr = bytearray(struct.pack("<I", n))
    body = bytearray()
    for p in parts:
        pad = (-cur) & 3
        if pad:
            body.extend(b"\x00" * pad)
            cur += pad
        hdr.extend(struct.pack("<2I", cur, len(p)))
        body.extend(p)
        cur += len(p)
    tail_pad = (-len(body)) & 3
    if tail_pad:
        body.extend(b"\x00" * tail_pad)
    return bytes(hdr) + bytes(body)


# ============================================================================
# GT1G / TIM2 / DDS / texconv / AI-SR helpers
# ============================================================================

def extract_gt1g_textures(gt1g: bytes, big_endian: bool = False) -> Tuple[List[bytes], List[int]]:
    endian = ">" if big_endian else "<"
    magic, _ver, _tot, hdr_sz, ntex, _plat, _unk = struct.unpack_from(f"{endian}4s4s5I", gt1g, 0)
    if (big_endian and magic != b"G1TG") or (not big_endian and magic != b"GT1G"):
        raise ValueError(f"Unexpected GT1G magic {magic!r}")
    meta_vals = list(struct.unpack_from(f"{endian}{ntex}I", gt1g, 28))
    offs = list(struct.unpack_from(f"{endian}{ntex}I", gt1g, hdr_sz))
    tex_blobs: List[bytes] = []
    for i in range(ntex):
        o = hdr_sz + offs[i]
        nxt = (hdr_sz + offs[i + 1]) if i + 1 < ntex else len(gt1g)
        tex_blobs.append(gt1g[o:nxt])
    return tex_blobs, meta_vals


def gt1g_tex_info(tex_blob: bytes) -> Tuple[int, int, int, int]:
    """Return (fmt, width, height, mips) from a PC GT1G 8-byte texture header."""
    b0, fmt, dim = tex_blob[0], tex_blob[1], tex_blob[2]
    w = 1 << (dim & 0xF)
    h = 1 << (dim >> 4)
    mips = b0 >> 4
    return fmt, w, h, mips


def build_gt1g_pc(tex_blobs: List[bytes], meta_vals: List[int]) -> bytes:
    ntex = len(tex_blobs)
    if len(meta_vals) != ntex:
        raise ValueError(f"meta_vals len {len(meta_vals)} != ntex {ntex}")
    hdr_sz = 28 + 4 * ntex
    cur = 4 * ntex
    offs = []
    for tb in tex_blobs:
        offs.append(cur)
        cur += len(tb)
    total_sz = hdr_sz + cur
    out = bytearray()
    out.extend(struct.pack("<4s4s5I", b"GT1G", b"0500", total_sz, hdr_sz, ntex, 0, 0))
    out.extend(struct.pack(f"<{ntex}I", *meta_vals))
    out.extend(struct.pack(f"<{ntex}I", *offs))
    for tb in tex_blobs:
        out.extend(tb)
    assert len(out) == total_sz
    return bytes(out)


def make_pc_tex_hdr(fmt: int, w: int, h: int, mips: int = 1, trilinear: bool = False) -> bytes:
    lw = w.bit_length() - 1
    lh = h.bit_length() - 1
    if (1 << lw) != w or (1 << lh) != h:
        raise ValueError(f"Non-power-of-two texture dimensions: {w}x{h}")
    b0 = mips << 4
    dim = (lh << 4) | lw
    filt_hi = 0x21 if (trilinear and mips > 1) else 0x01
    return struct.pack("<8B", b0, fmt, dim, 0x00, 0x00, 0x10, filt_hi, 0x00)


def find_tim2_positions(blob: bytes) -> List[int]:
    pos_list: List[int] = []
    pos = 0
    while True:
        p = blob.find(b"TIM2", pos)
        if p < 0:
            break
        pos_list.append(p)
        pos = p + 4
    return pos_list


def decode_tim2_rgba(blob: bytes, pos: int) -> Tuple[int, int, bytearray]:
    """Decode a PS2 TIM2 picture (4bpp/8bpp indexed or 32bpp RGBA) to RGBA8 bytearray."""
    _ver, align, _npic = struct.unpack_from("<BBH", blob, pos + 4)
    ph = pos + (128 if align == 1 else 16)
    _tot, csz, isz, hsz, _ccol, _pf, _mip, ct, it, w, h = struct.unpack_from("<3I2H4B2H", blob, ph)
    img_off = ph + hsz
    clut_off = img_off + isz
    img = blob[img_off : img_off + isz]
    clut = blob[clut_off : clut_off + csz]

    def clut_rgba(idx: int) -> Tuple[int, int, int, int]:
        if it == 5 and (ct & 0x80) == 0:
            b = idx & 0x1F
            if 8 <= b < 16:
                idx += 8
            elif 16 <= b < 24:
                idx -= 8
        o = idx * 4
        if o + 4 > len(clut):
            return (0, 0, 0, 0)
        r, g, b, a = clut[o], clut[o + 1], clut[o + 2], clut[o + 3]
        a = min(255, a * 2) if a < 128 else 255
        return (r, g, b, a)

    out = bytearray(w * h * 4)
    if it == 5:
        for i in range(min(w * h, len(img))):
            out[i * 4 : i * 4 + 4] = bytes(clut_rgba(img[i]))
    elif it == 4:
        for i in range(w * h):
            byte = img[i >> 1]
            idx = (byte >> 4) if (i & 1) else (byte & 0xF)
            out[i * 4 : i * 4 + 4] = bytes(clut_rgba(idx))
    elif it == 3:
        for i in range(w * h):
            r, g, b, a = img[i * 4], img[i * 4 + 1], img[i * 4 + 2], img[i * 4 + 3]
            a = min(255, a * 2) if a < 128 else 255
            out[i * 4 : i * 4 + 4] = bytes((r, g, b, a))
    else:
        raise ValueError(f"Unsupported TIM2 image type {it}")
    return w, h, out


def make_dds_dxt(w: int, h: int, fourcc: str, pixel_bytes: bytes) -> bytes:
    flags = 0x1 | 0x2 | 0x4 | 0x1000 | 0x80000
    pf = struct.pack("<II4sIIIII", 32, 0x4, fourcc.encode("ascii"), 0, 0, 0, 0, 0)
    hdr = struct.pack("<4sIIIIIII44s", b"DDS ", 124, flags, h, w, len(pixel_bytes), 0, 1, b"\x00" * 44)
    return hdr + pf + struct.pack("<5I", 0x1000, 0, 0, 0, 0) + pixel_bytes


def make_dds_rgba8(w: int, h: int, rgba_bytes: bytes) -> bytes:
    flags = 0x1 | 0x2 | 0x4 | 0x8 | 0x1000
    pf = struct.pack("<II4sIIIII", 32, 0x41, b"\x00\x00\x00\x00", 32, 0x000000FF, 0x0000FF00, 0x00FF0000, 0xFF000000)
    hdr = struct.pack("<4sIIIIIII44s", b"DDS ", 124, flags, h, w, w * 4, 0, 1, b"\x00" * 44)
    return hdr + pf + struct.pack("<5I", 0x1000, 0, 0, 0, 0) + rgba_bytes


def parse_dds_pixels(dds_bytes: bytes) -> Tuple[int, int, bytes]:
    if dds_bytes[:4] != b"DDS ":
        raise ValueError("Invalid DDS magic")
    h, w = struct.unpack_from("<2I", dds_bytes, 12)
    fourcc = dds_bytes[84:88]
    data_off = 148 if fourcc == b"DX10" else 128
    return w, h, dds_bytes[data_off:]


def texconv_decode_to_rgba(texconv: Path, tmp_dir: Path, name: str, dds_bytes: bytes) -> Tuple[int, int, bytearray]:
    src = tmp_dir / f"{name}_in.dds"
    src.write_bytes(dds_bytes)
    dst_dir = tmp_dir / f"{name}_out"
    dst_dir.mkdir(exist_ok=True)
    cmd = [str(texconv), "-f", "R8G8B8A8_UNORM", "-m", "1", "-y", "-o", str(dst_dir), str(src)]
    proc = subprocess.run(cmd, capture_output=True)
    if proc.returncode != 0:
        raise RuntimeError(f"texconv decode failed: {proc.stderr.decode('utf-8', 'replace')}")
    out_dds = dst_dir / src.name
    w, h, pix = parse_dds_pixels(out_dds.read_bytes())
    return w, h, bytearray(pix[: w * h * 4])


def texconv_encode_dxt(texconv: Path, tmp_dir: Path, name: str, w: int, h: int, rgba: bytes, fmt: str) -> bytes:
    src = tmp_dir / f"{name}_enc.dds"
    src.write_bytes(make_dds_rgba8(w, h, rgba))
    dst_dir = tmp_dir / f"{name}_enc_out"
    dst_dir.mkdir(exist_ok=True)
    cmd = [str(texconv), "-f", fmt, "-m", "1", "-y", "-o", str(dst_dir), str(src)]
    proc = subprocess.run(cmd, capture_output=True)
    if proc.returncode != 0:
        raise RuntimeError(f"texconv encode {fmt} failed: {proc.stderr.decode('utf-8', 'replace')}")
    out_dds = dst_dir / src.name
    ow, oh, pix = parse_dds_pixels(out_dds.read_bytes())
    if (ow, oh) != (w, h):
        raise RuntimeError(f"Unexpected encoded dim {(ow, oh)} != {(w, h)}")
    expected = (w // 4) * (h // 4) * (8 if fmt == "DXT1" else 16)
    return pix[:expected]


def texconv_resize_rgba(
    texconv: Path, tmp_dir: Path, name: str, sw: int, sh: int, rgba: bytes, dw: int, dh: int
) -> bytearray:
    src = tmp_dir / f"{name}_rsz.dds"
    src.write_bytes(make_dds_rgba8(sw, sh, rgba))
    dst_dir = tmp_dir / f"{name}_rsz_out"
    dst_dir.mkdir(exist_ok=True)
    cmd = [
        str(texconv),
        "-w", str(dw),
        "-h", str(dh),
        "-if", "CUBIC",
        "-f", "R8G8B8A8_UNORM",
        "-m", "1",
        "-y",
        "-o", str(dst_dir),
        str(src),
    ]
    proc = subprocess.run(cmd, capture_output=True)
    if proc.returncode != 0:
        raise RuntimeError(f"texconv resize failed: {proc.stderr.decode('utf-8', 'replace')}")
    out_dds = dst_dir / src.name
    ow, oh, pix = parse_dds_pixels(out_dds.read_bytes())
    if (ow, oh) != (dw, dh):
        raise RuntimeError(f"Resize dim mismatch {(ow, oh)} != {(dw, dh)}")
    return bytearray(pix[: dw * dh * 4])


def crop_rgba(buf: bytearray, w: int, x0: int, y0: int, cw: int, ch: int) -> bytearray:
    out = bytearray(cw * ch * 4)
    for y in range(ch):
        src_o = ((y0 + y) * w + x0) * 4
        dst_o = (y * cw) * 4
        out[dst_o : dst_o + cw * 4] = buf[src_o : src_o + cw * 4]
    return out


def blit_rgba(dst: bytearray, dw: int, dh: int, src: bytearray, sw: int, sh: int, dx: int, dy: int) -> None:
    for y in range(sh):
        ty = dy + y
        if ty < 0 or ty >= dh:
            continue
        for x in range(sw):
            tx = dx + x
            if tx < 0 or tx >= dw:
                continue
            so = (y * sw + x) * 4
            do = (ty * dw + tx) * 4
            dst[do : do + 4] = src[so : so + 4]


def rotate_chara_weapon_cards_tw_to_en_2x(tex0_rgba: bytearray) -> None:
    """Rotate 3-tier weapon cards on a 2048x2048 2x HD charaXX tex[0] from TW order to EN order.

    Stock TW (SM5_clean_fix7.exe @ 0x007148E8..0x00714908):
      y=0..336   : Standard (Green,  wpn_id % 3 == 0)
      y=336..672 : Strength (Orange, wpn_id % 3 == 1)
      y=672..1008: Skill    (Blue,   wpn_id % 3 == 2)

    Stock EN (DW6_WIN.exe @ 0x00713850..0x00713870):
      [0] Standard (Green)  -> y=336 (2x: y=672..1008)
      [1] Strength (Orange) -> y=0   (2x: y=0..336)
      [2] Skill    (Blue)   -> y=168 (2x: y=336..672)
    """
    if len(tex0_rgba) != 2048 * 2048 * 4:
        raise ValueError(f"Expected 2048x2048 RGBA buffer, got {len(tex0_rgba)} bytes")
    card_std = crop_rgba(tex0_rgba, 2048, 1440,   0, 512, 336)
    card_str = crop_rgba(tex0_rgba, 2048, 1440, 336, 512, 336)
    card_skl = crop_rgba(tex0_rgba, 2048, 1440, 672, 512, 336)
    blit_rgba(tex0_rgba, 2048, 2048, card_str, 512, 336, 1440,   0)
    blit_rgba(tex0_rgba, 2048, 2048, card_skl, 512, 336, 1440, 336)
    blit_rgba(tex0_rgba, 2048, 2048, card_std, 512, 336, 1440, 672)


def rgba_to_bgra(rgba: bytes) -> bytes:
    out = bytearray(len(rgba))
    out[0::4] = rgba[2::4]
    out[1::4] = rgba[1::4]
    out[2::4] = rgba[0::4]
    out[3::4] = rgba[3::4]
    return bytes(out)


def tight_alpha_bbox(rgba: bytearray, w: int, h: int, thresh: int = 8) -> Optional[Tuple[int, int, int, int]]:
    min_x, min_y, max_x, max_y = w, h, -1, -1
    for y in range(h):
        row_base = y * w * 4
        for x in range(w):
            if rgba[row_base + x * 4 + 3] > thresh:
                if x < min_x:
                    min_x = x
                if x > max_x:
                    max_x = x
                if y < min_y:
                    min_y = y
                if y > max_y:
                    max_y = y
    if max_x < min_x or max_y < min_y:
        return None
    return (min_x, min_y, max_x - min_x + 1, max_y - min_y + 1)


def upscale_rgba_batch_ai_or_lanczos(
    src_map: Dict[str, Tuple[int, int, bytes, int, int]],
    cache_dir: Path,
    texconv: Path,
    tmp_dir: Path,
    ai_python: Path,
    ai_model: Path,
    no_ai: bool = False,
) -> Tuple[Dict[str, bytearray], str]:
    """Upscale {key: (sw, sh, rgba, dw, dh)} using 4x_IllustrationJaNai_V1_DAT2 (CUDA) with cache & Lanczos fallback."""
    cache_dir.mkdir(parents=True, exist_ok=True)
    out: Dict[str, bytearray] = {}
    missing: Dict[str, Tuple[int, int, bytes, int, int]] = {}
    for k, (sw, sh, rgba, dw, dh) in src_map.items():
        cpath = cache_dir / f"{k}_{dw}x{dh}.rgba"
        if (not no_ai) and cpath.exists() and cpath.stat().st_size == dw * dh * 4:
            out[k] = bytearray(cpath.read_bytes())
        else:
            missing[k] = (sw, sh, rgba, dw, dh)

    if not missing:
        return out, "ai-cache"

    if (not no_ai) and ai_python.exists() and ai_model.exists():
        helper_src = r'''
import json, sys
from pathlib import Path
import numpy as np
from PIL import Image
import torch
import spandrel

job_path = Path(sys.argv[1])
jobs = json.loads(job_path.read_text(encoding="utf-8"))
desc = spandrel.ModelLoader(device="cuda").load_from_file(jobs["model"])
model = desc.model.eval().cuda()

def run_rgb(arr_u8):
    with torch.no_grad():
        ten = torch.from_numpy(arr_u8).permute(2, 0, 1).unsqueeze(0).float().cuda() / 255.0
        out = model(ten).clamp(0.0, 1.0)
        return (out.squeeze(0).permute(1, 2, 0).cpu().numpy() * 255.0 + 0.5).astype(np.uint8)

for item in jobs["items"]:
    sw, sh, dw, dh = item["sw"], item["sh"], item["dw"], item["dh"]
    rgba = np.frombuffer(Path(item["in_raw"]).read_bytes(), dtype=np.uint8).reshape(sh, sw, 4)
    rgb_4x = run_rgb(rgba[:, :, :3].copy())
    rgb_im = Image.fromarray(rgb_4x, "RGB").resize((dw, dh), Image.Resampling.LANCZOS)
    a_rgb = np.repeat(rgba[:, :, 3:4], 3, axis=2)
    a_4x = run_rgb(a_rgb)[:, :, 1]
    a_im = Image.fromarray(a_4x, "L").resize((dw, dh), Image.Resampling.LANCZOS)
    res = np.dstack([np.array(rgb_im, dtype=np.uint8), np.array(a_im, dtype=np.uint8)])
    Path(item["out_raw"]).write_bytes(res.tobytes())
    print(f"AI-SR {item['key']}: {sw}x{sh} -> {dw}x{dh}")
'''
        job_items = []
        for k, (sw, sh, rgba, dw, dh) in missing.items():
            in_raw = tmp_dir / f"ai_in_{k}.rgba"
            out_raw = cache_dir / f"{k}_{dw}x{dh}.rgba"
            in_raw.write_bytes(bytes(rgba))
            job_items.append({
                "key": k, "sw": sw, "sh": sh, "dw": dw, "dh": dh,
                "in_raw": str(in_raw), "out_raw": str(out_raw),
            })
        job_json = tmp_dir / "ai_jobs.json"
        job_json.write_text(json.dumps({"model": str(ai_model), "items": job_items}), encoding="utf-8")
        helper_py = tmp_dir / "ai_sr_helper.py"
        helper_py.write_text(helper_src, encoding="utf-8")
        r = subprocess.run([str(ai_python), str(helper_py), str(job_json)], capture_output=True, text=True)
        if r.returncode == 0:
            for k, (_sw, _sh, _rgba, dw, dh) in missing.items():
                cpath = cache_dir / f"{k}_{dw}x{dh}.rgba"
                out[k] = bytearray(cpath.read_bytes())
            return out, "ai-cuda"
        print(f"WARN: AI upscale failed (rc={r.returncode}), falling back to Lanczos: {r.stderr.strip()[:240]}")

    for k, (sw, sh, rgba, dw, dh) in missing.items():
        out[k] = texconv_resize_rgba(texconv, tmp_dir, f"lz_{k}", sw, sh, rgba, dw, dh)
    return out, "lanczos"


# ============================================================================
# KOVS Ogg Vorbis audio wrapper & SPU2 ADPCM transcoder
# ============================================================================

def wrap_kovs(ogg_bytes: bytes, loop_sample: int = 0) -> bytes:
    """Wrap raw Ogg Vorbis bytes in PC KOVS container (32B hdr + first 256B XOR i)."""
    ogg_sz = len(ogg_bytes)
    hdr = struct.pack("<4sII20s", b"KOVS", ogg_sz, loop_sample, b"\x00" * 20)
    body = bytearray(ogg_bytes)
    xor_len = min(256, ogg_sz)
    for i in range(xor_len):
        body[i] ^= (i & 0xFF)
    return hdr + bytes(body)


def transcode_spu2_to_kovs(adpcm: bytes, sample_rate: int, ffmpeg_bin: Path, quality: float) -> bytes:
    """Wrap raw PS2 SPU2 ADPCM with a 48B VAGp header and transcode via ffmpeg -> 48kHz mono Ogg -> KOVS."""
    vag_hdr = struct.pack(
        ">4sIIII12s16s",
        b"VAGp",
        3,
        0,
        len(adpcm),
        sample_rate if sample_rate else 22050,
        b"\x00" * 12,
        b"sm5port_voi\x00\x00\x00\x00\x00",
    )
    cmd = [
        str(ffmpeg_bin),
        "-hide_banner",
        "-loglevel", "error",
        "-f", "vag",
        "-i", "pipe:0",
        "-ar", "48000",
        "-ac", "1",
        "-c:a", "libvorbis",
        "-q:a", str(quality),
        "-f", "ogg",
        "pipe:1",
    ]
    proc = subprocess.run(cmd, input=vag_hdr + adpcm, capture_output=True)
    if proc.returncode != 0 or not proc.stdout.startswith(b"OggS"):
        raise RuntimeError(f"ffmpeg VAG->OGG failed (rc={proc.returncode}): {proc.stderr.decode('utf-8', 'replace')}")
    return wrap_kovs(proc.stdout, loop_sample=0)



# ============================================================================
# Low-level endian, bit/nibble tables & LZ77+RLE LZP2 compressor
# ============================================================================

BITREV8 = bytes(int(f"{b:08b}"[::-1], 2) for b in range(256))
NIBSWAP8 = bytes(((b & 0x0F) << 4) | (b >> 4) for b in range(256))


def bswap32_bytes(data: bytes) -> bytes:
    n = len(data)
    if n == 0:
        return b""
    if (n & 3) != 0:
        raise ValueError(f"bswap32_bytes length {n} not multiple of 4")
    cnt = n >> 2
    vals = struct.unpack(f">{cnt}I", data)
    return struct.pack(f"<{cnt}I", *vals)


def bswap16_bytes(data: bytes) -> bytes:
    n = len(data)
    if n == 0:
        return b""
    if (n & 1) != 0:
        raise ValueError(f"bswap16_bytes length {n} not multiple of 2")
    cnt = n >> 1
    vals = struct.unpack(f">{cnt}H", data)
    return struct.pack(f"<{cnt}H", *vals)


def lzp2_compress_lz77(raw: bytes) -> bytes:
    """Exact RLE + LZ77 + literals LZP2 encoder (matches build_common_maps mmNN.lzp output)."""
    n = len(raw)
    body = bytearray()
    i = 0
    lit_start = 0

    def flush_literals(end: int) -> None:
        nonlocal lit_start
        p = lit_start
        while p < end:
            chunk = min(0x3F, end - p)
            body.append(chunk)
            body.extend(raw[p : p + chunk])
            p += chunk
        lit_start = end

    ht: Dict[bytes, int] = {}
    while i < n:
        b0 = raw[i]
        if i + 3 < n and raw[i + 1] == b0 and raw[i + 2] == b0 and raw[i + 3] == b0:
            run_end = i + 4
            max_end = min(n, i + 0x3FFF + 4)
            while run_end < max_end and raw[run_end] == b0:
                run_end += 1
            flush_literals(i)
            v = (run_end - i) - 4
            body.append(0x40 | ((v >> 8) & 0x3F))
            body.append(v & 0xFF)
            body.append(b0)
            i = run_end
            lit_start = i
            continue

        if i + 3 <= n:
            key = raw[i : i + 3]
            prev = ht.get(key)
            ht[key] = i
            if prev is not None:
                dist = i - prev
                if 1 <= dist <= 2048 and raw[prev : prev + 3] == key:
                    mlen = 3
                    max_m = min(18, n - i)
                    while mlen < max_m and raw[prev + mlen] == raw[i + mlen]:
                        mlen += 1
                    flush_literals(i)
                    d1 = dist - 1
                    body.append(0x80 | ((mlen - 3) << 3) | ((d1 >> 8) & 7))
                    body.append(d1 & 0xFF)
                    i += mlen
                    lit_start = i
                    continue
        i += 1

    flush_literals(n)
    body.append(0x00)
    total_sz = 16 + len(body)
    pad = (-total_sz) & 15
    if pad:
        body.extend(b"\x00" * pad)
        total_sz += pad
    hdr = struct.pack("<4sIII", b"LZP2", 0x3F8147AE, n, total_sz)
    out = hdr + bytes(body)
    check = lzp2_decompress(out)
    if check != raw:
        raise RuntimeError("LZP2 LZ77 round-trip verification failed!")
    return out


# ============================================================================
# Full Multi-Chunk LINKDATA Reader (PC LE & PS3 BE) + PS2 / PSP SM4L Readers
# ============================================================================

class LinkDataReader:
    """Full read-only PC LE / PS3 BE LINKDATA.IDX/.BIN reader supporting multi-chunk LZP2
    and both directory paths and VirtualSource (.iso / directory)."""

    def __init__(
        self,
        idx_path: Path,
        bin_path: Path,
        count: int,
        big_endian: bool,
        *,
        _source: Optional[VirtualSource] = None,
        _bin_name: Optional[str] = None,
        _idx_bytes: Optional[bytes] = None,
    ):
        self.idx_path = idx_path
        self.bin_path = bin_path
        self.big_endian = big_endian
        self.count = count
        self._lock = threading.Lock()

        if _source is not None and _bin_name is not None:
            self.source = _source
            self.bin_name = _bin_name
            idx_bytes = _idx_bytes if _idx_bytes is not None else _source.read_bytes(idx_path.name)
            bin_sz = _source.file_size(_bin_name)
        else:
            self.source = VirtualSource(bin_path.parent)
            self.bin_name = bin_path.name
            idx_bytes = idx_path.read_bytes()
            bin_sz = bin_path.stat().st_size

        e = ">" if big_endian else "<"
        self.entries: List[Tuple[int, int, int, int]] = []
        off = 0
        for i in range(count):
            u, c, b = struct.unpack_from(e + "III", idx_bytes, i * 12)
            self.entries.append((off, u, c, b))
            sz = c if c else u
            off += (sz + 0x7FF) & ~0x7FF
        self.tail = idx_bytes[count * 12 :]
        if off != bin_sz:
            raise ValueError(f"{self.bin_name}: IDX total {off} != file size {bin_sz}")
        self.bin_f = self.source.open_file(self.bin_name)

    @classmethod
    def from_source(
        cls,
        source: Union[VirtualSource, Path, str],
        idx_name: str,
        bin_name: str,
        count: int,
        big_endian: bool,
    ) -> "LinkDataReader":
        vs = VirtualSource.from_any(source)
        idx_bytes = vs.read_bytes(idx_name)
        return cls(
            vs.local_path(idx_name),
            vs.local_path(bin_name),
            count,
            big_endian,
            _source=vs,
            _bin_name=bin_name,
            _idx_bytes=idx_bytes,
        )

    def close(self) -> None:
        with self._lock:
            if self.bin_f is not None:
                try:
                    self.bin_f.close()
                finally:
                    self.bin_f = None

    def __del__(self) -> None:
        try:
            if getattr(self, "bin_f", None) is not None:
                self.close()
        except Exception:
            pass

    def __enter__(self) -> "LinkDataReader":
        return self

    def __exit__(self, *_exc) -> None:
        self.close()

    def _check_id(self, entry_id: int) -> None:
        if not (0 <= entry_id < self.count):
            raise IndexError(f"LinkDataReader entry_id {entry_id} out of range [0, {self.count})")

    def entry_size(self, entry_id: int) -> int:
        self._check_id(entry_id)
        return self.entries[entry_id][1]

    def load(self, entry_id: int) -> bytes:
        self._check_id(entry_id)
        off, u, c, b = self.entries[entry_id]
        if u == 0 and c == 0:
            return b""
        if c == 0:
            with self._lock:
                if self.bin_f is None:
                    raise ValueError("LinkDataReader is closed")
                self.bin_f.seek(off)
                return self.bin_f.read(u)

        e = ">" if self.big_endian else "<"
        raw_chunks: List[bytes] = []
        cur = off
        boff = b
        # Read raw chunks under lock, then run CPU-bound LZP2 decompression outside lock.
        with self._lock:
            if self.bin_f is None:
                raise ValueError("LinkDataReader is closed")
            while True:
                bsz = struct.unpack_from(e + "I", self.tail, boff)[0]
                if bsz == 0:
                    break
                self.bin_f.seek(cur)
                raw_chunks.append(self.bin_f.read(bsz))
                cur += (bsz + 0x7FF) & ~0x7FF
                boff += 4

        out = bytearray()
        for chunk in raw_chunks:
            out.extend(lzp2_decompress(chunk))
        if len(out) < u:
            raise ValueError(f"Entry #{entry_id}: decompressed {len(out)} < {u}")
        return bytes(out[:u])

    def read_entry_slice(self, entry_id: int, rel_off: int, size: int) -> bytes:
        """Thread-safe slice read [rel_off, rel_off+size) on an uncompressed entry via independent handle."""
        self._check_id(entry_id)
        off, u, c, _b = self.entries[entry_id]
        if c != 0:
            raise ValueError(f"LinkDataReader.read_entry_slice cannot slice compressed entry #{entry_id}")
        if rel_off < 0 or size < 0 or rel_off + size > u:
            raise ValueError(
                f"LinkDataReader.read_entry_slice OOB on #{entry_id}: {rel_off}+{size} > {u}"
            )
        return self.source.read_slice(self.bin_name, off + rel_off, size)


def read_ps2_linkdata_entry(
    ps2_source: Union[VirtualSource, Path, str], entry_id: int, decompress: bool = True
) -> bytes:
    """Read a single entry from PS2 SM4L LINKDATA.IDX/.BIN (.iso or directory)."""
    vs = VirtualSource.from_any(ps2_source).resolve_usrdir("ps2")
    idx = vs.read_bytes("LINKDATA.IDX")
    magic, cnt, _tot, _unk = struct.unpack_from("<4s3I", idx, 0)
    if magic != b"SM4L" or not (0 <= entry_id < cnt):
        raise ValueError(f"Invalid PS2 LINKDATA lookup [{entry_id}] (magic={magic!r}, cnt={cnt})")
    lba, _nsec, sz, _meta = struct.unpack_from("<4I", idx, 16 + entry_id * 16)
    raw = vs.read_slice("LINKDATA.BIN", lba * 2048, sz)
    if decompress and raw[:4] == b"LZP2":
        return lzp2_decompress(raw)
    return raw


class PspSm4lArchive:
    """Read-only, thread-safe reader for PSP SM4L archives (e.g. LINKDATA01_T, LINKDATA01, LINKVOI00)."""

    def __init__(self, psp_source: Union[VirtualSource, Path, str], archive_name: str = "LINKDATA01_T"):
        self.source = VirtualSource.from_any(psp_source).resolve_usrdir("psp")
        self.archive_name = archive_name
        self.idx_name = f"{archive_name}.IDX"
        self.bin_name = f"{archive_name}.BIN"
        self.idx_path = self.source.local_path(self.idx_name)
        self.bin_path = self.source.local_path(self.bin_name)
        idx_bytes = self.source.read_bytes(self.idx_name)
        if len(idx_bytes) < 16:
            raise ValueError(
                f"PSP IDX too small ({len(idx_bytes)} B) in {self.source.display_name}/{self.idx_name}"
            )
        magic, cnt, tot, unk = struct.unpack_from("<4s3I", idx_bytes, 0)
        if magic not in (b"SM4L", b"LNKV"):
            raise ValueError(f"Unexpected PSP IDX magic {magic!r} in {self.source.display_name}/{self.idx_name}")
        if 16 + cnt * 16 > len(idx_bytes):
            raise ValueError(
                f"Truncated PSP IDX table ({cnt} entries) in {self.source.display_name}/{self.idx_name}"
            )
        self.magic = magic
        self.count = cnt
        self.total_sectors = tot
        self.extra = unk
        self.entries: List[Tuple[int, int, int, int]] = [
            struct.unpack_from("<4I", idx_bytes, 16 + i * 16) for i in range(cnt)
        ]

    def read_entry(self, entry_idx: int, decompress: bool = False) -> Tuple[bytes, int]:
        if not (0 <= entry_idx < self.count):
            raise IndexError(f"PSP entry {entry_idx} out of range [0, {self.count})")
        lba, _nsec, sz, meta = self.entries[entry_idx]
        if sz == 0:
            return b"", meta
        raw = self.source.read_slice(self.bin_name, lba * 2048, sz)
        if decompress and raw[:4] == b"LZP2":
            return lzp2_decompress(raw), meta
        return raw, meta

    def read_entry_slice(self, entry_idx: int, rel_off: int, size: int) -> bytes:
        if not (0 <= entry_idx < self.count):
            raise IndexError(f"PSP entry {entry_idx} out of range [0, {self.count})")
        lba, _nsec, sz, _meta = self.entries[entry_idx]
        if rel_off < 0 or size < 0 or rel_off + size > sz:
            raise ValueError(
                f"PspSm4lArchive.read_entry_slice OOB on #{entry_idx}: {rel_off}+{size} > {sz}"
            )
        return self.source.read_slice(self.bin_name, lba * 2048 + rel_off, size)

    def close(self) -> None:
        pass

    def __enter__(self) -> "PspSm4lArchive":
        return self

    def __exit__(self, *_exc) -> None:
        self.close()


def read_psp_sm4l_entry(
    psp_source: Union[VirtualSource, Path, str], archive_name: str, entry_idx: int
) -> Tuple[bytes, int]:
    """One-shot helper matching legacy read_psp_sm4l_entry signature (accepts .iso or directory)."""
    return PspSm4lArchive(psp_source, archive_name).read_entry(entry_idx, decompress=False)


# ============================================================================
# Region-Adaptive Canonical Archive Readers (PC / PS2 / PS3 / Optional PSP)
# Transparently map TW / EN / EU discs into the canonical TW Layer-1 ID space.
# ============================================================================

def _linkdata_idx_total_aligned(idx_bytes: bytes, count: int, big_endian: bool) -> Optional[int]:
    """Return total sector-aligned BIN size for `count` IDX entries, or None if IDX is too short."""
    if len(idx_bytes) < count * 12:
        return None
    e = ">" if big_endian else "<"
    off = 0
    for i in range(count):
        u, c, _b = struct.unpack_from(e + "III", idx_bytes, i * 12)
        sz = c if c else u
        off += (sz + 0x7FF) & ~0x7FF
    return off


class CanonicalPcLinkData:
    """Region-adaptive PC LINKDATA reader exposing canonical TW IDs (0..1570)."""

    def __init__(self, reader: LinkDataReader, region: str, source: VirtualSource):
        self._reader = reader
        self.region = region
        self.profile = PC_REGION_PROFILES[region]
        self.source = source
        self.prefix: str = self.profile["prefix"]
        self.entry_count: int = self.profile["entry_count"]
        self.station_diamond_tex_idx: int = self.profile["station_diamond_tex_idx"]
        self.station_capsule_tex_idx: int = self.profile["station_capsule_tex_idx"]
        self.station_ext_tex_base: int = self.profile["station_ext_tex_base"]
        self.camp_id: int = self.profile["camp_id"]
        self.chara_base: int = self.profile["chara_base"]

    def map_id(self, tw_id: int) -> int:
        return map_pc_tw_id_to_region(tw_id, self.region)

    def load(self, tw_id: int) -> bytes:
        return self._reader.load(self.map_id(tw_id))

    def load_native(self, native_id: int) -> bytes:
        return self._reader.load(native_id)

    def entry_size(self, tw_id: int) -> int:
        return self._reader.entry_size(self.map_id(tw_id))

    def read_entry_slice(self, tw_id: int, rel_off: int, size: int) -> bytes:
        return self._reader.read_entry_slice(self.map_id(tw_id), rel_off, size)

    def close(self) -> None:
        self._reader.close()

    def __enter__(self) -> "CanonicalPcLinkData":
        return self

    def __exit__(self, *_exc) -> None:
        self.close()


def open_pc_linkdata_canonical(pc_source: Union[VirtualSource, Path, str]) -> CanonicalPcLinkData:
    """Auto-detect PC region (TW LINKDATA_T 1571 / EN LINKDATA_UK 1572) and return canonical reader."""
    vs = VirtualSource.from_any(pc_source).resolve_usrdir("pc")
    for region, prof in PC_REGION_PROFILES.items():
        pref = prof["prefix"]
        idx_name = f"{pref}.IDX"
        bin_name = f"{pref}.BIN"
        if vs.exists(idx_name) and vs.exists(bin_name):
            idx_bytes = vs.read_bytes(idx_name)
            bin_sz = vs.file_size(bin_name)
            cnt = prof["entry_count"]
            tot = _linkdata_idx_total_aligned(idx_bytes, cnt, big_endian=False)
            if tot != bin_sz:
                raise ValueError(
                    f"PC {pref} size mismatch in {vs.display_name}: "
                    f"IDX({cnt}) aligned total {tot} != BIN {bin_sz}"
                )
            reader = LinkDataReader.from_source(vs, idx_name, bin_name, cnt, big_endian=False)
            return CanonicalPcLinkData(reader, region, vs)
    supported = ", ".join(f"{p['prefix']} ({p['entry_count']})" for p in PC_REGION_PROFILES.values())
    raise FileNotFoundError(
        f"No supported PC LINKDATA archive found in {vs.display_name} (supported: {supported})"
    )


class CanonicalPs2LinkData:
    """Region-adaptive PS2 Special LINKDATA reader (TW 1462 / EN 1463, delta=0)."""

    def __init__(self, archive: Ps2LinkArchive, region: str, source: VirtualSource):
        self._archive = archive
        self.region = region
        self.profile = PS2_REGION_PROFILES[region]
        self.source = source
        self.entry_count = archive.count
        self.entries = archive.entries

    def load(self, entry_id: int, decompress: bool = True) -> bytes:
        raw, _meta = self._archive.read_entry(entry_id, decompress=decompress)
        return raw

    def load_raw(self, entry_id: int) -> bytes:
        """Read raw (possibly LZP2-compressed) entry bytes without decompressing."""
        raw, _meta = self._archive.read_entry(entry_id, decompress=False)
        return raw

    def read_entry(self, entry_id: int, decompress: bool = True) -> Tuple[bytes, int]:
        return self._archive.read_entry(entry_id, decompress=decompress)

    def read_entry_slice(self, entry_id: int, rel_off: int, size: int) -> bytes:
        return self._archive.read_entry_slice(entry_id, rel_off, size)

    def open_se_archive(self) -> Ps2LinkArchive:
        return Ps2LinkArchive.from_source(self.source, "LINKSE")

    def open_voice_archive(self) -> Ps2LinkArchive:
        return Ps2LinkArchive.from_source(self.source, "LINKVOI")

    def open_movie_archive(self, part: int) -> Ps2LinkArchive:
        if part not in (0, 1):
            raise ValueError(f"PS2 movie part must be 0 or 1, got {part}")
        return Ps2LinkArchive.from_source(self.source, f"LINKMOV{part}")

    def close(self) -> None:
        self._archive.close()

    def __enter__(self) -> "CanonicalPs2LinkData":
        return self

    def __exit__(self, *_exc) -> None:
        self.close()


def open_ps2_linkdata_canonical(ps2_source: Union[VirtualSource, Path, str]) -> CanonicalPs2LinkData:
    """Auto-detect PS2 Special region (TW 1462 / EN 1463) from .iso or directory."""
    vs = VirtualSource.from_any(ps2_source).resolve_usrdir("ps2")
    arc = Ps2LinkArchive.from_source(vs, "LINKDATA")
    for region, prof in PS2_REGION_PROFILES.items():
        if arc.count == prof["entry_count"]:
            return CanonicalPs2LinkData(arc, region, vs)
    supported = ", ".join(f"{r} ({p['entry_count']})" for r, p in PS2_REGION_PROFILES.items())
    raise ValueError(
        f"Unsupported PS2 LINKDATA entry count {arc.count} in {vs.display_name} "
        f"(supported: {supported})"
    )


class CanonicalPs3LinkData:
    """Region-adaptive PS3 Empires LINKDATA reader mapping Asia (5073) / EU (5521) -> canonical TW IDs."""

    def __init__(
        self,
        reader: LinkDataReader,
        region: str,
        usrdir_source: VirtualSource,
        root_source: VirtualSource,
        decryption_info: dict,
    ):
        self._reader = reader
        self.region = region
        self.profile = PS3_REGION_PROFILES[region]
        self.source = usrdir_source
        self.root_source = root_source
        self.decryption_info = decryption_info
        self.entry_count: int = self.profile["entry_count"]
        self.station_id: int = self.profile["station_id"]
        self.station_mh_dlg_tex_idx: int = self.profile["station_mh_dlg_tex_idx"]
        self.benign_diff_tw_ids: Tuple[int, ...] = self.profile["benign_diff_tw_ids"]

    def map_id(self, tw_id: int) -> int:
        return map_ps3_tw_id_to_region(tw_id, self.region)

    def load(self, tw_id: int) -> bytes:
        return self._reader.load(self.map_id(tw_id))

    def load_native(self, native_id: int) -> bytes:
        return self._reader.load(native_id)

    def entry_size(self, tw_id: int) -> int:
        return self._reader.entry_size(self.map_id(tw_id))

    def read_entry_slice_native(self, native_id: int, rel_off: int, size: int) -> bytes:
        return self._reader.read_entry_slice(native_id, rel_off, size)

    def close(self) -> None:
        self._reader.close()

    def __enter__(self) -> "CanonicalPs3LinkData":
        return self

    def __exit__(self, *_exc) -> None:
        self.close()


def open_ps3_linkdata_canonical(ps3_source: Union[VirtualSource, Path, str]) -> CanonicalPs3LinkData:
    """Validate decryption, auto-detect PS3 Empires region (Asia 5073 / EU 5521), and return canonical reader."""
    root_vs = VirtualSource.from_any(ps3_source)
    dec_info = validate_ps3_source_decrypted(root_vs)
    usrdir = root_vs.resolve_usrdir("ps3")
    idx_bytes = usrdir.read_bytes("LINKDATA.IDX")
    bin_sz = usrdir.file_size("LINKDATA.BIN")

    for region, prof in PS3_REGION_PROFILES.items():
        cnt = prof["entry_count"]
        tot = _linkdata_idx_total_aligned(idx_bytes, cnt, big_endian=True)
        if tot == bin_sz:
            reader = LinkDataReader.from_source(usrdir, "LINKDATA.IDX", "LINKDATA.BIN", cnt, big_endian=True)
            return CanonicalPs3LinkData(reader, region, usrdir, root_vs, dec_info)

    supported = ", ".join(p["display_name"] for p in PS3_REGION_PROFILES.values())
    raise ValueError(
        f"Unrecognized PS3 Empires LINKDATA layout in {usrdir.display_name} "
        f"(IDX={len(idx_bytes)} B, BIN={bin_sz} B). Supported PS3 Empires releases: {supported}."
    )


# ---- Optional PSP SM4L Reader with Structural Fingerprint Auto-Discovery ----

def _psp_is_unittype(d: bytes) -> bool:
    if len(d) < 42 * 72 or (len(d) % 72) != 0:
        return False
    r0 = struct.unpack_from("<I", d, 0)[0]
    r1 = struct.unpack_from("<I", d, 72)[0]
    r41 = struct.unpack_from("<4I", d, 41 * 72)
    return r0 == 0 and r1 == 1 and r41 == (41, 3, 41, 41)


def _psp_is_skill(d: bytes) -> bool:
    if len(d) != 2524:
        return False
    cnt, o0, l0 = struct.unpack_from("<3I", d, 0)
    return cnt == 42 and o0 == 340 and l0 == 49


def _psp_is_wpncards(d: bytes) -> bool:
    if len(d) != 126 * 12288:
        return False
    m0, _fl0, _np0, _ps0, w0, h0, isz0 = struct.unpack_from("<HHHHHHI", d, 0)
    m125, _fl125, _np125, _ps125, w125, h125, isz125 = struct.unpack_from("<HHHHHHI", d, 125 * 12288)
    return (
        m0 == 0x1002 and w0 == 128 and h0 == 80 and isz0 == 10240
        and m125 == 0x1002 and w125 == 128 and h125 == 80 and isz125 == 10240
    )


def _psp_is_skill_tree(d: bytes) -> bool:
    """Validate 42x392 B skill_tree.bin (42 officers x 49 nodes x 8 B: 6 link IDs in {0..48, 0xFF} + 2 grid coords)."""
    if len(d) != 42 * 392:
        return False
    has_link = False
    for off in range(0, 42 * 392, 8):
        node = d[off : off + 8]
        for b in node[:6]:
            if b != 0xFF and b >= 49:
                return False
            if b != 0xFF:
                has_link = True
        if node[6] > 31 or node[7] > 15:
            return False
    return has_link


def _psp_is_dictionary(d: bytes) -> bool:
    if len(d) < 32:
        return False
    offs = struct.unpack_from("<6I", d, 0)
    if offs[0] != 24:
        return False
    if not all(offs[i] < offs[i + 1] < len(d) for i in range(5)):
        return False
    magics = (b"DICH", b"DICC", b"DICB", b"DICW", b"DICT")
    for i, m in enumerate(magics):
        if d[offs[i] : offs[i] + 4] != m:
            return False
    sub5 = d[offs[5] :]
    if len(sub5) < 8 + 5076:
        return False
    s5_hdr, s5_end = struct.unpack_from("<2I", sub5, 0)
    return s5_hdr == 8 and s5_end == 8 + 5076


_PSP_FINGERPRINT_CHECKS = {
    "unittype": _psp_is_unittype,
    "skill": _psp_is_skill,
    "wpncards": _psp_is_wpncards,
    "skill_tree": _psp_is_skill_tree,
    "dictionary": _psp_is_dictionary,
}


class PspCanonicalArchive:
    """Optional PSP Special SM4L archive wrapper with fingerprint-resolved Meng Huo entries."""

    def __init__(
        self,
        archive: PspSm4lArchive,
        region: str,
        resolved_entries: Dict[str, int],
        source: VirtualSource,
        experimental: bool,
    ):
        self._archive = archive
        self.region = region
        self.archive_name = archive.archive_name
        self.resolved_entries = dict(resolved_entries)
        self.source = source
        self.experimental = experimental
        self.count = archive.count
        self.entries = archive.entries

    def read_entry(self, entry_idx: int, decompress: bool = False) -> Tuple[bytes, int]:
        return self._archive.read_entry(entry_idx, decompress=decompress)

    def read_named(self, kind: str, decompress: bool = False) -> bytes:
        if kind not in self.resolved_entries:
            raise KeyError(
                f"PSP entry {kind!r} not available in region {self.region!r} ({self.archive_name})"
            )
        raw, _meta = self._archive.read_entry(self.resolved_entries[kind], decompress=decompress)
        return raw

    def read_unittype_row41(self) -> bytes:
        d = self.read_named("unittype")
        return d[41 * 72 : 42 * 72]

    def read_skill_bin(self) -> bytes:
        return self.read_named("skill")

    def read_skill_tree_bin(self) -> bytes:
        return self.read_named("skill_tree")

    def read_wpncards(self) -> bytes:
        return self.read_named("wpncards")

    def read_dict_map_coords_175(self) -> bytes:
        d = self.read_named("dictionary")
        sub5_off = struct.unpack_from("<I", d, 5 * 4)[0]
        coords = d[sub5_off + 8 : sub5_off + 8 + 5076]
        if len(coords) != 5076:
            raise ValueError(f"PSP dictionary sub[5] coords length {len(coords)} != 5076")
        return coords

    def open_voice_archive(self) -> PspSm4lArchive:
        return PspSm4lArchive(self.source, "LINKVOI00")

    def close(self) -> None:
        self._archive.close()

    def __enter__(self) -> "PspCanonicalArchive":
        return self

    def __exit__(self, *_exc) -> None:
        self.close()


def open_psp_sm4l_optional(
    psp_source: Optional[Union[VirtualSource, Path, str]],
    *,
    require_cht: bool = False,
) -> Optional[PspCanonicalArchive]:
    """Open optional PSP Special archive (Asia LINKDATA01_T or experimental JP LINKDATA01).

    Returns None if psp_source is None.
    Resolves the 5 neutral Meng Huo entries (unittype, skill, wpncards, skill_tree, dictionary)
    via fast known-index verification first, then full structural fingerprint scanning across
    all archive entries (enabling experimental PSP Japan ULJM-05514 compatibility).
    """
    if psp_source is None:
        return None
    usrdir = VirtualSource.from_any(psp_source).resolve_usrdir("psp")

    detected_region: Optional[str] = None
    detected_archive_name: Optional[str] = None
    for region, prof in PSP_REGION_PROFILES.items():
        for cand in prof["archive_candidates"]:
            if usrdir.exists(f"{cand}.IDX") and usrdir.exists(f"{cand}.BIN"):
                detected_region = region
                detected_archive_name = cand
                break
        if detected_region is not None:
            break

    if detected_region is None or detected_archive_name is None:
        raise FileNotFoundError(
            f"No supported PSP LINKDATA01_T or LINKDATA01 archive found in {usrdir.display_name}"
        )

    prof = PSP_REGION_PROFILES[detected_region]
    if require_cht and not prof["has_cht_text"]:
        raise ValueError(
            f"Traditional Chinese (TW) Meng Huo build requires PSP Special Asia (ULAS-42213 / LINKDATA01_T), "
            f"but found {detected_archive_name} ({prof['display_name']}) in {usrdir.display_name}."
        )

    arc = PspSm4lArchive(usrdir, detected_archive_name)
    resolved: Dict[str, int] = {}
    known = prof["known_entries"]

    # Step 1: Fast path — verify known Asia indices first (only trust known_entries if expected_count matches)
    expected_cnt = prof["expected_count"]
    count_matches = expected_cnt is None or arc.count == expected_cnt
    if count_matches:
        for kind, checker in _PSP_FINGERPRINT_CHECKS.items():
            k_idx = known.get(kind)
            if k_idx is not None and 0 <= k_idx < arc.count:
                raw, _meta = arc.read_entry(k_idx, decompress=False)
                if checker(raw):
                    resolved[kind] = k_idx

    # Only carry CHT-specific known indices (message=8, calligraphy=49) when expected_count
    # AND all 5 neutral fingerprints matched their expected Asia slots without shifting!
    if prof["has_cht_text"] and count_matches and len(resolved) == len(_PSP_FINGERPRINT_CHECKS):
        for extra_kind in ("message", "calligraphy"):
            k_idx = known.get(extra_kind)
            if k_idx is not None and 0 <= k_idx < arc.count:
                resolved[extra_kind] = k_idx

    # Step 2: Structural fingerprint full-table scan for any unresolved neutral entries (e.g. PSP JP)
    unresolved = [k for k in _PSP_FINGERPRINT_CHECKS if k not in resolved]
    if unresolved:
        matches: Dict[str, List[int]] = {k: [] for k in unresolved}
        for i in range(arc.count):
            _lba, _nsec, sz, _meta = arc.entries[i]
            if sz == 0:
                continue
            # Cheap size pre-filter before disk read
            maybe_any = False
            for k in unresolved:
                if k == "skill" and sz == 2524:
                    maybe_any = True
                elif k == "skill_tree" and sz == 16464:
                    maybe_any = True
                elif k == "wpncards" and sz == 126 * 12288:
                    maybe_any = True
                elif k == "unittype" and sz >= 42 * 72 and (sz % 72) == 0:
                    maybe_any = True
                elif k == "dictionary" and sz >= 5108:
                    maybe_any = True
            if not maybe_any:
                continue
            raw, _m = arc.read_entry(i, decompress=False)
            for k in unresolved:
                if _PSP_FINGERPRINT_CHECKS[k](raw):
                    matches[k].append(i)
        for k in unresolved:
            if len(matches[k]) == 1:
                resolved[k] = matches[k][0]
            elif len(matches[k]) > 1:
                raise ValueError(
                    f"Ambiguous PSP structural fingerprint for {k!r} in {detected_archive_name}: "
                    f"matched indices {matches[k]}"
                )

    missing = [k for k in _PSP_FINGERPRINT_CHECKS if k not in resolved]
    if missing:
        raise ValueError(
            f"PSP archive {detected_archive_name} in {usrdir.display_name} failed structural "
            f"fingerprint verification; missing entries: {missing}"
        )

    return PspCanonicalArchive(
        archive=arc,
        region=detected_region,
        resolved_entries=resolved,
        source=usrdir,
        experimental=bool(prof["experimental"]),
    )


# ============================================================================
# Unified TW Big5 Stock Table Loader (Retail SafeDisc SM5_WIN.exe Safe!)
# ============================================================================

_KOEI_STOCK_BIG5_PUA_CODES = (0xFA40, 0xFA41, 0xFA42, 0xFA43)
_CACHED_CP950_FALLBACK_SET: Optional[frozenset[int]] = None


def _build_cp950_fallback_set() -> set[int]:
    global _CACHED_CP950_FALLBACK_SET
    if _CACHED_CP950_FALLBACK_SET is None:
        codes = set(_KOEI_STOCK_BIG5_PUA_CODES)
        for b0 in range(0xA1, 0xFA):
            for b1 in (*range(0x40, 0x7F), *range(0xA1, 0xFF)):
                try:
                    bytes((b0, b1)).decode("cp950")
                    codes.add((b0 << 8) | b1)
                except UnicodeDecodeError:
                    pass
        _CACHED_CP950_FALLBACK_SET = frozenset(codes)
    return set(_CACHED_CP950_FALLBACK_SET)


def _try_extract_stock_big5_from_pe(exe_bytes: bytes) -> Optional[set[int]]:
    """Attempt to read & validate the 2,916-code strictly ascending Big5 table at RVA 0x314938."""
    if len(exe_bytes) < 0x100 or exe_bytes[:2] != b"MZ":
        return None
    pe_off = struct.unpack_from("<I", exe_bytes, 0x3C)[0]
    if pe_off + 24 > len(exe_bytes) or exe_bytes[pe_off : pe_off + 4] != b"PE\x00\x00":
        return None
    n_sec = struct.unpack_from("<H", exe_bytes, pe_off + 6)[0]
    opt_sz = struct.unpack_from("<H", exe_bytes, pe_off + 20)[0]
    sec_base = pe_off + 24 + opt_sz
    if sec_base + n_sec * 40 > len(exe_bytes):
        return None

    rva = TW_STOCK_BIG5_TABLE_RVA
    table_bytes = TW_STOCK_BIG5_COUNT * 2
    foff: Optional[int] = None
    for i in range(n_sec):
        vsz, vaddr, rsz, rptr = struct.unpack_from("<4I", exe_bytes, sec_base + i * 40 + 8)
        if vaddr <= rva and (rva - vaddr) + table_bytes <= rsz:
            cand = rptr + (rva - vaddr)
            if cand + table_bytes <= len(exe_bytes):
                foff = cand
            break
    if foff is None:
        return None

    codes = struct.unpack_from(f"<{TW_STOCK_BIG5_COUNT}H", exe_bytes, foff)
    # Strict validity check: retail SafeDisc-packed SM5_WIN.exe encrypts .rdata on disk,
    # so random/encrypted bytes will never satisfy 0xA140 start + strict monotonic ascent.
    if codes[0] != 0xA140 or not (0xF900 <= codes[-1] <= 0xFEFE):
        return None
    for i in range(len(codes) - 1):
        if codes[i] >= codes[i + 1]:
            return None
    return set(codes)


def load_valid_big5_info(
    pc_source: Union[VirtualSource, Path, str],
    *,
    quiet: bool = False,
) -> Tuple[set[int], set[int], dict]:
    """Load TW Big5 validation sets from pc_source with SafeDisc-encrypted EXE fallback.

    Probes SM5_WIN.exe, SM5_clean_fix7.exe, and SM5_hd_laa.exe; if any contains a valid
    unencrypted 2,916-entry ascending Big5 table at RVA 0x314938, uses it directly.
    Otherwise (retail SafeDisc-packed SM5_WIN.exe or EXE absent), logs INFO and falls back
    to CP950 + KOEI PUA + EXTRA_BIG5_CODES without raising FileNotFoundError.
    """
    vs = VirtualSource.from_any(pc_source)
    ext_set = set(EXTRA_BIG5_CODES)
    checked_exes: List[str] = []

    for exe_name in PC_REGION_PROFILES["tw"]["exe_candidates"]:
        if not vs.exists(exe_name):
            continue
        checked_exes.append(exe_name)
        exe_bytes = vs.read_bytes(exe_name)
        stock = _try_extract_stock_big5_from_pe(exe_bytes)
        if stock is not None:
            valid = stock | ext_set
            return stock, valid, {
                "mode": "exe",
                "exe": exe_name,
                "stock_count": len(stock),
                "valid_count": len(valid),
            }

    stock = _build_cp950_fallback_set() - ext_set
    valid = stock | ext_set
    if not quiet:
        reason = (
            f"packed/encrypted on disk ({', '.join(checked_exes)})"
            if checked_exes
            else "no TW executable found"
        )
        print(
            f"[INFO] Stock Big5 table at RVA 0x{TW_STOCK_BIG5_TABLE_RVA:X} unavailable ({reason}); "
            f"using CP950 + EXTRA_BIG5_CODES ({len(valid)} codes) validation."
        )
    return stock, valid, {
        "mode": "cp950_fallback",
        "exe": checked_exes[0] if checked_exes else None,
        "stock_count": len(stock),
        "valid_count": len(valid),
    }


def load_valid_big5_set(
    pc_source: Union[VirtualSource, Path, str],
    *,
    return_stock: bool = False,
    quiet: bool = False,
) -> Union[set[int], Tuple[set[int], set[int]]]:
    """Load TW valid Big5 code set (compatible with both single-set and (stock, valid) callers)."""
    stock, valid, _info = load_valid_big5_info(pc_source, quiet=quiet)
    return (stock, valid) if return_stock else valid


# ============================================================================
# PSP 0x1002 Texture, PS3/PC GT1G, _hdmod .sm5pak & Tiled AI-SR Helpers
# ============================================================================

def unswizzle_psp_8bpp(data: bytes, w: int, h: int) -> bytes:
    """Unswizzle PSP GE 8bpp texture (16 bytes wide x 8 rows tall tiles)."""
    out = bytearray(w * h)
    bx_cnt = w // 16
    by_cnt = h // 8
    src = 0
    for by in range(by_cnt):
        for bx in range(bx_cnt):
            for y in range(8):
                dst = (by * 8 + y) * w + bx * 16
                out[dst : dst + 16] = data[src : src + 16]
                src += 16
    return bytes(out)


def decode_psp_tex_8bpp(buf: bytes, off: int) -> Tuple[int, int, bytearray]:
    """Decode PSP 0x1002 8bpp texture (supports both linear and GE-swizzled fl & 0x100)."""
    m, fl, _npal, _pal_sz, w, h, img_sz = struct.unpack_from("<HHHHHHI", buf, off)
    if m != 0x1002:
        raise ValueError(f"Bad PSP 0x1002 magic {m:#x} at {off:#x}")
    img = buf[off + 16 : off + 16 + img_sz]
    pal = buf[off + 16 + img_sz : off + 16 + img_sz + 1024]
    if (fl & 0x100) != 0:
        img = unswizzle_psp_8bpp(img, w, h)
    max_a = max(pal[3::4]) if len(pal) >= 4 else 255
    rgba = bytearray(w * h * 4)
    for i in range(w * h):
        ci = img[i]
        r, g, b, a = pal[ci * 4 : ci * 4 + 4]
        if max_a <= 0x80:
            a = min(255, a * 2)
        rgba[i * 4 : i * 4 + 4] = bytes((r, g, b, a))
    return w, h, rgba


def split_gt1g_textures(blob: bytes, big_endian: bool = False) -> List[bytes]:
    e = ">" if big_endian else "<"
    magic, ver, sz, toff, cnt = struct.unpack_from(e + "4s4sIII", blob, 0)
    if (big_endian and magic != b"G1TG") or ((not big_endian) and magic != b"GT1G"):
        raise ValueError(f"Invalid G1T magic {magic!r} {ver!r}")
    unk18 = struct.unpack_from(e + "I", blob, 24)[0]
    offs = struct.unpack_from(f"{e}{cnt}I", blob, toff)
    base = toff + unk18
    return [blob[base + offs[i] : (base + offs[i + 1] if i + 1 < cnt else sz)] for i in range(cnt)]


def pack_gt1g_0500_le(textures: List[bytes]) -> bytes:
    """Pack raw PC GT1G0500 texture records (8B header + pixel data) with meta=[1]*cnt."""
    return build_gt1g_pc(textures, [1] * len(textures))


def convert_g1t_ps3_to_pc(data: bytes, is_minimap: bool = False) -> bytes:
    """Convert PS3 G1TG 0050/0060 (plat=1) -> PC GT1G 0500 (plat=0).
    For 3D textures (DXT1/3/5), pixel payload is copied verbatim.
    For minimaps (fmt=0x01 ARGB8 linear), pixels are bswap32'd to BGRA8."""
    if not data:
        return b""
    magic, ver, total_sz, hdr_sz, tex_cnt, plat = struct.unpack_from(">4s4sIIII", data, 0)
    if magic != b"G1TG":
        raise ValueError(f"Bad G1T magic {magic!r}")
    if ver not in (b"0050", b"0060"):
        raise ValueError(f"Unexpected G1T version {ver!r}")
    if plat != 1:
        raise ValueError(f"Unexpected G1T platform {plat}")

    out = bytearray(data)
    struct.pack_into("<4s4sIIII", out, 0, b"GT1G", b"0500", total_sz, hdr_sz, tex_cnt, 0)
    table_end = hdr_sz + tex_cnt * 4
    out[24:table_end] = bswap32_bytes(data[24:table_end])

    offs = struct.unpack_from(f">{tex_cnt}I", data, hdr_sz)
    for i, rel_off in enumerate(offs):
        tex_pos = hdr_sz + rel_off
        next_pos = (hdr_sz + offs[i + 1]) if (i + 1 < tex_cnt) else len(data)
        b0, fmt, dim, b3, b4, b5, b6, b7 = data[tex_pos : tex_pos + 8]
        if b7 != 0:
            raise ValueError(f"Unsupported G1T ext_flag={b7:#x} in tex {i}")
        out[tex_pos + 0] = NIBSWAP8[b0]
        out[tex_pos + 1] = fmt
        out[tex_pos + 2] = NIBSWAP8[dim]
        out[tex_pos + 3] = NIBSWAP8[b3]
        out[tex_pos + 4] = NIBSWAP8[b4]
        out[tex_pos + 5] = NIBSWAP8[b5]
        out[tex_pos + 6] = NIBSWAP8[b6]
        out[tex_pos + 7] = b7

        if is_minimap:
            if fmt != 0x01:
                raise ValueError(f"Unexpected minimap G1T fmt={fmt:#x}")
            pix_start = tex_pos + 8
            out[pix_start:next_pos] = bswap32_bytes(data[pix_start:next_pos])
        else:
            if fmt not in (0x06, 0x07, 0x08):
                raise ValueError(f"Unexpected 3D G1T fmt={fmt:#x}")
    return bytes(out)


def decode_ps3_g1t_tex_rgba(t: bytes, texconv: Path, tmp_dir: Path, tag: str) -> Tuple[int, int, bytearray]:
    """Decode a PS3 BE G1T texture record -> RGBA8 bytearray (supports 0xAC 1024x4096)."""
    fmt = t[1]
    dim = t[2]
    if dim == 0xAC:
        w, h = 1024, 4096
    else:
        w = 1 << (dim & 0xF)
        h = 1 << ((dim >> 4) & 0xF)
    pix = t[8:]
    if fmt == 0x08:
        dds = make_dds_dxt(w, h, "DXT5", pix[: (w // 4) * (h // 4) * 16])
        return texconv_decode_to_rgba(texconv, tmp_dir, tag, dds)
    if fmt == 0x06:
        dds = make_dds_dxt(w, h, "DXT1", pix[: (w // 4) * (h // 4) * 8])
        return texconv_decode_to_rgba(texconv, tmp_dir, tag, dds)
    if fmt == 0x01:
        raw = pix[: w * h * 4]
        rgba = bytearray(w * h * 4)
        rgba[0::4] = raw[1::4]
        rgba[1::4] = raw[2::4]
        rgba[2::4] = raw[3::4]
        rgba[3::4] = raw[0::4]
        return w, h, rgba
    raise ValueError(f"Unsupported PS3 G1T format 0x{fmt:02X} for {tag}")


def decode_pc_g1t_tex_rgba(t: bytes, texconv: Path, tmp_dir: Path, tag: str) -> Tuple[int, int, bytearray]:
    """Decode a PC LE GT1G texture record (BGRA8 / DXT1 / DXT5) -> RGBA8 bytearray."""
    fmt = t[1]
    dim = t[2]
    w = 1 << (dim & 0xF)
    h = 1 << (dim >> 4)
    if fmt == 0x01:
        pix = t[8 : 8 + w * h * 4]
        rgba = bytearray(len(pix))
        rgba[0::4] = pix[2::4]
        rgba[1::4] = pix[1::4]
        rgba[2::4] = pix[0::4]
        rgba[3::4] = pix[3::4]
        return w, h, rgba
    if fmt not in (0x06, 0x08):
        raise ValueError(f"Unsupported PC G1T fmt 0x{fmt:02X} for {tag}")
    fourcc = "DXT1" if fmt == 0x06 else "DXT5"
    bsize = (w // 4) * (h // 4) * (8 if fmt == 0x06 else 16)
    dds = make_dds_dxt(w, h, fourcc, t[8 : 8 + bsize])
    dw, dh, rgba = texconv_decode_to_rgba(texconv, tmp_dir, tag, dds)
    if (dw, dh) != (w, h):
        raise RuntimeError(f"Decoded PC G1T dims {(dw, dh)} != {(w, h)} for {tag}")
    return dw, dh, rgba


def extract_ps3_loadbg_dxt1(ps3_ld: LinkDataReader, ps3_eid: int) -> bytes:
    """Extract 2048x1024 DXT1 raw pixels (1,048,576 B) from a PS3 loadbg LZP2/G1TG entry."""
    dec = lzp2_decompress(ps3_ld.load(ps3_eid))
    tex_blobs, _ = extract_gt1g_textures(dec, big_endian=True)
    pix = tex_blobs[0][8 : 8 + 1048576]
    if len(pix) != 1048576:
        raise ValueError(f"PS3 #{ps3_eid} DXT1 pixel len {len(pix)} != 1048576")
    return pix


def read_hdmod_sm5pak_entry(pak_path: Path, entry_id: int, tex_idx: int) -> Optional[Tuple[int, int, int, bytes]]:
    """Read an uncompressed mip0 pixel buffer from read-only _hdmod .sm5pak (returns w, h, ksg_fmt, raw_bytes)."""
    if not pak_path.exists():
        return None
    with open(pak_path, "rb") as f:
        hdr = f.read(64)
        magic, _ver, _flags, cnt, idx_off, idx_bytes = struct.unpack_from("<IIIIQQ", hdr, 0)
        if magic != 0x314B5035:
            return None
        f.seek(idx_off)
        raw = f.read(idx_bytes)
        for i in range(cnt):
            e = struct.unpack_from("<iHBB Q HHBBBB II QII QII Q 8s", raw, i * 80)
            if e[0] == entry_id and e[1] == tex_idx:
                eflags, kfmt, w, h = e[2], e[3], e[5], e[6]
                top_off, top_csz, top_rsz = e[13], e[14], e[15]
                tail_off, tail_csz, tail_rsz = e[16], e[17], e[18]
                if (eflags & 4) and top_rsz > 0:
                    f.seek(top_off)
                    comp = f.read(top_csz)
                    pix = lz4_decompress_raw_block(comp, top_rsz) if (eflags & 2) else comp
                else:
                    f.seek(tail_off)
                    comp = f.read(tail_csz)
                    pix = lz4_decompress_raw_block(comp, tail_rsz) if (eflags & 1) else comp
                return w, h, kfmt, pix
    return None


def save_rgba_png(path: Path, w: int, h: int, rgba: bytes) -> None:
    """Save raw RGBA8 pixels losslessly as a PNG via Pillow."""
    from PIL import Image
    path.parent.mkdir(parents=True, exist_ok=True)
    Image.frombytes("RGBA", (w, h), bytes(rgba)).save(path)


def ai_upscale_rgba_tiled_dict(
    items: Dict[str, Tuple[int, int, bytes, int, int]],
    cache_dir: Path,
    texconv: Path,
    tmp_dir: Path,
    ai_python: Path,
    ai_model: Path,
    no_ai: bool = False,
) -> Tuple[Dict[str, bytearray], str]:
    """Tiled 512x512 CUDA 4x_IllustrationJaNai_V1_DAT2 -> Lanczos RGB / Bicubic Alpha with RGB edge dilation."""
    cache_dir.mkdir(parents=True, exist_ok=True)
    out: Dict[str, bytearray] = {}
    missing: Dict[str, Tuple[int, int, bytes, int, int]] = {}
    for k, (sw, sh, rgba, dw, dh) in items.items():
        h8 = hashlib.sha256(rgba).hexdigest()[:12]
        cpath = cache_dir / f"{k}_{h8}_{dw}x{dh}.rgba"
        if (not no_ai) and cpath.exists() and cpath.stat().st_size == dw * dh * 4:
            out[k] = bytearray(cpath.read_bytes())
        else:
            missing[k] = (sw, sh, rgba, dw, dh)
    if not missing:
        return out, "ai_dat2(cached)"

    if (not no_ai) and ai_python.exists() and ai_model.exists():
        helper_src = r'''
import json, sys
from pathlib import Path
import numpy as np
from PIL import Image
import torch
import spandrel

jobs = json.loads(Path(sys.argv[1]).read_text(encoding="utf-8"))
desc = spandrel.ModelLoader(device="cuda").load_from_file(jobs["model"])
model = desc.model.eval().float().cuda()

def dilate_rgb(rgb, alpha, iters=6):
    mask = alpha > 4
    rgb = rgb.copy()
    h, w, _ = rgb.shape
    for _ in range(iters):
        for dy, dx in [(-1, 0), (1, 0), (0, -1), (0, 1)]:
            sy = slice(max(0, -dy), h - max(0, dy))
            sx = slice(max(0, -dx), w - max(0, dx))
            dy_s = slice(max(0, dy), h - max(0, -dy))
            dx_s = slice(max(0, dx), w - max(0, -dx))
            fill = (~mask[dy_s, dx_s]) & mask[sy, sx]
            rgb[dy_s, dx_s][fill] = rgb[sy, sx][fill]
            mask[dy_s, dx_s] |= fill
    return rgb

def run_tiled_rgb(arr_u8, tile=512, pad=16):
    h, w, _ = arr_u8.shape
    if h <= tile and w <= tile:
        with torch.no_grad():
            ten = torch.from_numpy(arr_u8).permute(2, 0, 1).unsqueeze(0).float().cuda() / 255.0
            res = model(ten).clamp(0.0, 1.0).squeeze(0).permute(1, 2, 0).cpu().numpy()
            return (res * 255.0 + 0.5).astype(np.uint8)
    out = np.zeros((h * 4, w * 4, 3), dtype=np.uint8)
    for y0 in range(0, h, tile):
        for x0 in range(0, w, tile):
            y1 = min(h, y0 + tile)
            x1 = min(w, x0 + tile)
            py0, px0 = max(0, y0 - pad), max(0, x0 - pad)
            py1, px1 = min(h, y1 + pad), min(w, x1 + pad)
            patch = arr_u8[py0:py1, px0:px1]
            with torch.no_grad():
                ten = torch.from_numpy(patch).permute(2, 0, 1).unsqueeze(0).float().cuda() / 255.0
                res = model(ten).clamp(0.0, 1.0).squeeze(0).permute(1, 2, 0).cpu().numpy()
                u8 = (res * 255.0 + 0.5).astype(np.uint8)
            oy0, ox0 = (y0 - py0) * 4, (x0 - px0) * 4
            oy1, ox1 = oy0 + (y1 - y0) * 4, ox0 + (x1 - x0) * 4
            out[y0 * 4 : y1 * 4, x0 * 4 : x1 * 4] = u8[oy0:oy1, ox0:ox1]
    return out

for item in jobs["items"]:
    sw, sh, dw, dh = item["sw"], item["sh"], item["dw"], item["dh"]
    rgba = np.frombuffer(Path(item["in_raw"]).read_bytes(), dtype=np.uint8).reshape(sh, sw, 4)
    rgb = dilate_rgb(rgba[:, :, :3], rgba[:, :, 3])
    alpha = rgba[:, :, 3]
    rgb4 = run_tiled_rgb(rgb)
    rgb_out = Image.fromarray(rgb4, "RGB").resize((dw, dh), Image.Resampling.LANCZOS)
    alp_out = Image.fromarray(alpha, "L").resize((dw, dh), Image.Resampling.BICUBIC)
    res = Image.merge("RGBA", (*rgb_out.split(), alp_out)).tobytes()
    Path(item["out_raw"]).write_bytes(res)
'''
        job_items = []
        for k, (sw, sh, rgba, dw, dh) in missing.items():
            h8 = hashlib.sha256(rgba).hexdigest()[:12]
            in_raw = tmp_dir / f"sr_in_{k}.rgba"
            out_raw = cache_dir / f"{k}_{h8}_{dw}x{dh}.rgba"
            in_raw.write_bytes(rgba)
            job_items.append({
                "key": k, "sw": sw, "sh": sh, "dw": dw, "dh": dh,
                "in_raw": str(in_raw), "out_raw": str(out_raw),
            })
        jpath = tmp_dir / "sr_tiled_jobs.json"
        jpath.write_text(json.dumps({"model": str(ai_model), "items": job_items}), encoding="utf-8")
        hpy = tmp_dir / "sr_tiled_helper.py"
        hpy.write_text(helper_src, encoding="utf-8")
        proc = subprocess.run([str(ai_python), str(hpy), str(jpath)], capture_output=True, text=True)
        if proc.returncode == 0:
            for item in job_items:
                out[item["key"]] = bytearray(Path(item["out_raw"]).read_bytes())
            return out, "ai_dat2_cuda"
        print(f"  WARN: Tiled AI SR failed (rc={proc.returncode}): {proc.stderr.strip()[:220]}; using texconv CUBIC")

    for k, (sw, sh, rgba, dw, dh) in missing.items():
        out[k] = texconv_resize_rgba(texconv, tmp_dir, f"cub_{k}", sw, sh, rgba, dw, dh)
    return out, "texconv_cubic"


# ============================================================================
# Shared Koei 3D / Animation / VFX / BulletData Converters (PS3 BE -> PC LE)
# Used by both build_common_movesets.py and build_common_menghuo.py (0 cycles!)
# ============================================================================

def split_5blk(blob: bytes, big_endian: bool) -> List[bytes]:
    e = ">" if big_endian else "<"
    hdr = struct.unpack_from(e + "8I", blob, 0)
    if hdr[0] != 5:
        raise ValueError(f"Expected 5-block header, got count={hdr[0]}")
    pos = 32
    blocks = []
    for sz in hdr[1:6]:
        blocks.append(blob[pos : pos + sz])
        pos += sz
    if pos != len(blob):
        raise ValueError(f"5-block size mismatch: {pos} != {len(blob)}")
    return blocks


def pack_5blk_le(blocks: List[bytes]) -> bytes:
    if len(blocks) != 5:
        raise ValueError(f"Expected 5 blocks, got {len(blocks)}")
    hdr = struct.pack("<8I", 5, *(len(b) for b in blocks), 0, 0)
    return hdr + b"".join(blocks)


def split_anim_block(blk: bytes, big_endian: bool) -> Tuple[int, List[bytes]]:
    e = ">" if big_endian else "<"
    cnt = struct.unpack_from(e + "I", blk, 0)[0]
    sizes = struct.unpack_from(f"{e}{cnt}I", blk, 4)
    pos = (4 + cnt * 4 + 15) & ~15
    items: List[bytes] = []
    for s in sizes:
        items.append(blk[pos : pos + s] if s else b"")
        pos += s
    if pos != len(blk):
        raise ValueError(f"Anim block cursor mismatch: {pos} != {len(blk)}")
    return cnt, items


def pack_anim_block_le(items: List[bytes]) -> bytes:
    cnt = len(items)
    hdr_end = (4 + cnt * 4 + 15) & ~15
    hdr = bytearray(hdr_end)
    struct.pack_into("<I", hdr, 0, cnt)
    for i, it in enumerate(items):
        if len(it) % 16 != 0:
            raise ValueError(f"Anim[{i}] size {len(it)} not 16B aligned")
        struct.pack_into("<I", hdr, 4 + i * 4, len(it))
    return bytes(hdr) + b"".join(items)


def convert_g1a(ps3_g1a: bytes, strip_bone0: bool = False) -> bytes:
    """Convert PS3 G1A_0042 -> PC _A1G2400 with optional virtual bone[0] strip."""
    if len(ps3_g1a) < 0x34 or ps3_g1a[:8] != b"G1A_0042":
        raise ValueError(f"Invalid PS3 G1A header: {ps3_g1a[:8]!r}")
    sz16 = struct.unpack_from(">I", ps3_g1a, 8)[0]
    if sz16 * 16 != len(ps3_g1a):
        raise ValueError(f"PS3 G1A size mismatch: {sz16 * 16} != {len(ps3_g1a)}")

    b12 = ps3_g1a[12]
    b13 = ps3_g1a[13]
    pc_b13 = ((b13 & 1) << 7) | (((b13 >> 1) & 7) << 4) | ((b13 >> 4) & 0xF)
    u0e = struct.unpack_from(">H", ps3_g1a, 14)[0]
    dur = struct.unpack_from(">f", ps3_g1a, 16)[0]
    data_off16 = struct.unpack_from(">I", ps3_g1a, 20)[0]
    n_sec = struct.unpack_from(">I", ps3_g1a, 0x20)[0]
    sub_off16 = struct.unpack_from(">I", ps3_g1a, 0x24)[0]

    nb1, maxb1 = struct.unpack_from(">2H", ps3_g1a, 0x30)
    t1_pairs = [struct.unpack_from(">2I", ps3_g1a, 0x34 + i * 8) for i in range(nb1)]

    has_bone0 = strip_bone0 and nb1 > 0 and t1_pairs[0][0] == 0
    if not has_bone0:
        out = bytearray(len(ps3_g1a))
        out[0:8] = b"_A1G2400"
        struct.pack_into("<IBBHfIII", out, 8, sz16, b12, pc_b13, u0e, dur, data_off16, 0, 0)
        out[0x20:] = bswap32_bytes(ps3_g1a[0x20:])
        struct.pack_into("<2H", out, 0x30, nb1, maxb1)
        if sub_off16 != 0:
            sub_pos = 0x20 + sub_off16 * 16
            nb2, maxb2 = struct.unpack_from(">2H", ps3_g1a, sub_pos)
            struct.pack_into("<2H", out, sub_pos, nb2, maxb2)
        return bytes(out)

    t1_new = t1_pairs[1:]
    has_t2 = sub_off16 != 0
    t2_pairs: List[Tuple[int, int]] = []
    t2_new: List[Tuple[int, int]] = []
    sub_pos = 0
    maxb2 = 0
    if has_t2:
        sub_pos = 0x20 + sub_off16 * 16
        nb2, maxb2 = struct.unpack_from(">2H", ps3_g1a, sub_pos)
        t2_pairs = [struct.unpack_from(">2I", ps3_g1a, sub_pos + 4 + i * 8) for i in range(nb2)]
        t2_new = [p for p in t2_pairs if p[0] != 0]

    old_data_base = data_off16 * 16
    old_bone0_off = 0x30 + t1_pairs[0][1] * 16
    all_t_offs = sorted(
        set(
            [0x30 + rel * 16 for _, rel in t1_pairs]
            + ([sub_pos + rel * 16 for _, rel in t2_pairs] if has_t2 else [])
        )
    )
    if all_t_offs[0] != old_bone0_off:
        raise ValueError(f"bone[0] track {old_bone0_off:#x} is not first track {all_t_offs[0]:#x}")
    old_bone1_off = all_t_offs[1] if len(all_t_offs) > 1 else old_data_base
    if len(all_t_offs) > 1:
        min_kept_srel16 = None
        for idx_o, toff in enumerate(all_t_offs[1:]):
            nxt_o = all_t_offs[idx_o + 2] if idx_o + 2 < len(all_t_offs) else old_data_base
            p = toff + 4
            while p + 8 <= nxt_o:
                kcnt, srel = struct.unpack_from(">2I", ps3_g1a, p)
                if kcnt == 0 and srel == 0:
                    break
                abs_spline_pos = toff + srel * 16
                if abs_spline_pos < old_data_base:
                    raise ValueError(f"Spline before data_base: {abs_spline_pos:#x} < {old_data_base:#x}")
                rel_from_data16 = (abs_spline_pos - old_data_base) // 16
                if min_kept_srel16 is None or rel_from_data16 < min_kept_srel16:
                    min_kept_srel16 = rel_from_data16
                p += 8
        b0_data_bytes = (min_kept_srel16 or 0) * 16
    else:
        b0_data_bytes = len(ps3_g1a) - old_data_base
    if b0_data_bytes < 0 or b0_data_bytes % 16 != 0:
        raise ValueError(f"Unexpected bone[0] keyframe payload span: {b0_data_bytes}")

    t1_end_raw = 0x30 + 4 + len(t1_new) * 8
    new_sub_pos = (t1_end_raw + 15) & ~15
    if has_t2:
        new_sub_off16 = (new_sub_pos - 0x20) // 16
        t2_end_raw = new_sub_pos + 4 + len(t2_new) * 8
        new_tracks_base = (t2_end_raw + 15) & ~15
    else:
        new_sub_off16 = 0
        new_tracks_base = new_sub_pos

    kept_tracks_bytes = old_data_base - old_bone1_off
    new_data_base = new_tracks_base + kept_tracks_bytes
    if new_data_base % 16 != 0:
        raise ValueError(f"Unaligned new_data_base: {new_data_base}")
    new_data_off16 = new_data_base // 16
    delta_spline16 = b0_data_bytes // 16

    kept_data = bswap32_bytes(ps3_g1a[old_data_base + b0_data_bytes :])
    total_len = new_data_base + len(kept_data)
    if total_len % 16 != 0:
        raise ValueError(f"Unaligned output G1A length: {total_len}")

    out = bytearray(total_len)
    out[0:8] = b"_A1G2400"
    struct.pack_into("<IBBHfIII", out, 8, total_len // 16, b12, pc_b13, u0e, dur, new_data_off16, 0, 0)
    struct.pack_into("<4I", out, 0x20, n_sec, new_sub_off16, 0, 0)

    struct.pack_into("<2H", out, 0x30, len(t1_new), maxb1)
    for i, (bid, old_rel16) in enumerate(t1_new):
        old_pos = 0x30 + old_rel16 * 16
        new_pos = (old_pos - old_bone1_off) + new_tracks_base
        struct.pack_into("<2I", out, 0x34 + i * 8, bid, (new_pos - 0x30) // 16)

    if has_t2:
        struct.pack_into("<2H", out, new_sub_pos, len(t2_new), maxb2)
        for i, (bid, old_rel16) in enumerate(t2_new):
            old_pos = sub_pos + old_rel16 * 16
            new_pos = (old_pos - old_bone1_off) + new_tracks_base
            struct.pack_into("<2I", out, new_sub_pos + 4 + i * 8, bid, (new_pos - new_sub_pos) // 16)

    track_bytes = bytearray(bswap32_bytes(ps3_g1a[old_bone1_off:old_data_base]))
    for idx_o, toff in enumerate(all_t_offs[1:]):
        rel_in_tb = toff - old_bone1_off
        next_rel = (
            all_t_offs[idx_o + 2] - old_bone1_off
            if idx_o + 2 < len(all_t_offs)
            else len(track_bytes)
        )
        p = rel_in_tb + 4
        while p + 8 <= next_rel:
            kcnt, srel = struct.unpack_from("<2I", track_bytes, p)
            if kcnt == 0 and srel == 0:
                break
            if srel < delta_spline16:
                raise ValueError(f"Track spline rel underflow: {srel} < {delta_spline16}")
            struct.pack_into("<I", track_bytes, p + 4, srel - delta_spline16)
            p += 8

    out[new_tracks_base:new_data_base] = track_bytes
    out[new_data_base:] = kept_data
    return bytes(out)


def g1a_max_bone_id(pc_g1a: bytes) -> int:
    if not pc_g1a:
        return -1
    nb1, _maxb1 = struct.unpack_from("<2H", pc_g1a, 0x30)
    mx = -1
    for i in range(nb1):
        bid = struct.unpack_from("<I", pc_g1a, 0x34 + i * 8)[0]
        if bid > mx:
            mx = bid
    return mx


def convert_mov_block(ps3_b0: bytes) -> bytes:
    if len(ps3_b0) != 512 * 64:
        raise ValueError(f"Unexpected MOV block size: {len(ps3_b0)}")
    out = bytearray(len(ps3_b0))
    for row in range(512):
        r = ps3_b0[row * 64 : (row + 1) * 64]
        f0, f1, anim_id = struct.unpack_from(">III", r, 0)
        h0c = struct.unpack_from(">H", r, 0x0C)[0]
        b0e_13 = r[0x0E:0x14]
        u14, u18 = struct.unpack_from(">II", r, 0x14)
        b1c_23 = r[0x1C:0x24]
        shorts = [0x00FF if x == 0x01FF else x for x in struct.unpack_from(">8H", r, 0x24)]
        tail = struct.unpack_from(">3I", r, 0x34)

        if f1 & 0x10000000:
            f0 |= 0x00002000
        f1 &= ~0x18000000
        if 14 <= row <= 21 and (f0 != 0 or anim_id != 0):
            f0 |= 0x00002000

        if f0 != 0 or anim_id != 0:
            if row == 11:
                f0 |= 0x80000000
            elif row in (27, 28, 31, 32, 33, 34, 35, 36):
                f0 &= ~0x00000010
            elif row in (82, 83):
                f0 &= ~0x00000100
            elif row == 361:
                f0 |= 0x00080000
            elif row == 406:
                f1 &= ~0x00100000
                if b0e_13[2] == 5:
                    b0e_13 = b0e_13[:2] + b"\x00" + b0e_13[3:]

        struct.pack_into(
            "<IIIH6sII8s8H3I",
            out,
            row * 64,
            f0, f1, anim_id, h0c, b0e_13, u14, u18, b1c_23, *shorts, *tail,
        )
    return bytes(out)


def convert_atk_block(ps3_b1: bytes) -> bytes:
    if len(ps3_b1) != 192 * 64:
        raise ValueError(f"Unexpected ATK block size: {len(ps3_b1)}")
    out = bytearray(len(ps3_b1))
    for row in range(192):
        r = ps3_b1[row * 64 : (row + 1) * 64]
        u00, u04 = struct.unpack_from(">II", r, 0)
        u08 = struct.unpack_from(">H", r, 0x08)[0]
        b0a_11 = r[0x0A:0x12]
        u12 = struct.unpack_from(">H", r, 0x12)[0]
        b14_15 = r[0x14:0x16]
        u16 = struct.unpack_from(">H", r, 0x16)[0]
        b18_1f = r[0x18:0x20]
        u20 = struct.unpack_from(">H", r, 0x20)[0]
        b22_23 = r[0x22:0x24]
        u24 = struct.unpack_from(">H", r, 0x24)[0]
        b26_27 = r[0x26:0x28]
        u28 = struct.unpack_from(">H", r, 0x28)[0]
        b2a_2b = r[0x2A:0x2C]
        u2c = struct.unpack_from(">H", r, 0x2C)[0]
        b2e_2f = r[0x2E:0x30]
        tail16 = r[0x30:0x40]
        b28 = 0xFF if u28 >= 0xFF else u28
        b2c = 0xFF if u2c >= 0xFF else u2c
        struct.pack_into(
            "<IIH8sH2sH8sH2sH2sB2sB2s16s2s",
            out,
            row * 64,
            u00, u04, u08, b0a_11, u12, b14_15, u16, b18_1f,
            u20, b22_23, u24, b26_27, b28, b2a_2b, b2c, b2e_2f,
            tail16, b"\x00\x00",
        )
    return bytes(out)


def convert_moveset_5blk(ps3_blob: bytes) -> Tuple[bytes, dict]:
    blks = split_5blk(ps3_blob, big_endian=True)
    pc_b0 = convert_mov_block(blks[0])
    pc_b1 = convert_atk_block(blks[1])

    out_anim_blks: List[bytes] = []
    anim_counts: List[int] = []
    max_body_bone = -1
    for bi in (2, 3, 4):
        _cnt, items = split_anim_block(blks[bi], big_endian=True)
        strip_b0 = (bi == 2)
        conv_items: List[bytes] = []
        non_empty = 0
        for it in items:
            if it:
                c = convert_g1a(it, strip_bone0=strip_b0)
                if bi == 2:
                    mb = g1a_max_bone_id(c)
                    if mb > max_body_bone:
                        max_body_bone = mb
                conv_items.append(c)
                non_empty += 1
            else:
                conv_items.append(b"")
        out_anim_blks.append(pack_anim_block_le(conv_items))
        anim_counts.append(non_empty)

    out_blob = pack_5blk_le([pc_b0, pc_b1, *out_anim_blks])
    return out_blob, {
        "bytes": len(out_blob),
        "b2_anims": anim_counts[0],
        "b3_anims": anim_counts[1],
        "b4_anims": anim_counts[2],
        "max_body_bone_id": max_body_bone,
    }


def build_preview_bin2(pc_moveset_blob: bytes, pc_template_bin2: bytes) -> bytes:
    """Build standard PC 5-block .bin2 preview motion from converted main moveset."""
    m_blks = split_5blk(pc_moveset_blob, big_endian=False)
    t_blks = split_5blk(pc_template_bin2, big_endian=False)

    b0 = bytearray(t_blks[0])
    b0[0:64] = m_blks[0][0:64]
    b1 = t_blks[1]

    out_anim: List[bytes] = []
    for bi in (2, 3, 4):
        cnt, items = split_anim_block(m_blks[bi], big_endian=False)
        only0 = [items[0]] + [b""] * (cnt - 1)
        out_anim.append(pack_anim_block_le(only0))
    return pack_5blk_le([bytes(b0), b1, *out_anim])


def convert_g1ms_0032(chunk: bytes) -> bytes:
    tag, ver, csz, hdr_sz = struct.unpack_from(">4s4sII", chunk, 0)
    if tag != b"G1MS" or ver not in (b"0031", b"0032"):
        raise ValueError(f"Unexpected G1MS {tag!r} {ver!r}")
    b0 = BITREV8[chunk[16]]
    n_bones, n_ids, n_groups, pad_u16 = struct.unpack_from(">HHHH", chunk, 20)
    out = bytearray(struct.pack("<4s4sII", b"SM1G", b"1300", csz, hdr_sz))
    out.extend(bytes((b0, chunk[17], chunk[18], chunk[19])))
    out.extend(struct.pack("<HHHH", n_bones, n_ids, n_groups, pad_u16))
    out.extend(bswap16_bytes(chunk[28:hdr_sz]))
    out.extend(bswap32_bytes(chunk[hdr_sz:]))
    if len(out) != len(chunk):
        raise ValueError(f"SM1G len mismatch: {len(out)} != {len(chunk)}")
    return bytes(out)


def convert_coll_0012(chunk: bytes) -> bytes:
    tag, ver, csz, cnt = struct.unpack_from(">4s4sII", chunk, 0)
    if tag != b"COLL" or ver != b"0012":
        raise ValueError(f"Unexpected COLL {tag!r} {ver!r}")
    out = bytearray(struct.pack("<4s4sII", b"LLOC", b"2100", csz, cnt))
    pos = 16
    for _ in range(cnt):
        sub_hi, sub_lo, ssz = struct.unpack_from(">HHI", chunk, pos)
        out.extend(struct.pack("<HHI", sub_lo, sub_hi, ssz))
        out.extend(bswap32_bytes(chunk[pos + 8 : pos + ssz]))
        pos += ssz
    if pos != csz:
        raise ValueError(f"COLL cursor mismatch: {pos} != {csz}")
    return bytes(out)


def convert_nuno_0024(chunk: bytes) -> bytes:
    """Convert PS3 NUNO 0024 -> PC ONUN 3200 (cloth & ponytail/tassel physics)."""
    tag, ver, csz, n_sub = struct.unpack_from(">4s4sII", chunk, 0)
    if tag != b"NUNO" or ver != b"0024":
        raise ValueError(f"Unexpected NUNO {tag!r} {ver!r}")
    subs_out = bytearray()
    pos = 16
    for _ in range(n_sub):
        sub_hi, sub_lo, ssz, cnt = struct.unpack_from(">HHII", chunk, pos)
        if sub_lo == 1:
            sub_body = bytearray()
            ep = pos + 12
            for _ in range(cnt):
                _u0, n_pts, n_w, n_i1, n_i2, n_coll = struct.unpack_from(">6I", chunk, ep)
                sub_body.extend(bswap32_bytes(chunk[ep : ep + 0x48]))
                h48, b4a, b4b = struct.unpack_from(">HBB", chunk, ep + 0x48)
                sub_body.extend(struct.pack("<HBB", h48, b4a, b4b))
                sub_body.extend(bswap32_bytes(chunk[ep + 0x4C : ep + 0x54]))
                ep += 0x64
                pts_sz = n_pts * 40
                sub_body.extend(bswap32_bytes(chunk[ep : ep + pts_sz]))
                ep += pts_sz
                for _ in range(n_w):
                    sub_body.extend(bswap32_bytes(chunk[ep : ep + 0x24]))
                    sub_body.extend(chunk[ep + 0x24 : ep + 0x28])
                    sub_body.extend(bswap32_bytes(chunk[ep + 0x28 : ep + 0x30]))
                    ep += 0x30
                tail_sz = (n_i1 + n_i2 + n_coll) * 4
                sub_body.extend(bswap32_bytes(chunk[ep : ep + tail_sz]))
                ep += tail_sz
            if ep != pos + ssz:
                raise ValueError(f"NUNO sub1 cursor mismatch: {ep} != {pos + ssz}")
            subs_out.extend(struct.pack("<HHII", sub_lo, sub_hi, 12 + len(sub_body), cnt))
            subs_out.extend(sub_body)
        elif sub_lo == 2:
            sub_body = bytearray()
            ep = pos + 12
            for _ in range(cnt):
                _parent_bone, _unk04, n_pts, n_coll = struct.unpack_from(">4I", chunk, ep)
                sub_body.extend(bswap32_bytes(chunk[ep : ep + 0x34]))
                sub_body.extend(chunk[ep + 0x34 : ep + 0x38])
                sub_body.extend(bswap32_bytes(chunk[ep + 0x38 : ep + 0x40]))
                ep += 0x50
                var_sz = n_pts * 32 + n_coll * 4
                sub_body.extend(bswap32_bytes(chunk[ep : ep + var_sz]))
                ep += var_sz
            if ep != pos + ssz:
                raise ValueError(f"NUNO sub2 cursor mismatch: {ep} != {pos + ssz}")
            subs_out.extend(struct.pack("<HHII", sub_lo, sub_hi, 12 + len(sub_body), cnt))
            subs_out.extend(sub_body)
        else:
            raise ValueError(f"Unsupported NUNO sub {sub_hi:#x}/{sub_lo:#x}")
        pos += ssz
    if pos != csz:
        raise ValueError(f"NUNO cursor mismatch: {pos} != {csz}")
    return struct.pack("<4s4sII", b"ONUN", b"3200", 16 + len(subs_out), n_sub) + bytes(subs_out)


def convert_g1mg_weapon(chunk: bytes) -> bytes:
    """Convert PS3 G1MG 0043 (rigid/skinned weapons & bodies) -> PC GM1G 0400 (DX9)."""
    tag, ver, csz = struct.unpack_from(">4s4sI", chunk, 0)
    if tag != b"G1MG" or ver != b"0043" or chunk[12:16] != b"PS3\x00":
        raise ValueError(f"Unexpected weapon G1MG header: {tag!r} {ver!r} {chunk[12:16]!r}")
    unk16 = struct.unpack_from(">I", chunk, 16)[0]
    bbox = struct.unpack_from(">6f", chunk, 20)
    n_sub = struct.unpack_from(">I", chunk, 44)[0]

    sub_list: List[Tuple[int, int, bytes]] = []
    sub_map: Dict[int, Tuple[int, bytes]] = {}
    spos = 48
    for _ in range(n_sub):
        st, ssz, scnt = struct.unpack_from(">III", chunk, spos)
        body = chunk[spos + 12 : spos + ssz]
        sub_list.append((st, scnt, body))
        sub_map[st] = (scnt, body)
        spos += ssz
    if spos != csz:
        raise ValueError(f"G1MG subchunk end mismatch: {spos} != {csz}")

    vd_cnt, vd_body = sub_map[0x10005]
    vb_cnt, vb_body = sub_map[0x10004]

    ps3_vbs = []
    p = 0
    for _ in range(vb_cnt):
        vb_unk, stride, nv, vb_flags = struct.unpack_from(">IIII", vb_body, p)
        p += 16
        raw_vb = vb_body[p : p + stride * nv]
        p += stride * nv
        ps3_vbs.append((vb_unk, stride, nv, vb_flags, raw_vb))
    if p != len(vb_body):
        raise ValueError("G1MG 0x10004 trailing bytes")

    ps3_vds = []
    vb_to_elements: Dict[int, List[Tuple[int, int, int, int, int, int]]] = {}
    p = 0
    for _ in range(vd_cnt):
        n_vb = struct.unpack_from(">I", vd_body, p)[0]
        p += 4
        vb_ids = list(struct.unpack_from(f">{n_vb}I", vd_body, p))
        p += n_vb * 4
        n_el = struct.unpack_from(">I", vd_body, p)[0]
        p += 4
        els = [struct.unpack_from(">HHBBBB", vd_body, p + k * 8) for k in range(n_el)]
        p += n_el * 8
        ps3_vds.append((vb_ids, els))
        for slot_i, vb_id in enumerate(vb_ids):
            vb_to_elements[vb_id] = [el for el in els if el[0] == slot_i]
    if p != len(vd_body):
        raise ValueError("G1MG 0x10005 trailing bytes")

    def map_elem(dt: int, sem: int) -> Tuple[int, int, int]:
        if dt == 0x02:
            return 0x02, 12, 12
        if dt == 0x0D:
            return 0x0D, 4, 4
        if dt == 0x05:
            return 0x05, 4, 4
        if dt == 0x0A:
            if sem == 0x01:
                return 0x00, 4, 4
            return 0x01, 4, 8
        if dt == 0x0B:
            if sem == 0x06:
                return 0x03, 8, 16
            return 0x02, 8, 12
        if dt == 0x01:
            return 0x01, 8, 8
        if dt == 0x03:
            return 0x03, 16, 16
        if dt == 0x00:
            return 0x00, 4, 4
        raise ValueError(f"Unsupported weapon vertex dtype={dt:#x} sem={sem:#x}")

    pc_sub4_out = bytearray()
    vb_new_el_map: Dict[int, Dict[Tuple[int, int, int], Tuple[int, int]]] = {}
    for vb_id, (vb_unk, old_stride, nv, _vb_flags, raw_vb) in enumerate(ps3_vbs):
        els_sorted = sorted(vb_to_elements.get(vb_id, []), key=lambda x: x[1])
        cur_off = 0
        ops = []
        el_remap = {}
        for _slot_i, old_off, old_dt, _pad, sem, sidx in els_sorted:
            new_dt, _old_sz, new_sz = map_elem(old_dt, sem)
            ops.append((old_off, cur_off, old_dt, new_dt))
            el_remap[(old_off, sem, sidx)] = (cur_off, new_dt)
            cur_off += new_sz
        new_stride = cur_off
        vb_new_el_map[vb_id] = el_remap
        pc_sub4_out.extend(struct.pack("<III", vb_unk, new_stride, nv))
        if nv == 0:
            continue
        in_fmt = ">"
        out_fmt = "<"
        for _oo, _no, old_dt, new_dt in ops:
            if old_dt == 0x02:
                in_fmt += "3f"; out_fmt += "3f"
            elif old_dt in (0x0D, 0x05):
                in_fmt += "4s"; out_fmt += "4s"
            elif old_dt == 0x0A and new_dt == 0x00:
                in_fmt += "e2x"; out_fmt += "f"
            elif old_dt == 0x0A and new_dt == 0x01:
                in_fmt += "2e"; out_fmt += "2f"
            elif old_dt == 0x0B and new_dt == 0x02:
                in_fmt += "3e2x"; out_fmt += "3f"
            elif old_dt == 0x0B and new_dt == 0x03:
                in_fmt += "4e"; out_fmt += "4f"
            elif old_dt == 0x01:
                in_fmt += "2f"; out_fmt += "2f"
            elif old_dt == 0x03:
                in_fmt += "4f"; out_fmt += "4f"
            elif old_dt == 0x00:
                in_fmt += "f"; out_fmt += "f"
            else:
                raise ValueError(f"Unhandled vertex op {old_dt:#x} -> {new_dt:#x}")
        in_st = struct.Struct(in_fmt)
        out_st = struct.Struct(out_fmt)
        if in_st.size != old_stride or out_st.size != new_stride:
            raise ValueError(f"VB stride mismatch: {in_st.size}!={old_stride} or {out_st.size}!={new_stride}")
        vbuf = bytearray(nv * new_stride)
        p_dst = 0
        for tup in in_st.iter_unpack(raw_vb):
            out_st.pack_into(vbuf, p_dst, *tup)
            p_dst += new_stride
        pc_sub4_out.extend(vbuf)

    pc_sub5_out = bytearray()
    for vb_ids, els in ps3_vds:
        pc_sub5_out.extend(struct.pack("<I", len(vb_ids)))
        for vid in vb_ids:
            pc_sub5_out.extend(struct.pack("<I", vid))
        pc_sub5_out.extend(struct.pack("<I", len(els)))
        for slot_i, old_off, _old_dt, pad, sem, sidx in els:
            new_off, new_dt = vb_new_el_map[vb_ids[slot_i]][(old_off, sem, sidx)]
            pc_sub5_out.extend(struct.pack("<HHBBBB", slot_i, new_off, new_dt, pad, sem, sidx))

    subs_out = bytearray()
    for st, scnt, body in sub_list:
        if st == 0x10001:
            buf = bytearray(bswap32_bytes(body[:4]))
            for k in range(scnt):
                rec = body[4 + k * 64 : 4 + (k + 1) * 64]
                buf.extend(bswap32_bytes(rec[:60]))
                buf.extend(bswap16_bytes(rec[60:64]))
            conv = bytes(buf)
        elif st == 0x10002:
            buf = bytearray()
            p = 0
            for _ in range(scnt):
                u0, n_tex, f14, f2 = struct.unpack_from(">IIII", body, p)
                p += 16
                buf.extend(struct.pack("<IIII", u0, n_tex, f14, f2))
                buf.extend(bswap16_bytes(body[p : p + n_tex * 12]))
                p += n_tex * 12
            conv = bytes(buf)
        elif st == 0x10003:
            buf = bytearray()
            p = 0
            for _ in range(scnt):
                n_par = struct.unpack_from(">I", body, p)[0]
                p += 4
                buf.extend(struct.pack("<I", n_par))
                for _ in range(n_par):
                    tsz, nsz, ptype, vcnt_u16, vtype_u16 = struct.unpack_from(">IIIHH", body, p)
                    buf.extend(struct.pack("<IIIHH", tsz, nsz, ptype, vcnt_u16, vtype_u16))
                    buf.extend(body[p + 16 : p + 16 + nsz])
                    buf.extend(bswap32_bytes(body[p + 16 + nsz : p + tsz]))
                    p += tsz
            conv = bytes(buf)
        elif st == 0x10004:
            conv = bytes(pc_sub4_out)
        elif st == 0x10005:
            conv = bytes(pc_sub5_out)
        elif st == 0x10006:
            conv = bswap32_bytes(body)
        elif st == 0x10007:
            buf = bytearray()
            p = 0
            for _ in range(scnt):
                n_idx, bits, _dyn = struct.unpack_from(">III", body, p)
                p += 12
                nbytes = n_idx * (bits >> 3)
                buf.extend(struct.pack("<II", n_idx, bits))
                buf.extend(bswap16_bytes(body[p : p + nbytes]) if bits == 16 else bswap32_bytes(body[p : p + nbytes]))
                pad = (-nbytes) & 3
                if pad:
                    buf.extend(b"\x00" * pad)
                p += nbytes + pad
            conv = bytes(buf)
        elif st == 0x10008:
            buf = bytearray()
            p = 0
            for _ in range(scnt):
                b0, b1, b2, b3 = body[p], body[p + 1], body[p + 2], body[p + 3]
                if b1 != 0 or b2 != 0:
                    raise ValueError(f"Unexpected non-zero middle bytes in 0x10008 flags: {b0:02X} {b1:02X} {b2:02X} {b3:02X}")
                f_lo = ((b0 >> 7) & 1) | (((b0 >> 6) & 1) << 1)
                f_hi = (b3 >> 4) & 0xF
                pc_flags = f_lo | (f_hi << 2)
                buf.extend(struct.pack("<I", pc_flags))
                buf.extend(bswap32_bytes(body[p + 4 : p + 36]))
                n_ent = struct.unpack_from(">I", body, p + 32)[0]
                p += 36
                buf.extend(bswap32_bytes(body[p : p + n_ent * 20]))
                p += n_ent * 20
            if p != len(body):
                raise ValueError("G1MG 0x10008 trailing bytes")
            conv = bytes(buf)
        elif st == 0x10009:
            buf = bytearray()
            p = 0
            for _ in range(scnt):
                hdr9 = struct.unpack_from(">9I", body, p)
                p += 36
                buf.extend(struct.pack("<5I", *hdr9[:5]))
                for _ in range(hdr9[3] + hdr9[4]):
                    buf.extend(body[p : p + 16])
                    v60, v61, v62 = struct.unpack_from(">III", body, p + 16)
                    p += 28
                    buf.extend(struct.pack("<III", v60, v61, v62))
                    if v62:
                        buf.extend(bswap32_bytes(body[p : p + v62 * 4]))
                        p += v62 * 4
            conv = bytes(buf)
        else:
            raise ValueError(f"Unknown weapon G1MG subchunk {st:#x}")

        subs_out.extend(struct.pack("<III", st, 12 + len(conv), scnt))
        subs_out.extend(conv)

    return (
        struct.pack("<4s4sI4sI6fI", b"GM1G", b"0400", 48 + len(subs_out), b"DX9\x00", unk16, *bbox, n_sub)
        + bytes(subs_out)
    )


def convert_g1m_weapon(blob: bytes) -> bytes:
    """Convert PS3 G1M_0034 weapon/character -> PC _M1G2300 (preserving LLOC & ONUN cloth)."""
    magic, ver, sz, hdr_sz, unk, n_chunks = struct.unpack_from(">4s4sIIII", blob, 0)
    if magic != b"G1M_" or ver != b"0034" or hdr_sz != 24 or sz != len(blob):
        raise ValueError(f"Unexpected PS3 weapon G1M header: {magic!r} {ver!r} hdr={hdr_sz} sz={sz}/{len(blob)}")
    chunks_out = bytearray()
    kept_chunks = 0
    pos = hdr_sz
    for _ in range(n_chunks):
        cm, cv, csz = struct.unpack_from(">4s4sI", blob, pos)
        cb = blob[pos : pos + csz]
        if cm == b"G1MF":
            if cv != b"0021" or csz != 144:
                raise ValueError(f"Unexpected G1MF {cv!r} len={csz}")
            chunks_out.extend(struct.pack("<4s4sI", b"FM1G", b"0200", 140))
            chunks_out.extend(bswap32_bytes(cb[12:140]))
            kept_chunks += 1
        elif cm == b"G1MS":
            chunks_out.extend(convert_g1ms_0032(cb))
            kept_chunks += 1
        elif cm == b"G1MM":
            if cv != b"0020":
                raise ValueError(f"Unexpected G1MM {cv!r}")
            chunks_out.extend(struct.pack("<4s4sI", b"MM1G", b"0200", csz))
            chunks_out.extend(bswap32_bytes(cb[12:]))
            kept_chunks += 1
        elif cm == b"G1MG":
            chunks_out.extend(convert_g1mg_weapon(cb))
            kept_chunks += 1
        elif cm == b"COLL":
            chunks_out.extend(convert_coll_0012(cb))
            kept_chunks += 1
        elif cm == b"NUNO":
            chunks_out.extend(convert_nuno_0024(cb))
            kept_chunks += 1
        elif cm == b"EXTR":
            pass
        else:
            raise ValueError(f"Unexpected PS3 weapon chunk {cm!r} {cv!r}")
        pos += csz
    if pos != len(blob):
        raise ValueError(f"G1M trailing bytes: {pos} != {len(blob)}")
    return (
        struct.pack("<4s4sIIII", b"_M1G", b"2300", hdr_sz + len(chunks_out), hdr_sz, unk, kept_chunks)
        + bytes(chunks_out)
    )


def validate_pc_g1m_strict(g1m_blob: bytes, label: str = "") -> dict:
    """Strict offline mirror of PC GG_KsgModelData_LoadFrom_M1G_S210."""
    magic, ver, sz, hdr_sz, _unk, nc = struct.unpack_from("<4s4sIIII", g1m_blob, 0)
    if magic != b"_M1G" or ver != b"2300" or sz != len(g1m_blob) or hdr_sz != 24:
        raise ValueError(f"[{label}] Invalid _M1G header: {magic!r} {ver!r} sz={sz}/{len(g1m_blob)}")

    pos = hdr_sz
    chunks: Dict[bytes, bytes] = {}
    sm1g_list: List[bytes] = []
    for _ in range(nc):
        ct, _cv, csz = struct.unpack_from("<4s4sI", g1m_blob, pos)
        cb = g1m_blob[pos : pos + csz]
        chunks[ct] = cb
        if ct == b"SM1G":
            sm1g_list.append(cb)
        pos += csz
    if pos != len(g1m_blob):
        raise ValueError(f"[{label}] G1M chunk end {pos} != {len(g1m_blob)}")

    for req in (b"FM1G", b"SM1G", b"MM1G", b"GM1G"):
        if req not in chunks:
            raise ValueError(f"[{label}] Missing required chunk {req!r}")

    n_bones = n_ids = n_groups = seek_delta = 0
    for si, sm in enumerate(sm1g_list):
        sm_hdr_sz = struct.unpack_from("<I", sm, 12)[0]
        _h0, h1, h2 = struct.unpack_from("<III", sm, 16)
        n_bones = h1 & 0xFFFF
        n_ids = (h1 >> 16) & 0xFFFF
        n_groups = h2 & 0xFFFF
        n_payload = 2 * (n_groups + n_ids)
        if n_payload > 0:
            n_payload = 4 * ((n_payload + 3) // 4)
        if 28 + n_payload > len(sm):
            raise ValueError(f"[{label}] SM1G[{si}] payload exceeds chunk size")
        seek_delta = sm_hdr_sz - 28 - n_payload
        if seek_delta < 0:
            raise ValueError(f"[{label}] SM1G[{si}] NEGATIVE SEEK ({seek_delta})")
        bone_end = 28 + n_payload + seek_delta + 48 * n_bones
        if bone_end != len(sm):
            raise ValueError(f"[{label}] SM1G[{si}] bone end {bone_end} != len {len(sm)}")

    gm = chunks[b"GM1G"]
    if gm[:8] != b"GM1G0400" or gm[12:16] != b"DX9\x00":
        raise ValueError(f"[{label}] Invalid GM1G header {gm[:16]!r}")
    nsub = struct.unpack_from("<I", gm, 44)[0]
    sp = 48
    sub_flags = []
    for _ in range(nsub):
        st, ssz, sc = struct.unpack_from("<III", gm, sp)
        if st == 0x10008:
            q = sp + 12
            for _ in range(sc):
                fl = struct.unpack_from("<I", gm, q)[0]
                if fl > 0xFF:
                    raise ValueError(f"[{label}] Corrupt 0x10008 submesh flags {fl:#x}")
                sub_flags.append(fl)
                nent = struct.unpack_from("<I", gm, q + 32)[0]
                q += 36 + nent * 20
        sp += ssz
    if sp != len(gm):
        raise ValueError(f"[{label}] GM1G subchunk end {sp} != {len(gm)}")

    if b"LLOC" in chunks:
        ll = chunks[b"LLOC"]
        if ll[:8] != b"LLOC2100":
            raise ValueError(f"[{label}] Invalid LLOC header {ll[:8]!r}")
        lcnt = struct.unpack_from("<I", ll, 12)[0]
        if lcnt > 0:
            ngrp = struct.unpack_from("<I", ll, 24)[0]
            lp = 28
            for _ in range(ngrp):
                _b, ccnt = struct.unpack_from("<II", ll, lp)
                lp += 8 + ccnt * 96
            if lp != len(ll):
                raise ValueError(f"[{label}] LLOC cursor {lp} != {len(ll)}")

    onun_sub1 = 0
    onun_sub2 = 0
    if b"ONUN" in chunks:
        on = chunks[b"ONUN"]
        if on[:8] != b"ONUN3200":
            raise ValueError(f"[{label}] Invalid ONUN header {on[:8]!r}")
        nsub_on = struct.unpack_from("<I", on, 12)[0]
        op = 16
        for _ in range(nsub_on):
            sl, sh, ssz, cnt = struct.unpack_from("<HHII", on, op)
            ep = op + 12
            if sl == 1:
                onun_sub1 += cnt
                for ei in range(cnt):
                    _u0, n_pts, n_w, n_i1, n_i2, n_coll = struct.unpack_from("<6I", on, ep)
                    adj_base = ep + 84 + n_pts * 16
                    for vi in range(n_pts):
                        nbrs = struct.unpack_from("<4i", on, adj_base + vi * 24)
                        for nb in nbrs:
                            if nb != -1 and not (0 <= nb < n_pts):
                                raise ValueError(f"[{label}] ONUN sub1[{ei}] vtx[{vi}] OOB neighbor {nb}")
                    ep += 84 + n_pts * 40 + n_w * 48 + (n_i1 + n_i2 + n_coll) * 4
                if ep != op + ssz:
                    raise ValueError(f"[{label}] ONUN sub1 cursor {ep} != {op + ssz}")
            elif sl == 2:
                onun_sub2 += cnt
                for _ in range(cnt):
                    _pb, _u4, n_pts, n_coll = struct.unpack_from("<4I", on, ep)
                    ep += 64 + n_pts * 32 + n_coll * 4
                if ep != op + ssz:
                    raise ValueError(f"[{label}] ONUN sub2 cursor {ep} != {op + ssz}")
            else:
                raise ValueError(f"[{label}] Unsupported ONUN sub_lo={sl} sub_hi={sh}")
            op += ssz
        if op != len(on):
            raise ValueError(f"[{label}] ONUN chunk end {op} != {len(on)}")

    return {
        "bytes": len(g1m_blob),
        "chunks": [k.decode("ascii") for k in chunks.keys()],
        "n_bones": n_bones,
        "n_ids": n_ids,
        "n_groups": n_groups,
        "sm1g_seek": seek_delta,
        "onun_sub1": onun_sub1,
        "onun_sub2": onun_sub2,
        "submesh_flags": [f"0x{f:02X}" for f in sub_flags],
    }


def validate_pc_g1t(g1t_blob: bytes, label: str = "") -> dict:
    magic, ver, sz, toff, cnt = struct.unpack_from("<4s4sIII", g1t_blob, 0)
    if magic != b"GT1G" or ver != b"0500" or sz != len(g1t_blob) or cnt < 1:
        raise ValueError(f"[{label}] Invalid PC GT1G header: {magic!r} {ver!r} sz={sz}/{len(g1t_blob)} cnt={cnt}")
    t0_off = struct.unpack_from("<I", g1t_blob, toff)[0]
    hdr0 = g1t_blob[toff + t0_off : toff + t0_off + 8]
    mip_pack, fmt, dim = hdr0[0], hdr0[1], hdr0[2]
    w = 1 << (dim & 0xF)
    h = 1 << ((dim >> 4) & 0xF)
    mips = (mip_pack >> 4) & 0xF
    return {"bytes": len(g1t_blob), "count": cnt, "fmt": fmt, "w": w, "h": h, "mips": mips}


def _g1fx_fix_pe_tree(
    out: bytearray, pe_base: int, hdr_off: int, delta: int, raw_sub: bytes, raw_delta: int
) -> None:
    cA, cB, cC, _cD, rA, rB, rC, _rD = struct.unpack_from("<8I", out, pe_base + hdr_off + 0x08)

    arr_A = pe_base + hdr_off + 0x18 + rA
    for i in range(cA):
        p = arr_A + i * 4
        elem = p + struct.unpack_from("<i", out, p)[0]
        bp = struct.unpack_from("<i", out, elem + 0x84)[0]
        if elem + 0x84 + bp + delta == pe_base:
            struct.pack_into("<i", out, elem + 0x84, bp + delta)

    arr_B = pe_base + hdr_off + 0x1C + rB
    for i in range(cB):
        p = arr_B + i * 4
        elem = p + struct.unpack_from("<i", out, p)[0]
        bp = struct.unpack_from("<i", out, elem + 0x64)[0]
        if elem + 0x64 + bp + delta == pe_base:
            struct.pack_into("<i", out, elem + 0x64, bp + delta)

    arr_C = pe_base + hdr_off + 0x20 + rC
    for i in range(cC):
        p = arr_C + i * 4
        elem = p + struct.unpack_from("<i", out, p)[0]
        _esz, ctype, cflags, _c3, _c4, c5, c6, c7 = struct.unpack_from("<6IiI", out, elem)
        if (cflags & 0x140) == 0x40:
            struct.pack_into("<I", out, elem + 0x08, cflags & ~0x40)
        if elem + 0x18 + c6 + delta == pe_base:
            struct.pack_into("<i", out, elem + 0x18, c6 + delta)

        par_off = elem + 0x1C + c7
        npar = struct.unpack_from("<I", out, par_off)[0]
        raw_par = par_off + raw_delta
        pairs = [struct.unpack_from(">2H", raw_sub, raw_par + 4 + k * 4) for k in range(npar)]
        if ctype == 3 and (5, 5) in pairs:
            pairs = [pr for pr in pairs if pr != (5, 5)]
            struct.pack_into("<I", out, par_off, len(pairs))
            for k in range(npar):
                if k < len(pairs):
                    struct.pack_into("<2H", out, par_off + 4 + k * 4, pairs[k][0], pairs[k][1])
                else:
                    struct.pack_into("<I", out, par_off + 4 + k * 4, 0)
        else:
            for k, (pk, pv) in enumerate(pairs):
                struct.pack_into("<2H", out, par_off + 4 + k * 4, pk, pv)

        mat_off = elem + 0x14 + c5
        raw_mat = mat_off + raw_delta
        u0, u1 = struct.unpack_from(">2H", raw_sub, raw_mat + 0x04)
        struct.pack_into("<2H", out, mat_off + 0x04, u0, u1)

        if ctype in (0, 1, 2):
            v0, v1 = struct.unpack_from(">2H", raw_sub, raw_mat + 0x18)
            struct.pack_into("<2H", out, mat_off + 0x18, v0, v1)
            w0 = struct.unpack_from(">H", raw_sub, raw_mat + 0x1C)[0]
            b2, b3 = raw_sub[raw_mat + 0x1E], raw_sub[raw_mat + 0x1F]
            struct.pack_into("<HBB", out, mat_off + 0x1C, w0, b2, b3)
            r, g, b, a = raw_sub[raw_mat + 0x20 : raw_mat + 0x24]
            out[mat_off + 0x20 : mat_off + 0x24] = bytes((b, g, r, a))
        elif ctype == 3:
            out[mat_off + 0x60 : mat_off + 0xE0] = raw_sub[raw_mat + 0x60 : raw_mat + 0xE0]
            _g1fx_fix_pe_tree(out, pe_base, (elem - pe_base) + 0x130, delta, raw_sub, raw_delta)


def convert_g1fx_0017_to_0016(ps3_blob: bytes) -> bytes:
    """Convert PS3 Empires G1FX0017 (BE) -> PC XF1G6100 (G1FX0016 LE)."""
    magic, ver, total_sz, hdr_sz, n_sub = struct.unpack_from(">4s4sIII", ps3_blob, 0)
    if magic != b"G1FX" or ver != b"0017" or hdr_sz != 0x10 or total_sz != len(ps3_blob):
        raise ValueError(f"Bad PS3 G1FX header: {magic!r} {ver!r} hdr={hdr_sz} sz={total_sz}/{len(ps3_blob)}")
    in_offs = list(struct.unpack_from(f">{n_sub}I", ps3_blob, 20))
    sub_outs: List[bytes] = []
    for k in range(n_sub):
        s_start = in_offs[k]
        s_end = in_offs[k + 1] if k + 1 < n_sub else total_sz
        sub_raw = ps3_blob[s_start:s_end]
        if len(sub_raw) < 0x54:
            raise ValueError(f"PS3 G1FX sub[{k}] too short: {len(sub_raw)}")
        n_eff = struct.unpack_from(">I", sub_raw, 0x50)[0]
        if n_eff == 0 or n_eff > 32:
            raise ValueError(f"Unexpected PS3 G1FX sub[{k}] child_count={n_eff}")
        out_sub = bytearray(bswap32_bytes(sub_raw[:0x54]))
        cur = 0x54
        for ei in range(n_eff):
            etype = struct.unpack_from(">I", sub_raw, cur)[0]
            if etype != 1:
                raise ValueError(f"Unsupported PS3 G1FX child etype={etype} at sub[{k}].eff[{ei}]")
            eff_hdr = sub_raw[cur : cur + 0x54]
            pe_off = cur + 0x54
            pe_sz, _u04, _cA, _cB, _cC, _cD, rA, rB, rC, rD = struct.unpack_from(">10I", sub_raw, pe_off)
            if pe_sz < 0x50 or pe_off + pe_sz > len(sub_raw):
                raise ValueError(f"Bad PS3 G1FX pe_sz={pe_sz:#x} at sub[{k}].eff[{ei}]")
            pe_raw = sub_raw[pe_off : pe_off + pe_sz]
            delta = rA - 0x38
            if delta < 0:
                raise ValueError(f"Unexpected PS3 G1FX rA={rA:#x} < 0x38 at sub[{k}].eff[{ei}]")
            pe_trimmed = pe_raw[:0x50] + pe_raw[0x50 + delta :]
            eff_out = bytearray(bswap32_bytes(eff_hdr) + bswap32_bytes(pe_trimmed))
            struct.pack_into("<I", eff_out, 0x54 + 0x00, pe_sz - delta)
            struct.pack_into("<4I", eff_out, 0x54 + 0x18, rA - delta, rB - delta, rC - delta, rD - delta)
            h0, h1 = struct.unpack_from(">2H", pe_raw, 0x28)
            struct.pack_into("<2H", eff_out, 0x54 + 0x28, h0, h1)
            eff_raw = sub_raw[cur : pe_off + pe_sz]
            _g1fx_fix_pe_tree(eff_out, 0x54, 0, delta, eff_raw, delta)
            out_sub.extend(eff_out)
            cur = pe_off + pe_sz
        if cur != len(sub_raw):
            raise ValueError(f"PS3 G1FX sub[{k}] unconsumed tail: cur={cur:#x} != len={len(sub_raw):#x}")
        sub_outs.append(bytes(out_sub))

    out_hdr_sz = 16 + n_sub * 4
    out_offs: List[int] = []
    cur = out_hdr_sz
    for sb in sub_outs:
        out_offs.append(cur)
        cur += len(sb)
    hdr = struct.pack("<4s4sII", b"XF1G", b"6100", cur, n_sub) + struct.pack(f"<{n_sub}I", *out_offs)
    return hdr + b"".join(sub_outs)


def validate_pc_xf1g_strict(xf_blob: bytes, label: str = "", max_tex_count: int = 125) -> dict:
    """Strictly validate a PC XF1G6100 blob."""
    if len(xf_blob) < 20:
        raise ValueError(f"{label}: XF1G too small ({len(xf_blob)} B)")
    magic, ver, total_sz, n_sub = struct.unpack_from("<4s4sII", xf_blob, 0)
    if magic != b"XF1G" or ver != b"6100" or total_sz != len(xf_blob) or n_sub == 0:
        raise ValueError(f"{label}: bad XF1G header {magic!r} {ver!r} sz={total_sz}/{len(xf_blob)} n_sub={n_sub}")
    offs = struct.unpack_from(f"<{n_sub}I", xf_blob, 16)
    total_effs = 0
    total_c = 0
    max_tex = -1

    for k in range(n_sub):
        s0 = offs[k]
        s1 = offs[k + 1] if k + 1 < n_sub else total_sz
        sub = xf_blob[s0:s1]
        if len(sub) < 0x54:
            raise ValueError(f"{label}: sub[{k}] truncated ({len(sub)} B)")
        n_eff = struct.unpack_from("<I", sub, 0x50)[0]
        if n_eff == 0 or n_eff > 32:
            raise ValueError(f"{label}: sub[{k}] invalid child_count={n_eff}")
        cur = 0x54
        for ei in range(n_eff):
            etype = struct.unpack_from("<I", sub, cur)[0]
            if etype != 1:
                raise ValueError(f"{label}: sub[{k}].eff[{ei}] unsupported etype={etype}")
            pe_base = cur + 0x54
            pe_sz, _u04, _cA, _cB, _cC, _cD, rA, _rB, _rC, _rD = struct.unpack_from("<10I", sub, pe_base)
            if pe_sz < 0x50 or pe_base + pe_sz > len(sub):
                raise ValueError(f"{label}: sub[{k}].eff[{ei}] invalid pe_sz={pe_sz:#x}")
            if rA != 0x38:
                raise ValueError(f"{label}: sub[{k}].eff[{ei}] unstripped SPU block (rA={rA:#x})")
            total_effs += 1

            def _walk_check(hdr_off: int) -> None:
                nonlocal total_c, max_tex
                base = pe_base + hdr_off
                _lcA, _lcB, lcC, _lcD, _lrA, _lrB, lrC, _lrD = struct.unpack_from("<8I", sub, base + 0x08)
                arr_C = base + 0x20 + lrC
                for ci in range(lcC):
                    p = arr_C + ci * 4
                    ce = p + struct.unpack_from("<i", sub, p)[0]
                    ints = struct.unpack_from("<44i", sub, ce)
                    ct, fl, c5, _c6, c7 = ints[1], ints[2], ints[5], ints[6], ints[7]
                    total_c += 1
                    if (fl & 0x140) == 0x40:
                        raise ValueError(f"{label}: sub[{k}].eff[{ei}].C[{ci}] bad PS3 cflags={fl:#x}")
                    par = ce + 0x1C + c7
                    npar = struct.unpack_from("<I", sub, par)[0]
                    if npar > 64:
                        raise ValueError(f"{label}: sub[{k}].eff[{ei}].C[{ci}] bad npar={npar}")
                    for j in range(npar):
                        pk, pv = struct.unpack_from("<2h", sub, par + 4 + j * 4)
                        if not (0 <= pk <= 15):
                            raise ValueError(f"{label}: sub[{k}].eff[{ei}].C[{ci}] invalid op key ({pk}, {pv})")
                        if pk == 1 and pv == 2 and ints[20] < 0:
                            raise ValueError(f"{label}: sub[{k}].eff[{ei}].C[{ci}] op (1,2) invalid")
                        if pk == 8 and (ints[24] < 0 or ints[38] < 0 or ints[39] < 0 or ints[40] < 0):
                            raise ValueError(f"{label}: sub[{k}].eff[{ei}].C[{ci}] op (8,{pv}) missing scale slot")
                        if pk == 9 and (ints[13] < 0 or ints[23] < 0 or ints[24] < 0):
                            raise ValueError(f"{label}: sub[{k}].eff[{ei}].C[{ci}] op (9,{pv}) missing slot")
                        if pk == 12 and (pv < 0 or pv + 8 >= 44 or ints[pv + 8] < 0):
                            raise ValueError(f"{label}: sub[{k}].eff[{ei}].C[{ci}] op (12,{pv}) invalid matrix slot")
                    mat = ce + 0x14 + c5
                    if ct in (0, 1, 2):
                        tid = struct.unpack_from("<H", sub, mat + 0x1C)[0]
                        if tid != 0xFFFF:
                            if tid >= max_tex_count:
                                raise ValueError(f"{label}: sub[{k}].eff[{ei}].C[{ci}] tex_id={tid} >= {max_tex_count}")
                            if tid > max_tex:
                                max_tex = tid
                    elif ct == 3:
                        _walk_check((ce - pe_base) + 0x130)

            _walk_check(0)
            cur = pe_base + pe_sz
        if cur != len(sub):
            raise ValueError(f"{label}: sub[{k}] trailing bytes cur={cur:#x} != len={len(sub):#x}")

    return {"bytes": total_sz, "n_sub": n_sub, "n_effs": total_effs, "n_c_elems": total_c, "max_tex": max_tex}


def convert_ps3_bullet_row_general(
    ps3_row: bytes,
    eff_slot_map: Optional[Dict[int, int]] = None,
    bullet_remap: Optional[Dict[int, int]] = None,
) -> bytes:
    """Convert any 96-byte PS3 Empires BulletData row -> PC 96-byte BulletData layout."""
    if len(ps3_row) != 96:
        raise ValueError(f"Expected 96B PS3 bullet row, got {len(ps3_row)}")
    out = bytearray(96)
    struct.pack_into("<2I", out, 0x00, *struct.unpack_from(">2I", ps3_row, 0x00))
    struct.pack_into("<H", out, 0x08, struct.unpack_from(">H", ps3_row, 0x08)[0])
    out[0x0A:0x12] = ps3_row[0x0A:0x12]
    struct.pack_into("<H", out, 0x12, struct.unpack_from(">H", ps3_row, 0x12)[0])
    out[0x14:0x16] = ps3_row[0x14:0x16]
    struct.pack_into("<H", out, 0x16, struct.unpack_from(">H", ps3_row, 0x16)[0])
    out[0x18:0x20] = ps3_row[0x18:0x20]
    struct.pack_into("<H", out, 0x20, struct.unpack_from(">H", ps3_row, 0x20)[0])
    out[0x22:0x24] = ps3_row[0x22:0x24]
    struct.pack_into("<H", out, 0x24, struct.unpack_from(">H", ps3_row, 0x24)[0])
    out[0x26:0x28] = ps3_row[0x26:0x28]

    u28 = struct.unpack_from(">H", ps3_row, 0x28)[0]
    u2c = struct.unpack_from(">H", ps3_row, 0x2C)[0]
    out[0x28] = 0xFF if u28 >= 0xFF else u28
    out[0x29:0x2B] = ps3_row[0x2A:0x2C]
    out[0x2B] = 0xFF if u2c >= 0xFF else u2c
    out[0x2C:0x2E] = ps3_row[0x2E:0x30]
    out[0x2E:0x36] = ps3_row[0x30:0x38]

    f40 = struct.unpack_from(">I", ps3_row, 0x40)[0]
    pc_f40 = (f40 & 0x7FF) | ((f40 >> 12) << 11)
    struct.pack_into("<I", out, 0x40, pc_f40)

    w0, w1 = struct.unpack_from(">2H", ps3_row, 0x44)
    struct.pack_into("<2H", out, 0x44, w0, w1)
    out[0x48:0x4E] = ps3_row[0x48:0x4E]

    c0, c1 = struct.unpack_from(">2H", ps3_row, 0x4E)
    if bullet_remap:
        c0 = bullet_remap.get(c0, c0)
        c1 = bullet_remap.get(c1, c1)
    out[0x4E] = 0x00 if c0 >= 0xFF else c0
    out[0x4F] = 0xFF if c1 >= 0xFF else c1

    raw_mdl = ps3_row[0x52]
    if raw_mdl in PS3_BULLET_MODEL_TO_PC:
        out[0x50] = PS3_BULLET_MODEL_TO_PC[raw_mdl]
    else:
        raise ValueError(f"Unmapped PS3 BulletData[0x52] projectile model_id: {raw_mdl}")

    raw_eff = ps3_row[0x53]
    if raw_eff == 0xFF:
        out[0x51] = 0xFF
    else:
        ps3_eff_slot = raw_eff + 125
        if eff_slot_map is not None:
            if ps3_eff_slot not in eff_slot_map:
                raise ValueError(f"Unmapped PS3 eff slot {ps3_eff_slot} (raw b53={raw_eff})")
            pc_eff_slot = eff_slot_map[ps3_eff_slot]
            if not (124 <= pc_eff_slot < 291):
                raise ValueError(f"Target PC eff slot {pc_eff_slot} out of [124..290]")
            out[0x51] = pc_eff_slot - 124
        else:
            out[0x51] = raw_eff

    out[0x52] = ps3_row[0x54]
    return bytes(out)


def verify_bullet_converter_golden(
    pc_bd: bytes,
    ps3_bd: bytes,
    pc_ld: Optional[LinkDataReader] = None,
    ps3_ld: Optional[LinkDataReader] = None,
) -> int:
    """Golden-check general PS3->PC BulletData converter on untouched PC rows & +125 effg1e base."""
    checked = 0
    for r in (0, 6, 21, 52, 86, 157):
        pr = pc_bd[r * 96 : (r + 1) * 96]
        cv = convert_ps3_bullet_row_general(ps3_bd[r * 96 : (r + 1) * 96], eff_slot_map=None)
        bad = [i for i in range(96) if i not in (0x2F, 0x51) and pr[i] != cv[i]]
        if bad:
            raise ValueError(f"BulletData golden mismatch on row {r} at offsets {bad}")
        checked += 1

    if pc_ld is not None and ps3_ld is not None:
        pc_b51 = pc_bd[4 * 96 + 0x51]
        ps3_b53 = ps3_bd[4 * 96 + 0x53]
        pc_slot = pc_b51 + 124
        ps3_slot = ps3_b53 + 125
        pc_eidx, pc_g1e = pc_ld.load(25), pc_ld.load(26)
        ps3_eidx, ps3_g1e = ps3_ld.load(26), ps3_ld.load(27)
        po, psz = struct.unpack_from("<2I", pc_eidx, 8 + pc_slot * 8)
        so, ssz = struct.unpack_from(">2I", ps3_eidx, 8 + ps3_slot * 8)
        conv = convert_g1fx_0017_to_0016(ps3_g1e[so : so + ssz])
        if conv != pc_g1e[po : po + psz]:
            raise ValueError(
                f"PS3 +125 effg1e golden mismatch on bul[4]: PC[{pc_slot}] ({psz}B) != conv(PS3[{ps3_slot}]) ({len(conv)}B)"
            )
    return checked



# ============================================================================
# Shared Map Binary Container & Format Converters (DAG Layer 0 -> maps & s27)
# Eliminates circular imports between build_common_maps, s27_jieting, s27_objects.
# ============================================================================

def split_kldm(mdlk: bytes) -> Tuple[bytes, List[bytes]]:
    if mdlk[:8] != b"KLDM0060":
        raise ValueError(f"Bad KLDM magic {mdlk[:8]!r}")
    cnt = struct.unpack_from("<I", mdlk, 8)[0]
    blobs: List[bytes] = []
    o = 16
    for _ in range(cnt):
        sz = struct.unpack_from("<I", mdlk, o + 8)[0]
        blobs.append(mdlk[o : o + sz])
        o += sz
    if o != len(mdlk):
        raise ValueError(f"KLDM trailing bytes: {o} != {len(mdlk)}")
    return mdlk[:16], blobs


def pack_kldm(hdr16: bytes, blobs: List[bytes]) -> bytes:
    out = bytearray(hdr16)
    struct.pack_into("<I", out, 8, len(blobs))
    for b in blobs:
        out.extend(b)
    return bytes(out)


def split_g1t_pc(g1t: bytes) -> Tuple[List[int], List[bytes]]:
    magic, ver, total_sz, hdr_sz, n_tex, plat, extra = struct.unpack_from("<4s4s5I", g1t, 0)
    if magic != b"GT1G" or ver != b"0500" or plat != 0 or extra != 0:
        raise ValueError(f"Bad PC GT1G header: {magic!r} {ver!r} plat={plat} extra={extra}")
    if total_sz != len(g1t) or hdr_sz != 28 + 4 * n_tex:
        raise ValueError(f"GT1G size/hdr mismatch: sz={total_sz}/{len(g1t)} hdr={hdr_sz}")
    flags = list(struct.unpack_from(f"<{n_tex}I", g1t, 28))
    offs = list(struct.unpack_from(f"<{n_tex}I", g1t, hdr_sz))
    blobs: List[bytes] = []
    for i in range(n_tex):
        s = hdr_sz + offs[i]
        e = (hdr_sz + offs[i + 1]) if (i + 1 < n_tex) else len(g1t)
        blobs.append(g1t[s:e])
    return flags, blobs


def pack_g1t_pc(flags: List[int], blobs: List[bytes]) -> bytes:
    n_tex = len(blobs)
    if len(flags) != n_tex:
        raise ValueError(f"flags len {len(flags)} != n_tex {n_tex}")
    hdr_sz = 28 + 4 * n_tex
    offs: List[int] = []
    rel = 4 * n_tex
    for b in blobs:
        offs.append(rel)
        rel += len(b)
    total_sz = hdr_sz + rel
    out = bytearray()
    out.extend(struct.pack("<4s4s5I", b"GT1G", b"0500", total_sz, hdr_sz, n_tex, 0, 0))
    if n_tex:
        out.extend(struct.pack(f"<{n_tex}I", *flags))
        out.extend(struct.pack(f"<{n_tex}I", *offs))
        for b in blobs:
            out.extend(b)
    if len(out) != total_sz:
        raise RuntimeError(f"pack_g1t_pc size mismatch: {len(out)} != {total_sz}")
    return bytes(out)


def convert_opl2(data: bytes) -> bytes:
    """Opl2.bin: bswap32 all 32-bit fields, then restore stage_row[+0x14..+0x20) as 6x u16."""
    if not data:
        return b""
    out = bytearray(bswap32_bytes(data))
    n_a = struct.unpack_from("<I", out, 16)[0]
    p_bc = 32 + 48 * n_a
    n_b = struct.unpack_from("<I", out, p_bc)[0]
    p_ic = p_bc + 16 + 48 * n_b
    _n_off, off_tbl_sz, off_data_sz = struct.unpack_from("<III", out, p_ic)
    p_sc = p_ic + 16 + off_tbl_sz + off_data_sz
    n_sr = struct.unpack_from("<I", out, p_sc)[0]
    p_sr = p_sc + 16
    for r in range(n_sr):
        off = p_sr + r * 960 + 0x14
        out[off : off + 12] = bswap16_bytes(data[off : off + 12])
    return bytes(out)


def convert_coll(data: bytes) -> bytes:
    """COLK0000: keep 8B magic, bswap32 headers/bbox/vtx/planes, bswap16 index slice."""
    if not data:
        return b""
    if data[:8] != b"COLK0000":
        raise ValueError(f"Bad COLK magic {data[:8]!r}")
    cnt = struct.unpack_from(">I", data, 8)[0]
    offs = struct.unpack_from(f">{cnt}I", data, 16)
    out = bytearray(bswap32_bytes(data))
    out[0:8] = b"COLK0000"

    seen_offs = set()
    for i, sub_off in enumerate(offs):
        if sub_off == 0 or sub_off in seen_offs:
            continue
        seen_offs.add(sub_off)
        _nv, _nt, _np, n_idx, _ob, _ov, off_idx, off_planes = struct.unpack_from(">8I", data, sub_off)
        idx_start = sub_off + off_idx
        idx_end = idx_start + n_idx * 2
        if idx_end > sub_off + off_planes:
            raise ValueError(f"COLK sub[{i}] idx end {idx_end} > planes {sub_off + off_planes}")
        out[idx_start:idx_end] = bswap16_bytes(data[idx_start:idx_end])
        if idx_end < sub_off + off_planes:
            out[idx_end : sub_off + off_planes] = b"\x00" * (sub_off + off_planes - idx_end)
    return bytes(out)


def _convert_map_g1ms(chunk: bytes) -> bytes:
    tag, ver, csz, hdr_sz = struct.unpack_from(">4s4sII", chunk, 0)
    if tag != b"G1MS" or ver != b"0031":
        raise ValueError(f"Unexpected map G1MS {tag!r} {ver!r}")
    b0 = BITREV8[chunk[16]]
    n_bones, n_ids, n_groups, pad_u16 = struct.unpack_from(">HHHH", chunk, 20)
    out = bytearray()
    out.extend(struct.pack("<4s4sII", b"SM1G", b"1300", csz, hdr_sz))
    out.extend(bytes((b0, chunk[17], chunk[18], chunk[19])))
    out.extend(struct.pack("<HHHH", n_bones, n_ids, n_groups, pad_u16))
    out.extend(bswap16_bytes(chunk[28:hdr_sz]))
    out.extend(bswap32_bytes(chunk[hdr_sz:]))
    if len(out) != len(chunk):
        raise ValueError(f"Map SM1G len mismatch: {len(out)} != {len(chunk)}")
    return bytes(out)


def _convert_map_g1mg(chunk: bytes) -> bytes:
    tag, ver, csz = struct.unpack_from(">4s4sI", chunk, 0)
    if tag != b"G1MG" or ver != b"0043" or chunk[12:16] != b"PS3\x00":
        raise ValueError(f"Unexpected map G1MG {tag!r} {ver!r} {chunk[12:16]!r}")
    unk16 = struct.unpack_from(">I", chunk, 16)[0]
    bbox = struct.unpack_from(">6f", chunk, 20)
    n_sub = struct.unpack_from(">I", chunk, 44)[0]

    sub_list: List[Tuple[int, int, bytes]] = []
    sub_map: Dict[int, Tuple[int, bytes]] = {}
    spos = 48
    for _ in range(n_sub):
        st, ssz, scnt = struct.unpack_from(">III", chunk, spos)
        body = chunk[spos + 12 : spos + ssz]
        sub_list.append((st, scnt, body))
        sub_map[st] = (scnt, body)
        spos += ssz
    if spos != csz:
        raise ValueError(f"Map G1MG subchunk end mismatch: {spos} != {csz}")

    vd_cnt, vd_body = sub_map[0x10005]
    vb_cnt, vb_body = sub_map[0x10004]

    ps3_vbs = []
    p = 0
    for _ in range(vb_cnt):
        vb_unk, stride, nv, vb_flags = struct.unpack_from(">IIII", vb_body, p)
        p += 16
        raw_vb = vb_body[p : p + stride * nv]
        p += stride * nv
        ps3_vbs.append((vb_unk, stride, nv, vb_flags, raw_vb))
    if p != len(vb_body):
        raise ValueError("Map G1MG 0x10004 trailing bytes")

    ps3_vds = []
    vb_to_elements: Dict[int, List[Tuple[int, int, int, int, int, int]]] = {}
    p = 0
    for _ in range(vd_cnt):
        n_vb = struct.unpack_from(">I", vd_body, p)[0]
        p += 4
        vb_ids = list(struct.unpack_from(f">{n_vb}I", vd_body, p))
        p += n_vb * 4
        n_el = struct.unpack_from(">I", vd_body, p)[0]
        p += 4
        els = [struct.unpack_from(">HHBBBB", vd_body, p + k * 8) for k in range(n_el)]
        p += n_el * 8
        ps3_vds.append((vb_ids, els))
        for slot_i, vb_id in enumerate(vb_ids):
            slot_els = [el for el in els if el[0] == slot_i]
            if vb_id in vb_to_elements and vb_to_elements[vb_id] != slot_els:
                raise ValueError(f"Conflicting VDecl for shared VB {vb_id}")
            vb_to_elements[vb_id] = slot_els
    if p != len(vd_body):
        raise ValueError("Map G1MG 0x10005 trailing bytes")

    def map_elem(dt: int, sem: int) -> Tuple[int, int, int]:
        if dt == 0x02:
            return 0x02, 12, 12
        if dt == 0x0D:
            return 0x0D, 4, 4
        if dt == 0x0A:
            return 0x01, 4, 8
        if dt == 0x0B:
            return (0x03, 8, 16) if sem == 0x06 else (0x02, 8, 12)
        if dt == 0x01:
            return 0x01, 8, 8
        if dt == 0x03:
            return 0x03, 16, 16
        if dt == 0x00:
            return 0x00, 4, 4
        raise ValueError(f"Unsupported map PS3 vertex dtype={dt:#x} sem={sem:#x}")

    pc_sub4_out = bytearray()
    vb_new_el_map: Dict[int, Dict[Tuple[int, int, int], Tuple[int, int]]] = {}
    for vb_id, (vb_unk, old_stride, nv, _vb_flags, raw_vb) in enumerate(ps3_vbs):
        els_sorted = sorted(vb_to_elements.get(vb_id, []), key=lambda x: x[1])
        cur_off = 0
        ops = []
        el_remap = {}
        for _slot_i, old_off, old_dt, _pad, sem, sidx in els_sorted:
            new_dt, _old_sz, new_sz = map_elem(old_dt, sem)
            ops.append((old_off, cur_off, old_dt, new_dt))
            el_remap[(old_off, sem, sidx)] = (cur_off, new_dt)
            cur_off += new_sz
        new_stride = cur_off
        vb_new_el_map[vb_id] = el_remap
        pc_sub4_out.extend(struct.pack("<III", vb_unk, new_stride, nv))
        if nv == 0:
            continue

        tight = True
        chk_off = 0
        for old_off, _new_off, old_dt, _new_dt in ops:
            if old_off != chk_off:
                tight = False
                break
            chk_off += map_elem(old_dt, 0)[1]
        if tight and chk_off == old_stride:
            in_fmt = ">"
            out_fmt = "<"
            for _oo, _no, old_dt, new_dt in ops:
                if old_dt == 0x02:
                    in_fmt += "3f"; out_fmt += "3f"
                elif old_dt == 0x0D:
                    in_fmt += "4s"; out_fmt += "4s"
                elif old_dt == 0x0A:
                    in_fmt += "2e"; out_fmt += "2f"
                elif old_dt == 0x0B and new_dt == 0x02:
                    in_fmt += "3e2x"; out_fmt += "3f"
                elif old_dt == 0x0B and new_dt == 0x03:
                    in_fmt += "4e"; out_fmt += "4f"
                elif old_dt == 0x01:
                    in_fmt += "2f"; out_fmt += "2f"
                elif old_dt == 0x03:
                    in_fmt += "4f"; out_fmt += "4f"
                elif old_dt == 0x00:
                    in_fmt += "f"; out_fmt += "f"
            vbuf = bytearray(nv * new_stride)
            in_st = struct.Struct(in_fmt)
            out_pack_into = struct.Struct(out_fmt).pack_into
            p_dst = 0
            for tup in in_st.iter_unpack(raw_vb):
                out_pack_into(vbuf, p_dst, *tup)
                p_dst += new_stride
            pc_sub4_out.extend(vbuf)
        else:
            vbuf = bytearray(nv * new_stride)
            for v in range(nv):
                src_base = v * old_stride
                dst_base = v * new_stride
                for old_off, new_off, old_dt, new_dt in ops:
                    sp = src_base + old_off
                    dp = dst_base + new_off
                    if old_dt == 0x02:
                        struct.pack_into("<3f", vbuf, dp, *struct.unpack_from(">3f", raw_vb, sp))
                    elif old_dt == 0x0D:
                        vbuf[dp : dp + 4] = raw_vb[sp : sp + 4]
                    elif old_dt == 0x0A:
                        struct.pack_into("<2f", vbuf, dp, *struct.unpack_from(">2e", raw_vb, sp))
                    elif old_dt == 0x0B and new_dt == 0x02:
                        struct.pack_into("<3f", vbuf, dp, *struct.unpack_from(">3e", raw_vb, sp))
                    elif old_dt == 0x0B and new_dt == 0x03:
                        struct.pack_into("<4f", vbuf, dp, *struct.unpack_from(">4e", raw_vb, sp))
                    else:
                        raise ValueError(f"Unhandled fallback dtype {old_dt:#x}")
            pc_sub4_out.extend(vbuf)

    pc_sub5_out = bytearray()
    for vb_ids, els in ps3_vds:
        pc_sub5_out.extend(struct.pack("<I", len(vb_ids)))
        for vid in vb_ids:
            pc_sub5_out.extend(struct.pack("<I", vid))
        pc_sub5_out.extend(struct.pack("<I", len(els)))
        for slot_i, old_off, _old_dt, pad, sem, sidx in els:
            new_off, new_dt = vb_new_el_map[vb_ids[slot_i]][(old_off, sem, sidx)]
            pc_sub5_out.extend(struct.pack("<HHBBBB", slot_i, new_off, new_dt, pad, sem, sidx))

    subs_out = bytearray()
    for st, scnt, body in sub_list:
        if st == 0x10001:
            buf = bytearray(bswap32_bytes(body[:4]))
            for k in range(scnt):
                rec = body[4 + k * 64 : 4 + (k + 1) * 64]
                buf.extend(bswap32_bytes(rec[:60]))
                buf.extend(bswap16_bytes(rec[60:64]))
            conv = bytes(buf)
        elif st == 0x10002:
            buf = bytearray()
            p = 0
            for _ in range(scnt):
                u0, n_tex, f14, f2 = struct.unpack_from(">IIII", body, p)
                p += 16
                buf.extend(struct.pack("<IIII", u0, n_tex, f14, f2))
                buf.extend(bswap16_bytes(body[p : p + n_tex * 12]))
                p += n_tex * 12
            conv = bytes(buf)
        elif st == 0x10003:
            buf = bytearray()
            p = 0
            for _ in range(scnt):
                n_par = struct.unpack_from(">I", body, p)[0]
                p += 4
                buf.extend(struct.pack("<I", n_par))
                for _ in range(n_par):
                    tsz, nsz, ptype, vcnt_u16, vtype_u16 = struct.unpack_from(">IIIHH", body, p)
                    buf.extend(struct.pack("<IIIHH", tsz, nsz, ptype, vcnt_u16, vtype_u16))
                    buf.extend(body[p + 16 : p + 16 + nsz])
                    buf.extend(bswap32_bytes(body[p + 16 + nsz : p + tsz]))
                    p += tsz
            conv = bytes(buf)
        elif st == 0x10004:
            conv = bytes(pc_sub4_out)
        elif st == 0x10005:
            conv = bytes(pc_sub5_out)
        elif st == 0x10006:
            conv = bswap32_bytes(body)
        elif st == 0x10007:
            buf = bytearray()
            p = 0
            for _ in range(scnt):
                n_idx, bits, _dyn = struct.unpack_from(">III", body, p)
                p += 12
                nbytes = n_idx * (bits >> 3)
                buf.extend(struct.pack("<II", n_idx, bits))
                buf.extend(bswap16_bytes(body[p : p + nbytes]) if bits == 16 else bswap32_bytes(body[p : p + nbytes]))
                pad = (-nbytes) & 3
                if pad:
                    buf.extend(b"\x00" * pad)
                p += nbytes + pad
            conv = bytes(buf)
        elif st == 0x10008:
            buf = bytearray()
            p = 0
            for _ in range(scnt):
                b0 = BITREV8[body[p]]
                buf.extend(bytes((b0, body[p + 1], body[p + 2], body[p + 3])))
                buf.extend(bswap32_bytes(body[p + 4 : p + 36]))
                n_ent = struct.unpack_from(">I", body, p + 32)[0]
                p += 36
                buf.extend(bswap32_bytes(body[p : p + n_ent * 20]))
                p += n_ent * 20
            conv = bytes(buf)
        elif st == 0x10009:
            buf = bytearray()
            p = 0
            for _ in range(scnt):
                hdr9 = struct.unpack_from(">9I", body, p)
                p += 36
                buf.extend(struct.pack("<5I", *hdr9[:5]))
                for _ in range(hdr9[3] + hdr9[4]):
                    buf.extend(body[p : p + 16])
                    v60, v61, v62 = struct.unpack_from(">III", body, p + 16)
                    p += 28
                    buf.extend(struct.pack("<III", v60, v61, v62))
                    if v62:
                        buf.extend(bswap32_bytes(body[p : p + v62 * 4]))
                        p += v62 * 4
            conv = bytes(buf)
        else:
            raise ValueError(f"Unknown map G1MG subtype {st:#x}")

        subs_out.extend(struct.pack("<III", st, 12 + len(conv), scnt))
        subs_out.extend(conv)

    return (
        struct.pack("<4s4sI4sI6fI", b"GM1G", b"0400", 48 + len(subs_out), b"DX9\x00", unk16, *bbox, n_sub)
        + bytes(subs_out)
    )


def _convert_map_g1m(blob: bytes) -> bytes:
    magic, ver, _sz, hdr_sz, unk, n_chunks = struct.unpack_from(">4s4sIIII", blob, 0)
    if magic != b"G1M_" or ver != b"0033" or hdr_sz != 24:
        raise ValueError(f"Unexpected map G1M header: {magic!r} {ver!r} hdr={hdr_sz}")
    chunks_out = bytearray()
    pos = hdr_sz
    for _ in range(n_chunks):
        cm, cv, csz = struct.unpack_from(">4s4sI", blob, pos)
        cbytes = blob[pos : pos + csz]
        if cm == b"G1MF":
            if cv != b"0020" or csz != 0x8C:
                raise ValueError(f"Unexpected map G1MF {cv!r} {csz}")
            chunks_out.extend(struct.pack("<4s4sI", b"FM1G", b"0200", csz))
            chunks_out.extend(bswap32_bytes(cbytes[12:]))
        elif cm == b"G1MS":
            chunks_out.extend(_convert_map_g1ms(cbytes))
        elif cm == b"G1MM":
            if cv != b"0020":
                raise ValueError(f"Unexpected map G1MM {cv!r}")
            chunks_out.extend(struct.pack("<4s4sI", b"MM1G", b"0200", csz))
            chunks_out.extend(bswap32_bytes(cbytes[12:]))
        elif cm == b"G1MG":
            chunks_out.extend(_convert_map_g1mg(cbytes))
        else:
            raise ValueError(f"Unsupported map G1M chunk {cm!r} {cv!r}")
        pos += csz
    if pos != len(blob):
        raise ValueError(f"Map G1M trailing bytes: {pos} != {len(blob)}")
    return struct.pack("<4s4sIIII", b"_M1G", b"2300", hdr_sz + len(chunks_out), hdr_sz, unk, n_chunks) + bytes(chunks_out)


def convert_mdlk(data: bytes) -> bytes:
    """MDLK0600 (BE) -> KLDM0060 (LE)."""
    if not data:
        return b""
    if data[:8] != b"MDLK0600":
        raise ValueError(f"Bad MDLK magic {data[:8]!r}")
    cnt = struct.unpack_from(">I", data, 8)[0]
    tag2 = data[12:14]
    pad2 = data[14:16]
    out = bytearray()
    out.extend(b"KLDM0060")
    out.extend(struct.pack("<I", cnt))
    out.extend(tag2[::-1])
    out.extend(pad2)

    o = 16
    for _ in range(cnt):
        g_sz = struct.unpack_from(">I", data, o + 8)[0]
        out.extend(_convert_map_g1m(data[o : o + g_sz]))
        o += g_sz
    if o != len(data):
        raise ValueError(f"MDLK trailing bytes: {o} != {len(data)}")
    return bytes(out)
