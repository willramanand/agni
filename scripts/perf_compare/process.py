"""Safe argument-array process launcher with monotonic wall/CPU/RSS accounting."""

from __future__ import annotations

from dataclasses import dataclass
import os
from pathlib import Path
import signal
import subprocess
import sys
import time
from typing import Sequence

ROOT = Path(__file__).resolve().parents[2]
if str(ROOT / "scripts") not in sys.path:
    sys.path.insert(0, str(ROOT / "scripts"))
import benchmark_builds as _bb  # noqa: E402


@dataclass(frozen=True)
class ProcessResult:
    argv: tuple[str, ...]
    returncode: int | None
    stdout: str
    stderr: str
    wall_ns: int
    cpu_ns: int | None
    peak_rss_bytes: int | None
    timed_out: bool
    truncated: bool


def _truncate_text(text: str, max_bytes: int) -> tuple[str, bool]:
    encoded = text.encode("utf-8", errors="replace")
    if len(encoded) <= max_bytes:
        return text, False
    return encoded[:max_bytes].decode("utf-8", errors="replace"), True


def _kill_process_tree(proc: subprocess.Popen[str]) -> None:
    if sys.platform == "win32":
        try:
            subprocess.run(
                ["taskkill", "/F", "/T", "/PID", str(proc.pid)],
                capture_output=True,
                timeout=10,
                check=False,
            )
        except OSError:
            proc.kill()
    else:
        try:
            os.killpg(os.getpgid(proc.pid), signal.SIGKILL)
        except OSError:
            proc.kill()


def _win_peak_rss_and_cpu(argv: list[str], cwd: Path, env: dict[str, str], timeout_s: float) -> tuple[int | None, str, str, int, int | None, int | None, bool]:
    t0 = time.perf_counter_ns()
    try:
        res = _bb.execute(argv, cwd, env, timeout_s)
        t1 = time.perf_counter_ns()
        cpu_ms = getattr(res, "cpu_ms", None)
        cpu_ns = int(round(cpu_ms * 1_000_000)) if cpu_ms is not None else None
        peak_rss = getattr(res, "peak_rss_bytes", None)
        return res.returncode, res.stdout, res.stderr, max(0, t1 - t0), cpu_ns, peak_rss, False
    except subprocess.TimeoutExpired as exc:
        t1 = time.perf_counter_ns()
        out = exc.stdout.decode("utf-8", errors="replace") if isinstance(exc.stdout, bytes) else (exc.stdout or "")
        err = exc.stderr.decode("utf-8", errors="replace") if isinstance(exc.stderr, bytes) else (exc.stderr or "")
        return None, out, err, max(0, t1 - t0), None, None, True


def run_process(
    argv: Sequence[str],
    *,
    cwd: Path,
    env: dict[str, str],
    timeout_s: float = 120.0,
    max_output_bytes: int = 2 * 1024 * 1024,
) -> ProcessResult:
    if not argv or not isinstance(argv, (list, tuple)):
        raise ValueError("argv must be a non-empty argument sequence")
    cmd = [str(a) for a in argv]
    if sys.platform == "win32":
        rc, out, err, wall_ns, cpu_ns, peak_rss, timed_out = _win_peak_rss_and_cpu(cmd, cwd, env, timeout_s)
        out_t, t1 = _truncate_text(out, max_output_bytes)
        err_t, t2 = _truncate_text(err, max_output_bytes)
        return ProcessResult(
            argv=tuple(cmd),
            returncode=rc,
            stdout=out_t,
            stderr=err_t,
            wall_ns=wall_ns,
            cpu_ns=cpu_ns,
            peak_rss_bytes=peak_rss,
            timed_out=timed_out,
            truncated=t1 or t2,
        )

    import resource

    r_before = resource.getrusage(resource.RUSAGE_CHILDREN)
    t0 = time.perf_counter_ns()
    proc = subprocess.Popen(
        cmd,
        cwd=str(cwd),
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        encoding="utf-8",
        errors="replace",
        start_new_session=True,
    )
    timed_out = False
    try:
        out, err = proc.communicate(timeout=timeout_s)
    except subprocess.TimeoutExpired:
        timed_out = True
        _kill_process_tree(proc)
        out, err = proc.communicate()
    t1 = time.perf_counter_ns()
    r_after = resource.getrusage(resource.RUSAGE_CHILDREN)
    cpu_s = (r_after.ru_utime - r_before.ru_utime) + (r_after.ru_stime - r_before.ru_stime)
    cpu_ns = max(0, int(round(cpu_s * 1_000_000_000)))
    peak_rss = int(r_after.ru_maxrss * 1024) if r_after.ru_maxrss > 0 else None
    out_t, t1_flag = _truncate_text(out or "", max_output_bytes)
    err_t, t2_flag = _truncate_text(err or "", max_output_bytes)
    return ProcessResult(
        argv=tuple(cmd),
        returncode=None if timed_out else proc.returncode,
        stdout=out_t,
        stderr=err_t,
        wall_ns=max(0, t1 - t0),
        cpu_ns=None if timed_out else cpu_ns,
        peak_rss_bytes=peak_rss,
        timed_out=timed_out,
        truncated=t1_flag or t2_flag,
    )
