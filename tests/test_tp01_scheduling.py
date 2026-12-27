"""Test-Perf P01 verification: deterministic duration-balanced Linux Fast scheduling."""

from __future__ import annotations

import os
from pathlib import Path
import random
import subprocess
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]
SCRIPTS = ROOT / "scripts"
if str(SCRIPTS) not in sys.path:
    sys.path.insert(0, str(SCRIPTS))

from test_perf.accounting import COMMON_FAST, REQUIRED_CONTROLS, SMOKE_FAST
from test_perf.inventory import CTestEntry, TestIdentity
from test_perf.scheduler import (
    DEFAULT_HISTORY_PATH,
    load_history,
    plan_fast_jobs,
)


def _entry(
    name: str,
    *,
    cost: float | None = None,
    processors: int = 1,
    run_serial: bool = False,
    depends: tuple[str, ...] = (),
    fixtures_setup: tuple[str, ...] = (),
    fixtures_required: tuple[str, ...] = (),
    resource_locks: tuple[str, ...] = (),
) -> CTestEntry:
    return CTestEntry(
        name=name,
        config="Fast",
        command=["echo", name],
        working_dir="",
        cost=cost,
        processors=processors,
        run_serial=run_serial,
        depends=list(depends),
        fixtures_setup=list(fixtures_setup),
        fixtures_required=list(fixtures_required),
        resource_locks=list(resource_locks),
    )


def _base_entries(extra: list[CTestEntry] | None = None) -> list[CTestEntry]:
    required = sorted(COMMON_FAST | SMOKE_FAST | REQUIRED_CONTROLS)
    entries = [_entry(name) for name in required]
    if extra:
        entries.extend(extra)
    return entries


class TestTP01Scheduling(unittest.TestCase):
    def test_01_historical_fast_imbalance_reduction(self):
        history = load_history(DEFAULT_HISTORY_PATH)
        self.assertIsNotNone(history)
        entries = _base_entries(
            [
                _entry(name, run_serial=(name in ("litmus", "borrow-scaling")))
                for name in sorted(history["durations"])
                if name not in (COMMON_FAST | SMOKE_FAST | REQUIRED_CONTROLS)
            ]
        )
        for i in range(200):
            entries.append(_entry(f"unit-fast-{i:03d}", cost=0.25))

        legacy = plan_fast_jobs(entries, num_jobs=2, mode="legacy", history=history, outer_slots=2)
        balanced = plan_fast_jobs(entries, num_jobs=2, mode="balanced", history=history, outer_slots=2)

        self.assertEqual(balanced.mode, "balanced")
        self.assertIsNone(balanced.fallback_reason)
        self.assertLessEqual(balanced.imbalance_ratio, 0.10)
        self.assertLess(balanced.predicted_max_makespan, legacy.predicted_max_makespan)

    def test_02_shuffled_inventories_produce_identical_digest_v04(self):
        history = load_history(DEFAULT_HISTORY_PATH)
        entries = _base_entries(
            [
                _entry("fmt-layout", cost=180.0),
                _entry("fmt-lexer", cost=80.0),
                _entry("fmt-render", cost=80.0),
                _entry("lc4-safety-lint", cost=135.0),
                _entry("as06-package-consumers", cost=120.0),
                _entry("tie-case-a", cost=25.0),
                _entry("tie-case-b", cost=25.0),
                _entry("tie-case-c", cost=25.0),
                _entry("regex+special[name].1", cost=12.0),
                _entry("unicode-\u00e9-case", cost=12.0),
            ]
        )
        ref = plan_fast_jobs(entries, num_jobs=2, mode="balanced", history=history, outer_slots=2)
        rng = random.Random(20261227)
        for _ in range(10):
            shuffled = list(entries)
            rng.shuffle(shuffled)
            plan = plan_fast_jobs(shuffled, num_jobs=2, mode="balanced", history=history, outer_slots=2)
            self.assertEqual(plan.plan_digest, ref.plan_digest)
            self.assertEqual(plan.assignments, ref.assignments)

    def test_03_cross_process_hash_seed_determinism(self):
        code = (
            "import sys; sys.path.insert(0, 'scripts'); "
            "from test_perf.accounting import COMMON_FAST, REQUIRED_CONTROLS, SMOKE_FAST; "
            "from test_perf.inventory import CTestEntry; "
            "from test_perf.scheduler import DEFAULT_HISTORY_PATH, load_history, plan_fast_jobs; "
            "h = load_history(DEFAULT_HISTORY_PATH); "
            "names = sorted(COMMON_FAST | REQUIRED_CONTROLS | SMOKE_FAST | set(h['durations'])); "
            "entries = [CTestEntry(name=n, config='Fast', command=['echo', n], working_dir='') for n in names]; "
            "print(plan_fast_jobs(entries, num_jobs=2, mode='balanced', history=h).plan_digest)"
        )
        digests = set()
        for seed in ("1", "42", "999999"):
            env = dict(os.environ, PYTHONHASHSEED=seed)
            out = subprocess.check_output([sys.executable, "-c", code], cwd=ROOT, env=env, text=True).strip()
            digests.add(out)
        self.assertEqual(len(digests), 1, f"non-deterministic across PYTHONHASHSEED: {digests}")

    def test_04_missing_or_corrupt_history_falls_back_cleanly(self):
        entries = _base_entries([_entry("alpha", cost=10.0), _entry("beta", cost=20.0)])
        plan = plan_fast_jobs(entries, num_jobs=2, mode="balanced", history=None, outer_slots=2)
        self.assertEqual(plan.mode, "legacy")
        self.assertEqual(plan.fallback_reason, "missing_or_corrupt_history")
        self.assertIsNone(load_history(ROOT / "scripts" / "test_perf" / "nonexistent_history.json"))

    def test_05_fixture_dependency_and_pin_constraints_v05(self):
        entries = _base_entries(
            [
                _entry("fix-setup", cost=5.0, fixtures_setup=("db_fix",)),
                _entry("fix-consumer-a", cost=90.0, fixtures_required=("db_fix",)),
                _entry("fix-consumer-b", cost=80.0, depends=("fix-consumer-a",)),
                _entry("pinned-only-j1", cost=120.0),
                _entry("other-heavy", cost=110.0),
            ]
        )
        plan = plan_fast_jobs(
            entries,
            num_jobs=2,
            mode="balanced",
            history={"durations": {}, "post_stages": {}},
            pinned_map={"pinned-only-j1": 1},
            outer_slots=2,
        )
        j0, j1 = set(plan.assignments[0]), set(plan.assignments[1])
        for member in ("fix-setup", "fix-consumer-a", "fix-consumer-b"):
            self.assertEqual(member in j0, "fix-setup" in j0)
            self.assertEqual(member in j1, "fix-setup" in j1)
        self.assertIn("pinned-only-j1", j1)
        self.assertNotIn("pinned-only-j1", j0)

        with self.assertRaises(ValueError):
            plan_fast_jobs(
                entries,
                num_jobs=2,
                mode="balanced",
                history={"durations": {}, "post_stages": {}},
                pinned_map={"fix-setup": 0, "fix-consumer-b": 1},
                outer_slots=2,
            )

    def test_06_more_jobs_than_smoke_cases_replicates_smoke(self):
        entries = _base_entries([_entry(f"t-{i}", cost=10.0 + i) for i in range(6)])
        plan = plan_fast_jobs(entries, num_jobs=4, mode="balanced", history={"durations": {}, "post_stages": {}})
        for j, assigned in enumerate(plan.assignments):
            self.assertTrue(set(assigned) & SMOKE_FAST, f"job {j} missing smoke coverage")
            self.assertTrue(COMMON_FAST.issubset(set(assigned)), f"job {j} missing COMMON")

    def test_07_ci_linux_fast_dry_run_on_build_release(self):
        build_dir = Path(os.environ.get("AGNI_BUILD_DIR") or (ROOT / "build-release"))
        if not (build_dir / "CTestTestfile.cmake").exists():
            self.skipTest("build-release not present")
        for mode in ("balanced", "shadow", "legacy"):
            res = subprocess.run(
                [
                    sys.executable,
                    str(ROOT / "scripts" / "ci_linux_fast.py"),
                    str(build_dir),
                    "0",
                    "--mode",
                    mode,
                    "--dry-run",
                ],
                cwd=ROOT,
                capture_output=True,
                text=True,
                timeout=60,
            )
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            self.assertIn("Fast shard 0:", res.stdout)
            self.assertIn("Fast shard 1:", res.stdout)


if __name__ == "__main__":
    unittest.main()
