"""Package a staged Agni toolchain install tree into a release archive + SHA256SUMS.txt.

Archive layout (extracted directly into an install prefix such as %LOCALAPPDATA%\\agni
or ~/.local/share/agni):
  bin/agni(.exe)
  bin/agnic(.exe)
  bin/fmt-cx(.exe)   (when present in staged tree)
  stdlib/...
  lib/...            (when present in staged tree)
  share/...          (when present in staged tree)

Usage:
  python scripts/package_release.py --staged-dir build/stage --version 0.5.0 --out-dir dist
  python scripts/package_release.py build/stage --version v0.5.0 --target linux-x64
"""

from __future__ import annotations

import argparse
import hashlib
import os
from pathlib import Path
import platform
import sys
import tarfile
import zipfile

SKIP_NAMES = {"__pycache__", ".DS_Store", "Thumbs.db"}
SKIP_SUFFIXES = {".pyc", ".pyo", ".old", ".tmp"}


def detect_target() -> str:
    machine = platform.machine().lower()
    if machine in ("x86_64", "amd64", "x64"):
        arch = "x64"
    elif machine in ("arm64", "aarch64"):
        arch = "arm64"
    else:
        arch = machine

    if sys.platform.startswith("win"):
        return f"windows-{arch}"
    if sys.platform == "darwin":
        return f"macos-{arch}"
    if sys.platform.startswith("linux"):
        return f"linux-{arch}"
    raise ValueError(f"Unsupported host platform: {sys.platform} ({machine})")


def normalize_version(raw: str) -> str:
    ver = raw.strip()
    if ver.startswith("v"):
        ver = ver[1:]
    if not ver:
        raise ValueError("Version must not be empty")
    return ver


def should_skip(path: Path) -> bool:
    return path.name in SKIP_NAMES or path.suffix.lower() in SKIP_SUFFIXES


def collect_tree_files(root: Path, arc_prefix: str) -> list[tuple[Path, str]]:
    if not root.is_dir():
        return []
    entries: list[tuple[Path, str]] = []
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames[:] = sorted(d for d in dirnames if d not in SKIP_NAMES)
        current = Path(dirpath)
        for name in sorted(filenames):
            file_path = current / name
            if should_skip(file_path):
                continue
            rel = file_path.relative_to(root).as_posix()
            entries.append((file_path, f"{arc_prefix}/{rel}"))
    return entries


def build_archive_entries(staged_dir: Path, stdlib_dir: Path | None, is_windows: bool) -> list[tuple[Path, str]]:
    exe_suffix = ".exe" if is_windows else ""
    required_bins = [f"agni{exe_suffix}", f"agnic{exe_suffix}"]
    bin_dir = staged_dir / "bin"
    for req in required_bins:
        if not (bin_dir / req).is_file():
            raise FileNotFoundError(f"Required binary missing from staged tree: {bin_dir / req}")

    entries: list[tuple[Path, str]] = []
    entries.extend(collect_tree_files(bin_dir, "bin"))

    staged_stdlib = staged_dir / "stdlib"
    resolved_stdlib = staged_stdlib if staged_stdlib.is_dir() else stdlib_dir
    if not resolved_stdlib or not resolved_stdlib.is_dir():
        raise FileNotFoundError(
            "stdlib directory not found in staged tree and --stdlib-dir was not resolved"
        )
    entries.extend(collect_tree_files(resolved_stdlib, "stdlib"))

    for optional_dir in ("lib", "share"):
        candidate = staged_dir / optional_dir
        if candidate.is_dir():
            entries.extend(collect_tree_files(candidate, optional_dir))

    entries.sort(key=lambda item: item[1])
    return entries


def write_zip(archive_path: Path, entries: list[tuple[Path, str]]) -> None:
    with zipfile.ZipFile(archive_path, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=9) as zf:
        for src_path, arcname in entries:
            zf.write(src_path, arcname=arcname)


def write_tar_gz(archive_path: Path, entries: list[tuple[Path, str]]) -> None:
    with tarfile.open(archive_path, "w:gz") as tf:
        for src_path, arcname in entries:
            if src_path.is_symlink():
                info = tf.gettarinfo(str(src_path), arcname=arcname)
                tf.addfile(info)
                continue
            info = tf.gettarinfo(str(src_path), arcname=arcname)
            info.uid = 0
            info.gid = 0
            info.uname = "root"
            info.gname = "root"
            if arcname.startswith("bin/"):
                info.mode = 0o755
            else:
                info.mode = 0o755 if os.access(src_path, os.X_OK) else 0o644
            with src_path.open("rb") as fh:
                tf.addfile(info, fileobj=fh)


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as fh:
        while chunk := fh.read(1024 * 1024):
            digest.update(chunk)
    return digest.hexdigest()


def update_checksums(checksum_path: Path, filename: str, digest: str) -> None:
    lines: list[str] = []
    if checksum_path.is_file():
        for raw_line in checksum_path.read_text(encoding="utf-8").splitlines():
            stripped = raw_line.strip()
            if not stripped:
                continue
            parts = stripped.split(None, 1)
            if len(parts) == 2 and parts[1].strip() == filename:
                continue
            lines.append(stripped)
    lines.append(f"{digest}  {filename}")
    checksum_path.parent.mkdir(parents=True, exist_ok=True)
    checksum_path.write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")


def main() -> int:
    parser = argparse.ArgumentParser(description="Package a staged Agni toolchain release archive.")
    parser.add_argument("staged_pos", nargs="?", help="Path to staged install directory")
    parser.add_argument("--staged-dir", dest="staged_flag", help="Path to staged install directory")
    parser.add_argument("--version", required=True, help="Release version (e.g. 0.5.0 or v0.5.0)")
    parser.add_argument("--target", default="", help="Target triple (windows-x64, linux-x64, macos-arm64, macos-x64)")
    parser.add_argument("--out-dir", default=".", help="Output directory for archive and SHA256SUMS.txt")
    parser.add_argument("--stdlib-dir", default="", help="Fallback path to stdlib/ if not inside staged dir")
    parser.add_argument("--checksum-file", default="", help="Checksum file path (default: <out-dir>/SHA256SUMS.txt)")
    args = parser.parse_args()

    raw_staged = args.staged_flag or args.staged_pos
    if not raw_staged:
        parser.error("Provide staged install directory via positional arg or --staged-dir")

    staged_dir = Path(raw_staged).resolve()
    if not staged_dir.is_dir():
        sys.stderr.write(f"error: staged directory does not exist: {staged_dir}\n")
        return 2

    version = normalize_version(args.version)
    target = args.target.strip() or detect_target()
    is_windows = target.startswith("windows-")

    repo_stdlib = Path(__file__).resolve().parent.parent / "stdlib"
    stdlib_dir = Path(args.stdlib_dir).resolve() if args.stdlib_dir else (repo_stdlib if repo_stdlib.is_dir() else None)

    out_dir = Path(args.out_dir).resolve()
    out_dir.mkdir(parents=True, exist_ok=True)

    ext = "zip" if is_windows else "tar.gz"
    archive_name = f"agni-{version}-{target}.{ext}"
    archive_path = out_dir / archive_name

    entries = build_archive_entries(staged_dir, stdlib_dir, is_windows=is_windows)
    if is_windows:
        write_zip(archive_path, entries)
    else:
        write_tar_gz(archive_path, entries)

    digest = sha256_file(archive_path)
    checksum_path = Path(args.checksum_file).resolve() if args.checksum_file else (out_dir / "SHA256SUMS.txt")
    update_checksums(checksum_path, archive_name, digest)

    print(f"Packaged {archive_path} ({len(entries)} files)")
    print(f"SHA256 {digest}  {archive_name} -> {checksum_path}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
