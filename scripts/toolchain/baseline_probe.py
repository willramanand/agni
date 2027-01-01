"""Phase 01 baseline executable probe runner.

Runs real Agni CLI probes against a specified executable in an isolated temporary
workspace and records baseline/probes.json with exact exit codes, timings, stderr,
artifact SHA-256 digests, and LLVM mapping observation metadata.

Usage:
  python -IB scripts/toolchain/baseline_probe.py --agni <path> --out <dir>
      [--mode clean|provisioned] [--target <profile>]
"""

from __future__ import annotations

import argparse
from datetime import datetime, timezone
import json
import os
from pathlib import Path
import platform
import shutil
import subprocess
import sys
import tempfile
import time
from typing import Any

if __package__ in (None, ""):
    sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from toolchain import sha256_file  # noqa: E402

MAX_CAPTURED_CHARS = 8192

MATH_PROBE_SOURCE = (
    "module main;\n"
    "import std::math;\n"
    "fn main(): i32 {\n"
    "    if (math::PI > 3.0) {\n"
    "        return 42;\n"
    "    }\n"
    "    return 1;\n"
    "}\n"
)

RUNTIME_INPUT_SOURCE = (
    "module main;\n"
    "import std::env;\n"
    "import std::math;\n"
    "fn main(): i32 {\n"
    "    let args = env::args();\n"
    "    if (args.len() >= 2) {\n"
    "        let n = args[1].as_bytes().len();\n"
    "        if (n == 5 && math::PI > 3.0) {\n"
    "            return 42;\n"
    "        }\n"
    "        return 2;\n"
    "    }\n"
    "    return 1;\n"
    "}\n"
)

OVERRIDE_ENV_VARS = ("AGNI_LLVM_LIBRARY", "AGNI_CLANG", "AGNI_LLD")
WINDOWS_STATUS_DLL_NOT_FOUND = (0xC0000135, -1073741515)


def detect_host_profile() -> str:
    machine = platform.machine().lower()
    if machine in ("x86_64", "amd64", "x64"):
        arch = "x64"
    elif machine in ("arm64", "aarch64"):
        arch = "arm64"
    else:
        arch = machine
    if sys.platform.startswith("win"):
        return f"windows-{arch}"
    if sys.platform.startswith("linux"):
        return f"linux-{arch}"
    return f"{sys.platform}-{arch}"


def _clip(text: str) -> str:
    if len(text) <= MAX_CAPTURED_CHARS:
        return text
    return text[:MAX_CAPTURED_CHARS] + f"\n...[truncated {len(text) - MAX_CAPTURED_CHARS} chars]"


def _build_probe_env(work: Path, mode: str, target: str) -> dict[str, str]:
    windows = target.startswith("windows-") or sys.platform.startswith("win")
    env = {k: v for k, v in os.environ.items() if not k.upper().startswith("AGNI_")}
    if mode == "provisioned":
        for key in (
            "AGNI_LLVM_LIBRARY",
            "AGNI_LIBCLANG",
            "AGNI_CLANG",
            "AGNI_LLD",
            "AGNI_LLVM_AR",
            "AGNI_LLVM_SYMBOLIZER",
        ):
            if key in os.environ:
                env[key] = os.environ[key]
    if mode == "clean":
        if windows:
            for name in (
                "LIB",
                "LIBPATH",
                "INCLUDE",
                "VCToolsInstallDir",
                "WindowsSdkDir",
                "VCINSTALLDIR",
                "CPATH",
                "CPLUS_INCLUDE_PATH",
                "LIBRARY_PATH",
            ):
                env.pop(name, None)
            sys_root = os.environ.get("SystemRoot", r"C:\Windows")
            env["PATH"] = str(Path(sys_root) / "System32")
        else:
            for name in (
                "CPATH",
                "C_INCLUDE_PATH",
                "CPLUS_INCLUDE_PATH",
                "LIBRARY_PATH",
                "LD_LIBRARY_PATH",
                "COMPILER_PATH",
                "GCC_EXEC_PREFIX",
            ):
                env.pop(name, None)
            env["PATH"] = "/usr/bin:/bin"
    env.update(
        AGNI_DAEMON="off",
        AGNI_HOME=str(work / "home"),
        AGNI_STD_CACHE=str(work / "std-cache"),
        AGNI_PARTITION_CACHE=str(work / "parts"),
    )
    return env


def _run_cmd(
    cmd: list[str],
    *,
    cwd: Path,
    env: dict[str, str],
    timeout: int,
    trace_llvm: bool = False,
) -> tuple[subprocess.CompletedProcess[str] | None, float, dict[str, Any], str | None]:
    strace = shutil.which("strace") if (trace_llvm and sys.platform.startswith("linux")) else None
    run_cmd = cmd
    trace_file: Path | None = None
    if strace:
        trace_file = cwd / f".strace-{time.monotonic_ns()}.log"
        run_cmd = [strace, "-f", "-e", "trace=openat,open", "-o", str(trace_file), *cmd]

    start = time.perf_counter()
    try:
        proc = subprocess.run(
            run_cmd,
            cwd=cwd,
            env=env,
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=timeout,
        )
        elapsed_ms = (time.perf_counter() - start) * 1000.0
        llvm_info = _observe_llvm_mapping(trace_file, proc.returncode)
        return proc, elapsed_ms, llvm_info, None
    except (OSError, subprocess.TimeoutExpired) as exc:
        elapsed_ms = (time.perf_counter() - start) * 1000.0
        llvm_info = _observe_llvm_mapping(trace_file, None)
        return None, elapsed_ms, llvm_info, str(exc)
    finally:
        if trace_file and trace_file.exists():
            try:
                trace_file.unlink()
            except OSError:
                pass


def _observe_llvm_mapping(trace_file: Path | None, exit_code: int | None) -> dict[str, Any]:
    if exit_code in WINDOWS_STATUS_DLL_NOT_FOUND:
        return {
            "observed": True,
            "mapped": False,
            "method": "ntstatus-dll-not-found",
            "evidence": [f"exitCode={exit_code}"],
        }
    if trace_file and trace_file.is_file():
        hits: list[str] = []
        try:
            for line in trace_file.read_text(encoding="utf-8", errors="replace").splitlines():
                low = line.lower()
                if "libllvm" in low or "llvm-c" in low:
                    hits.append(line[:240])
                    if len(hits) >= 10:
                        break
        except OSError:
            pass
        return {
            "observed": True,
            "mapped": bool(hits),
            "method": "strace-openat",
            "evidence": hits,
        }
    return {
        "observed": False,
        "mapped": None,
        "method": "unobserved-no-loader-trace",
        "evidence": [],
    }


def _artifact_record(path: Path) -> dict[str, Any] | None:
    if not path.is_file():
        return None
    digest, size = sha256_file(path)
    return {"path": str(path), "sha256": digest, "bytes": size}


def _has_e9000_for(stdout: str, env_name: str) -> bool:
    try:
        payload = json.loads(stdout)
    except json.JSONDecodeError:
        return False
    diagnostics = payload.get("diagnostics", []) if isinstance(payload, dict) else []
    return any(
        isinstance(d, dict) and d.get("code") == "E9000" and env_name in str(d.get("message", ""))
        for d in diagnostics
    )


def _record_simple_probe(
    *,
    probe_id: str,
    category: str,
    cmd: list[str],
    cwd: Path,
    env: dict[str, str],
    timeout: int,
    expected_exit: int = 0,
    artifact_path: Path | None = None,
    trace_llvm: bool = False,
    validator: Any = None,
) -> dict[str, Any]:
    proc, elapsed_ms, llvm_info, launch_err = _run_cmd(
        cmd, cwd=cwd, env=env, timeout=timeout, trace_llvm=trace_llvm
    )
    if proc is None:
        return {
            "id": probe_id,
            "category": category,
            "status": "failed",
            "command": cmd,
            "exitCode": None,
            "expectedExitCode": expected_exit,
            "elapsedMs": round(elapsed_ms, 3),
            "stdout": "",
            "stderr": _clip(launch_err or "process launch failed"),
            "artifact": None,
            "llvmMapped": llvm_info,
            "details": {"launchError": launch_err},
        }
    artifact = _artifact_record(artifact_path) if artifact_path is not None else None
    passed = proc.returncode == expected_exit
    details: dict[str, Any] = {}
    if proc.returncode in WINDOWS_STATUS_DLL_NOT_FOUND:
        details["windowsLaunchFailure"] = "STATUS_DLL_NOT_FOUND"
    if artifact_path is not None and artifact is None:
        passed = False
        details["missingArtifact"] = str(artifact_path)
    if validator is not None:
        ok, vdetail = validator(proc)
        details.update(vdetail)
        if not ok:
            passed = False
    return {
        "id": probe_id,
        "category": category,
        "status": "passed" if passed else "failed",
        "command": cmd,
        "exitCode": proc.returncode,
        "expectedExitCode": expected_exit,
        "elapsedMs": round(elapsed_ms, 3),
        "stdout": _clip(proc.stdout),
        "stderr": _clip(proc.stderr),
        "artifact": artifact,
        "llvmMapped": llvm_info,
        "details": details,
    }


def _record_build_and_run_probe(
    *,
    probe_id: str,
    category: str,
    build_cmd: list[str],
    out_bin: Path,
    run_args: list[str],
    cwd: Path,
    env: dict[str, str],
    timeout: int,
    expected_build_exit: int = 0,
    expected_run_exit: int = 42,
    trace_llvm: bool = False,
) -> dict[str, Any]:
    b_proc, b_ms, llvm_info, b_err = _run_cmd(
        build_cmd, cwd=cwd, env=env, timeout=timeout, trace_llvm=trace_llvm
    )
    if b_proc is None:
        return {
            "id": probe_id,
            "category": category,
            "status": "failed",
            "command": build_cmd,
            "exitCode": None,
            "expectedExitCode": expected_build_exit,
            "buildExitCode": None,
            "expectedBuildExitCode": expected_build_exit,
            "runExitCode": None,
            "expectedRunExitCode": expected_run_exit,
            "elapsedMs": round(b_ms, 3),
            "stdout": "",
            "stderr": _clip(b_err or "build launch failed"),
            "artifact": None,
            "llvmMapped": llvm_info,
            "details": {"stage": "build", "launchError": b_err},
        }
    artifact = _artifact_record(out_bin)
    if b_proc.returncode != expected_build_exit or artifact is None:
        return {
            "id": probe_id,
            "category": category,
            "status": "failed",
            "command": build_cmd,
            "exitCode": b_proc.returncode,
            "expectedExitCode": expected_build_exit,
            "buildExitCode": b_proc.returncode,
            "expectedBuildExitCode": expected_build_exit,
            "runExitCode": None,
            "expectedRunExitCode": expected_run_exit,
            "elapsedMs": round(b_ms, 3),
            "stdout": _clip(b_proc.stdout),
            "stderr": _clip(b_proc.stderr),
            "artifact": artifact,
            "llvmMapped": llvm_info,
            "details": {
                "stage": "build",
                "missingArtifact": artifact is None,
            },
        }

    run_cmd = [str(out_bin), *run_args]
    r_proc, r_ms, _, r_err = _run_cmd(run_cmd, cwd=cwd, env=env, timeout=min(timeout, 30))
    total_ms = b_ms + r_ms
    if r_proc is None:
        return {
            "id": probe_id,
            "category": category,
            "status": "failed",
            "command": build_cmd,
            "exitCode": b_proc.returncode,
            "expectedExitCode": expected_build_exit,
            "buildExitCode": b_proc.returncode,
            "expectedBuildExitCode": expected_build_exit,
            "runExitCode": None,
            "expectedRunExitCode": expected_run_exit,
            "elapsedMs": round(total_ms, 3),
            "buildElapsedMs": round(b_ms, 3),
            "runElapsedMs": round(r_ms, 3),
            "stdout": _clip(b_proc.stdout),
            "stderr": _clip(r_err or "program launch failed"),
            "artifact": artifact,
            "llvmMapped": llvm_info,
            "details": {"stage": "run", "runCommand": run_cmd, "launchError": r_err},
        }

    passed = (b_proc.returncode == expected_build_exit) and (r_proc.returncode == expected_run_exit)
    return {
        "id": probe_id,
        "category": category,
        "status": "passed" if passed else "failed",
        "command": build_cmd,
        "exitCode": b_proc.returncode,
        "expectedExitCode": expected_build_exit,
        "buildExitCode": b_proc.returncode,
        "expectedBuildExitCode": expected_build_exit,
        "runExitCode": r_proc.returncode,
        "expectedRunExitCode": expected_run_exit,
        "elapsedMs": round(total_ms, 3),
        "buildElapsedMs": round(b_ms, 3),
        "runElapsedMs": round(r_ms, 3),
        "stdout": _clip(b_proc.stdout),
        "stderr": _clip(b_proc.stderr),
        "runStdout": _clip(r_proc.stdout),
        "runStderr": _clip(r_proc.stderr),
        "artifact": artifact,
        "llvmMapped": llvm_info,
        "details": {"stage": "complete", "runCommand": run_cmd},
    }


def run_baseline_probes(
    *,
    agni_path: Path,
    out_dir: Path,
    mode: str = "provisioned",
    target: str | None = None,
    timeout: int = 120,
    keep_work: bool = False,
) -> dict[str, Any]:
    agni_abs = agni_path.resolve()
    if not agni_abs.is_file():
        raise FileNotFoundError(f"agni executable not found: {agni_abs}")
    host_profile = detect_host_profile()
    target_profile = target or host_profile
    windows = target_profile.startswith("windows-")
    exe_ext = ".exe" if windows else ""
    obj_ext = ".obj" if windows else ".o"

    agni_sha, agni_bytes = sha256_file(agni_abs)
    out_dir.mkdir(parents=True, exist_ok=True)

    work_ctx = (
        tempfile.TemporaryDirectory(prefix="agni-baseline-probe-")
        if not keep_work
        else None
    )
    work = Path(work_ctx.name) if work_ctx is not None else (out_dir / "probe-work")
    work.mkdir(parents=True, exist_ok=True)

    probes: list[dict[str, Any]] = []
    version_str: str | None = None
    try:
        env = _build_probe_env(work, mode, target_profile)
        math_src = work / "math_probe.agni"
        math_src.write_text(MATH_PROBE_SOURCE, encoding="utf-8")
        rt_src = work / "runtime_input.agni"
        rt_src.write_text(RUNTIME_INPUT_SOURCE, encoding="utf-8")

        # 1. --version
        ver_probe = _record_simple_probe(
            probe_id="version",
            category="launch",
            cmd=[str(agni_abs), "--version"],
            cwd=work,
            env=env,
            timeout=timeout,
            trace_llvm=True,
        )
        if ver_probe["status"] == "passed":
            version_str = ver_probe["stdout"].strip()
        probes.append(ver_probe)

        # 2. capabilities --format json
        def _check_caps(proc: subprocess.CompletedProcess[str]) -> tuple[bool, dict[str, Any]]:
            try:
                parsed = json.loads(proc.stdout)
                ok = isinstance(parsed, dict) and bool(parsed.get("component"))
                return ok, {"component": parsed.get("component") if isinstance(parsed, dict) else None}
            except json.JSONDecodeError as exc:
                return False, {"jsonError": str(exc)}

        probes.append(
            _record_simple_probe(
                probe_id="capabilities",
                category="launch",
                cmd=[str(agni_abs), "capabilities", "--format", "json"],
                cwd=work,
                env=env,
                timeout=timeout,
                trace_llvm=True,
                validator=_check_caps,
            )
        )

        # 3. check
        probes.append(
            _record_simple_probe(
                probe_id="check_math",
                category="check",
                cmd=[str(agni_abs), "check", str(math_src), "--format", "json"],
                cwd=work,
                env=env,
                timeout=timeout,
                trace_llvm=True,
            )
        )

        # 4. --emit-obj (Agni --emit-obj -o expects an output directory for CGU objects)
        obj_dir = work / "math_probe_objs"
        obj_dir.mkdir(parents=True, exist_ok=True)

        def _check_emit_obj(proc: subprocess.CompletedProcess[str]) -> tuple[bool, dict[str, Any]]:
            emitted = sorted(
                p for p in obj_dir.rglob("*") if p.is_file() and p.suffix.lower() in {".o", ".obj"}
            )
            if not emitted:
                return False, {"missingObjectsIn": str(obj_dir)}
            return True, {
                "objectCount": len(emitted),
                "objects": [p.name for p in emitted[:8]],
                "totalBytes": sum(p.stat().st_size for p in emitted),
            }

        probes.append(
            _record_simple_probe(
                probe_id="emit_obj",
                category="codegen",
                cmd=[str(agni_abs), "build", str(math_src), "--emit-obj", "-o", str(obj_dir), "--format", "json"],
                cwd=work,
                env=env,
                timeout=timeout,
                trace_llvm=True,
                validator=_check_emit_obj,
            )
        )

        # 5. std::math exit-42 build + exec (compiler exit 0 vs program exit 42)
        dev_bin = work / f"math_dev{exe_ext}"
        probes.append(
            _record_build_and_run_probe(
                probe_id="math_exit42_dev",
                category="build-run",
                build_cmd=[str(agni_abs), "build", str(math_src), "-o", str(dev_bin), "--format", "json"],
                out_bin=dev_bin,
                run_args=[],
                cwd=work,
                env=env,
                timeout=timeout,
                expected_build_exit=0,
                expected_run_exit=42,
                trace_llvm=True,
            )
        )

        rel_bin = work / f"math_release{exe_ext}"
        probes.append(
            _record_build_and_run_probe(
                probe_id="math_exit42_release",
                category="build-run",
                build_cmd=[
                    str(agni_abs), "build", str(math_src), "--release", "-o", str(rel_bin), "--format", "json"
                ],
                out_bin=rel_bin,
                run_args=[],
                cwd=work,
                env=env,
                timeout=timeout,
                expected_build_exit=0,
                expected_run_exit=42,
                trace_llvm=True,
            )
        )

        # 6. Runtime-input probe (anti-constant-folding)
        rt_bin = work / f"runtime_input{exe_ext}"
        probes.append(
            _record_build_and_run_probe(
                probe_id="runtime_input_exit42",
                category="anti-fold",
                build_cmd=[str(agni_abs), "build", str(rt_src), "-o", str(rt_bin), "--format", "json"],
                out_bin=rt_bin,
                run_args=["probe"],
                cwd=work,
                env=env,
                timeout=timeout,
                expected_build_exit=0,
                expected_run_exit=42,
                trace_llvm=True,
            )
        )

        # 7. --backend=llvm and --backend=auto at O0
        for backend in ("llvm", "auto"):
            b_bin = work / f"math_{backend}_o0{exe_ext}"
            probes.append(
                _record_build_and_run_probe(
                    probe_id=f"backend_{backend}_o0",
                    category="backend",
                    build_cmd=[
                        str(agni_abs),
                        "build",
                        str(math_src),
                        f"--backend={backend}",
                        "--opt-level=0",
                        "-o",
                        str(b_bin),
                        "--format",
                        "json",
                    ],
                    out_bin=b_bin,
                    run_args=[],
                    cwd=work,
                    env=env,
                    timeout=timeout,
                    expected_build_exit=0,
                    expected_run_exit=42,
                    trace_llvm=True,
                )
            )

        # 8. C-import / bind-c + C-source probe
        c_proj = work / "c_interop_project"
        new_probe = _record_simple_probe(
            probe_id="c_interop_new",
            category="c-interop",
            cmd=[str(agni_abs), "new", str(c_proj)],
            cwd=work,
            env=env,
            timeout=timeout,
        )
        probes.append(new_probe)
        if new_probe["status"] == "passed":
            calc_dir = c_proj / "calc"
            calc_dir.mkdir(parents=True, exist_ok=True)
            header = calc_dir / "calc.h"
            header.write_text("int native_add(int a, int b);\n", encoding="utf-8")
            (calc_dir / "calc.c").write_text(
                '#include "calc.h"\nint native_add(int a, int b) { return a + b; }\n',
                encoding="utf-8",
            )
            bind_out = work / "native_ffi.agni"
            probes.append(
                _record_simple_probe(
                    probe_id="c_interop_bind_c",
                    category="c-interop",
                    cmd=[
                        str(agni_abs),
                        "bind-c",
                        "--header",
                        str(header),
                        "--module",
                        "native_ffi",
                        "--target",
                        target_profile,
                        "--out",
                        str(bind_out),
                    ],
                    cwd=work,
                    env=env,
                    timeout=timeout,
                    artifact_path=bind_out,
                    trace_llvm=True,
                )
            )
            manifest = c_proj / "agni.toml"
            if manifest.is_file():
                with manifest.open("a", encoding="utf-8") as fh:
                    fh.write(
                        '\n[c-source.calc]\npath = "calc"\nfiles = ["calc.c"]\n'
                        'headers = ["calc.h"]\nmodule = "calc"\n'
                    )
                main_agni = c_proj / "src" / "main.agni"
                main_agni.parent.mkdir(parents=True, exist_ok=True)
                main_agni.write_text(
                    "module main;\nimport calc;\n"
                    "fn main(): i32 { unsafe { return calc::native_add(20, 22); } }\n",
                    encoding="utf-8",
                )
                probes.append(
                    _record_simple_probe(
                        probe_id="c_interop_run",
                        category="c-interop",
                        cmd=[str(agni_abs), "run", "--offline", "--manifest-path", str(manifest)],
                        cwd=work,
                        env=env,
                        timeout=timeout,
                        expected_exit=42,
                    )
                )
        else:
            for skipped_id in ("c_interop_bind_c", "c_interop_run"):
                probes.append({
                    "id": skipped_id,
                    "category": "c-interop",
                    "status": "skipped",
                    "command": [],
                    "exitCode": None,
                    "expectedExitCode": 42 if skipped_id == "c_interop_run" else 0,
                    "elapsedMs": 0.0,
                    "stdout": "",
                    "stderr": "",
                    "artifact": None,
                    "llvmMapped": {"observed": False, "mapped": None, "method": "skipped", "evidence": []},
                    "details": {"reason": "c_interop_new failed"},
                })

        # 9. E9000 missing-tool override refusal checks (relative existing file & absent path)
        rel_name = "relative_dummy_tool"
        (work / rel_name).write_bytes(b"not-a-tool")
        absent_path = str(work / "absent-tool")
        e9000_out = work / f"e9000_probe{exe_ext}"
        for env_name in OVERRIDE_ENV_VARS:
            for case_label, bad_val in (("relative", rel_name), ("absent", absent_path)):
                ov_env = {**env, env_name: bad_val}
                probes.append(
                    _record_simple_probe(
                        probe_id=f"e9000_{env_name.lower()}_{case_label}",
                        category="override-refusal",
                        cmd=[str(agni_abs), "build", str(math_src), "-o", str(e9000_out), "--format", "json"],
                        cwd=work,
                        env=ov_env,
                        timeout=timeout,
                        expected_exit=1,
                        validator=lambda p, name=env_name: (
                            _has_e9000_for(p.stdout, name),
                            {"expectedCode": "E9000", "expectedEnv": name},
                        ),
                    )
                )
    finally:
        if work_ctx is not None:
            work_ctx.cleanup()

    passed = sum(1 for p in probes if p["status"] == "passed")
    failed = sum(1 for p in probes if p["status"] == "failed")
    skipped = sum(1 for p in probes if p["status"] == "skipped")

    report = {
        "schema": 1,
        "generatedAt": datetime.now(timezone.utc).isoformat(),
        "mode": mode,
        "host": {
            "profile": host_profile,
            "os": platform.system(),
            "release": platform.release(),
            "arch": platform.machine(),
            "python": platform.python_version(),
        },
        "target": target_profile,
        "agni": {
            "path": str(agni_abs),
            "sha256": agni_sha,
            "bytes": agni_bytes,
            "version": version_str,
        },
        "summary": {
            "total": len(probes),
            "passed": passed,
            "failed": failed,
            "skipped": skipped,
        },
        "probes": probes,
    }
    out_file = out_dir / "probes.json"
    out_file.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    return report


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--agni", type=Path, required=True, help="path to agni executable")
    parser.add_argument("--out", type=Path, required=True, help="output directory for probes.json")
    parser.add_argument("--mode", choices=("clean", "provisioned"), default="provisioned")
    parser.add_argument("--target", default=None, help="target profile name")
    parser.add_argument("--timeout", type=int, default=120, help="per-probe timeout in seconds")
    parser.add_argument("--keep-work", action="store_true", help="retain temporary probe workspace")
    args = parser.parse_args(argv)
    try:
        report = run_baseline_probes(
            agni_path=args.agni,
            out_dir=args.out,
            mode=args.mode,
            target=args.target,
            timeout=args.timeout,
            keep_work=args.keep_work,
        )
    except (OSError, ValueError, subprocess.SubprocessError) as exc:
        print(f"baseline_probe: error: {exc}", file=sys.stderr)
        return 1
    s = report["summary"]
    print(f"baseline_probe: {s['passed']}/{s['total']} passed, {s['failed']} failed, {s['skipped']} skipped")
    return 0 if s["failed"] == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
