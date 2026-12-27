"""Test-Perf P03 verification: in-process CompilerTestSession parity vs CLI and V09/V10 checks."""

from __future__ import annotations

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
SCRIPTS = ROOT / "scripts"
if str(SCRIPTS) not in sys.path:
    sys.path.insert(0, str(SCRIPTS))

from test_perf.worker_pool import WorkerPool, WorkerRequest

BUILD_DIR = Path(os.environ.get("AGNI_BUILD_DIR") or (ROOT / "build-release"))
EXT = ".exe" if os.name == "nt" else ""


class TestTP03InProcessSessions(unittest.TestCase):
    def test_01_cpp_session_isolation_suite_v10(self):
        exe = BUILD_DIR / f"agni-test-session-tests{EXT}"
        if not exe.exists():
            self.skipTest(f"{exe} not built")
        res = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        self.assertIn("CompilerTestSessionTests: OK", res.stdout)

    def test_02_session_vs_cli_differential_parity(self):
        agni = BUILD_DIR / f"agni{EXT}"
        worker = BUILD_DIR / f"agni-test-worker{EXT}"
        if not (agni.exists() and worker.exists()):
            self.skipTest("agni or agni-test-worker not built")

        fixtures = [
            ("valid-arith", b"module m;\npub fn f(a: i32, b: i32): i32 { return a + b; }\n", True),
            ("err-type", b"module m;\nfn f(): i32 { return true; }\n", False),
            ("err-undef", b"module m;\nfn f(): i32 { return missing_ident; }\n", False),
            ("err-parse", b"module m;\nfn f( { }\n", False),
        ]

        with tempfile.TemporaryDirectory(prefix="tp03-diff-") as td, WorkerPool(worker) as pool:
            td_path = Path(td)
            for name, src, expect_ok in fixtures:
                fpath = td_path / f"{name}.agni"
                fpath.write_bytes(src)
                cli = subprocess.run(
                    [str(agni), "check", str(fpath), "--no-daemon", "--format", "json", "--diagnostics-version", "1.2"],
                    cwd=ROOT,
                    capture_output=True,
                    text=True,
                    timeout=60,
                )
                cli_ok = cli.returncode == 0
                cli_data = json.loads(cli.stdout)
                cli_codes = [d["code"] for d in cli_data.get("diagnostics", []) if d["severity"] == "error"]

                obs = pool.run_case(
                    WorkerRequest(
                        request_id=f"diff-{name}",
                        case_id=name,
                        source=src,
                        path=str(fpath),
                        stage="borrow",
                    )
                )
                self.assertTrue(obs.audit_clean)
                self.assertEqual(obs.succeeded, expect_ok, f"{name}: session={obs}")
                self.assertEqual(cli_ok, expect_ok, f"{name}: cli={cli.stdout}")
                sess_codes = [d["code"] for d in obs.diagnostics if d["severity"] == "error"]
                self.assertEqual(sess_codes, cli_codes, f"{name}: diagnostic code drift")

    def test_03_safety_lint_three_target_matrix_inventory_v09(self):
        proc = subprocess.run(
            [sys.executable, str(ROOT / "tests" / "test_lc4_safety_lint.py"), "--list-cases"],
            cwd=ROOT,
            capture_output=True,
            text=True,
            check=True,
        )
        data = json.loads(proc.stdout)
        self.assertEqual(data["targets"], ["windows-x64", "linux-x64", "macos-arm64"])
        std_cases = [c for c in data["cases"] if c["kind"] == "std_target_check"]
        by_file: dict[str, set[str]] = {}
        for c in std_cases:
            by_file.setdefault(c["file"], set()).add(c["target"])
        for rel, tgts in by_file.items():
            self.assertEqual(tgts, {"windows-x64", "linux-x64", "macos-arm64"}, f"missing target for {rel}")


if __name__ == "__main__":
    unittest.main()
