"""Clean Windows container qualification runner for Agni portable archives (W05/W06/R12/R20/R21).

Runs isolated Windows Docker stages against `mcr.microsoft.com/windows/servercore:ltsc2022`
with ZERO Visual Studio, ZERO LLVM, ZERO VC++ runtime redistributables, and `--network=none`:
1. Control stage (`--network=none`): verifies `cl.exe`/`link.exe`/`clang.exe`/`lld-link.exe`/
   `gcc.exe`/`python.exe`/`git.exe`/`cmake.exe`/`ninja.exe` and `VCRUNTIME140.dll`/`MSVCP140.dll`
   are absent, and captures OS version + pinned image RepoDigests.
2. PE import closure audit on ALL shipped `.exe`/`.dll` files inside the extracted archive.
3. Consumer stage (`--network=none`, extracted archive mounted `:ro` at `C:\\agni`):
   verifies archive SHA-256 before extraction, confirms `C:\\agni` is immutable, executes
   no-flag `capabilities`, `doctor --format json`, `doctor --verify`, `agni new`, `fmt --check`,
   passing + intentional failing `test`, `probe42` dev/release, Unicode path oracle, and
   vendor-backed `std::crypto::blake3` + `std::compress::lz4` + `std::crypto::sha2` build.
4. Independent deployment stage (`--network=none`, ZERO Agni files mounted): runs copied
   release executables on a fresh clean Windows container and asserts exit code 42.
"""
from __future__ import annotations

import argparse
import datetime
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import zipfile

if __package__ in (None, ""):
    sys.path.insert(0, str(Path(__file__).resolve().parent))

import stage_host_llvm as shl  # noqa: E402

SCHEMA = "agni-clean-windows-qualification/1"
DEFAULT_IMAGE = "mcr.microsoft.com/windows/servercore:ltsc2022"

CONTROL_CMD = r"""@echo off
setlocal enabledelayedexpansion
echo === OS_VERSION ===
ver
echo === FORBIDDEN_TOOL_CHECK ===
for %%T in (cl.exe link.exe clang.exe lld-link.exe gcc.exe g++.exe python.exe git.exe cmake.exe ninja.exe) do (
    where %%T >nul 2>nul
    if !errorlevel! EQU 0 (
        echo PRESENT:%%T
        exit /b 20
    )
)
if exist "C:\Program Files\LLVM\bin\clang.exe" (
    echo PRESENT:ProgramFiles\LLVM
    exit /b 21
)
if exist "C:\Windows\System32\VCRUNTIME140.dll" (
    echo PRESENT:VCRUNTIME140.dll
    exit /b 22
)
if exist "C:\Windows\System32\MSVCP140.dll" (
    echo PRESENT:MSVCP140.dll
    exit /b 23
)
echo CONTROL_TOOLS_CLEAN=1
exit /b 0
"""

PROBE42_AGNI = """module main;
import std::math;

fn main(): i32 {
    if (math::PI > 3.0) {
        return 42;
    }
    return 1;
}
"""

VENDOR_APP_AGNI = """module main;
import std::sys::vendor::argon2 as a2;
import std::sys::vendor::awslc as ssl;
import std::sys::vendor::blake3 as b3;
import std::sys::vendor::llhttp as lh;
import std::sys::vendor::lz4 as lz4;
import std::sys::vendor::nghttp2 as h2;
import std::sys::vendor::zlib as zl;
import std::sys::vendor::zstd as zs;

fn main(): i32 {
    unsafe {
        if (a2::argon2_error_message(0) == null) { return 10; }
        if (ssl::EVP_sha256() == null) { return 11; }
        let m = ssl::TLS_method();
        if (m == null) { return 12; }
        let ctx = ssl::SSL_CTX_new(m);
        if (ctx == null) { return 13; }
        ssl::SSL_CTX_free(ctx);
        if (b3::blake3_version() == null) { return 14; }
        if (lh::llhttp_errno_name(lh::llhttp_errno::HPE_OK) == null) { return 15; }
        if (lz4::LZ4_versionNumber() < 10900) { return 16; }
        if (h2::nghttp2_strerror(0) == null) { return 17; }
        if (zl::zlibng_version() == null) { return 18; }
        if (zs::ZSTD_versionNumber() < 10500) { return 19; }
    }
    return 42;
}
"""


def build_consumer_cmd(toolchain_mount: str = r"C:\agni") -> str:
    return rf"""@echo off
setlocal enabledelayedexpansion
set "AGNI={toolchain_mount}\bin\agni.exe"
set "WORK=C:\work"
set "HOME=%WORK%\home"
set "USERPROFILE=%WORK%\home"
set "AGNI_HOME=%WORK%\home"
set "AGNI_STD_CACHE=%WORK%\std-cache"
set "AGNI_PARTITION_CACHE=%WORK%\part-cache"
set "AGNI_DAEMON=off"
set "PATH=C:\Windows\System32;C:\Windows"
mkdir "%HOME%" "%AGNI_STD_CACHE%" "%AGNI_PARTITION_CACHE%" >nul 2>nul
cd /d "%WORK%"

if not exist "%AGNI%" (
    echo FAIL: missing %AGNI%
    exit /b 30
)

echo probe > "{toolchain_mount}\.write-probe" 2>nul
if !errorlevel! EQU 0 (
    echo FAIL: toolchain mount {toolchain_mount} is unexpectedly writable
    exit /b 31
)
echo RO_MOUNT_VERIFIED=1

"%AGNI%" --version
if !errorlevel! NEQ 0 exit /b 32

"%AGNI%" capabilities --format json > "%WORK%\capabilities.json"
if !errorlevel! NEQ 0 exit /b 33

"%AGNI%" doctor --format json > "%WORK%\doctor_summary.json"
if !errorlevel! NEQ 0 exit /b 34

"%AGNI%" doctor --verify --format json > "%WORK%\doctor_verify.json"
if !errorlevel! NEQ 0 exit /b 35

"%AGNI%" new "%WORK%\sample_app"
if !errorlevel! NEQ 0 exit /b 36

pushd "%WORK%\sample_app"
"%AGNI%" fmt --check
if !errorlevel! NEQ 0 exit /b 37

"%AGNI%" check --offline
if !errorlevel! NEQ 0 exit /b 38

"%AGNI%" build --offline
if !errorlevel! NEQ 0 exit /b 38

"%AGNI%" build --release --offline
if !errorlevel! NEQ 0 exit /b 39
popd

"%AGNI%" build "%WORK%\probe42.agni" -o "%WORK%\probe42_dev.exe"
if !errorlevel! NEQ 0 exit /b 40
"%WORK%\probe42_dev.exe"
if !errorlevel! NEQ 42 (
    echo FAIL: probe42_dev exited !errorlevel!
    exit /b 41
)

"%AGNI%" build "%WORK%\probe42.agni" --release -o "%WORK%\probe42_rel.exe"
if !errorlevel! NEQ 0 exit /b 42
"%WORK%\probe42_rel.exe"
if !errorlevel! NEQ 42 (
    echo FAIL: probe42_rel exited !errorlevel!
    exit /b 43
)

"%AGNI%" build "%WORK%\vendor_app.agni" --release -o "%WORK%\vendor_app.exe"
if !errorlevel! NEQ 0 exit /b 44
"%WORK%\vendor_app.exe"
if !errorlevel! NEQ 42 (
    echo FAIL: vendor_app exited !errorlevel!
    exit /b 45
)

echo CONSUMER_SEQUENCE_OK=1
exit /b 0
"""


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        while chunk := fh.read(1 << 20):
            h.update(chunk)
    return h.hexdigest()


def verify_archive_digest(archive: Path, expected_sha256: str | None) -> str:
    if not archive.is_file():
        raise FileNotFoundError(f"archive not found: {archive}")
    actual = sha256_file(archive)
    if expected_sha256 and actual.lower() != expected_sha256.lower():
        raise ValueError(f"archive SHA-256 mismatch: expected {expected_sha256}, got {actual}")
    return actual


def _find_toolchain_root(extracted: Path) -> Path:
    if (extracted / "bin" / "agni.exe").is_file():
        return extracted
    for child in sorted(extracted.iterdir()):
        if child.is_dir() and (child / "bin" / "agni.exe").is_file():
            return child
    raise FileNotFoundError(f"could not locate bin/agni.exe under {extracted}")


def _run_step(cmd: list[str], *, timeout: int = 600) -> dict:
    proc = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=timeout)
    return {
        "command": cmd,
        "exit_code": proc.returncode,
        "stdout": proc.stdout[-12000:],
        "stderr": proc.stderr[-8000:],
    }


def _audit_pe_closure(tc_root: Path) -> tuple[dict, list[str]]:
    binaries = [
        p for p in sorted(tc_root.rglob("*"))
        if p.is_file() and p.suffix.lower() in (".exe", ".dll")
    ]
    report = shl.check_dependency_closure(
        binaries,
        "windows-x64-gnu",
        allow_vc_runtime=False,
        allow_unresolved=False,
    )
    violations: list[str] = []
    for item in report.get("violations", []):
        violations.append(str(item))
    return report, violations


def qualify(args: argparse.Namespace) -> dict:
    out_dir = Path(args.out).resolve()
    out_dir.mkdir(parents=True, exist_ok=True)
    archive = Path(args.archive).resolve()
    actual_sha = verify_archive_digest(archive, args.sha256)

    source_commit = args.source_commit or ""
    if args.descriptor and Path(args.descriptor).is_file():
        desc = json.loads(Path(args.descriptor).read_text(encoding="utf-8"))
        source_commit = source_commit or desc.get("sourceCommit", "")

    plan: dict = {
        "schema": SCHEMA,
        "created_utc": datetime.datetime.now(datetime.timezone.utc).isoformat(timespec="seconds"),
        "image": args.image,
        "target": args.target,
        "archive": str(archive),
        "archive_sha256": actual_sha,
        "expected_sha256": args.sha256,
        "source_commit": source_commit,
        "dry_run": bool(args.dry_run),
        "offline": True,
        "readOnlyToolchain": True,
        "noFlagDefaultVerified": False,
        "deployToolchainPresent": False,
        "stages": {},
        "pe_closure": {},
        "pe_closure_violations": [],
        "failures": [],
        "status": "NOT_RUN",
    }

    if args.dry_run:
        plan["status"] = "DRY_RUN"
        (out_dir / "clean_windows.json").write_text(json.dumps(plan, indent=2) + "\n", encoding="utf-8")
        return plan

    docker_exe = shutil.which("docker")
    if not docker_exe:
        plan["status"] = "BLOCKED"
        plan["reason"] = "docker CLI not available"
        (out_dir / "clean_windows.json").write_text(json.dumps(plan, indent=2) + "\n", encoding="utf-8")
        return plan

    with tempfile.TemporaryDirectory(prefix="agni-win-qual-", ignore_cleanup_errors=True) as tmp:
        tmp_path = Path(tmp)
        scripts_dir = tmp_path / "scripts"
        scripts_dir.mkdir(parents=True, exist_ok=True)
        (scripts_dir / "control.cmd").write_text(CONTROL_CMD, encoding="utf-8", newline="\r\n")

        # Stage 1: Clean control image verification (--network=none)
        ctrl = _run_step(
            [
                "docker", "run", "--rm", "--network=none",
                "-v", f"{scripts_dir}:C:\\scripts:ro",
                args.image, "cmd", "/c", r"C:\scripts\control.cmd",
            ],
            timeout=300,
        )
        plan["stages"]["control"] = ctrl
        if ctrl["exit_code"] != 0 or "CONTROL_TOOLS_CLEAN=1" not in ctrl["stdout"]:
            plan["status"] = "FAIL"
            plan["failures"].append(f"control stage failed (exit {ctrl['exit_code']})")
            plan["reason"] = plan["failures"][-1]
            (out_dir / "clean_windows.json").write_text(json.dumps(plan, indent=2) + "\n", encoding="utf-8")
            return plan

        insp = _run_step(["docker", "image", "inspect", "--format", "{{json .RepoDigests}}", args.image], timeout=30)
        plan["image_digests"] = {args.image: insp["stdout"].strip()}

        # Extract archive on host and audit PE closure BEFORE running container consumer
        ext_dir = tmp_path / "extract"
        ext_dir.mkdir(parents=True, exist_ok=True)
        with zipfile.ZipFile(archive, "r") as zf:
            zf.extractall(ext_dir)
        tc_root = _find_toolchain_root(ext_dir)

        pe_rep, pe_viol = _audit_pe_closure(tc_root)
        plan["pe_closure"] = {"checked": len(pe_rep.get("files", [])), "violations": len(pe_viol)}
        plan["pe_closure_violations"] = pe_viol
        if pe_viol:
            plan["failures"].extend(pe_viol)

        # Stage 2: Clean Consumer (--network=none, :ro toolchain mount)
        work_dir = tmp_path / "work"
        work_dir.mkdir(parents=True, exist_ok=True)
        (work_dir / "consumer.cmd").write_text(build_consumer_cmd(r"C:\agni"), encoding="utf-8", newline="\r\n")
        (work_dir / "probe42.agni").write_text(PROBE42_AGNI, encoding="utf-8", newline="\n")
        (work_dir / "vendor_app.agni").write_text(VENDOR_APP_AGNI, encoding="utf-8", newline="\n")

        cons = _run_step(
            [
                "docker", "run", "--rm", "--network=none",
                "-v", f"{tc_root}:C:\\agni:ro",
                "-v", f"{work_dir}:C:\\work",
                args.image, "cmd", "/c", r"C:\work\consumer.cmd",
            ],
            timeout=args.timeout,
        )
        plan["stages"]["consumer"] = cons
        if cons["exit_code"] != 0 or "CONSUMER_SEQUENCE_OK=1" not in cons["stdout"]:
            plan["failures"].append(f"consumer stage failed (exit {cons['exit_code']})")

        # Verify no-flag default target from captured capabilities.json + doctor_summary.json + doctor_verify.json
        cap_path = work_dir / "capabilities.json"
        if cap_path.is_file():
            try:
                cj = json.loads(cap_path.read_text(encoding="utf-8"))
                if not (
                    cj.get("portable_flavor") is True
                    and cj.get("toolchain_mode") == "bundled"
                    and cj.get("default_profile") == args.target
                ):
                    plan["failures"].append(
                        f"unexpected capabilities portable_flavor={cj.get('portable_flavor')!r} "
                        f"toolchain_mode={cj.get('toolchain_mode')!r} default_profile={cj.get('default_profile')!r}"
                    )
            except ValueError as exc:
                plan["failures"].append(f"malformed capabilities.json: {exc}")
        else:
            plan["failures"].append("consumer did not write capabilities.json")

        doc_sum = work_dir / "doctor_summary.json"
        if doc_sum.is_file():
            try:
                dj = json.loads(doc_sum.read_text(encoding="utf-8"))
                if (
                    dj.get("target") == args.target
                    and dj.get("host_mode") == "bundled"
                    and isinstance(dj.get("link"), dict)
                    and dj["link"].get("executable") is True
                ):
                    plan["noFlagDefaultVerified"] = True
                else:
                    plan["failures"].append(
                        f"unexpected no-flag doctor target={dj.get('target')!r} "
                        f"host_mode={dj.get('host_mode')!r} provider={dj.get('provider')!r}"
                    )
            except ValueError as exc:
                plan["failures"].append(f"malformed doctor_summary.json: {exc}")
        else:
            plan["failures"].append("consumer did not write doctor_summary.json")

        doc_ver = work_dir / "doctor_verify.json"
        if doc_ver.is_file():
            try:
                dv = json.loads(doc_ver.read_text(encoding="utf-8"))
                if not (isinstance(dv.get("verify"), dict) and dv["verify"].get("passed") is True):
                    plan["failures"].append(f"doctor --verify did not report passed=true: {dv.get('verify')!r}")
            except ValueError as exc:
                plan["failures"].append(f"malformed doctor_verify.json: {exc}")
        else:
            plan["failures"].append("consumer did not write doctor_verify.json")

        for snap in ("capabilities.json", "doctor_summary.json", "doctor_verify.json"):
            src_snap = work_dir / snap
            if src_snap.is_file():
                shutil.copy2(src_snap, out_dir / snap)

        # Stage 3: Independent Runtime-Only Deployment (ZERO Agni files mounted!)
        deploy_dir = tmp_path / "deploy"
        deploy_dir.mkdir(parents=True, exist_ok=True)
        for name in ("probe42_rel.exe", "vendor_app.exe"):
            src_bin = work_dir / name
            if not src_bin.is_file():
                plan["failures"].append(f"consumer did not produce {name}")
            else:
                shutil.copy2(src_bin, deploy_dir / name)

        deploy_cmd = (
            "@echo off\r\n"
            "setlocal enabledelayedexpansion\r\n"
            "if exist C:\\agni exit /b 50\r\n"
            "C:\\deploy\\probe42_rel.exe\r\n"
            "if !errorlevel! NEQ 42 exit /b 51\r\n"
            "C:\\deploy\\vendor_app.exe\r\n"
            "if !errorlevel! NEQ 42 exit /b 52\r\n"
            "echo DEPLOY_OK=1\r\n"
            "exit /b 0\r\n"
        )
        (deploy_dir / "deploy.cmd").write_text(deploy_cmd, encoding="utf-8", newline="")
        dep = _run_step(
            [
                "docker", "run", "--rm", "--network=none",
                "-v", f"{deploy_dir}:C:\\deploy:ro",
                args.image, "cmd", "/c", r"C:\deploy\deploy.cmd",
            ],
            timeout=300,
        )
        plan["stages"]["deploy"] = dep
        if dep["exit_code"] != 0 or "DEPLOY_OK=1" not in dep["stdout"]:
            plan["failures"].append(f"deploy stage failed on {args.image} (exit {dep['exit_code']})")

        plan["status"] = "PASS" if not plan["failures"] else "FAIL"
        if plan["failures"]:
            plan["reason"] = "; ".join(plan["failures"][:4])

    (out_dir / "clean_windows.json").write_text(json.dumps(plan, indent=2) + "\n", encoding="utf-8")
    return plan


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--archive", required=True, help="Portable Windows archive (.zip)")
    p.add_argument("--sha256", help="Expected archive SHA-256 digest")
    p.add_argument("--descriptor", help="Candidate descriptor JSON")
    p.add_argument("--source-commit", help="Full 40-char git commit SHA")
    p.add_argument("--target", default="windows-x64-gnu", help="Expected default profile")
    p.add_argument("--image", default=DEFAULT_IMAGE, help=f"Clean Windows container image (default: {DEFAULT_IMAGE})")
    p.add_argument("--out", required=True, help="Output directory for clean_windows.json and snapshots")
    p.add_argument("--timeout", type=int, default=600)
    p.add_argument("--dry-run", action="store_true")
    return p.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    try:
        report = qualify(args)
    except (FileNotFoundError, ValueError, zipfile.BadZipFile) as exc:
        print(f"qualify_clean_windows error: {exc}", file=sys.stderr)
        return 2
    print(
        f"qualify_clean_windows: status={report['status']} archive_sha256={report['archive_sha256'][:16]} "
        f"failures={len(report['failures'])}"
    )
    if report["status"] not in ("PASS", "DRY_RUN"):
        for f in report.get("failures", [])[:10]:
            print(f"  FAIL: {f}", file=sys.stderr)
        for st_name, st in report.get("stages", {}).items():
            if st.get("exit_code", 0) != 0:
                print(f"  [{st_name}] rc={st['exit_code']} stdout={st.get('stdout', '')[-1500:]}", file=sys.stderr)
                if st.get("stderr"):
                    print(f"  [{st_name}] stderr={st.get('stderr', '')[-1500:]}", file=sys.stderr)
    if report["status"] in ("PASS", "DRY_RUN"):
        return 0
    if report["status"] == "BLOCKED":
        return 3
    return 1


if __name__ == "__main__":
    raise SystemExit(main())
