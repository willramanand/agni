"""Host manifest capture, pinned toolchain identity, and allowlisted environments."""

from __future__ import annotations

import datetime
import hashlib
import os
from pathlib import Path
import platform
import subprocess
import sys
from typing import Any

from . import SCHEMA_MANIFEST

CLOCK_DEFINITIONS: dict[str, dict[str, str]] = {
    "cli-check": {
        "start": "Immediately before process launch",
        "finish": "Exit after complete diagnostics",
    },
    "resident-check": {
        "start": "Immediately before client request including transport",
        "finish": "Response fully consumed (client startup separately reported)",
    },
    "save-to-diagnostic": {
        "start": "File save completed",
        "finish": "Correct version of first diagnostic received, including debounce",
    },
    "edit-to-executable": {
        "start": "Immediately before build launch after edit",
        "finish": "Executable and required runtime artifacts ready, process exited successfully",
    },
    "save-to-visible-change": {
        "start": "Edit durably recorded",
        "finish": "Running fixture acknowledges new behavior token",
    },
    "test-first-relevant": {
        "start": "Test command launch after edit",
        "finish": "First relevant completed test",
    },
    "test-first-failure": {
        "start": "Test command launch after edit",
        "finish": "First induced failure",
    },
    "test-selected-complete": {
        "start": "Test command launch after edit",
        "finish": "Whole selected scope complete",
    },
    "kernel-runtime": {
        "start": "Completed input preparation and warm-up",
        "finish": "Final observable output consumed (setup separately reported)",
    },
}

DEFAULT_ENV_ALLOWLIST: frozenset[str] = frozenset(
    {
        "PATH",
        "PATHEXT",
        "SYSTEMROOT",
        "WINDIR",
        "COMSPEC",
        "TEMP",
        "TMP",
        "HOME",
        "USERPROFILE",
        "LOCALAPPDATA",
        "APPDATA",
        "INCLUDE",
        "LIB",
        "LIBPATH",
        "VCToolsInstallDir",
        "WindowsSdkDir",
        "WindowsSDKVersion",
        "UCRTVersion",
        "CARGO_HOME",
        "RUSTUP_HOME",
        "LANG",
        "LC_ALL",
    }
)


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def sha256_tree(root: Path, *, exclude_dirs: frozenset[str] = frozenset({".agni", ".git", "target", "build", "__pycache__"})) -> str:
    h = hashlib.sha256()
    if not root.exists():
        return ""
    for p in sorted(root.rglob("*")):
        if not p.is_file():
            continue
        rel = p.relative_to(root)
        if any(part in exclude_dirs for part in rel.parts):
            continue
        rel_b = rel.as_posix().encode("utf-8")
        data = p.read_bytes()
        h.update(len(rel_b).to_bytes(8, "big"))
        h.update(rel_b)
        h.update(len(data).to_bytes(8, "big"))
        h.update(data)
    return h.hexdigest()


def build_allowlisted_env(
    extra: dict[str, str] | None = None,
    allowlist: frozenset[str] = DEFAULT_ENV_ALLOWLIST,
) -> dict[str, str]:
    upper_allow = {k.upper() for k in allowlist}
    env: dict[str, str] = {}
    for k, v in os.environ.items():
        if k.upper() in upper_allow:
            env[k] = v
    if extra:
        for k, v in extra.items():
            env[k] = v
    return env


def _git_head(repo_root: Path) -> str:
    try:
        res = subprocess.run(
            ["git", "rev-parse", "HEAD"],
            cwd=str(repo_root),
            capture_output=True,
            text=True,
            timeout=10,
            check=False,
        )
        if res.returncode == 0:
            return res.stdout.strip()
    except OSError:
        pass
    return "unknown"


def _git_dirty(repo_root: Path) -> bool | None:
    try:
        res = subprocess.run(
            ["git", "status", "--porcelain"],
            cwd=str(repo_root),
            capture_output=True,
            text=True,
            timeout=10,
            check=False,
        )
        if res.returncode == 0:
            return bool(res.stdout.strip())
    except OSError:
        pass
    return None


def _memory_bytes() -> int | None:
    if sys.platform == "win32":
        try:
            import ctypes

            class MEMORYSTATUSEX(ctypes.Structure):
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

            stat = MEMORYSTATUSEX()
            stat.dwLength = ctypes.sizeof(MEMORYSTATUSEX)
            if ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(stat)):
                return int(stat.ullTotalPhys)
        except Exception:
            return None
    try:
        pages = os.sysconf("SC_PHYS_PAGES")
        page_size = os.sysconf("SC_PAGE_SIZE")
        if pages > 0 and page_size > 0:
            return int(pages * page_size)
    except (AttributeError, ValueError, OSError):
        pass
    return None


def capture_host_manifest(
    repo_root: Path,
    *,
    run_id: str,
    tools: dict[str, dict[str, Any]],
    fixtures: dict[str, dict[str, Any]],
    settings: dict[str, Any],
) -> dict[str, Any]:
    return {
        "schema": SCHEMA_MANIFEST,
        "run_id": run_id,
        "created_utc": datetime.datetime.now(datetime.timezone.utc).isoformat(),
        "repo_commit": _git_head(repo_root),
        "repo_dirty": _git_dirty(repo_root),
        "host": {
            "os": sys.platform,
            "platform": platform.platform(),
            "machine": platform.machine(),
            "processor": platform.processor(),
            "logical_cpus": os.cpu_count(),
            "memory_bytes": _memory_bytes(),
            "python": platform.python_version(),
            "wsl": "microsoft" in platform.release().lower(),
        },
        "clocks": CLOCK_DEFINITIONS,
        "tools": tools,
        "fixtures": fixtures,
        "settings": settings,
    }
