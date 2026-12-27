"""Declarative `.agni` test runner (UI / frontend check / lint / compile-and-run).

Inspired by rustc's `compiletest` and LLVM's `lit`, backed by Agni's zero-LLVM
`agni-test-worker` pool for pure frontend tests and parallel cached `agni` runs
for stdlib/multi-file/runtime tests.

Usage:
    python -I tests/agni_test.py <agni> <path_or_dir>...
        [--worker <agni-test-worker>] [--work <dir>] [--jobs N]
        [--shard i/n] [--list-cases] [--filter <substr>]

Supported directives inside `.agni` test files (`//@ key: value`):
    mode: lex | parse | check | borrow | lint | build | run
    expect: pass | fail
    flags: <extra compiler CLI flags>
    target: <target triple/alias>
    env: KEY=VALUE (repeatable)
    error: CODE [message substring] (repeatable)
    warning: CODE [message substring] (repeatable)
    no-error: CODE (repeatable)
    no-warning: CODE (repeatable)
    rule: <diagnostic rule id> (repeatable)
    message: <substring expected in diagnostics> (repeatable)
    exit: <expected process exit code for mode=run, default 0>
    stdout: <exact stdout match>
    stdout-contains: <substring in stdout> (repeatable)
    stderr-contains: <substring in stderr> (repeatable)
    platform: windows | linux | posix
    file: <relative/path.agni> (starts an additional file in a multi-file test)

Inline line assertions:
    //~ ERROR CODE [optional message substring]
    //~ WARN CODE [optional message substring]
"""

from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
from dataclasses import dataclass, field
import hashlib
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import threading
import time
from typing import Any

ROOT = Path(__file__).resolve().parents[1]
SCRIPTS_DIR = ROOT / "scripts"
if str(SCRIPTS_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPTS_DIR))

from test_perf.worker_pool import WorkerPool, WorkerRequest  # noqa: E402

EXE = ".exe" if os.name == "nt" else ""
DIRECTIVE_RE = re.compile(r"^\s*//@\s*([A-Za-z0-9_-]+)\s*:\s*(.*?)\s*$")
INLINE_RE = re.compile(r"//~\s*(ERROR|WARN)\s+([EW]\d{4})(?:\s+(.*))?$")
IMPORT_RE = re.compile(r"^\s*(?:pub\s+)?import\s+", re.M)
STD_IMPORT_RE = re.compile(r"^\s*(?:pub\s+)?import\s+std::", re.M)
WORKER_SUPPORTED_MODES = frozenset({"lex", "parse", "check", "borrow", "lint"})


@dataclass
class DiagExpectation:
    severity: str  # "error" | "warning"
    code: str
    message: str = ""
    line: int | None = None


@dataclass
class TestSpec:
    path: Path
    case_id: str
    mode: str = ""
    expect: str = ""
    flags: list[str] = field(default_factory=list)
    target: str = ""
    env: dict[str, str] = field(default_factory=dict)
    expects: list[DiagExpectation] = field(default_factory=list)
    forbid_errors: list[str] = field(default_factory=list)
    forbid_warnings: list[str] = field(default_factory=list)
    rules: list[str] = field(default_factory=list)
    messages: list[str] = field(default_factory=list)
    exit_code: int = 0
    expect_panic: bool = False
    also_release: bool = False
    run_args: list[str] = field(default_factory=list)
    requires_vendor: list[str] = field(default_factory=list)
    stdout_exact: str | None = None
    stdout_contains: list[str] = field(default_factory=list)
    stderr_contains: list[str] = field(default_factory=list)
    platform: str = ""
    files: dict[str, str] = field(default_factory=dict)
    root_file: str = ""


def _split_code_and_msg(val: str) -> tuple[str, str]:
    parts = val.strip().split(None, 1)
    if not parts:
        return "", ""
    return parts[0], parts[1].strip() if len(parts) > 1 else ""


def parse_test_file(path: Path, base_dir: Path) -> TestSpec:
    rel = path.relative_to(base_dir).as_posix() if path.is_relative_to(base_dir) else path.name
    spec = TestSpec(path=path, case_id=rel)
    text = path.read_text(encoding="utf-8")
    lines = text.splitlines(keepends=True)

    current_file = path.name
    file_lines: dict[str, list[str]] = {current_file: []}
    spec.root_file = current_file
    saw_explicit_file = False

    for raw_line in lines:
        m = DIRECTIVE_RE.match(raw_line)
        if m:
            key = m.group(1).lower()
            val = m.group(2).strip()
            if key == "file":
                if not saw_explicit_file and not any(ln.strip() for ln in file_lines[current_file]):
                    file_lines.pop(current_file, None)
                    spec.root_file = val
                saw_explicit_file = True
                current_file = val
                file_lines.setdefault(current_file, [])
                continue
            elif key == "mode":
                spec.mode = val.lower()
            elif key == "expect":
                spec.expect = val.lower()
            elif key == "flags":
                spec.flags.extend(shlex.split(val))
            elif key == "target":
                spec.target = val
            elif key == "env":
                if "=" in val:
                    ek, ev = val.split("=", 1)
                    spec.env[ek.strip()] = ev.strip()
            elif key == "error":
                code, msg = _split_code_and_msg(val)
                if code:
                    spec.expects.append(DiagExpectation("error", code, msg))
            elif key == "warning":
                code, msg = _split_code_and_msg(val)
                if code:
                    spec.expects.append(DiagExpectation("warning", code, msg))
            elif key == "no-error":
                spec.forbid_errors.append(val)
            elif key == "no-warning":
                spec.forbid_warnings.append(val)
            elif key == "rule":
                spec.rules.append(val)
            elif key == "message":
                spec.messages.append(val)
            elif key == "exit":
                spec.exit_code = int(val)
            elif key == "expect-panic":
                spec.expect_panic = val.lower() in ("1", "true", "yes")
            elif key == "also-release":
                spec.also_release = val.lower() in ("1", "true", "yes")
            elif key == "args":
                spec.run_args.extend(shlex.split(val))
            elif key == "requires-vendor":
                spec.requires_vendor.extend(val.split())
            elif key == "stdout":
                spec.stdout_exact = val.encode("utf-8").decode("unicode_escape")
            elif key == "stdout-contains":
                spec.stdout_contains.append(val.encode("utf-8").decode("unicode_escape"))
            elif key == "stderr-contains":
                spec.stderr_contains.append(val.encode("utf-8").decode("unicode_escape"))
            elif key == "platform":
                spec.platform = val.lower()
            # Keep directive lines as blank lines so line numbers match original file!
            file_lines[current_file].append("\n")
            continue

        file_lines[current_file].append(raw_line)
        line_no = len(file_lines[current_file])
        im = INLINE_RE.search(raw_line)
        if im:
            sev = "error" if im.group(1) == "ERROR" else "warning"
            spec.expects.append(
                DiagExpectation(sev, im.group(2), (im.group(3) or "").strip(), line=line_no)
            )

    for fname, flines in file_lines.items():
        spec.files[fname] = "".join(flines)

    if not spec.mode:
        parts = set(path.parts)
        spec.mode = "run" if "run" in parts else "check"
    if not spec.expect:
        has_err = any(e.severity == "error" for e in spec.expects)
        spec.expect = "fail" if has_err else "pass"
    return spec


def _platform_matches(platform_req: str) -> bool:
    if not platform_req:
        return True
    if platform_req == "windows":
        return os.name == "nt"
    if platform_req == "linux":
        return sys.platform.startswith("linux")
    if platform_req == "posix":
        return os.name != "nt"
    return True


def _can_use_worker(spec: TestSpec) -> bool:
    if spec.mode not in WORKER_SUPPORTED_MODES:
        return False
    if len(spec.files) != 1 or spec.env:
        return False
    source = spec.files[spec.root_file]
    if IMPORT_RE.search(source):
        return False
    for flag in spec.flags:
        if flag in ("--deny-warnings", "--strict-build", "--lint"):
            continue
        if flag.startswith("--language="):
            continue
        return False
    return True


def _worker_params(spec: TestSpec) -> tuple[str, str, bool, bool]:
    stage = "borrow" if spec.mode == "check" else spec.mode
    language = ""
    deny_warnings = False
    strict_build = False
    for flag in spec.flags:
        if flag == "--deny-warnings":
            deny_warnings = True
        elif flag == "--strict-build":
            strict_build = True
        elif flag == "--lint":
            stage = "lint"
        elif flag.startswith("--language="):
            language = flag.split("=", 1)[1]
    return stage, language, deny_warnings, strict_build


def _check_diagnostics(
    spec: TestSpec,
    succeeded: bool,
    diags: list[dict[str, Any]],
    raw_output: str = "",
) -> str | None:
    if spec.expect == "pass" and not succeeded:
        return f"expected PASS, got FAIL\ndiagnostics={diags}\n{raw_output}"
    if spec.expect == "fail" and succeeded:
        return f"expected FAIL, got PASS\ndiagnostics={diags}\n{raw_output}"

    for exp in spec.expects:
        matched = False
        for d in diags:
            if d.get("code") != exp.code:
                continue
            if exp.message and exp.message not in str(d.get("message", "")):
                continue
            if exp.line is not None:
                d_line = d.get("line")
                if d_line is None and isinstance(d.get("primary_span"), dict):
                    d_line = d["primary_span"].get("line")
                if d_line != exp.line:
                    continue
            matched = True
            break
        if not matched:
            return (
                f"missing expected {exp.severity} {exp.code}"
                + (f" ({exp.message!r})" if exp.message else "")
                + (f" at line {exp.line}" if exp.line is not None else "")
                + f"\nactual diagnostics={diags}"
            )

    codes = {d.get("code", "") for d in diags}
    for bad in spec.forbid_errors:
        if bad in codes:
            return f"unexpected forbidden error {bad}\nactual diagnostics={diags}"
    for bad in spec.forbid_warnings:
        if bad in codes:
            return f"unexpected forbidden warning {bad}\nactual diagnostics={diags}"

    rules = {d.get("rule", "") for d in diags}
    for rule in spec.rules:
        if rule not in rules:
            return f"missing expected rule {rule!r}\nactual rules={sorted(rules)}\ndiagnostics={diags}"

    all_msgs = "\n".join(str(d.get("message", "")) for d in diags)
    for needle in spec.messages:
        if needle not in all_msgs:
            return f"missing expected message {needle!r}\nactual diagnostics={diags}"
    return None


def _run_via_worker(spec: TestSpec, pool: WorkerPool, seq: int) -> tuple[str, str | None, str]:
    stage, language, deny_warnings, strict_build = _worker_params(spec)
    source = spec.files[spec.root_file].encode("utf-8")
    req = WorkerRequest(
        request_id=f"ui-{seq}",
        case_id=spec.case_id,
        source=source,
        path=spec.root_file,
        target=spec.target,
        stage=stage,
        language=language,
        deny_warnings=deny_warnings,
        strict_build=strict_build,
    )
    res = pool.run_case(req, context_key=f"ui:{spec.target}:{language}")
    err = _check_diagnostics(spec, res.succeeded, list(res.diagnostics))
    return ("PASS" if err is None else "FAIL", err, "worker")


def _run_via_cli(
    spec: TestSpec,
    agni: Path,
    work_root: Path,
    std_cache: Path,
) -> tuple[str, str | None, str]:
    digest = hashlib.sha256(spec.case_id.encode("utf-8")).hexdigest()[:16]
    case_dir = work_root / f"case-{digest}"
    if case_dir.exists():
        shutil.rmtree(case_dir, ignore_errors=True)
    case_dir.mkdir(parents=True, exist_ok=True)
    try:
        for rel, content in spec.files.items():
            dest = case_dir / rel
            dest.parent.mkdir(parents=True, exist_ok=True)
            dest.write_text(content, encoding="utf-8")
        root_path = case_dir / spec.root_file

        env = os.environ.copy()
        env["AGNI_DAEMON"] = "off"
        env["AGNI_COLOR"] = "never"
        env["AGNI_STD_CACHE"] = str(std_cache)
        env.pop("AGNI_INTERNAL_SINK_CHECK", None)
        env.pop("AGNI_INTERNAL_BORROW_SMALL", None)
        env.update(spec.env)

        if spec.mode in ("check", "borrow", "lint", "parse", "lex"):
            cmd = [
                str(agni),
                "check",
                str(root_path),
                "--no-daemon",
                "--cache-root",
                str(case_dir / "cache"),
                "--format",
                "json",
                "--diagnostics-version",
                "1.2",
            ]
            if spec.mode == "lint" and "--lint" not in spec.flags:
                cmd.append("--lint")
            if spec.target:
                cmd.extend(["--target", spec.target])
            cmd.extend(spec.flags)
            proc = subprocess.run(
                cmd,
                cwd=case_dir,
                env=env,
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=120,
            )
            diags: list[dict[str, Any]] = []
            if proc.stdout.strip().startswith("{"):
                try:
                    data = json.loads(proc.stdout)
                    diags = list(data.get("diagnostics", []))
                except json.JSONDecodeError:
                    pass
            err = _check_diagnostics(
                spec,
                proc.returncode == 0,
                diags,
                raw_output=f"rc={proc.returncode}\nstdout={proc.stdout}\nstderr={proc.stderr}",
            )
            return ("PASS" if err is None else "FAIL", err, "cli-check")

        # build / run mode
        if spec.requires_vendor:
            vendor_env = os.environ.get("AGNI_INTERNAL_VENDOR_ROOT")
            vendor_roots = [agni.parents[1] / "lib" / "agni" / "vendor"]
            if vendor_env:
                vendor_roots.insert(0, Path(vendor_env))
            missing_vendor = [
                v for v in spec.requires_vendor
                if not any((r / v / "DEPS").is_file() for r in vendor_roots)
            ]
            if missing_vendor:
                # Still verify frontend check passes cleanly when vendor archive is absent
                chk_cmd = [
                    str(agni), "check", str(root_path), "--no-daemon",
                    "--cache-root", str(case_dir / "cache-chk"), "--format", "json",
                ]
                chk_cmd.extend(spec.flags)
                chk = subprocess.run(chk_cmd, cwd=case_dir, env=env, capture_output=True, text=True, timeout=120)
                if chk.returncode != 0:
                    return ("FAIL", f"vendor-skip check failed:\n{chk.stdout}\n{chk.stderr}", "cli-check")
                return ("PASS", None, "cli-check")

        modes = [[]]
        if spec.also_release and "--release" not in spec.flags:
            modes.append(["--release"])

        for extra_mode in modes:
            suffix = "_rel" if extra_mode else ""
            exe = case_dir / f"test_bin{suffix}{EXE}"
            cmd = [
                str(agni),
                "build",
                str(root_path),
                "--no-daemon",
                "--cache-root",
                str(case_dir / f"cache{suffix}"),
                "-o",
                str(exe),
                "--format",
                "json",
                "--diagnostics-version",
                "1.2",
            ]
            if spec.target:
                cmd.extend(["--target", spec.target])
            cmd.extend(spec.flags)
            cmd.extend(extra_mode)
            build = subprocess.run(
                cmd,
                cwd=case_dir,
                env=env,
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=180,
            )
            diags = []
            if build.stdout.strip().startswith("{"):
                try:
                    diags = list(json.loads(build.stdout).get("diagnostics", []))
                except json.JSONDecodeError:
                    pass
            if spec.expect == "fail" or spec.mode == "build":
                err = _check_diagnostics(
                    spec,
                    build.returncode == 0,
                    diags,
                    raw_output=f"rc={build.returncode}\nstdout={build.stdout}\nstderr={build.stderr}",
                )
                if err is not None:
                    return ("FAIL", err, "cli-build")
                continue

            if build.returncode != 0:
                return (
                    "FAIL",
                    f"build failed ({extra_mode or 'debug'}, rc={build.returncode})\ndiagnostics={diags}\nstderr={build.stderr}",
                    "cli-run",
                )
            diag_err = _check_diagnostics(spec, True, diags)
            if diag_err is not None:
                return ("FAIL", diag_err, "cli-run")

            data_dir = case_dir / "data"
            data_dir.mkdir(exist_ok=True)
            resolved_args = [a.replace("{tmpdir}", str(data_dir)) for a in spec.run_args]
            run = subprocess.run(
                [str(exe), *resolved_args],
                cwd=case_dir,
                env=env,
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=60,
            )
            if spec.expect_panic:
                if run.returncode == 0:
                    return (
                        "FAIL",
                        f"expected non-zero panic exit ({extra_mode or 'debug'}), got 0\nstdout={run.stdout}\nstderr={run.stderr}",
                        "cli-run",
                    )
            elif run.returncode != spec.exit_code:
                return (
                    "FAIL",
                    f"expected exit {spec.exit_code} ({extra_mode or 'debug'}), got {run.returncode}\nstdout={run.stdout}\nstderr={run.stderr}",
                    "cli-run",
                )
            if spec.stdout_exact is not None and run.stdout != spec.stdout_exact:
                return (
                    "FAIL",
                    f"stdout mismatch:\nexpected: {spec.stdout_exact!r}\nactual:   {run.stdout!r}",
                    "cli-run",
                )
            for needle in spec.stdout_contains:
                if needle not in run.stdout:
                    return ("FAIL", f"stdout missing {needle!r}\nactual stdout={run.stdout!r}", "cli-run")
            for needle in spec.stderr_contains:
                if needle not in run.stderr:
                    return ("FAIL", f"stderr missing {needle!r}\nactual stderr={run.stderr!r}", "cli-run")
        return ("PASS", None, "cli-build" if (spec.expect == "fail" or spec.mode == "build") else "cli-run")
    finally:
        shutil.rmtree(case_dir, ignore_errors=True)


def discover_tests(paths: list[Path], base_dir: Path) -> list[TestSpec]:
    found: list[Path] = []
    for p in paths:
        if p.is_file() and p.suffix == ".agni":
            found.append(p)
        elif p.is_dir():
            found.extend(sorted(p.rglob("*.agni")))
    seen: set[Path] = set()
    specs: list[TestSpec] = []
    for f in sorted(found):
        rf = f.resolve()
        if rf in seen:
            continue
        seen.add(rf)
        specs.append(parse_test_file(rf, base_dir.resolve()))
    return specs


def _apply_shard(specs: list[TestSpec], shard_arg: str) -> list[TestSpec]:
    if not shard_arg:
        return specs
    idx_s, total_s = shard_arg.split("/", 1)
    idx, total = int(idx_s), int(total_s)
    if total <= 0 or idx < 0 or idx >= total:
        raise ValueError(f"invalid shard {shard_arg!r}")
    return [s for i, s in enumerate(specs) if i % total == idx]


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Agni declarative .agni test runner")
    parser.add_argument("agni", type=Path, help="Path to agni compiler binary")
    parser.add_argument("paths", nargs="+", type=Path, help="Test files or directories")
    parser.add_argument("--worker", type=Path, default=None, help="Path to agni-test-worker binary")
    parser.add_argument("--work", type=Path, default=None, help="Scratch working directory")
    parser.add_argument("--jobs", type=int, default=int(os.environ.get("AGNI_TEST_JOBS") or min(8, os.cpu_count() or 4)))
    parser.add_argument("--shard", default=os.environ.get("AGNI_TEST_SHARD", ""))
    parser.add_argument("--filter", default="")
    parser.add_argument("--list-cases", action="store_true")
    args = parser.parse_args(argv)

    agni = args.agni.resolve()
    worker_bin = args.worker.resolve() if args.worker else agni.parent / f"agni-test-worker{EXE}"
    if not worker_bin.is_file():
        worker_bin = None

    base_dir = ROOT / "tests"
    specs = discover_tests(args.paths, base_dir)
    if args.filter:
        specs = [s for s in specs if args.filter in s.case_id]
    specs = _apply_shard(specs, args.shard)

    if args.list_cases:
        for s in specs:
            print(s.case_id)
        return 0

    if not specs:
        print("agni_test: 0 tests matched", file=sys.stderr)
        return 1

    temp_ctx = None
    if args.work is not None:
        work_root = args.work.resolve()
        work_root.mkdir(parents=True, exist_ok=True)
    else:
        temp_ctx = tempfile.TemporaryDirectory(prefix="agni-test-")
        work_root = Path(temp_ctx.name)

    std_cache = work_root / "std-cache"
    std_cache.mkdir(parents=True, exist_ok=True)

    t0 = time.monotonic()
    worker_specs: list[TestSpec] = []
    cli_specs: list[TestSpec] = []
    skipped = 0
    for s in specs:
        if not _platform_matches(s.platform):
            skipped += 1
            continue
        if worker_bin is not None and _can_use_worker(s):
            worker_specs.append(s)
        else:
            cli_specs.append(s)

    failures: list[tuple[str, str]] = []
    passed = 0
    worker_count = 0
    cli_count = 0

    try:
        # 1. Run pure frontend specs through persistent zero-LLVM worker pool (thread-local pools)
        if worker_specs:
            jobs = max(1, min(args.jobs, len(worker_specs)))
            tls = threading.local()
            pools: list[WorkerPool] = []
            pools_lock = threading.Lock()
            seq_lock = threading.Lock()
            seq_box = [0]

            def get_pool() -> WorkerPool:
                p = getattr(tls, "pool", None)
                if p is None:
                    p = WorkerPool(worker_bin)
                    tls.pool = p
                    with pools_lock:
                        pools.append(p)
                return p

            def run_w(spec: TestSpec) -> tuple[str, str, str | None]:
                with seq_lock:
                    seq_box[0] += 1
                    seq = seq_box[0]
                status, err, _ = _run_via_worker(spec, get_pool(), seq)
                return spec.case_id, status, err

            try:
                with ThreadPoolExecutor(max_workers=jobs) as ex:
                    for cid, status, err in ex.map(run_w, worker_specs):
                        worker_count += 1
                        if status == "PASS":
                            passed += 1
                        else:
                            failures.append((cid, err or "failed"))
            finally:
                for p in pools:
                    p.close()

        # 2. Run CLI/multi-file/runtime specs in parallel with shared warmed stdlib cache
        if cli_specs:
            jobs = max(1, min(args.jobs, len(cli_specs)))
            with ThreadPoolExecutor(max_workers=jobs) as ex:
                futs = {ex.submit(_run_via_cli, s, agni, work_root, std_cache): s for s in cli_specs}
                for fut in as_completed(futs):
                    s = futs[fut]
                    status, err, _ = fut.result()
                    cli_count += 1
                    if status == "PASS":
                        passed += 1
                    else:
                        failures.append((s.case_id, err or "failed"))
    finally:
        if temp_ctx is not None:
            temp_ctx.cleanup()

    elapsed = time.monotonic() - t0
    if failures:
        for cid, err in sorted(failures):
            print(f"FAIL {cid}:\n{err}\n", file=sys.stderr)
        print(
            f"agni_test: {passed} passed, {len(failures)} failed, {skipped} skipped "
            f"(worker={worker_count}, cli={cli_count}) in {elapsed:.2f}s",
            file=sys.stderr,
        )
        return 1

    print(
        f"agni_test: {passed} passed, 0 failed, {skipped} skipped "
        f"(worker={worker_count}, cli={cli_count}) in {elapsed:.2f}s"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
