"""Real desktop paired benchmark runner for B01, B02, B03, B04, B05, B07.

Runs interleaved AB/BA paired whole runs comparing a clean baseline Agni build
against the Android-branch candidate Agni build on deterministic `scripts/gen_project.py`
fixtures (10k / 100k seed 620) and matched target-aware fixtures.
"""

from __future__ import annotations

import hashlib
import json
import os
from pathlib import Path
import platform
import random
import shutil
import subprocess
import sys
import tempfile
import time
from typing import Any

from . import DEFAULT_RESAMPLES, DEFAULT_SEED
from .comparator import ValidationError, compare_records, export_bundle


def detect_host_identity() -> dict[str, str]:
    arch = platform.machine() or "unknown"
    proc = platform.processor() or ""
    if os.name == "nt":
        proc = os.environ.get("PROCESSOR_IDENTIFIER", proc) or proc
    cpu_family = " ".join(proc.strip().split()) or f"{platform.system()}-{arch}"
    return {
        "architecture": arch,
        "cpu_family": cpu_family,
        "os": platform.system().lower(),
    }


def _git_rev(repo_root: Path) -> str:
    try:
        out = subprocess.check_output(
            ["git", "-C", str(repo_root), "rev-parse", "--short=12", "HEAD"],
            stderr=subprocess.DEVNULL,
            text=True,
            timeout=10,
        )
        return out.strip()
    except Exception:
        return "unknown"


def _sha256_tree(root: Path) -> str:
    h = hashlib.sha256()
    for p in sorted(root.rglob("*")):
        if p.is_file():
            rel = p.relative_to(root).as_posix().encode("utf-8")
            h.update(rel)
            h.update(b"\0")
            h.update(p.read_bytes())
            h.update(b"\0")
    return h.hexdigest()


def _base_env(extra: dict[str, str] | None = None) -> dict[str, str]:
    env = dict(os.environ)
    env["AGNI_DAEMON"] = "0"
    if extra:
        env.update(extra)
    return env


def _time_command(
    cmd: list[str],
    *,
    cwd: Path,
    env: dict[str, str],
    timeout_s: int = 300,
) -> tuple[float, int, str, str]:
    t0 = time.perf_counter_ns()
    proc = subprocess.run(
        cmd,
        cwd=str(cwd),
        env=env,
        capture_output=True,
        text=True,
        timeout=timeout_s,
    )
    elapsed_ms = (time.perf_counter_ns() - t0) / 1_000_000.0
    return max(elapsed_ms, 0.001), proc.returncode, proc.stdout, proc.stderr


def _generate_project(repo_root: Path, size: str, seed: int, out_dir: Path, edit: str = "none", salt: int = 1) -> Path:
    gen_script = repo_root / "scripts" / "gen_project.py"
    if not gen_script.is_file():
        raise FileNotFoundError(f"missing generator script: {gen_script}")
    cmd = [
        sys.executable,
        "-I",
        str(gen_script),
        "--size",
        size,
        "--seed",
        str(seed),
        "--out",
        str(out_dir),
        "--edit",
        edit,
        "--salt",
        str(salt),
    ]
    res = subprocess.run(cmd, capture_output=True, text=True, timeout=180)
    if res.returncode != 0:
        raise RuntimeError(f"gen_project.py failed ({res.returncode}): {res.stderr.strip()}")
    return out_dir / "agni"


def _ab_schedule(pairs: int, seed: int) -> list[str]:
    rng = random.Random(seed)
    return [rng.choice(("AB", "BA")) for _ in range(pairs)]


def _run_paired_case(
    *,
    name: str,
    pairs: int,
    warmups: int,
    seed: int,
    run_baseline: Any,
    run_candidate: Any,
) -> tuple[list[float], list[float], dict[str, Any]]:
    for w in range(warmups):
        run_baseline(w, warmup=True)
        run_candidate(w, warmup=True)

    schedule = _ab_schedule(pairs, seed)
    b_samples: list[float] = []
    c_samples: list[float] = []
    meta_last: dict[str, Any] = {}

    for idx, order in enumerate(schedule):
        if order == "AB":
            b_ms, _ = run_baseline(idx, warmup=False)
            c_ms, meta = run_candidate(idx, warmup=False)
        else:
            c_ms, meta = run_candidate(idx, warmup=False)
            b_ms, _ = run_baseline(idx, warmup=False)
        b_samples.append(b_ms)
        c_samples.append(c_ms)
        if meta:
            meta_last = meta
    return b_samples, c_samples, meta_last


def _find_entry_pkg(agni_dir: Path) -> Path:
    for cand in (agni_dir / "app", agni_dir / "pkg0", agni_dir):
        if (cand / "agni.toml").is_file():
            return cand
    for toml in sorted(agni_dir.glob("*/agni.toml")):
        return toml.parent
    return agni_dir


def _write_android_fixture(fixture_dir: Path, *, include_main: bool = False) -> Path:
    fixture_dir.mkdir(parents=True, exist_ok=True)
    src = fixture_dir / ("android_obj_main.agni" if include_main else "android_obj_bench.agni")
    main_block = "\nfn main(): i32 { return os_tag(); }\n" if include_main else ""
    src.write_text(
        """module android_obj_bench;

@target::os("android") pub fn os_tag(): i32 { return 10; }
@target::os("linux") pub fn os_tag(): i32 { return 20; }
@target::os("windows") pub fn os_tag(): i32 { return 30; }

pub fn mix_u64(x: u64, y: u64): u64 {
    var acc: u64 = x ^ (y << 7);
    var i: u64 = 0;
    while (i < 64) {
        acc = (acc *% 6364136223846793005) +% 1442695040888963407;
        acc = acc ^ (acc >> 17);
        i += 1;
    }
    return acc;
}

export C fn bench_total(qty: i64, cents: i64): i64 {
    if (qty < 0 || cents < 0) {
        return -1;
    }
    return qty * cents + (os_tag() as i64);
}
""" + main_block,
        encoding="utf-8",
    )
    return src


def _parse_work_counters(stdout: str, stderr: str) -> dict[str, float]:
    """Extract compiler work/no-op counters from JSON or key=value telemetry when emitted."""
    combined = stdout + "\n" + stderr
    counters: dict[str, float] = {
        "extra_processes": 0.0,
        "extra_cgus": 0.0,
        "extra_sdk_scans": 0.0,
        "llvm_loaded": 0.0,
        "cgu_count": 0.0,
        "c_compile_count": 0.0,
        "archive_count": 0.0,
        "link_count": 0.0,
        "vendor_stage_count": 0.0,
        "uix_regen_count": 0.0,
        "full_ndk_scans": 0.0,
        "external_discovery_processes": 0.0,
    }
    for line in combined.splitlines():
        s = line.strip()
        if s.startswith("{") and s.endswith("}"):
            try:
                obj = json.loads(s)
            except json.JSONDecodeError:
                continue
            if isinstance(obj, dict):
                for key in list(counters.keys()):
                    if key in obj and isinstance(obj[key], (int, float)):
                        counters[key] = float(obj[key])
    return counters


def run_desktop_suite(
    *,
    baseline_bin: Path,
    candidate_bin: Path,
    repo_root: Path,
    out_dir: Path,
    budgets: list[str],
    pairs: int = 5,
    warmups: int = 1,
    seed: int = 620,
    ndk_path: Path | None = None,
    runtime_pack: Path | None = None,
    include_100k: bool = False,
) -> int:
    if not baseline_bin.is_file():
        sys.stderr.write(f"ERROR: baseline agni binary not found: {baseline_bin}\n")
        return 3
    if not candidate_bin.is_file():
        sys.stderr.write(f"ERROR: candidate agni binary not found: {candidate_bin}\n")
        return 3

    out = out_dir.resolve()
    out.mkdir(parents=True, exist_ok=True)
    work_ctx = tempfile.TemporaryDirectory(prefix="agni-bench-work-")
    work = Path(work_ctx.name)
    try:
        return _run_desktop_suite_inner(
            baseline_bin=baseline_bin,
            candidate_bin=candidate_bin,
            repo_root=repo_root,
            out=out,
            work=work,
            budgets=budgets,
            pairs=pairs,
            warmups=warmups,
            seed=seed,
            ndk_path=ndk_path,
            runtime_pack=runtime_pack,
            include_100k=include_100k,
        )
    finally:
        work_ctx.cleanup()


def _run_desktop_suite_inner(
    *,
    baseline_bin: Path,
    candidate_bin: Path,
    repo_root: Path,
    out: Path,
    work: Path,
    budgets: list[str],
    pairs: int,
    warmups: int,
    seed: int,
    ndk_path: Path | None,
    runtime_pack: Path | None,
    include_100k: bool,
) -> int:
    host = detect_host_identity()
    rev = _git_rev(repo_root)
    requested = {b.upper() for b in budgets}
    sizes = ["10k", "100k"] if include_100k else ["10k"]

    proj_roots: dict[str, Path] = {}
    for sz in sizes:
        proj_roots[sz] = _generate_project(repo_root, sz, seed, work / f"proj_{sz}_seed{seed}")

    fixture_hash = hashlib.sha256(
        "|".join(f"{sz}:{_sha256_tree(proj_roots[sz])}" for sz in sorted(proj_roots)).encode("utf-8")
    ).hexdigest()

    baseline_benchmarks: dict[str, Any] = {}
    candidate_benchmarks: dict[str, Any] = {}
    skipped: list[dict[str, str]] = []

    # B01: 10k (and optional 100k) check, clean dev/O2, and leaf edit
    if "B01" in requested:
        for sz in sizes:
            entry_pkg = _find_entry_pkg(proj_roots[sz])

            # 1) check
            def _make_check(exe: Path, cache_tag: str) -> Any:
                def _run(idx: int, warmup: bool) -> tuple[float, dict[str, Any]]:
                    cache_dir = work / "caches" / f"b01_check_{sz}_{cache_tag}_{idx}_{int(warmup)}"
                    shutil.rmtree(cache_dir, ignore_errors=True)
                    env = _base_env({"AGNI_CACHE_DIR": str(cache_dir)})
                    ms, rc, so, se = _time_command([str(exe), "check"], cwd=entry_pkg, env=env)
                    if rc != 0:
                        raise RuntimeError(f"{exe} check failed ({rc}): {se[:300]}")
                    return ms, {}
                return _run

            b_s, c_s, _ = _run_paired_case(
                name=f"B01-check-{sz}",
                pairs=pairs,
                warmups=warmups,
                seed=seed + 1,
                run_baseline=_make_check(baseline_bin, "base"),
                run_candidate=_make_check(candidate_bin, "cand"),
            )
            baseline_benchmarks[f"B01-check-{sz}"] = {"budget_id": "B01", "unit": "ms", "samples": b_s}
            candidate_benchmarks[f"B01-check-{sz}"] = {"budget_id": "B01", "unit": "ms", "samples": c_s}

            # 2) clean dev build
            def _make_build(exe: Path, cache_tag: str, opt_args: list[str]) -> Any:
                def _run(idx: int, warmup: bool) -> tuple[float, dict[str, Any]]:
                    out_bin = work / "bins" / f"b01_{sz}_{cache_tag}_{idx}_{int(warmup)}.exe"
                    out_bin.parent.mkdir(parents=True, exist_ok=True)
                    cache_dir = work / "caches" / f"b01_build_{sz}_{cache_tag}_{idx}_{int(warmup)}"
                    shutil.rmtree(cache_dir, ignore_errors=True)
                    env = _base_env({"AGNI_CACHE_DIR": str(cache_dir)})
                    ms, rc, so, se = _time_command(
                        [str(exe), "build", *opt_args, "-o", str(out_bin)], cwd=entry_pkg, env=env
                    )
                    if rc != 0:
                        raise RuntimeError(f"{exe} build failed ({rc}): {se[:300]}")
                    return ms, {}
                return _run

            b_s, c_s, _ = _run_paired_case(
                name=f"B01-clean-dev-{sz}",
                pairs=pairs,
                warmups=warmups,
                seed=seed + 2,
                run_baseline=_make_build(baseline_bin, "base_dev", []),
                run_candidate=_make_build(candidate_bin, "cand_dev", []),
            )
            baseline_benchmarks[f"B01-clean-dev-{sz}"] = {"budget_id": "B01", "unit": "ms", "samples": b_s}
            candidate_benchmarks[f"B01-clean-dev-{sz}"] = {"budget_id": "B01", "unit": "ms", "samples": c_s}

            b_s, c_s, _ = _run_paired_case(
                name=f"B01-clean-o2-{sz}",
                pairs=pairs,
                warmups=warmups,
                seed=seed + 3,
                run_baseline=_make_build(baseline_bin, "base_o2", ["--release"]),
                run_candidate=_make_build(candidate_bin, "cand_o2", ["--release"]),
            )
            baseline_benchmarks[f"B01-clean-o2-{sz}"] = {"budget_id": "B01", "unit": "ms", "samples": b_s}
            candidate_benchmarks[f"B01-clean-o2-{sz}"] = {"budget_id": "B01", "unit": "ms", "samples": c_s}

            # 3) leaf edit (warm cache + salted leaf edit so every measured trial avoids content-cache collision)
            leaf_base_tree = work / f"leaf_base_{sz}"
            leaf_cand_tree = work / f"leaf_cand_{sz}"
            leaf_base_agni = _generate_project(repo_root, sz, seed, leaf_base_tree, edit="none", salt=1)
            leaf_cand_agni = _generate_project(repo_root, sz, seed, leaf_cand_tree, edit="none", salt=1)
            leaf_base_pkg = _find_entry_pkg(leaf_base_agni)
            leaf_cand_pkg = _find_entry_pkg(leaf_cand_agni)
            leaf_base_cache = work / "caches" / f"b01_leaf_base_{sz}"
            leaf_cand_cache = work / "caches" / f"b01_leaf_cand_{sz}"
            leaf_base_out = work / "bins" / f"b01_leaf_base_{sz}.exe"
            leaf_cand_out = work / "bins" / f"b01_leaf_cand_{sz}.exe"
            leaf_base_out.parent.mkdir(parents=True, exist_ok=True)
            _time_command([str(baseline_bin), "build", "-o", str(leaf_base_out)], cwd=leaf_base_pkg, env=_base_env({"AGNI_CACHE_DIR": str(leaf_base_cache)}))
            _time_command([str(candidate_bin), "build", "-o", str(leaf_cand_out)], cwd=leaf_cand_pkg, env=_base_env({"AGNI_CACHE_DIR": str(leaf_cand_cache)}))

            def _make_leaf(exe: Path, tree_dir: Path, pkg_dir: Path, out_bin: Path, cache_dir: Path) -> Any:
                def _run(idx: int, warmup: bool) -> tuple[float, dict[str, Any]]:
                    salt = (idx + 100) if warmup else (idx + 1)
                    _generate_project(repo_root, sz, seed, tree_dir, edit="leaf", salt=salt)
                    ms, rc, _, se = _time_command(
                        [str(exe), "build", "-o", str(out_bin)],
                        cwd=pkg_dir,
                        env=_base_env({"AGNI_CACHE_DIR": str(cache_dir)}),
                    )
                    if rc != 0:
                        raise RuntimeError(f"{exe} leaf build failed ({rc}): {se[:300]}")
                    return ms, {}
                return _run

            b_s, c_s, _ = _run_paired_case(
                name=f"B01-leaf-edit-{sz}",
                pairs=pairs,
                warmups=warmups,
                seed=seed + 4,
                run_baseline=_make_leaf(baseline_bin, leaf_base_tree, leaf_base_pkg, leaf_base_out, leaf_base_cache),
                run_candidate=_make_leaf(candidate_bin, leaf_cand_tree, leaf_cand_pkg, leaf_cand_out, leaf_cand_cache),
            )
            baseline_benchmarks[f"B01-leaf-edit-{sz}"] = {"budget_id": "B01", "unit": "ms", "samples": b_s}
            candidate_benchmarks[f"B01-leaf-edit-{sz}"] = {"budget_id": "B01", "unit": "ms", "samples": c_s}

    # B02: Desktop warm no-op
    if "B02" in requested:
        entry_pkg = _find_entry_pkg(proj_roots["10k"])
        base_out = work / "noop" / "base.exe"
        cand_out = work / "noop" / "cand.exe"
        base_out.parent.mkdir(parents=True, exist_ok=True)
        base_cache = work / "caches" / "b02_base"
        cand_cache = work / "caches" / "b02_cand"
        # Prime both caches once
        _time_command([str(baseline_bin), "build", "-o", str(base_out)], cwd=entry_pkg, env=_base_env({"AGNI_CACHE_DIR": str(base_cache)}))
        _time_command([str(candidate_bin), "build", "-o", str(cand_out)], cwd=entry_pkg, env=_base_env({"AGNI_CACHE_DIR": str(cand_cache)}))

        def _noop_arm(exe: Path, out_bin: Path, cache_dir: Path) -> Any:
            def _run(idx: int, warmup: bool) -> tuple[float, dict[str, Any]]:
                ms, rc, so, se = _time_command(
                    [str(exe), "build", "-o", str(out_bin)],
                    cwd=entry_pkg,
                    env=_base_env({"AGNI_CACHE_DIR": str(cache_dir)}),
                )
                if rc != 0:
                    raise RuntimeError(f"noop build failed ({rc}): {se[:300]}")
                return ms, _parse_work_counters(so, se)
            return _run

        b_s, c_s, c_meta = _run_paired_case(
            name="B02-desktop-noop-10k",
            pairs=pairs,
            warmups=warmups,
            seed=seed + 10,
            run_baseline=_noop_arm(baseline_bin, base_out, base_cache),
            run_candidate=_noop_arm(candidate_bin, cand_out, cand_cache),
        )
        baseline_benchmarks["B02-desktop-noop-10k"] = {"budget_id": "B02", "unit": "ms", "samples": b_s}
        candidate_benchmarks["B02-desktop-noop-10k"] = {
            "budget_id": "B02",
            "unit": "ms",
            "samples": c_s,
            "counts": {
                "extra_processes": c_meta.get("extra_processes", 0.0),
                "extra_cgus": c_meta.get("extra_cgus", 0.0),
                "extra_sdk_scans": c_meta.get("extra_sdk_scans", 0.0),
                "llvm_loaded": c_meta.get("llvm_loaded", 0.0),
            },
        }

    # B03: Android object generation (--target android-arm64 --emit-obj) vs linux-arm64 LLVM obj emission
    if "B03" in requested:
        fix_src = _write_android_fixture(work / "android_fixture", include_main=True)
        probe_obj_dir = work / "android_fixture" / "probe_obj"
        _, rc, _, se = _time_command(
            [str(candidate_bin), "build", "--target", "android-arm64", "--emit-obj", "-o", str(probe_obj_dir), str(fix_src)],
            cwd=work / "android_fixture",
            env=_base_env(),
        )
        if rc == 0:
            def _obj_arm(exe: Path, target: str, tag: str) -> Any:
                def _run(idx: int, warmup: bool) -> tuple[float, dict[str, Any]]:
                    obj_dir = work / "android_fixture" / f"{tag}_{idx}_{int(warmup)}"
                    shutil.rmtree(obj_dir, ignore_errors=True)
                    ms, rcode, _, err = _time_command(
                        [str(exe), "build", "--target", target, "--emit-obj", "-o", str(obj_dir), str(fix_src)],
                        cwd=work / "android_fixture",
                        env=_base_env(),
                    )
                    if rcode != 0:
                        raise RuntimeError(f"emit-obj {target} failed ({rcode}): {err[:300]}")
                    return ms, {}
                return _run

            b_s, c_s, _ = _run_paired_case(
                name="B03-android-arm64-emit-obj",
                pairs=pairs,
                warmups=warmups,
                seed=seed + 20,
                run_baseline=_obj_arm(candidate_bin, "linux-arm64", "linux_arm64"),
                run_candidate=_obj_arm(candidate_bin, "android-arm64", "android_arm64"),
            )
            baseline_benchmarks["B03-android-arm64-emit-obj"] = {"budget_id": "B03", "unit": "ms", "samples": b_s}
            candidate_benchmarks["B03-android-arm64-emit-obj"] = {"budget_id": "B03", "unit": "ms", "samples": c_s}
        else:
            skipped.append({"budget_id": "B03", "reason": f"android-arm64 --emit-obj failed: {se.strip()[:160]}"})

    # B04: Warm provider resolution (agni target doctor without --verify, fast warm metadata stamp)
    if "B04" in requested:
        if ndk_path is not None and ndk_path.is_dir():
            env = _base_env({"AGNI_ANDROID_NDK": str(ndk_path)})
            doc_cmd = [
                str(candidate_bin), "target", "doctor", "--target", "android-arm64",
                "--android-ndk", str(ndk_path), "--android-api", "28", "--format", "json",
            ]
            _, rc, _, se = _time_command(doc_cmd, cwd=work, env=env)
            if rc == 0:
                samples: list[float] = []
                last_meta: dict[str, Any] = {}
                for _ in range(warmups):
                    _time_command(doc_cmd, cwd=work, env=env)
                for _ in range(pairs):
                    ms, rcode, so, err = _time_command(doc_cmd, cwd=work, env=env)
                    if rcode != 0:
                        raise RuntimeError(f"target doctor failed ({rcode}): {err[:300]}")
                    samples.append(ms)
                    last_meta = _parse_work_counters(so, err)
                candidate_benchmarks["B04-warm-provider-resolution"] = {
                    "budget_id": "B04",
                    "unit": "ms",
                    "samples": samples,
                    "counts": {
                        "full_ndk_scans": last_meta.get("full_ndk_scans", 0.0),
                        "external_discovery_processes": last_meta.get("external_discovery_processes", 0.0),
                    },
                }
            else:
                skipped.append({"budget_id": "B04", "reason": f"target doctor android-arm64 returned {rc}: {se.strip()[:160]}"})
        else:
            skipped.append({"budget_id": "B04", "reason": "no --ndk-path provided or NDK directory missing"})

    # B05: Native Android warm no-op vs same-host desktop control (when NDK + runtime pack provided)
    if "B05" in requested:
        if ndk_path is not None and ndk_path.is_dir():
            fix_src = _write_android_fixture(work / "b05_fixture")
            and_out = work / "b05_out" / "libbench.so"
            desk_out = work / "b05_out" / "libbench.dll"
            and_out.parent.mkdir(parents=True, exist_ok=True)
            and_cmd = [
                str(candidate_bin), "build", "--target", "android-arm64", "--android-api", "28",
                "--android-ndk", str(ndk_path), "--lib", "shared", "-o", str(and_out), str(fix_src),
            ]
            if runtime_pack is not None and runtime_pack.is_dir():
                and_cmd[2:2] = ["--target-sdk", str(runtime_pack)]
            desk_cmd = [str(candidate_bin), "build", "--lib", "shared", "-o", str(desk_out), str(fix_src)]
            env_and = _base_env({"AGNI_CACHE_DIR": str(work / "caches" / "b05_and"), "AGNI_ANDROID_NDK": str(ndk_path)})
            env_desk = _base_env({"AGNI_CACHE_DIR": str(work / "caches" / "b05_desk")})
            _, rc_a, _, se_a = _time_command(and_cmd, cwd=work / "b05_fixture", env=env_and)
            _, rc_d, _, se_d = _time_command(desk_cmd, cwd=work / "b05_fixture", env=env_desk)
            if rc_a == 0 and rc_d == 0:
                def _b05_arm(cmd: list[str], env: dict[str, str]) -> Any:
                    def _run(idx: int, warmup: bool) -> tuple[float, dict[str, Any]]:
                        ms, rc, so, se = _time_command(cmd, cwd=work / "b05_fixture", env=env)
                        if rc != 0:
                            raise RuntimeError(f"B05 arm failed ({rc}): {se[:240]}")
                        return ms, _parse_work_counters(so, se)
                    return _run

                b_s, c_s, c_meta = _run_paired_case(
                    name="B05-android-native-noop",
                    pairs=pairs,
                    warmups=warmups,
                    seed=seed + 30,
                    run_baseline=_b05_arm(desk_cmd, env_desk),
                    run_candidate=_b05_arm(and_cmd, env_and),
                )
                baseline_benchmarks["B05-android-native-noop"] = {"budget_id": "B05", "unit": "ms", "samples": b_s}
                candidate_benchmarks["B05-android-native-noop"] = {
                    "budget_id": "B05",
                    "unit": "ms",
                    "samples": c_s,
                    "counts": {
                        "cgu_count": c_meta.get("cgu_count", 0.0),
                        "c_compile_count": c_meta.get("c_compile_count", 0.0),
                        "archive_count": c_meta.get("archive_count", 0.0),
                        "link_count": c_meta.get("link_count", 0.0),
                        "vendor_stage_count": c_meta.get("vendor_stage_count", 0.0),
                        "uix_regen_count": c_meta.get("uix_regen_count", 0.0),
                    },
                }
            else:
                skipped.append({"budget_id": "B05", "reason": f"Android/desktop shared link failed (rc_a={rc_a}, rc_d={rc_d}): {se_a.strip()[:140]}"})
        else:
            skipped.append({"budget_id": "B05", "reason": "requires --ndk-path"})

    # B07: Cross-link cost (identical .o linked directly by NDK clang vs Agni shared link)
    if "B07" in requested:
        if ndk_path is not None and ndk_path.is_dir():
            clang_exe = ndk_path / "toolchains" / "llvm" / "prebuilt" / ("windows-x86_64" if os.name == "nt" else "linux-x86_64") / "bin" / ("clang.exe" if os.name == "nt" else "clang")
            fix_obj_src = _write_android_fixture(work / "b07_fixture", include_main=True)
            fix_src = _write_android_fixture(work / "b07_fixture", include_main=False)
            obj_dir = work / "b07_fixture" / "objs"
            _, rc_obj, _, se_obj = _time_command(
                [str(candidate_bin), "build", "--target", "android-arm64", "--emit-obj", "-o", str(obj_dir), str(fix_obj_src)],
                cwd=work / "b07_fixture",
                env=_base_env(),
            )
            objs = sorted(obj_dir.glob("*.o")) if obj_dir.is_dir() else []
            if rc_obj == 0 and objs and clang_exe.is_file():
                probe_so = work / "b07_out" / "probe.so"
                probe_so.parent.mkdir(parents=True, exist_ok=True)
                agni_cmd = [
                    str(candidate_bin), "build", "--target", "android-arm64", "--android-api", "28",
                    "--android-ndk", str(ndk_path), "--lib", "shared", "-o", str(probe_so), str(fix_src),
                ]
                if runtime_pack is not None and runtime_pack.is_dir():
                    agni_cmd[2:2] = ["--target-sdk", str(runtime_pack)]
                env_b07 = _base_env({"AGNI_CACHE_DIR": str(work / "caches" / "b07_probe"), "AGNI_ANDROID_NDK": str(ndk_path)})
                _, rc_probe, _, se_probe = _time_command(agni_cmd, cwd=work / "b07_fixture", env=env_b07)
                if rc_probe == 0:
                    def _ndk_link(idx: int, warmup: bool) -> tuple[float, dict[str, Any]]:
                        so_out = work / "b07_out" / f"ndk_{idx}_{int(warmup)}.so"
                        cmd = [
                            str(clang_exe), "--target=aarch64-linux-android28", "-shared", "-fPIC",
                            "-Wl,-soname,libbench.so", "-Wl,-z,max-page-size=16384", "-Wl,--build-id=sha1",
                            *(str(o) for o in objs), "-o", str(so_out),
                        ]
                        ms, rc, _, se = _time_command(cmd, cwd=work / "b07_fixture", env=_base_env())
                        if rc != 0:
                            raise RuntimeError(f"NDK clang link failed ({rc}): {se[:240]}")
                        return ms, {}

                    def _agni_link(idx: int, warmup: bool) -> tuple[float, dict[str, Any]]:
                        so_out = work / "b07_out" / f"agni_{idx}_{int(warmup)}.so"
                        cmd = [
                            str(candidate_bin), "build", "--target", "android-arm64", "--android-api", "28",
                            "--android-ndk", str(ndk_path), "--lib", "shared", "-o", str(so_out), str(fix_src),
                        ]
                        if runtime_pack is not None and runtime_pack.is_dir():
                            cmd[2:2] = ["--target-sdk", str(runtime_pack)]
                        # Keep object cache warm so we measure link+orchestration rather than full recompile
                        ms, rc, _, se = _time_command(cmd, cwd=work / "b07_fixture", env=env_b07)
                        if rc != 0:
                            raise RuntimeError(f"Agni link failed ({rc}): {se[:240]}")
                        return ms, {}

                    b_s, c_s, _ = _run_paired_case(
                        name="B07-cross-link-orchestration",
                        pairs=pairs,
                        warmups=warmups,
                        seed=seed + 40,
                        run_baseline=_ndk_link,
                        run_candidate=_agni_link,
                    )
                    baseline_benchmarks["B07-cross-link-orchestration"] = {"budget_id": "B07", "unit": "ms", "samples": b_s}
                    candidate_benchmarks["B07-cross-link-orchestration"] = {"budget_id": "B07", "unit": "ms", "samples": c_s}
                else:
                    skipped.append({"budget_id": "B07", "reason": f"Agni Android shared link failed (rc={rc_probe}): {se_probe.strip()[:140]}"})
            else:
                skipped.append({"budget_id": "B07", "reason": f"emit-obj or NDK clang missing (rc_obj={rc_obj})"})
        else:
            skipped.append({"budget_id": "B07", "reason": "requires --ndk-path"})

    if not candidate_benchmarks:
        sys.stderr.write(json.dumps({"status": "pending", "skipped": skipped}, indent=2) + "\n")
        return 4

    baseline_doc: dict[str, Any] | None = None
    if baseline_benchmarks:
        baseline_doc = {
            "architecture": host["architecture"],
            "cpu_family": host["cpu_family"],
            "os": host["os"],
            "revision": f"baseline-{rev}",
            "fixture_sha256": fixture_hash,
            "benchmarks": baseline_benchmarks,
        }
    candidate_doc: dict[str, Any] = {
        "architecture": host["architecture"],
        "cpu_family": host["cpu_family"],
        "os": host["os"],
        "revision": f"candidate-{rev}",
        "fixture_sha256": fixture_hash,
        "benchmarks": candidate_benchmarks,
    }

    report = compare_records(baseline_doc, candidate_doc, resamples=DEFAULT_RESAMPLES, seed=DEFAULT_SEED)
    report["skipped_budgets"] = skipped
    export_bundle(out, baseline_doc, candidate_doc, report)
    public_report = {k: v for k, v in report.items() if k != "_samples_rows"}
    sys.stdout.write(json.dumps(public_report, indent=2) + "\n")

    verdict = report["overall_verdict"]
    return {"pass": 0, "fail": 1, "inconclusive": 2, "pending": 4}.get(verdict, 3)
