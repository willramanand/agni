"""Canonical portable toolchain candidate builder shared by CI and local qualification.

Single source of truth used by both `.github/workflows/portable-qualification.yml`
and `.github/workflows/release.yml` (W04/W08):
  1. Verifies CMake build has AGNI_PORTABLE_FLAVOR=ON.
  2. Stages private host LLVM via scripts/toolchain/stage_host_llvm.py (strict closure).
  3. Prepares clean target sysroot via scripts/build_target_sdk.py --prepare-sysroot-only.
  4. Builds & stages all 11 mandatory vendor providers (12 archives) against that clean sysroot.
  5. Builds complete target SDK via scripts/build_target_sdk.py --vendor-stage ... --require-mandatory-vendors.
  6. Stages portable prefix via scripts/stage_install.py --release --flavor portable.
  7. Packages deterministic archive via scripts/package_release.py --flavor portable --verify-machine --verify-install.
  8. Generates SPDX SBOM via scripts/toolchain/sbom.py matching shipped files.
  9. Writes schema-1 candidate-descriptor.json via scripts/toolchain/candidate_descriptor.py.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
from typing import Any

ROOT = Path(__file__).resolve().parents[2]
TOOLCHAIN_DIR = Path(__file__).resolve().parent
SCRIPTS_DIR = ROOT / "scripts"
for p in (str(TOOLCHAIN_DIR), str(SCRIPTS_DIR)):
    if p not in sys.path:
        sys.path.insert(0, p)

import candidate_descriptor as cd  # noqa: E402

PROFILE_META: dict[str, dict[str, str]] = {
    "linux-x64": {"triple": "x86_64-unknown-linux-gnu", "abi": "sysv", "libc": "glibc"},
    "linux-arm64": {"triple": "aarch64-unknown-linux-gnu", "abi": "aapcs64", "libc": "glibc"},
    "windows-x64-gnu": {"triple": "x86_64-w64-windows-gnu", "abi": "gnu", "libc": "ucrt"},
}


def _run(cmd: list[str], *, cwd: Path = ROOT, env: dict[str, str] | None = None, step: str) -> None:
    print(f"[build_portable_candidate] {step}: {' '.join(cmd)}", flush=True)
    proc = subprocess.run(cmd, cwd=cwd, env=env, text=True)
    if proc.returncode != 0:
        raise RuntimeError(f"step '{step}' failed with exit code {proc.returncode}")


def _git_head() -> str:
    proc = subprocess.run(["git", "rev-parse", "HEAD"], cwd=ROOT, capture_output=True, text=True)
    if proc.returncode == 0 and len(proc.stdout.strip()) == 40:
        return proc.stdout.strip().lower()
    raise RuntimeError("cannot determine full 40-char git HEAD commit; pass --source-commit")


def _check_portable_cmake_cache(build_dir: Path) -> str:
    cache = build_dir / "CMakeCache.txt"
    if not cache.is_file():
        raise RuntimeError(f"missing CMakeCache.txt in {build_dir}")
    text = cache.read_text(encoding="utf-8", errors="replace")
    portable_on = False
    llvm_ver = ""
    for line in text.splitlines():
        if line.startswith("AGNI_PORTABLE_FLAVOR:BOOL="):
            val = line.split("=", 1)[1].strip().upper()
            portable_on = val in ("ON", "1", "TRUE")
        elif line.startswith("AGNI_LLVM_VERSION:"):
            llvm_ver = line.split("=", 1)[1].strip()
    if not portable_on:
        raise RuntimeError(
            f"build directory {build_dir} was NOT configured with -DAGNI_PORTABLE_FLAVOR=ON"
        )
    return llvm_ver


def _sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        while chunk := fh.read(1 << 20):
            h.update(chunk)
    return h.hexdigest()


def build_candidate(args: argparse.Namespace) -> dict[str, Any]:
    profile = args.profile
    if profile not in PROFILE_META:
        raise RuntimeError(f"unsupported portable profile: {profile!r}")
    meta = PROFILE_META[profile]
    version = args.version.strip().lstrip("v")
    source_commit = (args.source_commit or "").strip().lower() or _git_head()
    build_dir = Path(args.build_dir).resolve()
    work_dir = Path(args.work_dir).resolve()
    out_dir = Path(args.out_dir).resolve()
    work_dir.mkdir(parents=True, exist_ok=True)
    out_dir.mkdir(parents=True, exist_ok=True)

    detected_llvm_ver = _check_portable_cmake_cache(build_dir)
    llvm_version = args.llvm_version or detected_llvm_ver or "23"
    compiler_build_id = args.compiler_build_id or f"{version}+{source_commit[:12]}"
    py = sys.executable

    # 1. Stage private host LLVM (strict closure).
    llvm_stage_root = work_dir / "llvm-stage"
    llvm_stage = llvm_stage_root / "lib" / "agni" / "llvm"
    if args.reuse_llvm_stage and (llvm_stage / "bin").is_dir():
        print(f"[build_portable_candidate] reusing existing LLVM stage: {llvm_stage}", flush=True)
    else:
        if llvm_stage_root.exists():
            shutil.rmtree(llvm_stage_root)
        if not args.llvm_root:
            raise RuntimeError("--llvm-root is required when staging host LLVM")
        llvm_cmd = [
            py, "-IB", str(TOOLCHAIN_DIR / "stage_host_llvm.py"),
            "--llvm-root", str(Path(args.llvm_root).resolve()),
            "--stage", str(llvm_stage_root),
            "--target", profile,
            "--build-id", compiler_build_id,
            "--llvm-version", llvm_version,
            "--materialize-symlinks",
        ]
        if not profile.startswith("windows-"):
            llvm_cmd.extend(["--strip-binaries", "--patch-rpath"])
        if args.pin_key:
            llvm_cmd.extend(["--pin-key", args.pin_key])
        if args.allow_vc_runtime:
            llvm_cmd.append("--allow-vc-runtime")
        for extra_lib in args.extra_shared_lib:
            llvm_cmd.extend(["--extra-shared-lib", extra_lib])
        _run(llvm_cmd, step="stage-host-llvm")

    exe_suffix = ".exe" if profile.startswith("windows-") else ""
    staged_clang = llvm_stage / "bin" / f"clang{exe_suffix}"
    staged_lld = llvm_stage / "bin" / f"ld.lld{exe_suffix}"
    staged_ar = llvm_stage / "bin" / f"llvm-ar{exe_suffix}"
    staged_readelf = llvm_stage / "bin" / f"llvm-readobj{exe_suffix}"
    if not staged_readelf.is_file():
        staged_readelf = Path(args.readelf) if args.readelf else Path(shutil.which("llvm-readelf-23") or shutil.which("llvm-readelf") or shutil.which("llvm-readobj-23") or shutil.which("llvm-readobj") or "llvm-readobj")

    # 2. Prepare clean target sysroot first (vendors MUST build against this exact sysroot).
    clean_sysroot = work_dir / "clean-sysroot"
    if args.reuse_sysroot and (clean_sysroot / "include").is_dir():
        print(f"[build_portable_candidate] reusing existing clean sysroot: {clean_sysroot}", flush=True)
    else:
        sysroot_cmd = [
            py, "-IB", str(SCRIPTS_DIR / "build_target_sdk.py"),
            "--profile", profile,
            "--prepare-sysroot-only",
            "--out-dir", str(clean_sysroot),
            "--overwrite",
        ]
        if args.sysroot_source:
            sysroot_cmd.extend(["--sysroot-source", str(Path(args.sysroot_source).resolve())])
        if args.gcc_lib_dir:
            sysroot_cmd.extend(["--gcc-lib-dir", str(Path(args.gcc_lib_dir).resolve())])
        _run(sysroot_cmd, step="prepare-clean-sysroot")

    # 3. Build & stage all 11 mandatory vendors against the clean target sysroot.
    vendor_env = os.environ.copy()
    if args.llvm_root:
        llvm_bin = str((Path(args.llvm_root).resolve() / "bin"))
        vendor_env["PATH"] = llvm_bin + os.pathsep + vendor_env.get("PATH", "")
    vendor_work_root = work_dir / "vendor-work"
    vendor_target_stage = vendor_work_root / "vendor-stage" / profile
    if args.reuse_vendors and vendor_target_stage.is_dir() and (vendor_target_stage / "aws-lc").is_dir():
        print(f"[build_portable_candidate] reusing existing vendor stage: {vendor_target_stage}", flush=True)
    else:
        vendor_cmd = [
            py, "-IB", str(SCRIPTS_DIR / "stage_vendors.py"),
            str(vendor_work_root),
            "--target", profile,
            "--abi", meta["abi"],
            "--crt", meta["libc"],
            "--sysroot", str(clean_sysroot),
            "--clang", str(staged_clang),
            "--ar", str(staged_ar),
        ]
        if args.vendor_cache:
            vendor_cmd.extend(["--cache", str(Path(args.vendor_cache).resolve())])
        if args.fetch_vendors:
            vendor_cmd.append("--fetch")
        if args.no_vendor_asm:
            vendor_cmd.append("--no-asm")
        _run(vendor_cmd, env=vendor_env, step="build-and-stage-vendors")

    # 4. Assemble complete target SDK with all 11 mandatory vendors verified.
    target_sdk_dir = work_dir / "target-sdk" / profile
    if args.reuse_target_sdk and (target_sdk_dir / "target-sdk.json").is_file() and (target_sdk_dir / "files.json").is_file():
        print(f"[build_portable_candidate] reusing existing target SDK: {target_sdk_dir}", flush=True)
    else:
        sdk_cmd = [
            py, "-IB", str(SCRIPTS_DIR / "build_target_sdk.py"),
            "--profile", profile,
            "--vendor-stage", str(vendor_target_stage),
            "--require-mandatory-vendors",
            "--clang", str(staged_clang),
            "--lld", str(staged_lld),
            "--ar", str(staged_ar),
            "--out-dir", str(target_sdk_dir),
            "--overwrite",
        ]
        if not profile.startswith("windows-"):
            sdk_cmd.extend(["--readelf", str(staged_readelf)])
        if args.sysroot_source:
            sdk_cmd.extend(["--sysroot-source", str(Path(args.sysroot_source).resolve())])
        if args.gcc_lib_dir:
            sdk_cmd.extend(["--gcc-lib-dir", str(Path(args.gcc_lib_dir).resolve())])
        if args.libc_version:
            sdk_cmd.extend(["--libc-version", args.libc_version])
        _run(sdk_cmd, step="build-target-sdk")

    # 5. Stage portable install prefix (--release --flavor portable).
    staged_prefix = work_dir / "staged-prefix"
    if staged_prefix.exists():
        shutil.rmtree(staged_prefix)
    stage_cmd = [
        py, "-IB", str(SCRIPTS_DIR / "stage_install.py"),
        args.cmake,
        str(build_dir),
        str(staged_prefix),
        "--release",
        "--flavor", "portable",
        "--target", profile,
        "--version", version,
        "--compiler-build-id", compiler_build_id,
        "--llvm-version", llvm_version,
        "--llvm-stage", str(llvm_stage),
        "--target-sdk", str(target_sdk_dir),
    ]
    if args.config:
        stage_cmd.extend(["--config", args.config])
    _run(stage_cmd, step="stage-portable-install")

    # 6. Package deterministic archive + --verify-machine + --verify-install.
    checksum_file = out_dir / "SHA256SUMS-portable.txt"
    pkg_cmd = [
        py, "-IB", str(SCRIPTS_DIR / "package_release.py"),
        "--staged-dir", str(staged_prefix),
        "--flavor", "portable",
        "--target", profile,
        "--version", version,
        "--out-dir", str(out_dir),
        "--checksum-file", str(checksum_file),
        "--verify-machine",
        "--verify-install",
    ]
    _run(pkg_cmd, step="package-portable-archive")

    # Locate produced archive from checksum file.
    archive_name = ""
    for line in checksum_file.read_text(encoding="utf-8").splitlines():
        parts = line.strip().split(None, 1)
        if len(parts) == 2 and f"-portable-" in parts[1]:
            archive_name = parts[1].strip()
    if not archive_name or not (out_dir / archive_name).is_file():
        raise RuntimeError(f"packaged portable archive not found under {out_dir}")
    archive_path = out_dir / archive_name

    # 7. Generate SPDX SBOM + NOTICE.txt matching shipped bits.
    sbom_cmd = [
        py, "-IB", str(TOOLCHAIN_DIR / "sbom.py"),
        "--out-dir", str(out_dir),
        "--release-id", f"{version}-portable-{profile}",
        "--target-sdk", str(target_sdk_dir),
    ]
    if (TOOLCHAIN_DIR / "sbom.py").is_file():
        _run(sbom_cmd, step="generate-sbom")

    # 8. Build and write schema-1 candidate descriptor.
    plan = cd.load_release_plan()
    run_id = os.environ.get("GITHUB_RUN_ID", "")
    run_att = os.environ.get("GITHUB_RUN_ATTEMPT", "")
    workflow_run = f"{run_id}:{run_att}" if run_id and run_att else (run_id or "local")
    descriptor = cd.build_descriptor(
        release_version=version,
        source_commit=source_commit,
        workflow_run=workflow_run,
        profile=profile,
        archive_path=archive_path,
        staged_root=staged_prefix,
        plan=plan,
        repo_root=ROOT,
        flavor="portable",
    )
    desc_path = out_dir / f"candidate-descriptor-{profile}.json"
    desc_path.write_text(json.dumps(descriptor, indent=2, sort_keys=True) + "\n", encoding="utf-8", newline="\n")
    print(
        f"[build_portable_candidate] DONE: archive={archive_path.name} "
        f"sha256={descriptor['archive']['sha256'][:16]}... "
        f"size={descriptor['archive'].get('bytes', descriptor['archive'].get('sizeBytes', 0))} bytes -> {desc_path}",
        flush=True,
    )
    return descriptor


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--profile", required=True, choices=sorted(PROFILE_META))
    p.add_argument("--version", required=True)
    p.add_argument("--source-commit", default="")
    p.add_argument("--compiler-build-id", default="")
    p.add_argument("--llvm-version", default="")
    p.add_argument("--cmake", default="cmake")
    p.add_argument("--config", default="")
    p.add_argument("--build-dir", required=True)
    p.add_argument("--work-dir", required=True)
    p.add_argument("--out-dir", required=True)
    p.add_argument("--llvm-root", default="")
    p.add_argument("--pin-key", default="release")
    p.add_argument("--allow-vc-runtime", action="store_true")
    p.add_argument("--extra-shared-lib", action="append", default=[])
    p.add_argument("--readelf", default="")
    p.add_argument("--sysroot-source", default="")
    p.add_argument("--gcc-lib-dir", default="")
    p.add_argument("--libc-version", default="")
    p.add_argument("--vendor-cache", default="")
    p.add_argument("--fetch-vendors", action="store_true")
    p.add_argument("--no-vendor-asm", action="store_true")
    p.add_argument("--reuse-llvm-stage", action="store_true")
    p.add_argument("--reuse-sysroot", action="store_true")
    p.add_argument("--reuse-vendors", action="store_true")
    p.add_argument("--reuse-target-sdk", action="store_true")
    p.add_argument("--job-name", default="")
    return p.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    try:
        build_candidate(parse_args(argv))
        return 0
    except Exception as exc:  # noqa: BLE001
        print(f"build_portable_candidate: ERROR: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
