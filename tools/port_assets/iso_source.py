#!/usr/bin/env python3
"""
iso_source.py - Pure-Python, zero-dependency, thread-safe ISO9660/Joliet &
directory virtual source abstraction for _sm5mod PortMod offline builders.

Key guarantees:
  1. Pure Python stdlib only (no external ISO libraries, no 20 GB temp extraction).
  2. Supports ISO9660 PVD + Joliet SVD (UTF-16BE), ISO9660 Level 3 multi-extent
     files (required for PS3 >1 GiB LINKDATA.BIN), and PS2 DVD9 dual-layer
     Layer-1 volumes (required for PS2 LINKMOV1.BIN).
  3. Explicitly raises IsoError on malformed/dangling multi-extent records
     (flags & 0x80 on final extent) or out-of-bounds extents — never truncates.
  4. Thread-safe per-slice file handles: every VirtualSource.open_file() returns
     an independent OS file descriptor (IsoFileSlice or raw file handle), safe
     under ThreadPoolExecutor concurrent reads with zero lock contention.
  5. Payload-magic PS3 encryption validator (validate_ps3_source_decrypted):
     accurately intercepts encrypted Redump PS3 ISOs with actionable PS3Dec /
     RPCS3 / ExtractPS3ISO instructions while NEVER false-positiving on PS3Dec
     decrypted ISOs that preserve the LBA-0 region header.
"""

from __future__ import annotations

import io
import os
import struct
from dataclasses import dataclass
from pathlib import Path
from typing import BinaryIO, Dict, Iterable, List, Optional, Sequence, Tuple, Union

SECTOR_SIZE = 2048
_JOLIET_ESCAPES = (b"%/@", b"%/C", b"%/E")


class IsoError(RuntimeError):
    """Raised when an ISO9660 image is corrupt, truncated, or malformed."""


class EncryptedPs3IsoError(IsoError):
    """Raised when a PS3 ISO appears to contain still-encrypted disc sectors."""


def _norm_rel_path(rel_path: str) -> str:
    """Normalize a relative POSIX/Windows path to lowercase forward-slash form."""
    s = rel_path.replace("\\", "/").strip("/")
    parts = [p for p in s.split("/") if p and p != "."]
    if any(p == ".." for p in parts):
        raise ValueError(f"Parent traversal '..' not permitted in VirtualSource path: {rel_path!r}")
    if parts and ":" in parts[0]:
        raise ValueError(f"Drive-prefixed absolute path not permitted in VirtualSource: {rel_path!r}")
    return "/".join(parts).lower()


def _strip_iso_version(name: str) -> str:
    """Strip ISO9660 ';1' version suffix and optional trailing dot on extensionless names."""
    if ";" in name:
        head, tail = name.rsplit(";", 1)
        if tail.isdigit():
            name = head
    if name.endswith(".") and name not in (".", ".."):
        name = name[:-1]
    return name


def _coalesce_extents(extents: Sequence[Tuple[int, int]]) -> Tuple[Tuple[int, int], ...]:
    """Merge immediately contiguous (disk_offset, length) extents for fast I/O."""
    if not extents:
        return ()
    merged: List[Tuple[int, int]] = []
    cur_off, cur_len = extents[0]
    for off, length in extents[1:]:
        if length == 0:
            continue
        if cur_len == 0:
            cur_off, cur_len = off, length
        elif cur_off + cur_len == off:
            cur_len += length
        else:
            merged.append((cur_off, cur_len))
            cur_off, cur_len = off, length
    merged.append((cur_off, cur_len))
    return tuple(merged)


@dataclass(frozen=True)
class IsoFileEntry:
    """Indexed regular file inside an ISO9660/Joliet image (supports multi-extent)."""

    path: str                               # Preserved display path (POSIX)
    norm_path: str                          # Lowercase normalized lookup key
    extents: Tuple[Tuple[int, int], ...]    # Tuple of (abs_byte_offset, byte_length)
    size: int                               # Sum of extent lengths
    layer: int = 0                          # 0 = Layer 0 (primary), 1 = PS2 DVD9 Layer 1


class IsoFileSlice:
    """Thread-safe, read-only file-like slice over one or more extents in an ISO file.

    Each instance owns an independent file handle opened via open(iso_path, 'rb')
    so concurrent ThreadPoolExecutor workers never share seek positions or locks.
    """

    def __init__(self, iso_path: Path, extents: Tuple[Tuple[int, int], ...], total_size: int):
        self._iso_path = iso_path
        self._extents = extents
        self._size = total_size
        self._pos = 0
        self._closed = False
        self._fh: Optional[BinaryIO] = None
        # Precompute logical start offset of each extent for O(log E) / O(E) seeks.
        starts: List[int] = []
        acc = 0
        for _disk_off, ext_len in extents:
            starts.append(acc)
            acc += ext_len
        if acc != total_size:
            self._closed = True
            raise IsoError(f"IsoFileSlice extent sum {acc} != total_size {total_size}")
        self._starts = tuple(starts)
        self._fh = open(iso_path, "rb")

    @property
    def size(self) -> int:
        return self._size

    @property
    def closed(self) -> bool:
        return self._closed

    def readable(self) -> bool:
        return True

    def seekable(self) -> bool:
        return True

    def writable(self) -> bool:
        return False

    def isatty(self) -> bool:
        return False

    def flush(self) -> None:
        pass

    def tell(self) -> int:
        self._ensure_open()
        return self._pos

    def seek(self, offset: int, whence: int = io.SEEK_SET) -> int:
        self._ensure_open()
        if whence == io.SEEK_SET:
            new_pos = offset
        elif whence == io.SEEK_CUR:
            new_pos = self._pos + offset
        elif whence == io.SEEK_END:
            new_pos = self._size + offset
        else:
            raise ValueError(f"Invalid whence: {whence}")
        if new_pos < 0:
            raise ValueError(f"Negative seek position: {new_pos}")
        self._pos = new_pos
        return self._pos

    def read(self, size: int = -1) -> bytes:
        self._ensure_open()
        if self._pos >= self._size or size == 0:
            return b""
        rem = self._size - self._pos
        to_read = rem if (size is None or size < 0) else min(size, rem)
        if to_read <= 0:
            return b""

        # Fast path: single coalesced extent (covers >99% of reads including contiguous PS3 LINKDATA.BIN)
        if len(self._extents) == 1:
            disk_off = self._extents[0][0] + self._pos
            assert self._fh is not None
            self._fh.seek(disk_off)
            chunk = self._fh.read(to_read)
            if len(chunk) != to_read:
                raise IsoError(
                    f"Short read from {self._iso_path} at {disk_off:#x}: "
                    f"expected {to_read} B, got {len(chunk)} B"
                )
            self._pos += len(chunk)
            return chunk

        # Multi-extent path (arbitrary non-contiguous extents)
        out = bytearray()
        left = to_read
        pos = self._pos
        assert self._fh is not None
        for idx, (ext_disk_off, ext_len) in enumerate(self._extents):
            ext_start = self._starts[idx]
            ext_end = ext_start + ext_len
            if pos >= ext_end:
                continue
            in_ext = pos - ext_start
            take = min(left, ext_len - in_ext)
            disk_off = ext_disk_off + in_ext
            self._fh.seek(disk_off)
            chunk = self._fh.read(take)
            if len(chunk) != take:
                raise IsoError(
                    f"Short multi-extent read from {self._iso_path} at {disk_off:#x}: "
                    f"expected {take} B, got {len(chunk)} B"
                )
            out.extend(chunk)
            pos += take
            left -= take
            if left == 0:
                break
        self._pos = pos
        return bytes(out)

    def readinto(self, b: bytearray | memoryview) -> int:
        data = self.read(len(b))
        n = len(data)
        b[:n] = data
        return n

    def close(self) -> None:
        if not self._closed:
            self._closed = True
            if self._fh is not None:
                try:
                    self._fh.close()
                finally:
                    self._fh = None

    def _ensure_open(self) -> None:
        if self._closed or self._fh is None:
            raise ValueError("I/O operation on closed IsoFileSlice")

    def __enter__(self) -> "IsoFileSlice":
        return self

    def __exit__(self, *_exc) -> None:
        self.close()

    def __del__(self) -> None:
        try:
            self.close()
        except Exception:
            pass


class Iso9660Image:
    """Read-only ISO9660 + Joliet + Level-3 Multi-Extent + PS2 DVD9 Layer-1 index.

    Holds NO persistent OS file handle after __init__ completes; every open_file()
    call returns a fresh thread-safe IsoFileSlice with its own descriptor.
    """

    def __init__(self, iso_path: Path):
        self.iso_path = Path(iso_path).resolve()
        if not self.iso_path.is_file():
            raise FileNotFoundError(f"ISO file not found: {self.iso_path}")
        self.iso_size = self.iso_path.stat().st_size
        if self.iso_size < 17 * SECTOR_SIZE:
            raise IsoError(f"File too small to be a valid ISO9660 image ({self.iso_size} B): {self.iso_path}")

        self.volume_id: str = ""
        self.has_joliet: bool = False
        self.has_layer1: bool = False
        self.lba0_region_count: int = 0
        self.files: Dict[str, IsoFileEntry] = {}

        with open(self.iso_path, "rb") as fh:
            # Diagnostic LBA 0 read only (PS3 disc header metadata; never decides encryption alone)
            s0 = fh.read(32)
            if len(s0) >= 4:
                self.lba0_region_count = struct.unpack_from(">I", s0, 0)[0]

            pvd_root: Optional[Tuple[int, int]] = None
            pvd_vol_space = 0
            joliet_root: Optional[Tuple[int, int]] = None

            # Scan Volume Descriptor Set starting at LBA 16
            for lba in range(16, 64):
                off = lba * SECTOR_SIZE
                if off + SECTOR_SIZE > self.iso_size:
                    break
                fh.seek(off)
                vd = fh.read(SECTOR_SIZE)
                if len(vd) != SECTOR_SIZE:
                    break
                vtype = vd[0]
                if vd[1:6] != b"CD001":
                    if lba == 16:
                        raise IsoError(
                            f"Not a valid ISO9660 image (missing 'CD001' at LBA 16): {self.iso_path}"
                        )
                    break
                if vtype == 1 and pvd_root is None:
                    blk_sz = struct.unpack_from("<H", vd, 128)[0]
                    if blk_sz != SECTOR_SIZE:
                        raise IsoError(
                            f"Unsupported ISO9660 logical block size {blk_sz} (expected {SECTOR_SIZE}): {self.iso_path}"
                        )
                    pvd_vol_space = struct.unpack_from("<I", vd, 80)[0]
                    self.volume_id = vd[40:72].decode("latin1", "replace").strip()
                    rlba = struct.unpack_from("<I", vd, 156 + 2)[0]
                    rsz = struct.unpack_from("<I", vd, 156 + 10)[0]
                    pvd_root = (rlba, rsz)
                elif vtype == 2 and joliet_root is None:
                    esc = vd[88:91]
                    if esc in _JOLIET_ESCAPES:
                        rlba = struct.unpack_from("<I", vd, 156 + 2)[0]
                        rsz = struct.unpack_from("<I", vd, 156 + 10)[0]
                        joliet_root = (rlba, rsz)
                        self.has_joliet = True
                elif vtype == 255:
                    break

            if pvd_root is None:
                raise IsoError(f"ISO9660 Primary Volume Descriptor (type 1) not found: {self.iso_path}")

            # 1. Walk Primary ISO9660 directory tree
            pvd_entries = self._walk_dir(
                fh,
                dir_extents=((pvd_root[0] * SECTOR_SIZE, pvd_root[1]),),
                base_lba=0,
                joliet=False,
                prefix="",
                layer=0,
                visited=set(),
            )
            for ent in pvd_entries:
                self.files[ent.norm_path] = ent

            # 2. Walk Joliet SVD tree (if present) and merge (preserves long/mixed-case names)
            if joliet_root is not None:
                joliet_entries = self._walk_dir(
                    fh,
                    dir_extents=((joliet_root[0] * SECTOR_SIZE, joliet_root[1]),),
                    base_lba=0,
                    joliet=True,
                    prefix="",
                    layer=0,
                    visited=set(),
                )
                for ent in joliet_entries:
                    self.files[ent.norm_path] = ent

            # 3. PS2 DVD9 Dual-Layer Layer 1 auto-detection (e.g., LINKMOV1.BIN on OTP Layer 1)
            if pvd_vol_space > 0 and self.iso_size > pvd_vol_space * SECTOR_SIZE:
                self._probe_dvd9_layer1(fh, pvd_vol_space)

    def _probe_dvd9_layer1(self, fh: BinaryIO, pvd_vol_space: int) -> None:
        """Probe PS2 DVD9 Layer 1 PVD (typically at LBA == vol_space, base_lba = l1_pvd - 16)."""
        for candidate_lba in (pvd_vol_space, pvd_vol_space + 16):
            off = candidate_lba * SECTOR_SIZE
            if off + SECTOR_SIZE > self.iso_size:
                continue
            fh.seek(off)
            vd = fh.read(SECTOR_SIZE)
            if len(vd) == SECTOR_SIZE and vd[0] == 1 and vd[1:6] == b"CD001":
                blk_sz = struct.unpack_from("<H", vd, 128)[0]
                if blk_sz != SECTOR_SIZE:
                    continue
                layer1_base = candidate_lba - 16
                if layer1_base < 0:
                    continue
                rlba = struct.unpack_from("<I", vd, 156 + 2)[0]
                rsz = struct.unpack_from("<I", vd, 156 + 10)[0]
                l1_entries = self._walk_dir(
                    fh,
                    dir_extents=(((layer1_base + rlba) * SECTOR_SIZE, rsz),),
                    base_lba=layer1_base,
                    joliet=False,
                    prefix="",
                    layer=1,
                    visited=set(),
                )
                self.has_layer1 = True
                for ent in l1_entries:
                    # Do not clobber Layer 0 files like DUMMY.BIN
                    if ent.norm_path not in self.files:
                        self.files[ent.norm_path] = ent
                return

    def _read_extents_bytes(self, fh: BinaryIO, extents: Sequence[Tuple[int, int]]) -> bytes:
        buf = bytearray()
        for disk_off, length in extents:
            if disk_off < 0 or disk_off + length > self.iso_size:
                raise IsoError(
                    f"ISO directory extent out of bounds: off={disk_off:#x} len={length} > iso_size={self.iso_size}"
                )
            fh.seek(disk_off)
            chunk = fh.read(length)
            if len(chunk) != length:
                raise IsoError(f"Short read parsing ISO directory at {disk_off:#x}")
            buf.extend(chunk)
        return bytes(buf)

    def _walk_dir(
        self,
        fh: BinaryIO,
        dir_extents: Tuple[Tuple[int, int], ...],
        base_lba: int,
        joliet: bool,
        prefix: str,
        layer: int,
        visited: set,
    ) -> List[IsoFileEntry]:
        visit_key = (dir_extents[0][0], joliet)
        if visit_key in visited:
            return []
        visited.add(visit_key)

        data = self._read_extents_bytes(fh, dir_extents)
        out: List[IsoFileEntry] = []

        # Collect raw records in directory order to properly assemble Level-3 multi-extent sequences.
        pos = 0
        n = len(data)
        pending_name: Optional[str] = None
        pending_norm: Optional[str] = None
        pending_is_dir: bool = False
        pending_extents: List[Tuple[int, int]] = []

        def _flush_pending(dangling_multi: bool) -> None:
            nonlocal pending_name, pending_norm, pending_is_dir, pending_extents
            if pending_name is None:
                return
            if dangling_multi:
                raise IsoError(
                    f"Malformed/truncated multi-extent ISO9660 record (flags & 0x80 set on final extent) "
                    f"for {pending_name!r} in {self.iso_path}"
                )
            coalesced = _coalesce_extents(pending_extents)
            total_sz = sum(ln for _, ln in coalesced)
            for doff, dlen in coalesced:
                if doff < 0 or doff + dlen > self.iso_size:
                    raise IsoError(
                        f"ISO entry {pending_name!r} extent out of bounds "
                        f"({doff:#x} + {dlen} > {self.iso_size}) in {self.iso_path}"
                    )
            if pending_is_dir:
                out.extend(
                    self._walk_dir(
                        fh,
                        dir_extents=coalesced,
                        base_lba=base_lba,
                        joliet=joliet,
                        prefix=pending_name,
                        layer=layer,
                        visited=visited,
                    )
                )
            else:
                assert pending_norm is not None
                out.append(
                    IsoFileEntry(
                        path=pending_name,
                        norm_path=pending_norm,
                        extents=coalesced,
                        size=total_sz,
                        layer=layer,
                    )
                )
            pending_name = None
            pending_norm = None
            pending_is_dir = False
            pending_extents = []

        pending_multi_open = False
        while pos < n:
            rec_len = data[pos]
            if rec_len == 0:
                next_sec = ((pos // SECTOR_SIZE) + 1) * SECTOR_SIZE
                if next_sec <= pos:
                    break
                pos = next_sec
                continue
            if rec_len < 34 or pos + rec_len > n:
                raise IsoError(
                    f"Corrupt ISO9660 directory record length {rec_len} at dir offset {pos} in {self.iso_path}"
                )
            xar_len = data[pos + 1]
            ext_lba = struct.unpack_from("<I", data, pos + 2)[0]
            ext_len = struct.unpack_from("<I", data, pos + 10)[0]
            flags = data[pos + 25]
            name_len = data[pos + 32]
            if 33 + name_len > rec_len:
                raise IsoError(
                    f"Corrupt ISO9660 directory name_len {name_len} > rec_len {rec_len} in {self.iso_path}"
                )
            raw_name = data[pos + 33 : pos + 33 + name_len]
            pos += rec_len

            if raw_name in (b"\x00", b"\x01"):
                continue

            if joliet:
                try:
                    decoded = raw_name.decode("utf-16-be", "strict")
                except UnicodeDecodeError as exc:
                    raise IsoError(
                        f"Corrupt Joliet UTF-16BE filename {raw_name!r} in {self.iso_path}"
                    ) from exc
            else:
                decoded = raw_name.decode("latin1")
            clean_name = _strip_iso_version(decoded)
            if not clean_name or clean_name in (".", ".."):
                continue

            full_path = f"{prefix}/{clean_name}" if prefix else clean_name
            norm_path = full_path.lower()
            is_dir = bool(flags & 0x02)
            has_more_extents = bool(flags & 0x80)
            abs_off = (base_lba + ext_lba + xar_len) * SECTOR_SIZE

            if pending_multi_open:
                if norm_path != pending_norm or is_dir != pending_is_dir:
                    _flush_pending(dangling_multi=True)
                pending_extents.append((abs_off, ext_len))
                if not has_more_extents:
                    pending_multi_open = False
                    _flush_pending(dangling_multi=False)
            else:
                if has_more_extents:
                    pending_name = full_path
                    pending_norm = norm_path
                    pending_is_dir = is_dir
                    pending_extents = [(abs_off, ext_len)]
                    pending_multi_open = True
                else:
                    pending_name = full_path
                    pending_norm = norm_path
                    pending_is_dir = is_dir
                    pending_extents = [(abs_off, ext_len)]
                    _flush_pending(dangling_multi=False)

        if pending_multi_open:
            _flush_pending(dangling_multi=True)
        return out

    def get_entry(self, rel_path: str) -> Optional[IsoFileEntry]:
        return self.files.get(_norm_rel_path(rel_path))

    def open_entry(self, entry: IsoFileEntry) -> IsoFileSlice:
        return IsoFileSlice(self.iso_path, entry.extents, entry.size)


def _resolve_dir_prefix_ci(root: Path, raw_prefix: str) -> Path:
    """Resolve a relative subdirectory path under `root` case-insensitively segment-by-segment."""
    s = raw_prefix.replace("\\", "/").strip("/")
    parts = [p for p in s.split("/") if p and p != "."]
    if any(p == ".." for p in parts):
        raise ValueError(f"Parent traversal '..' not permitted in VirtualSource prefix: {raw_prefix!r}")
    if parts and ":" in parts[0]:
        raise ValueError(f"Drive-prefixed path not permitted in VirtualSource prefix: {raw_prefix!r}")
    cur = root
    for seg in parts:
        direct = cur / seg
        if direct.is_dir():
            cur = direct
            continue
        matched: Optional[Path] = None
        if cur.is_dir():
            seg_low = seg.lower()
            try:
                with os.scandir(cur) as it:
                    for entry in it:
                        if entry.name.lower() == seg_low and entry.is_dir():
                            matched = Path(entry.path)
                            break
            except OSError:
                matched = None
        cur = matched if matched is not None else direct
    return cur


class VirtualSource:
    """Unified read-only file source over either an extracted directory or an .iso image.

    Supports lightweight subsource views (e.g. PS3_GAME/USRDIR, PSP_GAME/USRDIR)
    without re-parsing the ISO, case-insensitive path resolution (safe on both
    case-insensitive Windows and case-sensitive Linux/macOS/WSL filesystems),
    file_size(), read_slice(), and thread-safe independent handle opens via open_file().
    """

    def __init__(
        self,
        source: Union[Path, str],
        *,
        _iso: Optional[Iso9660Image] = None,
        _prefix: str = "",
        _dir_base: Optional[Path] = None,
    ):
        self.root_path = Path(source)
        self._prefix = _norm_rel_path(_prefix) if _prefix else ""
        self._iso: Optional[Iso9660Image] = _iso
        self._dir_ci_cache: Optional[Dict[str, Path]] = None
        self._dir_base: Optional[Path] = None

        if self._iso is not None:
            self.is_iso = True
        elif self.root_path.is_file():
            self._iso = Iso9660Image(self.root_path)
            self.is_iso = True
        elif self.root_path.is_dir():
            self.is_iso = False
            if _dir_base is not None:
                self._dir_base = _dir_base
            elif _prefix:
                self._dir_base = _resolve_dir_prefix_ci(self.root_path, _prefix)
            else:
                self._dir_base = self.root_path
        else:
            raise FileNotFoundError(f"Source path not found (neither directory nor .iso): {self.root_path}")

    @classmethod
    def from_any(cls, source: Union["VirtualSource", Path, str]) -> "VirtualSource":
        if isinstance(source, cls):
            return source
        return cls(source)

    @property
    def prefix(self) -> str:
        return self._prefix

    @property
    def iso_image(self) -> Optional[Iso9660Image]:
        return self._iso

    @property
    def display_name(self) -> str:
        if self._prefix:
            return f"{self.root_path}::{self._prefix}"
        return str(self.root_path)

    def local_path(self, rel_path: str) -> Path:
        """Return best-effort local filesystem Path for rel_path (for directory-mode diagnostics/legacy attrs)."""
        norm_rel = _norm_rel_path(rel_path)
        if not self.is_iso:
            resolved = self._resolve_dir_file(rel_path)
            if resolved is not None:
                return resolved
            base = self._dir_base if self._dir_base is not None else self.root_path
            parts = [p for p in rel_path.replace("\\", "/").strip("/").split("/") if p and p != "."]
            return base / Path(*parts) if parts else base
        full_norm = self._full_norm(norm_rel)
        parts = [p for p in full_norm.split("/") if p]
        return self.root_path / Path(*parts) if parts else self.root_path

    def _full_norm(self, rel_path: str) -> str:
        norm = _norm_rel_path(rel_path)
        if not self._prefix:
            return norm
        if not norm:
            return self._prefix
        return f"{self._prefix}/{norm}"

    def _resolve_dir_file(self, rel_path: str) -> Optional[Path]:
        """Resolve a file under a directory source (fast direct check + case-insensitive fallback)."""
        norm_rel = _norm_rel_path(rel_path)
        base = self._dir_base if self._dir_base is not None else self.root_path
        raw_parts = [p for p in rel_path.replace("\\", "/").strip("/").split("/") if p and p != "."]
        direct = base / Path(*raw_parts) if raw_parts else base
        if direct.is_file():
            return direct
        direct_norm = base / Path(*norm_rel.split("/")) if norm_rel else base
        if direct_norm.is_file():
            return direct_norm
        # Case-insensitive fallback scan (cached per VirtualSource)
        if self._dir_ci_cache is None:
            cache: Dict[str, Path] = {}
            if base.is_dir():
                for dirpath, _dirnames, filenames in os.walk(base):
                    dp = Path(dirpath)
                    rel_dir = dp.relative_to(base)
                    rel_dir_s = "" if rel_dir == Path(".") else rel_dir.as_posix().lower()
                    for fn in filenames:
                        key = f"{rel_dir_s}/{fn.lower()}" if rel_dir_s else fn.lower()
                        cache[key] = dp / fn
            self._dir_ci_cache = cache
        return self._dir_ci_cache.get(norm_rel)

    def exists(self, rel_path: str) -> bool:
        if self.is_iso:
            assert self._iso is not None
            return self._iso.get_entry(self._full_norm(rel_path)) is not None
        return self._resolve_dir_file(rel_path) is not None

    def file_size(self, rel_path: str) -> int:
        if self.is_iso:
            assert self._iso is not None
            ent = self._iso.get_entry(self._full_norm(rel_path))
            if ent is None:
                raise FileNotFoundError(f"{rel_path!r} not found in {self.display_name}")
            return ent.size
        p = self._resolve_dir_file(rel_path)
        if p is None:
            raise FileNotFoundError(f"{rel_path!r} not found in {self.display_name}")
        return p.stat().st_size

    def open_file(self, rel_path: str) -> BinaryIO:
        """Open an independent, thread-safe read-only binary handle for rel_path."""
        if self.is_iso:
            assert self._iso is not None
            ent = self._iso.get_entry(self._full_norm(rel_path))
            if ent is None:
                raise FileNotFoundError(f"{rel_path!r} not found in {self.display_name}")
            return self._iso.open_entry(ent)  # type: ignore[return-value]
        p = self._resolve_dir_file(rel_path)
        if p is None:
            raise FileNotFoundError(f"{rel_path!r} not found in {self.display_name}")
        return open(p, "rb")

    def read_bytes(self, rel_path: str) -> bytes:
        with self.open_file(rel_path) as f:
            return f.read()

    def read_slice(self, rel_path: str, offset: int, size: int) -> bytes:
        if offset < 0 or size < 0:
            raise ValueError(f"Invalid slice offset={offset} size={size}")
        with self.open_file(rel_path) as f:
            f.seek(offset)
            data = f.read(size)
        if len(data) != size:
            raise IOError(
                f"Short slice read on {rel_path!r} in {self.display_name}: "
                f"requested {size} B at {offset:#x}, got {len(data)} B"
            )
        return data

    def list_files(self, prefix: str = "") -> List[str]:
        """List all relative file paths under this source (normalized lowercase POSIX)."""
        full_pfx = self._full_norm(prefix) if prefix else self._prefix
        strip_pfx = f"{self._prefix}/" if self._prefix else ""
        if self.is_iso:
            assert self._iso is not None
            res: List[str] = []
            match_pfx = f"{full_pfx}/" if full_pfx else ""
            for norm in sorted(self._iso.files.keys()):
                if full_pfx and not (norm == full_pfx or norm.startswith(match_pfx)):
                    continue
                rel = norm[len(strip_pfx) :] if strip_pfx and norm.startswith(strip_pfx) else norm
                res.append(rel)
            return res

        base = self._dir_base if self._dir_base is not None else self.root_path
        if not base.is_dir():
            return []
        res = []
        sub_norm = _norm_rel_path(prefix) if prefix else ""
        sub_pfx = f"{sub_norm}/" if sub_norm else ""
        for dirpath, _dirnames, filenames in os.walk(base):
            dp = Path(dirpath)
            rel_dir = dp.relative_to(base)
            rel_dir_s = "" if rel_dir == Path(".") else rel_dir.as_posix().lower()
            for fn in filenames:
                rel = f"{rel_dir_s}/{fn.lower()}" if rel_dir_s else fn.lower()
                if sub_norm and not (rel == sub_norm or rel.startswith(sub_pfx)):
                    continue
                res.append(rel)
        res.sort()
        return res

    def subsource(self, rel_prefix: str) -> "VirtualSource":
        """Return a lightweight VirtualSource rooted at rel_prefix without re-parsing the ISO."""
        new_pfx = self._full_norm(rel_prefix)
        if self.is_iso:
            return VirtualSource(self.root_path, _iso=self._iso, _prefix=new_pfx)
        cur_base = self._dir_base if self._dir_base is not None else self.root_path
        next_base = _resolve_dir_prefix_ci(cur_base, rel_prefix)
        return VirtualSource(self.root_path, _prefix=new_pfx, _dir_base=next_base)

    def resolve_usrdir(self, kind: str) -> "VirtualSource":
        """Auto-detect game data root (e.g., PS3_GAME/USRDIR or PSP_GAME/USRDIR)."""
        k = kind.lower()
        if k == "ps3":
            for pfx in ("", "PS3_GAME/USRDIR", "USRDIR"):
                cand = self if not pfx else self.subsource(pfx)
                if cand.exists("LINKDATA.IDX") and cand.exists("LINKDATA.BIN"):
                    return cand
            raise FileNotFoundError(
                f"Could not find PS3 LINKDATA.IDX/LINKDATA.BIN in {self.display_name} "
                f"(checked root, PS3_GAME/USRDIR, USRDIR)"
            )
        if k == "psp":
            for pfx in ("", "PSP_GAME/USRDIR", "USRDIR"):
                cand = self if not pfx else self.subsource(pfx)
                for name in ("LINKDATA01_T.IDX", "LINKDATA01.IDX", "LINKDATA00_T.IDX", "LINKDATA00.IDX"):
                    if cand.exists(name):
                        return cand
            raise FileNotFoundError(
                f"Could not find PSP LINKDATA01[_T].IDX in {self.display_name} "
                f"(checked root, PSP_GAME/USRDIR, USRDIR)"
            )
        if k == "ps2":
            if self.exists("LINKDATA.IDX") and self.exists("LINKDATA.BIN"):
                return self
            raise FileNotFoundError(f"Could not find PS2 LINKDATA.IDX/LINKDATA.BIN in {self.display_name}")
        if k == "pc":
            for pref in ("LINKDATA_T", "LINKDATA_UK"):
                if self.exists(f"{pref}.IDX") and self.exists(f"{pref}.BIN"):
                    return self
            raise FileNotFoundError(
                f"Could not find PC LINKDATA_T or LINKDATA_UK IDX/BIN in {self.display_name}"
            )
        raise ValueError(f"Unknown source kind: {kind!r}")

    def close(self) -> None:
        # VirtualSource holds no persistent OS file handles; method exists for API symmetry.
        pass

    def __enter__(self) -> "VirtualSource":
        return self

    def __exit__(self, *_exc) -> None:
        self.close()

    def __repr__(self) -> str:
        mode = "ISO" if self.is_iso else "DIR"
        return f"VirtualSource({mode}, {self.display_name!r})"


# ============================================================================
# PS3 Encrypted Disc Detection (Payload-Magic Verified — Safe with PS3Dec)
# ============================================================================

_PS3_DECRYPT_HELP = (
    "This PS3 ISO appears to be ENCRYPTED (e.g. an undecrypted Redump image).\n"
    "SM5MOD requires a decrypted PS3 Empires ISO or extracted PS3_GAME/USRDIR folder.\n"
    "How to decrypt legally from your own backup:\n"
    "  1. PS3Dec (recommended): decrypt the .iso with its disc key (dkey) — PS3Dec output\n"
    "     ISOs are supported directly without extraction.\n"
    "  2. ExtractPS3ISO / 3k3y IsoTools: decrypt & extract to a folder containing PS3_GAME/USRDIR.\n"
    "  3. RPCS3: File -> Install/Decrypt disc -> point --ps3 to the decrypted PS3_GAME/USRDIR folder."
)


def _quick_check_ps3_linkdata_payload(usrdir: VirtualSource) -> Tuple[bool, str]:
    """Check whether PS3 LINKDATA.IDX & LINKDATA.BIN contain valid decrypted payloads."""
    if not (usrdir.exists("LINKDATA.IDX") and usrdir.exists("LINKDATA.BIN")):
        return False, "missing LINKDATA.IDX/LINKDATA.BIN"

    idx = usrdir.read_bytes("LINKDATA.IDX")
    bin_sz = usrdir.file_size("LINKDATA.BIN")
    if len(idx) < 24:
        return False, f"LINKDATA.IDX too small ({len(idx)} B)"

    # 1. Entry 0 sanity: in both Asia (u=1348,c=0,b=0) and EU (u=106442,c=0,b=0),
    #    (u, c, b) are small sensible numbers, whereas AES-encrypted sectors are uniform random.
    u0, c0, b0 = struct.unpack_from(">3I", idx, 0)
    if u0 == 0 or u0 > 256 * 1024 * 1024 or c0 > 256 * 1024 * 1024 or b0 > len(idx):
        return False, f"LINKDATA.IDX entry 0 header invalid (u={u0:#x}, c={c0:#x}, b={b0:#x})"

    # 2. Scan for the first compressed entry (c > 0) within the first 256 entries and check LZP2 magic
    #    at its computed offset inside LINKDATA.BIN.
    off = 0
    max_probe = min(len(idx) // 12, 256)
    checked_comp = False
    for i in range(max_probe):
        u, c, b = struct.unpack_from(">3I", idx, i * 12)
        if u > 512 * 1024 * 1024 or c > 512 * 1024 * 1024:
            return False, f"LINKDATA.IDX entry {i} implausible size (u={u:#x}, c={c:#x})"
        sz = c if c else u
        if off + sz > bin_sz:
            return False, f"LINKDATA.IDX entry {i} offset {off:#x}+{sz:#x} exceeds LINKDATA.BIN ({bin_sz:#x})"
        if c > 0:
            # First chunk of any compressed PS3 LINKDATA entry begins with LZP2 magic.
            head = usrdir.read_slice("LINKDATA.BIN", off, min(16, c))
            if head[:4] != b"LZP2":
                return (
                    False,
                    f"LINKDATA.BIN compressed entry #{i} at {off:#x} has bad magic {head[:4]!r} (expected b'LZP2')",
                )
            checked_comp = True
            break
        off += (sz + 0x7FF) & ~0x7FF

    if not checked_comp:
        # Fallback if a synthetic test has only uncompressed entries: verify entry 0 is readable
        _ = usrdir.read_slice("LINKDATA.BIN", 0, min(16, u0))

    return True, "ok"


def validate_ps3_source_decrypted(source: Union[VirtualSource, Path, str]) -> dict:
    """Validate that a PS3 ISO or directory has decrypted payloads (PARAM.SFO, BGMLink.g1l, LINKDATA).

    NEVER rejects a disc solely because LBA 0 contains PS3 encryption-region metadata
    (PS3Dec leaves the LBA 0 region table intact while decrypting the disc data).
    Raises EncryptedPs3IsoError if actual file payloads fail magic validation.
    """
    root_src = VirtualSource.from_any(source)
    lba0_regions = root_src.iso_image.lba0_region_count if (root_src.is_iso and root_src.iso_image) else 0
    checks: Dict[str, str] = {}
    failures: List[str] = []

    # 1. PARAM.SFO magic check (if present at root or PS3_GAME/PARAM.SFO)
    for sfo_path in ("PS3_GAME/PARAM.SFO", "PARAM.SFO"):
        if root_src.exists(sfo_path):
            magic = root_src.read_slice(sfo_path, 0, min(4, root_src.file_size(sfo_path)))
            if magic != b"\x00PSF":
                failures.append(f"{sfo_path} magic {magic!r} != b'\\x00PSF'")
            else:
                checks["param_sfo"] = "ok"
            break

    # 2. Resolve USRDIR (may be root itself if user passed PS3_GAME/USRDIR)
    try:
        usrdir = root_src.resolve_usrdir("ps3")
    except FileNotFoundError as exc:
        if failures:
            raise EncryptedPs3IsoError(
                f"PS3 disc payload validation failed ({'; '.join(failures)}).\n{_PS3_DECRYPT_HELP}"
            ) from exc
        raise

    # 3. BGMLink.g1l magic check (if present)
    for bgm_path in ("bgm/BGMLink.g1l", "sound/bgm/BGMLink.g1l"):
        if usrdir.exists(bgm_path):
            magic = usrdir.read_slice(bgm_path, 0, min(4, usrdir.file_size(bgm_path)))
            if magic != b"G1L_":
                failures.append(f"{bgm_path} magic {magic!r} != b'G1L_'")
            else:
                checks["bgmlink_g1l"] = "ok"
            break

    # 4. LINKDATA.IDX / LINKDATA.BIN payload verification
    ld_ok, ld_msg = _quick_check_ps3_linkdata_payload(usrdir)
    if not ld_ok:
        failures.append(ld_msg)
    else:
        checks["linkdata"] = "ok"

    if failures:
        hint = (
            f" (LBA0 region_count={lba0_regions})"
            if root_src.is_iso and lba0_regions > 0
            else ""
        )
        raise EncryptedPs3IsoError(
            f"PS3 source {root_src.display_name}{hint} failed decrypted payload verification: "
            f"{'; '.join(failures)}.\n{_PS3_DECRYPT_HELP}"
        )

    return {
        "source": root_src.display_name,
        "is_iso": root_src.is_iso,
        "lba0_region_count": lba0_regions,
        "ps3dec_style_header": bool(root_src.is_iso and lba0_regions > 0),
        "checks": checks,
    }
