"""Paired randomized A/B & B/A benchmark orchestrator for Agni portable toolchains (B01-B20).

Implements Architecture §7.1-§7.2:
- Captures host metadata, power/mitigation info, disk stats, artifact SHA-256 digests, and seed.
- Runs untimed warmups followed by balanced randomized A/B and B/A pairs per session.
- Supports A/A noise calibration (--aa-check).
- Computes median of per-pair ratios, nearest-rank p95, p95 ratio, and 10,000-resample paired
  bootstrap 95% confidence intervals preserving pairing and session boundaries.
- Evaluates gates honestly: PASS only when upper CI <= budget, FAIL when lower CI > budget,
  INCONCLUSIVE when CI straddles budget, BLOCKED/NOT_RUN when unavailable.
- Emits raw sample CSV matching §7.2 exact columns, summary JSON, and a working copy of
  Agni-Self-Contained-Toolchain-Benchmark-Matrix.csv (preserving the original template).
"""
from __future__ import annotations

import argparse
import csv
import ctypes
import datetime
import hashlib
import json
import math
import os
from pathlib import Path
import platform
import random
import shutil
import statistics
import subprocess
import sys
import tempfile
import threading
import time
import uuid

ROOT = Path(__file__).resolve().parents[2]
SCRIPTS_DIR = ROOT / "scripts"
if str(SCRIPTS_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPTS_DIR))

try:
    import benchmark_builds as bb  # noqa: E402
except ImportError:  # pragma: no cover
    bb = None

try:
    import gen_project  # noqa: E402
except ImportError:  # pragma: no cover
    gen_project = None

SCHEMA = "agni-toolchain-benchmark/1"
DEFAULT_PAIRS = 30
DEFAULT_WARMUPS = 5
DEFAULT_RESAMPLES = 10_000
DEFAULT_SESSIONS = 1
DEFAULT_SEED = 1
DEFAULT_ALPHA = 0.05

RAW_SAMPLE_COLUMNS = (
    "runId",
    "pairId",
    "order",
    "session",
    "seed",
    "host",
    "imageDigest",
    "toolchainId",
    "sdkId",
    "target",
    "abi",
    "workload",
    "cacheState",
    "backend",
    "threads",
    "wallNs",
    "cpuNs",
    "peakBytes",
    "outputBytes",
    "resultDigest",
    "exitCode",
    "traceRef",
)

BENCHMARK_CSV_COLUMNS = (
    "ID",
    "Workload",
    "Metric_and_target",
    "Class",
    "Scenario",
    "Comparison",
    "Control_digest",
    "Unit",
    "Pairs",
    "Control_median",
    "Candidate_median",
    "Paired_ratio",
    "CI_low",
    "CI_high",
    "Control_p95",
    "Candidate_p95",
    "P95_ratio",
    "Tail_CI_low",
    "Tail_CI_high",
    "Host",
    "Target",
    "Mode",
    "Artifact_SHA256",
    "Run_ID",
    "Owner",
    "Status",
    "Actual_evidence",
    "Review_notes",
    "Issue",
    "Reviewer",
)

# Proposed §7.1 budgets (ratio ceilings for paired workloads, absolute units for target workloads).
RATIO_BUDGETS: dict[str, float] = {
    "B01": 1.02,
    "B02": 1.02,
    "B03": 1.05,
    "B04": 1.03,
    "B05": 1.02,
    "B06": 1.05,
    "B07": 1.02,
    "B08": 1.05,
    "B09": 1.05,
    "B10": 1.05,
    "B12": 1.05,
    "B18": 1.05,
    "B19": 1.05,
    "B20": 1.10,
}

TARGET_BUDGETS_ABSOLUTE: dict[str, tuple[float, str]] = {
    "B11": (2.0, "ms_p95"),
    "B13_host": (200 * 1024 * 1024, "bytes_compressed"),
    "B13_sdk": (75 * 1024 * 1024, "bytes_compressed"),
    "B14_minimal": (30 * 1024 * 1024, "bytes_compressed"),
    "B14_extended": (350 * 1024 * 1024, "bytes_compressed"),
    "B15_summary": (250.0, "ms_p95"),
    "B15_verify": (15_000.0, "ms_p95"),
    "B16": (30_000.0, "ms_p95"),
}

B20_SOURCE_IDS = ("B01", "B02", "B03", "B04", "B05", "B06", "B07", "B10", "B12", "B19")
ALL_IDS = tuple(f"B{i:02d}" for i in range(1, 21))

PROBE_MATH_SRC = """module main;
import std::math;

fn main(): i32 {
    if (math::PI > 3.0) {
        return 42;
    }
    return 1;
}
"""

PROBE_RUNTIME_SRC = """module main;

fn compute(n: i64): i64 {
    var acc: i64 = 0;
    for (var i: i64 = 0; i < n; i += 1) {
        acc = (acc * 1103515245 + 12345 + i) & 0x7fffffff;
    }
    return acc;
}

fn main(): i32 {
    let val = compute(2000000);
    return (val % 97) as i32;
}
"""

SIMPLE_FMT_SRC = "module fmt_probe;\nfn add( a:i32 , b:i32 ):i32{return a+b;}\n"

EXE = ".exe" if os.name == "nt" else ""


# ---------------------------------------------------------------------------------------------
# Statistical primitives (§7.2): nearest-rank p95, paired median ratio, stratified bootstrap CI.


def nearest_rank_p95(values: list[float] | tuple[float, ...]) -> float | None:
    """Nearest-rank 95th percentile (1-indexed k = ceil(0.95 * n))."""
    if not values:
        return None
    ordered = sorted(values)
    rank = max(1, math.ceil(0.95 * len(ordered)))
    return float(ordered[rank - 1])


def quantile_nearest(values: list[float] | tuple[float, ...], q: float) -> float | None:
    """Nearest-rank quantile for q in [0, 1]."""
    if not values:
        return None
    ordered = sorted(values)
    if q <= 0.0:
        return float(ordered[0])
    if q >= 1.0:
        return float(ordered[-1])
    rank = max(1, min(len(ordered), math.ceil(q * len(ordered))))
    return float(ordered[rank - 1])


def pair_ratio(candidate: float, control: float, *, inverse: bool = False) -> float | None:
    """Per-pair ratio: candidate/control for durations/bytes, control/candidate for throughput."""
    if candidate is None or control is None:
        return None
    if inverse:
        if candidate <= 0:
            return None
        return float(control) / float(candidate)
    if control <= 0:
        return None
    return float(candidate) / float(control)


def paired_median_ratio(
    pairs: list[tuple[float, float]], *, inverse: bool = False
) -> float | None:
    """Median of per-pair ratios for positive measurements."""
    ratios = [r for c, b in pairs if (r := pair_ratio(c, b, inverse=inverse)) is not None]
    if not ratios:
        return None
    return float(statistics.median(ratios))


def paired_p95_ratio(
    pairs: list[tuple[float, float]], *, inverse: bool = False
) -> float | None:
    """Ratio of nearest-rank p95 across paired candidate and control series."""
    if not pairs:
        return None
    c_p95 = nearest_rank_p95([c for c, _ in pairs])
    b_p95 = nearest_rank_p95([b for _, b in pairs])
    if c_p95 is None or b_p95 is None:
        return None
    return pair_ratio(c_p95, b_p95, inverse=inverse)


def _group_by_session(
    pairs: list[tuple[float, float]], sessions: list[int] | None
) -> list[list[tuple[float, float]]]:
    if not sessions or len(sessions) != len(pairs):
        return [list(pairs)] if pairs else []
    grouped: dict[int, list[tuple[float, float]]] = {}
    for pair, sess in zip(pairs, sessions):
        grouped.setdefault(sess, []).append(pair)
    return [grouped[s] for s in sorted(grouped)]


def paired_bootstrap_ci(
    pairs: list[tuple[float, float]],
    *,
    sessions: list[int] | None = None,
    stat: str = "median_ratio",
    inverse: bool = False,
    resamples: int = DEFAULT_RESAMPLES,
    seed: int = DEFAULT_SEED,
    alpha: float = DEFAULT_ALPHA,
) -> tuple[float | None, float | None]:
    """Stratified paired bootstrap CI preserving pairing and session boundaries.

    stat: "median_ratio" (median of per-pair ratios) or "p95_ratio" (p95(cand)/p95(ctrl)).
    """
    if not pairs or resamples <= 0:
        return None, None
    groups = _group_by_session(pairs, sessions)
    if not groups:
        return None, None
    rng = random.Random(seed)
    estimates: list[float] = []
    for _ in range(resamples):
        sample: list[tuple[float, float]] = []
        for g in groups:
            n = len(g)
            # Resample pair indices with replacement inside each session boundary.
            for _ in range(n):
                sample.append(g[rng.randrange(n)])
        if stat == "median_ratio":
            val = paired_median_ratio(sample, inverse=inverse)
        elif stat == "p95_ratio":
            val = paired_p95_ratio(sample, inverse=inverse)
        else:
            raise ValueError(f"unsupported bootstrap statistic: {stat!r}")
        if val is not None:
            estimates.append(val)
    if not estimates:
        return None, None
    estimates.sort()
    lo_idx = max(0, min(len(estimates) - 1, int(math.floor((alpha / 2.0) * len(estimates)))))
    hi_idx = max(0, min(len(estimates) - 1, int(math.ceil((1.0 - alpha / 2.0) * len(estimates))) - 1))
    return float(estimates[lo_idx]), float(estimates[hi_idx])


def bootstrap_quantile_ci(
    values: list[float],
    *,
    q: float = 0.95,
    resamples: int = DEFAULT_RESAMPLES,
    seed: int = DEFAULT_SEED,
    alpha: float = DEFAULT_ALPHA,
) -> tuple[float | None, float | None]:
    """Single-series bootstrap CI for a quantile target (e.g. B11/B15/B16 p95)."""
    if not values or resamples <= 0:
        return None, None
    rng = random.Random(seed)
    n = len(values)
    estimates: list[float] = []
    for _ in range(resamples):
        sample = [values[rng.randrange(n)] for _ in range(n)]
        val = quantile_nearest(sample, q)
        if val is not None:
            estimates.append(val)
    if not estimates:
        return None, None
    estimates.sort()
    lo_idx = max(0, min(len(estimates) - 1, int(math.floor((alpha / 2.0) * len(estimates)))))
    hi_idx = max(0, min(len(estimates) - 1, int(math.ceil((1.0 - alpha / 2.0) * len(estimates))) - 1))
    return float(estimates[lo_idx]), float(estimates[hi_idx])


def evaluate_ratio_gate(
    ci_low: float | None,
    ci_high: float | None,
    budget: float,
    *,
    available: bool = True,
) -> str:
    """Honest gate verdict from bootstrap 95% CI against budget (§7.2 step 7).

    PASS only when upper CI <= budget; FAIL when lower CI > budget; INCONCLUSIVE when straddling.
    """
    if not available:
        return "BLOCKED"
    if ci_low is None or ci_high is None:
        return "INCONCLUSIVE"
    if ci_high <= budget:
        return "PASS"
    if ci_low > budget:
        return "FAIL"
    return "INCONCLUSIVE"


def evaluate_absolute_gate(
    observed: float | None,
    budget: float,
    *,
    ci_low: float | None = None,
    ci_high: float | None = None,
    available: bool = True,
) -> str:
    """Verdict for single-series absolute targets (bytes or p95 ms)."""
    if not available or observed is None:
        return "BLOCKED"
    if ci_low is not None and ci_high is not None:
        return evaluate_ratio_gate(ci_low, ci_high, budget, available=True)
    return "PASS" if observed <= budget else "FAIL"


def build_pair_schedule(pairs: int, sessions: int, seed: int) -> list[tuple[int, int, str]]:
    """Returns balanced randomized list of (session, pair_id, order) where order is 'AB' or 'BA'."""
    if pairs <= 0 or sessions <= 0:
        return []
    rng = random.Random(seed)
    base, rem = divmod(pairs, sessions)
    schedule: list[tuple[int, int, str]] = []
    pair_id = 0
    for sess in range(sessions):
        count = base + (1 if sess < rem else 0)
        orders = ["AB" if i % 2 == 0 else "BA" for i in range(count)]
        rng.shuffle(orders)
        for order in orders:
            pair_id += 1
            schedule.append((sess + 1, pair_id, order))
    return schedule


# ---------------------------------------------------------------------------------------------
# Hashing, host metadata, and memory measurement.


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def dir_footprint(path: Path) -> tuple[int, int]:
    """Returns (total_bytes, file_count) for regular files under path."""
    if path.is_file():
        return path.stat().st_size, 1
    if not path.is_dir():
        return 0, 0
    total = 0
    count = 0
    for root, _, files in os.walk(path):
        for name in files:
            p = Path(root) / name
            try:
                if not p.is_symlink() and p.is_file():
                    total += p.stat().st_size
                    count += 1
            except OSError:
                continue
    return total, count


def _run_text(cmd: list[str], timeout: int = 10) -> str:
    try:
        proc = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
        return (proc.stdout or "").strip() if proc.returncode == 0 else ""
    except (OSError, subprocess.TimeoutExpired):
        return ""


def collect_host_metadata(work_dir: Path) -> dict:
    """Captures host hardware, OS, disk, power mode, and mitigation/AV context."""
    info = (
        bb.host_info()
        if bb is not None
        else {
            "os": platform.system().lower(),
            "platform": platform.platform(),
            "machine": platform.machine(),
            "logical_cpus": os.cpu_count(),
            "python": platform.python_version(),
            "cpu_model": platform.processor(),
            "memory_bytes": None,
        }
    )
    info["hostname"] = platform.node()
    try:
        usage = shutil.disk_usage(work_dir)
        info["disk"] = {
            "path": str(work_dir),
            "total_bytes": usage.total,
            "free_bytes": usage.free,
        }
    except OSError:
        info["disk"] = None

    if os.name == "nt":
        info["memory_metric"] = "windows-job-peak-memory-used"
        info["power_plan"] = _run_text(["powercfg", "/getactivescheme"]) or "unknown"
        info["mitigations"] = _run_text(
            ["powershell", "-NoProfile", "-Command",
             "try { (Get-MpComputerStatus).RealTimeProtectionEnabled } catch { 'unknown' }"],
            timeout=15,
        ) or "unknown"
    else:
        info["memory_metric"] = "posix-rusage-children-ru-maxrss"
        governor = Path("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor")
        info["power_plan"] = governor.read_text().strip() if governor.is_file() else "unknown"
        vuln_dir = Path("/sys/devices/system/cpu/vulnerabilities")
        if vuln_dir.is_dir():
            info["mitigations"] = {
                p.name: p.read_text().strip()
                for p in sorted(vuln_dir.iterdir())
                if p.is_file()
            }
        else:
            info["mitigations"] = "unknown"
    return info


class ExecSample:
    __slots__ = ("returncode", "stdout", "stderr", "wall_ns", "cpu_ns", "peak_bytes", "child_count")

    def __init__(
        self,
        returncode: int,
        stdout: str,
        stderr: str,
        wall_ns: int,
        cpu_ns: int | None,
        peak_bytes: int | None,
        child_count: int | None = None,
    ) -> None:
        self.returncode = returncode
        self.stdout = stdout
        self.stderr = stderr
        self.wall_ns = wall_ns
        self.cpu_ns = cpu_ns
        self.peak_bytes = peak_bytes
        self.child_count = child_count


if os.name == "nt":
    from ctypes import wintypes

    class _ProcessMemoryCounters(ctypes.Structure):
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

    class _JobBasicAccounting(ctypes.Structure):
        _fields_ = [
            ("TotalUserTime", ctypes.c_int64),
            ("TotalKernelTime", ctypes.c_int64),
            ("ThisPeriodTotalUserTime", ctypes.c_int64),
            ("ThisPeriodTotalKernelTime", ctypes.c_int64),
            ("TotalPageFaultCount", wintypes.DWORD),
            ("TotalProcesses", wintypes.DWORD),
            ("ActiveProcesses", wintypes.DWORD),
            ("TotalTerminatedProcesses", wintypes.DWORD),
        ]

    class _JobBasicLimits(ctypes.Structure):
        _fields_ = [
            ("PerProcessUserTimeLimit", ctypes.c_int64),
            ("PerJobUserTimeLimit", ctypes.c_int64),
            ("LimitFlags", wintypes.DWORD),
            ("MinimumWorkingSetSize", ctypes.c_size_t),
            ("MaximumWorkingSetSize", ctypes.c_size_t),
            ("ActiveProcessLimit", wintypes.DWORD),
            ("Affinity", ctypes.c_size_t),
            ("PriorityClass", wintypes.DWORD),
            ("SchedulingClass", wintypes.DWORD),
        ]

    class _JobExtendedLimits(ctypes.Structure):
        _fields_ = [
            ("BasicLimitInformation", _JobBasicLimits),
            ("IoInfo", ctypes.c_uint64 * 6),
            ("ProcessMemoryLimit", ctypes.c_size_t),
            ("JobMemoryLimit", ctypes.c_size_t),
            ("PeakProcessMemoryUsed", ctypes.c_size_t),
            ("PeakJobMemoryUsed", ctypes.c_size_t),
        ]

    _k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    _ntdll = ctypes.WinDLL("ntdll")
    _k32.CreateJobObjectW.restype = wintypes.HANDLE
    _k32.CreateJobObjectW.argtypes = [ctypes.c_void_p, wintypes.LPCWSTR]
    _k32.SetInformationJobObject.argtypes = [
        wintypes.HANDLE, ctypes.c_int, ctypes.c_void_p, wintypes.DWORD
    ]
    _k32.AssignProcessToJobObject.argtypes = [wintypes.HANDLE, wintypes.HANDLE]
    _k32.QueryInformationJobObject.argtypes = [
        wintypes.HANDLE, ctypes.c_int, ctypes.c_void_p, wintypes.DWORD, ctypes.c_void_p
    ]
    _k32.TerminateJobObject.argtypes = [wintypes.HANDLE, wintypes.UINT]
    _k32.CloseHandle.argtypes = [wintypes.HANDLE]
    _k32.OpenProcess.restype = wintypes.HANDLE
    _k32.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
    _k32.K32GetProcessMemoryInfo.argtypes = [
        wintypes.HANDLE, ctypes.POINTER(_ProcessMemoryCounters), wintypes.DWORD
    ]
    _ntdll.NtResumeProcess.argtypes = [wintypes.HANDLE]

    def run_measured(
        command: list[str],
        *,
        cwd: Path | None = None,
        env: dict[str, str] | None = None,
        timeout: int = 300,
    ) -> ExecSample:
        """Windows: measures wallNs, job CPU time (100ns ticks -> ns), and peak process-tree bytes."""
        job = _k32.CreateJobObjectW(None, None)
        if not job:
            t0 = time.perf_counter_ns()
            proc = subprocess.run(command, cwd=cwd, env=env, capture_output=True, text=True, timeout=timeout)
            return ExecSample(proc.returncode, proc.stdout, proc.stderr, time.perf_counter_ns() - t0, None, None, None)
        try:
            ext = _JobExtendedLimits()
            ext.BasicLimitInformation.LimitFlags = 0x2000  # JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE
            _k32.SetInformationJobObject(job, 9, ctypes.byref(ext), ctypes.sizeof(ext))
            t0 = time.perf_counter_ns()
            proc = subprocess.Popen(
                command,
                cwd=cwd,
                env=env,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
                creationflags=0x4,  # CREATE_SUSPENDED
            )
            handle = wintypes.HANDLE(int(proc._handle))
            if not _k32.AssignProcessToJobObject(job, handle):
                _ntdll.NtResumeProcess(handle)
                stdout, stderr = proc.communicate(timeout=timeout)
                wall_ns = time.perf_counter_ns() - t0
                return ExecSample(proc.returncode, stdout, stderr, wall_ns, None, None, None)
            _ntdll.NtResumeProcess(handle)
            try:
                stdout, stderr = proc.communicate(timeout=timeout)
            except BaseException:
                _k32.TerminateJobObject(job, 1)
                proc.communicate()
                raise
            wall_ns = time.perf_counter_ns() - t0
            acct = _JobBasicAccounting()
            cpu_ns: int | None = None
            children: int | None = None
            if _k32.QueryInformationJobObject(job, 1, ctypes.byref(acct), ctypes.sizeof(acct), None):
                cpu_ns = int((acct.TotalUserTime + acct.TotalKernelTime) * 100)
                children = int(acct.TotalProcesses)
            peak_bytes: int | None = None
            ext_out = _JobExtendedLimits()
            if _k32.QueryInformationJobObject(job, 9, ctypes.byref(ext_out), ctypes.sizeof(ext_out), None):
                peak_bytes = int(max(ext_out.PeakJobMemoryUsed, ext_out.PeakProcessMemoryUsed))
            if not peak_bytes:
                pmc = _ProcessMemoryCounters()
                pmc.cb = ctypes.sizeof(pmc)
                if _k32.K32GetProcessMemoryInfo(handle, ctypes.byref(pmc), pmc.cb):
                    peak_bytes = int(pmc.PeakWorkingSetSize)
            return ExecSample(proc.returncode, stdout, stderr, wall_ns, cpu_ns, peak_bytes, children)
        finally:
            _k32.CloseHandle(job)

else:
    def run_measured(
        command: list[str],
        *,
        cwd: Path | None = None,
        env: dict[str, str] | None = None,
        timeout: int = 300,
    ) -> ExecSample:
        """POSIX: measures wallNs and exact per-child CPU ns & peak RSS via os.wait4."""
        t0 = time.perf_counter_ns()
        proc = subprocess.Popen(
            command,
            cwd=cwd,
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            start_new_session=True,
        )
        out_chunks: list[str] = []
        err_chunks: list[str] = []

        def _drain(stream, bucket: list[str]) -> None:
            if stream is not None:
                try:
                    bucket.append(stream.read())
                finally:
                    stream.close()

        t_out = threading.Thread(target=_drain, args=(proc.stdout, out_chunks), daemon=True)
        t_err = threading.Thread(target=_drain, args=(proc.stderr, err_chunks), daemon=True)
        t_out.start()
        t_err.start()

        timed_out = threading.Event()

        def _kill_group() -> None:
            timed_out.set()
            try:
                os.killpg(proc.pid, 9)
            except ProcessLookupError:
                pass

        timer = threading.Timer(timeout, _kill_group) if timeout and timeout > 0 else None
        if timer is not None:
            timer.start()
        try:
            _, status, rusage = os.wait4(proc.pid, 0)
        finally:
            if timer is not None:
                timer.cancel()
        wall_ns = time.perf_counter_ns() - t0
        t_out.join(timeout=5)
        t_err.join(timeout=5)
        if timed_out.is_set():
            raise subprocess.TimeoutExpired(command, timeout)
        returncode = os.waitstatus_to_exitcode(status)
        cpu_ns = int((rusage.ru_utime + rusage.ru_stime) * 1_000_000_000)
        # Linux reports ru_maxrss in KiB; macOS reports bytes.
        factor = 1 if sys.platform == "darwin" else 1024
        peak_bytes = int(rusage.ru_maxrss * factor) if rusage.ru_maxrss else None
        return ExecSample(
            returncode,
            "".join(out_chunks),
            "".join(err_chunks),
            wall_ns,
            cpu_ns,
            peak_bytes,
            None,
        )


def read_pid_rss_bytes(pid: int) -> int | None:
    """Reads current resident set size (WorkingSet / VmRSS) of a live PID."""
    if pid <= 0:
        return None
    if os.name == "nt":
        handle = _k32.OpenProcess(0x1000, False, pid)
        if not handle:
            handle = _k32.OpenProcess(0x1000 | 0x0400, False, pid)
        if not handle:
            return None
        try:
            pmc = _ProcessMemoryCounters()
            pmc.cb = ctypes.sizeof(pmc)
            if _k32.K32GetProcessMemoryInfo(handle, ctypes.byref(pmc), pmc.cb):
                return int(pmc.WorkingSetSize)
            return None
        finally:
            _k32.CloseHandle(handle)
    else:
        statm = Path(f"/proc/{pid}/statm")
        if statm.is_file():
            try:
                pages = int(statm.read_text().split()[1])
                return pages * os.sysconf("SC_PAGE_SIZE")
            except (OSError, ValueError, IndexError):
                return None
    return None


# ---------------------------------------------------------------------------------------------
# CSV & JSON writers (never mutates template CSVs).


def write_raw_samples_csv(path: Path, rows: list[dict]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("w", encoding="utf-8", newline="") as handle:
        writer = csv.DictWriter(handle, fieldnames=RAW_SAMPLE_COLUMNS, extrasaction="ignore")
        writer.writeheader()
        for row in rows:
            writer.writerow({col: row.get(col, "") for col in RAW_SAMPLE_COLUMNS})


def update_benchmark_csv(template_path: Path, out_path: Path, summaries: dict[str, dict]) -> None:
    """Writes a working copy of Benchmark-Matrix.csv filled from summaries; preserves template."""
    if template_path.resolve() == out_path.resolve():
        raise ValueError("refusing to overwrite original benchmark CSV template in place")
    with template_path.open("r", encoding="utf-8-sig", newline="") as handle:
        reader = csv.DictReader(handle)
        fieldnames = reader.fieldnames or list(BENCHMARK_CSV_COLUMNS)
        rows = list(reader)

    for row in rows:
        bid = (row.get("ID") or "").strip()
        summary = summaries.get(bid)
        if not summary:
            continue
        for key in (
            "Scenario",
            "Comparison",
            "Control_digest",
            "Unit",
            "Pairs",
            "Control_median",
            "Candidate_median",
            "Paired_ratio",
            "CI_low",
            "CI_high",
            "Control_p95",
            "Candidate_p95",
            "P95_ratio",
            "Tail_CI_low",
            "Tail_CI_high",
            "Host",
            "Target",
            "Mode",
            "Artifact_SHA256",
            "Run_ID",
            "Owner",
            "Status",
            "Actual_evidence",
            "Review_notes",
        ):
            if key in summary and summary[key] is not None:
                row[key] = summary[key]

    out_path.parent.mkdir(parents=True, exist_ok=True)
    with out_path.open("w", encoding="utf-8", newline="") as handle:
        writer = csv.DictWriter(handle, fieldnames=fieldnames, extrasaction="ignore")
        writer.writeheader()
        writer.writerows(rows)


# ---------------------------------------------------------------------------------------------
# Fixture creation helpers (isolated per side).


def _create_simple_project(root: Path, agni: Path, env: dict[str, str]) -> Path:
    root.mkdir(parents=True, exist_ok=True)
    manifest = root / "agni.toml"
    manifest.write_text(
        '[package]\nname = "bench_simple"\nversion = "0.1.0"\nentry = "src/main.agni"\n',
        encoding="utf-8",
    )
    src = root / "src"
    src.mkdir(parents=True, exist_ok=True)
    (src / "main.agni").write_text(
        "module main;\nimport std::math;\nimport helper;\n\n"
        "fn main(): i32 {\n"
        "    let v = helper::base(41);\n"
        "    if (math::PI > 3.0 && v >= 42) { return 42; }\n"
        "    return 1;\n"
        "}\n",
        encoding="utf-8",
    )
    (src / "helper.agni").write_text("module helper;\npub fn base(x: i32): i32 { return x + 1; }\n", encoding="utf-8")
    return manifest


def _create_c_project(root: Path) -> tuple[Path, Path]:
    root.mkdir(parents=True, exist_ok=True)
    manifest = root / "agni.toml"
    manifest.write_text(
        '[package]\nname = "bench_c"\nversion = "0.1.0"\nentry = "src/main.agni"\n\n'
        '[c-source.calc]\npath = "calc"\nfiles = ["calc.c"]\nheaders = ["calc.h"]\nmodule = "calc"\n',
        encoding="utf-8",
    )
    (root / "src").mkdir(parents=True, exist_ok=True)
    (root / "src" / "main.agni").write_text(
        "module main;\nimport calc;\nfn main(): i32 { unsafe { return calc::native_add(20, 22); } }\n",
        encoding="utf-8",
    )
    calc = root / "calc"
    calc.mkdir(parents=True, exist_ok=True)
    header = calc / "calc.h"
    header.write_text("int native_add(int a, int b);\n", encoding="utf-8")
    (calc / "calc.c").write_text('#include "calc.h"\nint native_add(int a, int b) { return a + b; }\n', encoding="utf-8")
    return manifest, header


def _create_10k_project(root: Path, seed: int = 1) -> tuple[Path, dict[str, bytes], int]:
    if gen_project is None or bb is None:
        raise RuntimeError("scripts/gen_project.py or scripts/benchmark_builds.py unavailable")
    base, info = gen_project.generate(seed, "10k")
    bb.write_files(root, base, "agni")
    return root / "agni" / "app" / "agni.toml", base, int(info["expected_exit"])


def _isolated_env(home_dir: Path, *, daemon: bool = False, extra: dict[str, str] | None = None) -> dict[str, str]:
    env = dict(os.environ)
    env["AGNI_HOME"] = str(home_dir)
    env["AGNI_DAEMON"] = "on" if daemon else "off"
    env.setdefault("AGNI_STD_CACHE", "off")
    if extra:
        env.update(extra)
    return env


def _clean_dir(path: Path) -> None:
    if not path.exists():
        return
    if bb is not None:
        bb.remove(path)
    else:
        shutil.rmtree(path, ignore_errors=True)


# ---------------------------------------------------------------------------------------------
# Orchestrator for B01-B20.


class SuiteContext:
    def __init__(self, args: argparse.Namespace) -> None:
        self.args = args
        self.run_id = args.run_id or datetime.datetime.now(datetime.timezone.utc).strftime("%Y%m%dT%H%M%SZ") + "-" + uuid.uuid4().hex[:6]
        self.work = Path(args.work).resolve()
        self.out = Path(args.out).resolve()
        self.out.mkdir(parents=True, exist_ok=True)
        self.work.mkdir(parents=True, exist_ok=True)
        self.candidate = Path(args.candidate).resolve()
        if args.aa_check:
            self.control = self.candidate
            self.comparison = "A/A"
        elif args.control:
            self.control = Path(args.control).resolve()
            self.comparison = args.comparison or "A/C"
        else:
            self.control = None
            self.comparison = args.comparison or "standalone"

        self.candidate_sha = sha256_file(self.candidate) if self.candidate.is_file() else ""
        self.control_sha = sha256_file(self.control) if (self.control and self.control.is_file()) else ""
        self.host_meta = collect_host_metadata(self.work)
        self.host_label = f"{self.host_meta.get('os', 'unknown')}-{self.host_meta.get('machine', 'unknown')}"
        self.target = args.target or self.host_label
        self.abi = args.abi or "default"
        self.mode = args.mode
        self.raw_rows: list[dict] = []
        self.summaries: dict[str, dict] = {}
        self.details: dict[str, dict] = {}
        self.memory_by_scenario: dict[str, list[tuple[int, float, float]]] = {}
        self.tail_sources: dict[str, list[tuple[int, float, float]]] = {}

    def record_sample(
        self,
        *,
        pair_id: int,
        order: str,
        session: int,
        toolchain_id: str,
        workload: str,
        cache_state: str,
        sample: ExecSample,
        sdk_id: str = "default",
        backend: str = "auto",
        threads: int = 1,
        output_bytes: int = 0,
        result_digest: str = "",
        trace_ref: str = "",
    ) -> None:
        self.raw_rows.append(
            {
                "runId": self.run_id,
                "pairId": pair_id,
                "order": order,
                "session": session,
                "seed": self.args.seed,
                "host": self.host_label,
                "imageDigest": self.args.image_digest or "",
                "toolchainId": toolchain_id,
                "sdkId": sdk_id,
                "target": self.target,
                "abi": self.abi,
                "workload": workload,
                "cacheState": cache_state,
                "backend": backend,
                "threads": threads,
                "wallNs": sample.wall_ns,
                "cpuNs": "" if sample.cpu_ns is None else sample.cpu_ns,
                "peakBytes": "" if sample.peak_bytes is None else sample.peak_bytes,
                "outputBytes": output_bytes,
                "resultDigest": result_digest,
                "exitCode": sample.returncode,
                "traceRef": trace_ref,
            }
        )

    def _finalize_paired(
        self,
        bid: str,
        scenario: str,
        unit: str,
        entries: list[tuple[int, float, float]],
        *,
        budget: float | None = None,
        inverse: bool = False,
        notes: str = "",
        include_tail: bool = True,
    ) -> dict:
        if not entries:
            return self._blocked(bid, scenario, notes or "no valid paired samples collected")
        sessions = [s for s, _, _ in entries]
        pairs = [(c, b) for _, c, b in entries]
        ctrl_vals = [b for _, b in pairs]
        cand_vals = [c for c, _ in pairs]
        ctrl_med = float(statistics.median(ctrl_vals))
        cand_med = float(statistics.median(cand_vals))
        med_ratio = paired_median_ratio(pairs, inverse=inverse)
        ci_lo, ci_hi = paired_bootstrap_ci(
            pairs,
            sessions=sessions,
            stat="median_ratio",
            inverse=inverse,
            resamples=self.args.resamples,
            seed=self.args.seed,
        )
        ctrl_p95 = nearest_rank_p95(ctrl_vals)
        cand_p95 = nearest_rank_p95(cand_vals)
        p95_ratio = paired_p95_ratio(pairs, inverse=inverse)
        tail_lo, tail_hi = paired_bootstrap_ci(
            pairs,
            sessions=sessions,
            stat="p95_ratio",
            inverse=inverse,
            resamples=self.args.resamples,
            seed=self.args.seed + 17,
        )
        lim = budget if budget is not None else RATIO_BUDGETS.get(bid, 1.05)
        status = evaluate_ratio_gate(ci_lo, ci_hi, lim, available=True)
        if include_tail and bid in B20_SOURCE_IDS:
            self.tail_sources.setdefault(bid, []).extend(entries)
        summary = {
            "Scenario": scenario,
            "Comparison": self.comparison,
            "Control_digest": self.control_sha,
            "Unit": unit,
            "Pairs": len(pairs),
            "Control_median": f"{ctrl_med:.4f}",
            "Candidate_median": f"{cand_med:.4f}",
            "Paired_ratio": f"{med_ratio:.4f}" if med_ratio is not None else "",
            "CI_low": f"{ci_lo:.4f}" if ci_lo is not None else "",
            "CI_high": f"{ci_hi:.4f}" if ci_hi is not None else "",
            "Control_p95": f"{ctrl_p95:.4f}" if ctrl_p95 is not None else "",
            "Candidate_p95": f"{cand_p95:.4f}" if cand_p95 is not None else "",
            "P95_ratio": f"{p95_ratio:.4f}" if p95_ratio is not None else "",
            "Tail_CI_low": f"{tail_lo:.4f}" if tail_lo is not None else "",
            "Tail_CI_high": f"{tail_hi:.4f}" if tail_hi is not None else "",
            "Host": self.host_label,
            "Target": self.target,
            "Mode": self.mode,
            "Artifact_SHA256": self.candidate_sha,
            "Run_ID": self.run_id,
            "Owner": self.args.owner,
            "Status": status,
            "Actual_evidence": f"raw_samples.csv ({len(pairs)} pairs); summary.json#{bid}",
            "Review_notes": notes,
        }
        self.summaries[bid] = summary
        self.details[bid] = summary | {"budget": lim}
        return summary

    def _blocked(self, bid: str, scenario: str, reason: str) -> dict:
        summary = {
            "Scenario": scenario,
            "Comparison": self.comparison,
            "Control_digest": self.control_sha,
            "Host": self.host_label,
            "Target": self.target,
            "Mode": self.mode,
            "Artifact_SHA256": self.candidate_sha,
            "Run_ID": self.run_id,
            "Owner": self.args.owner,
            "Status": "BLOCKED",
            "Actual_evidence": "",
            "Review_notes": reason,
        }
        self.summaries[bid] = summary
        self.details[bid] = summary
        return summary

    def _run_paired_workload(
        self,
        bid: str,
        workload: str,
        cache_state: str,
        make_cmd,
        *,
        prepare=None,
        expected_rc: int = 0,
        track_mem: bool = False,
        budget: float | None = None,
    ) -> dict:
        if self.control is None:
            return self._blocked(bid, workload, "no --control executable provided (paired comparison required)")
        schedule = build_pair_schedule(self.args.pairs, self.args.sessions, self.args.seed)
        sides = {"A": self.control, "B": self.candidate}
        ids = {"A": f"control:{self.control_sha[:12]}", "B": f"candidate:{self.candidate_sha[:12]}"}

        def _apply_mode_env(side: str, env: dict[str, str] | None) -> dict[str, str] | None:
            ctrl_mode = getattr(self.args, "control_mode", None)
            if not ctrl_mode or env is None:
                return env
            out_env = dict(env)
            if side == "A":
                out_env["AGNI_TOOLCHAIN_MODE"] = ctrl_mode
            else:
                out_env.pop("AGNI_TOOLCHAIN_MODE", None)
            return out_env

        # Untimed warmups.
        for _ in range(self.args.warmups):
            for side in ("A", "B"):
                if prepare is not None:
                    prepare(side)
                cmd, cwd, env = make_cmd(side, sides[side])
                sample = run_measured(cmd, cwd=cwd, env=_apply_mode_env(side, env), timeout=self.args.timeout)
                if sample.returncode != expected_rc:
                    return self._blocked(
                        bid,
                        workload,
                        f"warmup {side} exited {sample.returncode} (expected {expected_rc}): {sample.stderr.strip()[:160]}",
                    )

        wall_entries: list[tuple[int, float, float]] = []
        mem_entries: list[tuple[int, float, float]] = []
        for sess, pair_id, order in schedule:
            pair_wall: dict[str, float] = {}
            pair_mem: dict[str, float] = {}
            for side in order:
                if prepare is not None:
                    prepare(side)
                cmd, cwd, env = make_cmd(side, sides[side])
                sample = run_measured(cmd, cwd=cwd, env=_apply_mode_env(side, env), timeout=self.args.timeout)
                digest = sha256_bytes((sample.stdout + "\0" + sample.stderr).encode("utf-8", errors="replace"))
                self.record_sample(
                    pair_id=pair_id,
                    order=order,
                    session=sess,
                    toolchain_id=ids[side],
                    workload=workload,
                    cache_state=cache_state,
                    sample=sample,
                    result_digest=digest,
                )
                if sample.returncode != expected_rc:
                    return self._blocked(
                        bid,
                        workload,
                        f"pair {pair_id} side {side} exited {sample.returncode} (expected {expected_rc})",
                    )
                pair_wall[side] = sample.wall_ns / 1_000_000.0
                if sample.peak_bytes is not None:
                    pair_mem[side] = float(sample.peak_bytes)
            wall_entries.append((sess, pair_wall["B"], pair_wall["A"]))
            if track_mem and "A" in pair_mem and "B" in pair_mem:
                mem_entries.append((sess, pair_mem["B"], pair_mem["A"]))

        if track_mem and mem_entries:
            self.memory_by_scenario.setdefault(bid, []).extend(mem_entries)
        return self._finalize_paired(bid, workload, "ms", wall_entries, budget=budget)

    def run_b01(self) -> None:
        fmt_file = self.work / "fmt_probe.agni"
        fmt_file.write_text(SIMPLE_FMT_SRC, encoding="utf-8")
        home_a = self.work / "home_a"
        home_b = self.work / "home_b"
        home_a.mkdir(parents=True, exist_ok=True)
        home_b.mkdir(parents=True, exist_ok=True)

        def make_cmd(side: str, exe: Path):
            env = _isolated_env(home_a if side == "A" else home_b)
            return [str(exe), "--version"], self.work, env

        self._run_paired_workload("B01", "startup-version", "warm", make_cmd)

    def run_b02(self) -> None:
        proj_a = self.work / "b02_a"
        proj_b = self.work / "b02_b"
        man_a = _create_simple_project(proj_a, self.control or self.candidate, {})
        man_b = _create_simple_project(proj_b, self.candidate, {})
        home_a = self.work / "home_a"
        home_b = self.work / "home_b"

        def prepare(side: str) -> None:
            _clean_dir((proj_a if side == "A" else proj_b) / ".agni")

        def make_cmd(side: str, exe: Path):
            man = man_a if side == "A" else man_b
            env = _isolated_env(home_a if side == "A" else home_b)
            return [str(exe), "check", "--manifest-path", str(man), "--offline"], man.parent, env

        self._run_paired_workload("B02", "pure-check-cold", "cold", make_cmd, prepare=prepare, track_mem=True)

    def run_b03(self) -> None:
        proj_a = self.work / "b03_a"
        proj_b = self.work / "b03_b"
        man_a = _create_simple_project(proj_a, self.control or self.candidate, {})
        man_b = _create_simple_project(proj_b, self.candidate, {})
        home_a = self.work / "home_a"
        home_b = self.work / "home_b"

        def prepare(side: str) -> None:
            _clean_dir((proj_a if side == "A" else proj_b) / ".agni")

        def make_cmd(side: str, exe: Path):
            man = man_a if side == "A" else man_b
            env = _isolated_env(home_a if side == "A" else home_b)
            return [str(exe), "build", "--manifest-path", str(man), "--offline"], man.parent, env

        self._run_paired_workload("B03", "cold-dev-build", "cold", make_cmd, prepare=prepare, track_mem=True)

    def run_b04(self) -> None:
        proj_a = self.work / "b04_a"
        proj_b = self.work / "b04_b"
        man_a = _create_simple_project(proj_a, self.control or self.candidate, {})
        man_b = _create_simple_project(proj_b, self.candidate, {})
        home_a = self.work / "home_a"
        home_b = self.work / "home_b"
        counter = {"n": 0}

        def prepare(side: str) -> None:
            counter["n"] += 1
            proj = proj_a if side == "A" else proj_b
            (proj / "src" / "helper.agni").write_text(
                f"module helper;\npub fn base(x: i32): i32 {{ return x + {counter['n']}; }}\n",
                encoding="utf-8",
            )

        def make_cmd(side: str, exe: Path):
            man = man_a if side == "A" else man_b
            env = _isolated_env(home_a if side == "A" else home_b)
            return [str(exe), "build", "--manifest-path", str(man), "--offline"], man.parent, env

        self._run_paired_workload("B04", "single-body-edit", "warm", make_cmd, prepare=prepare, track_mem=True)

    def run_b05(self) -> None:
        proj_a = self.work / "b05_a"
        proj_b = self.work / "b05_b"
        man_a = _create_simple_project(proj_a, self.control or self.candidate, {})
        man_b = _create_simple_project(proj_b, self.candidate, {})
        home_a = self.work / "home_a"
        home_b = self.work / "home_b"

        def make_cmd(side: str, exe: Path):
            man = man_a if side == "A" else man_b
            env = _isolated_env(home_a if side == "A" else home_b)
            return [str(exe), "build", "--manifest-path", str(man), "--offline"], man.parent, env

        self._run_paired_workload("B05", "warm-noop", "warm", make_cmd, track_mem=True)

    def run_b06(self) -> None:
        proj_a = self.work / "b06_a"
        proj_b = self.work / "b06_b"
        man_a = _create_simple_project(proj_a, self.control or self.candidate, {})
        man_b = _create_simple_project(proj_b, self.candidate, {})
        home_a = self.work / "home_a"
        home_b = self.work / "home_b"

        def prepare(side: str) -> None:
            _clean_dir((proj_a if side == "A" else proj_b) / ".agni")

        def make_cmd(side: str, exe: Path):
            man = man_a if side == "A" else man_b
            env = _isolated_env(home_a if side == "A" else home_b)
            return [str(exe), "build", "--release", "--manifest-path", str(man), "--offline"], man.parent, env

        self._run_paired_workload("B06", "release-build", "cold", make_cmd, prepare=prepare, track_mem=True)

    def run_b07(self) -> None:
        if self.control is None:
            self._blocked("B07", "generated-app-runtime", "no --control executable provided")
            return
        src = self.work / "rt_probe.agni"
        src.write_text(PROBE_RUNTIME_SRC, encoding="utf-8")
        out_a = self.work / f"rt_a{EXE}"
        out_b = self.work / f"rt_b{EXE}"
        for side, compiler, out in (("A", self.control, out_a), ("B", self.candidate, out_b)):
            extra_m = {}
            if getattr(self.args, "control_mode", None) and side == "A":
                extra_m["AGNI_TOOLCHAIN_MODE"] = self.args.control_mode
            env = _isolated_env(self.work / f"home_{side.lower()}", extra=extra_m)
            if side == "B" and getattr(self.args, "control_mode", None):
                env.pop("AGNI_TOOLCHAIN_MODE", None)
            res = run_measured([str(compiler), "build", str(src), "--release", "-o", str(out)], cwd=self.work, env=env, timeout=self.args.timeout)
            if res.returncode != 0 or not out.is_file():
                self._blocked("B07", "generated-app-runtime", f"failed compiling runtime probe for {side}: exit {res.returncode}")
                return
        # Run both to discover deterministic exit code.
        r0 = run_measured([str(out_a)], cwd=self.work, timeout=60)
        def make_cmd(side: str, _exe: Path):
            return [str(out_a if side == "A" else out_b)], self.work, None
        self._run_paired_workload("B07", "generated-app-runtime", "warm", make_cmd, expected_rc=r0.returncode)

    def run_b08(self) -> None:
        per_scenario: dict[str, dict] = {}
        worst_status = "PASS"
        worst_ratio = 0.0
        worst_id = ""
        worst_entries: list[tuple[int, float, float]] = []
        for src_id in ("B02", "B03", "B04", "B05", "B06"):
            entries = self.memory_by_scenario.get(src_id, [])
            if not entries:
                continue
            pairs = [(c, b) for _, c, b in entries]
            sessions = [s for s, _, _ in entries]
            med_r = paired_median_ratio(pairs)
            lo, hi = paired_bootstrap_ci(pairs, sessions=sessions, stat="median_ratio", resamples=self.args.resamples, seed=self.args.seed)
            st = evaluate_ratio_gate(lo, hi, RATIO_BUDGETS["B08"], available=True)
            per_scenario[src_id] = {"pairs": len(pairs), "ratio": med_r, "ci_low": lo, "ci_high": hi, "status": st}
            if med_r is not None and med_r >= worst_ratio:
                worst_ratio = med_r
                worst_id = src_id
                worst_entries = entries
            if st == "FAIL":
                worst_status = "FAIL"
            elif st == "INCONCLUSIVE" and worst_status != "FAIL":
                worst_status = "INCONCLUSIVE"
        if not per_scenario:
            self._blocked("B08", "peak-rss-memory", "no peak RSS samples collected from B02-B06")
            return
        summary = self._finalize_paired("B08", f"peak-rss-worst:{worst_id}", "bytes", worst_entries, include_tail=False)
        summary["Status"] = worst_status
        summary["Per_scenario_rss"] = per_scenario
        summary["Actual_evidence"] = "; ".join(
            f"{k}:{v['ratio']:.3f}({v['status']})" for k, v in sorted(per_scenario.items()) if v["ratio"] is not None
        )
        self.summaries["B08"] = summary
        self.details["B08"] = summary

    def run_b09(self) -> None:
        out_a = self.work / f"rt_a{EXE}"
        out_b = self.work / f"rt_b{EXE}"
        if not out_b.is_file():
            self._blocked("B09", "release-exe-footprint", "release executable not produced (run B07 first)")
            return
        size_b = out_b.stat().st_size
        if not out_a.is_file():
            self._blocked("B09", "release-exe-footprint", f"control executable unavailable (candidate={size_b} bytes)")
            return
        size_a = out_a.stat().st_size
        self._finalize_paired(
            "B09",
            "release-exe-footprint",
            "bytes",
            [(1, float(size_b), float(size_a))],
            include_tail=False,
            notes="single deterministic build artifact comparison",
        )

    def run_b10(self) -> None:
        proj_a = self.work / "b10_a"
        proj_b = self.work / "b10_b"
        man_a, _ = _create_c_project(proj_a)
        man_b, _ = _create_c_project(proj_b)
        home_a = self.work / "home_a"
        home_b = self.work / "home_b"

        def prepare(side: str) -> None:
            _clean_dir((proj_a if side == "A" else proj_b) / ".agni")

        def make_cmd(side: str, exe: Path):
            man = man_a if side == "A" else man_b
            env = _isolated_env(home_a if side == "A" else home_b)
            return [str(exe), "build", "--manifest-path", str(man), "--offline"], man.parent, env

        self._run_paired_workload("B10", "c-source-build", "cold", make_cmd, prepare=prepare)

    def run_b11(self) -> None:
        home = self.work / "home_b11"
        home.mkdir(parents=True, exist_ok=True)
        env = _isolated_env(home)
        for _ in range(min(self.args.warmups, 3)):
            warm = run_measured([str(self.candidate), "doctor", "--format", "json"], cwd=self.work, env=env, timeout=60)
            if warm.returncode != 0:
                self._blocked("B11", "resolver-metadata-latency", f"doctor exited {warm.returncode}: {warm.stderr.strip()[:160]}")
                return
        samples_ms: list[float] = []
        for idx in range(max(1, self.args.pairs)):
            res = run_measured([str(self.candidate), "doctor", "--format", "json"], cwd=self.work, env=env, timeout=60)
            if res.returncode != 0:
                self._blocked("B11", "resolver-metadata-latency", f"doctor failed at sample {idx}: rc={res.returncode}")
                return
            self.record_sample(
                pair_id=idx + 1,
                order="SINGLE",
                session=1,
                toolchain_id=f"candidate:{self.candidate_sha[:12]}",
                workload="doctor-metadata-latency",
                cache_state="warm",
                sample=res,
            )
            samples_ms.append(res.wall_ns / 1_000_000.0)
        p95 = nearest_rank_p95(samples_ms)
        budget, _ = TARGET_BUDGETS_ABSOLUTE["B11"]
        ci_lo, ci_hi = bootstrap_quantile_ci(samples_ms, resamples=self.args.resamples, seed=self.args.seed)
        status = evaluate_absolute_gate(p95, budget, ci_low=ci_lo, ci_high=ci_hi, available=True)
        summary = {
            "Scenario": "doctor-metadata-latency",
            "Comparison": self.comparison,
            "Unit": "ms",
            "Pairs": len(samples_ms),
            "Candidate_median": f"{statistics.median(samples_ms):.3f}",
            "Candidate_p95": f"{p95:.3f}" if p95 is not None else "",
            "CI_low": f"{ci_lo:.3f}" if ci_lo is not None else "",
            "CI_high": f"{ci_hi:.3f}" if ci_hi is not None else "",
            "Host": self.host_label,
            "Target": self.target,
            "Mode": self.mode,
            "Artifact_SHA256": self.candidate_sha,
            "Run_ID": self.run_id,
            "Owner": self.args.owner,
            "Status": status,
            "Actual_evidence": f"doctor --format json process wall p95={p95:.3f}ms ({len(samples_ms)} runs)",
            "Review_notes": f"target <= {budget}ms (includes CLI process spawn; in-process resolver latency is smaller)",
        }
        self.summaries["B11"] = summary
        self.details["B11"] = summary

    def run_b12(self) -> None:
        proj_a = self.work / "b12_a"
        proj_b = self.work / "b12_b"
        man_a = _create_simple_project(proj_a, self.control or self.candidate, {})
        man_b = _create_simple_project(proj_b, self.candidate, {})
        for proj in (proj_a, proj_b):
            (proj / "src" / "main.agni").write_text(
                "module main;\nfn main(): i32 { return 0; }\ntest \"basic\" { assert(1 + 1 == 2); }\n",
                encoding="utf-8",
            )
        home_a = self.work / "home_a"
        home_b = self.work / "home_b"

        def make_cmd(side: str, exe: Path):
            man = man_a if side == "A" else man_b
            env = _isolated_env(home_a if side == "A" else home_b)
            return [str(exe), "test", "--manifest-path", str(man), "--offline"], man.parent, env

        self._run_paired_workload("B12", "test-suite-rerun", "warm", make_cmd)

    def run_b13(self) -> None:
        archive = Path(self.args.archive) if self.args.archive else None
        if not archive or not archive.is_file():
            self._blocked("B13", "portable-archive-size", "no --archive path provided")
            return
        comp_bytes = archive.stat().st_size
        budget, _ = TARGET_BUDGETS_ABSOLUTE["B13_host"]
        sdk_note = ""
        if self.args.sdk_archive and Path(self.args.sdk_archive).is_file():
            sdk_bytes = Path(self.args.sdk_archive).stat().st_size
            sdk_budget, _ = TARGET_BUDGETS_ABSOLUTE["B13_sdk"]
            sdk_note = f"; sdk={sdk_bytes}B ({'PASS' if sdk_bytes <= sdk_budget else 'FAIL'})"
        status = evaluate_absolute_gate(float(comp_bytes), budget, available=True)
        summary = {
            "Scenario": "portable-archive-compressed",
            "Comparison": self.comparison,
            "Unit": "bytes",
            "Pairs": 1,
            "Candidate_median": str(comp_bytes),
            "Host": self.host_label,
            "Target": self.target,
            "Mode": self.mode,
            "Artifact_SHA256": sha256_file(archive),
            "Run_ID": self.run_id,
            "Owner": self.args.owner,
            "Status": status,
            "Actual_evidence": f"{archive.name}={comp_bytes} bytes{sdk_note}",
            "Review_notes": f"budget={int(budget)} bytes",
        }
        self.summaries["B13"] = summary
        self.details["B13"] = summary

    def run_b14(self) -> None:
        summary = {
            "Scenario": "optional-extended-archives",
            "Comparison": self.comparison,
            "Unit": "bytes",
            "Pairs": 0,
            "Host": self.host_label,
            "Target": self.target,
            "Mode": self.mode,
            "Artifact_SHA256": self.candidate_sha,
            "Run_ID": self.run_id,
            "Owner": self.args.owner,
            "Status": "NOT_APPLICABLE",
            "Actual_evidence": "conditional target; optional extended/minimal split archives not produced",
            "Review_notes": "N/A unless extended/minimal split archives are enabled in release plan",
        }
        self.summaries["B14"] = summary
        self.details["B14"] = summary

    def run_b15(self) -> None:
        samples_ms: list[float] = []
        home = self.work / "home_b15"
        home.mkdir(parents=True, exist_ok=True)
        env = _isolated_env(home)
        for _ in range(max(1, min(self.args.pairs, 10))):
            res = run_measured([str(self.candidate), "doctor", "--format", "json"], cwd=self.work, env=env, timeout=60)
            if res.returncode != 0:
                self._blocked("B15", "doctor-summary-verify", f"doctor exited {res.returncode}: {res.stderr.strip()[:160]}")
                return
            samples_ms.append(res.wall_ns / 1_000_000.0)
        p95 = nearest_rank_p95(samples_ms)
        budget, _ = TARGET_BUDGETS_ABSOLUTE["B15_summary"]
        verify_budget, _ = TARGET_BUDGETS_ABSOLUTE["B15_verify"]
        ci_lo, ci_hi = bootstrap_quantile_ci(samples_ms, resamples=self.args.resamples, seed=self.args.seed)
        status = evaluate_absolute_gate(p95, budget, ci_low=ci_lo, ci_high=ci_hi, available=True)
        verify_res = run_measured([str(self.candidate), "doctor", "--verify", "--format", "json"], cwd=self.work, env=env, timeout=120)
        verify_ms = verify_res.wall_ns / 1_000_000.0
        verify_ok = verify_res.returncode == 0
        verify_within_budget = verify_ms <= verify_budget
        final_status = "FAIL" if (not verify_ok or not verify_within_budget) else status
        summary = {
            "Scenario": "doctor-summary-and-verify",
            "Comparison": self.comparison,
            "Unit": "ms",
            "Pairs": len(samples_ms),
            "Candidate_median": f"{statistics.median(samples_ms):.3f}",
            "Candidate_p95": f"{p95:.3f}" if p95 is not None else "",
            "CI_low": f"{ci_lo:.3f}" if ci_lo is not None else "",
            "CI_high": f"{ci_hi:.3f}" if ci_hi is not None else "",
            "Host": self.host_label,
            "Target": self.target,
            "Mode": self.mode,
            "Artifact_SHA256": self.candidate_sha,
            "Run_ID": self.run_id,
            "Owner": self.args.owner,
            "Status": final_status,
            "Actual_evidence": f"doctor summary p95={p95:.2f}ms; doctor --verify={verify_ms:.2f}ms rc={verify_res.returncode}",
            "Review_notes": f"summary budget <= {budget}ms; verify budget <= {verify_budget}ms",
        }
        self.summaries["B15"] = summary
        self.details["B15"] = summary

    def run_b16(self) -> None:
        archive = Path(self.args.archive) if self.args.archive else None
        if not archive or not archive.is_file():
            self._blocked("B16", "offline-extract-first-release", "no --archive path provided")
            return
        trials = min(max(3, self.args.pairs // 5), 20)
        totals_ms: list[float] = []
        extract_ms_list: list[float] = []
        new_build_ms_list: list[float] = []
        for idx in range(trials):
            extract_dir = self.work / f"b16_extract_{idx}"
            _clean_dir(extract_dir)
            extract_dir.mkdir(parents=True, exist_ok=True)
            t0 = time.perf_counter_ns()
            try:
                shutil.unpack_archive(str(archive), str(extract_dir))
            except (shutil.ReadError, OSError) as exc:
                self._blocked("B16", "offline-extract-first-release", f"unpack failed: {exc}")
                return
            extract_ms = (time.perf_counter_ns() - t0) / 1_000_000.0
            bins = list(extract_dir.rglob(f"agni{EXE}"))
            if not bins:
                self._blocked("B16", "offline-extract-first-release", "extracted archive contains no bin/agni executable")
                return
            extracted_agni = bins[0]
            proj_parent = self.work / f"b16_proj_{idx}"
            _clean_dir(proj_parent)
            proj_parent.mkdir(parents=True, exist_ok=True)
            env = _isolated_env(self.work / f"b16_home_{idx}")
            t1 = time.perf_counter_ns()
            r_new = run_measured([str(extracted_agni), "new", "hello_b16"], cwd=proj_parent, env=env, timeout=60)
            proj = proj_parent / "hello_b16"
            r_run = run_measured([str(extracted_agni), "run", "--release", "--offline"], cwd=proj, env=env, timeout=self.args.timeout) if r_new.returncode == 0 else r_new
            run_ms = (time.perf_counter_ns() - t1) / 1_000_000.0
            _clean_dir(extract_dir)
            if r_new.returncode != 0 or r_run.returncode != 0:
                self._blocked("B16", "offline-extract-first-release", f"trial {idx} failed rc_new={r_new.returncode} rc_run={r_run.returncode}")
                return
            extract_ms_list.append(extract_ms)
            new_build_ms_list.append(run_ms)
            totals_ms.append(extract_ms + run_ms)
        p95 = nearest_rank_p95(totals_ms)
        med = statistics.median(totals_ms)
        budget, _ = TARGET_BUDGETS_ABSOLUTE["B16"]
        status = "PASS" if (p95 is not None and p95 <= budget) else "FAIL"
        summary = {
            "Scenario": "offline-extract-new-first-release",
            "Comparison": self.comparison,
            "Unit": "ms",
            "Pairs": trials,
            "Candidate_median": f"{med:.2f}",
            "Candidate_p95": f"{p95:.2f}" if p95 is not None else "",
            "Host": self.host_label,
            "Target": self.target,
            "Mode": self.mode,
            "Artifact_SHA256": sha256_file(archive),
            "Run_ID": self.run_id,
            "Owner": self.args.owner,
            "Status": status,
            "Actual_evidence": f"{trials} trials: extract_med={statistics.median(extract_ms_list):.1f}ms; new+release_run_med={statistics.median(new_build_ms_list):.1f}ms; total_p95={p95:.1f}ms",
            "Review_notes": f"budget <= {budget:.0f}ms p95 across extract -> agni new -> agni run --release",
        }
        self.summaries["B16"] = summary
        self.details["B16"] = summary

    def run_b17(self) -> None:
        tc_root = self.candidate.parent.parent if self.candidate.parent.name == "bin" else self.candidate.parent
        ro_copy = self.work / "b17_ro_root"
        _clean_dir(ro_copy)
        shutil.copytree(tc_root, ro_copy, symlinks=True)

        def _snap(root: Path) -> dict[str, tuple[int, int]]:
            snap: dict[str, tuple[int, int]] = {}
            for dp, _, fns in os.walk(root):
                for fn in fns:
                    p = Path(dp) / fn
                    try:
                        if not p.is_symlink() and p.is_file():
                            st = p.stat()
                            snap[p.relative_to(root).as_posix()] = (st.st_size, st.st_mtime_ns)
                    except OSError:
                        pass
            return snap

        def _chmod_ro(root: Path, readonly: bool) -> None:
            import stat
            for dp, _, fns in os.walk(root, topdown=False):
                d = Path(dp)
                for fn in fns:
                    p = d / fn
                    if p.is_symlink():
                        continue
                    try:
                        if os.name == "nt":
                            os.chmod(p, stat.S_IREAD if readonly else (stat.S_IREAD | stat.S_IWRITE))
                        else:
                            mode = stat.S_IMODE(p.lstat().st_mode)
                            os.chmod(p, (mode & ~0o222) if readonly else (mode | 0o200))
                    except OSError:
                        pass
                try:
                    os.chmod(d, (0o555 if os.name != "nt" else stat.S_IREAD) if readonly else (0o755 if os.name != "nt" else (stat.S_IREAD | stat.S_IWRITE)))
                except OSError:
                    pass

        cand_rel = self.candidate.relative_to(tc_root)
        cand_ro = ro_copy / cand_rel
        proj = self.work / "b17_proj"
        _clean_dir(proj)
        man = _create_simple_project(proj, cand_ro, {})
        home = self.work / "b17_home"
        home.mkdir(parents=True, exist_ok=True)
        env = {k: v for k, v in os.environ.items() if not k.upper().startswith("AGNI_")}
        env.update(AGNI_HOME=str(home), HOME=str(home), USERPROFILE=str(home), AGNI_DAEMON="off", AGNI_STD_CACHE="off")
        if os.name == "nt":
            for k in ("LIB", "LIBPATH", "INCLUDE", "VCToolsInstallDir", "WindowsSdkDir", "VCINSTALLDIR"):
                env.pop(k, None)
            env["PATH"] = str(Path(os.environ.get("SystemRoot", r"C:\Windows")) / "System32")
        else:
            for k in ("CPATH", "C_INCLUDE_PATH", "CPLUS_INCLUDE_PATH", "LIBRARY_PATH", "LD_LIBRARY_PATH"):
                env.pop(k, None)
            env["PATH"] = "/usr/bin:/bin"

        before = _snap(ro_copy)
        _chmod_ro(ro_copy, True)
        strace_exe = shutil.which("strace") if os.name != "nt" else None
        trace_log = self.out / "b17_strace.log"
        selftest_log = self.out / "b17_selftest.log"
        net_attempts = 0
        self_test_passed = False
        trace_captured = False
        if strace_exe:
            # Collector self-test: prove strace records an AF_INET socket call on this host.
            st_res = run_measured(
                [
                    strace_exe, "-f", "-e", "trace=connect,sendto,socket", "-o", str(selftest_log),
                    sys.executable, "-c", "import socket; s=socket.socket(socket.AF_INET, socket.SOCK_STREAM); s.close()",
                ],
                cwd=self.work,
                timeout=30,
            )
            if st_res.returncode == 0 and selftest_log.is_file():
                st_txt = selftest_log.read_text(encoding="utf-8", errors="replace")
                self_test_passed = "AF_INET" in st_txt
        try:
            cmd = [str(cand_ro), "build", "--manifest-path", str(man), "--offline"]
            if strace_exe and self_test_passed:
                cmd = [strace_exe, "-f", "-e", "trace=connect,sendto,socket", "-o", str(trace_log), *cmd]
                trace_captured = True
            res = run_measured(cmd, cwd=proj, env=env, timeout=self.args.timeout)
        finally:
            _chmod_ro(ro_copy, False)
        after = _snap(ro_copy)
        mutated = before != after
        if trace_captured and trace_log.is_file():
            for line in trace_log.read_text(encoding="utf-8", errors="replace").splitlines():
                if "connect(" in line and ("AF_INET" in line or "AF_INET6" in line):
                    net_attempts += 1
        if not trace_captured:
            status_b17 = "BLOCKED"
            trace_note = "syscall/network tracer unavailable on host (strace/ETW collector required for B17 PASS)"
        else:
            ok = (res.returncode == 0) and (not mutated) and (net_attempts == 0) and self_test_passed
            status_b17 = "PASS" if ok else "FAIL"
            trace_note = f"strace self_test={self_test_passed} net_attempts={net_attempts}"
        summary = {
            "Scenario": "isolation-readonly-offline",
            "Comparison": self.comparison,
            "Unit": "violations",
            "Pairs": 1,
            "Candidate_median": str(int(mutated) + net_attempts),
            "Host": self.host_label,
            "Target": self.target,
            "Mode": self.mode,
            "Artifact_SHA256": self.candidate_sha,
            "Run_ID": self.run_id,
            "Owner": self.args.owner,
            "Status": status_b17,
            "trace_captured": trace_captured,
            "self_test_passed": self_test_passed,
            "Actual_evidence": f"build_rc={res.returncode}; ro_mutated={mutated}; {trace_note}",
            "Review_notes": "zero writes to distribution root and verified syscall/network trace with self-test required",
        }
        self.summaries["B17"] = summary
        self.details["B17"] = summary

    def run_b18(self) -> None:
        home = self.work / "home_b18"
        home.mkdir(parents=True, exist_ok=True)
        proj_a = self.work / "b18_proj_a"
        proj_b = self.work / "b18_proj_b"
        man_a = _create_simple_project(proj_a, self.candidate, {})
        man_b = _create_simple_project(proj_b, self.candidate, {})
        (proj_b / "src" / "main.agni").write_text(
            "module main;\nfn main(): i32 { return 7; }\n", encoding="utf-8"
        )
        daemon_id = f"agni-b18-{self.run_id}"
        sock_dir: Path | None = None
        if os.name == "nt":
            sock = rf"\\.\pipe\{daemon_id}"
        else:
            sock_dir = Path(tempfile.mkdtemp(prefix="agni-b18-"))
            os.chmod(sock_dir, 0o700)
            sock = str(sock_dir / "d.sock")
        env = _isolated_env(home, daemon=True, extra={"AGNI_DAEMON_ID": daemon_id, "AGNI_DAEMON_SOCKET": sock})
        direct_env = _isolated_env(home, daemon=False, extra={"AGNI_DAEMON_ID": daemon_id, "AGNI_DAEMON_SOCKET": sock})

        # Capture direct-mode baseline outputs for parity checks.
        dir_a = run_measured([str(self.candidate), "check", "--manifest-path", str(man_a), "--offline", "--no-daemon"], cwd=proj_a, env=direct_env, timeout=60)
        dir_b = run_measured([str(self.candidate), "check", "--manifest-path", str(man_b), "--offline", "--no-daemon"], cwd=proj_b, env=direct_env, timeout=60)
        if dir_a.returncode != 0 or dir_b.returncode != 0:
            self._blocked("B18", "daemon-100-alternating-rss", f"direct check failed rc_a={dir_a.returncode} rc_b={dir_b.returncode}")
            return

        start = subprocess.run([str(self.candidate), "daemon", "start"], cwd=self.work, env=env, capture_output=True, text=True, timeout=30)
        if start.returncode != 0:
            self._blocked("B18", "daemon-100-alternating-rss", f"daemon start failed rc={start.returncode}: {start.stderr.strip()[:160]}")
            return

        def _daemon_pid() -> int | None:
            st = run_measured([str(self.candidate), "daemon", "status", "--format", "json"], cwd=self.work, env=env, timeout=15)
            if st.returncode != 0 or not st.stdout.strip():
                return None
            try:
                data = json.loads(st.stdout)
                pid = data.get("pid")
                if isinstance(pid, int) and pid > 0:
                    return pid
                workers = data.get("workers")
                if isinstance(workers, list) and workers and isinstance(workers[0], dict):
                    wpid = workers[0].get("pid")
                    if isinstance(wpid, int) and wpid > 0:
                        return wpid
            except ValueError:
                pass
            return None

        def _daemon_status_rss() -> int | None:
            st = run_measured([str(self.candidate), "daemon", "status", "--format", "json"], cwd=self.work, env=env, timeout=15)
            if st.returncode != 0 or not st.stdout.strip():
                return None
            try:
                data = json.loads(st.stdout)
                budget = data.get("budget")
                if isinstance(budget, dict):
                    obs = budget.get("observed_rss_bytes")
                    if isinstance(obs, int) and obs > 0:
                        return obs
                rss_mib = data.get("rss_mib")
                if isinstance(rss_mib, (int, float)) and rss_mib > 0:
                    return int(rss_mib * 1024 * 1024)
            except ValueError:
                pass
            return None

        rss_early: list[int] = []
        rss_late: list[int] = []
        mismatches = 0
        try:
            # Initial warmup requests.
            for man, proj in ((man_a, proj_a), (man_b, proj_b)) * 3:
                run_measured([str(self.candidate), "check", "--manifest-path", str(man), "--offline", "--daemon"], cwd=proj, env=env, timeout=60)
            pid = _daemon_pid()
            for i in range(100):
                is_a = (i % 2 == 0)
                man = man_a if is_a else man_b
                proj = proj_a if is_a else proj_b
                want_rc = dir_a.returncode if is_a else dir_b.returncode
                res = run_measured([str(self.candidate), "check", "--manifest-path", str(man), "--offline", "--daemon"], cwd=proj, env=env, timeout=60)
                if res.returncode != want_rc:
                    mismatches += 1
                if i % 10 == 9:
                    rss = read_pid_rss_bytes(pid) if pid is not None else None
                    if rss is None:
                        rss = _daemon_status_rss()
                    if rss is not None:
                        (rss_early if i < 30 else rss_late).append(rss)
        finally:
            subprocess.run([str(self.candidate), "daemon", "stop"], cwd=self.work, env=env, capture_output=True, text=True, timeout=15)
            if sock_dir is not None:
                shutil.rmtree(sock_dir, ignore_errors=True)

        rss_ratio: float | None = None
        if rss_early and rss_late and statistics.median(rss_early) > 0:
            rss_ratio = float(statistics.median(rss_late)) / float(statistics.median(rss_early))
        if rss_ratio is None:
            status = "BLOCKED" if mismatches == 0 else "FAIL"
        else:
            status = "PASS" if (mismatches == 0 and rss_ratio <= RATIO_BUDGETS["B18"]) else "FAIL"
        summary = {
            "Scenario": "daemon-100-alternating-rss",
            "Comparison": self.comparison,
            "Unit": "ratio",
            "Pairs": 100,
            "Paired_ratio": f"{rss_ratio:.4f}" if rss_ratio is not None else "",
            "Host": self.host_label,
            "Target": self.target,
            "Mode": self.mode,
            "Artifact_SHA256": self.candidate_sha,
            "Run_ID": self.run_id,
            "Owner": self.args.owner,
            "Status": status,
            "Actual_evidence": f"100 requests; mismatches={mismatches}; rss_ratio={rss_ratio if rss_ratio is not None else 'unreadable'}",
            "Review_notes": f"budget <= {RATIO_BUDGETS['B18']:.2f} stabilized RSS growth and zero mismatches",
        }
        self.summaries["B18"] = summary
        self.details["B18"] = summary

    def run_b19(self) -> None:
        proj_a = self.work / "b19_a"
        proj_b = self.work / "b19_b"
        man_a, _ = _create_c_project(proj_a)
        man_b, _ = _create_c_project(proj_b)
        home_a = self.work / "home_a"
        home_b = self.work / "home_b"
        counter = {"n": 0}

        def prepare(side: str) -> None:
            counter["n"] += 1
            proj = proj_a if side == "A" else proj_b
            # Mutate ONLY the C native implementation (leaving Agni sources & C header unchanged)
            # to exercise a true native-archive relink without rebuilding pure Agni CGUs.
            (proj / "calc" / "calc.c").write_text(
                f'#include "calc.h"\nint native_add(int a, int b) {{ return a + b + ({counter["n"]} % 7); }}\n',
                encoding="utf-8",
            )

        def make_cmd(side: str, exe: Path):
            man = man_a if side == "A" else man_b
            env = _isolated_env(home_a if side == "A" else home_b)
            return [str(exe), "build", "--manifest-path", str(man), "--offline"], man.parent, env

        self._run_paired_workload("B19", "native-input-relink", "warm-objects", make_cmd, prepare=prepare)

    def run_b20(self) -> None:
        missing_sources = [sid for sid in B20_SOURCE_IDS if sid not in self.tail_sources]
        if missing_sources:
            self._blocked(
                "B20",
                "tail-p95-ratio",
                f"incomplete B20 source set; missing {', '.join(missing_sources)}",
            )
            self.details["B20"]["missing_sources"] = missing_sources
            return
        worst_status = "PASS"
        worst_ratio = 0.0
        worst_id = ""
        worst_detail = None
        for bid, entries in sorted(self.tail_sources.items()):
            pairs = [(c, b) for _, c, b in entries]
            sessions = [s for s, _, _ in entries]
            p95_r = paired_p95_ratio(pairs)
            lo, hi = paired_bootstrap_ci(
                pairs,
                sessions=sessions,
                stat="p95_ratio",
                resamples=self.args.resamples,
                seed=self.args.seed + 31,
            )
            st = evaluate_ratio_gate(lo, hi, RATIO_BUDGETS["B20"])
            if p95_r is not None and p95_r >= worst_ratio:
                worst_ratio = p95_r
                worst_id = bid
                worst_detail = (len(pairs), lo, hi, st)
            if st == "FAIL":
                worst_status = "FAIL"
            elif st == "INCONCLUSIVE" and worst_status != "FAIL":
                worst_status = "INCONCLUSIVE"
        if worst_detail is None:
            self._blocked("B20", "tail-p95-ratio", "unable to compute p95 tail ratio")
            return
        n_pairs, lo, hi, _ = worst_detail
        summary = {
            "Scenario": f"worst-tail:{worst_id}",
            "Comparison": self.comparison,
            "Control_digest": self.control_sha,
            "Unit": "ratio",
            "Pairs": n_pairs,
            "P95_ratio": f"{worst_ratio:.4f}",
            "Tail_CI_low": f"{lo:.4f}" if lo is not None else "",
            "Tail_CI_high": f"{hi:.4f}" if hi is not None else "",
            "Host": self.host_label,
            "Target": self.target,
            "Mode": self.mode,
            "Artifact_SHA256": self.candidate_sha,
            "Run_ID": self.run_id,
            "Owner": self.args.owner,
            "Status": worst_status,
            "Actual_evidence": f"evaluated across {','.join(sorted(self.tail_sources))}",
            "Review_notes": f"budget <= {RATIO_BUDGETS['B20']:.2f}",
        }
        self.summaries["B20"] = summary
        self.details["B20"] = summary

    def run_all(self, selected: list[str]) -> dict:
        dispatch = {
            "B01": self.run_b01,
            "B02": self.run_b02,
            "B03": self.run_b03,
            "B04": self.run_b04,
            "B05": self.run_b05,
            "B06": self.run_b06,
            "B07": self.run_b07,
            "B08": self.run_b08,
            "B09": self.run_b09,
            "B10": self.run_b10,
            "B11": self.run_b11,
            "B12": self.run_b12,
            "B13": self.run_b13,
            "B14": self.run_b14,
            "B15": self.run_b15,
            "B16": self.run_b16,
            "B17": self.run_b17,
            "B18": self.run_b18,
            "B19": self.run_b19,
            "B20": self.run_b20,
        }
        for bid in selected:
            fn = dispatch.get(bid)
            if fn is not None:
                fn()

        raw_csv = self.out / "raw_samples.csv"
        write_raw_samples_csv(raw_csv, self.raw_rows)

        archive_sha = getattr(self.args, "archive_sha256", None) or None
        source_commit = getattr(self.args, "source_commit", None) or None
        descriptor_path = getattr(self.args, "descriptor", None) or None
        if descriptor_path:
            dp = Path(descriptor_path)
            if dp.is_file():
                desc = json.loads(dp.read_text(encoding="utf-8"))
                archive_sha = archive_sha or desc.get("archive", {}).get("sha256")
                source_commit = source_commit or desc.get("sourceCommit")
        if not archive_sha and self.args.archive and Path(self.args.archive).is_file():
            archive_sha = sha256_file(Path(self.args.archive))

        summary_doc = {
            "schema": SCHEMA,
            "run_id": self.run_id,
            "created_utc": datetime.datetime.now(datetime.timezone.utc).isoformat(timespec="seconds"),
            "harness_sha256": sha256_file(Path(__file__).resolve()),
            "comparison": self.comparison,
            "aa_check": bool(self.args.aa_check),
            "candidate": str(self.candidate),
            "candidate_sha256": self.candidate_sha,
            "archive_sha256": archive_sha,
            "source_commit": source_commit,
            "descriptor_path": str(Path(descriptor_path).resolve()) if descriptor_path else None,
            "control": str(self.control) if self.control else None,
            "control_sha256": self.control_sha,
            "seed": self.args.seed,
            "pairs": self.args.pairs,
            "sessions": self.args.sessions,
            "warmups": self.args.warmups,
            "resamples": self.args.resamples,
            "host": self.host_meta,
            "strict": bool(getattr(self.args, "strict", False) or getattr(self.args, "require_all", False)),
            "raw_sample_count": len(self.raw_rows),
            "raw_samples_csv": str(raw_csv),
            "results": self.details,
        }
        summary_path = self.out / "summary.json"
        summary_path.write_text(json.dumps(summary_doc, indent=2) + "\n", encoding="utf-8")

        if self.args.csv_template:
            tpl = Path(self.args.csv_template).resolve()
            out_csv = self.out / "Agni-Self-Contained-Toolchain-Benchmark-Matrix.working.csv"
            update_benchmark_csv(tpl, out_csv, self.summaries)
        return summary_doc


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--candidate", required=True, help="Candidate agni executable path")
    p.add_argument("--control", help="Control agni executable path (omit with --aa-check)")
    p.add_argument("--aa-check", action="store_true", help="Run A/A noise calibration (candidate vs candidate)")
    p.add_argument("--comparison", help="Label such as A/B, B/C, A/C, D/C")
    p.add_argument("--out", required=True, help="Output directory for raw_samples.csv, summary.json, working CSV")
    p.add_argument("--work", help="Disposable scratch directory (default: temporary dir)")
    p.add_argument("--pairs", type=int, default=DEFAULT_PAIRS)
    p.add_argument("--sessions", type=int, default=DEFAULT_SESSIONS)
    p.add_argument("--warmups", type=int, default=DEFAULT_WARMUPS)
    p.add_argument("--resamples", type=int, default=DEFAULT_RESAMPLES)
    p.add_argument("--seed", type=int, default=DEFAULT_SEED)
    p.add_argument("--timeout", type=int, default=300)
    p.add_argument("--target", help="Target profile label")
    p.add_argument("--abi", help="ABI label (e.g. sysv-glibc, msvc, gnu-ucrt)")
    p.add_argument("--mode", default="portable", help="Toolchain mode (portable|system|dev)")
    p.add_argument("--control-mode", default="", help="Optional AGNI_TOOLCHAIN_MODE override for side A control (e.g. system)")
    p.add_argument("--owner", default="toolchain-qual")
    p.add_argument("--run-id", help="Explicit run identifier")
    p.add_argument("--image-digest", help="Container/VM image digest if applicable")
    p.add_argument("--archive", help="Portable host archive path (for B13/B16)")
    p.add_argument("--sdk-archive", help="Additional SDK archive path (for B13)")
    p.add_argument("--descriptor", help="Candidate descriptor JSON to bind report identity")
    p.add_argument("--archive-sha256", help="Frozen candidate archive SHA-256")
    p.add_argument("--source-commit", help="Full 40-char git commit SHA")
    p.add_argument("--strict", action="store_true",
                   help="Fail closed (exit 1) if any selected scenario is not PASS or conditional NOT_APPLICABLE")
    p.add_argument("--require-all", action="store_true",
                   help="Require every selected scenario to complete without BLOCKED/INCONCLUSIVE/NOT_RUN (implies --strict)")
    p.add_argument("--allow-advisory-miss", action="store_true",
                   help="Permit ADVISORY_MISS in --strict mode (only after explicit disposition review)")
    p.add_argument("--csv-template", help="Path to Agni-Self-Contained-Toolchain-Benchmark-Matrix.csv")
    p.add_argument("--scenarios", default=",".join(ALL_IDS), help="Comma-separated list of B01..B20")
    return p.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    scratch = None
    if not args.work:
        scratch = tempfile.mkdtemp(prefix="agni-bench-suite-")
        args.work = scratch
    try:
        selected = [s.strip().upper() for s in args.scenarios.split(",") if s.strip()]
        ctx = SuiteContext(args)
        doc = ctx.run_all(selected)
        counts: dict[str, int] = {}
        for item in doc["results"].values():
            st = item.get("Status", "UNKNOWN")
            counts[st] = counts.get(st, 0) + 1
        print(f"benchmark_suite: run_id={doc['run_id']} raw_samples={doc['raw_sample_count']} counts={counts}")
        if counts.get("FAIL", 0) > 0:
            return 1
        if args.strict or args.require_all:
            ok_statuses = {"PASS", "NOT_APPLICABLE"}
            if args.allow_advisory_miss:
                ok_statuses.add("ADVISORY_MISS")
            missing = [bid for bid in selected if bid not in doc["results"]]
            bad = [
                f"{bid}:{doc['results'][bid].get('Status')}"
                for bid in selected
                if bid in doc["results"] and doc["results"][bid].get("Status") not in ok_statuses
            ]
            if missing or bad:
                print(
                    f"benchmark_suite: strict failure missing={missing} non_passing={bad}",
                    file=sys.stderr,
                )
                return 1
        return 0
    finally:
        if scratch:
            shutil.rmtree(scratch, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
