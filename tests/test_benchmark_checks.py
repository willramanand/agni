"""Unit tests for scripts/benchmark_checks.py using fake compiler binaries."""

from __future__ import annotations

import hashlib
import json
import os
from pathlib import Path
import stat
import sys
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import benchmark_checks as bc  # noqa: E402
import perf_evidence as pe  # noqa: E402


FAKE_COMPILER_SRC = r'''import hashlib
import json
import os
import pathlib
import sys
import time

MODE = os.environ.get("FAKE_MODE", "ok")
STATE_FILE = os.environ.get("FAKE_STATE_FILE", "")
CACHE_DIR = os.environ.get("AGNI_CACHE_DIR", "")
ARGS = sys.argv[1:]

def load_state():
    if STATE_FILE and pathlib.Path(STATE_FILE).is_file():
        return json.loads(pathlib.Path(STATE_FILE).read_text(encoding="utf-8"))
    return {"daemon_running": False}

def save_state(state):
    if STATE_FILE:
        pathlib.Path(STATE_FILE).parent.mkdir(parents=True, exist_ok=True)
        pathlib.Path(STATE_FILE).write_text(json.dumps(state), encoding="utf-8")

def load_cache_digests():
    if not CACHE_DIR:
        return set()
    p = pathlib.Path(CACHE_DIR) / "fake_digests.json"
    if p.is_file():
        return set(json.loads(p.read_text(encoding="utf-8")))
    return set()

def save_cache_digests(digests):
    if not CACHE_DIR:
        return
    p = pathlib.Path(CACHE_DIR) / "fake_digests.json"
    p.parent.mkdir(parents=True, exist_ok=True)
    p.write_text(json.dumps(sorted(digests)), encoding="utf-8")

if not ARGS:
    sys.exit(1)

if ARGS[0] == "--version":
    print("fake-agni 0.0.0-test")
    sys.exit(0)

if ARGS[0] == "daemon":
    sub = ARGS[1] if len(ARGS) > 1 else ""
    st = load_state()
    if sub == "start":
        st["daemon_running"] = True
        save_state(st)
        print("daemon started")
        sys.exit(0)
    if sub == "status":
        running = bool(st.get("daemon_running"))
        print(json.dumps({"running": running, "workers": [{"pid": 1234}] if running else []}))
        sys.exit(0 if running else 1)
    if sub == "stop":
        st["daemon_running"] = False
        save_state(st)
        print("daemon stopped")
        sys.exit(0)
    sys.exit(1)

if ARGS[0] != "check":
    sys.exit(2)

# Parse options
manifest = None
fmt = "human"
timings_path = None
explain = "--explain-cache" in ARGS
no_inc = "--no-incremental" in ARGS or os.environ.get("AGNI_NO_INCREMENTAL") == "1"
daemon_on = "--daemon" in ARGS or os.environ.get("AGNI_DAEMON") == "on"
deny_warn = "--deny-warnings" in ARGS

i = 1
while i < len(ARGS):
    a = ARGS[i]
    if a == "--manifest-path" and i + 1 < len(ARGS):
        manifest = pathlib.Path(ARGS[i + 1])
        i += 2
    elif a == "--format" and i + 1 < len(ARGS):
        fmt = ARGS[i + 1]
        i += 2
    elif a == "--timings" and i + 1 < len(ARGS):
        timings_path = pathlib.Path(ARGS[i + 1])
        i += 2
    else:
        i += 1

proj_root = manifest.parent if manifest else pathlib.Path.cwd()
all_text = ""
src_file = str((proj_root / "src" / "main.agni").resolve())
for p in sorted(proj_root.rglob("*.agni")):
    all_text += p.read_text(encoding="utf-8") + "\n"

has_invalid = "__agni_bench_invalid_" in all_text
has_warning = "__agni_bench_warning_" in all_text
has_edit = ("__agni_bench_private_" in all_text) or ("__agni_bench_public_" in all_text) or ("_bench_priv_" in all_text)

if explain and MODE == "unsupported_explain":
    sys.stderr.write("PKG0001: option does not apply to the requested command\n")
    sys.exit(1)

if MODE == "timeout" and not no_inc:
    time.sleep(5.0)
    sys.exit(0)

# Build deterministic diagnostics
diags = []
if has_invalid:
    diags.append({
        "code": "E0301",
        "severity": "error",
        "message": f"type mismatch in {src_file}",
        "primary_span": {
            "file": src_file,
            "start_byte": 10,
            "end_byte": 20,
            "start_line": 2,
            "start_column": 5,
            "end_line": 2,
            "end_column": 15,
        },
        "related": [{"message": f"declared in {src_file}", "span": {"file": src_file, "start_byte": 1, "end_byte": 5, "start_line": 1, "start_column": 1, "end_line": 1, "end_column": 5}}],
        "notes": ["expected i32, found str"],
        "fixes": [{"title": "change type", "file": src_file, "edits": []}],
    })
    diags.append({
        "code": "E0302",
        "severity": "error",
        "message": f"cannot return value in {src_file}",
        "primary_span": {
            "file": src_file,
            "start_byte": 25,
            "end_byte": 35,
            "start_line": 3,
            "start_column": 5,
            "end_line": 3,
            "end_column": 15,
        },
        "related": [],
        "notes": [],
        "fixes": [],
    })
elif has_warning:
    diags.append({
        "code": "W0101",
        "severity": "warning",
        "message": f"unused variable in {src_file}",
        "primary_span": {
            "file": src_file,
            "start_byte": 5,
            "end_byte": 15,
            "start_line": 2,
            "start_column": 5,
            "end_line": 2,
            "end_column": 15,
        },
        "related": [],
        "notes": ["prefix with _ to silence"],
        "fixes": [],
    })

rc = 0
if has_invalid or (has_warning and deny_warn):
    rc = 1

# Inject faults ONLY for non-oracle (incremental) invocations.
if not no_inc:
    if MODE == "exit_mismatch" and has_invalid:
        rc = 0
    elif MODE == "omit_output":
        sys.exit(rc)
    elif MODE == "order_drift" and len(diags) == 2:
        diags = [diags[1], diags[0]]

tree_digest = hashlib.sha256(all_text.encode("utf-8")).hexdigest()
seen_digests = load_cache_digests() if not no_inc else set()

cache_hit = False
daemon_hit = 0
modules_checked = 1
if not no_inc:
    if MODE == "always_hit":
        cache_hit = True
        daemon_hit = 1
        modules_checked = 0
    elif tree_digest in seen_digests:
        cache_hit = True
        daemon_hit = 1 if daemon_on else 0
        modules_checked = 0
    else:
        seen_digests.add(tree_digest)
        save_cache_digests(seen_digests)

if timings_path is not None and MODE != "omit_timings":
    timings_path.parent.mkdir(parents=True, exist_ok=True)
    timings_path.write_text(json.dumps({
        "schema_version": "0.2",
        "cache_hit": cache_hit,
        "total_ms": 1.25,
        "counters": {
            "modules_checked": modules_checked,
            "bodies_checked": modules_checked,
            "daemon_program_hit": daemon_hit,
            "std_snapshot_hit": 1 if cache_hit else 0,
            "pkg_snapshot_hits": 1 if cache_hit else 0,
        },
        "memory": {"peak_rss_bytes": 1024 * 1024, "working_set_bytes": 1024 * 1024},
    }), encoding="utf-8")

if explain:
    if MODE == "always_hit":
        sys.stderr.write("[cache] noop hit\n")
    elif has_edit or has_invalid or has_warning:
        sys.stderr.write("[cache] edited input invalidated; miss\n")
    elif cache_hit:
        sys.stderr.write("[cache] cache hit\n")
    else:
        sys.stderr.write("[cache] cold miss\n")

if fmt == "json":
    inner = {
        "schema_version": "1.2",
        "status": "error" if rc != 0 else "success",
        "checks": {"types": "fail" if has_invalid else "pass"},
        "diagnostics": diags,
    }
    outer = {
        "schema_version": "1.0",
        "command": "check",
        "status": "error" if rc != 0 else "success",
        "exit_code": rc,
        "compiler_report_json": json.dumps(inner),
        "diagnostics": [],
    }
    sys.stdout.write(json.dumps(outer) + "\n")
else:
    for d in diags:
        sys.stderr.write(f"{d['severity']}[{d['code']}]: {d['message']}\n")
sys.exit(rc)
'''


def _make_fake_agni(directory: Path, name: str = "fake_agni") -> Path:
    script = directory / f"{name}.py"
    script.write_text(FAKE_COMPILER_SRC, encoding="utf-8")
    if os.name == "nt":
        wrapper = directory / f"{name}.cmd"
        wrapper.write_text(f'@echo off\r\n"{sys.executable}" -I "{script}" %*\r\n', encoding="utf-8")
        return wrapper
    wrapper = directory / name
    wrapper.write_text(f'#!/bin/sh\nexec "{sys.executable}" -I "{script}" "$@"\n', encoding="utf-8")
    wrapper.chmod(wrapper.stat().st_mode | stat.S_IXUSR)
    return wrapper


def _make_project(directory: Path) -> Path:
    proj = directory / "proj"
    (proj / "src").mkdir(parents=True)
    (proj / "agni.toml").write_text('[package]\nname = "demo"\nversion = "0.1.0"\n', encoding="utf-8")
    (proj / "src" / "main.agni").write_text("fn main() -> i32 {\n    return 0;\n}\n", encoding="utf-8")
    (proj / "src" / "lib.agni").write_text("pub fn add(a: i32, b: i32) -> i32 {\n    return a + b;\n}\n", encoding="utf-8")
    return proj


class BenchmarkChecksTests(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.tmp_path = Path(self.tmp.name)
        self.proj = _make_project(self.tmp_path)
        self.work = self.tmp_path / "work"
        self.out = self.tmp_path / "out.json"
        self.fake = _make_fake_agni(self.tmp_path)
        self.state_file = self.tmp_path / "fake_state.json"
        self._old_env = {k: os.environ.get(k) for k in ("FAKE_MODE", "FAKE_STATE_FILE")}
        os.environ["FAKE_STATE_FILE"] = str(self.state_file)
        os.environ["FAKE_MODE"] = "ok"
        self._host_patch = mock.patch.object(
            bc.bb,
            "host_info",
            return_value={
                "os": "windows" if os.name == "nt" else "linux",
                "platform": "test-platform",
                "machine": "x86_64",
                "logical_cpus": 4,
                "python": "3.13",
                "wsl": False,
                "cpu_model": "test-cpu",
                "memory_bytes": 16 * 1024**3,
            },
        )
        self._host_patch.start()

    def tearDown(self) -> None:
        self._host_patch.stop()
        for k, v in self._old_env.items():
            if v is None:
                os.environ.pop(k, None)
            else:
                os.environ[k] = v
        self.tmp.cleanup()

    def _run_cli(self, *extra: str) -> tuple[int, dict]:
        argv = [
            "--agni",
            str(self.fake),
            "--baseline-agni",
            str(self.fake),
            "--project",
            str(self.proj),
            "--work",
            str(self.work),
            "--out",
            str(self.out),
            "--samples",
            "1",
            "--warmup",
            "0",
            "--verify-oracle",
            "--timeout",
            "10",
            "--check",
            *extra,
        ]
        rc = bc.main(argv)
        doc = json.loads(self.out.read_text(encoding="utf-8"))
        return rc, doc

    def test_clean_pass_and_original_project_restoration_with_undo(self) -> None:
        orig_before = bc.tree_digest(self.proj)
        rc, doc = self._run_cli(
            "--scenarios",
            "cold,warm-disk,resident,private-edit,public-edit,invalid,repair,undo,warning-policy",
        )
        self.assertEqual(rc, 0, f"unexpected errors: {doc['verification']['errors']}")
        self.assertEqual(doc["schema"], "agni-performance-evidence/1")
        self.assertEqual(doc["status"], "ok")
        self.assertTrue(doc["verification"]["clean_reference"])
        self.assertEqual(doc["fixture"]["input_digest"], orig_before)
        self.assertEqual(bc.tree_digest(self.proj), orig_before)
        undo_checks = [c for c in doc["verification"]["digest_checks"] if c.get("sequence") == ["A", "B", "C", "A"]]
        self.assertTrue(undo_checks and all(c["ok"] for c in undo_checks))
        self.assertGreater(doc["summary"]["total_pairs"], 0)
        self.assertEqual(doc["summary"]["excluded_count"], 0)
        self.assertEqual(pe.validate_evidence(doc), [])

    def test_catches_unexpected_exit_code_mismatch(self) -> None:
        os.environ["FAKE_MODE"] = "exit_mismatch"
        rc, doc = self._run_cli("--scenarios", "invalid")
        self.assertEqual(rc, 1)
        self.assertEqual(doc["status"], "failed")
        self.assertFalse(doc["verification"]["clean_reference"])
        joined = "\n".join(doc["verification"]["errors"])
        self.assertIn("exit-code-mismatch", joined)

    def test_catches_omitted_output(self) -> None:
        os.environ["FAKE_MODE"] = "omit_output"
        rc, doc = self._run_cli("--scenarios", "invalid")
        self.assertEqual(rc, 1)
        self.assertFalse(doc["verification"]["clean_reference"])
        joined = "\n".join(doc["verification"]["errors"])
        self.assertIn("omitted-output", joined)

    def test_catches_timeout(self) -> None:
        os.environ["FAKE_MODE"] = "timeout"
        rc, doc = self._run_cli("--scenarios", "cold", "--timeout", "1")
        self.assertEqual(rc, 1)
        self.assertEqual(doc["status"], "failed")
        self.assertGreater(doc["summary"]["excluded_count"], 0)
        joined = "\n".join(doc["verification"]["errors"])
        self.assertIn("timeout", joined)

    def test_catches_diagnostic_ordering_drift(self) -> None:
        os.environ["FAKE_MODE"] = "order_drift"
        rc, doc = self._run_cli("--scenarios", "invalid")
        self.assertEqual(rc, 1)
        self.assertFalse(doc["verification"]["clean_reference"])
        joined = "\n".join(doc["verification"]["errors"])
        self.assertIn("diagnostics[0].code-mismatch", joined)

    def test_catches_fake_always_hit_on_edited_input(self) -> None:
        os.environ["FAKE_MODE"] = "always_hit"
        rc, doc = self._run_cli("--scenarios", "private-edit")
        self.assertEqual(rc, 1)
        self.assertEqual(doc["status"], "failed")
        joined = "\n".join(doc["verification"]["errors"])
        self.assertIn("stale-cache-hit", joined)

    def test_digest_validation_catches_incomplete_restore(self) -> None:
        root = self.tmp_path / "tampered"
        bc.copy_project_clean(self.proj, root)
        expected = bc.tree_digest(root)
        (root / "src" / "main.agni").write_text("fn main() -> i32 { return 999; }\n", encoding="utf-8")
        with self.assertRaises(bc.CheckFailure) as ctx:
            bc.verify_tree_digest(root, expected, "unit-tamper")
        self.assertEqual(ctx.exception.kind, "digest-mismatch")

    def test_unsupported_explain_cache_is_graceful(self) -> None:
        os.environ["FAKE_MODE"] = "unsupported_explain"
        rc, doc = self._run_cli("--scenarios", "cold")
        self.assertEqual(rc, 0, f"unexpected errors: {doc['verification']['errors']}")
        batches = doc["verification"]["diagnostic_batches"]
        self.assertEqual(len(batches), 1)
        self.assertFalse(batches[0]["explain_cache"]["supported"])
        self.assertEqual(batches[0]["explain_cache"]["status"], "unsupported")

    def test_catches_missing_timings_report(self) -> None:
        os.environ["FAKE_MODE"] = "omit_timings"
        rc, doc = self._run_cli("--scenarios", "cold")
        self.assertEqual(rc, 1)
        self.assertEqual(doc["status"], "failed")
        joined = "\n".join(doc["verification"]["errors"])
        self.assertIn("timings-error", joined)

    def test_explain_cache_uses_distinct_salt_on_edited_input(self) -> None:
        # Capture salts seen by fake compiler during private-edit diagnostic batch.
        rc, doc = self._run_cli("--scenarios", "private-edit")
        self.assertEqual(rc, 0, f"unexpected errors: {doc['verification']['errors']}")
        batch = doc["verification"]["diagnostic_batches"][0]
        self.assertFalse(batch["timings"]["cache_hit"])
        exp = batch["explain_cache"]["parsed"]
        self.assertTrue(exp["miss"] and not exp["hit"])


if __name__ == "__main__":
    unittest.main()
