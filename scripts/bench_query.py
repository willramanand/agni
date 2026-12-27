"""Benchmark Agni agent query commands in a fresh relocated install."""

from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import platform
import shutil
import statistics
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
GEN_BUNDLE = ROOT / "scripts" / "gen_agent_bundle.py"
STDLIB_DIR = ROOT / "stdlib"

# Provisional warm p95 budgets from Handoff v2 §11 (milliseconds).
BUDGETS_MS: dict[str, float] = {
    "guide": 100.0,
    "examples": 100.0,
    "explain": 100.0,
    "api": 150.0,
    "search": 250.0,
    "context": 300.0,
}


def _percentile(values: list[float], pct: float) -> float:
    ordered = sorted(values)
    idx = (len(ordered) - 1) * (pct / 100.0)
    lo = int(idx)
    hi = min(lo + 1, len(ordered) - 1)
    frac = idx - lo
    return ordered[lo] * (1.0 - frac) + ordered[hi] * frac


def _stripped_env() -> dict[str, str]:
    env: dict[str, str] = {
        "NO_COLOR": "1",
        "AGNI_DAEMON": "off",
        "AGNI_STD_CACHE": "off",
        "AGNI_JOBS": "1",
        "AGNI_BUILD_JOBS": "1",
        "AGNI_FRONTEND_THREADS": "1",
    }
    if os.name == "nt":
        sysroot = os.environ.get("SystemRoot") or os.environ.get("WINDIR") or r"C:\Windows"
        env["SystemRoot"] = sysroot
        env["WINDIR"] = sysroot
        env["PATH"] = str(Path(sysroot) / "System32")
    else:
        env["PATH"] = ""
    return env


def _stage_install(install_root: Path, agni_exe: Path, bundle_dir: Path) -> Path:
    bin_dir = install_root / "bin"
    std_dir = install_root / "share" / "agni" / "stdlib"
    agents_dir = install_root / "share" / "agni" / "agents"
    bin_dir.mkdir(parents=True, exist_ok=True)
    std_dir.mkdir(parents=True, exist_ok=True)
    agents_dir.mkdir(parents=True, exist_ok=True)

    exe_name = "agni.exe" if agni_exe.suffix.lower() == ".exe" else "agni"
    relocated = bin_dir / exe_name
    shutil.copy2(agni_exe, relocated)

    for src in STDLIB_DIR.rglob("*.agni"):
        dst = std_dir / src.relative_to(STDLIB_DIR)
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(src, dst)

    for json_file in bundle_dir.glob("*.json"):
        shutil.copy2(json_file, agents_dir / json_file.name)

    return relocated


def _prepare_project(proj_dir: Path, agni_exe: Path) -> None:
    (proj_dir / "src").mkdir(parents=True, exist_ok=True)
    (proj_dir / "agni.toml").write_text(
        "\n".join(
            [
                "[package]",
                'name = "bench_proj"',
                'version = "0.1.0"',
                'entry = "src/main.agni"',
                "",
            ]
        ),
        encoding="utf-8",
    )
    (proj_dir / "src" / "main.agni").write_text(
        "\n".join(
            [
                "module bench_proj;",
                "pub fn add(a: i32, b: i32): i32 { return a + b; }",
                "fn main(): i32 { return add(20, 22) - 42; }",
                "",
            ]
        ),
        encoding="utf-8",
    )
    fetch = subprocess.run(
        [str(agni_exe), "fetch", "--manifest-path", str(proj_dir / "agni.toml")],
        cwd=proj_dir,
        env=_stripped_env(),
        stdin=subprocess.DEVNULL,
        capture_output=True,
        timeout=60,
    )
    if fetch.returncode != 0:
        raise RuntimeError(f"fetch failed: {fetch.stderr.decode('utf-8', 'replace')}")


def _run_timed(exe: Path, args: list[str], cwd: Path, env: dict[str, str]) -> tuple[float, int]:
    t0 = time.perf_counter()
    res = subprocess.run(
        [str(exe), *args],
        cwd=cwd,
        env=env,
        stdin=subprocess.DEVNULL,
        capture_output=True,
        timeout=120,
    )
    elapsed_ms = (time.perf_counter() - t0) * 1000.0
    if res.returncode != 0:
        raise RuntimeError(
            f"command failed ({res.returncode}): {args}\n"
            f"stdout={res.stdout.decode('utf-8', 'replace')[:400]}\n"
            f"stderr={res.stderr.decode('utf-8', 'replace')[:400]}"
        )
    return elapsed_ms, len(res.stdout)


def main() -> int:
    parser = argparse.ArgumentParser(description="Benchmark Agni agent query commands.")
    parser.add_argument("agni_exe", type=Path, help="Path to release agni executable")
    parser.add_argument("work_dir", type=Path, help="Scratch directory for staged install and project")
    parser.add_argument("--reps", type=int, default=30, help="Warm repetitions per command (default: 30)")
    parser.add_argument("--json-out", type=Path, default=None, help="Optional JSON report output path")
    args = parser.parse_args()

    agni_exe = args.agni_exe.resolve()
    work_root = args.work_dir.resolve()
    work_root.mkdir(parents=True, exist_ok=True)
    reps = max(1, args.reps)

    with tempfile.TemporaryDirectory(dir=work_root) as tmp:
        stage_root = Path(tmp).resolve()
        bundle_dir = stage_root / "bundle"
        bundle_dir.mkdir()
        gen = subprocess.run(
            [sys.executable, "-IB", str(GEN_BUNDLE), "--out", str(bundle_dir), "--agni-bin", str(agni_exe)],
            cwd=ROOT,
            env=dict(os.environ, AGNI_DAEMON="off", AGNI_STD_CACHE="off"),
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            encoding="utf-8",
            timeout=120,
        )
        if gen.returncode != 0:
            raise RuntimeError(f"gen_agent_bundle failed:\n{gen.stdout}\n{gen.stderr}")

        install_root = stage_root / "install"
        relocated = _stage_install(install_root, agni_exe, bundle_dir)
        agents_dir = install_root / "share" / "agni" / "agents"
        bundle_files = {
            p.name: p.stat().st_size for p in sorted(agents_dir.iterdir()) if p.is_file()
        }
        bundle_total_bytes = sum(bundle_files.values())

        proj_dir = stage_root / "proj"
        _prepare_project(proj_dir, relocated)
        env = _stripped_env()

        commands: list[tuple[str, list[str], Path]] = [
            ("guide", ["guide"], stage_root),
            ("examples", ["examples"], stage_root),
            ("explain", ["explain", "E0202", "--format", "json"], stage_root),
            ("api", ["api", "std::fs::read_to_string", "--format", "json"], stage_root),
            ("search", ["search", "read text file", "--format", "json"], stage_root),
            ("context", ["context", "--format", "json"], proj_dir),
        ]

        results: dict[str, dict[str, object]] = {}
        for name, cmd_args, cwd in commands:
            cold_ms, out_bytes = _run_timed(relocated, cmd_args, cwd, env)
            warm_samples: list[float] = []
            for _ in range(reps):
                ms, out_bytes = _run_timed(relocated, cmd_args, cwd, env)
                warm_samples.append(ms)
            med_ms = statistics.median(warm_samples)
            p95_ms = _percentile(warm_samples, 95.0)
            budget = BUDGETS_MS[name]
            results[name] = {
                "args": cmd_args,
                "cold_ms": round(cold_ms, 2),
                "warm_median_ms": round(med_ms, 2),
                "warm_p95_ms": round(p95_ms, 2),
                "budget_p95_ms": budget,
                "within_budget": p95_ms <= budget,
                "stdout_bytes": out_bytes,
            }

        # Baseline `check` timing on the same small prepared project.
        check_tmp = stage_root / "check_tmp"
        check_tmp.mkdir(parents=True, exist_ok=True)
        check_env = dict(
            env,
            TEMP=str(check_tmp),
            TMP=str(check_tmp),
            TMPDIR=str(check_tmp),
            LOCALAPPDATA=str(check_tmp),
            XDG_CACHE_HOME=str(check_tmp),
        )
        check_cold_ms, check_bytes = _run_timed(
            relocated,
            ["check", "--manifest-path", str(proj_dir / "agni.toml"), "--locked", "--offline", "--format", "json"],
            proj_dir,
            check_env,
        )
        check_warm = [
            _run_timed(
                relocated,
                ["check", "--manifest-path", str(proj_dir / "agni.toml"), "--locked", "--offline", "--format", "json"],
                proj_dir,
                check_env,
            )[0]
            for _ in range(min(reps, 10))
        ]

        report: dict[str, object] = {
            "platform": {
                "system": platform.system(),
                "release": platform.release(),
                "platform": platform.platform(),
                "machine": platform.machine(),
                "processor": platform.processor(),
                "cpu_count": os.cpu_count(),
            },
            "reps": reps,
            "bundle_bytes_total": bundle_total_bytes,
            "bundle_files": bundle_files,
            "commands": results,
            "project_check": {
                "cold_ms": round(check_cold_ms, 2),
                "warm_median_ms": round(statistics.median(check_warm), 2),
                "warm_p95_ms": round(_percentile(check_warm, 95.0), 2),
                "stdout_bytes": check_bytes,
            },
        }

    print(
        f"platform={report['platform']['platform']} cpu={report['platform']['processor']} "
        f"cores={report['platform']['cpu_count']} reps={reps}"
    )
    print(f"bundle_total_bytes={bundle_total_bytes}")
    for fname, fbytes in bundle_files.items():
        print(f"  {fname}: {fbytes} bytes")
    print(f"{'command':<10} {'cold_ms':>9} {'med_ms':>9} {'p95_ms':>9} {'budget':>8} {'bytes':>8} {'status':>6}")
    for name, row in results.items():
        status = "OK" if row["within_budget"] else "OVER"
        print(
            f"{name:<10} {row['cold_ms']:>9.2f} {row['warm_median_ms']:>9.2f} {row['warm_p95_ms']:>9.2f} "
            f"{row['budget_p95_ms']:>8.1f} {row['stdout_bytes']:>8} {status:>6}"
        )
    chk = report["project_check"]
    print(
        f"{'check':<10} {chk['cold_ms']:>9.2f} {chk['warm_median_ms']:>9.2f} {chk['warm_p95_ms']:>9.2f} "
        f"{'-':>8} {chk['stdout_bytes']:>8} {'REF':>6}"
    )

    if args.json_out is not None:
        args.json_out.parent.mkdir(parents=True, exist_ok=True)
        args.json_out.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
