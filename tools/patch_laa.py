#!/usr/bin/env python3
"""Lossless Large-Address-Aware (LAA) PE32 patcher for _sm5mod multi-language EXEs.

Copies an input 32-bit PE executable to a new file (always refuses to overwrite
the source EXE), sets IMAGE_FILE_LARGE_ADDRESS_AWARE (0x0020) in COFF
FileHeader.Characteristics, preserves TimeDateStamp verbatim so sm5_exe_detect
continues to match the exact profile, and updates PE OptionalHeader.CheckSum.

Usage:
    python tools/patch_laa.py "path/to/DW6_WIN.exe"
    python tools/patch_laa.py --check "path/to/DW6_WIN.exe"
"""

import argparse
import os
import sys
import pefile

IMAGE_FILE_LARGE_ADDRESS_AWARE = 0x0020


def default_output_path(src: str) -> str:
    root, ext = os.path.splitext(src)
    return f"{root}_laa{ext}"


def main() -> int:
    ap = argparse.ArgumentParser(description="Create a Large-Address-Aware copy of a PE32 game EXE.")
    ap.add_argument("input", nargs="?", default="DW6_WIN.exe",
                    help="Path to source PE32 executable")
    ap.add_argument("-o", "--out", default=None,
                    help="Output executable path (default: <stem>_laa.exe)")
    ap.add_argument("--check", action="store_true",
                    help="Inspect LAA status and PE fingerprint without writing")
    ap.add_argument("--force", action="store_true",
                    help="Overwrite existing output file if present")
    args = ap.parse_args()

    src = os.path.abspath(args.input)
    if not os.path.isfile(src):
        print(f"ERROR: Input file not found: {src}", file=sys.stderr)
        return 1

    pe = pefile.PE(src, fast_load=True)
    if pe.PE_TYPE != pefile.OPTIONAL_HEADER_MAGIC_PE:
        print(f"ERROR: {src} is not a 32-bit PE32 executable (magic=0x{pe.PE_TYPE:X})", file=sys.stderr)
        pe.close()
        return 1

    ts = pe.FILE_HEADER.TimeDateStamp
    ep = pe.OPTIONAL_HEADER.AddressOfEntryPoint
    chars = pe.FILE_HEADER.Characteristics
    is_laa = bool(chars & IMAGE_FILE_LARGE_ADDRESS_AWARE)
    print(f"Input : {src}")
    print(f"Header: TimeDateStamp=0x{ts:08X} EntryPoint=0x{ep:06X} "
          f"Characteristics=0x{chars:04X} LAA={is_laa}")

    if args.check:
        pe.close()
        return 0 if is_laa else 2

    dst = os.path.abspath(args.out) if args.out else default_output_path(src)
    if os.path.normcase(dst) == os.path.normcase(src):
        print("ERROR: Refusing to overwrite original EXE; specify a distinct --out path.", file=sys.stderr)
        pe.close()
        return 1
    if os.path.exists(dst) and not args.force:
        print(f"ERROR: Output already exists: {dst} (use --force to overwrite)", file=sys.stderr)
        pe.close()
        return 1

    pe.FILE_HEADER.Characteristics = chars | IMAGE_FILE_LARGE_ADDRESS_AWARE
    if pe.OPTIONAL_HEADER.CheckSum != 0:
        pe.OPTIONAL_HEADER.CheckSum = pe.generate_checksum()

    pe.write(filename=dst)
    pe.close()

    # Read-back verification
    v = pefile.PE(dst, fast_load=True)
    ok = (
        v.FILE_HEADER.TimeDateStamp == ts
        and bool(v.FILE_HEADER.Characteristics & IMAGE_FILE_LARGE_ADDRESS_AWARE)
    )
    v_chars = v.FILE_HEADER.Characteristics
    v_ts = v.FILE_HEADER.TimeDateStamp
    v.close()

    if not ok:
        print(f"ERROR: Verification failed on {dst}", file=sys.stderr)
        return 1

    print(f"Output: {dst}")
    print(f"Verify: TimeDateStamp=0x{v_ts:08X} Characteristics=0x{v_chars:04X} LAA=True (OK)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
