"""Test-Perf P08 verification: incremental test compilation, discovery sidecar, unimported modules, bundles."""

from __future__ import annotations

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
BUILD_DIR = Path(os.environ.get("AGNI_BUILD_DIR") or (ROOT / "build-release"))
EXT = ".exe" if os.name == "nt" else ""
AGNI = BUILD_DIR / f"agni{EXT}"


def _write_pkg(root: Path) -> None:
    (root / "src").mkdir(parents=True, exist_ok=True)
    (root / "tests").mkdir(parents=True, exist_ok=True)
    (root / "agni.toml").write_text(
        '[package]\nname = "tp08_pkg"\nversion = "0.1.0"\nentry = "src/main.agni"\n',
        encoding="utf-8",
    )
    (root / "src" / "main.agni").write_text(
        'module main;\n'
        'pub fn add(a: i32, b: i32): i32 { return a + b; }\n'
        'fn main(): i32 { return 0; }\n'
        '@test::tag("fast")\n'
        'test "unit_add" { assert(add(2, 3) == 5); }\n'
        '@test::serial\n'
        'test "unit_serial" { assert(add(1, 1) == 2); }\n',
        encoding="utf-8",
    )
    (root / "tests" / "integ_a.agni").write_text(
        'module integ_a;\n'
        'import tp08_pkg;\n'
        'fn main(): i32 { if (tp08_pkg::add(2, 3) == 5) { return 0; } return 1; }\n',
        encoding="utf-8",
    )
    (root / "tests" / "integ_b.agni").write_text(
        'module integ_b;\n'
        'import tp08_pkg;\n'
        'fn main(): i32 { if (tp08_pkg::add(4, 5) == 9) { return 0; } return 1; }\n',
        encoding="utf-8",
    )


class TestTP08IncrementalTestCompilation(unittest.TestCase):
    def setUp(self):
        if not AGNI.exists():
            self.skipTest(f"{AGNI} not built")
        self.env = dict(os.environ, AGNI_DAEMON="off", AGNI_STD_CACHE="off")

    def _run(self, cwd: Path, *args: str) -> subprocess.CompletedProcess:
        return subprocess.run(
            [str(AGNI), *args],
            cwd=cwd,
            env=self.env,
            capture_output=True,
            text=True,
            timeout=120,
        )

    def test_01_discovery_sidecar_hit_and_invalidation_v21_v22(self):
        with tempfile.TemporaryDirectory(prefix="tp08-inc-") as td:
            pkg = Path(td) / "pkg"
            _write_pkg(pkg)

            # Cold run: discovery sidecar misses, then gets written.
            t1 = pkg / "t1.json"
            r1 = self._run(pkg, "test", "--offline", "--timings", str(t1))
            self.assertEqual(r1.returncode, 0, r1.stdout + r1.stderr)
            d1 = json.loads(t1.read_text(encoding="utf-8"))
            disc1 = [p for p in d1["phases"] if p["name"] == "test_discovery"]
            self.assertEqual(len(disc1), 1)
            self.assertFalse(disc1[0]["cache_hit"])

            # Unchanged second run: discovery sidecar hits while tests still run!
            t2 = pkg / "t2.json"
            r2 = self._run(pkg, "test", "--offline", "--timings", str(t2))
            self.assertEqual(r2.returncode, 0, r2.stdout + r2.stderr)
            d2 = json.loads(t2.read_text(encoding="utf-8"))
            self.assertEqual(d2["unit_count"], 2)
            disc2 = [p for p in d2["phases"] if p["name"] == "test_discovery"]
            self.assertEqual(len(disc2), 1)
            self.assertTrue(disc2[0]["cache_hit"])

            # --no-cache bypasses discovery sidecar.
            t3 = pkg / "t3.json"
            r3 = self._run(pkg, "test", "--offline", "--no-cache", "--timings", str(t3))
            self.assertEqual(r3.returncode, 0, r3.stdout + r3.stderr)
            d3 = json.loads(t3.read_text(encoding="utf-8"))
            disc3 = [p for p in d3["phases"] if p["name"] == "test_discovery"]
            self.assertFalse(disc3[0]["cache_hit"])

            # V22: adding an unimported test module with a failing test must invalidate and fail!
            (pkg / "src" / "hidden_tests.agni").write_text(
                'module hidden_tests;\n'
                'test "unimported_fails" { assert(false); }\n',
                encoding="utf-8",
            )
            t4 = pkg / "t4.json"
            r4 = self._run(pkg, "test", "--offline", "--timings", str(t4))
            self.assertNotEqual(r4.returncode, 0, "unimported failing test must fail")
            self.assertIn("unimported_fails", r4.stdout + r4.stderr)
            d4 = json.loads(t4.read_text(encoding="utf-8"))
            disc4 = [p for p in d4["phases"] if p["name"] == "test_discovery"]
            self.assertFalse(disc4[0]["cache_hit"])

            # V21: fix unimported test and change tag -> reflected cleanly in --list.
            (pkg / "src" / "hidden_tests.agni").write_text(
                'module hidden_tests;\n'
                '@test::tag("extra")\n'
                'test "unimported_ok" { assert(true); }\n',
                encoding="utf-8",
            )
            r5 = self._run(pkg, "test", "--offline", "--list", "--tag", "extra", "--format", "json")
            self.assertEqual(r5.returncode, 0, r5.stdout + r5.stderr)
            listed = json.loads(r5.stdout)
            names = [t["name"] for t in listed["tests"]]
            self.assertEqual(names, ["unimported_ok"])

    def test_02_bundled_vs_separate_test_bins_equivalence_v24(self):
        with tempfile.TemporaryDirectory(prefix="tp08-bins-") as td:
            pkg = Path(td) / "pkg"
            _write_pkg(pkg)
            r_bundled = self._run(pkg, "test", "--offline", "--format", "json")
            self.assertEqual(r_bundled.returncode, 0, r_bundled.stdout + r_bundled.stderr)
            r_sep = self._run(pkg, "test", "--offline", "--separate-test-bins", "--format", "json")
            self.assertEqual(r_sep.returncode, 0, r_sep.stdout + r_sep.stderr)
            j_b = json.loads(r_bundled.stdout)
            j_s = json.loads(r_sep.stdout)
            self.assertEqual(len(j_b.get("tests", [])), len(j_s.get("tests", [])))


if __name__ == "__main__":
    unittest.main()
