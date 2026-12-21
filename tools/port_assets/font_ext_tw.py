#!/usr/bin/env python3
"""
font_ext_tw.py - Pure-Python 64-bit-safe Win32 GDI32 + NumPy Font & Title Rasterizer (TW)

Replaces the legacy C++ binary sm5port_font_ext.exe with zero external executable
dependencies. Uses the exact same Win32 GDI font (文鼎隸書DB / ARLiShuB5-DemiBold),
calibrated metrics, 4x supersampled area resampling, and 11-level DXT5 mip encoder:

  1. build_font_atlas_dxt5_11mips(big5_codes, ...) -> (dxt5_11mips_bytes, alpha_1024_bytes, info)
     1024x1024 DXT5 11-mip-level (16x16 grid of 64x64 cells, 1,398,128 B) for #7 ui/font_t.lzp tex[1].
  2. render_title_sheet_rgba(kind, ...) -> (rgba_bytes, w, h, row_bboxes)
     - "snsel"  : 512x512 RGBA8 (5 rows x 512x80), dark navy + pale mint outer glow (#30 tex[29])
     - "station": 1024x512 RGBA8 (5 rows x 656x96), pure dark navy, no glow (#5 tex[35])

64-bit Python safety:
  - Every GDI32 API declares explicit ctypes argtypes & restype (HDC/HBITMAP/HFONT/HGDIOBJ/c_void_p)
  - Startup asserts sizeof(BITMAPINFOHEADER) == 40 and sizeof(TEXTMETRICW) == 60
  - Strict GetTextFaceW == "文鼎隸書DB" assertion prevents silent font fallback
"""

from __future__ import annotations

import argparse
import ctypes
from ctypes import wintypes
import math
import os
from pathlib import Path
import struct
import sys
from typing import Dict, List, Optional, Sequence, Tuple

import numpy as np

SCRIPT_DIR = Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

try:
    from .common_constants import EXTRA_BIG5_CODES
except ImportError:
    from common_constants import EXTRA_BIG5_CODES


# ============================================================================
# Font & Calibrated Metric Constants (exact parity with sm5port_font_ext.cpp)
# ============================================================================

FONT_FACE = "文鼎隸書DB"
FONT_WEIGHT = 400
CHINESEBIG5_CHARSET = 136
OUT_TT_PRECIS = 4
CLIP_DEFAULT_PRECIS = 0
ANTIALIASED_QUALITY = 4
DEFAULT_PITCH = 0
FF_DONTCARE = 0
DIB_RGB_COLORS = 0
BI_RGB = 0
TRANSPARENT = 1
TA_LEFT = 0
TA_BASELINE = 24
FR_PRIVATE = 0x10

# Mode 1: 16x16 Font Atlas (1024x1024, 64px cells, 11 mip levels)
FA_GRID = 16
FA_CELL = 64
FA_ATLAS = FA_GRID * FA_CELL  # 1024
FA_RASTER = 256
FA_SS = 4
FA_MIPS = 11  # 1024 -> 1
FA_EM = -276
FA_BASE_Y = 230
FA_PEN_X = 1
FA_XSCALE = 0.920
FA_DXT5_11MIPS_BYTES = 1398128

# Mode 2: Special 5 Battle Titles (bg 24..28)
SP_TW_TITLES: Tuple[str, ...] = (
    "江東之戰",
    "河北掃蕩戰",
    "潼關之戰",
    "濡須口之戰",
    "街亭之戰",
)

CALIB_TW_TITLES: Tuple[str, ...] = (
    "黃巾之亂",
    "虎牢關之戰",
    "下邳之戰",
    "合肥新城之戰",
)

DEFAULT_TW_FONT_OTF = (
    Path(os.environ.get("LOCALAPPDATA", r"C:\Users\wxh\AppData\Local"))
    / "Microsoft"
    / "Windows"
    / "Fonts"
    / "文鼎隸書DB.otf"
)


# ============================================================================
# Win32 GDI32 Structs & Strictly Typed Bindings (64-bit handle safe)
# ============================================================================

class BITMAPINFOHEADER(ctypes.Structure):
    _fields_ = [
        ("biSize", wintypes.DWORD),
        ("biWidth", wintypes.LONG),
        ("biHeight", wintypes.LONG),
        ("biPlanes", wintypes.WORD),
        ("biBitCount", wintypes.WORD),
        ("biCompression", wintypes.DWORD),
        ("biSizeImage", wintypes.DWORD),
        ("biXPelsPerMeter", wintypes.LONG),
        ("biYPelsPerMeter", wintypes.LONG),
        ("biClrUsed", wintypes.DWORD),
        ("biClrImportant", wintypes.DWORD),
    ]


class RGBQUAD(ctypes.Structure):
    _fields_ = [
        ("rgbBlue", wintypes.BYTE),
        ("rgbGreen", wintypes.BYTE),
        ("rgbRed", wintypes.BYTE),
        ("rgbReserved", wintypes.BYTE),
    ]


class BITMAPINFO(ctypes.Structure):
    _fields_ = [
        ("bmiHeader", BITMAPINFOHEADER),
        ("bmiColors", RGBQUAD * 1),
    ]


class TEXTMETRICW(ctypes.Structure):
    _fields_ = [
        ("tmHeight", wintypes.LONG),
        ("tmAscent", wintypes.LONG),
        ("tmDescent", wintypes.LONG),
        ("tmInternalLeading", wintypes.LONG),
        ("tmExternalLeading", wintypes.LONG),
        ("tmAveCharWidth", wintypes.LONG),
        ("tmMaxCharWidth", wintypes.LONG),
        ("tmWeight", wintypes.LONG),
        ("tmOverhang", wintypes.LONG),
        ("tmDigitizedAspectX", wintypes.LONG),
        ("tmDigitizedAspectY", wintypes.LONG),
        ("tmFirstChar", wintypes.WCHAR),
        ("tmLastChar", wintypes.WCHAR),
        ("tmDefaultChar", wintypes.WCHAR),
        ("tmBreakChar", wintypes.WCHAR),
        ("tmItalic", wintypes.BYTE),
        ("tmUnderlined", wintypes.BYTE),
        ("tmStruckOut", wintypes.BYTE),
        ("tmPitchAndFamily", wintypes.BYTE),
        ("tmCharSet", wintypes.BYTE),
    ]


assert ctypes.sizeof(BITMAPINFOHEADER) == 40, f"BITMAPINFOHEADER size {ctypes.sizeof(BITMAPINFOHEADER)} != 40"
assert ctypes.sizeof(TEXTMETRICW) == 60, f"TEXTMETRICW size {ctypes.sizeof(TEXTMETRICW)} != 60"


def _bind_gdi32() -> ctypes.WinDLL:
    gdi = ctypes.WinDLL("gdi32", use_last_error=True)

    gdi.CreateCompatibleDC.argtypes = [wintypes.HDC]
    gdi.CreateCompatibleDC.restype = wintypes.HDC

    gdi.DeleteDC.argtypes = [wintypes.HDC]
    gdi.DeleteDC.restype = wintypes.BOOL

    gdi.CreateDIBSection.argtypes = [
        wintypes.HDC,
        ctypes.c_void_p,
        wintypes.UINT,
        ctypes.POINTER(ctypes.c_void_p),
        wintypes.HANDLE,
        wintypes.DWORD,
    ]
    gdi.CreateDIBSection.restype = wintypes.HBITMAP

    gdi.SelectObject.argtypes = [wintypes.HDC, wintypes.HGDIOBJ]
    gdi.SelectObject.restype = wintypes.HGDIOBJ

    gdi.DeleteObject.argtypes = [wintypes.HGDIOBJ]
    gdi.DeleteObject.restype = wintypes.BOOL

    gdi.CreateFontW.argtypes = [
        ctypes.c_int,
        ctypes.c_int,
        ctypes.c_int,
        ctypes.c_int,
        ctypes.c_int,
        wintypes.DWORD,
        wintypes.DWORD,
        wintypes.DWORD,
        wintypes.DWORD,
        wintypes.DWORD,
        wintypes.DWORD,
        wintypes.DWORD,
        wintypes.DWORD,
        wintypes.LPCWSTR,
    ]
    gdi.CreateFontW.restype = wintypes.HFONT

    gdi.GetTextFaceW.argtypes = [wintypes.HDC, ctypes.c_int, wintypes.LPWSTR]
    gdi.GetTextFaceW.restype = ctypes.c_int

    gdi.SetBkMode.argtypes = [wintypes.HDC, ctypes.c_int]
    gdi.SetBkMode.restype = ctypes.c_int

    gdi.SetTextColor.argtypes = [wintypes.HDC, wintypes.COLORREF]
    gdi.SetTextColor.restype = wintypes.COLORREF

    gdi.SetTextAlign.argtypes = [wintypes.HDC, wintypes.UINT]
    gdi.SetTextAlign.restype = wintypes.UINT

    gdi.ExtTextOutW.argtypes = [
        wintypes.HDC,
        ctypes.c_int,
        ctypes.c_int,
        wintypes.UINT,
        ctypes.c_void_p,
        wintypes.LPCWSTR,
        wintypes.UINT,
        ctypes.c_void_p,
    ]
    gdi.ExtTextOutW.restype = wintypes.BOOL

    gdi.GetTextExtentPoint32W.argtypes = [
        wintypes.HDC,
        wintypes.LPCWSTR,
        ctypes.c_int,
        ctypes.POINTER(wintypes.SIZE),
    ]
    gdi.GetTextExtentPoint32W.restype = wintypes.BOOL

    gdi.GetTextMetricsW.argtypes = [wintypes.HDC, ctypes.POINTER(TEXTMETRICW)]
    gdi.GetTextMetricsW.restype = wintypes.BOOL

    gdi.AddFontResourceExW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, ctypes.c_void_p]
    gdi.AddFontResourceExW.restype = ctypes.c_int

    gdi.RemoveFontResourceExW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, ctypes.c_void_p]
    gdi.RemoveFontResourceExW.restype = wintypes.BOOL

    gdi.GdiFlush.argtypes = []
    gdi.GdiFlush.restype = wintypes.BOOL

    return gdi


_GDI32: Optional[ctypes.WinDLL] = None


def _get_gdi32() -> ctypes.WinDLL:
    global _GDI32
    if _GDI32 is None:
        _GDI32 = _bind_gdi32()
    return _GDI32


class _GdiSurface:
    """RAII context manager for a 32-bit top-down DIB + GDI font with strict face verification."""

    def __init__(
        self,
        width: int,
        height: int,
        em_height: int,
        font_face: str = FONT_FACE,
        font_file: Optional[Path] = None,
    ):
        self.width = width
        self.height = height
        self.em_height = em_height
        self.font_face = font_face
        self.font_file = font_file
        self.gdi = _get_gdi32()
        self._added_font: Optional[str] = None
        self.hdc: Optional[int] = None
        self.hbmp: Optional[int] = None
        self.old_bmp: Optional[int] = None
        self.hfont: Optional[int] = None
        self.old_font: Optional[int] = None
        self.bits_ptr = ctypes.c_void_p(0)
        self.buf_u32: Optional[np.ndarray] = None
        self.tm = TEXTMETRICW()

    def __enter__(self) -> "_GdiSurface":
        gdi = self.gdi
        try:
            if self.font_file is not None:
                fpath = Path(self.font_file)
                if not fpath.exists():
                    raise FileNotFoundError(f"Requested --font-file does not exist: {fpath}")
                n_added = gdi.AddFontResourceExW(str(fpath), FR_PRIVATE, None)
                if n_added <= 0:
                    raise RuntimeError(f"AddFontResourceExW failed for {fpath} (err={ctypes.get_last_error()})")
                self._added_font = str(fpath)

            hdc = gdi.CreateCompatibleDC(None)
            if not hdc:
                raise RuntimeError(f"CreateCompatibleDC failed (err={ctypes.get_last_error()})")
            self.hdc = hdc

            bmi = BITMAPINFO()
            bmi.bmiHeader.biSize = ctypes.sizeof(BITMAPINFOHEADER)
            bmi.bmiHeader.biWidth = self.width
            bmi.bmiHeader.biHeight = -self.height  # top-down DIB
            bmi.bmiHeader.biPlanes = 1
            bmi.bmiHeader.biBitCount = 32
            bmi.bmiHeader.biCompression = BI_RGB

            hbmp = gdi.CreateDIBSection(
                hdc, ctypes.byref(bmi), DIB_RGB_COLORS, ctypes.byref(self.bits_ptr), None, 0
            )
            if not hbmp or not self.bits_ptr.value:
                raise RuntimeError(f"CreateDIBSection({self.width}x{self.height}) failed (err={ctypes.get_last_error()})")
            self.hbmp = hbmp
            self.old_bmp = gdi.SelectObject(hdc, hbmp)

            hfont = gdi.CreateFontW(
                self.em_height,
                0,
                0,
                0,
                FONT_WEIGHT,
                0,
                0,
                0,
                CHINESEBIG5_CHARSET,
                OUT_TT_PRECIS,
                CLIP_DEFAULT_PRECIS,
                ANTIALIASED_QUALITY,
                DEFAULT_PITCH | FF_DONTCARE,
                self.font_face,
            )
            if not hfont:
                raise RuntimeError(f"CreateFontW({self.font_face!r}, em={self.em_height}) failed")
            self.hfont = hfont
            self.old_font = gdi.SelectObject(hdc, hfont)

            face_buf = ctypes.create_unicode_buffer(64)
            gdi.GetTextFaceW(hdc, 64, face_buf)
            if face_buf.value != self.font_face:
                raise RuntimeError(
                    f"GDI font face mismatch: got {face_buf.value!r}, expected {self.font_face!r} "
                    f"(install 文鼎隸書DB or pass --font-file)"
                )

            gdi.SetBkMode(hdc, TRANSPARENT)
            gdi.SetTextColor(hdc, 0x00FFFFFF)  # RGB(255, 255, 255)
            gdi.SetTextAlign(hdc, TA_BASELINE | TA_LEFT)
            if not gdi.GetTextMetricsW(hdc, ctypes.byref(self.tm)):
                raise RuntimeError("GetTextMetricsW failed")

            n_bytes = self.width * self.height * 4
            arr_t = (ctypes.c_uint8 * n_bytes).from_address(self.bits_ptr.value)
            self.buf_u32 = np.ctypeslib.as_array(arr_t).view(np.uint32).reshape(self.height, self.width)
            return self
        except Exception:
            self.__exit__(None, None, None)
            raise

    def __exit__(self, exc_type, exc, tb) -> None:
        gdi = self.gdi
        self.buf_u32 = None
        if self.hdc:
            if self.old_font:
                gdi.SelectObject(self.hdc, self.old_font)
                self.old_font = None
            if self.old_bmp:
                gdi.SelectObject(self.hdc, self.old_bmp)
                self.old_bmp = None
        if self.hfont:
            gdi.DeleteObject(self.hfont)
            self.hfont = None
        if self.hbmp:
            gdi.DeleteObject(self.hbmp)
            self.hbmp = None
        if self.hdc:
            gdi.DeleteDC(self.hdc)
            self.hdc = None
        if self._added_font is not None:
            gdi.RemoveFontResourceExW(self._added_font, FR_PRIVATE, None)
            self._added_font = None

    def clear(self) -> None:
        assert self.buf_u32 is not None
        self.buf_u32.fill(0)

    def draw_char(self, x: int, y: int, ch: str) -> None:
        assert self.hdc is not None
        if not self.gdi.ExtTextOutW(self.hdc, int(x), int(y), 0, None, ch, len(ch), None):
            raise RuntimeError(f"ExtTextOutW failed for {ch!r} (err={ctypes.get_last_error()})")

    def text_extent(self, s: str) -> Tuple[int, int]:
        assert self.hdc is not None
        sz = wintypes.SIZE()
        if not self.gdi.GetTextExtentPoint32W(self.hdc, s, len(s), ctypes.byref(sz)):
            raise RuntimeError(f"GetTextExtentPoint32W failed on {s!r}")
        return int(sz.cx), int(sz.cy)

    def flush(self) -> None:
        self.gdi.GdiFlush()


# ============================================================================
# Vectorized DXT5 Alpha Encoder (exact bit-for-bit parity with C++ encoder)
# ============================================================================

def encode_dxt5_alpha_level(alpha_u8: np.ndarray) -> bytes:
    """Encode a 2D uint8 alpha plane (H, W) into raw DXT5 blocks with RGB pinned to pure white 0xFFFF."""
    h, w = alpha_u8.shape
    bw = (w + 3) // 4
    bh = (h + 3) // 4

    # Edge-clamp coordinates to (bh*4, bw*4), exact match to C++ min(sy, h-1) / min(sx, w-1)
    ys = np.minimum(np.arange(bh * 4), h - 1)
    xs = np.minimum(np.arange(bw * 4), w - 1)
    padded = alpha_u8[np.ix_(ys, xs)]

    # (bh, 4, bw, 4) -> (bh*bw, 16)
    blocks = padded.reshape(bh, 4, bw, 4).transpose(0, 2, 1, 3).reshape(bh * bw, 16)
    amax = blocks.max(axis=1).astype(np.int32)
    amin = blocks.min(axis=1).astype(np.int32)

    # 8-entry DXT5 alpha interpolation palette: at[N, 8]
    at = np.empty((blocks.shape[0], 8), dtype=np.int32)
    at[:, 0] = amax
    at[:, 1] = amin
    for k in range(1, 7):
        at[:, k + 1] = ((7 - k) * amax + k * amin + 3) // 7

    # argmin returns the lowest index k on tie, identical to C++ `if (e < best_e)`
    diffs = np.abs(blocks[:, :, None].astype(np.int32) - at[:, None, :])
    best_idx = np.argmin(diffs, axis=2).astype(np.uint64)  # (N, 16) in 0..7

    # Pack 16 x 3-bit indices into 48-bit little-endian integer
    shifts = (np.arange(16, dtype=np.uint64) * 3)[None, :]
    abits = np.bitwise_or.reduce(best_idx << shifts, axis=1)
    # When amax == amin, best_idx is all zeros -> abits == 0 (matches C++ memset(out+2, 0, 6))

    out = np.empty((blocks.shape[0], 16), dtype=np.uint8)
    out[:, 0] = amax.astype(np.uint8)
    out[:, 1] = amin.astype(np.uint8)
    for k in range(6):
        out[:, 2 + k] = ((abits >> np.uint64(8 * k)) & np.uint64(0xFF)).astype(np.uint8)
    # RGB pinned to pure white (0xFFFF, 0xFFFF, idx=0) - exact stock font_t format
    out[:, 8:12] = 0xFF
    out[:, 12:16] = 0x00
    return out.tobytes()


def _is_tofu_cell(cell: np.ndarray) -> bool:
    ys, xs = np.where(cell > 32)
    if len(xs) == 0:
        return False
    center_ink = int(np.count_nonzero(cell[16:48, 16:48] > 32))
    return (int(xs.max()) - int(xs.min()) >= 44) and (int(ys.max()) - int(ys.min()) >= 44) and (center_ink < 64)


# ============================================================================
# Mode 1: 16x16 Extended Big5 Font Atlas (1024x1024 DXT5, 11 mip levels)
# ============================================================================

def build_font_atlas_dxt5_11mips(
    big5_codes: Sequence[int] = EXTRA_BIG5_CODES,
    font_file: Optional[Path] = None,
) -> Tuple[bytes, bytes, dict]:
    """Rasterize up to 256 Big5 characters into a 1024x1024 DXT5 11-mip-level chain.

    Returns (dxt5_chain_bytes [1,398,128 B], raw_alpha_1024x1024_bytes, stats_dict).
    Raises ValueError if any glyph is empty or renders as a tofu box.
    """
    codes = list(big5_codes)
    if not (0 < len(codes) <= FA_GRID * FA_GRID):
        raise ValueError(f"Invalid Big5 code count {len(codes)} (must be 1..{FA_GRID * FA_GRID})")
    if codes != sorted(set(codes)):
        raise ValueError("big5_codes must be strictly sorted and unique")

    # Precompute horizontal area-resampling weight matrix W (FA_CELL x FA_RASTER) in float32
    step = float(FA_SS) / float(FA_XSCALE)
    x_mat = np.zeros((FA_CELL, FA_RASTER), dtype=np.float32)
    for x in range(FA_CELL):
        c = (x + 0.5) * step - 0.5
        lo = c - 0.5 * step
        hi = c + 0.5 * step
        i0 = max(0, int(math.floor(lo)))
        i1 = min(FA_RASTER - 1, int(math.ceil(hi)))
        wsum = 0.0
        for i in range(i0, i1 + 1):
            w = min(hi, float(i) + 1.0) - max(lo, float(i))
            if w > 0.0:
                x_mat[x, i] = w
                wsum += w
        x_mat[x, :] /= max(wsum, 1e-6)

    atlas = np.zeros((FA_ATLAS, FA_ATLAS), dtype=np.uint8)
    empty_codes: List[int] = []
    tofu_codes: List[int] = []

    with _GdiSurface(FA_RASTER, FA_RASTER, FA_EM, FONT_FACE, font_file=font_file) as surf:
        assert surf.buf_u32 is not None
        for idx, code in enumerate(codes):
            mb = bytes(((code >> 8) & 0xFF, code & 0xFF))
            ch = mb.decode("cp950", errors="strict")
            if len(ch) != 1:
                raise ValueError(f"CP950->UTF16 failed for 0x{code:04X}: got {ch!r}")

            surf.clear()
            surf.draw_char(FA_PEN_X, FA_BASE_Y, ch)
            surf.flush()

            # Vertical 4x box average: (256, 256) -> (64, 256)
            plane = (surf.buf_u32 & np.uint32(0xFF)).astype(np.float32)
            col = plane.reshape(FA_CELL, FA_SS, FA_RASTER).mean(axis=1)  # (64, 256)

            # Horizontal area resample: (64, 256) @ (256, 64) -> (64, 64)
            cell_f = col @ x_mat.T
            cell = np.clip(np.floor(cell_f + 0.5), 0.0, 255.0).astype(np.uint8)

            ink = int(np.count_nonzero(cell > 8))
            if ink < 16:
                empty_codes.append(code)
            elif _is_tofu_cell(cell):
                tofu_codes.append(code)

            cx = idx & (FA_GRID - 1)
            cy = idx >> 4
            atlas[cy * FA_CELL : (cy + 1) * FA_CELL, cx * FA_CELL : (cx + 1) * FA_CELL] = cell

    if empty_codes or tofu_codes:
        raise ValueError(
            f"Font atlas rasterization quality gate failed: "
            f"empty={[hex(c) for c in empty_codes]}, tofu={[hex(c) for c in tofu_codes]}"
        )

    # Encode full 11-level DXT5 mip chain (1024 -> 1)
    dxt_parts: List[bytes] = []
    cur = atlas
    for m in range(FA_MIPS):
        dxt_parts.append(encode_dxt5_alpha_level(cur))
        if m + 1 < FA_MIPS:
            h, w = cur.shape
            nh = max(1, h >> 1)
            nw = max(1, w >> 1)
            y0 = np.arange(nh) * 2
            y1 = np.minimum(y0 + 1, h - 1)
            x0 = np.arange(nw) * 2
            x1 = np.minimum(x0 + 1, w - 1)
            s = (
                cur[np.ix_(y0, x0)].astype(np.int32)
                + cur[np.ix_(y0, x1)].astype(np.int32)
                + cur[np.ix_(y1, x0)].astype(np.int32)
                + cur[np.ix_(y1, x1)].astype(np.int32)
            )
            cur = ((s + 2) >> 2).astype(np.uint8)

    dxt_chain = b"".join(dxt_parts)
    if len(dxt_chain) != FA_DXT5_11MIPS_BYTES:
        raise RuntimeError(f"Unexpected DXT5 11-mip size {len(dxt_chain)} != {FA_DXT5_11MIPS_BYTES}")

    info = {
        "glyph_count": len(codes),
        "empty_count": 0,
        "tofu_count": 0,
        "dxt5_11mips_bytes": len(dxt_chain),
        "font_face": FONT_FACE,
    }
    return dxt_chain, atlas.tobytes(), info


# ============================================================================
# Mode 2: Upright ARLiShuB5-DemiBold 2x HD Battle Title Sheets (snsel/station)
# ============================================================================

TITLE_STYLES: Dict[str, dict] = {
    "snsel": {
        "tex_w": 512,
        "tex_h": 512,
        "row_w": 512,
        "row_h": 80,
        "em_4x": -316,
        "xscale": 0.865,
        "x_start": 18,
        "y_center": 38,
        "char_gap": 0,
        "fill_rgb": (47, 45, 56),
        "has_glow": True,
        "glow_rgb": (207, 230, 217),
        "glow_radius": 4.0,
        "glow_boost": 1.25,
    },
    "station": {
        "tex_w": 1024,
        "tex_h": 512,
        "row_w": 656,
        "row_h": 96,
        "em_4x": -416,
        "xscale": 0.890,
        "x_start": 10,
        "y_center": 49,
        "char_gap": 0,
        "fill_rgb": (25, 24, 41),
        "has_glow": False,
        "glow_rgb": (0, 0, 0),
        "glow_radius": 0.0,
        "glow_boost": 0.0,
    },
}


def _build_1d_area_matrix(out_len: int, in_len: int, starts: np.ndarray, ends: np.ndarray) -> np.ndarray:
    """Build exact 1D box-overlap weight matrix (out_len x in_len) matching C++ fmin/fmax loop."""
    mat = np.zeros((out_len, in_len), dtype=np.float32)
    for idx in range(out_len):
        lo = float(starts[idx])
        hi = float(ends[idx])
        i0 = int(math.floor(lo))
        i1 = int(math.ceil(hi))
        if i1 < 0 or i0 >= in_len:
            continue
        i0c = max(0, i0)
        i1c = min(in_len - 1, i1)
        for i in range(i0c, i1c + 1):
            w = min(hi, float(i) + 1.0) - max(lo, float(i))
            if w > 0.0:
                mat[idx, i] = w
    return mat


def _apply_radial_dilate_and_gaussian_glow(
    row_alpha: np.ndarray, glow_radius: float, glow_boost: float
) -> np.ndarray:
    """Exact match to C++ sm5port_font_ext.cpp radial dilation (r=2, dx^2+dy^2<=5) + separable Gaussian."""
    h, w = row_alpha.shape
    dil = 2
    padded = np.pad(row_alpha, ((dil, dil), (dil, dil)), mode="constant", constant_values=0)
    mx = np.zeros_like(row_alpha)
    for dy in range(-dil, dil + 1):
        for dx in range(-dil, dil + 1):
            if dx * dx + dy * dy > dil * dil + 1:
                continue
            shifted = padded[dil + dy : dil + dy + h, dil + dx : dil + dx + w]
            np.maximum(mx, shifted, out=mx)

    rad = int(math.ceil(glow_radius))
    sigma = glow_radius * 0.55
    ds = np.arange(-rad, rad + 1, dtype=np.float32)
    kern = np.exp(-(ds * ds) / (2.0 * sigma * sigma))
    kern /= kern.sum()

    # Separable 1D convolutions with zero-padding outside bounds (exact match to C++ bounds checks)
    g = mx.astype(np.float32)
    tmp = np.zeros_like(g)
    g_pad_x = np.pad(g, ((0, 0), (rad, rad)), mode="constant", constant_values=0.0)
    for k_i, k_w in enumerate(kern):
        tmp += float(k_w) * g_pad_x[:, k_i : k_i + w]

    out = np.zeros_like(g)
    t_pad_y = np.pad(tmp, ((rad, rad), (0, 0)), mode="constant", constant_values=0.0)
    for k_i, k_w in enumerate(kern):
        out += float(k_w) * t_pad_y[k_i : k_i + h, :]

    out *= float(glow_boost)
    np.minimum(out, 235.0, out=out)
    return out


def render_title_sheet_rgba(
    kind: str,
    titles: Sequence[str] = SP_TW_TITLES,
    font_file: Optional[Path] = None,
) -> Tuple[bytes, int, int, List[dict]]:
    """Render upright ARLiShuB5-DemiBold 2x HD battle title sprite sheet as RGBA8 bytes."""
    if kind not in TITLE_STYLES:
        raise ValueError(f"Unknown title-sheet kind {kind!r} (expected 'snsel' or 'station')")
    st = TITLE_STYLES[kind]
    tex_w, tex_h = st["tex_w"], st["tex_h"]
    row_w, row_h = st["row_w"], st["row_h"]
    if len(titles) * row_h > tex_h:
        raise ValueError(
            f"Title sheet '{kind}' overflow: {len(titles)} rows x {row_h}px > tex_h {tex_h}px"
        )
    ss = 4
    rw, rh = row_w * ss, row_h * ss

    out_rgba = np.zeros((tex_h, tex_w, 4), dtype=np.uint8)
    row_reports: List[dict] = []

    fill_r, fill_g, fill_b = st["fill_rgb"]
    glow_r, glow_g, glow_b = st["glow_rgb"]

    with _GdiSurface(rw, rh, st["em_4x"], FONT_FACE, font_file=font_file) as surf:
        assert surf.buf_u32 is not None
        baseline_y = (rh // 2) + (surf.tm.tmAscent - surf.tm.tmDescent) // 2 - 4
        x_step = float(ss) / float(st["xscale"])
        norm = float(ss) * x_step

        for r_idx, txt in enumerate(titles):
            surf.clear()
            cur_x = 16
            gap_step = int(round(float(st["char_gap"]) * ss / float(st["xscale"])))
            for ch in txt:
                cx, _cy = surf.text_extent(ch)
                surf.draw_char(cur_x, baseline_y, ch)
                cur_x += cx + gap_step
            surf.flush()

            plane = (surf.buf_u32 & np.uint32(0xFF)).astype(np.float32)
            ys4, xs4 = np.where(plane > 8.0)

            row_alpha = np.zeros((row_h, row_w), dtype=np.uint8)
            if len(xs4) > 0:
                minx4 = int(xs4.min())
                miny4 = int(ys4.min())
                maxy4 = int(ys4.max())
                cy4 = 0.5 * float(miny4 + maxy4)
                y_shift_4 = cy4 - float(st["y_center"]) * ss

                sx_c = (np.arange(row_w, dtype=np.float32) - float(st["x_start"])) * x_step + float(minx4)
                sx0 = sx_c - 0.5 * x_step
                sx1 = sx_c + 0.5 * x_step
                sy0 = np.arange(row_h, dtype=np.float32) * float(ss) + y_shift_4
                sy1 = sy0 + float(ss)

                wy_mat = _build_1d_area_matrix(row_h, rh, sy0, sy1)
                wx_mat = _build_1d_area_matrix(row_w, rw, sx0, sx1)
                acc = (wy_mat @ plane) @ wx_mat.T
                val = np.clip(np.floor(acc / max(norm, 1e-6) + 0.5), 0.0, 255.0).astype(np.uint8)
                row_alpha = val

            fa = row_alpha.astype(np.float32) / 255.0
            if st["has_glow"]:
                glow_buf = _apply_radial_dilate_and_gaussian_glow(
                    row_alpha, st["glow_radius"], st["glow_boost"]
                )
                ga = glow_buf / 255.0
            else:
                ga = np.zeros_like(fa)

            out_a = fa + ga * (1.0 - fa)
            pa = np.clip(np.floor(out_a * 255.0 + 0.5), 0.0, 255.0).astype(np.uint8)

            safe_a = np.where(out_a > 1e-4, out_a, 1.0)
            g_term = ga * (1.0 - fa)
            pr = np.clip(
                np.where(
                    out_a > 1e-4,
                    np.floor((float(fill_r) * fa + float(glow_r) * g_term) / safe_a + 0.5),
                    0.0,
                ),
                0.0,
                255.0,
            ).astype(np.uint8)
            pg = np.clip(
                np.where(
                    out_a > 1e-4,
                    np.floor((float(fill_g) * fa + float(glow_g) * g_term) / safe_a + 0.5),
                    0.0,
                ),
                0.0,
                255.0,
            ).astype(np.uint8)
            pb = np.clip(
                np.where(
                    out_a > 1e-4,
                    np.floor((float(fill_b) * fa + float(glow_b) * g_term) / safe_a + 0.5),
                    0.0,
                ),
                0.0,
                255.0,
            ).astype(np.uint8)

            y_base = r_idx * row_h
            out_rgba[y_base : y_base + row_h, 0:row_w, 0] = pr
            out_rgba[y_base : y_base + row_h, 0:row_w, 1] = pg
            out_rgba[y_base : y_base + row_h, 0:row_w, 2] = pb
            out_rgba[y_base : y_base + row_h, 0:row_w, 3] = pa

            bys, bxs = np.where(pa > 16)
            if len(bxs) == 0:
                raise RuntimeError(f"Title sheet '{kind}' row {r_idx} ({txt!r}) rendered empty!")
            row_reports.append({
                "row": r_idx,
                "text": txt,
                "bbox_2x": [int(bxs.min()), int(bys.min()), int(bxs.max()), int(bys.max())],
                "w_2x": int(bxs.max()) - int(bxs.min()) + 1,
                "h_2x": int(bys.max()) - int(bys.min()) + 1,
            })

    return out_rgba.tobytes(), tex_w, tex_h, row_reports


# ============================================================================
# Standalone CLI (optional parity & diagnostic driver)
# ============================================================================

def main() -> int:
    ap = argparse.ArgumentParser(description="Pure-Python 64-bit GDI32 + NumPy TW font/title rasterizer")
    ap.add_argument("--font-file", type=Path, default=None, help="Optional private OTF/TTF path for 文鼎隸書DB")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_fa = sub.add_parser("font-atlas", help="Build 1024x1024 DXT5 11-mip Big5 supplementary font atlas")
    p_fa.add_argument("out_dxt5", type=Path)
    p_fa.add_argument("--big5-bin", type=Path, default=None, help="Optional u16 LE Big5 list (default: 110 codes)")
    p_fa.add_argument("--out-alpha", type=Path, default=None)

    p_ts = sub.add_parser("title-sheet", help="Render 2x HD Special battle title sheet (snsel or station)")
    p_ts.add_argument("kind", choices=["snsel", "station"])
    p_ts.add_argument("out_rgba", type=Path)

    args = ap.parse_args()
    if args.cmd == "font-atlas":
        if args.big5_bin is not None:
            raw = args.big5_bin.read_bytes()
            if len(raw) == 0 or (len(raw) % 2) != 0:
                raise ValueError(f"Invalid --big5-bin byte length {len(raw)} (must be positive even)")
            codes = list(struct.unpack(f"<{len(raw) // 2}H", raw))
        else:
            codes = list(EXTRA_BIG5_CODES)
        dxt, alpha, info = build_font_atlas_dxt5_11mips(codes, font_file=args.font_file)
        args.out_dxt5.parent.mkdir(parents=True, exist_ok=True)
        args.out_dxt5.write_bytes(dxt)
        if args.out_alpha is not None:
            args.out_alpha.parent.mkdir(parents=True, exist_ok=True)
            args.out_alpha.write_bytes(alpha)
        print(
            f"OK font-atlas: {info['glyph_count']} glyphs, dxt5_11mips={info['dxt5_11mips_bytes']:,} B "
            f"-> {args.out_dxt5}"
        )
        return 0

    rgba, w, h, rows = render_title_sheet_rgba(args.kind, SP_TW_TITLES, font_file=args.font_file)
    args.out_rgba.parent.mkdir(parents=True, exist_ok=True)
    args.out_rgba.write_bytes(rgba)
    print(f"OK title-sheet {args.kind} ({w}x{h}):")
    for r in rows:
        print(f"  row {r['row']} ({r['text']}): 2x bbox={r['bbox_2x']} (w={r['w_2x']}, h={r['h_2x']})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
