#!/usr/bin/env python3
"""Native consumer supervisor for Agni `--no-run` test bundles (agni-test-bundle/1).

Validates the versioned manifest, rejects traversal/absolute paths, symlinks,
case-folding collisions, digest mismatches, privileged file modes, and arbitrary
host command fields. Restores safe POSIX modes, executes declared test binaries
in isolated working directories with per-test timeouts, captures stdout, stderr,
exit code, and signal per test ID, and emits a structured JSON results document.
"""

from __future__ import annotations

import argparse
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import platform
import re
import shutil
import signal
import stat
import subprocess
import sys
import tempfile
import time
from typing import Any

MANIFEST_SCHEMA = 1
MANIFEST_FORMAT = "agni-test-bundle/1"
RESULTS_SCHEMA = 1
RESULTS_FORMAT = "agni-test-results/1"

SHA256_RE = re.compile(r"^[0-9a-f]{64}$")
OCTAL_MODE_RE = re.compile(r"^0?[0-7]{3,4}$")
DRIVE_RE = re.compile(r"^[A-Za-z]:")
SAFE_ID_RE = re.compile(r"^[A-Za-z0-9._:/-]+$")
ENV_KEY_RE = re.compile(r"^[A-Za-z_][A-Za-z0-9_]*$")

ALLOWED_TOP_KEYS = frozenset({
    "schema",
    "format",
    "target",
    "triple",
    "build_id",
    "runtime_id",
    "tests",
    "metadata",
})
ALLOWED_TEST_KEYS = frozenset({
    "id",
    "executable",
    "sha256",
    "mode",
    "cwd",
    "args",
    "env",
    "timeout_sec",
    "expected_exit",
    "data",
})
ALLOWED_DATA_KEYS = frozenset({"path", "sha256", "mode"})

FORBIDDEN_COMMAND_KEYS = frozenset({
    "shell",
    "command",
    "cmd",
    "script",
    "interpreter",
    "exec",
    "runner_override",
    "entrypoint",
})
FORBIDDEN_ENV_KEYS = frozenset({
    "LD_PRELOAD",
    "LD_AUDIT",
    "LD_LIBRARY_PATH",
    "LD_DEBUG",
    "PATH",
    "PATHEXT",
    "PYTHONPATH",
    "PYTHONHOME",
    "IFS",
    "ENV",
    "BASH_ENV",
    "SHELLOPTS",
    "PROMPT_COMMAND",
    "COMSPEC",
})
FORBIDDEN_ENV_PREFIXES = ("DYLD_", "LD_")

DEFAULT_TIMEOUT_SEC = 30.0
MAX_TIMEOUT_SEC = 3600.0
MAX_CAPTURE_BYTES = 1024 * 1024


class BundleValidationError(ValueError):
    """Raised when a test bundle manifest or payload fails security/schema validation."""


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def _signal_name(sig_num: int) -> str:
    try:
        return signal.Signals(sig_num).name
    except ValueError:
        return f"SIG{sig_num}"


def validate_relative_path(raw: Any, *, allow_dot: bool = False, field: str = "path") -> str:
    """Validate and normalize a safe relative POSIX path with zero traversal or host escape."""
    if not isinstance(raw, str) or not raw:
        raise BundleValidationError(f"{field}: must be a non-empty string")
    if "\x00" in raw:
        raise BundleValidationError(f"{field}: contains NUL byte")
    if raw.startswith(("/", "\\")):
        raise BundleValidationError(f"{field}: absolute path rejected: {raw!r}")
    if DRIVE_RE.match(raw):
        raise BundleValidationError(f"{field}: Windows drive path rejected: {raw!r}")
    if raw.startswith("//") or raw.startswith("\\\\"):
        raise BundleValidationError(f"{field}: UNC path rejected: {raw!r}")

    normalized = raw.replace("\\", "/")
    if allow_dot and normalized == ".":
        return "."

    parts = normalized.split("/")
    for part in parts:
        if part == "..":
            raise BundleValidationError(f"{field}: path traversal ('..') rejected: {raw!r}")
        if part == "":
            raise BundleValidationError(f"{field}: empty path segment rejected: {raw!r}")
        if part == ".":
            raise BundleValidationError(f"{field}: non-canonical '.' segment rejected: {raw!r}")

    pure = PurePosixPath(*parts)
    if pure.is_absolute() or ".." in pure.parts:
        raise BundleValidationError(f"{field}: unsafe path rejected: {raw!r}")
    return pure.as_posix()


def parse_safe_mode(raw: Any, *, default: int, field: str = "mode") -> int:
    """Parse an octal file mode string and reject setuid/setgid/sticky bits."""
    if raw is None:
        return default
    if not isinstance(raw, str) or not OCTAL_MODE_RE.match(raw):
        raise BundleValidationError(f"{field}: invalid octal mode {raw!r}")
    mode = int(raw, 8)
    if mode & 0o7000:
        raise BundleValidationError(f"{field}: privileged mode bits (setuid/setgid/sticky) rejected: {raw!r}")
    return mode


def resolve_contained_file(bundle_root: Path, rel_posix: str, *, field: str = "path") -> Path:
    """Resolve rel_posix under bundle_root, rejecting symlinks and escapes."""
    root = bundle_root.resolve()
    current = root
    for segment in rel_posix.split("/"):
        current = current / segment
        if current.is_symlink():
            raise BundleValidationError(f"{field}: symlink rejected inside bundle: {rel_posix!r}")
    try:
        resolved = current.resolve(strict=True)
    except FileNotFoundError as exc:
        raise BundleValidationError(f"{field}: missing file in bundle: {rel_posix!r}") from exc
    if not resolved.is_relative_to(root):
        raise BundleValidationError(f"{field}: resolved path escapes bundle root: {rel_posix!r}")
    st = os.lstat(current)
    if not stat.S_ISREG(st.st_mode):
        raise BundleValidationError(f"{field}: expected regular file: {rel_posix!r}")
    return resolved


def resolve_contained_dir(bundle_root: Path, rel_posix: str, *, field: str = "cwd") -> Path:
    """Resolve rel_posix directory under bundle_root, rejecting symlinks and escapes."""
    root = bundle_root.resolve()
    if rel_posix == ".":
        return root
    current = root
    for segment in rel_posix.split("/"):
        current = current / segment
        if current.is_symlink():
            raise BundleValidationError(f"{field}: symlink rejected inside bundle: {rel_posix!r}")
    try:
        resolved = current.resolve(strict=True)
    except FileNotFoundError as exc:
        raise BundleValidationError(f"{field}: missing cwd directory in bundle: {rel_posix!r}") from exc
    if not resolved.is_relative_to(root):
        raise BundleValidationError(f"{field}: cwd escapes bundle root: {rel_posix!r}")
    if not resolved.is_dir():
        raise BundleValidationError(f"{field}: cwd is not a directory: {rel_posix!r}")
    return resolved


def _check_digest_value(raw: Any, *, field: str) -> str:
    if not isinstance(raw, str) or not SHA256_RE.match(raw):
        raise BundleValidationError(f"{field}: invalid lowercase 64-hex SHA256 digest: {raw!r}")
    return raw


def _validate_env(raw_env: Any, *, test_id: str) -> dict[str, str]:
    if raw_env is None:
        return {}
    if not isinstance(raw_env, dict):
        raise BundleValidationError(f"test {test_id!r}: env must be an object")
    clean: dict[str, str] = {}
    for key, val in raw_env.items():
        if not isinstance(key, str) or not ENV_KEY_RE.match(key):
            raise BundleValidationError(f"test {test_id!r}: invalid env key {key!r}")
        upper = key.upper()
        if upper in FORBIDDEN_ENV_KEYS or upper.startswith(FORBIDDEN_ENV_PREFIXES):
            raise BundleValidationError(f"test {test_id!r}: forbidden env override {key!r}")
        if not isinstance(val, str) or "\x00" in val:
            raise BundleValidationError(f"test {test_id!r}: invalid env value for {key!r}")
        clean[key] = val
    return clean


def _reject_unknown_or_command_keys(obj: dict[str, Any], allowed: frozenset[str], context: str) -> None:
    forbidden = sorted(k for k in obj if k in FORBIDDEN_COMMAND_KEYS)
    if forbidden:
        raise BundleValidationError(f"{context}: forbidden arbitrary-command fields: {forbidden}")
    unknown = sorted(k for k in obj if k not in allowed)
    if unknown:
        raise BundleValidationError(f"{context}: unexpected fields: {unknown}")


def validate_manifest(manifest: Any, bundle_root: Path) -> dict[str, Any]:
    """Validate manifest schema, paths, case collisions, modes, and SHA256 digests."""
    if not isinstance(manifest, dict):
        raise BundleValidationError("manifest root must be a JSON object")
    _reject_unknown_or_command_keys(manifest, ALLOWED_TOP_KEYS, "manifest")

    if manifest.get("schema") != MANIFEST_SCHEMA or type(manifest.get("schema")) is not int:
        raise BundleValidationError(f"unsupported manifest schema: {manifest.get('schema')!r}")
    if manifest.get("format") != MANIFEST_FORMAT:
        raise BundleValidationError(f"unsupported manifest format: {manifest.get('format')!r}")
    target = manifest.get("target")
    if not isinstance(target, str) or not target.strip():
        raise BundleValidationError("manifest.target must be a non-empty string")
    raw_tests = manifest.get("tests")
    if not isinstance(raw_tests, list) or not raw_tests:
        raise BundleValidationError("manifest.tests must be a non-empty array (zero test discovery)")

    seen_ids: set[str] = set()
    seen_paths_lower: dict[str, str] = {}
    validated_tests: list[dict[str, Any]] = []

    def register_path(rel_posix: str, digest_hex: str) -> None:
        key = rel_posix.lower()
        existing = seen_paths_lower.get(key)
        if existing is not None:
            if existing != rel_posix:
                raise BundleValidationError(f"case-folding path collision: {existing!r} vs {rel_posix!r}")
            return
        seen_paths_lower[key] = rel_posix

    for idx, entry in enumerate(raw_tests):
        ctx = f"tests[{idx}]"
        if not isinstance(entry, dict):
            raise BundleValidationError(f"{ctx}: must be an object")
        _reject_unknown_or_command_keys(entry, ALLOWED_TEST_KEYS, ctx)

        tid = entry.get("id")
        if not isinstance(tid, str) or not SAFE_ID_RE.match(tid):
            raise BundleValidationError(f"{ctx}.id: invalid test ID {tid!r}")
        if tid in seen_ids:
            raise BundleValidationError(f"duplicate test ID: {tid!r}")
        seen_ids.add(tid)

        exe_rel = validate_relative_path(entry.get("executable"), allow_dot=False, field=f"{ctx}.executable")
        exe_sha = _check_digest_value(entry.get("sha256"), field=f"{ctx}.sha256")
        exe_mode = parse_safe_mode(entry.get("mode"), default=0o755, field=f"{ctx}.mode")
        if os.name != "nt" and not (exe_mode & 0o111):
            raise BundleValidationError(f"{ctx}.mode: executable must declare execute permission ({oct(exe_mode)})")
        register_path(exe_rel, exe_sha)
        exe_path = resolve_contained_file(bundle_root, exe_rel, field=f"{ctx}.executable")
        actual_sha = sha256_file(exe_path)
        if actual_sha != exe_sha:
            raise BundleValidationError(
                f"digest mismatch for {exe_rel!r} (test {tid!r}): expected {exe_sha}, got {actual_sha}"
            )

        cwd_rel = validate_relative_path(entry.get("cwd", "."), allow_dot=True, field=f"{ctx}.cwd")
        cwd_path = resolve_contained_dir(bundle_root, cwd_rel, field=f"{ctx}.cwd")

        args = entry.get("args", [])
        if not isinstance(args, list) or not all(isinstance(a, str) and "\x00" not in a for a in args):
            raise BundleValidationError(f"{ctx}.args: must be a list of strings")

        env = _validate_env(entry.get("env"), test_id=tid)

        timeout_sec = entry.get("timeout_sec", DEFAULT_TIMEOUT_SEC)
        if (
            isinstance(timeout_sec, bool)
            or not isinstance(timeout_sec, (int, float))
            or not (0.0 < float(timeout_sec) <= MAX_TIMEOUT_SEC)
        ):
            raise BundleValidationError(f"{ctx}.timeout_sec: must be in (0, {MAX_TIMEOUT_SEC}]")

        expected_exit = entry.get("expected_exit", 0)
        if type(expected_exit) is not int or not (0 <= expected_exit <= 255):
            raise BundleValidationError(f"{ctx}.expected_exit: must be an integer in 0..255")

        raw_data = entry.get("data", [])
        if not isinstance(raw_data, list):
            raise BundleValidationError(f"{ctx}.data: must be an array")
        data_items: list[dict[str, Any]] = []
        for didx, dentry in enumerate(raw_data):
            dctx = f"{ctx}.data[{didx}]"
            if not isinstance(dentry, dict):
                raise BundleValidationError(f"{dctx}: must be an object")
            _reject_unknown_or_command_keys(dentry, ALLOWED_DATA_KEYS, dctx)
            drel = validate_relative_path(dentry.get("path"), allow_dot=False, field=f"{dctx}.path")
            dsha = _check_digest_value(dentry.get("sha256"), field=f"{dctx}.sha256")
            dmode = parse_safe_mode(dentry.get("mode"), default=0o644, field=f"{dctx}.mode")
            register_path(drel, dsha)
            dpath = resolve_contained_file(bundle_root, drel, field=f"{dctx}.path")
            actual_dsha = sha256_file(dpath)
            if actual_dsha != dsha:
                raise BundleValidationError(
                    f"digest mismatch for data file {drel!r} (test {tid!r}): expected {dsha}, got {actual_dsha}"
                )
            data_items.append({"rel": drel, "path": dpath, "sha256": dsha, "mode": dmode})

        validated_tests.append({
            "id": tid,
            "executable_rel": exe_rel,
            "executable": exe_path,
            "sha256": exe_sha,
            "mode": exe_mode,
            "cwd_rel": cwd_rel,
            "cwd": cwd_path,
            "args": list(args),
            "env": env,
            "timeout_sec": float(timeout_sec),
            "expected_exit": expected_exit,
            "data": data_items,
        })

    return {
        "schema": MANIFEST_SCHEMA,
        "format": MANIFEST_FORMAT,
        "target": target,
        "triple": manifest.get("triple"),
        "build_id": manifest.get("build_id"),
        "runtime_id": manifest.get("runtime_id"),
        "tests": validated_tests,
    }


def verify_producer_digests(digest_file: Path, bundle_root: Path) -> int:
    """Verify a SHA256SUMS file produced alongside the bundle; fail closed on mismatch."""
    root = bundle_root.resolve()
    if not digest_file.is_file():
        raise BundleValidationError(f"missing producer digest file: {digest_file}")
    lines = [line.strip() for line in digest_file.read_text(encoding="utf-8-sig").splitlines() if line.strip()]
    if not lines:
        raise BundleValidationError(f"empty producer digest file: {digest_file}")
    verified = 0
    for lineno, line in enumerate(lines, start=1):
        match = re.match(r"^([0-9a-fA-F]{64})\s+\*?(.+)$", line)
        if not match:
            raise BundleValidationError(f"malformed digest line {lineno}: {line!r}")
        want_hash = match.group(1).lower()
        raw_rel = match.group(2).strip()
        if raw_rel.startswith("./"):
            raw_rel = raw_rel[2:]
        rel = validate_relative_path(raw_rel, allow_dot=False, field=f"producer_digests:{lineno}")
        path = resolve_contained_file(root, rel, field=f"producer_digests:{lineno}")
        actual = sha256_file(path)
        if actual != want_hash:
            raise BundleValidationError(
                f"producer digest mismatch for {rel!r}: expected {want_hash}, got {actual}"
            )
        verified += 1
    return verified


def _restore_file_mode(path: Path, mode: int, *, executable: bool) -> None:
    if os.name == "nt":
        return
    safe_mode = mode & 0o777
    if executable:
        safe_mode |= 0o100
    os.chmod(path, safe_mode)


def _sanitized_env(extra: dict[str, str], work_dir: Path) -> dict[str, str]:
    base: dict[str, str] = {}
    for key in ("SYSTEMROOT", "WINDIR", "LANG", "LC_ALL", "TZ"):
        if key in os.environ:
            base[key] = os.environ[key]
    base["TMPDIR"] = str(work_dir)
    base["TEMP"] = str(work_dir)
    base["TMP"] = str(work_dir)
    base.update(extra)
    return base


def _decode_limited(raw: bytes | str | None) -> str:
    if raw is None:
        return ""
    if isinstance(raw, str):
        data = raw.encode("utf-8", errors="replace")
    else:
        data = raw
    if len(data) > MAX_CAPTURE_BYTES:
        return data[:MAX_CAPTURE_BYTES].decode("utf-8", errors="replace") + "\n...[truncated]"
    return data.decode("utf-8", errors="replace")


def _resolve_qemu(runner: str | None, sysroot: Path | None) -> tuple[str | None, Path | None]:
    if runner is None or runner == "none":
        return None, None
    if runner != "qemu-user":
        raise BundleValidationError(f"unsupported runner: {runner!r}")
    if os.name == "nt":
        raise BundleValidationError("qemu-user runner is supported on Linux hosts only")
    qemu = shutil.which("qemu-aarch64")
    if not qemu:
        raise BundleValidationError("runner_missing: qemu-aarch64 not found on PATH")
    if sysroot is None or not sysroot.is_dir():
        raise BundleValidationError("qemu-user requires an existing --sysroot directory")
    return qemu, sysroot.resolve()


def _copy_isolated_bundle_view(test_spec: dict[str, Any], sandbox_root: Path) -> tuple[Path, Path]:
    """Copy declared executable + data files into an isolated sandbox directory."""
    exe_dest = sandbox_root / test_spec["executable_rel"]
    exe_dest.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(test_spec["executable"], exe_dest)
    _restore_file_mode(exe_dest, test_spec["mode"], executable=True)

    for ditem in test_spec["data"]:
        data_dest = sandbox_root / ditem["rel"]
        data_dest.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(ditem["path"], data_dest)
        _restore_file_mode(data_dest, ditem["mode"], executable=False)

    if test_spec["cwd_rel"] == ".":
        cwd_dest = sandbox_root
    else:
        cwd_dest = sandbox_root / test_spec["cwd_rel"]
        cwd_dest.mkdir(parents=True, exist_ok=True)
    return exe_dest, cwd_dest


def run_bundle(
    manifest_path: Path,
    *,
    bundle_root: Path | None = None,
    runner: str | None = None,
    sysroot: Path | None = None,
    verify_digests: Path | None = None,
    expected_ids: set[str] | None = None,
    approved_skips: set[str] | None = None,
    selected_ids: set[str] | None = None,
) -> dict[str, Any]:
    """Validate and execute all declared tests in the bundle manifest."""
    mpath = manifest_path.resolve()
    root = (bundle_root or mpath.parent).resolve()
    if not mpath.is_file():
        raise BundleValidationError(f"missing manifest file: {mpath}")
    try:
        raw_manifest = json.loads(mpath.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        raise BundleValidationError(f"failed to parse manifest JSON: {exc}") from exc

    digest_count = verify_producer_digests(verify_digests.resolve(), root) if verify_digests else 0
    spec = validate_manifest(raw_manifest, root)
    qemu_bin, qemu_sysroot = _resolve_qemu(runner, sysroot)

    tests = spec["tests"]
    if selected_ids is not None:
        tests = [t for t in tests if t["id"] in selected_ids]
        if not tests:
            raise BundleValidationError("selection matched zero tests")

    present_ids = {t["id"] for t in tests}
    if expected_ids:
        missing = sorted(expected_ids - present_ids)
        if missing:
            raise BundleValidationError(f"missing expected test IDs: {missing}")

    results: list[dict[str, Any]] = []
    counts = {"passed": 0, "failed": 0, "timeout": 0, "infra_error": 0, "skipped": 0}
    approved = approved_skips or set()

    for test_spec in tests:
        tid = test_spec["id"]
        # Restore mode in bundle tree as required by supervisor contract, then run isolated copy.
        _restore_file_mode(test_spec["executable"], test_spec["mode"], executable=True)
        for ditem in test_spec["data"]:
            _restore_file_mode(ditem["path"], ditem["mode"], executable=False)

        with tempfile.TemporaryDirectory(prefix=f"agni-test-{tid.replace('/', '_')}-") as td:
            sandbox = Path(td)
            tmp_dir = sandbox / "_tmp"
            tmp_dir.mkdir()
            exe_path, cwd_path = _copy_isolated_bundle_view(test_spec, sandbox)
            if qemu_bin is not None:
                argv = [qemu_bin, "-L", str(qemu_sysroot), str(exe_path), *test_spec["args"]]
            else:
                argv = [str(exe_path), *test_spec["args"]]
            env = _sanitized_env(test_spec["env"], tmp_dir)

            started = time.perf_counter_ns()
            status = "infra_error"
            exit_code: int | None = None
            sig_num: int | None = None
            sig_name: str | None = None
            stdout = ""
            stderr = ""
            try:
                proc = subprocess.run(
                    argv,
                    cwd=cwd_path,
                    env=env,
                    shell=False,
                    capture_output=True,
                    timeout=test_spec["timeout_sec"],
                    check=False,
                )
                stdout = _decode_limited(proc.stdout)
                stderr = _decode_limited(proc.stderr)
                if proc.returncode < 0:
                    sig_num = -proc.returncode
                    sig_name = _signal_name(sig_num)
                    exit_code = None
                    status = "failed"
                else:
                    exit_code = proc.returncode
                    if exit_code == test_spec["expected_exit"]:
                        status = "passed"
                    elif exit_code == 77 and tid in approved:
                        status = "skipped"
                    else:
                        status = "failed"
            except subprocess.TimeoutExpired as exc:
                stdout = _decode_limited(exc.stdout)
                stderr = _decode_limited(exc.stderr)
                status = "timeout"
            except OSError as exc:
                stderr = str(exc)
                status = "infra_error"
            duration_ms = (time.perf_counter_ns() - started) / 1e6

        counts[status] += 1
        results.append({
            "id": tid,
            "status": status,
            "exit_code": exit_code,
            "expected_exit": test_spec["expected_exit"],
            "signal": sig_num,
            "signal_name": sig_name,
            "duration_ms": round(duration_ms, 3),
            "stdout": stdout,
            "stderr": stderr,
            "sha256": test_spec["sha256"],
            "sha256_verified": True,
        })

    unapproved_skips = sorted(r["id"] for r in results if r["status"] == "skipped" and r["id"] not in approved)
    ok = (
        counts["passed"] > 0
        and counts["failed"] == 0
        and counts["timeout"] == 0
        and counts["infra_error"] == 0
        and not unapproved_skips
    )
    return {
        "schema": RESULTS_SCHEMA,
        "format": RESULTS_FORMAT,
        "completed_utc": datetime.now(timezone.utc).isoformat(),
        "host": platform.platform(),
        "host_machine": platform.machine(),
        "target": spec["target"],
        "triple": spec["triple"],
        "build_id": spec["build_id"],
        "runtime_id": spec["runtime_id"],
        "runner": "qemu-user" if qemu_bin is not None else "native",
        "producer_digests_verified": digest_count,
        "unapproved_skips": unapproved_skips,
        "ok": ok,
        "summary": {
            "total": len(results),
            **counts,
        },
        "results": results,
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("manifest", type=Path, help="Path to agni-test-bundle/1 JSON manifest")
    parser.add_argument("--bundle-root", type=Path, help="Root directory of extracted bundle (defaults to manifest parent)")
    parser.add_argument("--runner", choices=("none", "qemu-user"), default="none", help="Execution mode")
    parser.add_argument("--sysroot", type=Path, help="Target sysroot path (required with --runner qemu-user)")
    parser.add_argument("--verify-digests", type=Path, help="Optional producer SHA256SUMS file to verify")
    parser.add_argument("--expected-ids", default="", help="Comma-separated test IDs required to be present")
    parser.add_argument("--approved-skips", default="", help="Comma-separated test IDs allowed to exit 77")
    parser.add_argument("--select", default="", help="Comma-separated subset of test IDs to execute")
    parser.add_argument("--out", type=Path, help="Write JSON results document to this file")
    args = parser.parse_args(argv)

    expected = {x.strip() for x in args.expected_ids.split(",") if x.strip()} or None
    approved = {x.strip() for x in args.approved_skips.split(",") if x.strip()} or None
    selected = {x.strip() for x in args.select.split(",") if x.strip()} or None

    try:
        report = run_bundle(
            args.manifest,
            bundle_root=args.bundle_root,
            runner=args.runner,
            sysroot=args.sysroot,
            verify_digests=args.verify_digests,
            expected_ids=expected,
            approved_skips=approved,
            selected_ids=selected,
        )
    except BundleValidationError as exc:
        err_doc = {
            "schema": RESULTS_SCHEMA,
            "format": RESULTS_FORMAT,
            "ok": False,
            "error": str(exc),
            "summary": {"total": 0, "passed": 0, "failed": 0, "timeout": 0, "infra_error": 1, "skipped": 0},
            "results": [],
        }
        text = json.dumps(err_doc, indent=2) + "\n"
        if args.out:
            args.out.parent.mkdir(parents=True, exist_ok=True)
            args.out.write_text(text, encoding="utf-8")
        print(text, file=sys.stderr, end="")
        return 2

    text = json.dumps(report, indent=2) + "\n"
    if args.out:
        args.out.parent.mkdir(parents=True, exist_ok=True)
        args.out.write_text(text, encoding="utf-8")
    else:
        sys.stdout.write(text)
    return 0 if report["ok"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
