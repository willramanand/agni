"""P00 baseline and A/A orchestration runner (Appendix A & Appendix C).

Runs the repeatable P00 baseline / A/A matrix against a baseline and candidate Agni binary:
  (a) scripts/perf_gate.py exact counter gate
  (b) scripts/perf_gate.py --timed paired CPU gate
  (c) scripts/benchmark_builds.py dev O0 (--debug full,full), release O2 (--debug none,none),
      Vortex build (one-body,new-instance, --agni-counters), Vortex test (test-body)
  (d) scripts/benchmark_checks.py (skipped gracefully when unavailable)
  (e) scripts/benchmark_runtime.py (all, aggregates, simd) pinned to --cpu (default 0)
  (f) Read-only external repository availability audit

Aggregates host inventory, binary metadata, step outcomes, parsed metrics, and missing cells
into <out-dir>/p00-summary.json and <out-dir>/p00-report.md.

Usage:
  python -I scripts/run_p00_baseline.py --baseline-agni PATH --out-dir DIR [options]
"""
import argparse
import ctypes
import datetime
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import shutil
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
SCHEMA = "agni-p00-baseline-summary/1"
REPORT_TEMPLATE = "appendix-c/1"
DEFAULT_EXTERNAL_ROOT = Path(r"C:\repos")
EXTERNAL_REPOS = (
    ("grain", "grain"),
    ("kiln", "kiln"),
    ("rhift", "rhift"),
    ("veyl", "veyl"),
    ("vortex-crux", "vortex-crux"),
    ("warp", str(Path("clynx-packages") / "packages" / "warp")),
)
RUNTIME_WORKLOADS = ("all", "aggregates", "simd")
MIN_RUNTIME_SAMPLES = 3
MAX_RUNTIME_SAMPLES = 31
TAIL_CHARS = 2000


def utc_now():
    return datetime.datetime.now(datetime.timezone.utc).isoformat(timespec="seconds")


def tail(text, limit=TAIL_CHARS):
    if not text:
        return ""
    return text if len(text) <= limit else text[-limit:]


def run_text(command, cwd=None, timeout=30):
    try:
        proc = subprocess.run(
            list(map(str, command)),
            cwd=cwd,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=timeout,
        )
        return proc.returncode, proc.stdout.strip(), proc.stderr.strip()
    except (OSError, subprocess.TimeoutExpired) as exc:
        return None, "", f"{type(exc).__name__}: {exc}"


def file_sha256(path):
    digest = hashlib.sha256()
    with Path(path).open("rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def read_cmake_cache(binary_path):
    cache_path = Path(binary_path).parent / "CMakeCache.txt"
    if not cache_path.is_file():
        return {}
    values = {}
    try:
        for line in cache_path.read_text(encoding="utf-8", errors="replace").splitlines():
            if line and not line.startswith(("#", "//")) and ":" in line and "=" in line:
                key, value = line.split("=", 1)
                values[key.split(":", 1)[0]] = value
    except OSError:
        return {}
    return values


def _powershell_value(script, timeout=15):
    if os.name != "nt":
        return None
    for shell in ("pwsh", "powershell"):
        exe = shutil.which(shell)
        if not exe:
            continue
        rc, out, _ = run_text([exe, "-NoProfile", "-Command", script], timeout=timeout)
        if rc == 0 and out:
            return out.splitlines()[0].strip()
    return None


def _windows_ram_bytes():
    class MemoryStatusEx(ctypes.Structure):
        _fields_ = [
            ("dwLength", ctypes.c_ulong),
            ("dwMemoryLoad", ctypes.c_ulong),
            ("ullTotalPhys", ctypes.c_ulonglong),
            ("ullAvailPhys", ctypes.c_ulonglong),
            ("ullTotalPageFile", ctypes.c_ulonglong),
            ("ullAvailPageFile", ctypes.c_ulonglong),
            ("ullTotalVirtual", ctypes.c_ulonglong),
            ("ullAvailVirtual", ctypes.c_ulonglong),
            ("ullAvailExtendedVirtual", ctypes.c_ulonglong),
        ]

    try:
        status = MemoryStatusEx()
        status.dwLength = ctypes.sizeof(MemoryStatusEx)
        if ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(status)):
            return int(status.ullTotalPhys)
    except (AttributeError, OSError):
        pass
    raw = _powershell_value("(Get-CimInstance Win32_ComputerSystem).TotalPhysicalMemory")
    return int(raw) if raw and raw.isdigit() else None


def _detect_cpu_and_memory():
    cpu_model = platform.processor() or None
    physical_cores = None
    ram_bytes = None
    if os.name == "nt":
        try:
            import winreg

            with winreg.OpenKey(
                winreg.HKEY_LOCAL_MACHINE, r"HARDWARE\DESCRIPTION\System\CentralProcessor\0"
            ) as key:
                cpu_model = str(winreg.QueryValueEx(key, "ProcessorNameString")[0]).strip()
        except OSError:
            cpu_model = _powershell_value(
                "(Get-CimInstance Win32_Processor | Select-Object -First 1).Name"
            ) or cpu_model
        raw_cores = _powershell_value(
            "(Get-CimInstance Win32_Processor | Measure-Object -Property NumberOfCores -Sum).Sum"
        )
        if raw_cores and raw_cores.isdigit():
            physical_cores = int(raw_cores)
        ram_bytes = _windows_ram_bytes()
    elif sys.platform == "darwin":
        rc, out, _ = run_text(["sysctl", "-n", "machdep.cpu.brand_string"])
        if rc == 0 and out:
            cpu_model = out
        rc, out, _ = run_text(["sysctl", "-n", "hw.physicalcpu"])
        if rc == 0 and out.isdigit():
            physical_cores = int(out)
        rc, out, _ = run_text(["sysctl", "-n", "hw.memsize"])
        if rc == 0 and out.isdigit():
            ram_bytes = int(out)
    else:
        try:
            cpuinfo = Path("/proc/cpuinfo").read_text(encoding="utf-8", errors="replace")
            match = re.search(r"(?m)^model name\s*:\s*(.+)$", cpuinfo)
            if match:
                cpu_model = match.group(1).strip()
            cores = set()
            phys_id = None
            for line in cpuinfo.splitlines():
                if line.startswith("physical id"):
                    phys_id = line.split(":", 1)[1].strip()
                elif line.startswith("core id"):
                    core_id = line.split(":", 1)[1].strip()
                    cores.add((phys_id or "0", core_id))
            if cores:
                physical_cores = len(cores)
        except OSError:
            pass
        try:
            meminfo = Path("/proc/meminfo").read_text(encoding="utf-8", errors="replace")
            match = re.search(r"(?m)^MemTotal:\s*(\d+)\s+kB", meminfo)
            if match:
                ram_bytes = int(match.group(1)) * 1024
        except OSError:
            pass
    return cpu_model, physical_cores, ram_bytes


def _detect_clang_llvm(binary_path=None):
    clang_exe = None
    if binary_path:
        cache = read_cmake_cache(binary_path)
        cached_clang = cache.get("AGNI_CLANG")
        if cached_clang and Path(cached_clang).is_file():
            clang_exe = cached_clang
    if not clang_exe:
        clang_exe = shutil.which("clang")
    clang_version = None
    llvm_version = None
    if clang_exe:
        rc, out, err = run_text([clang_exe, "--version"])
        text = out or err
        if rc == 0 and text:
            clang_version = text.splitlines()[0].strip()
            match = re.search(r"clang version\s+([0-9]+(?:\.[0-9]+)*)", clang_version)
            if match:
                llvm_version = match.group(1)
    if not llvm_version:
        for tool in ("llvm-config", "llvm-objdump"):
            exe = shutil.which(tool)
            if not exe:
                continue
            rc, out, err = run_text([exe, "--version"])
            text = out or err
            if rc == 0 and text:
                match = re.search(r"([0-9]+\.[0-9]+(?:\.[0-9]+)*)", text)
                if match:
                    llvm_version = match.group(1)
                    break
    return clang_exe, clang_version, llvm_version


def collect_host_inventory(repo_root=ROOT, reference_binary=None):
    git_head = None
    git_branch = None
    git_dirty = None
    rc, out, _ = run_text(["git", "-C", str(repo_root), "rev-parse", "HEAD"])
    if rc == 0 and out:
        git_head = out
    rc, out, _ = run_text(["git", "-C", str(repo_root), "rev-parse", "--abbrev-ref", "HEAD"])
    if rc == 0 and out:
        git_branch = out
    rc, out, _ = run_text(["git", "-C", str(repo_root), "status", "--porcelain"])
    if rc == 0:
        git_dirty = bool(out)

    cpu_model, physical_cores, ram_bytes = _detect_cpu_and_memory()
    clang_exe, clang_version, llvm_version = _detect_clang_llvm(reference_binary)
    return {
        "git_head": git_head,
        "git_branch": git_branch,
        "git_dirty": git_dirty,
        "os": platform.system().lower(),
        "platform": platform.platform(),
        "machine": platform.machine(),
        "python": platform.python_version(),
        "cpu_model": cpu_model,
        "logical_cores": os.cpu_count(),
        "physical_cores": physical_cores,
        "ram_bytes": ram_bytes,
        "clang_path": clang_exe,
        "clang_version": clang_version,
        "llvm_version": llvm_version,
    }


def collect_binary_inventory(binary_path):
    path = Path(binary_path)
    info = {
        "path": str(path),
        "exists": path.is_file(),
        "sha256": None,
        "version": None,
        "capabilities": None,
        "capabilities_error": None,
        "version_error": None,
    }
    if not info["exists"]:
        info["version_error"] = "binary not found"
        info["capabilities_error"] = "binary not found"
        return info
    try:
        info["sha256"] = file_sha256(path)
    except OSError as exc:
        info["version_error"] = f"sha256 failed: {exc}"
    rc, out, err = run_text([str(path), "--version"], timeout=30)
    if rc == 0 and out:
        info["version"] = out.splitlines()[0].strip()
    else:
        info["version_error"] = err or out or f"exit {rc}"
    rc, out, err = run_text([str(path), "capabilities", "--format", "json"], timeout=30)
    if rc == 0 and out:
        try:
            info["capabilities"] = json.loads(out)
        except ValueError as exc:
            info["capabilities_error"] = f"invalid JSON: {exc}"
    else:
        info["capabilities_error"] = err or out or f"exit {rc}"
    return info


def audit_external_repos(external_root=DEFAULT_EXTERNAL_ROOT, repo_specs=EXTERNAL_REPOS):
    root = Path(external_root)
    results = []
    for name, rel_path in repo_specs:
        repo_path = root / rel_path
        entry = {
            "name": name,
            "path": str(repo_path),
            "present": repo_path.exists(),
            "is_git_repo": False,
            "commit": None,
            "dirty": None,
            "status": "missing",
            "reason": None,
        }
        if not entry["present"]:
            entry["reason"] = "directory not found"
            results.append(entry)
            continue
        rc, out, err = run_text(["git", "-C", str(repo_path), "rev-parse", "HEAD"], timeout=15)
        if rc != 0 or not out:
            entry["status"] = "not-a-git-repo"
            entry["reason"] = err or "git rev-parse HEAD failed"
            results.append(entry)
            continue
        entry["is_git_repo"] = True
        entry["commit"] = out
        entry["status"] = "ok"
        rc_dirty, out_dirty, _ = run_text(
            ["git", "-C", str(repo_path), "status", "--porcelain"], timeout=15
        )
        if rc_dirty == 0:
            entry["dirty"] = bool(out_dirty)
        results.append(entry)
    return results


def default_samples(mode):
    return 3 if mode == "smoke" else 15


def clamp_runtime_samples(samples):
    return max(MIN_RUNTIME_SAMPLES, min(MAX_RUNTIME_SAMPLES, samples))


def classic_sizes_for_mode(mode):
    return "10k" if mode == "smoke" else "10k,100k"


def build_plan(
    baseline_agni,
    candidate_agni,
    work_dir,
    out_dir,
    mode,
    samples,
    cpu=0,
    repo_root=ROOT,
    python_exe=None,
):
    py = python_exe or sys.executable
    base = str(Path(baseline_agni))
    cand = str(Path(candidate_agni))
    work = Path(work_dir)
    out = Path(out_dir)
    scripts_dir = Path(repo_root) / "scripts"
    sizes = classic_sizes_for_mode(mode)
    rt_samples = clamp_runtime_samples(samples)

    def make_step(step_id, group, description, script_name, args, step_work, output_path=None):
        rel_script = f"scripts/{script_name}"
        script_path = scripts_dir / script_name
        return {
            "id": step_id,
            "group": group,
            "description": description,
            "script": rel_script,
            "script_exists": script_path.is_file(),
            "command": [py, "-I", str(script_path), *map(str, args)],
            "work_dir": str(step_work),
            "output_path": str(output_path) if output_path is not None else None,
            "status": "planned",
            "returncode": None,
            "duration_s": None,
            "reason": None,
            "metrics": None,
            "stdout_tail": "",
            "stderr_tail": "",
        }

    plan = [
        make_step(
            "perf_gate_counters",
            "gate",
            "Exact counter gate (perf_gate.py)",
            "perf_gate.py",
            ["--agni", cand, "--work", work / "perf-gate-counters"],
            work / "perf-gate-counters",
        ),
        make_step(
            "perf_gate_timed",
            "gate",
            "Paired CPU timed gate (perf_gate.py --timed)",
            "perf_gate.py",
            [
                "--timed",
                "--agni",
                cand,
                "--baseline-agni",
                base,
                "--work",
                work / "perf-gate-timed",
                "--samples",
                samples,
            ],
            work / "perf-gate-timed",
            work / "perf-gate-timed" / "timed.json",
        ),
        make_step(
            "builds_dev_o0_debug_full",
            "builds",
            f"Build bench dev O0 --debug full,full ({sizes})",
            "benchmark_builds.py",
            [
                "--agni",
                cand,
                "--baseline-agni",
                base,
                "--tools",
                "agni",
                "--work",
                work / "builds-dev-o0",
                "--out",
                out / "builds-dev-o0-debug-full.json",
                "--label",
                f"p00-{mode}-dev-o0-debug-full",
                "--sizes",
                sizes,
                "--opts",
                "O0",
                "--debug",
                "full,full",
                "--samples",
                samples,
                "--clock",
                "cpu",
            ],
            work / "builds-dev-o0",
            out / "builds-dev-o0-debug-full.json",
        ),
        make_step(
            "builds_rel_o2_debug_none",
            "builds",
            f"Build bench release O2 --debug none,none ({sizes})",
            "benchmark_builds.py",
            [
                "--agni",
                cand,
                "--baseline-agni",
                base,
                "--tools",
                "agni",
                "--work",
                work / "builds-rel-o2",
                "--out",
                out / "builds-rel-o2-debug-none.json",
                "--label",
                f"p00-{mode}-rel-o2-debug-none",
                "--sizes",
                sizes,
                "--opts",
                "O2",
                "--debug",
                "none,none",
                "--samples",
                samples,
                "--clock",
                "cpu",
            ],
            work / "builds-rel-o2",
            out / "builds-rel-o2-debug-none.json",
        ),
        make_step(
            "builds_vortex_build",
            "builds",
            "Build bench Vortex (one-body,new-instance, --agni-counters)",
            "benchmark_builds.py",
            [
                "--agni",
                cand,
                "--baseline-agni",
                base,
                "--tools",
                "agni",
                "--shape",
                "vortex",
                "--command",
                "build",
                "--work",
                work / "builds-vortex-build",
                "--out",
                out / "builds-vortex-build.json",
                "--label",
                f"p00-{mode}-vortex-build",
                "--sizes",
                "vortex",
                "--opts",
                "O0",
                "--scenarios",
                "one-body,new-instance",
                "--agni-counters",
                "--samples",
                samples,
                "--clock",
                "cpu",
            ],
            work / "builds-vortex-build",
            out / "builds-vortex-build.json",
        ),
        make_step(
            "builds_vortex_test",
            "builds",
            "Test bench Vortex (test-body)",
            "benchmark_builds.py",
            [
                "--agni",
                cand,
                "--baseline-agni",
                base,
                "--tools",
                "agni",
                "--shape",
                "vortex",
                "--command",
                "test",
                "--work",
                work / "builds-vortex-test",
                "--out",
                out / "builds-vortex-test.json",
                "--label",
                f"p00-{mode}-vortex-test",
                "--sizes",
                "vortex",
                "--opts",
                "O0",
                "--scenarios",
                "test-body",
                "--samples",
                samples,
                "--clock",
                "cpu",
            ],
            work / "builds-vortex-test",
            out / "builds-vortex-test.json",
        ),
        make_step(
            "checks_classic_10k",
            "checks",
            "Check-only benchmark (benchmark_checks.py)",
            "benchmark_checks.py",
            [
                "--agni",
                cand,
                "--baseline-agni",
                base,
                "--fixture",
                "classic-10k",
                "--work",
                work / "checks-classic-10k",
                "--out",
                out / "checks-classic-10k.json",
                "--samples",
                samples,
            ],
            work / "checks-classic-10k",
            out / "checks-classic-10k.json",
        ),
    ]
    for workload in RUNTIME_WORKLOADS:
        rt_work = work / f"runtime-{workload}"
        plan.append(
            make_step(
                f"runtime_{workload}",
                "runtime",
                f"Runtime benchmark ({workload}, CPU {cpu}, {rt_samples} samples)",
                "benchmark_runtime.py",
                [
                    cand,
                    "--work",
                    rt_work,
                    "--cpu",
                    cpu,
                    "--workload",
                    workload,
                    "--samples",
                    rt_samples,
                ],
                rt_work,
                rt_work / "results.json",
            )
        )
    return plan


def extract_step_metrics(step):
    out_path = step.get("output_path")
    if not out_path:
        return None
    path = Path(out_path)
    if not path.is_file():
        return None
    try:
        doc = json.loads(path.read_text(encoding="utf-8", errors="replace"))
    except (OSError, ValueError):
        return None
    group = step.get("group")
    if group in ("builds", "gate") and isinstance(doc.get("ab"), list):
        return {
            "schema": doc.get("schema_version"),
            "ab": [
                {
                    "size": row.get("size"),
                    "opt": row.get("opt"),
                    "scenario": row.get("scenario"),
                    "ratio_median": row.get("ratio_median"),
                    "cpu_ratio_median": row.get("cpu_ratio_median"),
                    "a_median_ms": row.get("a_median_ms"),
                    "b_median_ms": row.get("b_median_ms"),
                    "a_cpu_median_ms": row.get("a_cpu_median_ms"),
                    "b_cpu_median_ms": row.get("b_cpu_median_ms"),
                    "pairs": row.get("pairs"),
                    "cpu_pairs": row.get("cpu_pairs"),
                }
                for row in doc["ab"]
                if isinstance(row, dict)
            ],
        }
    if group == "runtime" and isinstance(doc.get("workloads"), dict):
        workloads = {}
        for name, data in doc["workloads"].items():
            if not isinstance(data, dict):
                continue
            variants = data.get("variants") or {}
            agni = variants.get("agni_checked") or {}
            summary = agni.get("summary") or {}
            workloads[name] = {
                "agni_median_ms": summary.get("median_ms"),
                "agni_over_baseline_median_ratios": data.get("agni_over_baseline_median_ratios"),
            }
        return {"schema": doc.get("schema_version"), "workloads": workloads}
    if group == "checks":
        return {
            "schema": doc.get("schema"),
            "status": doc.get("status"),
            "summary": doc.get("summary"),
        }
    return None


def execute_step(step, timeout_s, cwd=ROOT):
    if not step["script_exists"]:
        step["status"] = "skipped"
        step["reason"] = f"script not present: {step['script']}"
        return step
    Path(step["work_dir"]).mkdir(parents=True, exist_ok=True)
    if step.get("output_path"):
        Path(step["output_path"]).parent.mkdir(parents=True, exist_ok=True)
    start = time.perf_counter()
    try:
        proc = subprocess.run(
            step["command"],
            cwd=cwd,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=timeout_s,
        )
        step["duration_s"] = round(time.perf_counter() - start, 3)
        step["returncode"] = proc.returncode
        step["stdout_tail"] = tail(proc.stdout)
        step["stderr_tail"] = tail(proc.stderr)
        if proc.returncode == 0:
            step["status"] = "ok"
        else:
            step["status"] = "failed"
            step["reason"] = f"exit code {proc.returncode}"
    except subprocess.TimeoutExpired as exc:
        step["duration_s"] = round(time.perf_counter() - start, 3)
        step["status"] = "timeout"
        step["reason"] = f"timed out after {timeout_s}s"
        step["stdout_tail"] = tail((exc.stdout or "") if isinstance(exc.stdout, str) else "")
        step["stderr_tail"] = tail((exc.stderr or "") if isinstance(exc.stderr, str) else "")
    except OSError as exc:
        step["duration_s"] = round(time.perf_counter() - start, 3)
        step["status"] = "failed"
        step["reason"] = f"{type(exc).__name__}: {exc}"
    step["metrics"] = extract_step_metrics(step)
    return step


def collect_missing_cells(host, binaries, steps, external_repos):
    missing = []
    for key in ("git_head", "cpu_model", "physical_cores", "ram_bytes", "clang_version", "llvm_version"):
        if host.get(key) is None:
            missing.append({"area": "host", "id": key, "reason": "unavailable on this host"})
    for role, info in binaries.items():
        if not info.get("exists"):
            missing.append({"area": "binary", "id": role, "reason": f"missing: {info.get('path')}"})
        elif info.get("capabilities_error"):
            missing.append(
                {"area": "binary", "id": f"{role}.capabilities", "reason": info["capabilities_error"]}
            )
    for step in steps:
        if not step.get("script_exists"):
            missing.append(
                {"area": "script", "id": step["id"], "reason": f"script missing: {step['script']}"}
            )
        elif step["status"] in ("skipped", "unavailable", "failed", "timeout"):
            missing.append(
                {
                    "area": "step",
                    "id": step["id"],
                    "reason": step.get("reason") or f"status={step['status']}",
                }
            )
    for repo in external_repos:
        if repo.get("status") != "ok":
            missing.append(
                {
                    "area": "external_repo",
                    "id": repo["name"],
                    "reason": repo.get("reason") or f"status={repo.get('status')}",
                }
            )
    return missing


def summarize_counts(steps):
    counts = {"ok": 0, "failed": 0, "skipped": 0, "planned": 0, "unavailable": 0, "timeout": 0}
    for step in steps:
        status = step.get("status", "planned")
        counts[status] = counts.get(status, 0) + 1
    return counts


def overall_status(dry_run, counts):
    if dry_run:
        return "dry-run"
    if counts.get("failed", 0) or counts.get("timeout", 0):
        return "failed"
    if counts.get("skipped", 0) or counts.get("unavailable", 0) or counts.get("planned", 0):
        return "incomplete"
    return "ok"


def _fmt(value, fallback="n/a"):
    if value is None or value == "":
        return fallback
    return str(value)


def _fmt_ratio(value):
    return f"{value:.4f}" if isinstance(value, (int, float)) else "n/a"


def _fmt_ms(value):
    return f"{value:.2f}" if isinstance(value, (int, float)) else "n/a"


def render_report_md(summary):
    params = summary["parameters"]
    host = summary["host"]
    binaries = summary["binaries"]
    steps = summary["steps"]
    repos = summary["external_repos"]
    missing = summary["missing_cells"]

    mode = summary["mode"]
    ram_gib = (
        f"{host['ram_bytes'] / (1024 ** 3):.2f} GiB ({host['ram_bytes']} B)"
        if isinstance(host.get("ram_bytes"), int)
        else "n/a"
    )
    lines = [
        f"# P00 Baseline & A/A Report ({mode})",
        "",
        f"- **Schema:** `{summary['schema']}` (template `{REPORT_TEMPLATE}`)",
        f"- **Status:** `{summary['status']}` (dry_run=`{summary['dry_run']}`)",
        f"- **Started (UTC):** `{summary['started_utc']}`",
        f"- **Finished (UTC):** `{summary['finished_utc']}`",
        "",
        "## 1. Run Metadata & Scope",
        "",
        "| Field | Value |",
        "| --- | --- |",
        f"| Mode | `{mode}` |",
        f"| Baseline binary | `{params['baseline_agni']}` |",
        f"| Candidate binary | `{params['candidate_agni']}` |",
        f"| Classic sizes | `{params['sizes']}` |",
        f"| Build/check samples | `{params['samples']}` |",
        f"| Runtime samples (clamped 3..31) | `{params['runtime_samples']}` |",
        f"| Runtime pinned CPU | `{params['cpu']}` |",
        f"| Step timeout (s) | `{params['timeout_s']}` |",
        f"| Work dir | `{params['work_dir']}` |",
        f"| Out dir | `{params['out_dir']}` |",
        "",
        "## 2. Host & Toolchain Inventory",
        "",
        "| Field | Value |",
        "| --- | --- |",
        f"| Git HEAD | `{_fmt(host.get('git_head'))}` |",
        f"| Git branch | `{_fmt(host.get('git_branch'))}` |",
        f"| Git dirty | `{_fmt(host.get('git_dirty'))}` |",
        f"| OS / Platform | `{_fmt(host.get('os'))}` / `{_fmt(host.get('platform'))}` |",
        f"| Machine | `{_fmt(host.get('machine'))}` |",
        f"| CPU model | `{_fmt(host.get('cpu_model'))}` |",
        f"| Logical / Physical cores | `{_fmt(host.get('logical_cores'))}` / `{_fmt(host.get('physical_cores'))}` |",
        f"| RAM | {ram_gib} |",
        f"| Python | `{_fmt(host.get('python'))}` |",
        f"| Clang | `{_fmt(host.get('clang_version'))}` |",
        f"| LLVM | `{_fmt(host.get('llvm_version'))}` |",
    ]
    for role in ("baseline", "candidate"):
        info = binaries.get(role, {})
        caps = info.get("capabilities")
        cap_state = (
            f"{len(caps.get('features', []))} features"
            if isinstance(caps, dict) and isinstance(caps.get("features"), list)
            else ("ok" if isinstance(caps, dict) else _fmt(info.get("capabilities_error"), "missing"))
        )
        lines.extend([
            f"| Binary `{role}` version | `{_fmt(info.get('version'), _fmt(info.get('version_error'), 'missing'))}` |",
            f"| Binary `{role}` SHA-256 | `{_fmt(info.get('sha256'))}` |",
            f"| Binary `{role}` capabilities | `{cap_state}` |",
        ])

    lines.extend([
        "",
        "## 3. Step Execution Matrix",
        "",
        "| Step | Group | Script | Exists | Status | Duration (s) | Reason |",
        "| --- | --- | --- | --- | --- | --- | --- |",
    ])
    for step in steps:
        dur = f"{step['duration_s']:.3f}" if isinstance(step.get("duration_s"), (int, float)) else "n/a"
        lines.append(
            f"| `{step['id']}` | `{step['group']}` | `{step['script']}` | "
            f"`{step['script_exists']}` | `{step['status']}` | {dur} | {_fmt(step.get('reason'), '-')} |"
        )

    lines.extend([
        "",
        "## 4. Benchmark Metrics Summary",
        "",
    ])
    metric_rows = []
    for step in steps:
        metrics = step.get("metrics")
        if not isinstance(metrics, dict):
            continue
        if isinstance(metrics.get("ab"), list):
            for row in metrics["ab"]:
                metric_rows.append(
                    f"| `{step['id']}` | `{row.get('size')}` `{row.get('opt')}` `{row.get('scenario')}` | "
                    f"CPU ratio `{_fmt_ratio(row.get('cpu_ratio_median'))}` "
                    f"(wall `{_fmt_ratio(row.get('ratio_median'))}`), "
                    f"cand `{_fmt_ms(row.get('a_cpu_median_ms'))}` ms vs base `{_fmt_ms(row.get('b_cpu_median_ms'))}` ms |"
                )
        elif isinstance(metrics.get("workloads"), dict):
            for wl_name, wl_data in metrics["workloads"].items():
                metric_rows.append(
                    f"| `{step['id']}` | `runtime/{wl_name}` | "
                    f"agni_checked median `{_fmt_ms(wl_data.get('agni_median_ms'))}` ms |"
                )
        elif step.get("group") == "checks":
            metric_rows.append(
                f"| `{step['id']}` | `checks` | status `{_fmt(metrics.get('status'))}` |"
            )
    if metric_rows:
        lines.extend(["| Step | Cell | Summary |", "| --- | --- | --- |", *metric_rows])
    else:
        lines.append("No measured benchmark outputs collected in this run (dry-run or unrun).")

    lines.extend([
        "",
        "## 5. External Repository Audit",
        "",
        "| Repo | Path | Present | Commit | Dirty | Status | Reason |",
        "| --- | --- | --- | --- | --- | --- | --- |",
    ])
    for repo in repos:
        commit = repo["commit"][:12] if isinstance(repo.get("commit"), str) else "n/a"
        lines.append(
            f"| `{repo['name']}` | `{repo['path']}` | `{repo['present']}` | `{commit}` | "
            f"`{_fmt(repo.get('dirty'))}` | `{repo['status']}` | {_fmt(repo.get('reason'), '-')} |"
        )

    lines.extend([
        "",
        "## 6. Missing Cells & Gaps",
        "",
    ])
    if missing:
        lines.extend(["| Area | ID | Reason |", "| --- | --- | --- |"])
        for cell in missing:
            lines.append(f"| `{cell['area']}` | `{cell['id']}` | {cell['reason']} |")
    else:
        lines.append("None. All host fields, binaries, scripts, steps, and external repositories present.")

    lines.extend([
        "",
        "## 7. Verification & Artifacts",
        "",
        f"- Summary JSON: `{Path(params['out_dir']) / 'p00-summary.json'}`",
        f"- Report Markdown: `{Path(params['out_dir']) / 'p00-report.md'}`",
        f"- Counts: `{json.dumps(summary['counts'], sort_keys=True)}`",
        f"- Decision: `{summary['status']}`",
        "",
    ])
    return "\n".join(lines)


def write_outputs(out_dir, summary):
    out = Path(out_dir)
    out.mkdir(parents=True, exist_ok=True)
    summary_path = out / "p00-summary.json"
    report_path = out / "p00-report.md"
    summary_path.write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")
    report_path.write_text(render_report_md(summary), encoding="utf-8")
    return summary_path, report_path


def parse_args(argv=None):
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    parser.add_argument("--baseline-agni", type=Path, required=True, help="baseline agni binary")
    parser.add_argument(
        "--candidate-agni",
        type=Path,
        default=None,
        help="candidate agni binary (default: same as --baseline-agni for A/A)",
    )
    parser.add_argument("--work", type=Path, default=None, help="scratch work directory")
    parser.add_argument("--out-dir", type=Path, required=True, help="directory for summary and report")
    parser.add_argument("--mode", choices=("smoke", "aa", "full"), default="aa")
    parser.add_argument("--cpu", type=int, default=None, help="pinned logical CPU for runtime benches (default 0)")
    parser.add_argument(
        "--samples",
        type=int,
        default=None,
        help="samples per scenario (default: 15 for aa/full, 3 for smoke)",
    )
    parser.add_argument("--timeout", type=int, default=1800, help="per-step timeout in seconds")
    parser.add_argument(
        "--external-root",
        type=Path,
        default=DEFAULT_EXTERNAL_ROOT,
        help="root directory for read-only external repo audit",
    )
    parser.add_argument("--dry-run", action="store_true", help="emit plan, inventory, and report without running steps")
    args = parser.parse_args(argv)
    if args.samples is not None and args.samples < 1:
        parser.error("--samples must be >= 1")
    if args.cpu is not None and args.cpu < 0:
        parser.error("--cpu must be >= 0")
    if args.timeout < 1:
        parser.error("--timeout must be >= 1")
    return args


def run(args, repo_root=ROOT):
    started_utc = utc_now()
    baseline = args.baseline_agni.resolve()
    candidate = (args.candidate_agni or args.baseline_agni).resolve()
    out_dir = args.out_dir.resolve()
    work_dir = (args.work or (out_dir / "work")).resolve()
    cpu = 0 if args.cpu is None else args.cpu
    samples = default_samples(args.mode) if args.samples is None else args.samples

    if not args.dry_run:
        missing_bins = [str(p) for p in (baseline, candidate) if not p.is_file()]
        if missing_bins:
            print(f"error: missing agni binary: {', '.join(missing_bins)}", file=sys.stderr)
            return 2

    host = collect_host_inventory(repo_root=repo_root, reference_binary=baseline)
    binaries = {
        "baseline": collect_binary_inventory(baseline),
        "candidate": collect_binary_inventory(candidate),
    }
    external_repos = audit_external_repos(external_root=args.external_root)
    steps = build_plan(
        baseline_agni=baseline,
        candidate_agni=candidate,
        work_dir=work_dir,
        out_dir=out_dir,
        mode=args.mode,
        samples=samples,
        cpu=cpu,
        repo_root=repo_root,
    )

    if args.dry_run:
        for step in steps:
            if not step["script_exists"]:
                step["status"] = "skipped"
                step["reason"] = f"script not present: {step['script']}"
            else:
                step["status"] = "planned"
    else:
        for step in steps:
            execute_step(step, timeout_s=args.timeout, cwd=repo_root)

    counts = summarize_counts(steps)
    missing_cells = collect_missing_cells(host, binaries, steps, external_repos)
    status = overall_status(args.dry_run, counts)
    summary = {
        "schema": SCHEMA,
        "report_template": REPORT_TEMPLATE,
        "mode": args.mode,
        "dry_run": bool(args.dry_run),
        "started_utc": started_utc,
        "finished_utc": utc_now(),
        "status": status,
        "parameters": {
            "baseline_agni": str(baseline),
            "candidate_agni": str(candidate),
            "work_dir": str(work_dir),
            "out_dir": str(out_dir),
            "cpu": cpu,
            "samples": samples,
            "runtime_samples": clamp_runtime_samples(samples),
            "sizes": classic_sizes_for_mode(args.mode),
            "timeout_s": args.timeout,
            "external_root": str(args.external_root),
        },
        "host": host,
        "binaries": binaries,
        "external_repos": external_repos,
        "steps": steps,
        "missing_cells": missing_cells,
        "counts": counts,
    }
    summary_path, report_path = write_outputs(out_dir, summary)
    print(f"wrote {summary_path} and {report_path} (status={status})")
    if args.dry_run:
        return 0
    return 1 if status == "failed" else 0


def main(argv=None):
    return run(parse_args(argv))


if __name__ == "__main__":
    sys.exit(main())
