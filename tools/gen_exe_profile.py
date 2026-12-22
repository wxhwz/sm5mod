#!/usr/bin/env python3
"""
tools/gen_exe_profile.py - Offline Multi-Language EXE Profile & UnitCap Site Generator
for Shin Sangoku Musou 5 / Dynasty Warriors 6 PC (_sm5mod).

No IDA Pro dependency: uses pefile + capstone (Python 3).

Pipeline:
  Stage 1  : Instruction semantic-normalized masked AOB (.text VAs)
  Stage 2  : Context window expansion + enclosing function anchor + caller consensus voting
  Stage 3a : IAT exact DLL!API lookup + multi-ref consensus voting (.rdata/.data)
  Stage 3b : Indirect data rules (tools/exe_profile_rules.json)
  Stage 4  : IDA-free uc_sites_<lang>.h offline scanner (0 unclassified imm=150)
  Stage 5  : Menghuo 273-site offline scanner & profile_<lang>_menghuo.h emitter

Dual Verification Gates:
  Gate A (--verify-self) : TW self-bootstrap (1,461/1,461 VA + 970/970 uc_sites + 273/273 mh_sites 0 diff)
  Gate B (cross-binary)  : is_insn_start, mnemonic/operand shape, full-stack stolen_len alignment,
                           global VA zero-collision, non-stack imm consistency, 100% multi-ref vote consensus,
                           0 NEEDS_MANUAL.
"""

import argparse
import bisect
import json
import os
import re
import struct
import sys
import time
from collections import Counter

import pefile
from capstone import Cs, CS_ARCH_X86, CS_MODE_32
from capstone.x86 import X86_OP_IMM, X86_OP_MEM, X86_OP_REG, X86_REG_EBP, X86_REG_ESP

ROOT_DIR = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEFAULT_REF_EXE = os.environ.get("SM5_REF_EXE", os.path.join(os.path.dirname(ROOT_DIR), "SM5_WIN.exe"))
DEFAULT_REF_PROFILE = os.path.join(ROOT_DIR, "src", "addr", "profiles", "profile_tw.c")
DEFAULT_REF_UC_SITES = os.path.join(ROOT_DIR, "src", "addr", "profiles", "uc_sites_tw.h")
DEFAULT_REF_MH_SITES = os.path.join(ROOT_DIR, "src", "addr", "profiles", "profile_tw_menghuo.h")
DEFAULT_RULES = os.path.join(ROOT_DIR, "tools", "exe_profile_rules.json")

NON_CONTENT_DOMAINS = [
    "vfs", "platform", "d3d", "ui", "fixes", "fps",
    "video", "audio", "gfx", "unit", "hd", "diag",
]
CONTENT_DOMAINS = [
    "moveset", "map", "musou", "gallery", "ui_save", "scenario", "menghuo",
]
ALL_DOMAINS = NON_CONTENT_DOMAINS + CONTENT_DOMAINS

BRANCH_MNEMS = {
    "call", "jmp", "je", "jne", "jz", "jnz", "ja", "jae", "jb", "jbe",
    "jg", "jge", "jl", "jle", "js", "jns", "jo", "jno", "jp", "jnp",
    "jpe", "jpo", "jc", "jnc", "jcxz", "jecxz", "loop", "loope", "loopne",
}


# =============================================================================
# 1. PE Image + Fast Recursive-Descent Disassembly Index
# =============================================================================

class PEImage:
    def __init__(self, path: str):
        self.path = path
        self.pe = pefile.PE(path, fast_load=False)
        self.image_base = self.pe.OPTIONAL_HEADER.ImageBase
        self.size_of_image = self.pe.OPTIONAL_HEADER.SizeOfImage
        self.timestamp = self.pe.FILE_HEADER.TimeDateStamp
        self.entry_rva = self.pe.OPTIONAL_HEADER.AddressOfEntryPoint
        self.is_laa = bool(self.pe.FILE_HEADER.Characteristics & 0x0020)

        self.sections = {}
        self.section_list = []
        for s in self.pe.sections:
            name = s.Name.rstrip(b"\x00").decode("ascii", errors="replace")
            va = self.image_base + s.VirtualAddress
            raw = s.get_data()
            vsz = max(s.Misc_VirtualSize, len(raw))
            if len(raw) < vsz:
                raw = raw + b"\x00" * (vsz - len(raw))
            self.sections[name] = (va, va + vsz, raw)
            self.section_list.append((name, va, va + vsz, raw))

        self.text_va, self.text_end, self.text_bytes = self.sections[".text"]
        self.rdata_va, self.rdata_end, self.rdata_bytes = self.sections[".rdata"]
        self.data_va, self.data_end, self.data_bytes = self.sections[".data"]

        # IAT via DataDirectory[IMPORT] and DataDirectory[IAT] (never by .idata name)
        self.iat_by_va = {}
        self.iat_by_name = {}
        if hasattr(self.pe, "DIRECTORY_ENTRY_IMPORT"):
            for entry in self.pe.DIRECTORY_ENTRY_IMPORT:
                dll = entry.dll.decode("ascii", errors="replace").lower()
                for imp in entry.imports:
                    nm = imp.name.decode("ascii", errors="replace") if imp.name else f"ord_{imp.ordinal}"
                    self.iat_by_va[imp.address] = (dll, nm)
                    self.iat_by_name[(dll, nm)] = imp.address

        iat_dir = self.pe.OPTIONAL_HEADER.DATA_DIRECTORY[12]
        self.iat_start = self.image_base + iat_dir.VirtualAddress if iat_dir.Size else 0
        self.iat_end = self.iat_start + iat_dir.Size if iat_dir.Size else 0

        self.md_detail = Cs(CS_ARCH_X86, CS_MODE_32)
        self.md_detail.detail = True
        self.md_lite = Cs(CS_ARCH_X86, CS_MODE_32)
        self.md_lite.detail = False

        self.insn_sizes = {}       # va -> size
        self.insn_sorted = []      # sorted list of insn VAs
        self.func_starts = []      # sorted list of detected function start VAs
        self.callers = {}          # target_va -> list of call/jmp site VAs
        self._build_code_index()

    def is_in_image(self, va: int) -> bool:
        return (self.image_base + 0x1000) <= va < (self.image_base + self.size_of_image)

    def is_in_text(self, va: int) -> bool:
        return self.text_va <= va < self.text_end

    def section_of(self, va: int) -> str:
        if va in self.iat_by_va:
            return "IAT"
        for name, start, end, _ in self.section_list:
            if start <= va < end:
                return name
        return "UNKNOWN"

    def read_bytes(self, va: int, size: int) -> bytes:
        for _, start, end, raw in self.section_list:
            if start <= va and va + size <= end:
                off = va - start
                return raw[off : off + size]
        return b""

    def read_u32(self, va: int):
        b = self.read_bytes(va, 4)
        return struct.unpack("<I", b)[0] if len(b) == 4 else None

    def read_cstr(self, va: int, max_len: int = 256) -> str:
        for _, start, end, raw in self.section_list:
            if start <= va < end:
                off = va - start
                nul = raw.find(b"\x00", off, min(len(raw), off + max_len))
                if nul == -1:
                    return ""
                try:
                    return raw[off:nul].decode("ascii")
                except UnicodeDecodeError:
                    return ""
        return ""

    def _build_code_index(self):
        """Fast recursive-descent + CC-boundary disassembly to get exact instruction starts & call graph."""
        tbytes = self.text_bytes
        tva = self.text_va
        tend = self.text_end
        tlen = len(tbytes)
        md = self.md_lite

        seeds = set()
        func_seeds = set()

        ep = self.image_base + self.entry_rva
        if tva <= ep < tend:
            seeds.add(ep)
            func_seeds.add(ep)

        # All 4-byte aligned pointers in .rdata and .data pointing into .text
        for sec_name in (".rdata", ".data"):
            _, _, sraw = self.sections[sec_name]
            n4 = (len(sraw) // 4) * 4
            for (ptr,) in struct.iter_unpack("<I", sraw[:n4]):
                if tva <= ptr < tend:
                    seeds.add(ptr)
                    off = ptr - tva
                    if off == 0 or (off & 0xF) == 0 or tbytes[off - 1] == 0xCC:
                        func_seeds.add(ptr)

        # Every 16-byte aligned address following 0xCC padding (MSVC function alignment)
        for off in range(0, tlen, 16):
            b0 = tbytes[off]
            if b0 != 0xCC and b0 != 0x90:
                if off == 0 or tbytes[off - 1] == 0xCC:
                    va = tva + off
                    seeds.add(va)
                    func_seeds.add(va)

        insn_sizes = {}
        callers = {}
        visited_blocks = set()
        worklist = list(seeds)

        while worklist:
            start_va = worklist.pop()
            if start_va in visited_blocks or not (tva <= start_va < tend):
                continue
            visited_blocks.add(start_va)

            cur = start_va
            while tva <= cur < tend:
                if cur in insn_sizes:
                    break
                off = cur - tva
                if tbytes[off] == 0xCC:
                    break
                chunk = tbytes[off : min(tlen, off + 256)]
                progressed = False
                stopped = False
                for addr, size, mnem, op_str in md.disasm_lite(chunk, cur):
                    if addr in insn_sizes:
                        stopped = True
                        break
                    if mnem == "int3":
                        stopped = True
                        break
                    insn_sizes[addr] = size
                    cur = addr + size
                    progressed = True

                    if mnem == "call":
                        if op_str.startswith("0x"):
                            try:
                                tgt = int(op_str, 16)
                                if tva <= tgt < tend:
                                    func_seeds.add(tgt)
                                    callers.setdefault(tgt, []).append(addr)
                                    if tgt not in visited_blocks:
                                        worklist.append(tgt)
                            except ValueError:
                                pass
                    elif mnem == "jmp":
                        if op_str.startswith("0x"):
                            try:
                                tgt = int(op_str, 16)
                                if tva <= tgt < tend:
                                    callers.setdefault(tgt, []).append(addr)
                                    if tgt not in visited_blocks:
                                        worklist.append(tgt)
                            except ValueError:
                                pass
                        elif "dword ptr [" in op_str and "0x" in op_str:
                            # Follow MSVC switch jump table: jmp dword ptr [reg*4 + 0x00xxxxxx]
                            jm = re.search(r"0x([0-9a-fA-F]+)", op_str)
                            if jm:
                                tbl_va = int(jm.group(1), 16)
                                for k in range(256):
                                    entry_va = self.read_u32(tbl_va + k * 4)
                                    if entry_va is None or not (tva <= entry_va < tend):
                                        break
                                    if entry_va not in visited_blocks:
                                        worklist.append(entry_va)
                        stopped = True
                        break
                    elif mnem.startswith("j") or mnem.startswith("loop"):
                        if op_str.startswith("0x"):
                            try:
                                tgt = int(op_str, 16)
                                if tva <= tgt < tend and tgt not in visited_blocks:
                                    worklist.append(tgt)
                            except ValueError:
                                pass
                    elif mnem in ("ret", "retn", "retf", "ud2"):
                        stopped = True
                        break
                if stopped or not progressed:
                    break

        # Pass 2: Lightweight gap-fill for unvisited code (e.g. non-CC-aligned static lib funcs,
        # indirect switch tables, EH funclets), skipping CC/90 padding and inline jump tables.
        covered = bytearray(tlen)
        for va, sz in insn_sizes.items():
            o = va - tva
            covered[o : min(tlen, o + sz)] = b"\x01" * min(sz, tlen - o)

        off = 0
        while off < tlen:
            if covered[off] or tbytes[off] in (0xCC, 0x90):
                off += 1
                continue
            # Skip inline jump-table pointer arrays (>= 3 consecutive .text pointers at 4B alignment)
            if (off & 3) == 0 and off + 12 <= tlen:
                p0, p1, p2 = struct.unpack_from("<III", tbytes, off)
                if (tva <= p0 < tend) and (tva <= p1 < tend) and (tva <= p2 < tend):
                    off += 4
                    while off + 4 <= tlen:
                        pv = struct.unpack_from("<I", tbytes, off)[0]
                        if not (tva <= pv < tend):
                            break
                        off += 4
                    continue
            # Disassemble gap until next covered byte or CC padding
            cur = tva + off
            chunk = tbytes[off : min(tlen, off + 256)]
            advanced = False
            for addr, size, mnem, op_str in md.disasm_lite(chunk, cur):
                o2 = addr - tva
                if covered[o2] or mnem == "int3":
                    break
                insn_sizes[addr] = size
                covered[o2 : min(tlen, o2 + size)] = b"\x01" * min(size, tlen - o2)
                off = o2 + size
                advanced = True
                if mnem == "call" and op_str.startswith("0x"):
                    try:
                        tgt = int(op_str, 16)
                        if tva <= tgt < tend:
                            func_seeds.add(tgt)
                            callers.setdefault(tgt, []).append(addr)
                    except ValueError:
                        pass
            if not advanced:
                off += 1

        self.insn_sizes = insn_sizes
        self.insn_sorted = sorted(insn_sizes.keys())
        self.func_starts = sorted(va for va in func_seeds if va in insn_sizes)
        self.callers = callers

    def is_insn_start(self, va: int) -> bool:
        return va in self.insn_sizes

    def enclosing_insn(self, va: int):
        idx = bisect.bisect_right(self.insn_sorted, va) - 1
        if idx < 0:
            return None
        ins_va = self.insn_sorted[idx]
        if ins_va <= va < ins_va + self.insn_sizes[ins_va]:
            return ins_va
        return None

    def enclosing_func(self, va: int):
        idx = bisect.bisect_right(self.func_starts, va) - 1
        return self.func_starts[idx] if idx >= 0 else self.text_va

    def next_func(self, fn_va: int):
        idx = bisect.bisect_right(self.func_starts, fn_va)
        return self.func_starts[idx] if idx < len(self.func_starts) else self.text_end

    def decode_one(self, va: int):
        b = self.read_bytes(va, 16)
        if not b:
            return None
        for ins in self.md_detail.disasm(b, va, count=1):
            return ins
        return None

    def decode_seq(self, start_va: int, max_bytes: int = 64, stop_at_ret: bool = True):
        b = self.read_bytes(start_va, max_bytes)
        out = []
        for ins in self.md_detail.disasm(b, start_va):
            if ins.mnemonic == "int3":
                break
            out.append(ins)
            if stop_at_ret and ins.mnemonic in ("ret", "retn", "retf"):
                break
        return out


# =============================================================================
# 2. Instruction Semantic Normalization & Fast Masked AOB Search
# =============================================================================

def normalize_insn(ins, pe: PEImage, relax_disp: bool = False, relax_imm: bool = False,
                   relax_stack8: bool = False):
    """Return (raw_bytes, mask_bytes) with image-internal rel32/abs32 masked,
    and optional relaxation for cross-language struct disp32 / shifted immediates."""
    raw = bytes(ins.bytes)
    sz = len(raw)
    mask = bytearray([0xFF] * sz)

    if ins.disp_size == 4 and ins.disp_offset > 0 and ins.disp_offset + 4 <= sz:
        u32 = struct.unpack_from("<I", raw, ins.disp_offset)[0]
        if pe.is_in_image(u32) or relax_disp:
            mask[ins.disp_offset : ins.disp_offset + 4] = b"\x00\x00\x00\x00"
    elif relax_stack8 and ins.disp_size == 1 and ins.disp_offset > 0 and ins.disp_offset + 1 <= sz:
        for op in ins.operands:
            if op.type == X86_OP_MEM and op.mem.base in (X86_REG_ESP, X86_REG_EBP):
                mask[ins.disp_offset] = 0x00
                break

    if ins.imm_size == 4 and ins.imm_offset > 0 and ins.imm_offset + 4 <= sz:
        u32 = struct.unpack_from("<I", raw, ins.imm_offset)[0]
        if ins.mnemonic in BRANCH_MNEMS or pe.is_in_image(u32) or (relax_imm and u32 >= 8):
            mask[ins.imm_offset : ins.imm_offset + 4] = b"\x00\x00\x00\x00"
    elif relax_imm and ins.imm_size == 1 and ins.imm_offset > 0 and ins.imm_offset + 1 <= sz:
        if ins.mnemonic not in BRANCH_MNEMS and raw[ins.imm_offset] in (0xC0, 0xC1, 0xC8, 0xC9):
            mask[ins.imm_offset] = 0x00

    for op in ins.operands:
        if op.type == X86_OP_MEM and op.mem.base == 0 and op.mem.index == 0:
            u32 = op.mem.disp & 0xFFFFFFFF
            if pe.is_in_image(u32):
                needle = struct.pack("<I", u32)
                pos = raw.find(needle)
                if pos != -1:
                    mask[pos : pos + 4] = b"\x00\x00\x00\x00"
        elif op.type == X86_OP_IMM and ins.mnemonic in BRANCH_MNEMS:
            if sz == 5 and raw[0] in (0xE8, 0xE9):
                mask[1:5] = b"\x00\x00\x00\x00"
            elif sz == 6 and raw[0] == 0x0F and (raw[1] & 0xF0) == 0x80:
                mask[2:6] = b"\x00\x00\x00\x00"
            elif relax_disp and sz == 2 and ((0x70 <= raw[0] <= 0x7F) or raw[0] in (0xEB, 0xE0, 0xE1, 0xE2, 0xE3)):
                mask[1] = 0x00

    return raw, bytes(mask)


def build_window_pattern(pe: PEImage, center_va: int, pre_bytes: int, post_bytes: int,
                         stop_at_ret: bool = True, relax_disp: bool = False,
                         relax_imm: bool = False, relax_stack8: bool = False):
    fn_start = pe.enclosing_func(center_va)
    idx = bisect.bisect_left(pe.insn_sorted, center_va)
    pre_insns = []
    if idx < len(pe.insn_sorted) and pe.insn_sorted[idx] == center_va:
        acc = 0
        j = idx - 1
        while j >= 0 and acc < pre_bytes:
            pva = pe.insn_sorted[j]
            if pva < fn_start:
                break
            psz = pe.insn_sizes[pva]
            expected_end = center_va if not pre_insns else pre_insns[-1]
            if pva + psz != expected_end:
                break
            pre_insns.append(pva)
            acc += psz
            j -= 1
        pre_insns.reverse()

    pat = bytearray()
    mask = bytearray()
    for pva in pre_insns:
        ins = pe.decode_one(pva)
        if not ins:
            return None, None, 0
        r, m = normalize_insn(ins, pe, relax_disp=relax_disp, relax_imm=relax_imm, relax_stack8=relax_stack8)
        pat.extend(r)
        mask.extend(m)

    center_off = len(pat)

    post_insns = pe.decode_seq(center_va, max_bytes=max(post_bytes, 16), stop_at_ret=stop_at_ret)
    if not post_insns:
        return None, None, 0
    acc_post = 0
    for ins in post_insns:
        r, m = normalize_insn(ins, pe, relax_disp=relax_disp, relax_imm=relax_imm, relax_stack8=relax_stack8)
        pat.extend(r)
        mask.extend(m)
        acc_post += len(r)
        if acc_post >= post_bytes:
            break

    return bytes(pat), bytes(mask), center_off


def find_masked_matches(haystack: bytes, base_va: int, pat: bytes, mask: bytes,
                        valid_starts=None, center_off: int = 0,
                        region_start: int = 0, region_end: int = -1,
                        max_hits: int = 64):
    plen = len(pat)
    if plen == 0:
        return []
    if region_end < 0 or region_end > len(haystack):
        region_end = len(haystack)

    best_s, best_len = 0, 0
    cur_s, cur_len = 0, 0
    for i, b in enumerate(mask):
        if b == 0xFF:
            if cur_len == 0:
                cur_s = i
            cur_len += 1
            if cur_len > best_len:
                best_s, best_len = cur_s, cur_len
        else:
            cur_len = 0

    if best_len == 0:
        return []

    anchor = pat[best_s : best_s + best_len]
    checks = [(i, pat[i]) for i in range(plen) if mask[i] == 0xFF and not (best_s <= i < best_s + best_len)]

    hits = []
    pos = region_start + best_s
    limit = region_end - plen + best_s + 1
    while pos < limit:
        idx = haystack.find(anchor, pos, region_end - (plen - best_s - best_len))
        if idx == -1:
            break
        start = idx - best_s
        if start >= region_start and start + plen <= region_end:
            ok = True
            for ci, cv in checks:
                if haystack[start + ci] != cv:
                    ok = False
                    break
            if ok:
                cva = base_va + start + center_off
                if valid_starts is None or cva in valid_starts:
                    hits.append(cva)
                    if len(hits) >= max_hits:
                        return hits
        pos = idx + 1
    return hits


# =============================================================================
# 3. Profile C Parser (Brace-Balanced)
# =============================================================================

def extract_brace_block(text: str, start_brace: int):
    assert text[start_brace] == "{"
    depth = 0
    i = start_brace
    n = len(text)
    in_str = False
    while i < n:
        c = text[i]
        if c == '"' and (i == 0 or text[i - 1] != "\\"):
            in_str = not in_str
        elif not in_str:
            if c == "{":
                depth += 1
            elif c == "}":
                depth -= 1
                if depth == 0:
                    return text[start_brace + 1 : i], i + 1
        i += 1
    raise ValueError("Unmatched brace")


def parse_profile_c(path: str, domains=NON_CONTENT_DOMAINS):
    text = open(path, "r", encoding="utf-8").read()
    text_nc = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    text_nc = re.sub(r"//.*", "", text_nc)
    m = re.search(r"const\s+sm5_exe_profile_t\s+g_sm5_profile_\w+\s*=", text_nc)
    if not m:
        raise ValueError(f"Profile struct not found in {path}")
    body = text_nc[m.start() :]
    result = {}
    for dom in domains:
        dm = re.search(rf"\.{dom}\s*=\s*\{{", body)
        if not dm:
            raise ValueError(f"Domain .{dom} not found in {path}")
        blk, _ = extract_brace_block(body, dm.end() - 1)
        entries = []
        pos = 0
        while pos < len(blk):
            fm = re.search(r"\.([a-zA-Z0-9_]+)\s*=\s*", blk[pos:])
            if not fm:
                break
            fname = fm.group(1)
            vpos = pos + fm.end()
            if blk[vpos] == "{":
                arr_blk, next_pos = extract_brace_block(blk, vpos)
                vals = [int(x.rstrip("uU"), 16) for x in re.findall(r"0x[0-9A-Fa-f]+u?", arr_blk)]
                for idx, v in enumerate(vals):
                    entries.append((f"{fname}[{idx}]", v))
                pos = next_pos
            else:
                vm = re.match(r"(0x[0-9A-Fa-f]+u?)", blk[vpos:])
                if not vm:
                    raise ValueError(f"Unexpected value for {dom}.{fname}: {blk[vpos:vpos+30]}")
                entries.append((fname, int(vm.group(1).rstrip("uU"), 16)))
                pos = vpos + vm.end()
        result[dom] = entries
    return result


# =============================================================================
# 4. Stage 1 & Stage 2: .text VA Matcher (with Intra-Insn, Relaxed Disp32 & Voting)
# =============================================================================

_FUNC_MATCH_CACHE = {}  # (id(ref_pe), id(tgt_pe), ref_fn) -> tgt_fn or None


def _insn_shape_matches(ref_ins, tgt_ins) -> bool:
    if not ref_ins or not tgt_ins:
        return False
    if ref_ins.mnemonic != tgt_ins.mnemonic or len(ref_ins.operands) != len(tgt_ins.operands):
        return False
    for ro, po in zip(ref_ins.operands, tgt_ins.operands):
        if ro.type != po.type:
            return False
        if ro.type == X86_OP_REG and ro.reg != po.reg:
            return False
        if ro.type == X86_OP_MEM:
            if ro.mem.base != po.mem.base or ro.mem.index != po.mem.index or ro.mem.scale != po.mem.scale:
                return False
    return True


def _match_via_vtable_neighbors(ref_pe: PEImage, tgt_pe: PEImage, ref_fn: int):
    """If ref_fn sits in an .rdata vtable, locate its sibling entries in target .rdata and read the same slot."""
    rva, _, rbytes = ref_pe.sections[".rdata"]
    trva, _, trbytes = tgt_pe.sections[".rdata"]
    needle = struct.pack("<I", ref_fn)
    pos = 0
    votes = []
    while True:
        idx = rbytes.find(needle, pos)
        if idx == -1:
            break
        pos = idx + 1
        if (idx & 3) != 0:
            continue
        slot_va = rva + idx
        # Look for 1-2 nearby sibling vtable entries (delta in [-6..+6], != 0) that match uniquely
        for delta in (-1, 1, -2, 2, -3, 3, -4, 4):
            sib_va = slot_va + delta * 4
            sib_fn = ref_pe.read_u32(sib_va)
            if not sib_fn or not ref_pe.is_in_text(sib_fn) or sib_fn == ref_fn:
                continue
            # Only use fast strict/relaxed prologue match for sibling to avoid deep recursion
            t_sib = None
            for rdisp, fpost, min_ff in [(False, 48, 16), (False, 32, 14), (True, 64, 22)]:
                fpat, fmask, _ = build_window_pattern(ref_pe, sib_fn, 0, fpost, relax_disp=rdisp)
                if fpat and fmask.count(0xFF) >= min_ff:
                    fh = find_masked_matches(tgt_pe.text_bytes, tgt_pe.text_va, fpat, fmask,
                                             valid_starts=tgt_pe.insn_sizes, center_off=0, max_hits=4)
                    if len(fh) == 1:
                        t_sib = fh[0]
                        break
            if not t_sib:
                continue
            # Find unique occurrence of t_sib in target .rdata
            tneedle = struct.pack("<I", t_sib)
            thits = []
            tpos = 0
            while True:
                tidx = trbytes.find(tneedle, tpos)
                if tidx == -1:
                    break
                if (tidx & 3) == 0:
                    thits.append(trva + tidx)
                tpos = tidx + 1
            if len(thits) == 1:
                cand_slot = thits[0] - delta * 4
                cand_fn = tgt_pe.read_u32(cand_slot)
                if cand_fn and tgt_pe.is_in_text(cand_fn) and tgt_pe.is_insn_start(cand_fn):
                    votes.append(cand_fn)
    if votes:
        ctr = Counter(votes)
        if len(ctr) == 1:
            val, cnt = ctr.most_common(1)[0]
            return val, "stage2_vtable_vote", {"votes": cnt}
    return None, "no_vtable_match", {}


def _match_via_parent_call_seq(ref_pe: PEImage, tgt_pe: PEImage, ref_fn: int):
    """If ref_fn is called by a parent function that also calls uniquely matchable sibling callees,
    vote across ALL sibling callees to locate target parent and match ref_fn by exact call-list offset."""
    callers = ref_pe.callers.get(ref_fn, [])
    if not callers:
        return None
    votes = Counter()
    for cva in callers[:4]:
        pfn = ref_pe.enclosing_func(cva)
        pfn_end = ref_pe.next_func(pfn)
        p_calls = []
        for ins in _decode_func_insns(ref_pe, pfn, pfn_end):
            if ins.mnemonic == "call" and ins.operands and ins.operands[0].type == X86_OP_IMM:
                p_calls.append((ins.address, ins.operands[0].imm & 0xFFFFFFFF))
        my_idx = -1
        for i, (ca, ct) in enumerate(p_calls):
            if ca == cva and ct == ref_fn:
                my_idx = i
                break
        if my_idx == -1:
            continue
        # Vote across ALL sibling callees in p_calls that have a unique caller in ref_pe and uniquely match in tgt_pe
        for s_idx, (_, s_tgt) in enumerate(p_calls):
            if s_tgt == ref_fn or len(ref_pe.callers.get(s_tgt, [])) != 1:
                continue
            t_sib = None
            for rdisp, fpost, min_ff in [(False, 48, 16), (False, 32, 14), (True, 64, 22)]:
                fpat, fmask, _ = build_window_pattern(ref_pe, s_tgt, 0, fpost, relax_disp=rdisp)
                if fpat and fmask.count(0xFF) >= min_ff:
                    fh = find_masked_matches(tgt_pe.text_bytes, tgt_pe.text_va, fpat, fmask,
                                             valid_starts=tgt_pe.insn_sizes, center_off=0, max_hits=4)
                    if len(fh) == 1:
                        t_sib = fh[0]
                        break
            if not t_sib:
                continue
            t_sib_callers = tgt_pe.callers.get(t_sib, [])
            if len(t_sib_callers) != 1:
                continue
            t_pfn = tgt_pe.enclosing_func(t_sib_callers[0])
            t_pfn_end = tgt_pe.next_func(t_pfn)
            t_calls = []
            for ins in _decode_func_insns(tgt_pe, t_pfn, t_pfn_end):
                if ins.mnemonic == "call" and ins.operands and ins.operands[0].type == X86_OP_IMM:
                    t_calls.append((ins.address, ins.operands[0].imm & 0xFFFFFFFF))
            t_s_idx = -1
            for j, (tca, tct) in enumerate(t_calls):
                if tca == t_sib_callers[0] and tct == t_sib:
                    t_s_idx = j
                    break
            if t_s_idx == -1:
                continue
            t_my_idx = t_s_idx + (my_idx - s_idx)
            if 0 <= t_my_idx < len(t_calls):
                cand = t_calls[t_my_idx][1]
                if tgt_pe.is_in_text(cand):
                    votes[cand] += 1
    if not votes:
        return None
    top_cand, top_cnt = votes.most_common(1)[0]
    if len(votes) == 1 or top_cnt >= 2 * votes.most_common(2)[1][1]:
        return top_cand
    return None


def _find_enclosing_target_func(ref_pe: PEImage, tgt_pe: PEImage, ref_fn: int,
                                caller_depth: int = 2):
    ckey = (id(ref_pe), id(tgt_pe), ref_fn)
    if ckey in _FUNC_MATCH_CACHE:
        return _FUNC_MATCH_CACHE[ckey]

    ref_fn_next = ref_pe.next_func(ref_fn)
    ref_fn_len = min(ref_fn_next - ref_fn, 0x4000)

    def _len_ok(cand: int) -> bool:
        clen = min(tgt_pe.next_func(cand) - cand, 0x4000)
        return (ref_fn_len * 0.35 - 64) <= clen <= (ref_fn_len * 2.8 + 160)

    tgt_fn = None
    # 1. Strict LONG prologue (64B / 48B only, immune to boilerplate collisions)
    for fpost, min_ff in [(64, 18), (48, 18)]:
        fpat, fmask, _ = build_window_pattern(ref_pe, ref_fn, 0, fpost)
        if not fpat or fmask.count(0xFF) < min_ff:
            continue
        fhits = find_masked_matches(tgt_pe.text_bytes, tgt_pe.text_va, fpat, fmask,
                                    valid_starts=tgt_pe.insn_sizes, center_off=0, max_hits=8)
        if len(fhits) == 1:
            tgt_fn = fhits[0]
            break

    # 2. Direct caller / parent-call-seq / imm32-ref / vtable-neighbor voting (call-graph exact!)
    if tgt_fn is None and caller_depth > 0:
        if len(ref_pe.callers.get(ref_fn, [])) == 1:
            cand = _match_via_parent_call_seq(ref_pe, tgt_pe, ref_fn)
            if cand is not None and _len_ok(cand):
                tgt_fn = cand
        if tgt_fn is None:
            cand, _, _ = _match_via_callers_or_imm(ref_pe, tgt_pe, ref_fn, caller_depth=caller_depth - 1)
            if cand is not None:
                tgt_fn = cand
        if tgt_fn is None:
            cand, _, _ = _match_via_vtable_neighbors(ref_pe, tgt_pe, ref_fn)
            if cand is not None:
                tgt_fn = cand
        if tgt_fn is None:
            cand = _match_via_parent_call_seq(ref_pe, tgt_pe, ref_fn)
            if cand is not None and _len_ok(cand):
                tgt_fn = cand

    # 3. Strict medium prologue (32B / 24B) with function-length sanity check
    if tgt_fn is None:
        for fpost, min_ff in [(32, 14), (24, 14)]:
            fpat, fmask, _ = build_window_pattern(ref_pe, ref_fn, 0, fpost)
            if not fpat or fmask.count(0xFF) < min_ff:
                continue
            fhits = find_masked_matches(tgt_pe.text_bytes, tgt_pe.text_va, fpat, fmask,
                                        valid_starts=tgt_pe.insn_sizes, center_off=0, max_hits=8)
            if len(fhits) == 1 and _len_ok(fhits[0]):
                tgt_fn = fhits[0]
                break

    # 4. Disp32/rel8-relaxed prologue (for UI Routine methods whose prologue touches shifted struct fields)
    if tgt_fn is None:
        for fpost, min_ff in [(96, 26), (80, 24), (64, 22), (48, 20), (32, 18)]:
            fpat, fmask, _ = build_window_pattern(ref_pe, ref_fn, 0, fpost, relax_disp=True)
            if not fpat or fmask.count(0xFF) < min_ff:
                continue
            fhits = find_masked_matches(tgt_pe.text_bytes, tgt_pe.text_va, fpat, fmask,
                                        valid_starts=tgt_pe.insn_sizes, center_off=0, max_hits=8)
            if len(fhits) == 1 and _len_ok(fhits[0]):
                tgt_fn = fhits[0]
                break

    # 5. Interior-body anchor consensus voting (sample unique strict/disp-relaxed chunks inside ref_fn)
    if tgt_fn is None and ref_fn_len >= 0x20:
        ins_list = []
        cur = ref_fn
        lim = min(ref_fn_next, ref_fn + 0x1000)
        while cur < lim:
            sz = ref_pe.insn_sizes.get(cur)
            if not sz:
                break
            ins_list.append(cur)
            cur += sz
        if len(ins_list) >= 4:
            step = max(1, len(ins_list) // 32)
            ivotes = Counter()
            for iva in ins_list[::step]:
                for rdisp, min_ff in [(False, 16), (True, 22)]:
                    pat, mask, _ = build_window_pattern(ref_pe, iva, 0, 32, stop_at_ret=False, relax_disp=rdisp)
                    if not pat or mask.count(0xFF) < min_ff:
                        continue
                    hs = find_masked_matches(tgt_pe.text_bytes, tgt_pe.text_va, pat, mask,
                                             valid_starts=tgt_pe.insn_sizes, center_off=0, max_hits=4)
                    if len(hs) == 1:
                        cfn = tgt_pe.enclosing_func(hs[0])
                        if _len_ok(cfn):
                            ivotes[cfn] += 1
                        break
            if ivotes:
                top_fn, top_cnt = ivotes.most_common(1)[0]
                if len(ivotes) == 1 and (top_cnt >= 2 or ref_fn_len < 0x180):
                    tgt_fn = top_fn
                elif top_cnt >= 3 and (len(ivotes) == 1 or top_cnt >= 2 * ivotes.most_common(2)[1][1]):
                    tgt_fn = top_fn

    # 6. Short strict prologue fallback (16B) only with function-length sanity check
    if tgt_fn is None:
        fpat, fmask, _ = build_window_pattern(ref_pe, ref_fn, 0, 16)
        if fpat and fmask.count(0xFF) >= 12:
            fhits = find_masked_matches(tgt_pe.text_bytes, tgt_pe.text_va, fpat, fmask,
                                        valid_starts=tgt_pe.insn_sizes, center_off=0, max_hits=8)
            if len(fhits) == 1 and _len_ok(fhits[0]):
                tgt_fn = fhits[0]

    if caller_depth >= 1:
        _FUNC_MATCH_CACHE[ckey] = tgt_fn
    return tgt_fn


def _insn_sem_sig(ins, pe: PEImage, include_const: bool = True):
    """Register-invariant semantic signature of one instruction: (mnemonic, op_shape, key_const)."""
    op_shapes = []
    for op in ins.operands:
        if op.type == X86_OP_MEM:
            d = op.mem.disp & 0xFFFFFFFF
            op_shapes.append((X86_OP_MEM, op.mem.base != 0, op.mem.index != 0, op.mem.scale, pe.is_in_image(d)))
        else:
            op_shapes.append((op.type,))
    kconst = None
    if include_const and ins.mnemonic not in BRANCH_MNEMS:
        for op in ins.operands:
            if op.type == X86_OP_IMM:
                v = op.imm & 0xFFFFFFFF
                if not pe.is_in_image(v) and v <= 0x2000:
                    kconst = ("imm", v)
                    break
            elif op.type == X86_OP_MEM and op.mem.base != 0:
                d = op.mem.disp & 0xFFFFFFFF
                if d < 0x80:
                    kconst = ("disp_lo", d)
    return (ins.mnemonic, tuple(op_shapes), kconst)


def _decode_func_insns(pe: PEImage, fn_va: int, fn_end_va: int):
    out = []
    idx = bisect.bisect_left(pe.insn_sorted, fn_va)
    n = len(pe.insn_sorted)
    while idx < n and pe.insn_sorted[idx] < fn_end_va:
        va = pe.insn_sorted[idx]
        ins = pe.decode_one(va)
        if ins:
            out.append(ins)
        idx += 1
    return out


def _search_in_func_semantic(ref_pe: PEImage, tgt_pe: PEImage, ref_va: int,
                             ref_fn: int, ref_fn_end: int, tgt_fn: int, tgt_fn_end: int):
    """Stage 2g: Register-agnostic semantic instruction sequence matcher inside locked tgt_fn."""
    r_insns = _decode_func_insns(ref_pe, ref_fn, ref_fn_end)
    t_insns = _decode_func_insns(tgt_pe, tgt_fn, tgt_fn_end)
    if not r_insns or not t_insns:
        return None, None, None

    r_pos = -1
    for i, ins in enumerate(r_insns):
        if ins.address == ref_va:
            r_pos = i
            break
    if r_pos == -1:
        return None, None, None

    for inc_const in (True, False):
        r_sigs = [_insn_sem_sig(x, ref_pe, include_const=inc_const) for x in r_insns]
        t_sigs = [_insn_sem_sig(x, tgt_pe, include_const=inc_const) for x in t_insns]
        for pre_n, post_n in [(3, 3), (2, 3), (3, 2), (2, 2), (1, 3), (3, 1), (1, 2), (2, 1), (0, 3), (3, 0)]:
            s = max(0, r_pos - pre_n)
            e = min(len(r_sigs), r_pos + post_n + 1)
            wlen = e - s
            if wlen < 3:
                continue
            pat_sigs = r_sigs[s:e]
            rel_idx = r_pos - s
            t_hits = []
            for j in range(0, len(t_sigs) - wlen + 1):
                if t_sigs[j : j + wlen] == pat_sigs:
                    t_hits.append(t_insns[j + rel_idx].address)
            if len(t_hits) == 1:
                return t_hits[0], "stage2_sem_seq", {"tgt_fn": hex(tgt_fn), "wlen": wlen, "const": inc_const}
            if 2 <= len(t_hits) <= 8:
                r_hits = []
                for j in range(0, len(r_sigs) - wlen + 1):
                    if r_sigs[j : j + wlen] == pat_sigs:
                        r_hits.append(r_insns[j + rel_idx].address)
                if len(r_hits) == len(t_hits) and ref_va in r_hits:
                    rank = r_hits.index(ref_va)
                    return t_hits[rank], "stage2_sem_seq_rank", {"tgt_fn": hex(tgt_fn), "rank": rank, "total": len(t_hits)}

    # Special fallback 1: single unique instruction with exact non-zero immediate >= 16 inside tgt_fn
    r_ins = r_insns[r_pos]
    r_sig_strict = _insn_sem_sig(r_ins, ref_pe, include_const=True)
    if r_sig_strict[2] is not None and r_sig_strict[2][0] == "imm" and r_sig_strict[2][1] >= 16:
        t_cands = [ins.address for ins in t_insns if _insn_sem_sig(ins, tgt_pe, include_const=True) == r_sig_strict]
        r_cands = [ins.address for ins in r_insns if _insn_sem_sig(ins, ref_pe, include_const=True) == r_sig_strict]
        if len(t_cands) == 1 and len(r_cands) == 1:
            return t_cands[0], "stage2_sem_uniq_imm", {"tgt_fn": hex(tgt_fn), "imm": hex(r_sig_strict[2][1])}
        if 2 <= len(t_cands) <= 6 and len(t_cands) == len(r_cands) and ref_va in r_cands:
            rank = r_cands.index(ref_va)
            return t_cands[rank], "stage2_sem_imm_rank", {"tgt_fn": hex(tgt_fn), "rank": rank, "total": len(t_cands)}

    # Special fallback 2 (Stage 2h): table-indexed load `mov reg, [idx*4 + abs32]` or `lea reg, [reg + abs32]` inside tgt_fn
    if (r_ins.mnemonic in ("mov", "lea") and len(r_ins.operands) == 2
            and r_ins.operands[0].type == X86_OP_REG and r_ins.operands[1].type == X86_OP_MEM
            and ref_pe.is_in_image(r_ins.operands[1].mem.disp & 0xFFFFFFFF)
            and ((r_ins.mnemonic == "mov" and r_ins.operands[1].mem.base == 0 and r_ins.operands[1].mem.index != 0 and r_ins.operands[1].mem.scale == 4)
                 or (r_ins.mnemonic == "lea" and r_ins.operands[1].mem.base != 0 and r_ins.operands[1].mem.index == 0))):
        r_m = r_ins.mnemonic
        def _is_tbl_op(ins, pe):
            if ins.mnemonic != r_m or len(ins.operands) != 2:
                return False
            if ins.operands[0].type != X86_OP_REG or ins.operands[1].type != X86_OP_MEM:
                return False
            if not pe.is_in_image(ins.operands[1].mem.disp & 0xFFFFFFFF):
                return False
            if r_m == "mov":
                return ins.operands[1].mem.base == 0 and ins.operands[1].mem.index != 0 and ins.operands[1].mem.scale == 4
            return ins.operands[1].mem.base != 0 and ins.operands[1].mem.index == 0
        r_tbl = [ins.address for ins in r_insns if _is_tbl_op(ins, ref_pe)]
        t_tbl = [ins.address for ins in t_insns if _is_tbl_op(ins, tgt_pe)]
        if len(r_tbl) == len(t_tbl) and ref_va in r_tbl:
            rank = r_tbl.index(ref_va)
            return t_tbl[rank], "stage2_sem_tbl4_load", {"tgt_fn": hex(tgt_fn), "rank": rank, "total": len(t_tbl)}

    # Special fallback 3 (Stage 2h): conditional branch `jbe` or inverted `ja` guarding table-indexed load
    if r_ins.mnemonic == "jbe" and r_pos + 3 < len(r_insns):
        if (r_insns[r_pos + 1].mnemonic == "mov" and r_insns[r_pos + 2].mnemonic == "jmp"
                and r_insns[r_pos + 3].mnemonic == "mov"
                and len(r_insns[r_pos + 3].operands) == 2
                and r_insns[r_pos + 3].operands[1].type == X86_OP_MEM
                and r_insns[r_pos + 3].operands[1].mem.scale == 4):
            def _find_jbe_or_ja_tbl_guard(insns, pe):
                res = []
                for k in range(len(insns)):
                    # Form A (TW): jbe +7; mov reg, empty; jmp +7; mov reg, [idx*4 + tbl]
                    if k + 3 < len(insns):
                        a, b, c, d = insns[k], insns[k + 1], insns[k + 2], insns[k + 3]
                        if (a.mnemonic == "jbe" and b.mnemonic == "mov" and c.mnemonic == "jmp"
                                and d.mnemonic == "mov" and len(d.operands) == 2
                                and d.operands[1].type == X86_OP_MEM and d.operands[1].mem.scale == 4
                                and pe.is_in_image(d.operands[1].mem.disp & 0xFFFFFFFF)):
                            res.append(a.address)
                            continue
                    # Form B (EN): mov reg, empty; ja +7; mov reg, [idx*4 + tbl]
                    if k >= 1 and k + 1 < len(insns):
                        p, a, d = insns[k - 1], insns[k], insns[k + 1]
                        if (p.mnemonic == "mov" and a.mnemonic == "ja"
                                and d.mnemonic == "mov" and len(d.operands) == 2
                                and d.operands[1].type == X86_OP_MEM and d.operands[1].mem.scale == 4
                                and pe.is_in_image(d.operands[1].mem.disp & 0xFFFFFFFF)):
                            res.append(a.address)
                return res
            r_g = _find_jbe_or_ja_tbl_guard(r_insns, ref_pe)
            t_g = _find_jbe_or_ja_tbl_guard(t_insns, tgt_pe)
            if len(r_g) == len(t_g) and ref_va in r_g:
                rank = r_g.index(ref_va)
                return t_g[rank], "stage2_sem_jbe_guard", {"tgt_fn": hex(tgt_fn), "rank": rank, "total": len(t_g)}

    return None, None, None


def _search_in_func_windows(ref_pe: PEImage, tgt_pe: PEImage, ref_va: int,
                            ref_reg_s: int, ref_reg_e: int, reg_s: int, reg_e: int,
                            tgt_fn: int, windows, relax_disp: bool = False,
                            relax_imm: bool = False, relax_stack8: bool = False,
                            tag_prefix: str = "stage2_in_func"):
    for stop_ret in (True, False):
        for pre, post in windows:
            pat, mask, coff = build_window_pattern(
                ref_pe, ref_va, pre, post, stop_at_ret=stop_ret,
                relax_disp=relax_disp, relax_imm=relax_imm, relax_stack8=relax_stack8,
            )
            min_ff = 6 if (relax_disp or relax_imm or relax_stack8) else 1
            if not pat or mask.count(0xFF) < min_ff:
                continue
            hits = find_masked_matches(tgt_pe.text_bytes, tgt_pe.text_va, pat, mask,
                                       valid_starts=tgt_pe.insn_sizes, center_off=coff,
                                       region_start=reg_s, region_end=reg_e, max_hits=16)
            if len(hits) == 1:
                return hits[0], tag_prefix, {"tgt_fn": hex(tgt_fn), "pre": pre, "post": post}
            if 2 <= len(hits) <= 12:
                ref_hits = find_masked_matches(ref_pe.text_bytes, ref_pe.text_va, pat, mask,
                                               valid_starts=ref_pe.insn_sizes, center_off=coff,
                                               region_start=ref_reg_s, region_end=ref_reg_e, max_hits=16)
                if len(ref_hits) == len(hits) and ref_va in ref_hits:
                    rank = ref_hits.index(ref_va)
                    return hits[rank], f"{tag_prefix}_rank", {"tgt_fn": hex(tgt_fn), "rank": rank, "total": len(hits)}
    return None, None, None


def _match_text_core(ref_pe: PEImage, tgt_pe: PEImage, ref_va: int,
                     caller_depth: int = 2, allow_global_rank: bool = False):
    """Core matcher assuming ref_va is an instruction start."""
    ref_fn = ref_pe.enclosing_func(ref_va)

    def _global_hit_consistent(hit_va: int, strict_fn: bool = False) -> bool:
        if not strict_fn and abs(hit_va - ref_va) <= 0x6000:
            return True
        known_tfn = _find_enclosing_target_func(ref_pe, tgt_pe, ref_fn, caller_depth=min(caller_depth, 1))
        if known_tfn is not None and tgt_pe.enclosing_func(hit_va) != known_tfn:
            return False
        return True

    # Stage 1: Forward normalized AOB (36B) — require >=16B and >=10 unmasked bytes to avoid short tail collisions
    pat, mask, coff = build_window_pattern(ref_pe, ref_va, 0, 36)
    if pat and len(pat) >= 16 and mask.count(0xFF) >= 10:
        hits = find_masked_matches(tgt_pe.text_bytes, tgt_pe.text_va, pat, mask,
                                   valid_starts=tgt_pe.insn_sizes, center_off=coff, max_hits=16)
        if len(hits) == 1 and _global_hit_consistent(hits[0], strict_fn=False):
            return hits[0], "stage1", {"pat_len": len(pat)}

    # Stage 2a: Context window expansion (pre + post)
    for pre, post in [(16, 36), (32, 36), (48, 48), (64, 48), (80, 32), (16, 20), (24, 16), (0, 20), (12, 12), (24, 0), (16, 0)]:
        pat, mask, coff = build_window_pattern(ref_pe, ref_va, pre, post)
        if not pat:
            continue
        hits = find_masked_matches(tgt_pe.text_bytes, tgt_pe.text_va, pat, mask,
                                   valid_starts=tgt_pe.insn_sizes, center_off=coff, max_hits=16)
        if len(hits) == 1 and _global_hit_consistent(hits[0], strict_fn=(len(pat) < 40)):
            return hits[0], "stage2_window", {"pre": pre, "post": post, "pat_len": len(pat)}

    # Stage 2b: Enclosing function anchor + in-function local match (strict -> disp32-relaxed -> imm-relaxed -> semantic)
    ref_fn_next = ref_pe.next_func(ref_fn)
    ref_fn_len = min(ref_fn_next - ref_fn, 0x4000)
    tgt_fn = _find_enclosing_target_func(ref_pe, tgt_pe, ref_fn, caller_depth=caller_depth)

    if tgt_fn is not None:
        if ref_va == ref_fn:
            return tgt_fn, "stage2_func_entry", {"ref_fn": hex(ref_fn)}
        reg_s = tgt_fn - tgt_pe.text_va
        tgt_fn_next = tgt_pe.next_func(tgt_fn)
        min_span = max((ref_va - ref_fn) + 0x280, ref_fn_len + 0x180, 0x380)
        if tgt_fn < tgt_fn_next <= tgt_fn + max(ref_fn_len * 2, 0x500) and (tgt_fn_next - tgt_fn) >= (ref_va - ref_fn) + 0x10:
            reg_e = tgt_fn_next - tgt_pe.text_va
        else:
            reg_e = min(len(tgt_pe.text_bytes), reg_s + min_span)

        ref_reg_s = ref_fn - ref_pe.text_va
        ref_reg_e = min(len(ref_pe.text_bytes), ref_fn_next - ref_pe.text_va)

        strict_long_wins = [(16, 20), (32, 20), (48, 20), (64, 16), (8, 20), (4, 16), (0, 16)]
        cand, meth, info = _search_in_func_windows(ref_pe, tgt_pe, ref_va, ref_reg_s, ref_reg_e, reg_s, reg_e, tgt_fn, strict_long_wins, tag_prefix="stage2_in_func")
        if cand is not None:
            return cand, meth, info

        relax_wins = [(16, 24), (32, 24), (48, 24), (64, 20), (8, 20), (0, 20), (12, 12)]
        cand, meth, info = _search_in_func_windows(ref_pe, tgt_pe, ref_va, ref_reg_s, ref_reg_e, reg_s, reg_e, tgt_fn, relax_wins, relax_disp=True, tag_prefix="stage2_in_func_disp")
        if cand is not None:
            return cand, meth, info

        cand, meth, info = _search_in_func_windows(ref_pe, tgt_pe, ref_va, ref_reg_s, ref_reg_e, reg_s, reg_e, tgt_fn, relax_wins, relax_disp=True, relax_imm=True, tag_prefix="stage2_in_func_imm")
        if cand is not None:
            return cand, meth, info

        cand, meth, info = _search_in_func_windows(ref_pe, tgt_pe, ref_va, ref_reg_s, ref_reg_e, reg_s, reg_e, tgt_fn, relax_wins, relax_disp=True, relax_imm=True, relax_stack8=True, tag_prefix="stage2_in_func_stk")
        if cand is not None:
            return cand, meth, info

        # Stage 2g (register-agnostic semantic) BEFORE pure-backward (post=0) windows so sibling UP/DOWN blocks
        # with identical pre-context (e.g. va_snsel_inline[2] vs [3]) are separated by their post-context!
        cand, meth, info = _search_in_func_semantic(ref_pe, tgt_pe, ref_va, ref_fn, ref_fn_next, tgt_fn, tgt_pe.text_va + reg_e)
        if cand is not None:
            return cand, meth, info

        # Short / pure-backward strict fallback (for tiny 8B stubs like va_dof_build_lut_jmp)
        strict_short_wins = [(24, 0), (16, 0), (8, 8), (0, 12), (8, 0)]
        cand, meth, info = _search_in_func_windows(ref_pe, tgt_pe, ref_va, ref_reg_s, ref_reg_e, reg_s, reg_e, tgt_fn, strict_short_wins, tag_prefix="stage2_in_func")
        if cand is not None:
            return cand, meth, info
        cand, meth, info = _search_in_func_windows(ref_pe, tgt_pe, ref_va, ref_reg_s, ref_reg_e, reg_s, reg_e, tgt_fn, [(24, 0), (16, 0), (0, 12)], relax_disp=True, tag_prefix="stage2_in_func_disp")
        if cand is not None:
            return cand, meth, info

        # Stage 2d: Post-instruction & pre-instruction anchor fallback inside locked tgt_fn
        ref_ins = ref_pe.decode_one(ref_va)
        if ref_ins:
            next_va = ref_va + ref_ins.size
            if ref_pe.is_insn_start(next_va):
                for rdisp, rimm in [(False, False), (True, False), (True, True)]:
                    for post in (28, 20, 14):
                        npat, nmask, _ = build_window_pattern(ref_pe, next_va, 0, post, stop_at_ret=False, relax_disp=rdisp, relax_imm=rimm)
                        if not npat or nmask.count(0xFF) < 6:
                            continue
                        nhits = find_masked_matches(tgt_pe.text_bytes, tgt_pe.text_va, npat, nmask,
                                                    valid_starts=tgt_pe.insn_sizes, center_off=0,
                                                    region_start=reg_s, region_end=reg_e, max_hits=8)
                        if len(nhits) == 1:
                            tgt_next = nhits[0]
                            idx_n = bisect.bisect_left(tgt_pe.insn_sorted, tgt_next)
                            if idx_n > 0:
                                prev_va = tgt_pe.insn_sorted[idx_n - 1]
                                if prev_va + tgt_pe.insn_sizes[prev_va] == tgt_next:
                                    p_ins = tgt_pe.decode_one(prev_va)
                                    if _insn_shape_matches(ref_ins, p_ins):
                                        return prev_va, "stage2_post_anchor", {"tgt_fn": hex(tgt_fn), "tgt_next": hex(tgt_next)}

            # Pre-instruction anchor fallback: match preceding instruction and step forward 1 instruction
            idx_r = bisect.bisect_left(ref_pe.insn_sorted, ref_va)
            if idx_r > 0:
                rprev_va = ref_pe.insn_sorted[idx_r - 1]
                if rprev_va >= ref_fn and rprev_va + ref_pe.insn_sizes[rprev_va] == ref_va:
                    for rdisp, rimm in [(False, False), (True, False), (True, True)]:
                        for pre in (28, 20, 14):
                            ppat, pmask, pcoff = build_window_pattern(ref_pe, rprev_va, pre, 0, stop_at_ret=False, relax_disp=rdisp, relax_imm=rimm)
                            if not ppat or pmask.count(0xFF) < 6:
                                continue
                            phits = find_masked_matches(tgt_pe.text_bytes, tgt_pe.text_va, ppat, pmask,
                                                        valid_starts=tgt_pe.insn_sizes, center_off=pcoff,
                                                        region_start=reg_s, region_end=reg_e, max_hits=8)
                            if len(phits) == 1:
                                tprev_va = phits[0]
                                t_next = tprev_va + tgt_pe.insn_sizes[tprev_va]
                                if tgt_pe.is_insn_start(t_next):
                                    n_ins = tgt_pe.decode_one(t_next)
                                    if _insn_shape_matches(ref_ins, n_ins):
                                        return t_next, "stage2_pre_anchor", {"tgt_fn": hex(tgt_fn), "tgt_prev": hex(tprev_va)}

    # Stage 2c: Direct caller / imm32-ref / vtable consensus voting on ref_va itself
    if caller_depth > 0:
        cand, method, info = _match_via_callers_or_imm(ref_pe, tgt_pe, ref_va, caller_depth=caller_depth - 1)
        if cand is not None:
            return cand, method, info
        if ref_va == ref_fn:
            cand, method, info = _match_via_vtable_neighbors(ref_pe, tgt_pe, ref_va)
            if cand is not None:
                return cand, method, info

    # Stage 2f: Global disp32-relaxed long context window (require >= 20 unmasked opcode/ModRM bytes;
    # also catches outlined helpers like EN 0x528960 for va_voice_limits[7] via unique or same-rank match)
    for pre, post in [(32, 48), (48, 48), (64, 48), (0, 64), (16, 48), (48, 16), (32, 32), (30, 16), (24, 16), (20, 16)]:
        pat, mask, coff = build_window_pattern(ref_pe, ref_va, pre, post, relax_disp=True)
        if not pat or mask.count(0xFF) < 20:
            continue
        hits = find_masked_matches(tgt_pe.text_bytes, tgt_pe.text_va, pat, mask,
                                   valid_starts=tgt_pe.insn_sizes, center_off=coff, max_hits=16)
        if len(hits) == 1 and _global_hit_consistent(hits[0], strict_fn=False):
            return hits[0], "stage2_global_disp", {"pre": pre, "post": post, "pat_len": len(pat)}
        if 2 <= len(hits) <= 4:
            ref_hits = find_masked_matches(ref_pe.text_bytes, ref_pe.text_va, pat, mask,
                                           valid_starts=ref_pe.insn_sizes, center_off=coff, max_hits=16)
            if len(ref_hits) == len(hits) and ref_va in ref_hits:
                cand = hits[ref_hits.index(ref_va)]
                if _global_hit_consistent(cand, strict_fn=False):
                    return cand, "stage2_global_disp_rank", {"rank": ref_hits.index(ref_va), "total": len(hits)}

    # Stage 2e: Global rank matching for duplicate identical funclets (e.g. EH unwind copies in Stage 4)
    if allow_global_rank:
        for pre, post in [(32, 32), (24, 24), (16, 24), (16, 16), (8, 20)]:
            pat, mask, coff = build_window_pattern(ref_pe, ref_va, pre, post, stop_at_ret=False)
            if not pat or len(pat) < 12:
                continue
            ref_hits = find_masked_matches(ref_pe.text_bytes, ref_pe.text_va, pat, mask,
                                           valid_starts=ref_pe.insn_sizes, center_off=coff, max_hits=12)
            if 2 <= len(ref_hits) <= 8 and ref_va in ref_hits:
                tgt_hits = find_masked_matches(tgt_pe.text_bytes, tgt_pe.text_va, pat, mask,
                                               valid_starts=tgt_pe.insn_sizes, center_off=coff, max_hits=12)
                if len(tgt_hits) == len(ref_hits):
                    rank = ref_hits.index(ref_va)
                    return tgt_hits[rank], "stage2_global_rank", {"rank": rank, "total": len(ref_hits)}

    return None, "needs_manual", {"ref_fn": hex(ref_fn), "tgt_fn": hex(tgt_fn) if tgt_fn else None}


def _match_via_callers_or_imm(ref_pe: PEImage, tgt_pe: PEImage, ref_va: int,
                              max_samples: int = 16, caller_depth: int = 1):
    """Resolve a function/stub VA by matching its callers (call/jmp rel32) or imm32 push/mov refs."""
    votes = []

    # 1. Direct call / jmp callers
    caller_sites = ref_pe.callers.get(ref_va, [])
    if caller_sites:
        if len(caller_sites) > max_samples:
            step = len(caller_sites) / max_samples
            sampled = [caller_sites[int(i * step)] for i in range(max_samples)]
        else:
            sampled = caller_sites
        for cva in sampled:
            t_cva, _, _ = _match_text_core(ref_pe, tgt_pe, cva, caller_depth=caller_depth)
            if t_cva is None:
                continue
            # Guard against boilerplate `mov ecx, edi; call` collisions in unrelated functions
            if abs(t_cva - cva) > 0x6000:
                c_pfn = ref_pe.enclosing_func(cva)
                t_pfn = tgt_pe.enclosing_func(t_cva)
                # Confirm parent function prologue/length is compatible
                rplen = ref_pe.next_func(c_pfn) - c_pfn
                tplen = tgt_pe.next_func(t_pfn) - t_pfn
                if not ((rplen * 0.4 - 64) <= tplen <= (rplen * 2.5 + 128)):
                    continue
                # Also reject if parent has a unique match via parent_call_seq to a DIFFERENT function
                known_pfn = _match_via_parent_call_seq(ref_pe, tgt_pe, c_pfn)
                if known_pfn is not None and known_pfn != t_pfn:
                    continue
            t_ins = tgt_pe.decode_one(t_cva)
            if t_ins and t_ins.mnemonic in ("call", "jmp") and t_ins.operands and t_ins.operands[0].type == X86_OP_IMM:
                tgt = t_ins.operands[0].imm & 0xFFFFFFFF
                if tgt_pe.is_in_text(tgt):
                    votes.append(tgt)
        if votes:
            ctr = Counter(votes)
            if len(ctr) == 1:
                val, cnt = ctr.most_common(1)[0]
                return val, "stage2_caller_vote", {"callers": len(caller_sites), "votes": cnt}

    # 2. Direct imm32 references in .text (e.g. SEH handler push 0x6Cxxxx, callbacks)
    needle = struct.pack("<I", ref_va)
    imm_sites = []
    pos = 0
    while True:
        idx = ref_pe.text_bytes.find(needle, pos)
        if idx == -1:
            break
        ins_va = ref_pe.enclosing_insn(ref_pe.text_va + idx)
        if ins_va is not None:
            ins = ref_pe.decode_one(ins_va)
            if ins:
                for op_idx, op in enumerate(ins.operands):
                    if op.type == X86_OP_IMM and (op.imm & 0xFFFFFFFF) == ref_va:
                        imm_sites.append((ins_va, op_idx))
                        break
        pos = idx + 1

    if imm_sites:
        imm_votes = []
        for ins_va, op_idx in imm_sites[:max_samples]:
            t_iva, _, _ = _match_text_core(ref_pe, tgt_pe, ins_va, caller_depth=caller_depth)
            if t_iva is None:
                continue
            t_ins = tgt_pe.decode_one(t_iva)
            if t_ins and op_idx < len(t_ins.operands) and t_ins.operands[op_idx].type == X86_OP_IMM:
                cand = t_ins.operands[op_idx].imm & 0xFFFFFFFF
                if tgt_pe.is_in_text(cand):
                    imm_votes.append(cand)
        if imm_votes:
            ctr = Counter(imm_votes)
            if len(ctr) == 1:
                val, cnt = ctr.most_common(1)[0]
                return val, "stage2_imm_ref_vote", {"imm_refs": len(imm_sites), "votes": cnt}

    return None, "no_caller_match", {}


def match_text_va(ref_pe: PEImage, tgt_pe: PEImage, ref_va: int, allow_global_rank: bool = False):
    """Match a .text VA (either instruction start or mid-instruction operand offset)."""
    if ref_pe.is_insn_start(ref_va):
        return _match_text_core(ref_pe, tgt_pe, ref_va, caller_depth=2, allow_global_rank=allow_global_rank)

    # Mid-instruction VA (e.g. va_fx_dt_disp32 pointing to operand bytes inside an instruction)
    enc = ref_pe.enclosing_insn(ref_va)
    if enc is not None:
        intra_off = ref_va - enc
        tgt_enc, method, info = _match_text_core(ref_pe, tgt_pe, enc, caller_depth=2, allow_global_rank=allow_global_rank)
        if tgt_enc is not None:
            info = dict(info)
            info["mid_insn_enc"] = hex(enc)
            info["intra_off"] = intra_off
            return tgt_enc + intra_off, f"{method}+mid_off", info
        return None, "needs_manual", {"mid_insn_enc": hex(enc), "intra_off": intra_off}

    return None, "needs_manual", {"not_in_code_index": True}


# =============================================================================
# 5. Stage 3a & 3b: IAT + .rdata + .data Matcher
# =============================================================================

def extract_abs32_from_insn(ins, pe: PEImage, want_op_idx: int, want_op_type: int):
    if want_op_idx < len(ins.operands):
        op = ins.operands[want_op_idx]
        if op.type == want_op_type:
            if op.type == X86_OP_MEM:
                v = op.mem.disp & 0xFFFFFFFF
                if pe.is_in_image(v):
                    return v
            elif op.type == X86_OP_IMM:
                v = op.imm & 0xFFFFFFFF
                if pe.is_in_image(v):
                    return v
    return None


def match_data_via_xrefs(ref_pe: PEImage, tgt_pe: PEImage, ref_va: int, max_refs: int = 24):
    needle = struct.pack("<I", ref_va)
    tbytes = ref_pe.text_bytes
    tva = ref_pe.text_va
    ref_sites = []
    pos = 0
    while True:
        idx = tbytes.find(needle, pos)
        if idx == -1:
            break
        byte_va = tva + idx
        ins_va = ref_pe.enclosing_insn(byte_va)
        if ins_va is not None:
            ins = ref_pe.decode_one(ins_va)
            if ins:
                for op_idx, op in enumerate(ins.operands):
                    v = None
                    if op.type == X86_OP_MEM and (op.mem.disp & 0xFFFFFFFF) == ref_va:
                        v = ref_va
                    elif op.type == X86_OP_IMM and (op.imm & 0xFFFFFFFF) == ref_va:
                        v = ref_va
                    if v is not None:
                        ref_sites.append((ins_va, op_idx, op.type))
                        break
        pos = idx + 1

    if not ref_sites:
        return None, "no_direct_xrefs", {"ref_count": 0}

    if len(ref_sites) > max_refs:
        step = len(ref_sites) / max_refs
        sampled = [ref_sites[int(i * step)] for i in range(max_refs)]
    else:
        sampled = ref_sites

    verified_votes = []
    hi_votes = []
    all_votes = []
    for ins_va, op_idx, op_type in sampled:
        tgt_ins_va, m, _ = match_text_va(ref_pe, tgt_pe, ins_va)
        if tgt_ins_va is None:
            continue
        tgt_ins = tgt_pe.decode_one(tgt_ins_va)
        if not tgt_ins:
            continue
        cand = extract_abs32_from_insn(tgt_ins, tgt_pe, op_idx, op_type)
        if cand is not None:
            all_votes.append(cand)
            if m in ("stage1", "stage2_window"):
                hi_votes.append(cand)
            # Verify enclosing function prologue similarity (filters out boilerplate tail collisions)
            r_fn = ref_pe.enclosing_func(ins_va)
            t_fn = tgt_pe.enclosing_func(tgt_ins_va)
            r_p, r_m, _ = build_window_pattern(ref_pe, r_fn, 0, 12)
            t_b = tgt_pe.read_bytes(t_fn, len(r_p)) if r_p else b""
            if r_p and len(t_b) == len(r_p) and all((r_m[i] == 0 or r_p[i] == t_b[i]) for i in range(len(r_p))):
                verified_votes.append(cand)

    votes = verified_votes if verified_votes else (hi_votes if hi_votes else all_votes)
    if not votes:
        return None, "needs_manual", {"ref_count": len(ref_sites), "matched_refs": 0}

    ctr = Counter(votes)
    if len(ctr) == 1:
        val, cnt = ctr.most_common(1)[0]
        return val, "stage3a", {"ref_count": len(ref_sites), "votes": cnt, "consensus": "100%"}
    return None, "needs_manual_conflict", {
        "ref_count": len(ref_sites),
        "votes": {hex(k): v for k, v in ctr.most_common()},
    }


def apply_data_rule(rule: dict, ref_pe: PEImage, tgt_pe: PEImage, resolved: dict):
    kind = rule["kind"]
    if kind == "linkdata_paths_table":
        tail_s = rule["tail_string"].encode("ascii") + b"\x00"
        head_pfx = rule["head_prefix"]
        rva, _, rbytes = tgt_pe.sections[".rdata"]
        idx = rbytes.find(tail_s)
        if idx == -1:
            return None, "rule_failed_no_tail_str"
        tail_str_va = rva + idx
        dva, _, dbytes = tgt_pe.sections[".data"]
        pidx = dbytes.find(struct.pack("<I", tail_str_va))
        if pidx == -1:
            return None, "rule_failed_no_tail_ptr"
        cur_off = pidx
        count = 1
        while cur_off >= 4:
            prev_ptr = struct.unpack_from("<I", dbytes, cur_off - 4)[0]
            if not (rva <= prev_ptr < rva + len(rbytes)):
                break
            s = tgt_pe.read_cstr(prev_ptr, 128)
            if not s or "/" not in s or not all(32 <= ord(c) < 127 for c in s):
                break
            cur_off -= 4
            count += 1
        tbl_va = dva + cur_off
        first_str = tgt_pe.read_cstr(struct.unpack_from("<I", dbytes, cur_off)[0], 64)
        if not first_str.startswith(head_pfx):
            return None, f"rule_failed_bad_head:{first_str}"
        return tbl_va, f"stage3b_linkdata_paths(count={count},first={first_str})"

    if kind == "vtable_slot_by_target":
        tgt_fn_va = resolved.get(rule["target_slot"])
        if not tgt_fn_va:
            return None, "rule_failed_missing_target_slot"
        rva, _, rbytes = tgt_pe.sections[".rdata"]
        needle = struct.pack("<I", tgt_fn_va)
        hits = []
        pos = 0
        while True:
            idx = rbytes.find(needle, pos)
            if idx == -1:
                break
            if (idx & 3) == 0:
                slot_va = rva + idx
                if rule.get("verify_prev_in_text"):
                    prev_v = tgt_pe.read_u32(slot_va - 4)
                    if prev_v and tgt_pe.is_in_text(prev_v):
                        hits.append(slot_va)
                else:
                    hits.append(slot_va)
            pos = idx + 1
        if len(hits) == 1:
            return hits[0], "stage3b_vtable_slot"
        return None, f"rule_failed_vtable_hits={len(hits)}"

    if kind == "offset_from_slot":
        anchor_slot = rule.get("anchor_slot")
        anchor_va = resolved.get(anchor_slot)
        if not anchor_va and "ref_anchor_va" in rule:
            ref_anc = int(rule["ref_anchor_va"], 16)
            anchor_va, _, _ = match_data_via_xrefs(ref_pe, tgt_pe, ref_anc)
        if not anchor_va:
            return None, "rule_failed_missing_anchor"
        cand = anchor_va + int(rule["offset"])
        if "verify_u32" in rule:
            actual = tgt_pe.read_u32(cand)
            if actual != rule["verify_u32"]:
                return None, f"rule_failed_verify_u32:{actual}!={rule['verify_u32']}"
        if "verify_next_u32" in rule:
            actual = tgt_pe.read_u32(cand + 4)
            if actual != rule["verify_next_u32"]:
                return None, f"rule_failed_verify_next_u32:{actual}!={rule['verify_next_u32']}"
        if "verify_hex" in rule:
            want = bytes.fromhex(rule["verify_hex"])
            actual = tgt_pe.read_bytes(cand, len(want))
            if actual != want:
                return None, f"rule_failed_verify_hex:{actual.hex()}!={want.hex()}"
        return cand, "stage3b_offset_from_slot"

    if kind == "ptr_array_element":
        tbl_va = resolved.get(rule["table_slot"])
        if not tbl_va:
            return None, "rule_failed_missing_table_slot"
        idx = int(rule["index"])
        cand = tgt_pe.read_u32(tbl_va + idx * 4)
        if not cand or not tgt_pe.is_in_image(cand):
            return None, f"rule_failed_bad_ptr_elem:{cand}"
        return cand, "stage3b_ptr_array_element"

    if kind == "insn_mem_disp_plus_offset":
        anc_va = resolved.get(rule["anchor_slot"])
        if not anc_va:
            return None, "rule_failed_missing_anchor_slot"
        mnem = rule["mnemonic"]
        nth = int(rule.get("nth", 0))
        max_b = int(rule.get("max_bytes", 160))
        off = int(rule.get("offset", 0))
        found = []
        for ins in tgt_pe.decode_seq(anc_va, max_bytes=max_b, stop_at_ret=False):
            if ins.mnemonic == mnem:
                for op in ins.operands:
                    if op.type == X86_OP_MEM:
                        d = op.mem.disp & 0xFFFFFFFF
                        if tgt_pe.is_in_image(d):
                            found.append(d)
                            break
        if nth >= len(found):
            return None, f"rule_failed_insn_disp_count:{len(found)}<={nth}"
        cand = found[nth] + off
        if "verify_hex" in rule:
            want = bytes.fromhex(rule["verify_hex"])
            actual = tgt_pe.read_bytes(cand, len(want))
            if actual != want:
                return None, f"rule_failed_verify_hex:{actual.hex()}!={want.hex()}"
        return cand, "stage3b_insn_mem_disp"

    if kind == "ptr_table_by_head_string":
        head_s = rule["head_string"].encode("ascii") + b"\x00"
        rva, _, rbytes = tgt_pe.sections[".rdata"]
        idx = rbytes.find(head_s)
        if idx == -1:
            return None, "rule_failed_no_head_str"
        head_va = rva + idx
        dva, _, dbytes = tgt_pe.sections[".data"]
        needle = struct.pack("<I", head_va)
        hits = []
        pos = 0
        while True:
            pidx = dbytes.find(needle, pos)
            if pidx == -1:
                break
            if (pidx & 3) == 0:
                cand_va = dva + pidx
                if "second_string" in rule:
                    p2 = tgt_pe.read_u32(cand_va + 4)
                    if p2 and tgt_pe.read_cstr(p2, 64) == rule["second_string"]:
                        hits.append(cand_va)
                else:
                    hits.append(cand_va)
            pos = pidx + 1
        if len(hits) == 1:
            return hits[0], "stage3b_ptr_table"
        return None, f"rule_failed_ptr_table_hits={len(hits)}"

    if kind == "data_exact_bytes":
        sig = bytes.fromhex(rule["hex_bytes"])
        dva, _, dbytes = tgt_pe.sections[".data"]
        hits = []
        pos = 0
        while True:
            idx = dbytes.find(sig, pos)
            if idx == -1:
                break
            hits.append(dva + idx)
            pos = idx + 1
        if len(hits) == 1:
            return hits[0], "stage3b_data_exact"
        return None, f"rule_failed_data_exact_hits={len(hits)}"

    return None, f"rule_unknown_kind:{kind}"


def parse_aob_hex(aob_hex: str):
    s = aob_hex.replace(" ", "")
    assert len(s) % 2 == 0
    pat = bytearray()
    mask = bytearray()
    for i in range(0, len(s), 2):
        tok = s[i : i + 2]
        if tok == "??":
            pat.append(0)
            mask.append(0)
        else:
            pat.append(int(tok, 16))
            mask.append(0xFF)
    return bytes(pat), bytes(mask)


def apply_text_rule(rule: dict, ref_pe: PEImage, tgt_pe: PEImage, ref_va: int, resolved: dict = None):
    kind = rule["kind"]
    if kind == "call_return_in_func":
        # Return address immediately after the nth call to callee_slot inside ref_va's enclosing function
        callee_slot = rule["callee_slot"]
        callee_va = (resolved or {}).get(callee_slot)
        if not callee_va:
            return None, "rule_failed_missing_callee"
        ref_fn = ref_pe.enclosing_func(ref_va)
        tgt_fn = _find_enclosing_target_func(ref_pe, tgt_pe, ref_fn, caller_depth=2)
        if not tgt_fn:
            return None, "rule_failed_missing_caller_fn"
        tgt_fn_end = tgt_pe.next_func(tgt_fn)
        nth = int(rule.get("nth", 0))
        ret_vas = []
        for ins in _decode_func_insns(tgt_pe, tgt_fn, tgt_fn_end):
            if ins.mnemonic == "call" and ins.operands and ins.operands[0].type == X86_OP_IMM:
                if (ins.operands[0].imm & 0xFFFFFFFF) == callee_va:
                    ret_vas.append(ins.address + ins.size)
        if nth < len(ret_vas):
            return ret_vas[nth], "stage2_rule_call_ret"
        return None, f"rule_failed_call_ret_count={len(ret_vas)}"
    if kind == "dict_relocate_dicc":
        # Portable locator for RG_DictionaryTable_RelocateDICCAndCountBuckets:
        # In the dict loader function, find the call whose callee starts within 8B with `mov reg, [reg+8]; add reg, 0x10`
        # and zeroes [reg+0x54..]. Works identically on TW (esi, 4x24) and EN (ecx, 4x10).
        cands = []
        for fn_va in tgt_pe.func_starts:
            insns = tgt_pe.decode_seq(fn_va, 40, stop_at_ret=True)
            if len(insns) < 6:
                continue
            has_load8 = False
            has_add10 = False
            has_off54 = False
            for ins in insns[:12]:
                if ins.mnemonic == "mov" and len(ins.operands) == 2 and ins.operands[1].type == X86_OP_MEM and ins.operands[1].mem.disp == 8:
                    has_load8 = True
                elif ins.mnemonic == "add" and len(ins.operands) == 2 and ins.operands[1].type == X86_OP_IMM and ins.operands[1].imm == 0x10:
                    has_add10 = True
                elif any(op.type == X86_OP_MEM and op.mem.disp == 0x54 for op in ins.operands):
                    has_off54 = True
            if has_load8 and has_add10 and has_off54:
                cands.append(fn_va)
        if len(cands) == 1:
            return cands[0], "stage2_rule_dict_dicc"
        return None, f"rule_failed_dict_dicc_hits={len(cands)}"
    if kind == "bgm_ctor_init_40":
        # CSoundTest_ctor initializes [esi+0x4c] and [esi+0x50] to 0x28 (40):
        # TW uses `mov eax, 0x28; mov [esi+0x4c], eax; mov [esi+0x50], eax`,
        # while EN uses two direct stores `mov dword ptr [esi+0x4c], 0x28; mov dword ptr [esi+0x50], 0x28`.
        ref_fn = ref_pe.enclosing_func(ref_va)
        tgt_fn = _find_enclosing_target_func(ref_pe, tgt_pe, ref_fn, caller_depth=2)
        if not tgt_fn:
            return None, "rule_failed_missing_enclosing_fn"
        insns = _decode_func_insns(tgt_pe, tgt_fn, tgt_pe.next_func(tgt_fn))
        for k, ins in enumerate(insns):
            if ins.mnemonic != "mov" or len(ins.operands) != 2 or ins.operands[1].type != X86_OP_IMM:
                continue
            if (ins.operands[1].imm & 0xFFFFFFFF) != 0x28:
                continue
            # Form A (TW): mov reg, 0x28; mov [reg+0x4c], reg
            if (ins.operands[0].type == X86_OP_REG and k + 1 < len(insns)
                    and insns[k + 1].mnemonic == "mov" and len(insns[k + 1].operands) == 2
                    and insns[k + 1].operands[0].type == X86_OP_MEM
                    and insns[k + 1].operands[0].mem.disp == 0x4C):
                return ins.address, "stage2_rule_bgm_ctor_40"
            # Form B (EN): mov dword ptr [reg+0x4c], 0x28; mov dword ptr [reg+0x50], 0x28
            if (ins.operands[0].type == X86_OP_MEM and ins.operands[0].mem.disp == 0x4C
                    and k + 1 < len(insns) and insns[k + 1].mnemonic == "mov"
                    and len(insns[k + 1].operands) == 2
                    and insns[k + 1].operands[0].type == X86_OP_MEM
                    and insns[k + 1].operands[0].mem.disp == 0x50
                    and insns[k + 1].operands[1].type == X86_OP_IMM
                    and (insns[k + 1].operands[1].imm & 0xFFFFFFFF) == 0x28):
                return ins.address, "stage2_rule_bgm_ctor_40"
        return None, "rule_failed_bgm_ctor_40_not_found"
    if kind == "optional_in_func_pattern":
        # Locate a compiler-specific optimization/layout site inside ref_va's enclosing function;
        # if genuinely absent in target EXE (e.g. EN literal-3 loop or EN sprite loading header),
        # return 0 cleanly instead of failing or false-matching.
        ref_fn = ref_pe.enclosing_func(ref_va)
        tgt_fn = _find_enclosing_target_func(ref_pe, tgt_pe, ref_fn, caller_depth=2)
        if not tgt_fn:
            return None, "rule_failed_missing_enclosing_fn"
        tgt_fn_end = tgt_pe.next_func(tgt_fn)
        want_mnem = rule["mnemonic"]
        want_imm = rule.get("imm")
        want_disp = rule.get("disp")
        hits = []
        for ins in _decode_func_insns(tgt_pe, tgt_fn, tgt_fn_end):
            if ins.mnemonic != want_mnem:
                continue
            ok_imm = (want_imm is None) or any(op.type == X86_OP_IMM and (op.imm & 0xFFFFFFFF) == (want_imm & 0xFFFFFFFF) for op in ins.operands)
            ok_disp = (want_disp is None) or any(op.type == X86_OP_MEM and (op.mem.disp & 0xFFFFFFFF) == (want_disp & 0xFFFFFFFF) for op in ins.operands)
            if ok_imm and ok_disp:
                hits.append(ins.address)
        if len(hits) == 1:
            return hits[0], "stage2_rule_opt_present"
        if len(hits) == 0:
            return 0, "optional_absent_in_target"
        return None, f"rule_failed_opt_ambiguous={len(hits)}"
    if kind == "eh_funclet_nth_hit":
        pat, mask = parse_aob_hex(rule["funclet_aob_hex"])
        hits = find_masked_matches(tgt_pe.text_bytes, tgt_pe.text_va, pat, mask,
                                   valid_starts=tgt_pe.insn_sizes, center_off=0, max_hits=16)
        hits.sort()
        if len(hits) != rule["expected_total_hits"]:
            return None, f"rule_failed_eh_hits={len(hits)}"
        va = hits[rule["hit_index"]] + int(rule["offset_in_match"])
        return va, "stage2_rule_eh_funclet"
    if kind == "aob_unique":
        pat, mask = parse_aob_hex(rule["aob_hex"])
        coff = int(rule.get("center_off", 0))
        hits = find_masked_matches(tgt_pe.text_bytes, tgt_pe.text_va, pat, mask,
                                   valid_starts=tgt_pe.insn_sizes, center_off=coff, max_hits=16)
        if rule.get("verify_callee_matches_ref") and len(hits) > 1:
            r_ins = ref_pe.decode_one(ref_va)
            if r_ins and r_ins.mnemonic == "call" and r_ins.operands and r_ins.operands[0].type == X86_OP_IMM:
                ref_callee = r_ins.operands[0].imm & 0xFFFFFFFF
                tgt_callee, _, _ = match_text_va(ref_pe, tgt_pe, ref_callee)
                if tgt_callee is not None:
                    filtered = []
                    for h in hits:
                        t_ins = tgt_pe.decode_one(h)
                        if (t_ins and t_ins.mnemonic == "call" and t_ins.operands
                                and t_ins.operands[0].type == X86_OP_IMM
                                and (t_ins.operands[0].imm & 0xFFFFFFFF) == tgt_callee):
                            filtered.append(h)
                    hits = filtered
        if len(hits) == 1:
            return hits[0], "stage2_rule_aob"
        return None, f"rule_failed_aob_hits={len(hits)}"
    return None, f"rule_unknown_text_kind:{kind}"


# =============================================================================
# 6. Gate B: Cross-Binary Semantic Verification
# =============================================================================

def verify_gate_b_text(ref_pe: PEImage, tgt_pe: PEImage, ref_va: int, tgt_va: int, is_mid_insn: bool):
    issues = []
    if is_mid_insn:
        r_enc = ref_pe.enclosing_insn(ref_va)
        t_enc = tgt_pe.enclosing_insn(tgt_va)
        if r_enc is None or t_enc is None:
            issues.append("mid_insn_no_enclosing")
            return issues
        if (ref_va - r_enc) != (tgt_va - t_enc):
            issues.append(f"mid_insn_off_mismatch:{ref_va - r_enc}!={tgt_va - t_enc}")
        ref_va, tgt_va = r_enc, t_enc
    else:
        if not tgt_pe.is_insn_start(tgt_va):
            issues.append("not_insn_start")

    r_ins = ref_pe.decode_one(ref_va)
    t_ins = tgt_pe.decode_one(tgt_va)
    if not r_ins or not t_ins:
        issues.append("decode_fail")
        return issues
    if r_ins.mnemonic != t_ins.mnemonic:
        issues.append(f"mnem_mismatch:{r_ins.mnemonic}!={t_ins.mnemonic}")
    if len(r_ins.operands) != len(t_ins.operands):
        issues.append(f"op_count:{len(r_ins.operands)}!={len(t_ins.operands)}")
    else:
        for i, (ro, to) in enumerate(zip(r_ins.operands, t_ins.operands)):
            if ro.type != to.type:
                issues.append(f"op{i}_type:{ro.type}!={to.type}")
            elif ro.type == X86_OP_IMM and r_ins.mnemonic not in BRANCH_MNEMS:
                # Stack frame size (`sub esp, N` / `add esp, N`) may legitimately vary across builds
                if r_ins.mnemonic in ("sub", "add") and len(r_ins.operands) == 2 and r_ins.operands[0].type == X86_OP_REG and r_ins.operands[0].reg == X86_REG_ESP:
                    continue
                ri = ro.imm & 0xFFFFFFFF
                ti = to.imm & 0xFFFFFFFF
                if not ref_pe.is_in_image(ri) and not tgt_pe.is_in_image(ti) and ri != ti:
                    # Allow only documented cross-language immediate shifts (+1 LINKDATA/movie/scen, +0x14 archive size)
                    if not (ri >= 8 and (ti - ri) in (1, 0x14)):
                        issues.append(f"op{i}_imm:{hex(ri)}!={hex(ti)}")
    return issues


# =============================================================================
# 6b. Stage 4: IDA-Free uc_sites_<lang>.h Offline Scanner & Verifier
# =============================================================================

UC_LINE_RE = re.compile(
    r"\{\s*(0x[0-9A-Fa-f]+)u\s*,\s*(\d+)\s*,\s*(\d+)\s*,\s*(\d+)\s*,\s*"
    r"(UC_K_\w+)\s*,\s*(0x[0-9A-Fa-f]+)u\s*,\s*\{([^}]*)\}\s*\}"
)


def parse_uc_sites_h(path: str):
    """Parse src/addr/profiles/uc_sites_tw.h into list of site dicts."""
    sites = []
    with open(path, "r", encoding="utf-8") as fp:
        for line in fp:
            m = UC_LINE_RE.search(line)
            if not m:
                continue
            orig = [int(x.strip(), 16) for x in m.group(7).split(",") if x.strip()]
            sites.append({
                "va": int(m.group(1), 16),
                "len": int(m.group(2)),
                "op_off": int(m.group(3)),
                "op_sz": int(m.group(4)),
                "kind": m.group(5),
                "stock_val": int(m.group(6), 16),
                "orig": orig,
            })
    return sites


def decode_uc_site_on_pe(pe: PEImage, va: int, kind: str, expected_stock_val: int):
    """Decode instruction at `va` on `pe` and extract (len, op_off, op_sz, stock_val, orig, disasm)."""
    if kind == "UC_K_P6_READ_9B":
        raw9 = pe.read_bytes(va, 9)
        if len(raw9) != 9:
            return None, "p6_short"
        if raw9[0] != 0x8B or raw9[2] != 0x08 or raw9[3] != 0x8B or raw9[5] != 0x04 or raw9[6] != 0x83 or raw9[8] != 0x04:
            return None, f"p6_bytes_mismatch:{raw9.hex()}"
        m1, m2, m3 = raw9[1], raw9[4], raw9[7]
        if (m1 & 0xC0) != 0x40 or (m2 & 0xC0) != 0x40 or (m3 & 0xF8) != 0xC0:
            return None, "p6_modrm_mismatch"
        ptr_reg = (m1 >> 3) & 7
        val_reg = (m2 >> 3) & 7
        if (m2 & 7) != ptr_reg or (m3 & 7) != ptr_reg or ptr_reg in (4, 5):
            return None, "p6_reg_mismatch"
        i1 = pe.decode_one(va)
        i2 = pe.decode_one(va + 3)
        i3 = pe.decode_one(va + 6)
        dis = "; ".join(f"{x.mnemonic} {x.op_str}".strip() for x in (i1, i2, i3) if x)
        return {
            "va": va,
            "len": 9,
            "op_off": 0,
            "op_sz": 0,
            "kind": kind,
            "stock_val": (val_reg << 8) | ptr_reg,
            "orig": list(raw9),
            "disasm": dis,
        }, None

    ins = pe.decode_one(va)
    if not ins:
        return None, "decode_fail"
    raw = bytes(ins.bytes)
    sz = len(raw)
    exp_u32 = expected_stock_val & 0xFFFFFFFF

    # Special 1-byte immediate (UC_K_GUARD_2P_SUB75: sub reg, 0x4B)
    if kind == "UC_K_GUARD_2P_SUB75":
        if sz >= 3 and raw[sz - 1] == 0x4B:
            return {
                "va": va, "len": sz, "op_off": sz - 1, "op_sz": 1,
                "kind": kind, "stock_val": 0x4B, "orig": list(raw),
                "disasm": f"{ins.mnemonic} {ins.op_str}".strip(),
            }, None
        return None, f"sub75_mismatch:{raw.hex()}"

    # Locate operand matching exp_u32 (disp or imm, 4B or 2B)
    found_off, found_sz = -1, 0
    # Prefer Capstone disp_offset / imm_offset first
    cand_offs = []
    if ins.disp_offset > 0:
        cand_offs.append(ins.disp_offset)
    if ins.imm_offset > 0:
        cand_offs.append(ins.imm_offset)
    for try_sz, fmt, mask in [(4, "<I", 0xFFFFFFFF), (2, "<H", 0xFFFF)]:
        if try_sz == 2 and exp_u32 > 0xFFFF:
            continue
        for off in cand_offs:
            if off + try_sz <= sz and struct.unpack_from(fmt, raw, off)[0] == (exp_u32 & mask):
                found_off, found_sz = off, try_sz
                break
        if found_off != -1:
            break
    if found_off == -1:
        for try_sz, fmt, mask in [(4, "<I", 0xFFFFFFFF), (2, "<H", 0xFFFF)]:
            if try_sz == 2 and exp_u32 > 0xFFFF:
                continue
            for off in range(1, sz - try_sz + 1):
                if struct.unpack_from(fmt, raw, off)[0] == (exp_u32 & mask):
                    found_off, found_sz = off, try_sz
                    break
            if found_off != -1:
                break
    if found_off == -1:
        return None, f"op_val_{hex(exp_u32)}_not_found_in_{raw.hex()}"

    return {
        "va": va,
        "len": sz,
        "op_off": found_off,
        "op_sz": found_sz,
        "kind": kind,
        "stock_val": exp_u32,
        "orig": list(raw),
        "disasm": f"{ins.mnemonic} {ins.op_str}".strip(),
    }, None


def scan_all_imm150_on_pe(pe: PEImage):
    """Independently scan entire target .text for EVERY instruction with immediate operand == 150 (0x96)."""
    hits = set()
    tbytes = pe.text_bytes
    tva = pe.text_va
    # 150 = 0x00000096 (4B) or 0x0096 (2B) — in x86 32-bit, imm=150 cannot be sign-extended imm8 (since 0x96 is -106 signed)
    # so 0x96, 0x00 ALWAYS appears in the instruction bytes!
    needle = b"\x96\x00"
    pos = 0
    seen_ins = set()
    while True:
        idx = tbytes.find(needle, pos)
        if idx == -1:
            break
        ins_va = pe.enclosing_insn(tva + idx)
        if ins_va is not None and ins_va not in seen_ins:
            seen_ins.add(ins_va)
            ins = pe.decode_one(ins_va)
            if ins:
                for op in ins.operands:
                    if op.type == X86_OP_IMM and (op.imm & 0xFFFFFFFF) == 150:
                        hits.add(ins_va)
                        break
        pos = idx + 1
    return hits


def scan_all_p6_read9b_on_pe(pe: PEImage):
    """Independently scan entire target .text for all 9-byte P6 readers."""
    hits = set()
    tbytes = pe.text_bytes
    tva = pe.text_va
    tlen = len(tbytes)
    pos = 0
    while True:
        idx = tbytes.find(b"\x8b", pos)
        if idx == -1 or idx + 9 > tlen:
            break
        if (tbytes[idx + 2] == 0x08 and tbytes[idx + 3] == 0x8B and tbytes[idx + 5] == 0x04
                and tbytes[idx + 6] == 0x83 and tbytes[idx + 8] == 0x04):
            m1, m2, m3 = tbytes[idx + 1], tbytes[idx + 4], tbytes[idx + 7]
            if (m1 & 0xC0) == 0x40 and (m2 & 0xC0) == 0x40 and (m3 & 0xF8) == 0xC0:
                ptr_reg = (m1 >> 3) & 7
                if (m2 & 7) == ptr_reg and (m3 & 7) == ptr_reg and ptr_reg not in (4, 5):
                    va = tva + idx
                    if pe.is_insn_start(va):
                        hits.add(va)
        pos = idx + 1
    return hits


def run_stage4_uc_sites(ref_pe: PEImage, tgt_pe: PEImage, ref_uc_path: str, rules: dict, verify_self: bool):
    """Stage 4: Map all ref uc_sites -> target, verify operands, and independently scan target imm=150 & P6."""
    ref_sites = parse_uc_sites_h(ref_uc_path)
    uc_ref = rules.get("uc_sites_ref", {})
    imm150_excl_ref = {int(k, 16): v for k, v in uc_ref.get("imm150_excluded", {}).items()}

    out_sites = []
    failed_sites = []
    active_vas = set()

    for rs in ref_sites:
        rva = rs["va"]
        tva, method, info = match_text_va(ref_pe, tgt_pe, rva, allow_global_rank=True)
        if tva is None:
            failed_sites.append({"ref_va": hex(rva), "kind": rs["kind"], "reason": "match_failed", "info": info})
            continue
        dec, err = decode_uc_site_on_pe(tgt_pe, tva, rs["kind"], rs["stock_val"])
        if err:
            failed_sites.append({"ref_va": hex(rva), "tgt_va": hex(tva), "kind": rs["kind"], "reason": err})
            continue
        out_sites.append(dec)
        active_vas.add(tva)

    # Map all 35 excluded imm=150 sites to target
    excl_150_tgt = {}
    excl_150_failed = []
    for rva, reason in imm150_excl_ref.items():
        tva, _, _ = match_text_va(ref_pe, tgt_pe, rva)
        if tva is None:
            excl_150_failed.append((hex(rva), reason))
        else:
            excl_150_tgt[tva] = reason

    # Independent exhaustive scan of ALL imm=150 in target .text
    all_tgt_150 = scan_all_imm150_on_pe(tgt_pe)
    sem_excl_rules = uc_ref.get("imm150_semantic_exclusions", [])
    sem_excl_matched = {}
    for va in sorted(all_tgt_150):
        if va in active_vas or va in excl_150_tgt:
            continue
        for sr in sem_excl_rules:
            pat, mask = parse_aob_hex(sr["aob_at_va"])
            raw = tgt_pe.read_bytes(va, len(pat))
            if len(raw) == len(pat) and all((raw[i] & mask[i]) == pat[i] for i in range(len(pat))):
                ok = True
                for k, v in sr.items():
                    if k.startswith("must_contain_hex_within_"):
                        span = int(k.rsplit("_", 1)[1])
                        sub = bytes.fromhex(v.replace(" ", ""))
                        win = tgt_pe.read_bytes(va, span)
                        if sub not in win:
                            ok = False
                            break
                if ok:
                    sem_excl_matched[va] = sr["reason"]
                    break
    unclassified_150 = sorted(
        va for va in all_tgt_150
        if va not in active_vas and va not in excl_150_tgt and va not in sem_excl_matched
    )

    # Independent exhaustive scan of ALL P6 9B readers in target .text
    all_tgt_p6 = scan_all_p6_read9b_on_pe(tgt_pe)
    matched_p6 = {s["va"] for s in out_sites if s["kind"] == "UC_K_P6_READ_9B"}
    p6_extra = sorted(all_tgt_p6 - matched_p6)
    p6_missing = sorted(matched_p6 - all_tgt_p6)

    # Gate A check on TW self-verify
    self_diffs = []
    if verify_self:
        if len(out_sites) != len(ref_sites):
            self_diffs.append(f"count:{len(out_sites)}!={len(ref_sites)}")
        else:
            for a, b in zip(ref_sites, out_sites):
                for fld in ("va", "len", "op_off", "op_sz", "kind", "stock_val", "orig"):
                    if a[fld] != b[fld]:
                        self_diffs.append(f"va={hex(a['va'])} field={fld}: {a[fld]}!={b[fld]}")
                        break

    return {
        "ref_count": len(ref_sites),
        "matched_count": len(out_sites),
        "failed_sites": failed_sites,
        "excl_150_failed": excl_150_failed,
        "total_tgt_imm150": len(all_tgt_150),
        "sem_excl_imm150": {hex(k): v for k, v in sorted(sem_excl_matched.items())},
        "unclassified_imm150": [hex(x) for x in unclassified_150],
        "p6_extra": [hex(x) for x in p6_extra],
        "p6_missing": [hex(x) for x in p6_missing],
        "self_diffs": self_diffs,
        "sites": out_sites,
    }


def emit_uc_sites_header(sites: list, out_path: str, lang_tag: str, exe_name: str):
    guard = f"SM5_UC_SITES_{lang_tag.upper()}_H"
    arr_name = f"k_uc_sites_{lang_tag.lower()}"
    lines = [
        "/* ============================================================================",
        f" * uc_sites_{lang_tag.lower()}.h - {lang_tag.upper()} PC ({exe_name}) UnitCap {len(sites)}-Site Relocation Table",
        " *",
        " * AUTO-GENERATED by tools/gen_exe_profile.py (Stage 4 offline scanner).",
        " * Flat profile table consumed by src/gfx/unit/unit_cap.c via g_va.uc_sites.",
        " * ============================================================================ */",
        f"#ifndef {guard}",
        f"#define {guard}",
        "",
        '#include "sm5_va.h"',
        "",
        f"static const struct uc_site {arr_name}[] = {{",
    ]
    for s in sites:
        hex_bytes = ", ".join(f"0x{b:02X}" for b in s["orig"])
        cmt = s.get("disasm", "").replace("*/", "* /")
        lines.append(
            f"    {{ 0x{s['va']:08X}u, {s['len']:2d}, {s['op_off']:2d}, {s['op_sz']}, "
            f"{s['kind']}, 0x{s['stock_val']:08X}u, {{ {hex_bytes} }} }}, /* {cmt} */"
        )
    lines.append("};")
    lines.append("")
    lines.append(f"#endif /* {guard} */")
    lines.append("")
    os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)
    with open(out_path, "w", encoding="utf-8", newline="\n") as fp:
        fp.write("\n".join(lines))


# =============================================================================
# 6c. Stage 5: Menghuo 273-Site Bulk Patch Table Parser, Matcher & Emitter
# =============================================================================

MH_ARRAY_RE = re.compile(
    r"static\s+const\s+(sm5_mh_u8_site_t|sm5_mh_save_disp32_site_t)\s+k_\w+_(mh_\w+)\[\]\s*=\s*\{(.*?)\};",
    re.S,
)
MH_SITE_RE = re.compile(
    r"\{\s*(0x[0-9A-Fa-f]+)u\s*,\s*\{([^}]*)\}\s*,\s*(\d+)\s*,\s*(\d+)\s*,\s*(0x[0-9A-Fa-f]+)u\s*\}\s*,?\s*(?:/\*(.*?)\*/)?"
)


def parse_menghuo_sites_h(path: str):
    """Parse src/addr/profiles/profile_tw_menghuo.h into ordered list of (type_name, suffix_name, sites)."""
    txt = open(path, "r", encoding="utf-8").read()
    tables = []
    for am in MH_ARRAY_RE.finditer(txt):
        typ, suffix, body = am.group(1), am.group(2), am.group(3)
        sites = []
        for sm in MH_SITE_RE.finditer(body):
            orig = [int(x.strip(), 16) for x in sm.group(2).split(",") if x.strip()]
            sites.append({
                "va": int(sm.group(1), 16),
                "orig": orig,
                "len": int(sm.group(3)),
                "off": int(sm.group(4)),
                "val": int(sm.group(5), 16),
                "comment": (sm.group(6) or "").strip(),
            })
        tables.append((typ, suffix, sites))
    return tables


def decode_mh_site_on_pe(pe: PEImage, va: int, typ: str, ref_site: dict):
    """Decode Menghuo bulk patch site at `va` on `pe`, verifying opcode/operand & locating exact patch offset."""
    ins = pe.decode_one(va)
    if not ins:
        return None, "decode_fail"
    raw = bytes(ins.bytes)
    sz = len(raw)
    if sz > 12:
        return None, f"insn_too_long:{sz}"

    if typ == "sm5_mh_u8_site_t":
        ref_orig = ref_site["orig"]
        ref_off = ref_site["off"]
        want_byte = ref_orig[ref_off]
        # Prefer Capstone imm_offset; fall back to matching exact byte at end of instruction
        cand_off = -1
        if ins.imm_offset > 0 and ins.imm_offset < sz and raw[ins.imm_offset] == want_byte:
            cand_off = ins.imm_offset
        elif ref_off < sz and raw[ref_off] == want_byte and ins.imm_size == 0 and ins.disp_offset == ref_off:
            cand_off = ref_off
        else:
            # Check disp_offset for LEA imm8 encoding (e.g. 8D 53 29 = lea edx, [ebx + 0x29])
            if ins.disp_offset > 0 and ins.disp_offset < sz and raw[ins.disp_offset] == want_byte:
                cand_off = ins.disp_offset
            elif sz == len(ref_orig) and raw[ref_off] == want_byte:
                cand_off = ref_off
        if cand_off == -1:
            return None, f"u8_byte_0x{want_byte:02X}_not_found_in_{raw.hex()}"
        return {
            "va": va,
            "orig": list(raw),
            "len": sz,
            "off": cand_off,
            "val": ref_site["val"],
            "comment": ref_site["comment"],
            "disasm": f"{ins.mnemonic} {ins.op_str}".strip(),
        }, None

    # sm5_mh_save_disp32_site_t: verify 4-byte disp32 == 0xB58 + field_off
    want_disp = 0xB58 + ref_site["val"]
    cand_off = -1
    if ins.disp_size == 4 and ins.disp_offset > 0 and ins.disp_offset + 4 <= sz:
        if struct.unpack_from("<I", raw, ins.disp_offset)[0] == want_disp:
            cand_off = ins.disp_offset
    if cand_off == -1:
        for o in range(1, sz - 3):
            if struct.unpack_from("<I", raw, o)[0] == want_disp:
                cand_off = o
                break
    if cand_off == -1:
        return None, f"save_disp32_0x{want_disp:X}_not_found_in_{raw.hex()}"
    return {
        "va": va,
        "orig": list(raw),
        "len": sz,
        "off": cand_off,
        "val": ref_site["val"],
        "comment": ref_site["comment"],
        "disasm": f"{ins.mnemonic} {ins.op_str}".strip(),
    }, None


def run_stage5_menghuo_sites(ref_pe: PEImage, tgt_pe: PEImage, ref_mh_path: str, verify_self: bool):
    """Stage 5: Map all 273 Menghuo bulk sites -> target PE, verify bytes & operands."""
    ref_tables = parse_menghuo_sites_h(ref_mh_path)
    out_tables = []
    failed = []
    self_diffs = []
    icf_deduped = []
    absent_aa_sites = []
    seen_tgt_sites = set()
    total_ref = 0
    total_matched = 0

    for typ, suffix, sites in ref_tables:
        out_sites = []
        for idx, rs in enumerate(sites):
            total_ref += 1
            rva = rs["va"]
            tva, method, info = match_text_va(ref_pe, tgt_pe, rva, allow_global_rank=True)
            # Fallback for Menghuo u8 cmp sites where compiler folds reg <-> mem (e.g. cmp esi, 0x13 -> cmp [ebx+disp], 0x13)
            if tva is None and typ == "sm5_mh_u8_site_t":
                ref_fn = ref_pe.enclosing_func(rva)
                tgt_fn = _find_enclosing_target_func(ref_pe, tgt_pe, ref_fn, caller_depth=2)
                r_ins = ref_pe.decode_one(rva)
                want_b = rs["orig"][rs["off"]]
                if tgt_fn and r_ins and r_ins.mnemonic == "cmp":
                    t_end = tgt_pe.next_func(tgt_fn)
                    t_cands = []
                    for ins in _decode_func_insns(tgt_pe, tgt_fn, t_end):
                        if ins.mnemonic == "cmp" and len(ins.operands) == 2 and ins.operands[1].type == X86_OP_IMM:
                            if (ins.operands[1].imm & 0xFF) == want_b and (ins.operands[1].imm & 0xFFFFFFFF) == want_b:
                                t_cands.append(ins.address)
                    r_end = ref_pe.next_func(ref_fn)
                    r_cands = []
                    for ins in _decode_func_insns(ref_pe, ref_fn, r_end):
                        if ins.mnemonic == "cmp" and len(ins.operands) == 2 and ins.operands[1].type == X86_OP_IMM:
                            if (ins.operands[1].imm & 0xFF) == want_b and (ins.operands[1].imm & 0xFFFFFFFF) == want_b:
                                r_cands.append(ins.address)
                    if len(t_cands) == 1 and len(r_cands) == 1:
                        tva, method = t_cands[0], "stage5_cmp_fold"
                    elif len(t_cands) == len(r_cands) and rva in r_cands:
                        tva, method = t_cands[r_cands.index(rva)], "stage5_cmp_fold_rank"
            # Fallback for Menghuo save_disp32 sites where cmp [mem+0xBFC], 0 -> cmp [mem+0xBFC], bl
            # OR where two sibling save_disp32 instructions in the same function collided (resolve by exact in-func rank)
            if typ == "sm5_mh_save_disp32_site_t" and (tva is None or (not verify_self and (suffix, tva) in seen_tgt_sites)):
                ref_fn = ref_pe.enclosing_func(rva)
                tgt_fn = _find_enclosing_target_func(ref_pe, tgt_pe, ref_fn, caller_depth=2)
                r_ins = ref_pe.decode_one(rva)
                want_disp = 0xB58 + rs["val"]
                if tgt_fn and r_ins:
                    t_end = tgt_pe.next_func(tgt_fn)
                    r_end = ref_pe.next_func(ref_fn)
                    def _find_save_disp(pe, s_va, e_va, mnem, disp):
                        out = []
                        for ins in _decode_func_insns(pe, s_va, e_va):
                            if ins.mnemonic == mnem and ins.disp_size == 4:
                                for op in ins.operands:
                                    if op.type == X86_OP_MEM and (op.mem.disp & 0xFFFFFFFF) == disp:
                                        out.append(ins.address)
                                        break
                        return out
                    t_cands = _find_save_disp(tgt_pe, tgt_fn, t_end, r_ins.mnemonic, want_disp)
                    r_cands = _find_save_disp(ref_pe, ref_fn, r_end, r_ins.mnemonic, want_disp)
                    if len(t_cands) == 1 and len(r_cands) == 1:
                        tva, method = t_cands[0], "stage5_save_disp_fold"
                    elif len(t_cands) == len(r_cands) and rva in r_cands:
                        tva, method = t_cands[r_cands.index(rva)], "stage5_save_disp_fold_rank"
            if tva is None:
                # Special check for mh_dict_sites ChinaMap 0xAA caller sites that may be absent in target
                # (verified below by independent exhaustive ChinaMap_SetPin caller audit!)
                if suffix == "mh_dict_sites" and rs["orig"][rs["off"]] == 0xAA and not verify_self:
                    absent_aa_sites.append({"table": suffix, "idx": idx, "ref_va": hex(rva), "comment": rs["comment"]})
                    continue
                failed.append({"table": suffix, "idx": idx, "ref_va": hex(rva), "reason": "match_failed", "info": info})
                continue
            gb = verify_gate_b_text(ref_pe, tgt_pe, rva, tva, "+mid_off" in method)
            # Allow documented cmp reg, imm <-> cmp mem, imm or cmp mem, imm <-> cmp mem, reg folding
            if gb and method.startswith("stage5_cmp_fold") and gb == ["op0_type:1!=3"]:
                gb = []
            if gb and method.startswith("stage5_save_disp_fold") and gb == ["op1_type:2!=1"]:
                gb = []
            if gb:
                failed.append({"table": suffix, "idx": idx, "ref_va": hex(rva), "tgt_va": hex(tva), "reason": f"gate_b:{gb}"})
                continue
            dec, err = decode_mh_site_on_pe(tgt_pe, tva, typ, rs)
            if err:
                failed.append({"table": suffix, "idx": idx, "ref_va": hex(rva), "tgt_va": hex(tva), "reason": err})
                continue
            # Deduplicate ICF/COMDAT-folded target VAs ONLY in mh_dict_sites; elsewhere collisions are hard errors!
            if not verify_self and (suffix, tva) in seen_tgt_sites:
                if suffix == "mh_dict_sites":
                    icf_deduped.append({"table": suffix, "idx": idx, "ref_va": hex(rva), "tgt_va": hex(tva), "comment": rs["comment"]})
                    continue
                failed.append({"table": suffix, "idx": idx, "ref_va": hex(rva), "tgt_va": hex(tva), "reason": "collision_duplicate_tgt_va"})
                continue
            seen_tgt_sites.add((suffix, tva))
            dec["method"] = method
            out_sites.append(dec)
            total_matched += 1
            if verify_self:
                for fld in ("va", "orig", "len", "off", "val"):
                    if rs[fld] != dec[fld]:
                        self_diffs.append(f"{suffix}[{idx}] va={hex(rva)} {fld}: {rs[fld]}!={dec[fld]}")
                        break
        out_tables.append((typ, suffix, out_sites))

    # Independent exhaustive audit of ALL ChinaMap_SetPin callers' 0xAA clamps in target PE
    chinamap_missing = []
    # Locate ChinaMap_SetPin (TW: 0x5DB7C0) on target PE via match_text_va
    t_cm_fn, _, _ = match_text_va(ref_pe, tgt_pe, 0x5DB7C0)
    if not t_cm_fn:
        failed.append({"table": "mh_dict_sites", "idx": -1, "ref_va": "0x5db7c0", "reason": "chinamap_setpin_not_found"})
    else:
        covered_dict_vas = {s["va"] for _, suf, sl in out_tables if suf == "mh_dict_sites" for s in sl}
        for cva in tgt_pe.callers.get(t_cm_fn, []):
            # Scan 32 bytes before each call to ChinaMap_SetPin for cmp al, 0xAA / mov eax, 0xAA
            for ins in _decode_func_insns(tgt_pe, max(tgt_pe.enclosing_func(cva), cva - 32), cva):
                for op in ins.operands:
                    if op.type == X86_OP_IMM and (op.imm & 0xFFFFFFFF) == 0xAA:
                        if ins.address not in covered_dict_vas:
                            chinamap_missing.append(hex(ins.address))
                        break

    # Auto-discover target-only DICC 0x145 bounds guard around "link error!! - ch:%d, link:%d"
    # (stripped in TW release build, retained in EN DW6_WIN.exe @ 0x005D8F50: cmp edi, 0x145).
    extra_dict_guards = 0
    if not verify_self:
        dict_list = next((sl for _, suf, sl in out_tables if suf == "mh_dict_sites"), None)
        if dict_list is not None:
            covered_dict_vas = {s["va"] for s in dict_list}
            needle = b"link error!! - ch:%d, link:%d"
            for _, sec_st, _sec_en, sec_raw in tgt_pe.section_list:
                pos = sec_raw.find(needle)
                if pos < 0:
                    continue
                str_va = sec_st + pos
                push_pat = b"\x68" + struct.pack("<I", str_va)
                tpos = 0
                while True:
                    hit = tgt_pe.text_bytes.find(push_pat, tpos)
                    if hit < 0:
                        break
                    push_va = tgt_pe.text_va + hit
                    fstart = tgt_pe.enclosing_func(push_va)
                    for ins in _decode_func_insns(tgt_pe, max(fstart, push_va - 40), push_va):
                        if ins.mnemonic == "cmp" and ins.address not in covered_dict_vas:
                            for op in ins.operands:
                                if op.type == X86_OP_IMM and (op.imm & 0xFFFFFFFF) == 0x145:
                                    b_raw = bytes(ins.bytes)
                                    imm_pos = b_raw.find(struct.pack("<I", 0x145))
                                    if imm_pos >= 0:
                                        dict_list.append({
                                            "va": ins.address,
                                            "orig": b_raw,
                                            "len": len(b_raw),
                                            "off": imm_pos,
                                            "val": 0x4B,
                                            "disasm": f"{ins.mnemonic} {ins.op_str}",
                                            "comment": "Dict_CopyOfficerLinks (target-only link error!! 0x145->0x14B)",
                                        })
                                        covered_dict_vas.add(ins.address)
                                        total_matched += 1
                                        extra_dict_guards += 1
                                    break
                    tpos = hit + 1

    return {
        "ref_count": total_ref,
        "matched_count": total_matched,
        "extra_dict_guards": extra_dict_guards,
        "icf_deduped": icf_deduped,
        "absent_aa_sites": absent_aa_sites,
        "chinamap_aa_missing": chinamap_missing,
        "failed_sites": failed,
        "self_diffs": self_diffs,
        "tables": out_tables,
    }


def emit_menghuo_sites_header(tables: list, out_path: str, lang_tag: str, exe_name: str):
    tag_up = lang_tag.upper()
    tag_lo = lang_tag.lower()
    guard = f"SM5_PROFILE_{tag_up}_MENGHUO_H"
    total = sum(len(s) for _, _, s in tables)
    lines = [
        "/* ============================================================================",
        f" * profile_{tag_lo}_menghuo.h - {tag_up} PC ({exe_name}) Bulk Patch Site Tables for Meng Huo (cid=41)",
        f" * ({total} sites across 5 tables)",
        " *",
        " * AUTO-GENERATED by tools/gen_exe_profile.py (Stage 5 offline scanner).",
        f" * Included only by profile_{tag_lo}.c; rebased at runtime by image_base - expected_base.",
        " * ============================================================================ */",
        f"#ifndef {guard}",
        f"#define {guard}",
        "",
        '#include "sm5_va.h"',
        "",
    ]
    for typ, suffix, sites in tables:
        lines.append(f"static const {typ} k_{tag_lo}_{suffix}[] = {{")
        for s in sites:
            hex_bytes = ", ".join(f"0x{b:02X}" for b in s["orig"])
            cmt = s.get("comment") or s.get("disasm", "")
            cmt = cmt.replace("*/", "* /")
            lines.append(
                f"        {{ 0x{s['va']:08X}u, {{ {hex_bytes} }}, {s['len']:2d}, {s['off']}, 0x{s['val']:02X}u }}, /* {cmt} */"
            )
        lines.append("};")
        lines.append("")
    lines.append(f"#endif /* {guard} */")
    lines.append("")
    os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)
    with open(out_path, "w", encoding="utf-8", newline="\n") as fp:
        fp.write("\n".join(lines))


# =============================================================================
# 6d. Gate B: Full-Stack stolen_len Instruction Boundary Alignment Verification
# =============================================================================

HOOK_API_RE = re.compile(
    r"\b(sm5_hook_(?:install_detour|install_inline_call|install_replace|install_lookup6|patch_rel_call|patch_iat_call6)"
    r"|(?:cnt|mh|scen)_install_(?:detour|inline_call)"
    r"|(?:cnt|mh|scen)_patch_rel_call"
    r"|patch_jmp_rel32(?:_masked)?)\s*\("
)
MAP_INLINE_ENTRY_RE = re.compile(
    r"\{\s*g_va\.map\.(va_mh_inline\[\d+\])\s*,\s*(\d+)u?\s*,\s*\{",
    re.S,
)
DEFINE_GVA_RE = re.compile(r"#define\s+([A-Z0-9_]+)\s+\(?\s*g_va\.([a-z0-9_]+)\.([a-z0-9_]+(?:\[\d+\])?)\s*\)?")
U8_ARRAY_RE = re.compile(r"uint8_t\s+([a-zA-Z0-9_]+)\s*\[\s*(\d*)\s*\]\s*=\s*\{([^}]*)\}", re.S)


def _extract_balanced_call_args(txt: str, open_paren_pos: int):
    """Extract top-level comma-separated arguments from a balanced `(...)` call starting at open_paren_pos."""
    args = []
    cur = []
    depth = 0
    in_str = False
    i = open_paren_pos + 1
    n = len(txt)
    while i < n:
        c = txt[i]
        if c == '"' and (i == 0 or txt[i - 1] != "\\"):
            in_str = not in_str
            cur.append(c)
        elif not in_str:
            if c == "(":
                depth += 1
                cur.append(c)
            elif c == ")":
                if depth == 0:
                    args.append("".join(cur).strip())
                    return args
                depth -= 1
                cur.append(c)
            elif c == "," and depth == 0:
                args.append("".join(cur).strip())
                cur = []
            else:
                cur.append(c)
        else:
            cur.append(c)
        i += 1
    return args


def verify_stolen_lens_on_target(src_root: str, tgt_pe: PEImage, resolved: dict,
                                 per_lang_lens: dict = None, lang_tag: str = "tw"):
    """Scan ALL src/ (including src/content/, excluding src/addr/) for explicit hook/detour/call/replace
    sites on g_va.<dom>.<field> using balanced-parenthesis parsing (plus `sizeof(arr)` resolution),
    and verify that both tgt_va and tgt_va + stolen_len land on valid instruction boundaries in target PE.
    """
    checked = 0
    seen = set()
    issues = []
    lang_lo = lang_tag.lower()
    pl_lens = per_lang_lens or {}

    def _check_site(key: str, slen: int, is_replace: bool = False):
        nonlocal checked
        if key not in resolved:
            return
        tva = resolved[key]
        if not tva or not tgt_pe.is_in_text(tva):
            return
        if key in pl_lens and lang_lo in pl_lens[key]:
            slen = int(pl_lens[key][lang_lo])
        sig = (key, tva, slen, is_replace)
        if sig in seen:
            return
        seen.add(sig)
        checked += 1
        if not tgt_pe.is_insn_start(tva):
            issues.append((key, hex(tva), slen, "start_not_insn"))
        elif is_replace:
            fn_end = tgt_pe.next_func(tgt_pe.enclosing_func(tva))
            if tva + slen > fn_end:
                issues.append((key, hex(tva), slen, f"replace_overruns_fn_end_{hex(fn_end)}"))
        else:
            # Walk exact instructions from tva to verify [tva, tva+slen) ends cleanly on an
            # instruction boundary (including epilogue `ret` followed by 0xCC padding).
            cur = tva
            while cur < tva + slen:
                isz = tgt_pe.insn_sizes.get(cur)
                if not isz:
                    break
                cur += isz
            if cur != tva + slen:
                issues.append((key, hex(tva), slen, f"end_{hex(tva+slen)}_not_insn"))

    for root, dirs, files in os.walk(src_root):
        rel = os.path.relpath(root, src_root).replace("\\", "/")
        if rel.startswith("addr"):
            continue
        for fn in files:
            if not fn.endswith(".c"):
                continue
            raw_txt = open(os.path.join(root, fn), "r", encoding="utf-8", errors="ignore").read()
            txt = re.sub(r"/\*.*?\*/", "", raw_txt, flags=re.S)
            txt = re.sub(r"//.*", "", txt)

            # Collect local #define MACRO -> dom.field aliases & static uint8_t arr[] lengths
            macros = {}
            for dm in DEFINE_GVA_RE.finditer(txt):
                macros[dm.group(1)] = f"{dm.group(2)}.{dm.group(3)}"
            arr_lens = {}
            for am in U8_ARRAY_RE.finditer(txt):
                arr_lens[am.group(1)] = (
                    int(am.group(2)) if am.group(2) else len(re.findall(r"0x[0-9A-Fa-f]+|\b\d+\b", am.group(3)))
                )

            def _resolve_len(expr: str):
                e = expr.strip()
                m_num = re.match(r"^(\d+)u?$", e)
                if m_num:
                    return int(m_num.group(1))
                m_sz = re.match(r"^sizeof\s*\(\s*([a-zA-Z0-9_]+)\s*\)$", e)
                if m_sz and m_sz.group(1) in arr_lens:
                    return arr_lens[m_sz.group(1)]
                return None

            # 1. All sm5_hook_* and ContentPort wrapper calls via balanced-paren extraction
            for m in HOOK_API_RE.finditer(txt):
                pre = txt[max(0, m.start() - 32) : m.start()]
                if re.search(r"\b(static|int|void)\s+$", pre):
                    continue
                api = m.group(1)
                args = _extract_balanced_call_args(txt, m.end() - 1)
                if not args:
                    continue
                arg0 = args[0].strip()
                gm = re.match(r"^(?:\(uintptr_t\)\s*)?g_va\.([a-z0-9_]+)\.([a-z0-9_]+(?:\[\d+\])?)$", arg0)
                if gm:
                    key = f"{gm.group(1)}.{gm.group(2)}"
                elif arg0 in macros:
                    key = macros[arg0]
                else:
                    continue

                if api in ("sm5_hook_install_detour", "sm5_hook_install_inline_call"):
                    if len(args) >= 4:
                        slen = _resolve_len(args[3])
                        if slen is not None:
                            _check_site(key, slen, is_replace=False)
                elif api == "sm5_hook_install_replace":
                    _check_site(key, 5, is_replace=True)
                elif api == "sm5_hook_patch_rel_call":
                    _check_site(key, 5, is_replace=False)
                elif api in ("sm5_hook_patch_iat_call6", "sm5_hook_install_lookup6"):
                    _check_site(key, 6, is_replace=False)
                elif api.endswith("_install_detour") or api.endswith("_install_inline_call"):
                    if len(args) >= 2:
                        slen = _resolve_len(args[1])
                        if slen is not None:
                            _check_site(key, slen, is_replace=False)
                elif api.endswith("_patch_rel_call"):
                    _check_site(key, 5, is_replace=False)
                elif api == "patch_jmp_rel32":
                    if len(args) >= 3:
                        slen = _resolve_len(args[2])
                        if slen is not None:
                            _check_site(key, slen, is_replace=False)
                elif api == "patch_jmp_rel32_masked":
                    if len(args) >= 4:
                        slen = _resolve_len(args[3])
                        if slen is not None:
                            _check_site(key, slen, is_replace=False)

            # 2. content_map.c inline_patches[34] table
            if fn == "content_map.c":
                for mm in MAP_INLINE_ENTRY_RE.finditer(txt):
                    _check_site(f"map.{mm.group(1)}", int(mm.group(2)), is_replace=False)

    return checked, issues

# =============================================================================
# 7. Main Runner
# =============================================================================

def run_pipeline(ref_exe: str, ref_profile: str, ref_uc_sites: str, ref_mh_sites: str,
                 tgt_exe: str, rules_path: str,
                 verify_self: bool = False, audit_out: str = None,
                 emit_uc_path: str = None, emit_mh_path: str = None,
                 lang_tag: str = "en", scope: str = "all",
                 skip_uc: bool = False, skip_mh: bool = False):
    _FUNC_MATCH_CACHE.clear()
    t0 = time.time()
    print(f"[1/6] Loading reference PE: {ref_exe}")
    ref_pe = PEImage(ref_exe)
    print(f"      .text={hex(ref_pe.text_va)}..{hex(ref_pe.text_end)} insns={len(ref_pe.insn_sizes)} funcs={len(ref_pe.func_starts)} iat={len(ref_pe.iat_by_va)}")

    if verify_self:
        tgt_pe = ref_pe
        print("[2/6] Self-verification mode (target == reference)")
    else:
        print(f"[2/6] Loading target PE: {tgt_exe}")
        tgt_pe = PEImage(tgt_exe)
        print(f"      .text={hex(tgt_pe.text_va)}..{hex(tgt_pe.text_end)} insns={len(tgt_pe.insn_sizes)} funcs={len(tgt_pe.func_starts)} iat={len(tgt_pe.iat_by_va)}")

    target_domains = ALL_DOMAINS if scope == "all" else NON_CONTENT_DOMAINS
    doms = parse_profile_c(ref_profile, domains=target_domains)
    rules = json.load(open(rules_path, "r", encoding="utf-8")) if os.path.exists(rules_path) else {}
    data_rules = rules.get("data_rules", {})
    text_rules = rules.get("text_rules", {})
    tw_only_big5 = set(rules.get("tw_only_big5_slots", []))
    abi_diff_allowed = set(rules.get("abi_entry_diff_allowed", []))
    branch_flip_allowed = set(rules.get("branch_polarity_flip_allowed", []))
    is_tw_target = verify_self or (lang_tag.lower() == "tw")

    resolved = {}
    audit = {}
    stats = Counter()
    needs_manual = []
    gate_b_issues = []

    print(f"[3/6] Running Stage 1-3 VA resolution (scope={scope}, domains={len(target_domains)})...")
    deferred_data = []
    deferred_text_rules = []
    for dom, entries in doms.items():
        for fname, ref_va in entries:
            key = f"{dom}.{fname}"
            sec = ref_pe.section_of(ref_va)
            if key in tw_only_big5 and not is_tw_target:
                resolved[key] = 0
                audit[key] = {"ref": hex(ref_va), "tgt": "0x0", "sec": sec, "method": "skipped_tw_big5_only"}
                stats["skipped_tw_big5_only"] += 1
                continue
            if sec == "IAT":
                dll_fn = ref_pe.iat_by_va[ref_va]
                tgt_va = tgt_pe.iat_by_name.get(dll_fn, 0)
                method = "iat_exact" if tgt_va else "iat_absent"
                resolved[key] = tgt_va
                audit[key] = {"ref": hex(ref_va), "tgt": hex(tgt_va), "sec": "IAT", "method": method, "sym": f"{dll_fn[0]}!{dll_fn[1]}"}
                stats[method] += 1
            elif sec == ".text":
                if key in text_rules:
                    if text_rules[key].get("kind") == "call_return_in_func":
                        deferred_text_rules.append((key, ref_va))
                        continue
                    tgt_va, method = apply_text_rule(text_rules[key], ref_pe, tgt_pe, ref_va, resolved)
                    info = {"rule": text_rules[key]["kind"]}
                else:
                    tgt_va, method, info = match_text_va(ref_pe, tgt_pe, ref_va)
                is_mid = "+mid_off" in method
                if tgt_va is None:
                    needs_manual.append((key, hex(ref_va), sec, method, info))
                    resolved[key] = 0
                elif tgt_va == 0 and method == "optional_absent_in_target":
                    resolved[key] = 0
                else:
                    resolved[key] = tgt_va
                    if key in abi_diff_allowed:
                        gb = [] if tgt_pe.is_insn_start(tgt_va) else ["not_insn_start"]
                    else:
                        gb = verify_gate_b_text(ref_pe, tgt_pe, ref_va, tgt_va, is_mid)
                        if gb == ["mnem_mismatch:jbe!=ja"] and key in branch_flip_allowed:
                            gb = []
                        if gb == ["op0_type:1!=3"] and method == "stage2_rule_bgm_ctor_40":
                            gb = []
                    if gb:
                        gate_b_issues.append((key, hex(ref_va), hex(tgt_va), gb))
                audit[key] = {"ref": hex(ref_va), "tgt": hex(tgt_va) if tgt_va else "0x0", "sec": ".text", "method": method, "info": info}
                stats[method] += 1
            else:
                deferred_data.append((key, ref_va, sec))

    for key, ref_va in deferred_text_rules:
        tgt_va, method = apply_text_rule(text_rules[key], ref_pe, tgt_pe, ref_va, resolved)
        info = {"rule": text_rules[key]["kind"]}
        if tgt_va is None:
            needs_manual.append((key, hex(ref_va), ".text", method, info))
            resolved[key] = 0
        else:
            resolved[key] = tgt_va
            if key in abi_diff_allowed:
                gb = [] if tgt_pe.is_insn_start(tgt_va) else ["not_insn_start"]
            else:
                gb = verify_gate_b_text(ref_pe, tgt_pe, ref_va, tgt_va, False)
            if gb:
                gate_b_issues.append((key, hex(ref_va), hex(tgt_va), gb))
        audit[key] = {"ref": hex(ref_va), "tgt": hex(tgt_va) if tgt_va else "0x0", "sec": ".text", "method": method, "info": info}
        stats[method] += 1

    deferred_3b = []
    for key, ref_va, sec in deferred_data:
        if key in data_rules:
            deferred_3b.append((key, ref_va, sec))
            continue
        tgt_va, method, info = match_data_via_xrefs(ref_pe, tgt_pe, ref_va)
        if tgt_va is None:
            needs_manual.append((key, hex(ref_va), sec, method, info))
            resolved[key] = 0
        else:
            resolved[key] = tgt_va
        audit[key] = {"ref": hex(ref_va), "tgt": hex(tgt_va) if tgt_va else "0x0", "sec": sec, "method": method, "info": info}
        stats[method] += 1

    for key, ref_va, sec in deferred_3b:
        tgt_va, method = apply_data_rule(data_rules[key], ref_pe, tgt_pe, resolved)
        if tgt_va is None:
            needs_manual.append((key, hex(ref_va), sec, method, {}))
            resolved[key] = 0
            stats["stage3b_failed"] += 1
        else:
            resolved[key] = tgt_va
            stats["stage3b"] += 1
        audit[key] = {"ref": hex(ref_va), "tgt": hex(tgt_va) if tgt_va else "0x0", "sec": sec, "method": method}

    # Gate B: Duplicate target-VA collision check (distinct ref VAs must never collapse onto one target VA)
    by_tgt_va = {}
    for k, rec in audit.items():
        t_v = int(rec["tgt"], 16)
        r_v = int(rec["ref"], 16)
        if t_v != 0:
            by_tgt_va.setdefault(t_v, []).append((k, r_v))
    va_collisions = []
    for t_v, items in sorted(by_tgt_va.items()):
        if len({r_v for _, r_v in items}) > 1:
            va_collisions.append((hex(t_v), [(k, hex(r_v)) for k, r_v in items]))
    if va_collisions:
        for col in va_collisions:
            gate_b_issues.append(("VA_COLLISION", col[0], "multiple_refs", [str(col[1])]))

    total = len(audit)
    print(f"[4/6] Stage 1-3 done in {time.time()-t0:.2f}s | Total slots: {total}")
    print(f"      Breakdown: {dict(stats)}")
    print(f"      NEEDS_MANUAL: {len(needs_manual)} | Gate B text issues: {len(gate_b_issues)}")

    eff_lang = "tw" if verify_self else lang_tag
    slen_checked, slen_issues = verify_stolen_lens_on_target(
        os.path.join(ROOT_DIR, "src"), tgt_pe, resolved,
        per_lang_lens=rules.get("per_lang_stolen_len", {}), lang_tag=eff_lang,
    )
    print(f"      [GATE B - stolen_len] Checked {slen_checked} hook sites | Boundary issues: {len(slen_issues)}")
    for si in slen_issues[:20]:
        print("       STOLEN_LEN ISSUE:", si)

    mismatches = []
    if verify_self:
        for k, rec in audit.items():
            if int(rec["ref"], 16) != int(rec["tgt"], 16):
                mismatches.append((k, rec["ref"], rec["tgt"], rec["method"]))
        print(f"      [GATE A - TW VA SELF-VERIFY] Mismatches: {len(mismatches)} / {total}")
        for mm in mismatches[:20]:
            print("       MISMATCH:", mm)

    uc_res = None
    uc_ok = True
    if not skip_uc and ref_uc_sites and os.path.exists(ref_uc_sites):
        t_uc = time.time()
        print("[5/6] Running Stage 4 (IDA-free uc_sites offline scanner + imm=150 audit)...")
        uc_res = run_stage4_uc_sites(ref_pe, tgt_pe, ref_uc_sites, rules, verify_self)
        print(f"      uc_sites done in {time.time()-t_uc:.2f}s | Matched: {uc_res['matched_count']} / {uc_res['ref_count']} | Failed: {len(uc_res['failed_sites'])}")
        print(f"      Target imm=150 total: {uc_res['total_tgt_imm150']} | Sem-excl: {len(uc_res['sem_excl_imm150'])} | Unclassified imm=150: {len(uc_res['unclassified_imm150'])} | Excl-150 failed: {len(uc_res['excl_150_failed'])}")
        print(f"      P6 9B readers: extra={len(uc_res['p6_extra'])} missing={len(uc_res['p6_missing'])}")
        if verify_self:
            print(f"      [GATE A - TW UC_SITES SELF-VERIFY] Diffs: {len(uc_res['self_diffs'])} / {uc_res['ref_count']}")
            for d in uc_res["self_diffs"][:10]:
                print("       UC DIFF:", d)
        for f in uc_res["failed_sites"][:20]:
            print("       UC FAILED:", f)
        for u in uc_res["unclassified_imm150"][:20]:
            print("       UNCLASSIFIED imm=150:", u)
        for ef in uc_res["excl_150_failed"][:10]:
            print("       EXCL-150 FAILED:", ef)
        uc_ok = (
            len(uc_res["failed_sites"]) == 0
            and len(uc_res["unclassified_imm150"]) == 0
            and len(uc_res["excl_150_failed"]) == 0
            and len(uc_res["p6_extra"]) == 0
            and len(uc_res["p6_missing"]) == 0
            and len(uc_res["self_diffs"]) == 0
        )
        if emit_uc_path and uc_ok:
            emit_uc_sites_header(uc_res["sites"], emit_uc_path, lang_tag, os.path.basename(tgt_exe))
            print(f"      Emitted uc_sites header: {emit_uc_path}")

    mh_res = None
    mh_ok = True
    if scope == "all" and not skip_mh and ref_mh_sites and os.path.exists(ref_mh_sites):
        t_mh = time.time()
        print("[6/6] Running Stage 5 (Menghuo 273-site offline scanner & verifier)...")
        mh_res = run_stage5_menghuo_sites(ref_pe, tgt_pe, ref_mh_sites, verify_self)
        print(f"      mh_sites done in {time.time()-t_mh:.2f}s | Matched: {mh_res['matched_count']} / {mh_res['ref_count']} "
              f"| ICF-dedup: {len(mh_res['icf_deduped'])} | Absent-0xAA: {len(mh_res['absent_aa_sites'])} "
              f"| ChinaMap-0xAA-missing: {len(mh_res['chinamap_aa_missing'])} | Failed: {len(mh_res['failed_sites'])}")
        if verify_self:
            print(f"      [GATE A - TW MH_SITES SELF-VERIFY] Diffs: {len(mh_res['self_diffs'])} / {mh_res['ref_count']}")
            for d in mh_res["self_diffs"][:10]:
                print("       MH DIFF:", d)
        for f in mh_res["failed_sites"][:30]:
            print("       MH FAILED:", f)
        for cm in mh_res["chinamap_aa_missing"][:20]:
            print("       CHINAMAP 0xAA MISSING:", cm)
        mh_ok = (
            len(mh_res["failed_sites"]) == 0
            and len(mh_res["self_diffs"]) == 0
            and len(mh_res["chinamap_aa_missing"]) == 0
        )
        if emit_mh_path and mh_ok:
            emit_menghuo_sites_header(mh_res["tables"], emit_mh_path, lang_tag, os.path.basename(tgt_exe))
            print(f"      Emitted mh_sites header: {emit_mh_path}")

    if needs_manual:
        print(f"\n--- NEEDS_MANUAL ({len(needs_manual)}, showing up to 40) ---")
        for item in needs_manual[:40]:
            print(" ", item)

    if gate_b_issues:
        print(f"\n--- GATE B ISSUES ({len(gate_b_issues)}, showing up to 40) ---")
        for item in gate_b_issues[:40]:
            print(" ", item)

    if audit_out:
        os.makedirs(os.path.dirname(os.path.abspath(audit_out)), exist_ok=True)
        single_vote_s3a = sorted(
            k for k, rec in audit.items()
            if rec.get("method") == "stage3a" and rec.get("info", {}).get("votes") == 1
        )
        out_obj = {
            "ref_exe": ref_exe,
            "tgt_exe": tgt_exe,
            "scope": scope,
            "total_slots": total,
            "stats": dict(stats),
            "needs_manual_count": len(needs_manual),
            "gate_b_issues_count": len(gate_b_issues),
            "stolen_len_checked": slen_checked,
            "stolen_len_issues": slen_issues,
            "single_vote_stage3a_count": len(single_vote_s3a),
            "single_vote_stage3a_slots": single_vote_s3a,
            "needs_manual": needs_manual,
            "gate_b_issues": gate_b_issues,
            "slots": audit,
        }
        if uc_res is not None:
            out_obj["uc_sites_summary"] = {k: v for k, v in uc_res.items() if k != "sites"}
        if mh_res is not None:
            out_obj["mh_sites_summary"] = {k: v for k, v in mh_res.items() if k != "tables"}
        with open(audit_out, "w", encoding="utf-8", newline="\n") as fp:
            json.dump(out_obj, fp, indent=2, ensure_ascii=False)
        print(f"      Audit JSON written: {audit_out}")

    return (
        len(needs_manual) == 0
        and len(gate_b_issues) == 0
        and len(slen_issues) == 0
        and len(mismatches) == 0
        and uc_ok
        and mh_ok
    )


def main():
    ap = argparse.ArgumentParser(description="SM5/DW6 Multi-EXE Profile Generator")
    ap.add_argument("--ref-exe", default=DEFAULT_REF_EXE)
    ap.add_argument("--ref-profile", default=DEFAULT_REF_PROFILE)
    ap.add_argument("--ref-uc-sites", default=DEFAULT_REF_UC_SITES)
    ap.add_argument("--ref-mh-sites", default=DEFAULT_REF_MH_SITES)
    ap.add_argument("--target-exe", default="")
    ap.add_argument("--verify-self", action="store_true")
    ap.add_argument("--rules", default=DEFAULT_RULES)
    ap.add_argument("--audit-out", default="")
    ap.add_argument("--emit-uc-sites", default="")
    ap.add_argument("--emit-mh-sites", default="")
    ap.add_argument("--lang-tag", default="en")
    ap.add_argument("--scope", choices=("all", "non-content"), default="all")
    ap.add_argument("--skip-uc", action="store_true")
    ap.add_argument("--skip-mh", action="store_true")
    args = ap.parse_args()

    if not args.verify_self and not args.target_exe:
        ap.error("Specify --target-exe or --verify-self")

    ok = run_pipeline(
        ref_exe=args.ref_exe,
        ref_profile=args.ref_profile,
        ref_uc_sites=args.ref_uc_sites,
        ref_mh_sites=args.ref_mh_sites,
        tgt_exe=args.ref_exe if args.verify_self else args.target_exe,
        rules_path=args.rules,
        verify_self=args.verify_self,
        audit_out=args.audit_out or None,
        emit_uc_path=args.emit_uc_sites or None,
        emit_mh_path=args.emit_mh_sites or None,
        lang_tag=args.lang_tag,
        scope=args.scope,
        skip_uc=args.skip_uc,
        skip_mh=args.skip_mh,
    )
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
