"""Package a staged Agni toolchain install tree into a release archive + SHA256SUMS.txt.

Archive layout (extracted directly into an install prefix such as %LOCALAPPDATA%\\agni
or ~/.local/share/agni):
  bin/agni(.exe)
  share/agni/stdlib/std/...
  share/agni/debug/...
  share/licenses/agni/...
  lib/agni/vendor/...

Usage:
  python scripts/package_release.py --staged-dir build/stage --version 0.5.0 --out-dir dist
  python scripts/package_release.py build/stage --version v0.5.0 --target linux-x64
"""

from __future__ import annotations

import argparse
import gzip
import hashlib
import io
import os
from pathlib import Path
import platform
import subprocess
import sys
import tarfile
import tempfile
import zipfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
import build_target_sdk  # noqa: E402
from release_payload import (  # noqa: E402
    SUPPORTED_HOST_TARGETS,
    host_archive_name,
    staged_files,
    target_is_windows,
    target_sdk_archive_name,
    verify_archive,
)
import stage_install  # noqa: E402
import vendor_c  # noqa: E402
import verify_target_sdk  # noqa: E402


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


def write_zip(archive_path: Path, entries: list[tuple[Path, str]]) -> None:
    with zipfile.ZipFile(archive_path, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=9) as zf:
        for src_path, arcname in entries:
            info = zipfile.ZipInfo(filename=arcname, date_time=(1980, 1, 1, 0, 0, 0))
            info.compress_type = zipfile.ZIP_DEFLATED
            info.external_attr = 0o100644 << 16
            zf.writestr(info, src_path.read_bytes(), compress_type=zipfile.ZIP_DEFLATED, compresslevel=9)


def write_tar_gz(archive_path: Path, entries: list[tuple[Path, str]]) -> None:
    with archive_path.open("wb") as raw_out:
        with gzip.GzipFile(filename="", mode="wb", fileobj=raw_out, compresslevel=9, mtime=0) as gz:
            with tarfile.open(fileobj=gz, mode="w", format=tarfile.PAX_FORMAT) as tf:
                for src_path, arcname in entries:
                    data = src_path.read_bytes()
                    info = tarfile.TarInfo(name=arcname)
                    info.size = len(data)
                    info.mtime = 0
                    info.uid = 0
                    info.gid = 0
                    info.uname = "root"
                    info.gname = "root"
                    if arcname.startswith("bin/"):
                        info.mode = 0o755
                    else:
                        info.mode = 0o755 if os.access(src_path, os.X_OK) else 0o644
                    tf.addfile(info, io.BytesIO(data))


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


def verify_install(candidate: Path, windows: bool, version: str, target: str) -> None:
    """Smoke-test the already verified archive outside the build and staging trees."""
    with tempfile.TemporaryDirectory(prefix="agni release ") as scratch:
        work = Path(scratch)
        prefix = work / "installed tool"
        if windows:
            with zipfile.ZipFile(candidate) as archive:
                archive.extractall(prefix)
        else:
            with tarfile.open(candidate, "r:gz") as archive:
                archive.extractall(prefix, filter="data")
        stage_install.verify(prefix, work, native=True, expected_version=version, target=target)
        print(f"Verified relocated {candidate.name}")


def main() -> int:
    parser = argparse.ArgumentParser(description="Package a staged Agni toolchain release archive.")
    parser.add_argument("staged_pos", nargs="?", help="Path to staged install or SDK directory")
    parser.add_argument("--staged-dir", dest="staged_flag", help="Path to staged install or SDK directory")
    parser.add_argument("--version", required=True, help="Release version (e.g. 0.5.0 or v0.5.0)")
    parser.add_argument(
        "--target",
        default="",
        help=f"Target profile ({', '.join(SUPPORTED_HOST_TARGETS)})",
    )
    parser.add_argument("--kind", choices=("host", "target-sdk"), default="host",
                        help="Archive kind: host toolchain distribution or relocatable target SDK")
    parser.add_argument("--sdk-abi", default="gnu", help="Target SDK ABI tag (default: gnu)")
    parser.add_argument("--out-dir", default=".", help="Output directory for archive and SHA256SUMS.txt")
    parser.add_argument("--checksum-file", default="", help="Checksum file path (default: <out-dir>/SHA256SUMS.txt)")
    parser.add_argument("--verify-machine", action="store_true",
                        help="require executable header machine type to strictly match --target")
    parser.add_argument("--verify-install", action="store_true",
                        help="run a trusted, native archive in a fresh prefix and check its release version")
    args = parser.parse_args()

    raw_staged = args.staged_flag or args.staged_pos
    if not raw_staged:
        parser.error("Provide staged install directory via positional arg or --staged-dir")

    staged_dir = Path(raw_staged).absolute()
    if not staged_dir.is_dir():
        sys.stderr.write(f"error: staged directory does not exist: {staged_dir}\n")
        return 2

    version = normalize_version(args.version)
    target = args.target.strip() or detect_target()
    out_dir = Path(args.out_dir).resolve()
    out_dir.mkdir(parents=True, exist_ok=True)

    if args.kind == "target-sdk":
        if args.verify_install:
            parser.error("--verify-install applies only to --kind host")
        try:
            report = verify_target_sdk.verify_sdk(staged_dir, run_probe=False)
            if report["profile"] != target:
                raise ValueError(
                    f"target SDK profile mismatch: staged SDK is {report['profile']!r}, requested {target!r}"
                )
            archive_name = target_sdk_archive_name(version, target, args.sdk_abi)
            archive_path = out_dir / archive_name
            with tempfile.TemporaryDirectory(dir=out_dir) as scratch:
                candidate = Path(scratch) / archive_name
                build_target_sdk.write_deterministic_tar_gz(staged_dir, candidate)
                candidate.replace(archive_path)
            digest = sha256_file(archive_path)
            checksum_path = Path(args.checksum_file).resolve() if args.checksum_file else (out_dir / "SHA256SUMS.txt")
            update_checksums(checksum_path, archive_name, digest)
            print(f"Packaged target SDK {archive_path} ({report['fileCount']} files)")
            print(f"SHA256 {digest}  {archive_name} -> {checksum_path}")
            return 0
        except (OSError, ValueError, verify_target_sdk.SdkVerifyError, tarfile.TarError) as exc:
            sys.stderr.write(f"error: {exc}\n")
            return 2

    if target not in SUPPORTED_HOST_TARGETS:
        sys.stderr.write(
            f"error: unsupported host target {target!r} (expected one of {', '.join(SUPPORTED_HOST_TARGETS)})\n"
        )
        return 2
    if args.verify_install and target != detect_target():
        parser.error("--verify-install requires a native target")
    is_windows = target_is_windows(target)
    archive_name = host_archive_name(version, target)
    archive_path = out_dir / archive_name

    try:
        entries = staged_files(
            staged_dir,
            is_windows,
            target=target,
            require_binary=args.verify_machine or args.verify_install,
        )
        with tempfile.TemporaryDirectory(dir=out_dir) as scratch:
            candidate = Path(scratch) / archive_name
            if is_windows:
                write_zip(candidate, entries)
            else:
                write_tar_gz(candidate, entries)
            verify_archive(candidate, entries, is_windows)
            if args.verify_install:
                verify_install(candidate, is_windows, version, target)
            candidate.replace(archive_path)
    except (OSError, ValueError, vendor_c.Refused, zipfile.BadZipFile, tarfile.TarError, subprocess.SubprocessError) as exc:
        sys.stderr.write(f"error: {exc}\n")
        return 2

    digest = sha256_file(archive_path)
    checksum_path = Path(args.checksum_file).resolve() if args.checksum_file else (out_dir / "SHA256SUMS.txt")
    update_checksums(checksum_path, archive_name, digest)

    print(f"Packaged {archive_path} ({len(entries)} files)")
    print(f"SHA256 {digest}  {archive_name} -> {checksum_path}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
