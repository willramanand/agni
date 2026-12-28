"""Shared test harness utilities for Agni Python integration suites.

Replaces duplicated compiler discovery, subprocess execution, JSON check, and
build-and-run helpers across integration tests.
"""

from __future__ import annotations

import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest
from typing import Any

ROOT = Path(__file__).resolve().parents[2]
TESTS_DIR = ROOT / "tests"
if str(TESTS_DIR) not in sys.path:
    sys.path.insert(0, str(TESTS_DIR))
import ctest_shard  # noqa: E402
EXE = ".exe" if os.name == "nt" else ""


def _export_compiler_env(p: Path, *, overwrite: bool = False) -> Path:
    resolved = p.resolve()
    pairs = (
        ("AGNI_BIN", str(resolved)),
        ("AGNI_CLI", str(resolved)),
        ("AGNI_EXE", str(resolved)),
        ("AGNI", str(resolved)),
        ("AGNI_BUILD_DIR", str(resolved.parent)),
    )
    for k, v in pairs:
        if overwrite:
            os.environ[k] = v
        else:
            os.environ.setdefault(k, v)
    return resolved


def find_compiler(explicit: str | Path | None = None) -> Path:
    if explicit:
        p = Path(explicit).resolve()
        if p.is_file():
            return _export_compiler_env(p, overwrite=True)
    for env_key in ("AGNI_CLI", "AGNI_BIN"):
        val = os.environ.get(env_key)
        if val and Path(val).is_file():
            return _export_compiler_env(Path(val))
    build_dir = os.environ.get("AGNI_BUILD_DIR")
    if build_dir:
        cand = Path(build_dir) / f"agni{EXE}"
        if cand.is_file():
            return _export_compiler_env(cand)
    for d in ("build-release", "build", "build-debug"):
        cand = ROOT / d / f"agni{EXE}"
        if cand.is_file():
            return _export_compiler_env(cand)
    return (ROOT / "build-release" / f"agni{EXE}").resolve()


def find_worker(compiler: Path) -> Path | None:
    cand = compiler.parent / f"agni-test-worker{EXE}"
    return cand if cand.is_file() else None


class AgniTestCase(unittest.TestCase):
    compiler: Path = find_compiler()

    def setUp(self) -> None:
        self._tmp_ctx = tempfile.TemporaryDirectory(prefix="agni-suite-")
        self.addCleanup(self._tmp_ctx.cleanup)
        self.tmp = Path(self._tmp_ctx.name)
        self.cache = self.tmp / "cache"
        self.env = dict(
            os.environ,
            AGNI_DAEMON="off",
            AGNI_STD_CACHE=str(self.tmp / "std-cache"),
            AGNI_COLOR="never",
            AGNI_DIAGNOSTIC_STYLE="plain",
        )
        self.env.pop("AGNI_INTERNAL_SINK_CHECK", None)
        self.env.pop("AGNI_INTERNAL_BORROW_SMALL", None)

    def write(self, rel: str, content: str) -> Path:
        p = self.tmp / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(content, encoding="utf-8")
        return p

    def run_agni(
        self,
        args: list[str | Path],
        *,
        cwd: Path | None = None,
        extra_env: dict[str, str] | None = None,
        timeout: int = 120,
    ) -> subprocess.CompletedProcess[str]:
        env = dict(self.env)
        if extra_env:
            env.update(extra_env)
        return subprocess.run(
            [str(self.compiler), *(str(a) for a in args)],
            cwd=str(cwd or self.tmp),
            env=env,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=timeout,
        )

    def check_json(
        self,
        src: Path,
        *extra: str,
        extra_env: dict[str, str] | None = None,
    ) -> tuple[subprocess.CompletedProcess[str], dict[str, Any]]:
        res = self.run_agni(
            ["check", str(src), "--no-daemon", "--cache-root", str(self.cache), "--format", "json", "--diagnostics-version", "1.2", *extra],
            extra_env=extra_env,
        )
        data = json.loads(res.stdout) if res.stdout.strip().startswith("{") else {}
        return res, data

    def build_and_run(
        self,
        src: Path,
        *extra: str,
        expect_exit: int = 0,
        extra_env: dict[str, str] | None = None,
    ) -> subprocess.CompletedProcess[str]:
        exe = self.tmp / f"{src.stem}{EXE}"
        build = self.run_agni(
            ["build", str(src), "--no-daemon", "--cache-root", str(self.cache), "-o", str(exe), *extra],
            extra_env=extra_env,
            timeout=180,
        )
        self.assertEqual(build.returncode, 0, f"build failed:\n{build.stdout}\n{build.stderr}")
        env = dict(self.env)
        if extra_env:
            env.update(extra_env)
        run = subprocess.run(
            [str(exe)],
            cwd=str(self.tmp),
            env=env,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=60,
        )
        self.assertEqual(run.returncode, expect_exit, f"exit {run.returncode} != {expect_exit}\n{run.stdout}\n{run.stderr}")
        return run


def run_suite_main(module_name: str = "__main__", argv: list[str] | None = None) -> None:
    args = list(sys.argv[1:] if argv is None else argv)
    if args and not args[0].startswith("-") and Path(args[0]).is_file():
        AgniTestCase.compiler = Path(args.pop(0)).resolve()
    if args and not args[0].startswith("-") and (
        not (args[0].startswith("Test") or "." in args[0])
    ):
        work = Path(args.pop(0))
        work.mkdir(parents=True, exist_ok=True)
    if os.environ.get("AGNI_TEST_SHARD") and not args:
        mod = sys.modules[module_name]
        suite = unittest.defaultTestLoader.loadTestsFromModule(mod)
        all_names: list[str] = []
        for group in suite:
            for case in group:
                cls_name = case.__class__.__name__
                all_names.append(f"{cls_name}.{case._testMethodName}")
        all_names.sort()
        selected = ctest_shard.select(all_names, os.environ["AGNI_TEST_SHARD"])
        if not selected:
            return
        args = selected
    unittest.main(module=module_name, argv=[sys.argv[0], *args])
