"""Test-Perf P05 verification: immutable shared fixtures, safe cloning, and unified resource admission."""

from __future__ import annotations

from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import sys
import tempfile
import threading
import time
import unittest

ROOT = Path(__file__).resolve().parents[1]
SCRIPTS = ROOT / "scripts"
if str(SCRIPTS) not in sys.path:
    sys.path.insert(0, str(SCRIPTS))

from test_perf.admission import JobResources, ResourceAdmission
from test_perf.fixtures import FixtureError, FixtureRecipe, FixtureRegistry


class TestTP05FixturesAndAdmission(unittest.TestCase):
    def test_01_concurrent_single_producer_and_mutable_isolation_v13(self):
        with tempfile.TemporaryDirectory(prefix="tp05-fix-") as td:
            td_path = Path(td)
            reg = FixtureRegistry(td_path / "store")
            recipe = FixtureRecipe(
                name="pkg-seed",
                producer="tp05-test",
                recipe_version="1",
                toolchain_digest="tc-abc123",
                variant="release",
                inputs={"src/main.agni": "deadbeef"},
            )
            build_calls = 0
            lock = threading.Lock()

            def build_fixture(dest: Path) -> None:
                nonlocal build_calls
                with lock:
                    build_calls += 1
                time.sleep(0.05)
                (dest / "src").mkdir(parents=True, exist_ok=True)
                (dest / "src" / "main.agni").write_text("module m;\nfn main(): i32 { return 0; }\n", encoding="utf-8")

            # 8 concurrent consumers must trigger exactly 1 build and 7 hits.
            with ThreadPoolExecutor(max_workers=8) as ex:
                paths = list(ex.map(lambda _: reg.ensure_published(recipe, build_fixture), range(8)))
            self.assertEqual(build_calls, 1)
            self.assertEqual(reg.builds_performed, 1)
            self.assertEqual(reg.hits, 7)
            self.assertEqual(len(set(paths)), 1)

            # Mutable copy isolation: mutating consumer workspace must NOT affect shared fixture.
            ws1 = reg.checkout_mutable_copy(recipe, td_path / "ws1")
            ws2 = reg.checkout_mutable_copy(recipe, td_path / "ws2")
            (ws1 / "src" / "main.agni").write_text("MUTATED\n", encoding="utf-8")
            self.assertIn("return 0", (ws2 / "src" / "main.agni").read_text(encoding="utf-8"))
            self.assertTrue(reg.verify_generation(reg.generation_dir(recipe)))

    def test_02_producer_failure_leaves_no_partial_generation(self):
        with tempfile.TemporaryDirectory(prefix="tp05-fail-") as td:
            reg = FixtureRegistry(Path(td) / "store")
            recipe = FixtureRecipe(
                name="failing-seed",
                producer="tp05-test",
                recipe_version="1",
                toolchain_digest="tc-1",
                variant="dev",
                inputs={"a": "1"},
            )

            def broken_builder(dest: Path) -> None:
                (dest / "partial.txt").write_text("half-built", encoding="utf-8")
                raise RuntimeError("simulated producer crash")

            with self.assertRaises(RuntimeError):
                reg.ensure_published(recipe, broken_builder)

            self.assertFalse(reg.generation_dir(recipe).exists())
            leftovers = list((Path(td) / "store").glob(".staging-*"))
            self.assertEqual(leftovers, [])

    def test_03_unified_admission_cpu_mem_locks_and_serial_fallback_v14(self):
        adm = ResourceAdmission(max_cpu=4, max_memory_mb=1024)
        active_lock_a = 0
        max_lock_a = 0
        mu = threading.Lock()

        def work_locked(idx: int) -> bool:
            nonlocal active_lock_a, max_lock_a
            # Reverse lock order on odd threads; canonical sorting must prevent deadlock.
            locks = ("lock-a", "lock-b") if idx % 2 == 0 else ("lock-b", "lock-a")
            with adm.lease(JobResources(cpu_permits=2, memory_mb=256, exclusive_locks=locks)):
                with mu:
                    active_lock_a += 1
                    max_lock_a = max(max_lock_a, active_lock_a)
                time.sleep(0.01)
                with mu:
                    active_lock_a -= 1
            return True

        with ThreadPoolExecutor(max_workers=6) as ex:
            results = list(ex.map(work_locked, range(8)))
        self.assertTrue(all(results))
        self.assertEqual(max_lock_a, 1)
        self.assertLessEqual(adm.peak_cpu, 4)
        self.assertLessEqual(adm.peak_memory_mb, 1024)

        # Oversized job exceeding steady-state budget must still run via serial fallback.
        with adm.lease(JobResources(cpu_permits=8, memory_mb=2048)) as grant:
            self.assertTrue(grant["serial_fallback"])
        self.assertEqual(adm.serial_fallbacks, 1)


if __name__ == "__main__":
    unittest.main()
