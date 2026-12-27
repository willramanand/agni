"""Test-Perf P09 verification: --list, --failed ledger, --affected, --shard, --timings, --watch."""

from __future__ import annotations

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading
import time
import unittest

ROOT = Path(__file__).resolve().parents[1]
BUILD_DIR = Path(os.environ.get("AGNI_BUILD_DIR") or (ROOT / "build-release"))
EXT = ".exe" if os.name == "nt" else ""
AGNI = BUILD_DIR / f"agni{EXT}"


def _write_pkg(root: Path, *, fail_a: bool = False, fail_b: bool = False) -> None:
    (root / "src").mkdir(parents=True, exist_ok=True)
    (root / "tests").mkdir(parents=True, exist_ok=True)
    (root / "agni.toml").write_text(
        '[package]\nname = "tp09_pkg"\nversion = "0.1.0"\nentry = "src/main.agni"\n',
        encoding="utf-8",
    )
    a_expr = "false" if fail_a else "true"
    b_expr = "false" if fail_b else "true"
    (root / "src" / "main.agni").write_text(
        'module main;\n'
        'import std::fs;\n'
        'pub fn val(): i32 { return 7; }\n'
        'fn main(): i32 { return 0; }\n'
        f'test "alpha" {{ assert({a_expr}); }}\n'
        f'test "beta" {{ assert({b_expr}); }}\n'
        'test "sentinel_no_run" {\n'
        '    discard fs::write_file("sentinel.ran", b"ran");\n'
        '    assert(true);\n'
        '}\n',
        encoding="utf-8",
    )
    (root / "tests" / "prog_one.agni").write_text(
        'module prog_one;\nimport tp09_pkg;\nfn main(): i32 { if (tp09_pkg::val() == 7) { return 0; } return 1; }\n',
        encoding="utf-8",
    )
    (root / "tests" / "prog_two.agni").write_text(
        'module prog_two;\nimport tp09_pkg;\nfn main(): i32 { if (tp09_pkg::val() == 7) { return 0; } return 1; }\n',
        encoding="utf-8",
    )


class TestTP09CliAndWatch(unittest.TestCase):
    def setUp(self):
        if not AGNI.exists():
            self.skipTest(f"{AGNI} not built")
        self.env = dict(os.environ, AGNI_DAEMON="off", AGNI_STD_CACHE="off")

    def _run(self, cwd: Path, *args: str, extra_env: dict[str, str] | None = None) -> subprocess.CompletedProcess:
        env = dict(self.env)
        if extra_env:
            env.update(extra_env)
        return subprocess.run(
            [str(AGNI), *args],
            cwd=cwd,
            env=env,
            capture_output=True,
            text=True,
            timeout=120,
        )

    def test_01_list_does_not_execute_sentinel_and_option_validation(self):
        with tempfile.TemporaryDirectory(prefix="tp09-list-") as td:
            pkg = Path(td) / "pkg"
            _write_pkg(pkg)

            res = self._run(pkg, "test", "--offline", "--list", "--format", "json")
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            self.assertFalse((pkg / "sentinel.ran").exists(), "--list must NEVER execute test bodies")
            data = json.loads(res.stdout)
            self.assertEqual(data["schema"], "agni-test-list/1")
            unit_names = [t["name"] for t in data["tests"]]
            self.assertEqual(unit_names, ["alpha", "beta", "sentinel_no_run"])
            prog_stems = [p["stem"] for p in data["programs"]]
            self.assertEqual(prog_stems, ["prog_one", "prog_two"])

            # Invalid combinations must fail cleanly.
            for bad_args in (
                ("test", "--affected", "--failed"),
                ("test", "--list", "--watch"),
                ("test", "--watch", "--shard", "1/2"),
                ("test", "--shard", "0/2"),
                ("test", "--shard", "3/2"),
                ("build", "--list"),
            ):
                bad = self._run(pkg, *bad_args)
                self.assertNotEqual(bad.returncode, 0, f"expected failure for {bad_args}")

    def test_02_sharding_partitions_units_and_programs_disjointly(self):
        with tempfile.TemporaryDirectory(prefix="tp09-shard-") as td:
            pkg = Path(td) / "pkg"
            _write_pkg(pkg)

            s1 = json.loads(self._run(pkg, "test", "--offline", "--list", "--shard", "1/2", "--format", "json").stdout)
            s2 = json.loads(self._run(pkg, "test", "--offline", "--list", "--shard", "2/2", "--format", "json").stdout)
            u1 = {t["id"] for t in s1["tests"]}
            u2 = {t["id"] for t in s2["tests"]}
            p1 = {p["id"] for p in s1["programs"]}
            p2 = {p["id"] for p in s2["programs"]}
            self.assertEqual(u1 & u2, set())
            self.assertEqual(len(u1 | u2), 3)
            self.assertEqual(p1 & p2, set())
            self.assertEqual(len(p1 | p2), 2)

    def test_03_failed_ledger_retains_filtered_unresolved_failures_v20(self):
        with tempfile.TemporaryDirectory(prefix="tp09-failed-") as td:
            pkg = Path(td) / "pkg"
            _write_pkg(pkg, fail_a=True, fail_b=True)

            # Both alpha and beta fail -> recorded in .agni/test-failures.v1.
            r1 = self._run(pkg, "test", "--offline")
            self.assertNotEqual(r1.returncode, 0)
            self.assertTrue((pkg / ".agni" / "test-failures.v1").is_file())

            # Fix alpha only and run filtered `agni test alpha`; beta is filtered out,
            # so beta MUST remain in the failure ledger (V20)!
            _write_pkg(pkg, fail_a=False, fail_b=True)
            r2 = self._run(pkg, "test", "--offline", "alpha")
            self.assertEqual(r2.returncode, 0, r2.stdout + r2.stderr)

            # Now --failed must still select and fail beta (and NOT rerun alpha).
            r3 = self._run(pkg, "test", "--offline", "--failed")
            self.assertNotEqual(r3.returncode, 0, "--failed must retain filtered unresolved failure beta")
            self.assertIn("beta", r3.stdout + r3.stderr)
            self.assertNotIn("main::alpha", r3.stdout)

            # Fix beta -> --failed runs beta, passes, and clears ledger.
            _write_pkg(pkg, fail_a=False, fail_b=False)
            r4 = self._run(pkg, "test", "--offline", "--failed")
            self.assertEqual(r4.returncode, 0, r4.stdout + r4.stderr)

            # Subsequent --failed reports empty failure list cleanly.
            r5 = self._run(pkg, "test", "--offline", "--failed")
            self.assertEqual(r5.returncode, 0, r5.stdout + r5.stderr)
            self.assertIn("no previously failed tests", r5.stdout)

    def test_04_affected_timings_profile_and_watch_v27(self):
        with tempfile.TemporaryDirectory(prefix="tp09-watch-") as td:
            pkg = Path(td) / "pkg"
            _write_pkg(pkg)

            # Full green run establishes baseline + writes atomic timings with --profile-tests.
            timings = pkg / "reports" / "timings.json"
            r_full = self._run(pkg, "test", "--offline", "--timings", str(timings), "--profile-tests")
            self.assertEqual(r_full.returncode, 0, r_full.stdout + r_full.stderr)
            t_data = json.loads(timings.read_text(encoding="utf-8"))
            self.assertEqual(t_data["schema"], "agni-test-timings/1")
            self.assertEqual(t_data["unit_count"], 3)
            self.assertEqual(t_data["program_count"], 2)
            self.assertEqual(len(t_data["unit_cases"]), 3)
            self.assertEqual(len(t_data["program_cases"]), 2)

            # Edit only tests/prog_one.agni -> --affected selects ONLY prog_one!
            (pkg / "tests" / "prog_one.agni").write_text(
                'module prog_one;\nimport tp09_pkg;\nfn main(): i32 { if (tp09_pkg::val() == 7) { return 0; } return 2; }\n',
                encoding="utf-8",
            )
            r_aff = self._run(pkg, "test", "--offline", "--affected", "--list", "--format", "json")
            self.assertEqual(r_aff.returncode, 0, r_aff.stdout + r_aff.stderr)
            aff_data = json.loads(r_aff.stdout)
            self.assertEqual(aff_data["selection_reason"], "affected_integration_only")
            self.assertEqual([p["stem"] for p in aff_data["programs"]], ["prog_one"])
            self.assertEqual(aff_data["tests"], [])

            # Watch mode: run 2 cycles while triggering a real edit after gen 1 (V27).
            def mutate_later():
                time.sleep(2.5)
                (pkg / "tests" / "prog_two.agni").write_text(
                    'module prog_two;\nimport tp09_pkg;\nfn main(): i32 { if (tp09_pkg::val() == 7) { return 0; } return 3; }\n',
                    encoding="utf-8",
                )

            t = threading.Thread(target=mutate_later, daemon=True)
            t.start()
            r_watch = self._run(
                pkg, "test", "--offline", "--watch", "prog_two",
                extra_env={"AGNI_WATCH_MAX_CYCLES": "2"},
            )
            t.join(timeout=10)
            self.assertEqual(r_watch.returncode, 0, r_watch.stdout + r_watch.stderr)
            self.assertIn("[watch gen=1]", r_watch.stderr)
            self.assertIn("[watch gen=2]", r_watch.stderr)


if __name__ == "__main__":
    unittest.main()
