#!/usr/bin/env python3
"""Everyday Agni Benchmark Suite Runner (AS-20).

Builds, runs, and verifies all 25 representative everyday Agni programs,
recording static simplicity metrics, compiler work counters (--timings),
build/run wall times (raw, median, IQR across reps), peak RSS, and binary size.
"""

from __future__ import annotations

import argparse
import ctypes
import ctypes.wintypes as wintypes
import datetime
import json
import os
import re
import shutil
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path

SUITE_DIR = Path(__file__).resolve().parent
PROGRAMS_DIR = SUITE_DIR / "programs"
REPO_ROOT = SUITE_DIR.parent.parent
DEFAULT_AGNIC = REPO_ROOT / "build-release" / "agnic.exe"

CATEGORIES = {
    "01_fn_basics": "ordinary_functions",
    "02_control_flow": "ordinary_functions",
    "03_fs_roundtrip": "files_io",
    "04_io_buffered": "files_io",
    "05_string_builder": "text_strings",
    "06_unicode_text": "text_strings",
    "07_json_parse_query": "json",
    "08_json_build_emit": "json",
    "09_slice_ops": "slices",
    "10_collections_map_list": "slices_collections",
    "11_error_try_wraps": "errors_try_wraps",
    "12_result_combinators": "errors_try_wraps",
    "13_closures_fn_traits": "callbacks_fn",
    "14_fn_pointers_dispatch": "callbacks_fn",
    "15_generics_bounds": "generics_interfaces",
    "16_interface_dyn_dispatch": "generics_interfaces",
    "17_sql_params_args": "sql_params",
    "18_sql_query_rows": "sql_params",
    "19_http_request": "http",
    "20_http_response": "http",
    "21_async_basic": "async_await",
    "22_async_borrows": "async_await",
    "23_threads_atomics": "threads_atomics",
    "24_linear_resource": "linear_resources",
    "25_descriptor_defaults": "descriptor_structs",
}


class PROCESS_MEMORY_COUNTERS(ctypes.Structure):
    _fields_ = [
        ("cb", wintypes.DWORD),
        ("PageFaultCount", wintypes.DWORD),
        ("PeakWorkingSetSize", ctypes.c_size_t),
        ("WorkingSetSize", ctypes.c_size_t),
        ("QuotaPeakPagedPoolUsage", ctypes.c_size_t),
        ("QuotaPagedPoolUsage", ctypes.c_size_t),
        ("QuotaPeakNonPagedPoolUsage", ctypes.c_size_t),
        ("QuotaNonPagedPoolUsage", ctypes.c_size_t),
        ("PagefileUsage", ctypes.c_size_t),
        ("PeakPagefileUsage", ctypes.c_size_t),
    ]


def _get_peak_rss_bytes(proc: subprocess.Popen) -> int | None:
    if sys.platform != "win32":
        return None
    try:
        psapi = ctypes.WinDLL("psapi", use_last_error=True)
        counters = PROCESS_MEMORY_COUNTERS()
        counters.cb = ctypes.sizeof(PROCESS_MEMORY_COUNTERS)
        handle = int(proc._handle)  # type: ignore[attr-defined]
        ok = psapi.GetProcessMemoryInfo(
            wintypes.HANDLE(handle),
            ctypes.byref(counters),
            counters.cb,
        )
        if ok:
            return int(counters.PeakWorkingSetSize)
    except Exception:
        return None
    return None


def run_measured(cmd: list[str], cwd: Path | None = None) -> tuple[int, str, str, float, int | None]:
    t0 = time.perf_counter()
    proc = subprocess.Popen(
        cmd,
        cwd=str(cwd) if cwd else None,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    stdout, stderr = proc.communicate()
    elapsed_ms = (time.perf_counter() - t0) * 1000.0
    peak_rss = _get_peak_rss_bytes(proc)
    return proc.returncode, stdout, stderr, elapsed_ms, peak_rss


def strip_comments_and_strings(src: str) -> str:
    # Remove line comments, block comments, and string literals (including $"...")
    pattern = re.compile(
        r'//[^\n]*|/\*[\s\S]*?\*/|\$?"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'',
        re.MULTILINE,
    )
    return pattern.sub(" ", src)


def analyze_source(path: Path) -> dict[str, int]:
    raw = path.read_text(encoding="utf-8")
    lines = raw.splitlines()
    code_lines = [
        ln for ln in lines
        if ln.strip() and not ln.strip().startswith("//")
    ]
    cleaned = strip_comments_and_strings(raw)
    return {
        "total_lines": len(lines),
        "loc": len(code_lines),
        "move_count": len(re.findall(r"\bmove\b", cleaned)),
        "discard_count": len(re.findall(r"\bdiscard\b", cleaned)),
        "from_count": len(re.findall(r"\bfrom\b", cleaned)),
        "unsafe_count": len(re.findall(r"\bunsafe\b", cleaned)),
        "at_attr_count": cleaned.count("@"),
    }


def summarize_samples(samples: list[float]) -> dict[str, object]:
    s = sorted(samples)
    med = statistics.median(s)
    if len(s) >= 4:
        q = statistics.quantiles(s, n=4, method="inclusive")
        iqr = q[2] - q[0]
    elif len(s) >= 2:
        iqr = s[-1] - s[0]
    else:
        iqr = 0.0
    return {
        "raw_ms": [round(x, 3) for x in samples],
        "median_ms": round(med, 3),
        "iqr_ms": round(iqr, 3),
        "min_ms": round(s[0], 3),
        "max_ms": round(s[-1], 3),
    }


def extract_timings(timings_path: Path) -> dict[str, object]:
    if not timings_path.exists():
        return {}
    data = json.loads(timings_path.read_text(encoding="utf-8"))
    counters = data.get("counters", {})
    keep_keys = [
        "bodies_checked",
        "user_bodies_checked",
        "std_bodies_checked",
        "borrow_runs",
        "user_borrow_runs",
        "std_borrow_runs",
        "instances_requested",
        "user_instances_requested",
        "std_instances_requested",
        "instances_created",
        "user_instances_created",
        "std_instances_created",
        "partition_keys_recomputed",
        "user_partition_keys_recomputed",
        "std_partition_keys_recomputed",
        "std_snapshot_hit",
        "daemon_program_hit",
    ]
    extracted_counters = {k: counters[k] for k in keep_keys if k in counters}
    stages = {}
    raw_stages = data.get("milliseconds", data.get("stages", {}))
    if isinstance(raw_stages, dict):
        stages = raw_stages
    elif isinstance(raw_stages, list):
        for item in raw_stages:
            if isinstance(item, dict) and "name" in item:
                stages[item["name"]] = item.get("ms", item.get("duration_ms"))
    return {
        "total_ms": data.get("total_ms"),
        "counters": extracted_counters,
        "stages": stages,
    }


def git_head() -> str:
    try:
        out = subprocess.check_output(
            ["git", "-C", str(REPO_ROOT), "rev-parse", "--short", "HEAD"],
            text=True,
        )
        return out.strip()
    except Exception:
        return "unknown"


def agnic_version(agnic: Path) -> str:
    try:
        out = subprocess.check_output([str(agnic), "--version"], text=True)
        return out.strip()
    except Exception:
        return "unknown"


def main() -> int:
    ap = argparse.ArgumentParser(description="Run Everyday Agni Benchmark Suite (AS-20)")
    ap.add_argument("--agnic", type=Path, default=DEFAULT_AGNIC)
    ap.add_argument("--reps", type=int, default=5)
    ap.add_argument("--opt-level", type=int, default=0, choices=[0, 1, 2, 3])
    ap.add_argument("--daemon", action="store_true", help="Use resident daemon (default: --no-daemon)")
    ap.add_argument("--only", type=str, default="", help="Substring filter on program name")
    ap.add_argument("--output", type=Path, default=None, help="Write JSON report to this path")
    ap.add_argument("--verify-only", action="store_true", help="Build and run once to verify outputs")
    args = ap.parse_args()

    agnic = args.agnic.resolve()
    if not agnic.exists():
        print(f"ERROR: agnic not found at {agnic}", file=sys.stderr)
        return 2

    reps = 1 if args.verify_only else args.reps
    programs = sorted(PROGRAMS_DIR.glob("*.agni"))
    if args.only:
        programs = [p for p in programs if args.only in p.stem]

    if not programs:
        print("ERROR: no programs matched", file=sys.stderr)
        return 2

    agnic_stat = agnic.stat()
    meta = {
        "suite_version": "1.0",
        "timestamp_utc": datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "git_head": git_head(),
        "agnic_path": str(agnic),
        "agnic_version": agnic_version(agnic),
        "agnic_size_bytes": agnic_stat.st_size,
        "agnic_mtime_utc": datetime.datetime.fromtimestamp(
            agnic_stat.st_mtime, datetime.timezone.utc
        ).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "opt_level": args.opt_level,
        "daemon": args.daemon,
        "reps": reps,
        "program_count": len(programs),
    }

    expected_path = SUITE_DIR / "expected_outputs.json"
    expected_outputs: dict[str, str] = {}
    if expected_path.exists():
        expected_outputs = json.loads(expected_path.read_text(encoding="utf-8"))

    results = []
    work_root = Path(tempfile.mkdtemp(prefix="agni_everyday_"))
    try:
        for idx, prog in enumerate(programs, 1):
            name = prog.stem
            category = CATEGORIES.get(name, "other")
            static = analyze_source(prog)

            build_times: list[float] = []
            build_rss: list[int] = []
            run_times: list[float] = []
            run_rss: list[int] = []
            timings_sample: dict[str, object] = {}
            outputs: list[str] = []
            bin_size = 0

            for r in range(reps):
                rep_dir = work_root / f"{name}_r{r}"
                rep_dir.mkdir(parents=True, exist_ok=True)
                out_exe = rep_dir / f"{name}.exe"
                cache_dir = rep_dir / "cache"
                timings_json = rep_dir / "timings.json"

                cmd = [
                    str(agnic),
                    "build",
                    str(prog),
                    "-o",
                    str(out_exe),
                    f"--opt-level={args.opt_level}",
                    "--cache-root",
                    str(cache_dir),
                    "--no-incremental",
                    "--timings",
                    str(timings_json),
                    "--daemon" if args.daemon else "--no-daemon",
                ]
                rc, bout, berr, bms, brss = run_measured(cmd)
                if rc != 0:
                    print(f"BUILD FAIL [{name}] rep {r}:\n{bout}\n{berr}", file=sys.stderr)
                    return 1
                build_times.append(bms)
                if brss is not None:
                    build_rss.append(brss)
                if r == 0:
                    bin_size = out_exe.stat().st_size
                    timings_sample = extract_timings(timings_json)

                run_dir = rep_dir / "run"
                run_dir.mkdir(parents=True, exist_ok=True)
                rrc, rout, rerr, rms, rrss = run_measured([str(out_exe)], cwd=run_dir)
                if rrc != 0:
                    print(f"RUN FAIL [{name}] rep {r} (rc={rrc}):\n{rout}\n{rerr}", file=sys.stderr)
                    return 1
                run_times.append(rms)
                if rrss is not None:
                    run_rss.append(rrss)
                outputs.append(rout.strip())

            # Verify deterministic output across all reps and against expected_outputs.json
            if len(set(outputs)) != 1:
                print(f"NONDETERMINISTIC OUTPUT [{name}]: {outputs}", file=sys.stderr)
                return 1
            if name in expected_outputs and outputs[0] != expected_outputs[name]:
                print(
                    f"OUTPUT MISMATCH [{name}]: got {outputs[0]!r}, expected {expected_outputs[name]!r}",
                    file=sys.stderr,
                )
                return 1

            entry = {
                "name": name,
                "category": category,
                "file": f"programs/{prog.name}",
                "stdout": outputs[0],
                "static": static,
                "binary_size_bytes": bin_size,
                "build_wall": summarize_samples(build_times),
                "build_peak_rss_bytes": {
                    "raw": build_rss,
                    "median": int(statistics.median(build_rss)) if build_rss else None,
                    "max": max(build_rss) if build_rss else None,
                },
                "run_wall": summarize_samples(run_times),
                "run_peak_rss_bytes": {
                    "raw": run_rss,
                    "median": int(statistics.median(run_rss)) if run_rss else None,
                    "max": max(run_rss) if run_rss else None,
                },
                "timings": timings_sample,
            }
            results.append(entry)
            print(
                f"[{idx:02d}/{len(programs):02d}] {name:<28} "
                f"loc={static['loc']:3d} "
                f"build={entry['build_wall']['median_ms']:7.1f}ms "
                f"run={entry['run_wall']['median_ms']:5.1f}ms "
                f"bin={bin_size // 1024:4d}KiB "
                f"out={outputs[0]!r}"
            )
    finally:
        shutil.rmtree(work_root, ignore_errors=True)

    summary = {
        "total_loc": sum(r["static"]["loc"] for r in results),
        "total_move": sum(r["static"]["move_count"] for r in results),
        "total_discard": sum(r["static"]["discard_count"] for r in results),
        "total_from": sum(r["static"]["from_count"] for r in results),
        "total_unsafe": sum(r["static"]["unsafe_count"] for r in results),
        "total_at_attr": sum(r["static"]["at_attr_count"] for r in results),
        "sum_build_median_ms": round(sum(r["build_wall"]["median_ms"] for r in results), 3),
        "median_build_ms": round(statistics.median(r["build_wall"]["median_ms"] for r in results), 3),
        "sum_run_median_ms": round(sum(r["run_wall"]["median_ms"] for r in results), 3),
        "median_binary_size_bytes": int(statistics.median(r["binary_size_bytes"] for r in results)),
    }

    report = {
        "meta": meta,
        "summary": summary,
        "programs": results,
    }
    if args.output:
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        print(f"Wrote {args.output}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
