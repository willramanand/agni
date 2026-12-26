#!/usr/bin/env python3
"""Stock compiler stage profiler using AGNI_INTERNAL_TIMINGS_DETAIL=1 (P01.1/P01.6).

Runs an Agni executable across classic-10k build, mixed build, classic-10k check-only,
and mixed check-only workloads in isolated disposable directories, parses both `0.2`
and companion `0.2-detail` timing files, aggregates stage breakdowns and critical-path
shares, and emits a ranked hotspot report (JSON + Markdown).
"""
from __future__ import annotations

import argparse
from datetime import datetime, timezone
import json
import os
from pathlib import Path
import shutil
import statistics
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent.parent
PROFILE_SCHEMA = "agni-compiler-profile/1"
DEFAULT_WORKLOADS: tuple[str, ...] = (
    "classic-10k-build",
    "mixed-build",
    "classic-10k-check",
    "mixed-check",
)


def _is_nested_stage(name: str, declared_nested: set[str]) -> bool:
    if name in declared_nested:
        return True
    return "." in name or name in {
        "llvm_ir",
        "object_generation",
        "llvm_passes",
        "llvm_mc_emit",
        "fast_x64",
        "sink_check",
        "summary_write",
    }


def parse_timings_pair(timings_path: Path, detail_path: Path | None = None) -> dict:
    """Parse a 0.2 timings JSON file and optional 0.2-detail companion JSON."""
    base = json.loads(timings_path.read_text(encoding="utf-8"))
    if detail_path is None:
        candidate = Path(str(timings_path) + ".detail.json")
        detail_path = candidate if candidate.is_file() else None

    detail: dict | None = None
    if detail_path is not None and detail_path.is_file():
        loaded = json.loads(detail_path.read_text(encoding="utf-8"))
        if isinstance(loaded, dict) and loaded.get("schema_version") == "0.2-detail":
            detail = loaded

    total_ms = float(base.get("total_ms", 0.0))
    untimed_ms = float(base.get("untimed_ms", 0.0))
    declared_nested = set(base.get("nested_stages") or [])
    raw_stages = {str(k): float(v) for k, v in (base.get("milliseconds") or {}).items()}
    memory = base.get("memory") or {}
    counters = base.get("counters") or {}

    if detail is not None:
        total_ms = float(detail.get("total_ms", total_ms))
        untimed_ms = float(detail.get("untimed_ms", untimed_ms))
        top_level = {str(k): float(v) for k, v in (detail.get("top_level_stages_ms") or {}).items()}
        nested = {str(k): float(v) for k, v in (detail.get("nested_stages_ms") or {}).items()}
        exclusive = {str(k): float(v) for k, v in (detail.get("exclusive_stages_ms") or {}).items()}
        attempted = {str(k): float(v) for k, v in (detail.get("attempted_stages_ms") or {}).items()}
        adopted = {str(k): float(v) for k, v in (detail.get("adopted_stages_ms") or {}).items()}
        critical_raw = detail.get("critical_path_stages") or []
        retry_count = int(detail.get("retry_count", 0))
        d_mem = detail.get("memory") or memory
        peak_rss = int(d_mem.get("peak_rss_bytes", 0))
        working_set = int(d_mem.get("working_set_bytes", 0))
        detail_available = True
    else:
        top_level = {}
        nested = {}
        for name, ms in raw_stages.items():
            if _is_nested_stage(name, declared_nested):
                nested[name] = ms
            else:
                top_level[name] = ms
        exclusive = dict(top_level)
        for name, ms in nested.items():
            if "." in name and name.count(".") == 1:
                parent = name.split(".", 1)[0]
                if parent in exclusive:
                    exclusive[parent] = max(0.0, exclusive[parent] - ms)
        attempted = {}
        adopted = dict(raw_stages)
        critical_raw = [
            {"stage": name, "ms": ms, "exclusive_ms": exclusive.get(name, ms)}
            for name, ms in sorted(top_level.items(), key=lambda kv: (-kv[1], kv[0]))
        ]
        retry_count = 0
        peak_rss = int(memory.get("peak_rss_bytes", 0))
        working_set = int(memory.get("working_set_bytes", 0))
        detail_available = False

    critical_path = []
    for entry in critical_raw:
        stage = str(entry.get("stage", ""))
        ms = float(entry.get("ms", 0.0))
        excl = float(entry.get("exclusive_ms", ms))
        critical_path.append(
            {
                "stage": stage,
                "ms": ms,
                "exclusive_ms": excl,
                "share_of_total_pct": (ms / total_ms * 100.0) if total_ms > 0.0 else 0.0,
                "exclusive_share_pct": (excl / total_ms * 100.0) if total_ms > 0.0 else 0.0,
            }
        )

    return {
        "schema_0_2_version": base.get("schema_version"),
        "detail_available": detail_available,
        "cache_hit": bool(base.get("cache_hit", False)),
        "llvm_loaded": bool(base.get("llvm_loaded", False)),
        "total_ms": total_ms,
        "untimed_ms": untimed_ms,
        "top_level_stages_ms": top_level,
        "nested_stages_ms": nested,
        "exclusive_stages_ms": exclusive,
        "attempted_stages_ms": attempted,
        "adopted_stages_ms": adopted,
        "critical_path_stages": critical_path,
        "retry_count": retry_count,
        "counters": counters,
        "peak_rss_bytes": peak_rss,
        "working_set_bytes": working_set,
    }


def _stat_summary(values: list[float]) -> dict[str, float]:
    if not values:
        return {"median_ms": 0.0, "mean_ms": 0.0, "min_ms": 0.0, "max_ms": 0.0}
    return {
        "median_ms": round(float(statistics.median(values)), 3),
        "mean_ms": round(float(statistics.mean(values)), 3),
        "min_ms": round(float(min(values)), 3),
        "max_ms": round(float(max(values)), 3),
    }


def aggregate_samples(samples: list[dict]) -> dict:
    """Aggregate parsed timing samples into stage breakdowns and critical-path shares."""
    if not samples:
        raise ValueError("cannot aggregate empty sample list")

    totals = [float(s["total_ms"]) for s in samples]
    untimed = [float(s["untimed_ms"]) for s in samples]
    median_total = float(statistics.median(totals))

    top_names = sorted({k for s in samples for k in s["top_level_stages_ms"]})
    nested_names = sorted({k for s in samples for k in s["nested_stages_ms"]})

    stages: list[dict] = []
    for name in top_names:
        vals = [float(s["top_level_stages_ms"].get(name, 0.0)) for s in samples]
        excl_vals = [float(s["exclusive_stages_ms"].get(name, 0.0)) for s in samples]
        att_vals = [float(s["attempted_stages_ms"].get(name, 0.0)) for s in samples]
        ado_vals = [float(s["adopted_stages_ms"].get(name, 0.0)) for s in samples]
        st = _stat_summary(vals)
        excl_med = float(statistics.median(excl_vals))
        stages.append(
            {
                "stage": name,
                **st,
                "exclusive_median_ms": round(excl_med, 3),
                "attempted_median_ms": round(float(statistics.median(att_vals)), 3),
                "adopted_median_ms": round(float(statistics.median(ado_vals)), 3),
                "share_of_total_pct": round((st["median_ms"] / median_total * 100.0) if median_total > 0.0 else 0.0, 2),
                "exclusive_share_pct": round((excl_med / median_total * 100.0) if median_total > 0.0 else 0.0, 2),
            }
        )
    stages.sort(key=lambda r: (-r["median_ms"], r["stage"]))

    nested_summary: list[dict] = []
    for name in nested_names:
        vals = [float(s["nested_stages_ms"].get(name, 0.0)) for s in samples]
        st = _stat_summary(vals)
        nested_summary.append(
            {
                "stage": name,
                **st,
                "share_of_total_pct": round((st["median_ms"] / median_total * 100.0) if median_total > 0.0 else 0.0, 2),
            }
        )
    nested_summary.sort(key=lambda r: (-r["median_ms"], r["stage"]))

    return {
        "sample_count": len(samples),
        "detail_available": all(bool(s["detail_available"]) for s in samples),
        "llvm_loaded": any(bool(s["llvm_loaded"]) for s in samples),
        "total_ms": _stat_summary(totals),
        "untimed_ms": _stat_summary(untimed),
        "untimed_share_pct": round(
            (float(statistics.median(untimed)) / median_total * 100.0) if median_total > 0.0 else 0.0, 2
        ),
        "retry_count_total": sum(int(s.get("retry_count", 0)) for s in samples),
        "peak_rss_bytes_max": max(int(s.get("peak_rss_bytes", 0)) for s in samples),
        "critical_path_stages": stages,
        "nested_stages": nested_summary,
    }


def rank_hotspots(workload_reports: list[dict]) -> list[dict]:
    """Rank top-level stages across workloads by total median ms descending."""
    by_stage: dict[str, dict] = {}
    grand_total_ms = sum(float(w["summary"]["total_ms"]["median_ms"]) for w in workload_reports)

    for wr in workload_reports:
        wname = wr["workload"]
        for row in wr["summary"]["critical_path_stages"]:
            stage = row["stage"]
            entry = by_stage.setdefault(
                stage,
                {
                    "stage": stage,
                    "total_median_ms": 0.0,
                    "total_exclusive_ms": 0.0,
                    "workloads": {},
                },
            )
            entry["total_median_ms"] += float(row["median_ms"])
            entry["total_exclusive_ms"] += float(row["exclusive_ms"]) if "exclusive_ms" in row else float(row["exclusive_median_ms"])
            entry["workloads"][wname] = {
                "median_ms": row["median_ms"],
                "share_of_total_pct": row["share_of_total_pct"],
            }

    ranked: list[dict] = []
    for entry in by_stage.values():
        tot = round(entry["total_median_ms"], 3)
        excl = round(entry["total_exclusive_ms"], 3)
        ranked.append(
            {
                "stage": entry["stage"],
                "total_median_ms": tot,
                "total_exclusive_ms": excl,
                "aggregate_share_pct": round((tot / grand_total_ms * 100.0) if grand_total_ms > 0.0 else 0.0, 2),
                "workloads": entry["workloads"],
            }
        )
    ranked.sort(key=lambda r: (-r["total_median_ms"], r["stage"]))
    for idx, row in enumerate(ranked, start=1):
        row["rank"] = idx
    return ranked


def render_markdown(report: dict) -> str:
    """Render ranked hotspot summary as Markdown tables."""
    lines = [
        "# Agni Stock Compiler Profile",
        "",
        f"- Binary: `{report.get('binary', 'unknown')}` (`{report.get('binary_version', 'unknown')}`)",
        f"- Generated: `{report.get('created_at_utc', '')}`",
        "",
        "## Ranked Cross-Workload Hotspots",
        "",
        "| Rank | Stage | Sum Median (ms) | Sum Exclusive (ms) | Share of Total (%) |",
        "| ---: | --- | ---: | ---: | ---: |",
    ]
    for row in report.get("ranked_hotspots", []):
        lines.append(
            f"| {row['rank']} | `{row['stage']}` | {row['total_median_ms']:.3f} | "
            f"{row['total_exclusive_ms']:.3f} | {row['aggregate_share_pct']:.2f}% |"
        )
    lines.append("")

    for wr in report.get("workloads", []):
        s = wr["summary"]
        detail_flag = "yes" if s["detail_available"] else "no (0.2 fallback)"
        lines += [
            f"## Workload: `{wr['workload']}`",
            "",
            f"- Median total: **{s['total_ms']['median_ms']:.3f} ms** "
            f"(min {s['total_ms']['min_ms']:.3f}, max {s['total_ms']['max_ms']:.3f})",
            f"- Untimed: {s['untimed_ms']['median_ms']:.3f} ms ({s['untimed_share_pct']:.2f}%)",
            f"- `0.2-detail` present: {detail_flag}",
            f"- LLVM loaded: {'yes' if s['llvm_loaded'] else 'no'}",
            f"- Peak RSS max: {s['peak_rss_bytes_max']} bytes",
            "",
            "| Stage | Median (ms) | Exclusive (ms) | Share (%) | Excl Share (%) |",
            "| --- | ---: | ---: | ---: | ---: |",
        ]
        for row in s["critical_path_stages"]:
            lines.append(
                f"| `{row['stage']}` | {row['median_ms']:.3f} | {row['exclusive_median_ms']:.3f} | "
                f"{row['share_of_total_pct']:.2f}% | {row['exclusive_share_pct']:.2f}% |"
            )
        if s["nested_stages"]:
            lines += [
                "",
                "| Nested Stage | Median (ms) | Share (%) |",
                "| --- | ---: | ---: |",
            ]
            for row in s["nested_stages"]:
                lines.append(f"| `{row['stage']}` | {row['median_ms']:.3f} | {row['share_of_total_pct']:.2f}% |")
        lines.append("")

    return "\n".join(lines).rstrip() + "\n"


def _run_gen(script: str, args: list[str], timeout: int) -> None:
    cmd = [sys.executable, "-I", str(ROOT / "scripts" / script)] + args
    proc = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout, check=False)
    if proc.returncode != 0:
        raise RuntimeError(f"{script} failed ({proc.returncode}): {(proc.stderr or proc.stdout).strip()}")


def _prepare_workloads(work_dir: Path, seed: int, timeout: int) -> dict[str, Path]:
    fx = work_dir / "fixtures"
    classic_dir = fx / "classic-10k"
    mixed_dir = fx / "mixed"
    _run_gen("gen_project.py", ["--size", "10k", "--seed", str(seed), "--out", str(classic_dir)], timeout)
    _run_gen("gen_mixed_project.py", ["--out", str(mixed_dir), "--edit", "none", "--salt", str(seed)], timeout)
    return {
        "classic-10k": classic_dir / "agni" / "app" / "agni.toml",
        "mixed": mixed_dir / "agni.toml",
    }


def _first_line(cmd: list[str]) -> str:
    try:
        proc = subprocess.run(cmd, capture_output=True, text=True, timeout=10, check=False)
        for line in (proc.stdout or proc.stderr).splitlines():
            if line.strip():
                return line.strip()
    except (OSError, subprocess.TimeoutExpired):
        pass
    return "unknown"


def _run_workload(
    agni: Path,
    workload: str,
    manifest: Path,
    work_dir: Path,
    samples: int,
    timeout: int,
) -> dict:
    is_build = workload.endswith("-build")
    subcmd = "build" if is_build else "check"
    parsed_samples: list[dict] = []

    for i in range(samples):
        cache_dir = work_dir / "caches" / f"{workload}-{i}"
        timings_path = work_dir / "timings" / f"{workload}-{i}.json"
        cache_dir.mkdir(parents=True, exist_ok=True)
        timings_path.parent.mkdir(parents=True, exist_ok=True)

        env = dict(os.environ)
        env["AGNI_INTERNAL_TIMINGS_DETAIL"] = "1"
        env["AGNI_CACHE_DIR"] = str(cache_dir.resolve())
        env["AGNI_STD_CACHE"] = "off"
        env["AGNI_DAEMON"] = "off"

        cmd = [
            str(agni),
            subcmd,
            "--manifest-path",
            str(manifest),
            "--offline",
            "--no-daemon",
            "--cache-dir",
            str(cache_dir),
            "--timings",
            str(timings_path),
        ]
        if is_build:
            ext = ".exe" if os.name == "nt" else ""
            out_bin = work_dir / "bin" / f"{workload}-{i}{ext}"
            out_bin.parent.mkdir(parents=True, exist_ok=True)
            cmd.extend(["-o", str(out_bin)])

        proc = subprocess.run(cmd, env=env, capture_output=True, text=True, timeout=timeout, check=False)
        if proc.returncode != 0:
            raise RuntimeError(
                f"{workload} sample {i} failed ({proc.returncode}): {(proc.stderr or proc.stdout).strip()[:400]}"
            )
        if not timings_path.is_file():
            raise RuntimeError(f"{workload} sample {i} did not produce timings file {timings_path}")
        parsed_samples.append(parse_timings_pair(timings_path))

    return {
        "workload": workload,
        "command": subcmd,
        "summary": aggregate_samples(parsed_samples),
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    parser.add_argument("--agni", required=True, type=Path, help="Path to agni binary to profile.")
    parser.add_argument("--work-dir", type=Path, help="Disposable working directory.")
    parser.add_argument(
        "--workloads",
        default=",".join(DEFAULT_WORKLOADS),
        help=f"Comma-separated workloads (default: {','.join(DEFAULT_WORKLOADS)}).",
    )
    parser.add_argument("--samples", type=int, default=1, help="Cold samples per workload (>= 1).")
    parser.add_argument("--seed", type=int, default=1, help="Fixture seed.")
    parser.add_argument("--timeout", type=int, default=180, help="Per-invocation timeout seconds.")
    parser.add_argument("--out-json", type=Path, help="Write JSON report to this path.")
    parser.add_argument("--out-md", type=Path, help="Write Markdown report to this path.")
    args = parser.parse_args(argv)

    if not args.agni.is_file():
        parser.error(f"--agni not found: {args.agni}")
    if args.samples < 1:
        parser.error("--samples must be >= 1")
    workloads = [w.strip() for w in args.workloads.split(",") if w.strip()]
    unknown = [w for w in workloads if w not in DEFAULT_WORKLOADS]
    if unknown:
        parser.error(f"unknown workloads: {unknown}; expected subset of {list(DEFAULT_WORKLOADS)}")

    owns_work = args.work_dir is None
    work_dir = Path(tempfile.mkdtemp(prefix="agni-profile-")) if owns_work else args.work_dir.resolve()
    work_dir.mkdir(parents=True, exist_ok=True)
    try:
        manifests = _prepare_workloads(work_dir, args.seed, args.timeout)
        workload_reports: list[dict] = []
        for w in workloads:
            fixture_key = "classic-10k" if w.startswith("classic-10k-") else "mixed"
            workload_reports.append(
                _run_workload(args.agni.resolve(), w, manifests[fixture_key], work_dir, args.samples, args.timeout)
            )
        report = {
            "schema": PROFILE_SCHEMA,
            "created_at_utc": datetime.now(timezone.utc).isoformat(),
            "binary": str(args.agni),
            "binary_version": _first_line([str(args.agni.resolve()), "--version"]),
            "workloads": workload_reports,
            "ranked_hotspots": rank_hotspots(workload_reports),
        }
        md = render_markdown(report)
        if args.out_json:
            args.out_json.parent.mkdir(parents=True, exist_ok=True)
            args.out_json.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        if args.out_md:
            args.out_md.parent.mkdir(parents=True, exist_ok=True)
            args.out_md.write_text(md, encoding="utf-8")
        if not args.out_json and not args.out_md:
            print(md, end="")
        return 0
    finally:
        if owns_work:
            shutil.rmtree(work_dir, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
