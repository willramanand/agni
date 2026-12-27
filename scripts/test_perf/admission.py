"""Test-Perf P05: Unified CPU, memory, and canonical-ordered exclusive lock admission."""

from __future__ import annotations

from contextlib import contextmanager
from dataclasses import dataclass
import threading
from typing import Iterator


@dataclass(frozen=True)
class JobResources:
    cpu_permits: int = 1
    memory_mb: int = 256
    exclusive_locks: tuple[str, ...] = ()
    run_serial: bool = False


class ResourceAdmission:
    """Single-decision admission for CPU, memory, serial barriers, and exclusive locks.

    - Prevents nested over-subscription by budgeting CPU and memory atomically.
    - Acquires exclusive locks in canonical sorted order to prevent deadlocks.
    - Supports serial fallback for an oversized job that exceeds steady-state permits
      but fits within host capacity when running alone.
    """

    def __init__(self, *, max_cpu: int, max_memory_mb: int) -> None:
        if max_cpu < 1 or max_memory_mb < 1:
            raise ValueError("max_cpu and max_memory_mb must be >= 1")
        self.max_cpu = max_cpu
        self.max_memory_mb = max_memory_mb
        self._cond = threading.Condition()
        self._used_cpu = 0
        self._used_memory_mb = 0
        self._active_jobs = 0
        self._serial_active = False
        self._held_locks: set[str] = set()
        self.peak_cpu = 0
        self.peak_memory_mb = 0
        self.serial_fallbacks = 0

    def _can_admit(self, req: JobResources) -> tuple[bool, bool]:
        if self._serial_active:
            return False, False
        locks_needed = set(req.exclusive_locks)
        if locks_needed & self._held_locks:
            return False, False

        oversized = req.cpu_permits > self.max_cpu or req.memory_mb > self.max_memory_mb
        if req.run_serial or oversized:
            if self._active_jobs == 0:
                return True, oversized
            return False, False

        fits = (
            self._used_cpu + req.cpu_permits <= self.max_cpu
            and self._used_memory_mb + req.memory_mb <= self.max_memory_mb
        )
        return fits, False

    @contextmanager
    def lease(self, req: JobResources) -> Iterator[dict[str, int | bool]]:
        canonical_locks = tuple(sorted(set(req.exclusive_locks)))
        norm_req = JobResources(
            cpu_permits=max(1, req.cpu_permits),
            memory_mb=max(1, req.memory_mb),
            exclusive_locks=canonical_locks,
            run_serial=req.run_serial,
        )
        used_fallback = False
        with self._cond:
            while True:
                ok, fallback = self._can_admit(norm_req)
                if ok:
                    used_fallback = fallback
                    self._active_jobs += 1
                    self._used_cpu += min(norm_req.cpu_permits, self.max_cpu)
                    self._used_memory_mb += norm_req.memory_mb
                    self._held_locks.update(canonical_locks)
                    if norm_req.run_serial or fallback:
                        self._serial_active = True
                    if fallback:
                        self.serial_fallbacks += 1
                    self.peak_cpu = max(self.peak_cpu, self._used_cpu)
                    self.peak_memory_mb = max(self.peak_memory_mb, self._used_memory_mb)
                    break
                self._cond.wait()
        try:
            yield {
                "granted_cpu": min(norm_req.cpu_permits, self.max_cpu),
                "granted_memory_mb": norm_req.memory_mb,
                "serial_fallback": used_fallback,
            }
        finally:
            with self._cond:
                self._active_jobs -= 1
                self._used_cpu -= min(norm_req.cpu_permits, self.max_cpu)
                self._used_memory_mb -= norm_req.memory_mb
                self._held_locks.difference_update(canonical_locks)
                if norm_req.run_serial or used_fallback:
                    self._serial_active = False
                self._cond.notify_all()
