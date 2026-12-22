#!/usr/bin/env python3
"""
tools/package_release.py - Core Release Package Builder for SM5MOD

Packages the zero-config Core Release (dinput8.dll + _sm5mod/ runtime binaries,
configs, translations, presets, and bilingual READMEs) into an extract-and-play
ZIP archive with SHA-256 checksum and strict pre-release sanity gates.

Usage:
    python tools\\package_release.py
    python tools\\package_release.py --with-builder
    python tools\\package_release.py --build
    python tools\\package_release.py --tag v0.2.3
"""

from __future__ import annotations

import argparse
import hashlib
import os
import re
import subprocess
import sys
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

ALLOWED_PROXY_IAT = {"kernel32.dll", "msvcrt.dll"}
ALLOWED_MOD_IAT = {"kernel32.dll", "msvcrt.dll", "user32.dll", "gdi32.dll"}
FORBIDDEN_HOST64_IAT = {"vcruntime140.dll", "vcruntime140_1.dll", "msvcp140.dll"}

FORBIDDEN_PATH_PATTERNS = [
    re.compile(r"[A-Za-z]:[\\/]+(?:Games|Users|App_share|CondaEnvs)", re.IGNORECASE),
    re.compile(r"(?:^|[=/\\])_(?:hdmod|portmod|mediamod|gfxmod|resmod)(?:[\\/]|$)", re.IGNORECASE | re.MULTILINE),
]

AUDIT_TEXT_EXTENSIONS = {
    ".ini", ".py", ".bat", ".md", ".txt",
    ".json", ".toml", ".yml", ".yaml", ".cfg", ".ps1", ".cmd", ".sh",
}

FORBIDDEN_ASSET_EXTENSIONS = {
    ".portpak", ".sm5pak", ".g1l", ".iso", ".dec", ".cso", ".chd",
    ".edat", ".sfo", ".pkg", ".g1t", ".g1m", ".at3", ".at9", ".adx", ".awb", ".acb",
    ".mp4", ".wmv", ".avi", ".bin", ".idx", ".pth", ".pt", ".ckpt", ".safetensors", ".onnx",
    ".wav", ".ogg", ".dds", ".png", ".jpg", ".bmp",
    ".ttf", ".otf", ".ttc", ".i64", ".idb",
}

FORBIDDEN_ARCNAME_PREFIXES = (
    "_sm5mod/packs/",
    "_sm5mod/packs_tw/",
    "_sm5mod/packs_en/",
    "_sm5mod/movies_tw/",
    "_sm5mod/movies_en/",
    "_sm5mod/work/",
    "_sm5mod/logs/",
)


def read_version_from_header() -> str:
    hdr = ROOT / "src" / "core" / "sm5_core.h"
    text = hdr.read_text(encoding="utf-8")
    m = re.search(r'#define\s+SM5_MOD_VERSION_STR\s+"([^"]+)"', text)
    if not m:
        raise RuntimeError(f"SM5_MOD_VERSION_STR not found in {hdr}")
    return m.group(1).strip()


def run_build(build_host64: bool) -> None:
    print("=== Running build.bat ===")
    res = subprocess.run(["cmd", "/c", str(ROOT / "build.bat")], cwd=str(ROOT))
    if res.returncode != 0:
        raise RuntimeError(f"build.bat failed with exit code {res.returncode}")

    if build_host64:
        print("\n=== Running host64\\build_host64.bat ===")
        res2 = subprocess.run(
            ["cmd", "/c", str(ROOT / "host64" / "build_host64.bat")],
            cwd=str(ROOT / "host64"),
        )
        if res2.returncode != 0:
            raise RuntimeError(f"host64\\build_host64.bat failed with exit code {res2.returncode}")


def check_pe_binaries() -> None:
    try:
        import pefile  # type: ignore
    except ImportError:
        print("[WARN] pefile not installed; skipping PE architecture & IAT verification.")
        return

    def inspect_pe(rel_path: str) -> tuple[int, set[str]]:
        p = ROOT / rel_path
        if not p.is_file():
            raise FileNotFoundError(f"Required binary missing: {p}")
        pe = pefile.PE(str(p), fast_load=True)
        try:
            pe.parse_data_directories(
                directories=[pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_IMPORT"]]
            )
            machine = pe.FILE_HEADER.Machine
            imports: set[str] = set()
            if hasattr(pe, "DIRECTORY_ENTRY_IMPORT"):
                for entry in pe.DIRECTORY_ENTRY_IMPORT:
                    imports.add(entry.dll.decode("ascii", errors="ignore").lower())
            return machine, imports
        finally:
            pe.close()

    IMAGE_FILE_MACHINE_I386 = 0x014C
    IMAGE_FILE_MACHINE_AMD64 = 0x8664

    m_proxy, iat_proxy = inspect_pe("dinput8.dll")
    if m_proxy != IMAGE_FILE_MACHINE_I386:
        raise RuntimeError(f"dinput8.dll must be x86 (0x14C), got 0x{m_proxy:X}")
    extra = iat_proxy - ALLOWED_PROXY_IAT
    if extra:
        raise RuntimeError(f"dinput8.dll has unexpected static imports: {sorted(extra)}")

    m_mod, iat_mod = inspect_pe("sm5mod.dll")
    if m_mod != IMAGE_FILE_MACHINE_I386:
        raise RuntimeError(f"sm5mod.dll must be x86 (0x14C), got 0x{m_mod:X}")
    extra = iat_mod - ALLOWED_MOD_IAT
    if extra:
        raise RuntimeError(f"sm5mod.dll has unexpected static imports: {sorted(extra)}")

    m_codecs, _ = inspect_pe("sm5codecs.dll")
    if m_codecs != IMAGE_FILE_MACHINE_I386:
        raise RuntimeError(f"sm5codecs.dll must be x86 (0x14C), got 0x{m_codecs:X}")

    m_host, iat_host = inspect_pe("sm5dlss_host64.exe")
    if m_host != IMAGE_FILE_MACHINE_AMD64:
        raise RuntimeError(f"sm5dlss_host64.exe must be x64 (0x8664), got 0x{m_host:X}")
    bad_crt = iat_host & FORBIDDEN_HOST64_IAT
    if bad_crt:
        raise RuntimeError(
            f"sm5dlss_host64.exe dynamically imports VC++ runtime {sorted(bad_crt)}; "
            "rebuild with static /MT."
        )

    print("[OK] PE architecture & static IAT gates passed.")


def collect_core_files() -> list[tuple[Path, str]]:
    """Return list of (source_path, archive_arcname) pairs."""
    items: list[tuple[Path, str]] = []

    def add_required(src_rel: str, arcname: str) -> None:
        src = ROOT / src_rel
        if not src.is_file():
            raise FileNotFoundError(f"Required release file missing: {src}")
        items.append((src, arcname))

    # Game root proxy loader & top-level user docs
    add_required("dinput8.dll", "dinput8.dll")
    add_required("README.md", "README.md")
    add_required("README.zh-CN.md", "README.zh-CN.md")

    # Optional legal/release docs if present at repo root
    for doc_name in ("LICENSE", "CHANGELOG.md", "THIRD_PARTY_NOTICES.md"):
        p = ROOT / doc_name
        if p.is_file():
            items.append((p, doc_name))

    # _sm5mod core binaries
    add_required("sm5mod.dll", "_sm5mod/sm5mod.dll")
    add_required("sm5codecs.dll", "_sm5mod/sm5codecs.dll")
    add_required("sm5dlss_host64.exe", "_sm5mod/sm5dlss_host64.exe")

    # Overlay translations (exclude translator template.ini)
    lang_dir = ROOT / "config" / "lang"
    lang_files = sorted(
        p for p in lang_dir.glob("*.ini") if p.name.lower() != "template.ini"
    )
    if not lang_files:
        raise RuntimeError(f"No translation files found in {lang_dir}")
    for p in lang_files:
        items.append((p, f"_sm5mod/config/lang/{p.name}"))

    # Quality presets
    presets_dir = ROOT / "config" / "presets"
    preset_files = sorted(presets_dir.glob("*.ini"))
    if not preset_files:
        raise RuntimeError(f"No preset files found in {presets_dir}")
    for p in preset_files:
        items.append((p, f"_sm5mod/config/presets/{p.name}"))

    return items


def collect_builder_files() -> list[tuple[Path, str]]:
    """Collect public PortMod self-builder scripts, launcher, requirements, and bilingual guide."""
    items: list[tuple[Path, str]] = []

    def add_required(src_rel: str, arcname: str) -> None:
        src = ROOT / src_rel
        if not src.is_file():
            raise FileNotFoundError(f"Required builder file missing: {src}")
        items.append((src, arcname))

    add_required("tools/build_portmod.bat", "_sm5mod/tools/build_portmod.bat")
    add_required("tools/port_assets/requirements.txt", "_sm5mod/tools/port_assets/requirements.txt")
    guide_src = ROOT / "docs" / "PORTMOD_BUILD_GUIDE.md"
    if guide_src.is_file():
        items.append((guide_src, "_sm5mod/docs/PORTMOD_BUILD_GUIDE.md"))

    port_assets_dir = ROOT / "tools" / "port_assets"
    py_files = sorted(
        p for p in port_assets_dir.glob("*.py")
        if not p.name.lower().startswith("test_") and not p.name.lower().endswith("_test.py")
    )
    if not py_files:
        raise RuntimeError(f"No builder Python scripts found in {port_assets_dir}")
    for p in py_files:
        items.append((p, f"_sm5mod/tools/port_assets/{p.name}"))

    return items


def audit_packaged_files(items: list[tuple[Path, str]]) -> None:
    forbidden_names = {
        "sm5mod.ini",
        "stage_profiles.ini",
        "sm5mod.local.ini",
        "template.ini",
    }
    audited_text = 0
    for src, arcname in items:
        low_name = src.name.lower()
        low_arc = arcname.replace("\\", "/").lower()
        suffix = src.suffix.lower()

        if low_name in forbidden_names or low_name.endswith((".local.ini", ".log", ".dmp", ".pyc")):
            raise RuntimeError(f"Forbidden runtime/dev file in release list: {arcname}")

        if suffix in FORBIDDEN_ASSET_EXTENSIONS or any(low_arc.startswith(p) for p in FORBIDDEN_ARCNAME_PREFIXES):
            raise RuntimeError(f"Forbidden copyrighted/generated asset in release list: {arcname}")

        if suffix in AUDIT_TEXT_EXTENSIONS:
            audited_text += 1
            text = src.read_text(encoding="utf-8", errors="replace")
            for pat in FORBIDDEN_PATH_PATTERNS:
                m = pat.search(text)
                if m:
                    raise RuntimeError(
                        f"Hardcoded dev path '{m.group(0)}' found in {src.relative_to(ROOT)}"
                    )

    print(
        f"[OK] Audited {len(items)} release files ({audited_text} text/script files scanned; "
        "0 hardcoded dev paths, 0 copyrighted assets)."
    )


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def build_zip(items: list[tuple[Path, str]], out_zip: Path, *, with_builder: bool = False) -> None:
    out_zip.parent.mkdir(parents=True, exist_ok=True)
    tmp_zip = out_zip.with_suffix(".zip.tmp")
    if tmp_zip.exists():
        tmp_zip.unlink()

    try:
        with zipfile.ZipFile(
            tmp_zip, mode="w", compression=zipfile.ZIP_DEFLATED, compresslevel=9
        ) as zf:
            for src, arcname in items:
                if arcname in ("README.md", "README.zh-CN.md"):
                    # Keep GitHub repo link `docs/PORTMOD_BUILD_GUIDE.md` valid while rewriting
                    # extracted ZIP-root READMEs to the local guide (with-builder) or GitHub URL (core-only).
                    txt = src.read_text(encoding="utf-8")
                    target_guide = (
                        "(_sm5mod/docs/PORTMOD_BUILD_GUIDE.md)"
                        if with_builder
                        else "(https://github.com/wxhwz/sm5mod/blob/master/docs/PORTMOD_BUILD_GUIDE.md)"
                    )
                    txt = txt.replace("(docs/PORTMOD_BUILD_GUIDE.md)", target_guide)
                    zf.writestr(arcname, txt.encode("utf-8"))
                else:
                    zf.write(src, arcname=arcname)
        os.replace(tmp_zip, out_zip)
    except Exception:
        if tmp_zip.exists():
            tmp_zip.unlink()
        raise


def main() -> int:
    ap = argparse.ArgumentParser(description="Build SM5MOD Core Release ZIP package")
    ap.add_argument(
        "--tag",
        default="",
        help="Override release tag (default: v<SM5_MOD_VERSION_STR> from sm5_core.h)",
    )
    ap.add_argument(
        "--out-dir",
        default="dist",
        help="Output directory relative to repo root (default: dist)",
    )
    ap.add_argument(
        "--build",
        action="store_true",
        help="Run build.bat before packaging",
    )
    ap.add_argument(
        "--build-host64",
        action="store_true",
        help="Also rebuild host64\\sm5dlss_host64.exe (requires --build and VS2022)",
    )
    ap.add_argument(
        "--with-builder",
        action="store_true",
        help="Also bundle the public 2-3 ISO PortMod self-builder scripts, launcher, requirements, and bilingual guide",
    )
    args = ap.parse_args()

    version = read_version_from_header()
    tag = args.tag.strip() if args.tag.strip() else f"v{version}"
    if not tag.startswith("v"):
        tag = f"v{tag}"

    if args.build:
        run_build(args.build_host64)

    check_pe_binaries()
    items = collect_core_files()
    if args.with_builder:
        items.extend(collect_builder_files())
    audit_packaged_files(items)

    out_dir = Path(args.out_dir)
    if not out_dir.is_absolute():
        out_dir = ROOT / out_dir

    zip_name = f"SM5MOD-{tag}-core-with-builder.zip" if args.with_builder else f"SM5MOD-{tag}-core.zip"
    out_zip = out_dir / zip_name
    build_zip(items, out_zip, with_builder=args.with_builder)

    digest = sha256_file(out_zip)
    sha_file = out_dir / f"{zip_name}.sha256"
    sha_file.write_text(f"{digest}  {zip_name}\n", encoding="utf-8")

    print("\n=== Core Package Contents ===")
    total_raw = 0
    for src, arcname in items:
        sz = src.stat().st_size
        total_raw += sz
        print(f"  {sz / 1024:8.1f} KB  {arcname}")

    zip_sz = out_zip.stat().st_size
    print(f"\n=== Release Ready ===")
    print(f"  Archive : {out_zip}")
    print(f"  Size    : {zip_sz / (1024 * 1024):.2f} MB (uncompressed {total_raw / (1024 * 1024):.2f} MB)")
    print(f"  SHA-256 : {digest}")
    print(f"  Checksum: {sha_file}")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except Exception as exc:
        print(f"[ERR] {exc}", file=sys.stderr)
        sys.exit(1)
