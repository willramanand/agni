"""Benchmarking, host lease, incremental fuzz replay, and performance tooling integration suite."""

from __future__ import annotations

import os
from pathlib import Path
import sys
import tempfile
import unittest

_AGNI_REPO_ROOT = Path(__file__).resolve().parents[2]
_AGNI_TESTS_DIR = _AGNI_REPO_ROOT / "tests"
_AGNI_SCRIPTS_DIR = _AGNI_REPO_ROOT / "scripts"
REPO_ROOT = _AGNI_REPO_ROOT
TESTS_DIR = _AGNI_TESTS_DIR
SCRIPTS_DIR = _AGNI_SCRIPTS_DIR
for _p in (str(_AGNI_TESTS_DIR), str(_AGNI_SCRIPTS_DIR)):
    if _p not in sys.path:
        sys.path.insert(0, _p)

import ctest_shard  # noqa: E402
from support.agni_harness import find_compiler  # noqa: E402

_COMPILER_OVERRIDE: Path | None = None
_WORK_ROOT: Path | None = None
_TEMP_WORK: tempfile.TemporaryDirectory | None = None


def _init_cli_args() -> list[str]:
    global _COMPILER_OVERRIDE, _WORK_ROOT
    args = list(sys.argv[1:])
    if args and not args[0].startswith("-") and Path(args[0]).is_file():
        _COMPILER_OVERRIDE = Path(args.pop(0)).resolve()
    if args and not args[0].startswith("-") and ("/" in args[0] or "\\" in args[0] or ("." not in args[0] and not args[0][:1].isupper())):
        _WORK_ROOT = Path(args.pop(0)).resolve()
        _WORK_ROOT.mkdir(parents=True, exist_ok=True)
    return args


def get_compiler() -> Path:
    return find_compiler(_COMPILER_OVERRIDE)


def get_work_dir() -> Path:
    global _WORK_ROOT, _TEMP_WORK
    if _WORK_ROOT is not None:
        _WORK_ROOT.mkdir(parents=True, exist_ok=True)
        return _WORK_ROOT
    _TEMP_WORK = tempfile.TemporaryDirectory(prefix="agni-integration-")
    _WORK_ROOT = Path(_TEMP_WORK.name).resolve()
    return _WORK_ROOT


_REMAINING_ARGV = _init_cli_args()
AGNI = COMPILER = TOOL = AGNI_BIN = AGNI_EXE = get_compiler()
WORK = WORK_DIR = WORK_ROOT = OUT = get_work_dir()

def _section_bench_units() -> list[tuple[str, type[unittest.TestCase]]]:
    """scripts/benchmark_builds.py units: --update merge, A/B ratios, contention, per-sample flags,
/proc/stat busy %, build-tool process matching, lease keeping (temp lease file), default owner,
T1 flags (--opts-1m, ninja -j, Windows load seen from WSL).
Usage: test_bench_units.py [unittest args]"""
    import contextlib
    import datetime
    import io
    import json
    import os
    from pathlib import Path
    import random
    import sys
    import tempfile
    import threading
    import time
    import types
    import unittest
    from unittest import mock

    ROOT = _AGNI_REPO_ROOT
    sys.path.insert(0, str(ROOT / "scripts"))
    import benchmark_builds as bench  # noqa: E402
    import host_lease  # noqa: E402


    def row(tool, scenario="cold", status="ok", samples=(100.0, 110.0, 120.0), cpu=None, contended=False, size="10k",
            opt="O0", **extra):
        return {"size": size, "opt": opt, "scenario": scenario, "tool": tool, "status": status,
                "samples_ms": list(samples), "cpu_ms": list(cpu) if cpu else [None] * len(samples),
                "median_ms": sorted(samples)[len(samples) // 2] if samples else None, "contended": contended} | extra


    def document(results, ab=(), seed=1, format_version=2, tools=None, harness="h1"):
        return {"settings": {"seed": seed}, "generator": {"format_version": format_version},
                "results": list(results), "ab": list(ab),
                "tools": tools or {r["tool"]: {"version": "1"} for r in results},
                "harness_sha256": harness, "invocation": ["x"], "started_utc": "s", "finished_utc": "f", "load": [],
                "lease_events": []}


    def ab_row(scenario="cold", ratio=1.0):
        return {"size": "10k", "opt": "O0", "scenario": scenario, "a": "agni", "b": "agni-baseline", "pairs": 3,
                "ratio_median": ratio}


    def merged(old, new, **kwargs):
        with contextlib.redirect_stdout(io.StringIO()):
            return bench.merge(old, new, **kwargs)


    class CleanupTests(unittest.TestCase):
        @unittest.skipUnless(os.name == "nt", "Windows keeps an open file from being deleted")
        def test_cold_cleanup_retries_a_locked_output(self):
            with tempfile.TemporaryDirectory() as tmp:
                build = Path(tmp) / "c3-O0"
                exe = build / "out" / "app.exe"
                exe.parent.mkdir(parents=True)
                exe.write_bytes(b"held")
                with exe.open("rb") as held, mock.patch.object(bench.time, "sleep", side_effect=lambda _: held.close()):
                    bench.remove(build)
                self.assertFalse(build.exists())

        def test_link_cleanup_retries_windows_access_denied(self):
            with tempfile.TemporaryDirectory() as tmp:
                exe = Path(tmp) / "app.exe"
                exe.touch()
                error = PermissionError("busy executable")
                error.winerror = 5
                with mock.patch.object(bench, "os", types.SimpleNamespace(name="nt")), \
                        mock.patch.object(bench.time, "sleep"), \
                        mock.patch.object(Path, "unlink", autospec=True, side_effect=[error, None]) as unlink:
                    bench.remove(exe)
                self.assertEqual(unlink.call_args_list, [mock.call(exe), mock.call(exe)])

        def test_cleanup_preserves_permanent_errors(self):
            with tempfile.TemporaryDirectory() as tmp:
                for platform, code, retry in (("nt", 32, True), ("nt", 33, True), ("nt", 87, False), ("posix", 5, False)):
                    error = PermissionError("cannot remove")
                    error.winerror = code
                    with self.subTest(platform=platform, code=code), \
                            mock.patch.object(bench, "os", types.SimpleNamespace(name=platform)), \
                            mock.patch.object(bench.time, "sleep") as sleep, \
                            mock.patch.object(bench.shutil, "rmtree", side_effect=error):
                        with self.assertRaises(PermissionError) as raised:
                            bench.remove(tmp)
                        self.assertIs(raised.exception, error)
                        self.assertEqual(sleep.called, retry)
                        self.assertLessEqual(sum(call.args[0] for call in sleep.call_args_list), 1.0)


    class MergeTests(unittest.TestCase):
        def test_new_rows_replace_old_and_contended_is_recomputed(self):
            old = document([row("agni", contended=True), row("c")])
            new = document([row("agni", samples=(1.0, 2.0, 3.0))], harness="h2")
            out = merged(old, new)
            agni = [r for r in out["results"] if r["tool"] == "agni"]
            self.assertEqual(len(agni), 1)
            self.assertEqual(agni[0]["samples_ms"], [1.0, 2.0, 3.0])
            self.assertEqual(out["contended"], [])
            self.assertEqual(out["reruns"][-1]["replaced"], [["10k", "O0", "cold", "agni"]])

        def test_run_without_agni_keeps_ab_pairs(self):
            """Regression (0d52ef9): a rust-only --update used to erase every A/B pair of the scenario."""
            old = document([row("agni"), row("agni-baseline"), row("rust")], ab=[ab_row()])
            new = document([row("rust", samples=(5.0, 6.0, 7.0))])
            out = merged(old, new)
            self.assertEqual(out["ab"], [ab_row()])

        def test_new_pairs_replace_old_pairs(self):
            old = document([row("agni"), row("agni-baseline")], ab=[ab_row(ratio=1.0)])
            new = document([row("agni"), row("agni-baseline")], ab=[ab_row(ratio=0.5)])
            self.assertEqual(merged(old, new)["ab"], [ab_row(ratio=0.5)])

        def test_agni_retimed_without_baseline_marks_pairs_stale(self):
            old = document([row("agni"), row("agni-baseline")], ab=[ab_row()])
            new = document([row("agni", samples=(9.0, 9.0, 9.0))])
            out = merged(old, new)
            self.assertEqual(len(out["ab"]), 1)
            self.assertIn("stale", out["ab"][0])

        def test_refuses_other_seed_or_format(self):
            old = document([row("agni")])
            with self.assertRaises(bench.MergeError):
                merged(old, document([row("agni")], seed=2))
            with self.assertRaises(bench.MergeError):
                merged(old, document([row("agni")], format_version=3))

        def test_ok_row_not_replaced_by_unavailable_or_skipped(self):
            old = document([row("rust"), row("go")], tools={"rust": {"version": "1.99"}, "go": {"version": "1.26"}})
            new = document([row("rust", status="unavailable", samples=()), row("go", status="skipped", samples=())],
                           tools={"rust": {"version": None}, "go": {"version": "1.26"}})
            out = merged(old, new)
            self.assertEqual({r["tool"]: r["status"] for r in out["results"]}, {"rust": "ok", "go": "ok"})
            self.assertEqual(out["tools"]["rust"], {"version": "1.99"}, "tool record follows the kept row")
            self.assertEqual(len(out["reruns"][-1]["kept_old"]), 2)
            forced = merged(old, new, allow_downgrade=True)
            self.assertEqual({r["tool"]: r["status"] for r in forced["results"]},
                             {"rust": "unavailable", "go": "skipped"})

        def test_rerun_records_its_tools(self):
            old = document([row("agni")], tools={"agni": {"version": "a"}})
            new = document([row("agni")], tools={"agni": {"version": "b"}})
            out = merged(old, new)
            self.assertEqual(out["reruns"][-1]["tools"], {"agni": {"version": "b"}})
            self.assertEqual(out["tools"]["agni"], {"version": "b"})


    class RatioTests(unittest.TestCase):
        def test_paired_wall_and_cpu_ratios(self):
            results = [row("agni", samples=(100.0, 200.0, 300.0), cpu=(50.0, 60.0, 70.0)),
                       row("agni-baseline", samples=(200.0, 200.0, 200.0), cpu=(100.0, None, 70.0))]
            (pair,) = bench.pair_ratios(results, "agni", "agni-baseline")
            self.assertEqual(pair["pairs"], 3)
            self.assertEqual(pair["ratio_median"], 1.0)  # 0.5, 1.0, 1.5
            self.assertEqual(pair["cpu_ratio_median"], 0.75)  # 0.5, 1.0 (None dropped)
            self.assertEqual(pair["cpu_pairs"], 2, "the dropped pair is visible in the JSON")
            # The CPU medians cover the two surviving pairs only: a 50, 70 vs b 100, 70 (not a's own 60).
            self.assertEqual((pair["a_cpu_median_ms"], pair["b_cpu_median_ms"]), (60.0, 85.0))

        def test_failed_side_gives_no_pair(self):
            results = [row("agni"), row("agni-baseline", status="failed")]
            self.assertEqual(bench.pair_ratios(results, "agni", "agni-baseline"), [])

        def test_pair_carries_cpu_medians(self):
            results = [row("agni", cpu=(50.0, 60.0, 70.0), cpu_median_ms=60.0),
                       row("agni-baseline", cpu=(40.0, 50.0, 60.0), cpu_median_ms=50.0)]
            (pair,) = bench.pair_ratios(results, "agni", "agni-baseline")
            self.assertEqual((pair["a_cpu_median_ms"], pair["b_cpu_median_ms"]), (60.0, 50.0))


    def cpu_pair(scenario="one-body", ratio=1.0, a_cpu=110.0, b_cpu=100.0, size="10k", cpu_pairs=9):
        return {"size": size, "opt": "O0", "scenario": scenario, "a": "agni", "b": "agni-baseline", "pairs": 9,
                "cpu_pairs": cpu_pairs, "ratio_median": 1.0, "cpu_ratio_median": ratio, "a_cpu_median_ms": a_cpu,
                "b_cpu_median_ms": b_cpu}


    class CpuClockTests(unittest.TestCase):
        """T1.6 (D194, D195): --clock cpu ratio verdict, the sanitizer factor, the exact Windows tree CPU."""

        def verdict(self, results, ab, **kwargs):
            return bench.cpu_verdict(document(results, ab), 1.10, **kwargs)

        def test_ratio_under_limit_passes(self):
            problems, notes = self.verdict([row("agni", scenario="one-body")], [cpu_pair(ratio=1.08)])
            self.assertEqual(problems, [])
            self.assertIn("CPU-time ratio 1.08", notes[0])

        def test_ratio_over_limit_fails(self):
            problems, _ = self.verdict([row("agni", scenario="one-body")], [cpu_pair(ratio=1.12, a_cpu=112.0)])
            self.assertEqual(len(problems), 1)
            self.assertIn("CPU-time ratio > 1.1: 1.12", problems[0])

        def test_ratio_over_limit_under_floor_is_a_note(self):
            problems, notes = self.verdict([row("agni", scenario="noop")],
                                           [cpu_pair("noop", ratio=1.2, a_cpu=18.0, b_cpu=15.0)])
            self.assertEqual(problems, [])
            self.assertIn("under the 5 ms floor", notes[0])
            problems, _ = self.verdict([row("agni", scenario="noop")],
                                       [cpu_pair("noop", ratio=1.2, a_cpu=18.0, b_cpu=15.0)], floor_ms=2)
            self.assertEqual(len(problems), 1, "a lower floor fails the same pair")

        def test_fails_closed(self):
            # no pair at all, a failed agni row, a pair without CPU samples
            for results, ab in (([row("agni", scenario="one-body")], []),
                                ([row("agni", scenario="one-body", status="failed")], [cpu_pair()]),
                                ([row("agni", scenario="one-body")], [cpu_pair() | {"cpu_ratio_median": None}])):
                problems, _ = self.verdict(results, ab)
                self.assertEqual(len(problems), 1, (results, ab))
                self.assertIn("no paired CPU-time ratio", problems[0])

        def test_a_lost_cpu_sample_fails_the_verdict(self):
            # One null cpu_ms sample drops its pair: the ratio would be a median over the survivors, outside the
            # sized noise. Fails even though the surviving ratio is clean; a row without cpu_pairs fails too.
            results = [row("agni", scenario="one-body", samples=(1.0, 2.0, 3.0), cpu=(50.0, None, 70.0)),
                       row("agni-baseline", scenario="one-body", samples=(1.0, 2.0, 3.0), cpu=(50.0, 60.0, 70.0))]
            (pair,) = bench.pair_ratios(results, "agni", "agni-baseline")
            self.assertEqual((pair["pairs"], pair["cpu_pairs"]), (3, 2))
            problems, _ = self.verdict([row("agni", scenario="one-body")], [pair])
            self.assertEqual(len(problems), 1)
            self.assertIn("only 2 of 3 pairs have CPU samples", problems[0])
            stale = cpu_pair()
            del stale["cpu_pairs"]
            self.assertEqual(len(self.verdict([row("agni", scenario="one-body")], [stale])[0]), 1)
            self.assertEqual(self.verdict([row("agni", scenario="one-body")], [cpu_pair()])[0], [])

        def test_other_tools_and_scenarios_ignored(self):
            results = [row("c", scenario="one-body"), row("agni", scenario="cold"), row("agni", scenario="one-body")]
            problems, notes = self.verdict(results, [cpu_pair()], scenarios={"one-body"})
            self.assertEqual((problems, len(notes)), ([], 1))

        def test_sanitizer_cpu_factor(self):
            self.assertEqual(bench.sanitizer_cpu_factor({}), 1.0)
            self.assertEqual(bench.sanitizer_cpu_factor({"AGNI_SANITIZER_CPU_FACTOR": "3"}), 3.0)
            for bad in ("0.5", "0", "x", "nan"):
                with self.assertRaises(ValueError, msg=bad):
                    bench.sanitizer_cpu_factor({"AGNI_SANITIZER_CPU_FACTOR": bad})

        def test_clock_cpu_arguments_validated(self):
            base = ["--agni", "x", "--work", tempfile.gettempdir()]
            for extra, message in ((["--clock", "cpu"], "--clock cpu needs --baseline-agni or --baseline-version"),
                                   (["--clock", "cpu", "--baseline-agni", "y", "--budgets"], "--budgets is a wall claim"),
                                   (["--clock", "cpu", "--baseline-version", "0.3.13", "--baseline-cache"],
                                    "--baseline-cache is a wall claim"),
                                   (["--max-cpu-ratio", "1.1"], "--max-cpu-ratio needs --clock cpu"),
                                   (["--clock", "cpu", "--baseline-agni", "y", "--max-cpu-ratio", "0.9"],
                                    "--max-cpu-ratio must be >= 1")):
                with self.assertRaises(SystemExit), contextlib.redirect_stderr(io.StringIO()) as err:
                    bench.main(base + extra)
                self.assertIn(message, err.getvalue(), extra)

        def test_tree_cpu_counts_every_process(self):
            # python -> python -> python: the grandchild spins ~250 ms of its own CPU time; the tree's cpu_ms holds it.
            spin = "import time\nstart = time.process_time()\nwhile time.process_time() - start < 0.25: pass\n"
            mid = f"import subprocess, sys\nsubprocess.run([sys.executable, '-I', '-c', {spin!r}], check=True)\n"
            top = f"import subprocess, sys\nsubprocess.run([sys.executable, '-I', '-c', {mid!r}], check=True)\n"
            done = bench.execute([sys.executable, "-I", "-c", top], None, None, 60)
            self.assertEqual(done.returncode, 0, done.stderr)
            self.assertIsNotNone(done.cpu_ms)
            self.assertGreaterEqual(done.cpu_ms, 200.0)
            self.assertLess(done.cpu_ms, 60_000.0)

        @unittest.skipUnless(os.name == "nt", "Windows job accounting only")
        def test_windows_tree_cpu_is_not_tick_charged(self):
            # The job's TotalUserTime + TotalKernelTime moves in 15.625 ms ticks (a 10k noop read 0 or 15.6 ms);
            # the cycle-time sum is exact, so it lands on a tick multiple only by chance (try 3 runs).
            self.assertEqual(bench.CPU_METHOD, "windows-process-cycle-time")
            values = []
            for _ in range(3):
                done = bench.execute([sys.executable, "-I", "-c", "pass"], None, None, 60)
                self.assertIsNotNone(done.cpu_ms)
                self.assertGreater(done.cpu_ms, 0.0, "a process start costs CPU")
                values.append(done.cpu_ms)
            off_tick = [v for v in values if abs(v / 15.625 - round(v / 15.625)) > 1e-3]
            self.assertTrue(off_tick, f"every reading a 15.625 ms tick multiple: {values}")


    class ContentionTests(unittest.TestCase):
        def test_build_tool_or_busy_cpu_is_contended(self):
            self.assertTrue(bench.contended({"busy_processes": {"cl": 3}, "cpu_percent": 0.0}, 25))
            self.assertTrue(bench.contended({"busy_processes": {}, "cpu_percent": 30.0}, 25))
            self.assertFalse(bench.contended({"busy_processes": {}, "cpu_percent": 25.0}, 25))
            self.assertFalse(bench.contended({"busy_processes": {}, "cpu_percent": None}, 25))

        def test_loadavg_alone_is_not_contention(self):
            """Regression (fe0a9ea): the 1-min loadavg still carries our own previous build."""
            self.assertFalse(bench.contended({"busy_processes": {}, "loadavg": [10.6, 3.3, 1.2]}, 25))
            self.assertFalse(bench.contended({"busy_processes": {}, "loadavg": [10.6, 3.3, 1.2], "cpu_percent": 0.2}, 25))

        def test_sample_flags_use_reading_before_and_after_and_lapses(self):
            loads = [{"contended": c} for c in (False, False, True, False)]
            self.assertEqual(bench.sample_contention(loads), [False, True, True])
            self.assertEqual(bench.sample_contention(loads, [True, False, False]), [True, True, True])
            quiet = [{"contended": False}] * 3
            self.assertEqual(bench.sample_contention(quiet, [False, True]), [False, True])

        def test_stat_busy(self):
            before = "cpu  100 0 100 800 0 0 0 0 50 0\ncpu0 1 2 3 4\n"
            after = "cpu  200 0 200 1400 200 0 0 0 150 0\ncpu0 1 2 3 4\n"
            # busy +200 of total +1000 (idle +600, iowait +200); guest (+100) is inside user, not added
            self.assertEqual(bench.stat_busy(before, after), 20.0)
            self.assertIsNone(bench.stat_busy(before, before))

        def test_proc_stat_busy_reads_or_gives_none(self):
            value = bench.proc_stat_busy(interval=0.01)
            if Path("/proc/stat").exists():
                self.assertTrue(value is None or 0.0 <= value <= 100.0, value)
            else:
                self.assertIsNone(value)

        def test_heavy_names(self):
            for name, tool in (("clang-23", "clang"), ("clang++-23", "clang++"), ("Clang++.exe", "clang++"),
                               ("cc", "cc"), ("c++", "c++"), ("gcc-14", "gcc"), ("cl.exe", "cl"), ("python3", None),
                               ("clang-tidy", None)):
                with self.subTest(name=name):
                    self.assertEqual(bench.heavy_name(name), tool)

        def test_own_ancestors_are_not_contention(self):
            table = [(1, 0, "init"), (10, 1, "ctest"), (11, 10, "python3"), (20, 1, "ctest"), (21, 20, "ninja"),
                     (22, 21, "clang-23")]
            self.assertEqual(bench.busy_processes(table, 11), {"ctest": 1, "ninja": 1, "clang": 1})
            self.assertEqual(bench.busy_processes([(5, 5, "make")], 5), {}, "self-parent loop ends")


    class LeaseKeepingTests(unittest.TestCase):
        """Bench.keep_lease / check_lapse against a real lease file (scripts/host_lease.py)."""

        def setUp(self):
            self.temp = tempfile.TemporaryDirectory()
            work = Path(self.temp.name)
            self.args = types.SimpleNamespace(work=work, lease=work / "host-lease.json", lease_owner="agni-test",
                                              lease_minutes=30, lease_poll=0.05, lease_margin=10, timeout=60)
            self.bench = bench.Bench(self.args, {})
            self.out = contextlib.redirect_stdout(io.StringIO())
            self.out.__enter__()
            self.bench.take_lease("bench")

        def tearDown(self):
            self.bench.drop_lease()
            self.out.__exit__(None, None, None)
            self.temp.cleanup()

        def events(self):
            return [event["event"] for event in self.bench.lease_events]

        def vortex_holds(self, purpose):
            """Another party's active lease in the file (e.g. a takeover by a peer whose clock runs ahead)."""
            start = host_lease.now()
            until = start + datetime.timedelta(minutes=30)
            self.args.lease.write_text(json.dumps({"owner": "vortex", "purpose": purpose,
                                                   "start": host_lease.stamp(start), "until": host_lease.stamp(until)}))

        def test_far_from_expiry_no_renew(self):
            self.bench.keep_lease(boundary=False)
            self.assertEqual(self.events(), ["acquired"])

        def test_renews_within_margin(self):
            self.args.lease_margin = 31  # 30 min lease: always within the margin
            old_until = self.bench.lease["until"]
            self.bench.keep_lease(boundary=False)
            self.assertEqual(self.events(), ["acquired", "renewed"])
            self.assertGreaterEqual(host_lease.parse(self.bench.lease["until"]), host_lease.parse(old_until))
            self.assertFalse(self.bench.lapsed)

        def test_lapse_is_recorded_once_and_flags(self):
            self.bench.lease = dict(self.bench.lease, until=host_lease.stamp(host_lease.now()))
            self.bench.keep_lease(boundary=False)  # lapsed -> recorded, then renewed
            self.bench.check_lapse()
            self.assertEqual(self.events(), ["acquired", "lapsed", "renewed"])
            self.assertTrue(self.bench.lapsed)

        def test_every_build_keeps_the_lease(self):
            calls = []
            self.bench.keep_lease = lambda boundary: calls.append(boundary)
            tool = types.SimpleNamespace(before=lambda: None, command=lambda: [sys.executable, "-c", "pass"],
                                         cwd=lambda: self.args.work, env=lambda: None, rebuilt=lambda marker, run: 0)
            self.bench.run(tool, "t")
            self.assertEqual(calls, [False], "renewal checked before the build; never a yield mid-sample")

        def start_waiter(self):
            """Another owner queues for the host, takes it when offered, holds it 0.2 s."""
            got = {}

            def waiter():
                got["record"] = host_lease.acquire(self.args.lease, "vortex", 5, "build", poll=0.05, max_wait=10,
                                                   log=lambda _m: None)
                time.sleep(0.2)
                host_lease.release(self.args.lease, "vortex", log=lambda _m: None)
            thread = threading.Thread(target=waiter)
            thread.start()
            wait = host_lease.wait_path(self.args.lease)
            deadline = time.monotonic() + 5
            while not wait.exists() and time.monotonic() < deadline:
                time.sleep(0.01)
            return thread, got

        def test_yields_only_at_boundary(self):
            thread, got = self.start_waiter()
            self.args.lease_margin = 31
            self.bench.keep_lease(boundary=False)
            self.assertEqual(self.events(), ["acquired"], "mid-sample: refused renew, no yield")
            self.assertTrue(self.bench.keep_lease(boundary=True))
            thread.join()
            self.assertIsNotNone(got["record"], "the waiter got the host")
            self.assertEqual(self.events(), ["acquired", "yielded", "acquired"])
            self.assertEqual(self.bench.lease["owner"], "agni-test")

        def test_yields_when_the_projected_sample_outlasts_the_lease(self):
            """30 min left, margin 10 min: a sample + restore projected at 40 min must not start while
        another owner waits (it would run past the lease while the waiter times)."""
            thread, got = self.start_waiter()
            self.assertFalse(self.bench.keep_lease(boundary=True, needed_s=60), "fits: keep going")
            self.assertFalse(self.bench.keep_lease(boundary=False, needed_s=40 * 60), "mid-sample: never")
            self.assertEqual(self.events(), ["acquired"])
            self.assertTrue(self.bench.keep_lease(boundary=True, needed_s=40 * 60))
            thread.join()
            self.assertIsNotNone(got["record"])
            self.assertEqual(self.events(), ["acquired", "yielded", "acquired"])
            self.assertEqual(self.bench.lease_events[1]["needed_s"], 2400)

        def test_lease_taken_over_is_a_lapse(self):
            self.vortex_holds("skewed")
            self.bench.check_lapse()
            self.assertTrue(self.bench.lapsed)
            self.assertEqual(self.bench.lease_events[-1]["event"], "lapsed")
            self.assertEqual(self.bench.lease_events[-1]["reason"], "lost to vortex")
            self.args.lease.unlink()
            self.bench.lapsed = False
            self.bench.check_lapse()
            self.assertTrue(self.bench.lapsed, "lease file gone: lost too")

        def test_lease_taken_over_requeues_at_boundary(self):
            """The file says another owner holds the host: never start a sample on our stale in-memory lease."""
            self.vortex_holds("build")
            self.assertFalse(self.bench.keep_lease(boundary=False), "mid-sample: finish it")
            threading.Timer(0.2, host_lease.release, (self.args.lease, "vortex"), {"log": lambda _m: None}).start()
            self.assertTrue(self.bench.keep_lease(boundary=True))
            self.assertEqual(self.events(), ["acquired", "lapsed", "requeued", "acquired"])
            self.assertEqual(host_lease.read(self.args.lease, log=lambda _m: None)["owner"], "agni-test")

        def test_loss_seen_between_samples_flags_no_sample(self):
            """At a boundary no sample is running: a loss requeues, it is no "lapsed ... sample flagged"."""
            self.vortex_holds("build")
            threading.Timer(0.2, host_lease.release, (self.args.lease, "vortex"), {"log": lambda _m: None}).start()
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                self.assertTrue(self.bench.keep_lease(boundary=True))
            self.assertEqual(self.events(), ["acquired", "requeued", "acquired"])
            self.assertFalse(self.bench.lapsed)
            self.assertNotIn("flagged", out.getvalue())

        def test_projected_sample_time(self):
            durations = {}
            key = ("10k", "O0", "one-body")
            self.assertEqual(bench.projected_s(durations, key, True, 10.0), 30.0, "before any sample: warm-up")
            self.assertEqual(bench.projected_s(durations, key, False, 10.0), 15.0, "no edit: no restore")
            bench.note_duration(durations, key, "sample", 4.0)
            bench.note_duration(durations, key, "sample", 2.0)
            bench.note_duration(durations, key, "restore", 6.0)
            self.assertEqual(bench.projected_s(durations, key, True, 10.0), 15.0, "1.5 x (max 4 + max 6)")


    class RunBlockTests(unittest.TestCase):
        """run_block with stub builds: what it asks keep_lease for at each sample boundary."""

        def test_new_instance_and_restore_counts(self):
            warm = {"instances": 40, "instances_created": 40, "user_instances_created": 20}
            edited = {"instances": 41, "instances_created": 41, "user_instances_created": 21}
            bench.verify_instance_edit(warm, edited, 1, "edit")
            bench.verify_instance_edit(warm, warm, 0, "restore")
            bench.verify_instance_edit(None, None, 1, "timing")
            bench.verify_instance_edit({"instances": 40}, {"instances": 41}, 1, "older")
            for counts, delta in ((edited, 0), (warm, 1), (None, 1), ({"instances": 41}, 1),
                                  (dict(edited, user_instances_created=20), 1), (dict(edited, instances_created=40), 1)):
                with self.subTest(counts=counts, delta=delta), self.assertRaises(bench.Failure):
                    bench.verify_instance_edit(warm, counts, delta, "sample")

        def run_stub_block(self, keep_lease, samples):
            """run_block over one-body with stub builds (sample #0 takes 0.4 s); returns the call trace:
        ("gate",) and ("keep", needed_s) in order."""
            trace = []
            with tempfile.TemporaryDirectory() as temp:
                work = Path(temp)
                args = types.SimpleNamespace(work=work, lease=None, scenarios=["one-body"], seed=1, timeout=60,
                                             wait_idle=None, quiet_cpu=25, max_wait=None, shape="classic",
                                             command="build")
                tool = types.SimpleNamespace(name="agni", status="ok", twin="agni", setup=lambda *a: None,
                                             clean=lambda: None, exe=lambda: work / "none")
                runner = bench.Bench(args, [tool])

                def keep(boundary, needed_s=0.0):
                    trace.append(("keep", needed_s))
                    return keep_lease(len([t for t in trace if t[0] == "keep"]))
                runner.keep_lease = keep

                def build(_tool, label):
                    time.sleep(0.4 if label.endswith("#0") else 0.0)  # the first sample is the long one
                    return bench.Completed(0, "", "", 1.0, None), 1
                runner.run = build
                runner.verify = lambda *a: 0
                saved = bench.gate, bench.gen_project

                def gate(_args):
                    trace.append(("gate",))
                    return {"contended": False}
                bench.gate = gate
                bench.gen_project = types.SimpleNamespace(generate=lambda *a, **k: ({}, {"expected_exit": 0}))
                try:
                    with contextlib.redirect_stdout(io.StringIO()):
                        bench.run_block(runner, "10k", "O0", {}, {"expected_exit": 0}, {"agni": work},
                                        random.Random(1), [], samples)
                finally:
                    bench.gate, bench.gen_project = saved
            return trace

        def test_projection_remembers_every_sample_of_the_scenario(self):
            trace = self.run_stub_block(lambda _call: False, 4)
            needed = [t[1] for t in trace if t[0] == "keep"]
            self.assertEqual(len(needed), 4)
            for later in needed[1:]:  # 0.4 s sleep, less a little timer slack
                self.assertGreaterEqual(later, 1.5 * 0.35, needed)

        def test_lease_rechecked_after_the_regate(self):
            """After a yield / requeue the load is read again (may wait a long time for a quiet host);
        the lease must be checked again after that wait, before the sample starts."""
            trace = self.run_stub_block(lambda call: call in (1, 2), 1)
            self.assertEqual([t[0] for t in trace], ["gate", "keep", "gate", "keep", "gate", "keep", "gate"])


    class AgniEnvTests(unittest.TestCase):
        def test_sample_counters_require_a_fresh_report(self):
            with tempfile.TemporaryDirectory() as work:
                tool = bench.Agni("agni", "missing-agni", record_counters=True)
                tool.setup(Path(work), Path(work) / "build", "O0")
                cmd = tool.command()
                path = Path(cmd[cmd.index("--timings") + 1])
                counters = {"object_bytes_reused": 200, "object_digest_hits": 1, "object_bytes_streamed": 60}
                report = json.dumps({"counters": counters})
                path.write_text(report)
                marker = tool.before()
                run = bench.Completed(0, "", "", 0, None)
                with self.assertRaises(bench.Failure):
                    tool.rebuilt(marker, run)
                path.write_text(json.dumps({"counters": {"bad": -1}}))
                with self.assertRaises(bench.Failure):
                    tool.rebuilt(marker, run)
                path.write_text(report)
                self.assertEqual(tool.rebuilt(marker, run), 0)
                self.assertEqual(run.counters, counters)
                self.assertIsNone(run.summary)
                summary = {"user": {"lookup": {"local_hit": 3}}}
                path.write_text(json.dumps({"counters": counters, "summary": summary}))
                tool.rebuilt(marker, run)
                self.assertEqual(run.summary, summary)
                self.assertTrue(tool.describe()["record_counters"])

        def test_extra_env_reaches_the_candidate_only(self):
            candidate = bench.Agni("agni", "missing-agni", {"AGNI_INTERNAL_SLOW_LLVM_IR_MS": "5"})
            baseline = bench.Agni("agni-baseline", "missing-agni")
            env = candidate.env()
            self.assertEqual(env["AGNI_INTERNAL_SLOW_LLVM_IR_MS"], "5")
            self.assertEqual(env.get("PATH"), os.environ.get("PATH"), "the rest of the environment is inherited")
            # Both sides pin the std cache and the daemon off (5c2b61b69); the extra env stays out.
            plain = baseline.env()
            self.assertNotIn("AGNI_INTERNAL_SLOW_LLVM_IR_MS", plain, "the baseline gets no extra env")
            self.assertEqual(plain.get("PATH"), os.environ.get("PATH"), "the baseline inherits the environment")
            self.assertEqual({k: plain[k] for k in ("AGNI_STD_CACHE", "AGNI_DAEMON") if k in plain},
                             {k: env[k] for k in ("AGNI_STD_CACHE", "AGNI_DAEMON") if k in env},
                             "both sides pin the same build environment")
            self.assertEqual(candidate.describe()["extra_env"], {"AGNI_INTERNAL_SLOW_LLVM_IR_MS": "5"})
            self.assertNotIn("extra_env", baseline.describe())

        def test_pre_cgu_baseline_object_rewrite_counts_as_rebuilt(self):
            # A 0.3.12 baseline keeps one module.o in a metadata 0.1 entry; without it an edit read as
            # "rebuilt nothing" and the whole baseline column was skipped as a stale cache hit.
            with tempfile.TemporaryDirectory() as work:
                baseline = bench.Agni("agni-baseline", "missing-agni")
                baseline.project = Path(work)
                entry = baseline.app() / ".agni" / "compiler" / "cache" / "4fb2"
                entry.mkdir(parents=True)
                (entry / "metadata.json").write_text('{"schema_version": "0.1"}')
                (entry / "module.o").write_bytes(b"old")
                os.utime(entry / "module.o", ns=(1_000_000_000, 1_000_000_000))
                marker = baseline.before()
                self.assertIsNotNone(marker["4fb2"], "module.o stamps the entry")
                self.assertEqual(baseline.rebuilt(marker, None), 0, "untouched entry")
                (entry / "module.o").write_bytes(b"new")
                os.utime(entry / "module.o", ns=(2_000_000_000, 2_000_000_000))
                self.assertEqual(baseline.rebuilt(marker, None), 1, "rewritten module.o")

        def test_extra_args_reach_the_candidate_only(self):
            # P1c 13: `--agni-arg -j --agni-arg 1` (D38's -j1 row) goes to the candidate's command.
            candidate = bench.Agni("agni", "missing-agni", None, ["-j", "1"])
            baseline = bench.Agni("agni-baseline", "missing-agni")
            candidate.opt = baseline.opt = "O0"
            candidate.project = baseline.project = Path("p")
            self.assertEqual(candidate.command()[-2:], ["-j", "1"])
            self.assertNotIn("-j", baseline.command())
            self.assertEqual(candidate.describe()["extra_args"], ["-j", "1"])
            self.assertNotIn("extra_args", baseline.describe())

        def test_debug_ab_levels_validated(self):
            # H1.4: --debug BASE,CANDIDATE needs two known levels.
            for bad in ("full", "none,verbose", "none,full,lines", ""):
                with self.subTest(bad=bad), self.assertRaises(SystemExit), \
                        contextlib.redirect_stderr(io.StringIO()) as err:
                    bench.main(["--agni", "x", "--work", tempfile.gettempdir(), "--debug", bad])
                self.assertIn("--debug needs BASE,CANDIDATE", err.getvalue())

        def test_agni_env_needs_name_and_value(self):
            with self.assertRaises(SystemExit), contextlib.redirect_stderr(io.StringIO()):
                bench.main(["--agni", "x", "--work", tempfile.gettempdir(), "--agni-env", "NOVALUE"])

        def test_vortex_test_flags_validated(self):
            # P2 a1: tests exist only in the vortex shape, and test-body times only a `agni test` run.
            cases = ((["--command", "test"], "--command test needs --shape vortex"),
                     (["--scenarios", "new-instance"], "new-instance needs --shape vortex --command build"),
                     (["--shape", "vortex", "--command", "test", "--scenarios", "new-instance"],
                      "new-instance needs --shape vortex --command build"),
                     (["--shape", "vortex", "--command", "test", "--agni-counters"],
                      "--agni-counters requires --command build"),
                     (["--shape", "vortex", "--scenarios", "test-body"], "test-body needs --command test"),
                     (["--scenarios", "test-body"], "test-body needs --command test"))
            for extra, message in cases:
                with self.subTest(extra=extra), self.assertRaises(SystemExit), \
                        mock.patch.object(bench, "find_clang", side_effect=AssertionError("tool setup started")), \
                        contextlib.redirect_stderr(io.StringIO()) as err:
                    bench.main(["--agni", "x", "--work", tempfile.gettempdir(), *extra])
                self.assertIn(message, err.getvalue())


    class BenchFlagTests(unittest.TestCase):
        """T1 step 1 (D88, D95, D97): --opts-1m, ninja -j, Windows load seen from WSL."""

        def test_opts_for_1m_is_o0_only_by_default(self):
            args = types.SimpleNamespace(opts=["O0", "O2"], opts_1m=["O0"])
            self.assertEqual(bench.opts_for("1M", args), ["O0"])
            self.assertEqual(bench.opts_for("100k", args), ["O0", "O2"])
            self.assertEqual(bench.opts_for("10k", args), ["O0", "O2"])
            args.opts_1m = ["O0", "O2"]
            self.assertEqual(bench.opts_for("1M", args), ["O0", "O2"], "O2 at 1M only on request")

        def test_opts_1m_flag_defaults_to_o0_and_is_validated(self):
            with self.assertRaises(SystemExit), contextlib.redirect_stderr(io.StringIO()) as err:
                bench.main(["--agni", "x", "--work", tempfile.gettempdir(), "--opts-1m", "O3"])
            self.assertIn("unknown opt: O3", err.getvalue())

        def test_ninja_argv_carries_jobs(self):
            ninja = bench.Ninja("c", "clang", "ninja", "c11", None, None, jobs=6)
            self.assertEqual(ninja.command(), ["ninja", "-j", "6"])
            self.assertEqual(ninja.describe()["jobs"], 6)
            default = bench.Ninja("cpp", "clang++", "ninja", "c++20", None, None)
            self.assertEqual(default.command(), ["ninja", "-j", str(bench.process_cpus())])

        def test_process_cpus_falls_back_in_order(self):
            from unittest import mock
            with mock.patch.object(bench.os, "process_cpu_count", lambda: 7, create=True):
                self.assertEqual(bench.process_cpus(), 7)
            with mock.patch.object(bench.os, "process_cpu_count", None, create=True), \
                    mock.patch.object(bench.os, "sched_getaffinity", lambda _pid: {0, 1, 2}, create=True):
                self.assertEqual(bench.process_cpus(), 3)
            with mock.patch.object(bench.os, "process_cpu_count", None, create=True), \
                    mock.patch.object(bench.os, "sched_getaffinity", None, create=True), \
                    mock.patch.object(bench.os, "cpu_count", lambda: 5):
                self.assertEqual(bench.process_cpus(), 5)
            self.assertGreaterEqual(bench.process_cpus(), 1)

        def test_jobs_flag_must_be_positive(self):
            with self.assertRaises(SystemExit), contextlib.redirect_stderr(io.StringIO()) as err:
                bench.main(["--agni", "x", "--work", tempfile.gettempdir(), "--jobs", "0"])
            self.assertIn("--jobs must be >= 1", err.getvalue())

        def stub_powershell(self, text):
            from unittest import mock
            return mock.patch.object(bench, "powershell", lambda _script: text)

        def test_windows_load_reads_cpu_and_build_tools(self):
            with self.stub_powershell("CPU 80\n10 1 explorer.exe\n11 10 cl.exe\n12 10 CL.EXE\n13 1 python.exe\n"):
                load = bench.windows_load()
            self.assertEqual(load, {"windows_cpu_percent": 80.0, "windows_busy_processes": {"cl": 2}})
            self.assertTrue(bench.contended({"busy_processes": {}, "cpu_percent": 1.0} | load, 25))

        def test_windows_ancestors_of_wsl_exe_are_not_contention(self):
            # ctest (HEAVY) -> pwsh -> python -> wsl.exe is the chain that started this run; cl.exe beside it and a
            # ctest of another tree still count (D137).
            table = ("CPU 3\n1 0 explorer.exe\n20 1 ctest.exe\n21 20 pwsh.exe\n22 21 python.exe\n23 22 wsl.exe\n"
                     "30 1 cl.exe\n31 1 ctest.exe\n")
            with self.stub_powershell(table):
                load = bench.windows_load()
            self.assertEqual(load["windows_busy_processes"], {"cl": 1, "ctest": 1})
            self.assertEqual(bench.busy_processes(bench.parse_process_table(table.split("\n", 1)[1]), [23]),
                             {"cl": 1, "ctest": 1})
            self.assertEqual(bench.busy_processes([(1, 0, "ctest"), (2, 1, "wsl.exe")], 2), {}, "a single pid still works")
            self.assertEqual(bench.busy_processes([(1, 0, "ctest")], None), {"ctest": 1})

        def test_windows_build_tool_alone_or_windows_cpu_alone_is_contended(self):
            mine = {"busy_processes": {}, "cpu_percent": 1.0}
            self.assertTrue(bench.contended(mine | {"windows_cpu_percent": 5.0, "windows_busy_processes": {"cl": 1}}, 25))
            self.assertTrue(bench.contended(mine | {"windows_cpu_percent": 80.0, "windows_busy_processes": {}}, 25))
            self.assertFalse(bench.contended(mine | {"windows_cpu_percent": 25.0, "windows_busy_processes": {}}, 25))
            self.assertFalse(bench.contended(mine | {"windows_cpu_percent": None, "windows_busy_processes": None}, 25))

        def test_unreadable_windows_load_is_none(self):
            for text in ("", "CPU \n", "CPU 12\n"):  # nothing / no cpu value / cpu but no process table
                with self.subTest(text=text), self.stub_powershell(text):
                    load = bench.windows_load()
                    self.assertEqual(set(load), {"windows_cpu_percent", "windows_busy_processes"})
                    self.assertTrue(bench.windows_unreadable(load))

        @unittest.skipIf(os.name == "nt", "WSL / Linux branch of host_load")
        def test_host_load_adds_windows_fields_under_wsl_only(self):
            from unittest import mock
            quiet = [mock.patch.object(bench, "proc_stat_busy", lambda: 1.0),
                     mock.patch.object(bench, "process_table", lambda: [])]
            with contextlib.ExitStack() as stack:
                for patch in quiet:
                    stack.enter_context(patch)
                stack.enter_context(mock.patch.object(bench, "is_wsl", lambda: True))
                stack.enter_context(self.stub_powershell("CPU 80\n11 1 cl.exe\n"))
                load = bench.host_load()
                self.assertEqual(load["windows_cpu_percent"], 80.0)
                self.assertEqual(load["windows_busy_processes"], {"cl": 1})
                self.assertEqual(load["busy_processes"], {}, "the Linux table stays separate")
                stack.enter_context(mock.patch.object(bench, "is_wsl", lambda: False))
                self.assertNotIn("windows_cpu_percent", bench.host_load())

        def gate_args(self, wait_idle, allow=False):
            return types.SimpleNamespace(wait_idle=wait_idle, quiet_cpu=25, max_wait=None, allow_no_windows_load=allow)

        BLIND = {"busy_processes": {}, "cpu_percent": 1.0, "windows_cpu_percent": None, "windows_busy_processes": None}
        SEEN = {"busy_processes": {}, "cpu_percent": 1.0, "windows_cpu_percent": 3.0, "windows_busy_processes": {}}

        def test_unreadable_windows_load_with_wait_idle_exits_2_at_preflight(self):
            from unittest import mock
            bench._warned_windows_load.clear()
            with mock.patch.object(bench, "is_wsl", lambda: True), \
                    mock.patch.object(bench, "windows_load", lambda: {"windows_cpu_percent": None,
                                                                      "windows_busy_processes": None}):
                with self.assertRaises(SystemExit) as caught, contextlib.redirect_stdout(io.StringIO()):
                    bench.preflight_windows_load(self.gate_args(25.0))
                self.assertEqual(caught.exception.code, 2)
                with contextlib.redirect_stdout(io.StringIO()):  # D95: --allow-no-windows-load overrides
                    bench.preflight_windows_load(self.gate_args(25.0, allow=True))
                    bench.preflight_windows_load(self.gate_args(None))  # no --wait-idle: warn later, no exit

        def test_preflight_is_a_noop_off_wsl(self):
            from unittest import mock
            with mock.patch.object(bench, "is_wsl", lambda: False), mock.patch.object(
                    bench, "windows_load", lambda: self.fail("no probe off WSL")):
                self.assertIsNone(bench.preflight_windows_load(self.gate_args(25.0)))

        def test_gate_never_exits_when_windows_load_goes_unreadable_mid_run(self):
            """A readable preflight then an unreadable gate with --wait-idle: contended, not SystemExit."""
            from unittest import mock
            reads = iter([dict(self.SEEN)] + [dict(self.BLIND)] * 50)
            sleeps = []
            with mock.patch.object(bench, "host_load", lambda: next(reads)), \
                    mock.patch.object(bench.time, "sleep", sleeps.append), contextlib.redirect_stdout(io.StringIO()) as out:
                first = bench.gate(self.gate_args(25.0))
                second = bench.gate(self.gate_args(25.0))
            self.assertFalse(first["contended"])
            self.assertTrue(second["contended"])
            self.assertTrue(second["windows_unreadable"])
            self.assertEqual(len(sleeps), bench.WINDOWS_LOAD_RETRIES, "re-read before giving up, no endless wait")
            self.assertIn("flagged contended", out.getvalue())

        def test_mid_run_hiccup_that_clears_on_reread_is_not_contended(self):
            from unittest import mock
            reads = iter([dict(self.BLIND), dict(self.SEEN)])
            with mock.patch.object(bench, "host_load", lambda: next(reads)), \
                    mock.patch.object(bench.time, "sleep", lambda _s: None), contextlib.redirect_stdout(io.StringIO()):
                load = bench.gate(self.gate_args(25.0))
            self.assertFalse(load["contended"])
            self.assertNotIn("windows_unreadable", load)

        def test_unreadable_windows_load_with_allow_flag_is_recorded_null(self):
            from unittest import mock
            bench._warned_windows_load.clear()
            with mock.patch.object(bench, "host_load", lambda: dict(self.BLIND)), \
                    contextlib.redirect_stdout(io.StringIO()) as out:
                load = bench.gate(self.gate_args(25.0, allow=True))
            self.assertIsNone(load["windows_cpu_percent"])
            self.assertFalse(load["contended"])
            self.assertIn("windows load unreadable", out.getvalue())

        def test_unreadable_windows_load_without_wait_idle_is_recorded_null(self):
            from unittest import mock
            blind = {"busy_processes": {}, "cpu_percent": 1.0, "windows_cpu_percent": None,
                     "windows_busy_processes": None}
            bench._warned_windows_load.clear()
            with mock.patch.object(bench, "host_load", lambda: dict(blind)), \
                    contextlib.redirect_stdout(io.StringIO()) as out:
                load = bench.gate(self.gate_args(None))
            self.assertIsNone(load["windows_cpu_percent"])
            self.assertIn("WARNING", out.getvalue())

        def test_readable_windows_load_never_exits(self):
            from unittest import mock
            seen = {"busy_processes": {}, "cpu_percent": 1.0, "windows_cpu_percent": 3.0, "windows_busy_processes": {}}
            with mock.patch.object(bench, "host_load", lambda: dict(seen)):
                self.assertFalse(bench.gate(self.gate_args(25.0))["contended"])

        def test_non_wsl_load_has_no_windows_fields_to_require(self):
            from unittest import mock
            plain = {"busy_processes": {}, "cpu_percent": 1.0}
            with mock.patch.object(bench, "host_load", lambda: dict(plain)):
                self.assertFalse(bench.gate(self.gate_args(25.0))["contended"])


    import bench_baselines as cache  # noqa: E402
    from unittest import mock  # noqa: E402

    HOST = {"os": "windows", "platform": "Win-11", "machine": "AMD64", "logical_cpus": 32, "cpu_model": "Fast CPU",
            "memory_bytes": 64, "python": "3", "wsl": False}


    def cached_row(tool, scenario="cold", size="100k", opt="O0", median=100.0, cpu=50.0, **extra):
        return {"size": size, "opt": opt, "scenario": scenario, "tool": tool, "status": "ok", "samples_ms": [median],
                "median_ms": median, "cpu_median_ms": cpu, "contended": False, "load": [{"big": "x"}]} | extra


    class CacheFixture(unittest.TestCase):
        """A temp repo root with one source result JSON + an index entry for it."""

        def setUp(self):
            self.temp = tempfile.TemporaryDirectory(prefix="bench-cache-")
            self.root = Path(self.temp.name)
            (self.root / "src").mkdir()
            rows = [cached_row("agni", scenario=s) for s in ("noop", "cold")] + [cached_row("agni", "cold", "10k", "O2")]
            rows += [cached_row(tool, s) for tool in ("c", "cpp") for s in ("noop", "cold")]
            self.source = {"host": HOST, "settings": {"seed": 1}, "generator": {"format_version": 2}, "results": rows,
                           "tools": {"agni": {"version": "agni 0.3.13-prototype"}, "c": {"version": "clang 23; ninja 1.12"},
                                     "cpp": {"version": "clang++ 23; ninja 1.12"}}}
            (self.root / "src" / "x.json").write_text(json.dumps(self.source))
            self.key = cache.run_key(HOST, 1, 2)
            self.index = {"schema": cache.INDEX_SCHEMA, "entries": [
                cache.entry_from_document(self.source, "src/x.json", "agni", "a" * 40, version="0.3.13"),
                cache.entry_from_document(self.source, "src/x.json", "c", "a" * 40),
                cache.entry_from_document(self.source, "src/x.json", "cpp", "a" * 40)]}
            self.needed = [("100k", "O0", "cold"), ("100k", "O0", "noop")]
            patcher = mock.patch.object(cache, "ROOT", self.root)
            patcher.start()
            self.addCleanup(patcher.stop)
            self.addCleanup(self.temp.cleanup)
            cache._sources.clear()

        def resolve(self, key=None, needed=None, **what):
            return cache.resolve(self.index, "agni", key or self.key, needed or self.needed,
                                 **(what or {"version": "0.3.13"}))


    class ReferenceCacheTests(CacheFixture):
        """T1.3 (D92): a hit injects cached rows, any key mismatch is a miss that names the field."""

        def test_hit_gives_the_rows_with_provenance_and_no_load(self):
            found = self.resolve()
            self.assertTrue(found.hit, found.why)
            rows = cache.cached_rows(found, "agni-baseline", self.needed)
            self.assertEqual([(r["scenario"], r["tool"]) for r in rows], [("cold", "agni-baseline"), ("noop", "agni-baseline")])
            self.assertEqual(rows[0]["cached_from"], {"source": "src/x.json", "commit": "a" * 40,
                                                      "identity": "agni 0.3.13-prototype", "source_tool": "agni"})
            self.assertNotIn("load", rows[0], "the source run's load stays in the source JSON")
            self.assertEqual(found.identity, "agni 0.3.13-prototype")

        def test_every_key_field_mismatch_is_a_miss_naming_that_field(self):
            mutants = {"os": {"os": "linux"}, "seed": {"seed": 2}, "format_version": {"format_version": 3},
                       "measure_version": {"measure_version": cache.MEASURE_VERSION + 1}}
            for field, change in mutants.items():
                with self.subTest(field=field):
                    found = self.resolve(key=self.key | change)
                    self.assertFalse(found.hit)
                    self.assertIn(field, found.fields)
                    self.assertIn(field, found.why)
            for field in cache.HOST_FIELDS:
                with self.subTest(field=f"host.{field}"):
                    found = self.resolve(key=self.key | {"host": self.key["host"] | {field: "other"}})
                    self.assertFalse(found.hit)
                    self.assertEqual(found.fields, [f"host.{field}"])
                    self.assertIn(f"host.{field}", found.why)

        def test_unknown_version_or_identity_and_missing_rows_are_misses(self):
            found = self.resolve(version="9.9.9")
            self.assertFalse(found.hit)
            self.assertEqual(found.fields, ["version"])
            found = cache.resolve(self.index, "c", self.key, self.needed, identity="clang 24; ninja 1.12")
            self.assertEqual((found.hit, found.fields), (False, ["identity"]))
            found = self.resolve(needed=self.needed + [("1M", "O0", "cold")])
            self.assertFalse(found.hit)
            self.assertEqual(found.fields, ["rows"])
            self.assertIn("1M O0 cold", found.why)

        def test_twin_hit_by_toolchain_identity(self):
            found = cache.resolve(self.index, "c", self.key, [("100k", "O0", "cold")], identity="clang 23; ninja 1.12")
            self.assertTrue(found.hit, found.why)
            (row,) = cache.cached_rows(found, "c", [("100k", "O0", "cold")])
            self.assertEqual(row["tool"], "c")

        def test_a_hit_leaves_ab_untouched_and_fills_cached_ab(self):
            found = self.resolve()
            live = [cached_row("agni", "cold", median=50.0, cpu=20.0), cached_row("agni", "noop", median=10.0)]
            results = live + cache.cached_rows(found, "agni-baseline", self.needed)
            self.assertEqual(bench.pair_ratios(results, "agni", "agni-baseline"), [], "no sample pairs across runs")
            rows = cache.cached_ab(results)
            by = {r["scenario"]: r for r in rows}
            self.assertEqual((by["cold"]["a"], by["cold"]["b"], by["cold"]["ratio_median"]), ("agni", "agni-baseline", 0.5))
            self.assertEqual(by["cold"]["cpu_ratio_median"], 0.4)
            self.assertEqual((by["noop"]["a_median_ms"], by["noop"]["b_median_ms"]), (10.0, 100.0))
            self.assertEqual(by["cold"]["cached_from"]["commit"], "a" * 40)

        def test_cached_ab_needs_a_live_candidate_and_an_ok_reference(self):
            found = self.resolve()
            ref = cache.cached_rows(found, "agni-baseline", self.needed)
            self.assertEqual(cache.cached_ab(ref), [], "no live candidate row")
            both_cached = cache.cached_rows(found, "agni", self.needed) + ref
            self.assertEqual(cache.cached_ab(both_cached), [], "a cached candidate is not a comparison")
            failed = [cached_row("agni", status="failed")]
            self.assertEqual(cache.cached_ab(failed + ref), [])

        def plan_args(self, **kw):
            args = types.SimpleNamespace(baseline_cache=self.root / "index.json", baseline_version="0.3.13",
                                         baseline_agni=None, seed=1, sizes=["100k"], opts=["O0"], opts_1m=["O0"],
                                         scenarios=["cold", "noop"])
            vars(args).update(kw)
            (self.root / "index.json").write_text(json.dumps(self.index))
            return args

        @staticmethod
        def tool(name, version="x", status="ok"):
            return types.SimpleNamespace(name=name, version=version, status=status)

        def test_plan_cache_hit_drops_the_cached_tools_from_the_live_run(self):
            args = self.plan_args()
            tools = [self.tool("agni"), self.tool("c", "clang 23; ninja 1.12"), self.tool("cpp", "other; ninja 1.12")]
            notes = []
            with mock.patch.object(bench, "gen_project", types.SimpleNamespace(FORMAT_VERSION=2)):
                live, cached = bench.plan_cache(args, tools, HOST, log=notes.append)
            self.assertEqual(sorted(cached), ["agni-baseline", "c"])
            self.assertEqual([t.name for t in live], ["agni", "cpp"], "cpp: identity mismatch -> measured")
            self.assertTrue(any("cache miss cpp (identity)" in n for n in notes), notes)

        def test_plan_cache_baseline_miss_needs_baseline_agni_and_names_the_field(self):
            wrong_host = HOST | {"cpu_model": "Slow CPU"}
            with mock.patch.object(bench, "gen_project", types.SimpleNamespace(FORMAT_VERSION=2)):
                with self.assertRaises(bench.CacheMiss) as raised:
                    bench.plan_cache(self.plan_args(), [self.tool("agni")], wrong_host)
                self.assertIn("host.cpu_model", str(raised.exception))
                self.assertIn("--baseline-agni", str(raised.exception))
                notes = []
                tools = [self.tool("agni"), self.tool("agni-baseline", "agni 0.3.12")]
                live, cached = bench.plan_cache(self.plan_args(baseline_agni=Path("b")), tools, wrong_host, notes.append)
                self.assertEqual((cached, [t.name for t in live]), ({}, ["agni", "agni-baseline"]), "paired as before")
                self.assertTrue(any("host.cpu_model" in n for n in notes))

        def test_plan_cache_explicit_baseline_binary_must_be_the_cached_release(self):
            tools = [self.tool("agni"), self.tool("agni-baseline", "agni 0.3.12-prototype")]
            with mock.patch.object(bench, "gen_project", types.SimpleNamespace(FORMAT_VERSION=2)):
                with self.assertRaises(bench.CacheMiss) as raised:
                    bench.plan_cache(self.plan_args(baseline_agni=Path("b")), tools, HOST)
            self.assertIn("identity", str(raised.exception))

        def test_plan_cache_off_without_the_flag(self):
            tools = [self.tool("agni")]
            self.assertEqual(bench.plan_cache(self.plan_args(baseline_cache=None), tools, HOST), (tools, {}))

        def test_main_exits_2_on_a_baseline_miss_without_baseline_agni(self):
            self.index["entries"][0]["host"]["cpu_model"] = "Some Other CPU"
            index = self.root / "index.json"
            index.write_text(json.dumps(self.index))
            err = io.StringIO()
            with contextlib.redirect_stderr(err), contextlib.redirect_stdout(io.StringIO()):
                code = bench.main(["--agni", str(self.root / "no-agni"), "--work", str(self.root / "w"), "--sizes", "10k",
                                   "--tools", "agni", "--baseline-cache", str(index), "--baseline-version", "0.3.13"])
            self.assertEqual(code, 2)
            self.assertIn("host.cpu_model", err.getvalue())

        def test_budgets_flag_needs_a_baseline(self):
            with self.assertRaises(SystemExit), contextlib.redirect_stderr(io.StringIO()) as err:
                bench.main(["--agni", "x", "--work", str(self.root / "w"), "--budgets"])
            self.assertIn("--budgets needs --baseline-version or --baseline-agni", err.getvalue())

        def test_add_entry_from_a_result_json_and_replace(self):
            entry = cache.entry_from_document(self.source, "src/x.json", "agni", "b" * 40)
            self.assertEqual((entry["version"], entry["identity"], entry["os"], entry["seed"], entry["measure_version"]),
                             ("0.3.13", "agni 0.3.13-prototype", "windows", 1, cache.MEASURE_VERSION))
            self.assertEqual(entry["host"], {f: HOST[f] for f in cache.HOST_FIELDS})
            index = cache.add_entry(self.index, entry)
            self.assertEqual(len([e for e in index["entries"] if e["tool"] == "agni"]), 1, "same source: replaced")
            self.assertEqual([e["commit"] for e in index["entries"] if e["tool"] == "agni"], ["b" * 40])
            with self.assertRaises(cache.BaselineError):
                cache.entry_from_document(self.source, "src/x.json", "agni", "b" * 40, source_tool="rust")

        def test_baseline_binary_is_reused_and_a_different_commit_refused(self):
            entry = self.index["entries"][0] | {"commit": "c" * 40}
            dest = self.root / "bins" / "0.3.13"
            agni = cache.baseline_agni(dest)
            agni.parent.mkdir(parents=True)
            agni.write_text("x")
            (dest / "baseline.json").write_text(json.dumps({"version": "0.3.13", "commit": "c" * 40}))
            self.assertEqual(cache.ensure_baseline_binary(entry, self.root / "bins", log=lambda _m: None), agni)
            with self.assertRaises(cache.BaselineError) as raised:
                cache.ensure_baseline_binary(entry | {"commit": "d" * 40}, self.root / "bins", log=lambda _m: None)
            self.assertIn("move it aside", str(raised.exception))
            with self.assertRaises(cache.BaselineError):
                cache.ensure_baseline_binary(entry | {"version": "../escape"}, self.root / "bins")

        def test_baseline_git_dir_override_for_a_tree_without_git(self):
            """The WSL mirror has no .git: phase_end.ps1 points `git archive` at the main repo's git dir (D139)."""
            with mock.patch.dict(os.environ):
                os.environ.pop(cache.GITDIR_ENV, None)
                self.assertEqual(cache.git_command(), ["git", "-C", str(cache.ROOT)])
                os.environ[cache.GITDIR_ENV] = "/mnt/c/repos/cairn/.git"
                self.assertEqual(cache.git_command(), ["git", "--git-dir", "/mnt/c/repos/cairn/.git"])
            seen = []

            def fake_popen(argv, **_kwargs):
                seen.append(argv)
                raise OSError("stop")
            entry = self.index["entries"][0] | {"commit": "e" * 40}
            with mock.patch.dict(os.environ, {cache.GITDIR_ENV: "/g/.git"}), \
                    mock.patch.object(cache.subprocess, "Popen", fake_popen), self.assertRaises(OSError):
                cache.ensure_baseline_binary(entry, self.root / "bins2", log=lambda _m: None)
            self.assertEqual(seen[0][:3], ["git", "--git-dir", "/g/.git"])
            self.assertEqual(seen[0][3:], ["archive", "--format=tar", "e" * 40])

        def test_baseline_built_end_to_end_from_the_git_dir_override(self):
            """The live path of the WSL mirror (T1.5 carry): a real `git archive` of a commit that exists ONLY in the
        override git dir (never in this tree), extracted to <root>/<version>/src, then that commit's build script
        runs and ensure_baseline_binary returns the binary it produced. Without the override the commit is unknown
        to this tree's git and the archive fails."""
            git = cache.shutil.which("git")
            if not git:
                self.skipTest("git not found")
            repo = self.root / "mirror-source"
            scripts = repo / "scripts"
            scripts.mkdir(parents=True)
            if os.name == "nt":
                (scripts / "build.ps1").write_text(
                    "param([string]$Configuration, [switch]$SkipTests, [string]$BuildDirectory)\n"
                    "New-Item -ItemType Directory -Force -Path $BuildDirectory | Out-Null\n"
                    "Set-Content -LiteralPath (Join-Path $BuildDirectory 'agni.exe') -Value x\n", encoding="utf-8")
            else:
                (scripts / "build-linux.sh").write_text(
                    '#!/usr/bin/env bash\nset -e\nroot="$(cd "$(dirname "$0")/.." && pwd)"\n'
                    'mkdir -p "$root/build-linux-release"\n: > "$root/build-linux-release/agni"\n', encoding="utf-8", newline="\n")
            identity = ["-c", "user.name=t", "-c", "user.email=t@example.invalid", "-c", "commit.gpgsign=false"]
            cache.subprocess.run([git, "-C", str(repo), "init", "-q"], check=True)
            cache.subprocess.run([git, "-C", str(repo), "add", "-A"], check=True)
            cache.subprocess.run([git, "-C", str(repo)] + identity + ["commit", "-q", "-m", "stub"], check=True)
            commit = cache.subprocess.run([git, "-C", str(repo), "rev-parse", "HEAD"], check=True,
                                          capture_output=True, text=True).stdout.strip()
            entry = self.index["entries"][0] | {"version": "0.3.99", "commit": commit}
            with mock.patch.dict(os.environ, {cache.GITDIR_ENV: str(repo / ".git")}):
                agni = cache.ensure_baseline_binary(entry, self.root / "bins3", log=lambda _m: None)
            self.assertTrue(agni.is_file())
            self.assertEqual(agni.name, "agni" + bench.EXE)
            self.assertEqual(agni, cache.baseline_agni(self.root / "bins3" / "0.3.99"))
            marker = json.loads((self.root / "bins3" / "0.3.99" / "baseline.json").read_text(encoding="utf-8"))
            self.assertEqual(marker["commit"], commit)
            with mock.patch.dict(os.environ):   # no override: this tree does not know the commit
                os.environ.pop(cache.GITDIR_ENV, None)
                with self.assertRaises(cache.BaselineError) as raised:
                    cache.ensure_baseline_binary(entry | {"version": "0.3.98"}, self.root / "bins4", log=lambda _m: None)
                self.assertIn("git archive", str(raised.exception))

        def test_committed_index_entries_match_their_sources(self):
            """The seeded index (0.3.13 = the four P1c JSONs): sources exist, rows ok, each entry hits its own host."""
            with mock.patch.object(cache, "ROOT", ROOT):
                cache._sources.clear()
                index = cache.load_index(cache.DEFAULT_INDEX)
                self.assertGreaterEqual(len(index["entries"]), 4)
                for entry in index["entries"]:
                    doc = json.loads((ROOT / entry["source"]).read_text())
                    key = cache.run_key(doc["host"], entry["seed"], entry["format_version"], entry["measure_version"])
                    needed = sorted({(r["size"], r["opt"], r["scenario"]) for r in doc["results"]
                                     if r["tool"] == entry.get("source_tool", entry["tool"]) and r["status"] == "ok"})
                    found = cache.resolve(index, entry["tool"], key, needed, version=entry.get("version"),
                                          identity=None if entry.get("version") else entry["identity"])
                    self.assertTrue(found.hit, f"{entry['source']}: {found.why}")
                    self.assertTrue(needed, entry["source"])
                    self.assertRegex(entry["commit"], r"^[0-9a-f]{40}$")
                cache._sources.clear()


    class NearBudgetTests(unittest.TestCase):
        """T1.3 (D93): rows at >= 95% of budget are re-run paired."""

        def test_threshold_at_0_949_0_95_and_1_2_times_budget(self):
            for budget in (20, 1000, 40000):
                with self.subTest(budget=budget):
                    self.assertFalse(cache.near_budget(0.949 * budget, budget, 0.05))
                    self.assertTrue(cache.near_budget(0.95 * budget, budget, 0.05))
                    self.assertTrue(cache.near_budget(1.2 * budget, budget, 0.05), "over budget is near")
            self.assertTrue(cache.near_budget(900, 1000, 0.10))
            self.assertFalse(cache.near_budget(899, 1000, 0.10))

        def test_near_rows_pick_the_candidate_rows_without_a_live_pair(self):
            budgets = {("100k", "O0", "cold"): 1000, ("100k", "O0", "noop"): 40, ("100k", "O0", "public"): 400}
            results = [cached_row("agni", "cold", median=976.0),                 # 0.976: near
                       cached_row("agni", "noop", median=30.0),                  # 0.75: fine
                       cached_row("agni", "public", median=500.0),               # over, but paired live below
                       cached_row("agni-baseline", "public", median=900.0),
                       cached_row("agni", "one-body", median=9e9),               # no budget row
                       cached_row("c", "cold", median=9e9)]                      # not the candidate
            rows = cache.near_rows(results, budgets, 0.05)
            self.assertEqual([(r["scenario"], r["median_ms"], r["budget_ms"]) for r in rows], [("cold", 976.0, 1000)])
            cached_baseline = cached_row("agni-baseline", "public", median=900.0, cached_from={"source": "s"})
            results[3] = cached_baseline
            rows = cache.near_rows(results, budgets, 0.05)
            self.assertEqual([r["scenario"] for r in rows], ["cold", "public"], "a cached baseline row is no live pair")
            self.assertEqual(cache.near_rows([cached_row("agni", "cold", median=2000.0, status="failed")], budgets), [])

        def test_budgets_json_holds_the_fast_builds_table(self):
            # docs/history.md#fast-builds (the table's old twin) went in 76cfb9886: the JSON is
            # the only copy now, so its shape and the values the doc used to pin are checked here.
            table = cache.load_budgets(cache.DEFAULT_BUDGETS)
            self.assertEqual(len(table), 35, "3 sizes x O0 / O2 + 100k O1 (P2 a6), 5 scenarios each")
            self.assertEqual(table[("100k", "O1", "one-body")], table[("100k", "O2", "one-body")])
            self.assertEqual(table[("100k", "O0", "cold")], 1000)
            self.assertEqual(table[("100k", "O2", "one-body")], 400, "leading integer: `400 (was 600)`")
            self.assertEqual(table[("1M", "O2", "cold")], 40000, "leading integer: `40000 (was 60000) p`")

        def test_rerun_argv_is_a_paired_update_run_without_cache_or_budgets(self):
            args = types.SimpleNamespace(
                agni=Path("c.exe"), work=Path("w"), label="L", seed=1, order_seed=7, quiet_cpu=25.0, lease_minutes=60.0,
                lease_margin=10.0, lease_poll=60.0, timeout=None, wait_idle=25.0, max_wait=600.0, lease=Path("lease.json"),
                lease_owner="me", allow_no_windows_load=False, keep_work=False, agni_env=["A=1"], agni_arg=["-j", "1"],
                baseline_agni_arg=[], jobs=4, shape="vortex", command="test", agni_counters=True)
            argv = bench.rerun_argv(args, "1M", "O0", ["cold", "public"], Path("out.json"), Path("b.exe"))
            self.assertEqual(argv[argv.index("--baseline-agni") + 1], "b.exe")
            self.assertEqual((argv[argv.index("--sizes") + 1], argv[argv.index("--opts") + 1],
                              argv[argv.index("--opts-1m") + 1], argv[argv.index("--scenarios") + 1]),
                             ("1M", "O0", "O0", "cold,public"))
            self.assertEqual((argv[argv.index("--samples") + 1], argv[argv.index("--samples-1m") + 1]), ("7", "7"))
            self.assertEqual((argv[argv.index("--shape") + 1], argv[argv.index("--command") + 1]), ("vortex", "test"))
            for flag in ("--update", "--agni-env=A=1", "--agni-arg=-j", "--agni-arg=1", "--agni-counters"):
                self.assertIn(flag, argv)
            self.assertEqual(argv[argv.index("--lease-owner") + 1], "me")
            for flag in ("--baseline-cache", "--baseline-version", "--budgets", "--check"):
                self.assertNotIn(flag, argv)

        def test_reruns_go_one_block_at_a_time_and_stop_on_failure(self):
            args = types.SimpleNamespace(
                agni=Path("c"), work=Path("w"), label="L", seed=1, order_seed=7, quiet_cpu=25.0, lease_minutes=60.0,
                lease_margin=10.0, lease_poll=60.0, timeout=None, wait_idle=None, max_wait=None, lease=None,
                lease_owner="me", allow_no_windows_load=False, keep_work=False, agni_env=[], agni_arg=[],
                baseline_agni_arg=[], jobs=4, shape="classic", command="build", agni_counters=False)
            near = [{"size": "100k", "opt": "O0", "scenario": "cold"}, {"size": "100k", "opt": "O2", "scenario": "cold"},
                    {"size": "100k", "opt": "O0", "scenario": "public"}]
            calls = []
            with mock.patch.object(bench, "main", lambda argv: calls.append(argv) or 0):
                self.assertEqual(bench.near_budget_reruns(args, near, Path("o.json"), Path("b"), log=lambda _m: None), 0)
            self.assertEqual([(a[a.index("--opts") + 1], a[a.index("--scenarios") + 1]) for a in calls],
                             [("O0", "cold,public"), ("O2", "cold")])
            with mock.patch.object(bench, "main", lambda argv: 2):
                self.assertEqual(bench.near_budget_reruns(args, near, Path("o.json"), Path("b"), log=lambda _m: None), 2)


    class CachedMergeTests(unittest.TestCase):
        """T1.3: `merge` carries `cached_ab`, and a cached row never overwrites a measured one."""

        @staticmethod
        def cab(scenario="cold", ratio=0.5, **extra):
            return {"size": "10k", "opt": "O0", "scenario": scenario, "a": "agni", "b": "agni-baseline",
                    "ratio_median": ratio, "cached_from": {"source": "s"}} | extra

        def doc(self, results, cab=(), ab=()):
            return document(results, ab=ab) | {"cached_ab": list(cab)}

        def test_merge_keeps_old_cached_ab_and_replaces_the_same_comparison(self):
            old = self.doc([row("agni"), row("agni-baseline", cached_from={"source": "s"})], cab=[self.cab(ratio=0.5)])
            new = document([row("rust", samples=(1.0, 2.0, 3.0))])
            self.assertEqual(merged(old, new)["cached_ab"], [self.cab(ratio=0.5)], "a rust-only run keeps it")
            new = self.doc([row("agni", samples=(9.0, 9.0, 9.0)), row("agni-baseline", cached_from={"source": "s"})],
                           cab=[self.cab(ratio=0.9)])
            self.assertEqual(merged(old, new)["cached_ab"], [self.cab(ratio=0.9)])

        def test_run_without_a_cache_marks_old_cached_ab_stale(self):
            old = self.doc([row("agni"), row("agni-baseline", cached_from={"source": "s"})], cab=[self.cab()])
            out = merged(old, document([row("agni", samples=(9.0, 9.0, 9.0))]))
            self.assertIn("stale", out["cached_ab"][0])

        def test_live_pair_supersedes_the_cached_comparison(self):
            old = self.doc([row("agni"), row("agni-baseline", cached_from={"source": "s"})], cab=[self.cab()])
            new = document([row("agni"), row("agni-baseline")], ab=[ab_row()])
            out = merged(old, new)
            self.assertEqual(out["cached_ab"], [])
            self.assertEqual(out["ab"], [ab_row()])
            self.assertNotIn("cached_from", [r for r in out["results"] if r["tool"] == "agni-baseline"][0])

        def test_cached_row_never_replaces_a_measured_row_and_never_counts_as_contended(self):
            old = document([row("agni"), row("agni-baseline", samples=(7.0, 8.0, 9.0))])
            new = document([row("agni-baseline", contended=True, cached_from={"source": "s"})])
            out = merged(old, new)
            (base,) = [r for r in out["results"] if r["tool"] == "agni-baseline"]
            self.assertEqual(base["samples_ms"], [7.0, 8.0, 9.0])
            self.assertEqual(out["reruns"][-1]["kept_old"], [["10k", "O0", "cold", "agni-baseline"]])
            only_cached = merged(document([row("agni")]), new)
            self.assertEqual(only_cached["contended"], [], "a cached reference's flag describes another run")


    class MergeProvenanceTests(unittest.TestCase):
        """T1.4 carry (T1.3 review): per-row tool provenance, and no cached comparison over a refused cached row."""

        CACHED_TOOL = {"status": "cached", "version": "0.3.13", "cached_from": ["s.json"]}
        LIVE_TOOL = {"status": "ok", "version": "0.3.13", "path": "C:/baselines/0.3.13/agni.exe"}

        def test_live_rerun_keeps_provenance_of_the_cached_rows_that_stay(self):
            cached = {"source": "s.json", "commit": "a" * 40}
            old = document([row("agni", scenario="public"), row("agni-baseline", scenario="public", cached_from=cached),
                            row("agni", scenario="cold"), row("agni-baseline", scenario="cold", cached_from=cached)],
                           tools={"agni": {"version": "1"}, "agni-baseline": self.CACHED_TOOL})
            new = document([row("agni", scenario="cold"), row("agni-baseline", scenario="cold")],
                           tools={"agni": {"version": "1"}, "agni-baseline": self.LIVE_TOOL}, ab=[ab_row("cold")])
            out = merged(old, new)
            by = {(r["tool"], r["scenario"]): r for r in out["results"]}
            self.assertEqual(by[("agni-baseline", "public")]["cached_from"], cached, "the cached row still says where from")
            self.assertNotIn("tool_info", by[("agni-baseline", "public")])
            self.assertNotIn("cached_from", by[("agni-baseline", "cold")], "the live row replaced the cached one")
            self.assertEqual(out["tools"]["agni-baseline"], self.LIVE_TOOL)

        def test_changed_tool_record_is_stamped_on_the_live_rows_that_stay(self):
            old_tool = {"status": "ok", "version": "0.3.12"}
            old = document([row("agni-baseline", scenario="public"), row("agni-baseline", scenario="cold")],
                           tools={"agni-baseline": old_tool})
            new = document([row("agni-baseline", scenario="cold")], tools={"agni-baseline": self.LIVE_TOOL})
            out = merged(old, new)
            by = {r["scenario"]: r for r in out["results"]}
            self.assertEqual(by["public"]["tool_info"], old_tool, "kept row keeps the record it was measured with")
            self.assertNotIn("tool_info", by["cold"], "the new row is the file's tool record")
            self.assertEqual(out["tools"]["agni-baseline"], self.LIVE_TOOL)
            same = merged(old, document([row("agni-baseline", scenario="cold")], tools={"agni-baseline": old_tool}))
            self.assertTrue(all("tool_info" not in r for r in same["results"]), "equal records need no stamp")

        def test_cached_comparison_is_dropped_when_its_cached_row_was_not_kept(self):
            cab = {"size": "10k", "opt": "O0", "scenario": "cold", "a": "agni", "b": "agni-baseline",
                   "ratio_median": 0.5, "cached_from": {"source": "s"}}
            old = document([row("agni"), row("agni-baseline", samples=(7.0, 8.0, 9.0))]) | {"cached_ab": []}
            new = document([row("agni"), row("agni-baseline", cached_from={"source": "s"})]) | {"cached_ab": [cab]}
            out = merged(old, new)
            (base,) = [r for r in out["results"] if r["tool"] == "agni-baseline"]
            self.assertEqual(base["samples_ms"], [7.0, 8.0, 9.0], "the measured row stays")
            self.assertEqual(out["cached_ab"], [], "no comparison against a cached row that is not in the file")
            kept = merged(document([row("agni")]) | {"cached_ab": []}, new)
            self.assertEqual(kept["cached_ab"], [cab], "a kept cached row keeps its comparison")


    class OwnerTests(unittest.TestCase):
        def test_default_owner_is_unique_and_agni_side(self):
            owner = bench.default_owner()
            self.assertRegex(owner, r"^agni-[A-Za-z0-9_.]+-[A-Za-z0-9_.]+-\d+$")
            self.assertEqual(host_lease.side(owner), "agni")
            self.assertTrue(owner.endswith(f"-{os.getpid()}"))
            self.assertIn(f"-{sys.platform}-", owner, "a Windows run and a WSL run differ")


    class DebugFlagTests(unittest.TestCase):
        """`--debug BASE,CANDIDATE` against a baseline that predates --debug (H1.3a): `none` is its
    default build and is dropped; another level makes the baseline unavailable, never a bad flag."""

        def agni(self, help_text, args):
            with tempfile.TemporaryDirectory() as tmp:
                (Path(tmp) / ("agni" + bench.EXE)).write_bytes(b"")
                old_help, old_first = bench.tool_help, bench.first_line
                bench.tool_help, bench.first_line = (lambda agni: help_text), (lambda command: "agni 0.3.12")
                try:
                    return bench.Agni("agni-baseline", Path(tmp) / ("agni" + bench.EXE), extra_args=args)
                finally:
                    bench.tool_help, bench.first_line = old_help, old_first

        def test_old_baseline_drops_none(self):
            tool = self.agni("usage: agni build", ["-j", "1", "--debug=none"])
            self.assertEqual(tool.extra_args, ["-j", "1"])
            self.assertNotEqual(tool.status, "unavailable")
            tool.project, tool.opt = Path("p"), "O0"
            self.assertNotIn("--debug=none", tool.command())

        def test_old_baseline_other_level_unavailable(self):
            tool = self.agni("usage: agni build", ["--debug=full"])
            self.assertEqual(tool.status, "unavailable")
            self.assertIn("predates --debug", tool.reason)

        def test_single_tool_codegen_help_defaults_to_no_debug(self):
            with tempfile.TemporaryDirectory() as tmp:
                binary = Path(tmp) / ("agni" + bench.EXE)
                binary.write_bytes(b"sample")
                help_text = "  --debug=none|lines|full       Select debug information."
                run = types.SimpleNamespace(stdout=help_text, stderr="", returncode=0)
                with mock.patch.object(bench, "first_line", return_value="agni 0.5.0"), \
                        mock.patch.object(bench.subprocess, "run", return_value=run) as probe:
                    tool = bench.Agni("agni", binary)
                self.assertEqual(probe.call_args.args[0], [str(binary.resolve()), "help", "codegen"])
                tool.setup(Path(tmp), Path(tmp), "O0")
                self.assertEqual(tool.command().count("--debug=none"), 1)
                self.assertEqual(tool.describe()["paths"], {"agni": str(binary.resolve())})
                self.assertEqual(tool.describe()["sha256"], {"agni": bench.sha256(binary)})

        def test_new_baseline_keeps_level(self):
            tool = self.agni("--debug=none|lines|full       Select debug information.", ["--debug=none"])
            self.assertEqual(tool.extra_args, ["--debug=none"])

    return [("CleanupTests", CleanupTests), ("MergeTests", MergeTests), ("RatioTests", RatioTests), ("CpuClockTests", CpuClockTests), ("ContentionTests", ContentionTests), ("LeaseKeepingTests", LeaseKeepingTests), ("RunBlockTests", RunBlockTests), ("AgniEnvTests", AgniEnvTests), ("BenchFlagTests", BenchFlagTests), ("ReferenceCacheTests", ReferenceCacheTests), ("NearBudgetTests", NearBudgetTests), ("CachedMergeTests", CachedMergeTests), ("MergeProvenanceTests", MergeProvenanceTests), ("OwnerTests", OwnerTests), ("DebugFlagTests", DebugFlagTests)]


def _section_host_lease() -> list[tuple[str, type[unittest.TestCase]]]:
    """scripts/host_lease.py: shared-host lease protocol (free / held / expired / corrupt, wait file,
renew refusal, release only of our own records). Usage: test_host_lease.py WORK [unittest args]"""
    import datetime
    import json
    import os
    from pathlib import Path
    import shutil
    import sys
    import threading
    import time
    import unittest

    ROOT = _AGNI_REPO_ROOT
    WORK = get_work_dir()
    pass
    sys.path.insert(0, str(ROOT / "scripts"))
    import host_lease  # noqa: E402


    def quiet(_message):
        pass


    def atomic_write(path, content):
        """Stand-in peer write: temp file + rename, so a concurrent acquire never reads a half-written
    (e.g. just truncated, empty) file - which it would rightly treat as corrupt = free."""
        data = content.encode() if isinstance(content, str) else content
        temp = path.with_name(f"{path.name}.test-{threading.get_ident()}.tmp")
        temp.write_bytes(data)
        host_lease._retry(lambda: os.replace(temp, path))


    class LeaseTests(unittest.TestCase):
        def setUp(self):
            if WORK.exists():
                shutil.rmtree(WORK)
            WORK.mkdir(parents=True)
            host_lease._presumed_gone.clear()
            self.thread_errors = []  # an exception in a helper thread fails the test (not just a printout)
            self.hook, threading.excepthook = threading.excepthook, lambda info: self.thread_errors.append(
                f"{info.exc_type.__name__}: {info.exc_value}")
            self.path = WORK / "host-lease.json"
            self.wait = WORK / "host-lease.wait.json"

        def tearDown(self):
            threading.excepthook = self.hook
            self.assertEqual(self.thread_errors, [], "helper thread raised")

        def put(self, owner, minutes):
            start = host_lease.now()
            atomic_write(self.path, json.dumps({"owner": owner, "purpose": "test", "start": host_lease.stamp(start),
                                             "until": host_lease.stamp(start + datetime.timedelta(minutes=minutes))}))

        def test_missing_lease_is_free(self):
            record = host_lease.acquire(self.path, "crux", 30, "bench", log=quiet)
            self.assertEqual(json.loads(self.path.read_text()), record)
            until = host_lease.parse(record["until"]) - host_lease.parse(record["start"])
            self.assertEqual(until, datetime.timedelta(minutes=30))
            self.assertEqual(sorted(p.name for p in WORK.iterdir()), ["host-lease.json"], "no temp files left")

        def test_minutes_capped_at_sixty(self):
            record = host_lease.acquire(self.path, "crux", 600, "bench", log=quiet)
            span = host_lease.parse(record["until"]) - host_lease.parse(record["start"])
            self.assertEqual(span, datetime.timedelta(minutes=60))

        def test_corrupt_lease_is_free_and_logged(self):
            logged = []
            for text in ("{not json", "[]", '{"owner": "vortex", "until": "yesterday"}', ""):
                with self.subTest(text=text):
                    atomic_write(self.path, text)
                    logged.clear()
                    self.assertIsNotNone(host_lease.acquire(self.path, "crux", 5, "bench", log=logged.append))
                    self.assertTrue(any("ignoring" in line for line in logged), logged)
                    self.assertEqual(json.loads(self.path.read_text())["owner"], "crux")

        def test_expired_lease_is_free(self):
            self.put("vortex", -1)
            self.assertIsNotNone(host_lease.acquire(self.path, "crux", 5, "bench", max_wait=0, log=quiet))

        def test_active_lease_of_other_blocks_and_announces_wait(self):
            self.put("vortex", 10)
            self.assertIsNone(host_lease.acquire(self.path, "crux", 5, "bench", poll=0.05, max_wait=0.2, log=quiet))
            self.assertEqual(json.loads(self.path.read_text())["owner"], "vortex", "never steals an active lease")
            self.assertFalse(self.wait.exists(), "gave up: wait file withdrawn")

        def test_waits_until_released(self):
            self.put("vortex", 10)
            seen = {}

            def other_side():
                while not self.wait.exists():
                    time.sleep(0.01)
                seen["wait"] = host_lease.read(self.wait, log=quiet)
                self.assertTrue(host_lease.someone_waiting(self.path, "vortex", log=quiet))
                host_lease.release(self.path, "vortex", log=quiet)
            thread = threading.Thread(target=other_side)
            thread.start()
            record = host_lease.acquire(self.path, "crux", 5, "bench", poll=0.05, max_wait=30, log=quiet)
            thread.join()
            self.assertEqual(record["owner"], "crux")
            self.assertEqual(seen["wait"]["owner"], "crux")
            self.assertFalse(self.wait.exists(), "our wait file is removed once we hold the lease")

        def test_renew_refused_while_other_waits(self):
            host_lease.acquire(self.path, "crux", 5, "bench", log=quiet)
            self.assertIsNotNone(host_lease.renew(self.path, "crux", 5, "bench", log=quiet))
            atomic_write(self.wait, json.dumps({"owner": "vortex", "since": host_lease.stamp(host_lease.now())}))
            self.assertIsNone(host_lease.renew(self.path, "crux", 5, "bench", log=quiet))

        def test_release_only_own_records(self):
            self.put("vortex", 10)
            atomic_write(self.wait, json.dumps({"owner": "vortex", "since": host_lease.stamp(host_lease.now())}))
            host_lease.release(self.path, "crux", log=quiet)
            self.assertTrue(self.path.exists() and self.wait.exists())
            host_lease.release(self.path, "vortex", log=quiet)
            self.assertFalse(self.path.exists() or self.wait.exists())

        def test_yield_lets_the_waiter_in(self):
            """Renew refused -> release -> queue again: the waiting owner must get the host first."""
            order = []
            host_lease.acquire(self.path, "crux-a", 30, "bench", log=quiet)

            def other_side():
                record = host_lease.acquire(self.path, "vortex", 30, "build", poll=0.2, max_wait=20, log=quiet)
                order.append(("vortex", record is not None))
                time.sleep(0.3)
                host_lease.release(self.path, "vortex", log=quiet)
            thread = threading.Thread(target=other_side)
            thread.start()
            deadline = time.monotonic() + 10
            while not host_lease.someone_waiting(self.path, "crux-a", log=quiet) and time.monotonic() < deadline:
                time.sleep(0.01)
            self.assertIsNone(host_lease.renew(self.path, "crux-a", 30, "bench", log=quiet), "renew refused")
            host_lease.release(self.path, "crux-a", log=quiet)
            record = host_lease.acquire(self.path, "crux-a", 30, "bench", poll=0.2, max_wait=20, log=quiet)
            order.append(("crux-a", record is not None))
            thread.join()
            self.assertEqual(order, [("vortex", True), ("crux-a", True)])

        def test_stale_lease_has_one_winner(self):
            for trial in range(40):
                with self.subTest(trial=trial):
                    self.put("vortex", -1)
                    barrier = threading.Barrier(2)
                    won = []

                    def contender(name):
                        barrier.wait()
                        won.append(host_lease.acquire(self.path, name, 5, "bench", poll=0.01, max_wait=0, log=quiet))
                    threads = [threading.Thread(target=contender, args=(f"crux-{i}",)) for i in range(2)]
                    for thread in threads:
                        thread.start()
                    for thread in threads:
                        thread.join()
                    winners = [r for r in won if r is not None]
                    self.assertEqual(len(winners), 1, won)
                    self.assertEqual(host_lease.read(self.path, log=quiet), winners[0])
                    self.assertEqual(sorted(p.name for p in WORK.iterdir()), ["host-lease.json"], "no temp / tomb")

        def test_release_never_deletes_a_takeover(self):
            """Our lease is taken over between the owner check and the delete: the new lease survives."""
            host_lease.acquire(self.path, "crux-a", 5, "bench", log=quiet)
            original = host_lease._decode
            path = self.path

            def takeover_after_check(raw, where, log):
                result = original(raw, where, log)
                if Path(where) == path:
                    self.put("vortex", 10)
                return result
            host_lease._decode = takeover_after_check
            try:
                host_lease.release(self.path, "crux-a", log=quiet)
            finally:
                host_lease._decode = original
            self.assertEqual(host_lease.read(self.path, log=quiet)["owner"], "vortex")

        def test_until_capped_at_start_plus_sixty(self):
            start = host_lease.now()
            atomic_write(self.path, json.dumps({"owner": "vortex", "start": host_lease.stamp(start),
                                             "until": host_lease.stamp(start + datetime.timedelta(hours=10))}))
            self.assertIsNotNone(host_lease.holder(self.path, log=quiet), "capped, still within 60 min")
            start -= datetime.timedelta(hours=2)
            atomic_write(self.path, json.dumps({"owner": "vortex", "start": host_lease.stamp(start),
                                             "until": host_lease.stamp(start + datetime.timedelta(hours=10))}))
            logged = []
            self.assertIsNone(host_lease.holder(self.path, log=logged.append), "capped at start + 60 min: expired")
            self.assertTrue(any("capped" in line for line in logged), logged)

        def test_wait_file_reasserted_but_never_clobbered(self):
            self.put("vortex", 10)
            atomic_write(self.wait, json.dumps({"owner": "other", "since": host_lease.stamp(host_lease.now())}))
            seen = []

            def other_withdraws():
                time.sleep(0.15)
                seen.append(host_lease.read(self.wait, log=quiet)["owner"])
                self.wait.unlink()
                deadline = time.monotonic() + 5
                while not self.wait.exists() and time.monotonic() < deadline:
                    time.sleep(0.01)
                seen.append(host_lease.read(self.wait, log=quiet)["owner"])
            thread = threading.Thread(target=other_withdraws)
            thread.start()
            host_lease.acquire(self.path, "crux-a", 5, "bench", poll=0.05, max_wait=1.0, log=quiet)
            thread.join()
            self.assertEqual(seen, ["other", "crux-a"])

        def waiting(self, owner, poll_s):
            atomic_write(self.wait, json.dumps({"owner": owner, "since": host_lease.stamp(host_lease.now()),
                                             "poll_s": poll_s}))

        def test_backoff_for_a_silent_waiter_is_bounded(self):
            self.waiting("vortex", 0.1)
            silent = self.wait.read_bytes()
            logged = []
            begin = time.monotonic()
            record = host_lease.acquire(self.path, "crux-a", 5, "bench", poll=0.1, slack=0.1, log=logged.append)
            elapsed = time.monotonic() - begin
            self.assertIsNotNone(record)
            self.assertGreaterEqual(elapsed, 0.3)
            self.assertLess(elapsed, 5)
            self.assertTrue(any("presumed gone" in line for line in logged), logged)
            host_lease.release(self.path, "crux-a", log=quiet)
            atomic_write(self.wait, silent)  # the same stale record shows up again (e.g. removal raced)
            logged.clear()
            host_lease.acquire(self.path, "crux-a", 5, "bench", poll=0.1, slack=0.1, log=logged.append)
            self.assertFalse(any("letting it go first" in line for line in logged),
                             f"same silent waiter: no second back-off: {logged}")

        def test_waiter_without_poll_gets_the_default_window(self):
            """A wait record without poll_s (older or foreign writer) is given DEFAULT_POLL_S (scaled here)."""
            atomic_write(self.wait, json.dumps({"owner": "vortex", "since": host_lease.stamp(host_lease.now())}))
            default = host_lease.DEFAULT_POLL_S
            host_lease.DEFAULT_POLL_S = 0.5
            try:
                logged = []
                begin = time.monotonic()
                record = host_lease.acquire(self.path, "crux-a", 5, "bench", poll=0.05, slack=0.1, log=logged.append)
                elapsed = time.monotonic() - begin
            finally:
                host_lease.DEFAULT_POLL_S = default
            self.assertIsNotNone(record)
            self.assertGreaterEqual(elapsed, 1.0, "window 2 * 0.5 + 0.1, not 2 * own 0.05 poll + 0.1")
            self.assertTrue(any("presumed gone" in line for line in logged), logged)

        def test_dead_waiter_does_not_starve_a_live_one(self):
            """A hard-killed waiter's file stays up. Once the holder presumes it gone, a live third party
        must be able to queue and get the host (not be locked out while the holder renews freely)."""
            self.waiting("crux-dead", 0.1)
            self.assertIsNotNone(host_lease.acquire(self.path, "crux-a", 30, "bench", poll=0.1, slack=0.1, log=quiet))
            got = {}

            def live_waiter():
                got["b"] = host_lease.acquire(self.path, "vortex", 30, "build", poll=0.1, slack=0.1, max_wait=3,
                                              log=quiet)
            thread = threading.Thread(target=live_waiter)
            thread.start()
            deadline = time.monotonic() + 4
            while thread.is_alive() and time.monotonic() < deadline:  # crux-a's bench: renew before each build
                if host_lease.renew(self.path, "crux-a", 30, "bench", log=quiet) is None:
                    host_lease.release(self.path, "crux-a", log=quiet)  # yield
                    break
                time.sleep(0.05)
            thread.join()
            self.assertIsNotNone(got.get("b"), "live waiter got the host")
            self.assertEqual(host_lease.read(self.path, log=quiet)["owner"], "vortex")

        def test_slow_polling_waiter_is_not_presumed_gone(self):
            """The back-off window follows the waiter's stated poll, not just our own faster one."""
            host_lease.acquire(self.path, "crux-a", 30, "bench", log=quiet)
            got = {}

            def slow_waiter():
                got["b"] = host_lease.acquire(self.path, "vortex", 30, "build", poll=1.5, slack=0.1, max_wait=10,
                                              log=quiet)
                host_lease.release(self.path, "vortex", log=quiet)
            thread = threading.Thread(target=slow_waiter)
            thread.start()
            deadline = time.monotonic() + 5
            while not self.wait.exists() and time.monotonic() < deadline:
                time.sleep(0.01)
            self.assertEqual(host_lease.read(self.wait, log=quiet).get("poll_s"), 1.5, "waiter states its poll")
            host_lease.release(self.path, "crux-a", log=quiet)  # yield right after its poll: next one in 1.5 s
            logged = []
            record = host_lease.acquire(self.path, "crux-a", 30, "bench", poll=0.05, slack=0.1, max_wait=15,
                                        log=logged.append)
            thread.join()
            self.assertIsNotNone(got.get("b"), "slow waiter got the host first")
            self.assertIsNotNone(record)
            self.assertFalse(any("presumed gone" in line for line in logged), logged)

        def test_waiter_poll_is_bounded(self):
            self.assertEqual(host_lease._waiter_poll({"poll_s": 1e12}), host_lease.MAX_POLL_S)
            for bad in (None, {}, {"poll_s": -1}, {"poll_s": "5"}, {"poll_s": True}, {"poll_s": float("nan")}):
                with self.subTest(bad=bad):
                    self.assertEqual(host_lease._waiter_poll(bad), host_lease.DEFAULT_POLL_S)

        def test_changed_wait_record_restarts_the_backoff(self):
            """The record is swapped at acquire's first look after it started deferring (inside its own
        loop, no helper thread), so no scheduling stall can let the first window expire unseen."""
            self.waiting("vortex", 0.1)
            logged = []
            swapped = []
            original = host_lease._waiting

            def swap_then_look(*args):
                if not swapped and any("letting it go first" in line for line in logged):
                    self.waiting("other", 0.1)
                    swapped.append(time.monotonic())
                return original(*args)
            host_lease._waiting = swap_then_look
            try:
                host_lease.acquire(self.path, "crux-a", 5, "bench", poll=0.1, slack=0.6, log=logged.append)
            finally:
                host_lease._waiting = original
            done = time.monotonic()
            self.assertEqual(len(swapped), 1)
            self.assertGreaterEqual(done - swapped[0], 0.8, "window (2 * 0.1 + 0.6 s) restarted at the swap")
            self.assertEqual(sum("letting it go first" in line for line in logged), 2, logged)
            self.assertTrue(any("other did not take" in line for line in logged), logged)
            self.assertFalse(self.wait.exists())

        def test_future_start_is_invalid(self):
            start = host_lease.now() + datetime.timedelta(days=365 * 70)
            atomic_write(self.path, json.dumps({"owner": "vortex", "start": host_lease.stamp(start),
                                             "until": host_lease.stamp(start + datetime.timedelta(minutes=30))}))
            logged = []
            self.assertIsNone(host_lease.holder(self.path, log=logged.append), "start in 2096: free")
            self.assertTrue(any("future" in line for line in logged), logged)
            start = host_lease.now() + datetime.timedelta(minutes=2)
            atomic_write(self.path, json.dumps({"owner": "vortex", "start": host_lease.stamp(start),
                                             "until": host_lease.stamp(start + datetime.timedelta(minutes=30))}))
            self.assertIsNotNone(host_lease.holder(self.path, log=quiet), "2 min skew tolerated")
            self.assertIsNone(host_lease.acquire(self.path, "crux-a", 5, "bench", max_wait=0, log=quiet))
            self.path.unlink()
            start = host_lease.now() + datetime.timedelta(days=365 * 70)
            atomic_write(self.path, json.dumps({"owner": "vortex", "start": host_lease.stamp(start),
                                             "until": host_lease.stamp(start + datetime.timedelta(minutes=30))}))
            self.assertIsNotNone(host_lease.acquire(self.path, "crux-a", 5, "bench", max_wait=0, log=quiet),
                                 "a future lease is taken over like a stale one")

        def renew_with_left(self, left):
            """Renew our lease with `left` remaining; returns (record, number of rename-over calls)."""
            start = host_lease.now() - datetime.timedelta(minutes=5)
            atomic_write(self.path, json.dumps({"owner": "crux-a", "purpose": "bench", "start": host_lease.stamp(start),
                                             "until": host_lease.stamp(host_lease.now() + left)}))
            original = host_lease._replace
            replaced = []
            host_lease._replace = lambda *a: (replaced.append(a), original(*a))
            try:
                record = host_lease.renew(self.path, "crux-a", 30, "bench", log=quiet)
            finally:
                host_lease._replace = original
            self.assertEqual(host_lease.read(self.path, log=quiet), record)
            self.assertEqual(sorted(p.name for p in WORK.iterdir()), ["host-lease.json"])
            return record, len(replaced)

        def test_renew_near_expiry_never_renames_over(self):
            """A peer whose clock runs up to FUTURE_START (5 min) ahead may already see our lease expire
        and take it over; within that much of expiry our renewal must go through the tombstone check
        (and fail on a takeover), never silently rename over its lease."""
            for left in (datetime.timedelta(seconds=10), datetime.timedelta(minutes=4),
                         host_lease.FUTURE_START + datetime.timedelta(seconds=30)):
                with self.subTest(left=left):
                    self.assertEqual(self.renew_with_left(left)[1], 0, "renewed via tombstone + link")
            self.assertEqual(self.renew_with_left(datetime.timedelta(minutes=20))[1], 1, "far from expiry: rename")

        def test_stamps_need_a_utc_offset(self):
            """Windows and WSL may run in different time zones: a stamp without an offset is ambiguous,
        so the lease is invalid (free, logged) instead of read in the local zone."""
            start = datetime.datetime.now()
            atomic_write(self.path, json.dumps({"owner": "vortex", "start": start.isoformat(),
                                             "until": (start + datetime.timedelta(minutes=30)).isoformat()}))
            logged = []
            self.assertIsNone(host_lease.holder(self.path, log=logged.append), "offset-less lease: free")
            self.assertTrue(any("valid 'start'" in line for line in logged), logged)
            self.assertIsNotNone(host_lease.acquire(self.path, "crux-a", 5, "bench", max_wait=0, log=quiet))
            self.assertEqual(host_lease.read(self.path, log=quiet)["owner"], "crux-a")

        def test_context_manager_releases_on_failure(self):
            with self.assertRaises(RuntimeError):
                with host_lease.lease(self.path, "crux", 5, "bench", log=quiet):
                    self.assertTrue(self.path.exists())
                    raise RuntimeError("block failed")
            self.assertFalse(self.path.exists())

    return [("LeaseTests", LeaseTests)]


def _section_incremental_fuzz_replay() -> list[tuple[str, type[unittest.TestCase]]]:
    """scripts/incremental_fuzz.py replay (P1c 16): a regression entry replays its own sequence.
The build and the comparison are stubbed (no agni runs): a fault is injected at the 4th op of every
sequence, so a sequence fails exactly when its drawn op count is >= 4. Sequences are found under
--max-ops 6, saved, then replayed under --max-ops 4: the replay must use the recorded max_ops, show
the same op list, and fail again; an entry whose recorded ops are tampered must fail as diverged.
Usage: test_incremental_fuzz.py AGNI WORK [unittest args]"""
    import contextlib
    import io
    import json
    import os
    from pathlib import Path
    import sys
    import tempfile
    import unittest

    os.environ.setdefault("AGNI_STD_CACHE", "off")

    ROOT = _AGNI_REPO_ROOT
    sys.path.insert(0, str(ROOT / "scripts"))
    import incremental_fuzz  # noqa: E402

    AGNI = get_compiler()

    WORK = get_work_dir()
    FAIL_AT = 5  # compare() call 1 = the cold build, call k = op k - 1: the 4th op fails
    calls = 0


    def stub_build(agni, app, timings):
        (app / ".agni").mkdir(exist_ok=True)  # the sequence moves it aside for the clean build
        return {"agni_exit": 0}


    def stub_compare(incremental, clean, expected, failing=False):
        nonlocal calls
        calls += 1
        return ["injected fault"] if calls == FAIL_AT else []


    real_build = incremental_fuzz.build
    real_compare = incremental_fuzz.compare
    real_run_sequence = incremental_fuzz.run_sequence


    def counting_run_sequence(*args):
        nonlocal calls
        calls = 0
        return real_run_sequence(*args)


    def fuzz(work, *argv):
        out, err = io.StringIO(), io.StringIO()
        incremental_fuzz.build, incremental_fuzz.compare = stub_build, stub_compare
        incremental_fuzz.run_sequence = counting_run_sequence
        try:
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
                rc = incremental_fuzz.main(["--agni", __file__, "--work", str(work), "--size", "10k", "--lines", "1500",
                                            "--modules", "5", *argv])
        finally:
            incremental_fuzz.build, incremental_fuzz.compare = real_build, real_compare
            incremental_fuzz.run_sequence = real_run_sequence
        return rc, err.getvalue()


    class Replay(unittest.TestCase):
        def test_replay_uses_recorded_max_ops(self):
            work = Path(WORK) if WORK else Path(tempfile.mkdtemp(prefix="fuzz-replay-"))
            saved = work / "regressions.json"
            saved.unlink(missing_ok=True)
            rc, _ = fuzz(work, "--sequences", "24", "--max-ops", "6", "--regressions", str(saved))
            self.assertEqual(rc, 1)
            entries = json.loads(saved.read_text())
            self.assertGreater(len(entries), 1)
            for entry in entries:
                self.assertEqual(entry["max_ops"], 6)
                self.assertEqual(len(entry["ops"]), 4)  # stopped by the fault at the 4th op

            rc, err = fuzz(work, "--sequences", "0", "--max-ops", "4", "--replay", str(saved))
            self.assertEqual(rc, 1)
            self.assertEqual(err.count("FAILED after"), len(entries))  # every entry reproduces its failure
            for entry in entries:
                self.assertIn(f"seed {entry['seed']} sequence {entry['sequence']} FAILED after {entry['ops']}", err)
            self.assertNotIn("diverged", err)

            # Old behaviour (the replay's own --max-ops, 4): the op count differs for some entry. Shown by
            # drawing the count the way run_sequence does.
            redrawn = [1 + incremental_fuzz.Rng(entry["seed"] * 1_000_003 + entry["sequence"]).below(4)
                       for entry in entries]
            self.assertTrue(any(count != len(entry["ops"]) or count < 4 for count, entry in zip(redrawn, entries)))

            entries[0]["ops"] = entries[0]["ops"][:-1] + ["touch nothing.agni"]
            saved.write_text(json.dumps(entries))
            rc, err = fuzz(work, "--sequences", "0", "--max-ops", "4", "--replay", str(saved))
            self.assertEqual(rc, 1)
            self.assertEqual(err.count("replay diverged"), 1)

        def test_annotations_overlay_runs_all_ops(self):
            work = Path(WORK) if WORK else Path(tempfile.mkdtemp(prefix="fuzz-ann-"))
            saved = work / "ann-regressions.json"
            saved.unlink(missing_ok=True)
            rc, _ = fuzz(work, "--sequences", "8", "--max-ops", "6", "--annotations", "--regressions", str(saved))
            self.assertEqual(rc, 1)
            entries = json.loads(saved.read_text())
            self.assertTrue(any(entry.get("annotations") for entry in entries))
            self.assertTrue(any(op.startswith("annotations ") for entry in entries for op in entry["ops"]))
            rc, err = fuzz(work, "--sequences", "0", "--max-ops", "4", "--replay", str(saved))
            self.assertEqual(rc, 1)
            self.assertNotIn("diverged", err)
            run_dir = work / "run"
            provider_texts = [p.read_text() for p in (run_dir / "app" / "src").glob("*.agni")]
            self.assertTrue(any("pub struct ATag" in t and "pub struct AnnRec" in t for t in provider_texts))
            main_text = (run_dir / "app" / "src" / "main.agni").read_text()
            self.assertIn("fn ann_check<T: meta::Record>(): u64", main_text)

        def test_daemon_mode_live_parity(self):
            # Phase 4A M3: live differential fuzzing comparing --daemon incremental builds against
            # clean --no-daemon builds across gen/keep/touch/import/drop/generic/flag/conform ops.
            self.assertIsNotNone(AGNI, "pass the current build's agni binary")
            self.assertTrue(AGNI.is_file(), str(AGNI))
            work = (Path(WORK) / "daemon-fuzz") if WORK else Path(tempfile.mkdtemp(prefix="fuzz-daemon-"))
            work.mkdir(parents=True, exist_ok=True)
            out, err = io.StringIO(), io.StringIO()
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
                rc = incremental_fuzz.main([
                    "--agni", str(AGNI),
                    "--work", str(work),
                    "--seed", "7",
                    "--sequences", "2",
                    "--max-ops", "4",
                    "--size", "10k",
                    "--lines", "400",
                    "--modules", "5",
                    "--generic",
                    "--flags",
                    "--conform",
                    "--daemon",
                ])
            self.assertEqual(rc, 0, out.getvalue() + "\n" + err.getvalue())
            self.assertIn("0 failed", out.getvalue())

    return [("Replay", Replay)]


def _section_runtime_struct_step() -> list[tuple[str, type[unittest.TestCase]]]:
    """scripts/benchmark_runtime.py struct_step call-site evidence: the kernel loop must hold exactly one
call to an out-of-line `step` (one xorshift round per call). Canned COFF / ELF disassembly cases plus a
live build: the real kernel passes, a mutant whose `step` lost `noinline` (inlined) fails.
Usage: test_runtime_struct_step.py AGNI WORK [unittest args]"""
    import json
    import os
    from pathlib import Path
    import shutil
    import sys
    import unittest

    ROOT = _AGNI_REPO_ROOT
    sys.path.insert(0, str(ROOT / "scripts"))
    import benchmark_runtime as bench  # noqa: E402

    COMPILER = get_compiler()

    WORK = get_work_dir()
    STEP_COFF = """
0000000000000000 <agni_fn_runtime_bench$step>:
       0:      \tsubq\t$0x28, %rsp
       4:      \tincq\t%r8
       7:      \tje\t0x42 <agni_fn_runtime_bench$step+0x42>
       e:      \tmovl\t%edx, %r10d
      11:      \tshll\t$0xd, %r10d
      15:      \txorl\t%edx, %r10d
      1b:      \tshrl\t$0x11, %edx
      24:      \tshll\t$0x5, %r10d
      37:      \tmovl\t%r10d, (%rcx)
      41:      \tretq
      42:      \tleaq\t0x10(%rip), %rcx
      5c:      \tcallq\t0x61 <agni_fn_runtime_bench$step+0x61>
\t\t000000000000005d:  IMAGE_REL_AMD64_REL32\tagni_panic
      61:      \tint3
"""

    KERNEL_COFF = """
0000000000000070 <agni_fn_runtime_bench$kernel>:
      70:      \tpushq\t%rsi
      86:      \tmovl\t$0x5f5e100, %edi
      a0:      \tmovq\t%rax, 0x20(%rsp)
      a5:      \tmovq\t%rsi, %rcx
      a8:      \tcallq\t0xad <agni_fn_runtime_bench$kernel+0x3d>
\t\t00000000000000a9:  IMAGE_REL_AMD64_REL32\tagni_fn_runtime_bench$step
      ad:      \tmovl\t0x28(%rsp), %edx
      c0:      \tdecl\t%edi
      c2:      \tjne\t0xa0 <agni_fn_runtime_bench$kernel+0x30>
      cc:      \tretq
"""

    # ELF, call resolved in-section by the assembler: no relocation, exact `<symbol>` target.
    KERNEL_ELF = """
0000000000000070 <agni_fn_runtime_bench$kernel>:
      a0:      \tmovq\t%rax, 0x20(%rsp)
      a8:      \tcallq\t0x0 <agni_fn_runtime_bench$step>
      c0:      \tdecl\t%edi
      c2:      \tjne\t0xa0 <agni_fn_runtime_bench$kernel+0x30>
      cc:      \tretq
"""

    C_ELF = """
0000000000000000 <step>:
       0:      \tmovl\t(%rdi), %eax
       8:      \tshll\t$0xd, %eax
      12:      \tshrl\t$0x11, %ecx
      1b:      \tshll\t$0x5, %eax
      25:      \tretq
0000000000000000 <kernel>:
      50:      \tmovl\t%eax, 0x40(%rsp)
      6b:      \tcallq\t0x70 <kernel+0x70>
\t\t000000000000006c:  R_X86_64_PLT32\t.text.step-0x4
      87:      \tdecl\t%ebp
      89:      \tjne\t0x50 <kernel+0x50>
      98:      \tretq
"""


    class CannedTests(unittest.TestCase):
        def test_coff_loop_call_passes(self):
            evidence = bench.call_site_evidence(STEP_COFF + KERNEL_COFF, 100_000_000)
            self.assertEqual(evidence["loop"], "a0-c2")
            self.assertEqual(evidence["step_calls_per_run"], 100_000_000)
            self.assertEqual(evidence["loop_instructions"], 6)
            self.assertEqual(evidence["step_hot_path_instructions"], 10)  # entry to first ret, cold panic path excluded
            self.assertEqual(evidence["static_instructions_per_iteration"], 16)

        def test_elf_in_section_call_and_section_relocation(self):
            self.assertEqual(bench.call_site_evidence(STEP_COFF + KERNEL_ELF, 10)["step"], "agni_fn_runtime_bench$step")
            self.assertEqual(bench.call_site_evidence(C_ELF, 10)["loop"], "50-89")

        def test_inlined_step_fails(self):
            inlined = KERNEL_COFF.replace("      ad:      \tmovl\t0x28(%rsp), %edx",
                                          "      ad:      \tshll\t$0xd, %edx").replace("IMAGE_REL_AMD64_REL32\tagni_fn_runtime_bench$step", "IMAGE_REL_AMD64_REL32\tother")
            with self.assertRaisesRegex(RuntimeError, "kernel shifts"):
                bench.call_site_evidence(inlined, 10)

        def test_call_outside_loop_fails(self):
            hoisted = KERNEL_COFF.replace("      a0:      \tmovq", "      a9:      \tmovq").replace("0xa0 <", "0xa9 <")
            with self.assertRaisesRegex(RuntimeError, "exactly one call"):
                bench.call_site_evidence(STEP_COFF + hoisted, 10)

        def test_two_calls_per_iteration_fail(self):
            doubled = KERNEL_COFF.replace("      ad:      \tmovl\t0x28(%rsp), %edx",
                                          "      ad:      \tcallq\t0x0 <agni_fn_runtime_bench$step>")
            with self.assertRaisesRegex(RuntimeError, "exactly one call"):
                bench.call_site_evidence(STEP_COFF + doubled, 10)

        def test_step_with_loop_or_missing_round_fails(self):
            looped = STEP_COFF.replace("      41:      \tretq", "      41:      \tjne\t0x4 <x>")
            with self.assertRaisesRegex(RuntimeError, "straight-line"):
                bench.call_site_evidence(looped + KERNEL_COFF, 10)
            with self.assertRaisesRegex(RuntimeError, "one out-of-line step"):
                bench.call_site_evidence(KERNEL_COFF, 10)


    class LiveTests(unittest.TestCase):
        """Real agni -O2 output: the call survives; without `noinline` LLVM inlines it and the check fails."""

        @classmethod
        def setUpClass(cls):
            cache = bench.cache_values(COMPILER.parent)
            cls.env = dict(os.environ)
            for variable in ("INCLUDE", "LIB"):
                if cache.get("AGNI_HOST_" + variable):
                    cls.env[variable] = cache["AGNI_HOST_" + variable]
            clang = Path(cache["AGNI_CLANG"])
            cls.objdump = clang.with_name("llvm-objdump.exe" if os.name == "nt" else "llvm-objdump-23")
            shutil.rmtree(WORK, ignore_errors=True)
            WORK.mkdir(parents=True)

        def assembly(self, name, text):
            folder = WORK / name
            folder.mkdir()
            source, binary = folder / "main.agni", folder / ("program.exe" if os.name == "nt" else "program")
            source.write_text(text, encoding="utf-8")
            bench.execute([COMPILER, "build", source, "-o", binary, "--release", "--format", "json"], WORK, self.env)
            bench.execute([binary], WORK, self.env)  # output oracle: the run did all the rounds
            metadata = next(path for path in (WORK / ".agni/compiler/cache").glob("*/metadata.json")
                            if json.loads(path.read_text())["output"] == str(binary))
            # --release: per-module CGUs (D-P2.30); cgus[0] = unit 0, whose store object holds the kernel.
            key = json.loads(metadata.read_text())["cgus"][0]["key"]
            bench.retained_kernel(self.objdump, metadata.parent.parent.parent / "objects" / (key + ".o"), folder, self.env)
            return (folder / "assembly.txt").read_text(encoding="utf-8")

        def test_kernel_calls_step_and_inlined_mutant_fails(self):
            texts, _ = bench.aggregate_sources("struct_step", 1000)
            evidence = bench.call_site_evidence(self.assembly("real", texts["agni"]), 1000)
            self.assertEqual(evidence["step_calls_per_iteration"], 1)
            mutant = texts["agni"].replace("@codegen::noinline fn step", "fn step")
            self.assertNotEqual(mutant, texts["agni"])
            with self.assertRaisesRegex(RuntimeError, "kernel shifts"):
                bench.call_site_evidence(self.assembly("inlined", mutant), 1000)

    return [("CannedTests", CannedTests), ("LiveTests", LiveTests)]


def _section_benchmark_checks() -> list[tuple[str, type[unittest.TestCase]]]:
    """Unit tests for scripts/benchmark_checks.py using fake compiler binaries."""


    import hashlib
    import json
    import os
    from pathlib import Path
    import stat
    import sys
    import tempfile
    import unittest
    from unittest import mock

    ROOT = _AGNI_REPO_ROOT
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

    return [("BenchmarkChecksTests", BenchmarkChecksTests)]


def _section_corpus_manifest() -> list[tuple[str, type[unittest.TestCase]]]:
    """Validation tests for benchmarks/performance/corpus-manifest.json and 500k generator preset."""


    import json
    import re
    import sys
    import unittest
    from pathlib import Path

    ROOT = _AGNI_REPO_ROOT
    MANIFEST_PATH = ROOT / "benchmarks" / "performance" / "corpus-manifest.json"
    OVERLAY_PATH = ROOT / "benchmarks" / "performance" / "host-overlay.example.json"
    sys.path.insert(0, str(ROOT / "scripts"))
    import gen_project  # noqa: E402

    REQUIRED_FIELDS = (
        "id",
        "kind",
        "source_id",
        "commit",
        "entry",
        "lockfile_digest",
        "compatibility",
        "seed",
        "source_digest",
        "expected_oracle",
        "edit_procedure",
        "restore_check",
        "owner",
    )

    REQUIRED_FIXTURE_IDS = (
        "classic-10k",
        "classic-100k",
        "classic-500k",
        "classic-1m",
        "synthetic-vortex",
        "synthetic-mixed",
        "stdlib-everyday",
        "grain",
        "kiln",
        "rhift",
        "veyl",
        "vortex-crux",
        "warp",
        "spindle",
    )

    PINNED_10K_FULL = "0dedf007e3cdde75d09b3ac38b3d874afd86c4917a077a9932f8fb849d47bde7"
    PINNED_10K_AGNI = "46172b90087aa6497316225a85b1fc524990fe448c27e9190dde507833140dcf"

    ABS_PATH_PATTERNS = (
        re.compile(r"(?<![A-Za-z])[A-Za-z]:[\\/]"),
        re.compile(r"\\\\[^\\]"),
        re.compile(r"(?:^|[\s\"'])/(?:Users|home|mnt|var|tmp|opt)/"),
        re.compile(r"file://"),
    )


    def _iter_strings(value: object):
        if isinstance(value, str):
            yield value
        elif isinstance(value, list):
            for item in value:
                yield from _iter_strings(item)
        elif isinstance(value, dict):
            for k, v in value.items():
                yield from _iter_strings(k)
                yield from _iter_strings(v)


    class CorpusManifestTests(unittest.TestCase):
        @classmethod
        def setUpClass(cls) -> None:
            cls.manifest = json.loads(MANIFEST_PATH.read_text(encoding="utf-8"))
            cls.overlay = json.loads(OVERLAY_PATH.read_text(encoding="utf-8"))
            cls.by_id = {entry["id"]: entry for entry in cls.manifest["fixtures"]}

        def test_manifest_schema_and_fixtures(self) -> None:
            self.assertEqual(self.manifest.get("schema"), "agni-corpus-manifest/1")
            self.assertEqual(self.manifest.get("format_version"), gen_project.FORMAT_VERSION)
            fixtures = self.manifest.get("fixtures")
            self.assertIsInstance(fixtures, list)
            ids = [entry["id"] for entry in fixtures]
            self.assertEqual(len(ids), len(set(ids)), "duplicate fixture ids")
            for req_id in REQUIRED_FIXTURE_IDS:
                self.assertIn(req_id, self.by_id, f"missing fixture {req_id}")
            for entry in fixtures:
                with self.subTest(fixture=entry.get("id")):
                    for field in REQUIRED_FIELDS:
                        self.assertIn(field, entry, f"missing field {field}")
                    self.assertIn(entry["kind"], ("synthetic", "in-repo", "external"))
                    self.assertIsInstance(entry["source_id"], str)
                    self.assertTrue(entry["source_id"])
                    self.assertIsInstance(entry["commit"], str)
                    self.assertTrue(entry["commit"])
                    self.assertIsInstance(entry["entry"], str)
                    self.assertTrue(entry["entry"])
                    self.assertIsInstance(entry["compatibility"], dict)
                    self.assertIsInstance(entry["expected_oracle"], dict)
                    self.assertIsInstance(entry["edit_procedure"], str)
                    self.assertIsInstance(entry["restore_check"], str)
                    self.assertIsInstance(entry["owner"], str)
                    if entry["lockfile_digest"] is not None:
                        self.assertRegex(entry["lockfile_digest"], r"^[0-9a-f]{64}$")
                    if entry["source_digest"] is not None:
                        self.assertRegex(entry["source_digest"], r"^[0-9a-f]{64}$")

        def test_no_absolute_host_paths_in_manifest(self) -> None:
            for text in _iter_strings(self.manifest):
                for pat in ABS_PATH_PATTERNS:
                    self.assertIsNone(pat.search(text), f"host absolute path found in manifest: {text!r}")

        def test_spindle_uncloned_and_pinned(self) -> None:
            spindle = self.by_id["spindle"]
            self.assertEqual(spindle["commit"], "d2410f94")
            self.assertEqual(spindle["compatibility"]["status"], "uncloned-external")
            self.assertIsNone(self.overlay["sources"]["external:spindle"])

        def test_host_overlay_covers_external_sources(self) -> None:
            self.assertEqual(self.overlay.get("schema"), "agni-corpus-host-overlay/1")
            sources = self.overlay.get("sources")
            self.assertIsInstance(sources, dict)
            for entry in self.manifest["fixtures"]:
                if entry["kind"] == "external":
                    self.assertIn(entry["source_id"], sources, f"overlay missing {entry['source_id']}")

        def test_10k_seed1_digest_invariance(self) -> None:
            self.assertEqual(gen_project.FORMAT_VERSION, 4)
            files, info = gen_project.generate(1, "10k")
            full = gen_project.tree_digest(files)
            agni = gen_project.tree_digest({p: d for p, d in files.items() if p.startswith("agni/")})
            self.assertEqual(full, PINNED_10K_FULL)
            self.assertEqual(agni, PINNED_10K_AGNI)
            c10k = self.by_id["classic-10k"]
            self.assertEqual(c10k["source_digest"], PINNED_10K_FULL)
            self.assertEqual(c10k["agni_subtree_digest"], PINNED_10K_AGNI)
            self.assertEqual(c10k["expected_oracle"]["expected_exit"], info["expected_exit"])

        def test_500k_preset_metadata_and_determinism(self) -> None:
            self.assertEqual(gen_project.SIZES["500k"], (500_000, 1000, 8))
            model_a = gen_project.build_model(1, 500_000, 1000, 8)
            model_b = gen_project.build_model(1, 500_000, 1000, 8)
            self.assertEqual(len(model_a["modules"]), 1000)
            self.assertEqual(len({m.package for m in model_a["modules"]}), 8)
            self.assertEqual(model_a["depth"], model_b["depth"])
            self.assertEqual(
                [m.name for m in model_a["modules"]],
                [m.name for m in model_b["modules"]],
            )
            self.assertEqual(
                [len(m.fns) for m in model_a["modules"]],
                [len(m.fns) for m in model_b["modules"]],
            )
            files_a, info_a = gen_project.generate(1, "500k")
            digest_a = gen_project.tree_digest(files_a)
            agni_a = gen_project.tree_digest({p: d for p, d in files_a.items() if p.startswith("agni/")})
            c500k = self.by_id["classic-500k"]
            self.assertEqual(info_a["shape"]["modules"], 1000)
            self.assertEqual(info_a["shape"]["packages"], 8)
            self.assertEqual(digest_a, c500k["source_digest"])
            self.assertEqual(agni_a, c500k["agni_subtree_digest"])
            self.assertEqual(info_a["expected_exit"], c500k["expected_oracle"]["expected_exit"])

    return [("CorpusManifestTests", CorpusManifestTests)]


def _section_gen_mixed_project() -> list[tuple[str, type[unittest.TestCase]]]:
    """Tests for scripts/gen_mixed_project.py.

Runs deterministically without requiring a compiler binary. When `AGNI_BIN` is set in the
environment (or passed as the first positional CLI arg), also runs live `agni check`,
`agni build --timings`, runtime exit-code verification, and invalid-edit rejection.

Usage:
    python -I -m unittest tests/test_gen_mixed_project.py
    python -I tests/test_gen_mixed_project.py path/to/agni.exe
"""
    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest

    ROOT = _AGNI_REPO_ROOT
    GENERATOR = ROOT / "scripts" / "gen_mixed_project.py"
    EDITS = ("none", "private-body", "public", "new-instance", "invalid", "warning")


    def _resolve_agni_bin() -> Path | None:
        env = os.environ.get("AGNI_BIN")
        if env:
            candidate = Path(env).resolve()
            return candidate if candidate.is_file() else None
        return None


    AGNI_BIN: Path | None = _resolve_agni_bin()


    def _run_gen(out: Path, edit: str = "none", salt: int = 1) -> dict:
        proc = subprocess.run(
            [sys.executable, "-I", str(GENERATOR), "--out", str(out), "--edit", edit, "--salt", str(salt)],
            capture_output=True,
            text=True,
            timeout=60,
        )
        if proc.returncode != 0:
            raise AssertionError(f"generator failed ({proc.returncode}): {proc.stdout}\n{proc.stderr}")
        return json.loads(proc.stdout)


    def _snapshot_tree(root: Path) -> dict[str, bytes]:
        return {
            p.relative_to(root).as_posix(): p.read_bytes()
            for p in sorted(root.rglob("*"))
            if p.is_file() and ".agni" not in p.parts
        }


    def _find_built_exe(root: Path) -> Path:
        build_dir = root / ".agni" / "build"
        exes = sorted(p for p in build_dir.rglob("*") if p.is_file() and (p.suffix == ".exe" or os.access(p, os.X_OK)))
        for p in exes:
            if p.stem == "mixed_fixture":
                return p
        if not exes:
            raise AssertionError(f"no executable found under {build_dir}")
        return exes[0]


    class MixedProjectGeneratorTests(unittest.TestCase):
        def test_determinism_across_runs(self):
            with tempfile.TemporaryDirectory() as td:
                a = Path(td) / "a"
                b = Path(td) / "b"
                meta_a = _run_gen(a, edit="none", salt=1)
                meta_b = _run_gen(b, edit="none", salt=1)
                self.assertEqual(meta_a["format_version"], 1)
                self.assertEqual(meta_a["digest"], meta_b["digest"])
                self.assertEqual(meta_a["expected_exit"], meta_b["expected_exit"])
                self.assertIsInstance(meta_a["expected_exit"], int)
                self.assertEqual(meta_a["changed"], 6)
                self.assertEqual(_snapshot_tree(a), _snapshot_tree(b))

        def test_all_edit_modes_distinct_and_reversible(self):
            with tempfile.TemporaryDirectory() as td:
                root = Path(td) / "proj"
                base = _run_gen(root, edit="none", salt=1)
                base_tree = _snapshot_tree(root)
                seen_digests: dict[str, str] = {"none": base["digest"]}

                for edit in EDITS[1:]:
                    with self.subTest(edit=edit):
                        edited_s1 = _run_gen(root, edit=edit, salt=1)
                        self.assertNotEqual(edited_s1["digest"], base["digest"], f"{edit} salt=1 matched base")
                        self.assertIsInstance(edited_s1["changed"], list)
                        self.assertTrue(
                            any(p.endswith(".agni") for p in edited_s1["changed"]),
                            f"{edit} salt=1 changed no .agni file: {edited_s1['changed']}",
                        )
                        restored_s1 = _run_gen(root, edit="none", salt=1)
                        self.assertEqual(restored_s1["digest"], base["digest"])
                        self.assertEqual(_snapshot_tree(root), base_tree)

                        edited = _run_gen(root, edit=edit, salt=3)
                        self.assertNotIn(edited["digest"], seen_digests.values(), f"{edit} collided")
                        seen_digests[edit] = edited["digest"]
                        self.assertIsInstance(edited["changed"], list)
                        self.assertTrue(
                            any(p.endswith(".agni") for p in edited["changed"]),
                            f"{edit} salt=3 changed no .agni file: {edited['changed']}",
                        )
                        if edit == "invalid":
                            self.assertIsNone(edited["expected_exit"])
                        else:
                            self.assertIsInstance(edited["expected_exit"], int)
                            self.assertTrue(0 <= edited["expected_exit"] < 97)
                        if edit == "warning":
                            self.assertEqual(edited["expected_exit"], base["expected_exit"])

                        restored = _run_gen(root, edit="none", salt=1)
                        self.assertEqual(restored["digest"], base["digest"])
                        self.assertEqual(restored["expected_exit"], base["expected_exit"])
                        self.assertEqual(_snapshot_tree(root), base_tree)

        def test_salt_varies_salted_edits(self):
            with tempfile.TemporaryDirectory() as td:
                for edit in ("private-body", "public", "new-instance"):
                    with self.subTest(edit=edit):
                        a = Path(td) / f"{edit}_1"
                        b = Path(td) / f"{edit}_2"
                        m1 = _run_gen(a, edit=edit, salt=1)
                        m2 = _run_gen(b, edit=edit, salt=4)
                        self.assertNotEqual(m1["digest"], m2["digest"])
                        self.assertNotEqual(m1["expected_exit"], m2["expected_exit"])

        def test_live_agni_check_build_and_edits(self):
            if AGNI_BIN is None:
                self.skipTest("AGNI_BIN not provided")
            assert AGNI_BIN is not None
            with tempfile.TemporaryDirectory() as td:
                root = Path(td) / "proj"
                manifest = root / "agni.toml"
                base_instances = None

                for edit, salt in (
                    ("none", 1),
                    ("private-body", 3),
                    ("public", 3),
                    ("new-instance", 3),
                    ("warning", 1),
                ):
                    with self.subTest(edit=edit):
                        meta = _run_gen(root, edit=edit, salt=salt)
                        check = subprocess.run(
                            [str(AGNI_BIN), "check", "--manifest-path", str(manifest), "--no-daemon", "--no-incremental"],
                            capture_output=True,
                            text=True,
                            timeout=120,
                        )
                        self.assertEqual(check.returncode, 0, check.stdout + check.stderr)

                        timings = Path(td) / f"timings_{edit}.json"
                        build = subprocess.run(
                            [
                                str(AGNI_BIN),
                                "build",
                                "--manifest-path",
                                str(manifest),
                                "--no-daemon",
                                "--no-incremental",
                                "--timings",
                                str(timings),
                            ],
                            capture_output=True,
                            text=True,
                            timeout=180,
                        )
                        self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
                        counters = json.loads(timings.read_text(encoding="utf-8"))["counters"]
                        self.assertGreater(counters["instances_created"], 0, counters)
                        self.assertGreater(counters["user_instances_created"], 0, counters)
                        if edit == "none":
                            base_instances = counters["user_instances_created"]
                        elif edit == "new-instance":
                            assert base_instances is not None
                            self.assertGreater(counters["user_instances_created"], base_instances)

                        exe = _find_built_exe(root)
                        run = subprocess.run([str(exe)], capture_output=True, timeout=60)
                        self.assertEqual(run.returncode, meta["expected_exit"])

                        if edit == "warning":
                            lint = subprocess.run(
                                [str(AGNI_BIN), "lint", "--manifest-path", str(manifest)],
                                capture_output=True,
                                text=True,
                                timeout=120,
                            )
                            self.assertIn("W0927", lint.stdout + lint.stderr)

                meta_inv = _run_gen(root, edit="invalid", salt=1)
                self.assertIsNone(meta_inv["expected_exit"])
                inv = subprocess.run(
                    [str(AGNI_BIN), "check", "--manifest-path", str(manifest), "--no-daemon", "--no-incremental"],
                    capture_output=True,
                    text=True,
                    timeout=120,
                )
                self.assertNotEqual(inv.returncode, 0, inv.stdout + inv.stderr)

    return [("MixedProjectGeneratorTests", MixedProjectGeneratorTests)]


def _section_host_pgo() -> list[tuple[str, type[unittest.TestCase]]]:
    """Tests for scripts/train_host_pgo.py and scripts/profile_compiler.py."""

    import json
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest

    ROOT = _AGNI_REPO_ROOT
    SCRIPTS_DIR = ROOT / "scripts"
    if str(SCRIPTS_DIR) not in sys.path:
        sys.path.insert(0, str(SCRIPTS_DIR))

    import profile_compiler as pc  # noqa: E402
    import train_host_pgo as pgo  # noqa: E402


    _SAMPLE_PROFDATA_SHOW = """\
Instrumentation level: IR
Total functions: 42
Maximum function count: 120000
Maximum internal block count: 85000
Total number of blocks: 310
Total count: 450000
Top 20 functions with the largest internal block counts:
  Lexer::NextToken, max count = 85000
  Interner::Intern, max count = 64000
  TypeIdentity::Encode, max count = 41000
"""


    class TrainHostPgoTests(unittest.TestCase):
        def test_exact_frozen_mix_weights(self) -> None:
            for total in (20, 40, 100):
                counts = pgo.allocate_mix(total)
                self.assertEqual(sum(counts.values()), total)
                self.assertEqual(counts["checks"] * 100, total * 25)
                self.assertEqual(counts["builds"] * 100, total * 25)
                self.assertEqual(counts["incremental_edits"] * 100, total * 20)
                self.assertEqual(counts["generic_async_mixed"] * 100, total * 15)
                self.assertEqual(counts["invalid"] * 100, total * 10)
                self.assertEqual(counts["interactive_daemon"] * 100, total * 5)

        def test_allocate_mix_rejects_invalid_totals(self) -> None:
            for bad in (0, -20, 1, 10, 25):
                with self.assertRaises(ValueError):
                    pgo.allocate_mix(bad)

        def test_dry_run_cli(self) -> None:
            proc = subprocess.run(
                [sys.executable, "-I", str(SCRIPTS_DIR / "train_host_pgo.py"), "--dry-run", "--total-invocations", "40"],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)
            plan = json.loads(proc.stdout)
            self.assertEqual(plan["total_invocations"], 40)
            self.assertEqual(
                plan["counts"],
                {
                    "checks": 10,
                    "builds": 10,
                    "incremental_edits": 8,
                    "generic_async_mixed": 6,
                    "invalid": 4,
                    "interactive_daemon": 2,
                },
            )
            self.assertEqual(len(plan["invocations"]), 40)
            self.assertEqual(len(plan["training_corpus_digest"]), 64)
            # Determinism check
            proc2 = subprocess.run(
                [sys.executable, "-I", str(SCRIPTS_DIR / "train_host_pgo.py"), "--dry-run", "--total-invocations", "40"],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(proc2.returncode, 0)
            self.assertEqual(json.loads(proc2.stdout)["training_corpus_digest"], plan["training_corpus_digest"])

        def test_parse_profdata_show(self) -> None:
            summary = pgo.parse_profdata_show(_SAMPLE_PROFDATA_SHOW)
            self.assertEqual(summary["instrumentation_level"], "IR")
            self.assertEqual(summary["total_functions"], 42)
            self.assertEqual(summary["max_function_count"], 120000)
            self.assertEqual(summary["max_internal_block_count"], 85000)
            self.assertEqual(summary["total_blocks"], 310)
            self.assertEqual(summary["total_count"], 450000)
            self.assertEqual(len(summary["top_functions"]), 3)
            self.assertEqual(summary["top_functions"][0], {"name": "Lexer::NextToken", "max_count": 85000})

        def _make_valid_bundle(self, tmp: Path) -> tuple[Path, Path]:
            prof = tmp / pgo.PROFILE_FILENAME
            prof.write_bytes(pgo.INDEXED_PROFDATA_MAGIC + b"\x01\x02\x03\x04" * 32)
            cov = pgo.parse_profdata_show(_SAMPLE_PROFDATA_SHOW)
            prov_data = pgo.build_provenance(
                source_commit="abc123def4567890abc123def4567890abc123de",
                clang_version="23.1.1",
                clang_version_full="clang version 23.1.1",
                llvm_profdata_version="23.1.1",
                llvm_profdata_version_full="LLVM version 23.1.1",
                cmake_options={"AGNI_HOST_PGO_MODE": "GENERATE", "AGNI_HOST_LTO": "OFF"},
                training_corpus_digest="0" * 64,
                invocation_mix={"total": 20, "counts": pgo.allocate_mix(20), "executed": pgo.allocate_mix(20)},
                raw_profile_count=4,
                raw_profile_bytes=2048,
                profile_path=prof,
                coverage_summary=cov,
            )
            prov = tmp / pgo.PROVENANCE_FILENAME
            prov.write_text(json.dumps(prov_data, indent=2), encoding="utf-8")
            return prov, prof

        def test_provenance_validation_cases(self) -> None:
            with tempfile.TemporaryDirectory() as td:
                tmp = Path(td)
                prov, prof = self._make_valid_bundle(tmp)

                # Valid
                ok, errs = pgo.validate_provenance(
                    prov,
                    prof,
                    expected_commit="abc123def4567890abc123def4567890abc123de",
                    expected_clang="23.1.1",
                )
                self.assertTrue(ok, errs)
                self.assertEqual(errs, [])

                # CLI --validate valid
                proc = subprocess.run(
                    [
                        sys.executable, "-I", str(SCRIPTS_DIR / "train_host_pgo.py"),
                        "--validate",
                        "--provenance", str(prov),
                        "--profile", str(prof),
                        "--expected-commit", "abc123def4567890abc123def4567890abc123de",
                        "--expected-clang", "23.1.1",
                    ],
                    capture_output=True,
                    text=True,
                    check=False,
                )
                self.assertEqual(proc.returncode, 0, proc.stderr + proc.stdout)
                self.assertTrue(json.loads(proc.stdout)["valid"])

                # Missing provenance
                ok, errs = pgo.validate_provenance(tmp / "nope.json", prof)
                self.assertFalse(ok)
                self.assertTrue(any("missing provenance" in e for e in errs))

                # Missing profile
                ok, errs = pgo.validate_provenance(prov, tmp / "nope.profdata")
                self.assertFalse(ok)
                self.assertTrue(any("missing profile" in e for e in errs))

                # Empty profile
                empty = tmp / "empty.profdata"
                empty.write_bytes(b"")
                ok, errs = pgo.validate_provenance(prov, empty)
                self.assertFalse(ok)
                self.assertTrue(any("empty profile" in e for e in errs))

                # Stale clang version
                ok, errs = pgo.validate_provenance(prov, prof, expected_clang="22.1.0")
                self.assertFalse(ok)
                self.assertTrue(any("stale clang_version" in e for e in errs))

                # Stale commit
                ok, errs = pgo.validate_provenance(prov, prof, expected_commit="deadbeef" * 5)
                self.assertFalse(ok)
                self.assertTrue(any("stale source_commit" in e for e in errs))

                # Truncated profile
                trunc = tmp / "trunc.profdata"
                trunc.write_bytes(prof.read_bytes()[:-16])
                ok, errs = pgo.validate_provenance(prov, trunc)
                self.assertFalse(ok)
                self.assertTrue(any("size mismatch" in e for e in errs))

                # Corrupted digest (same length, flipped byte)
                bad_bytes = bytearray(prof.read_bytes())
                bad_bytes[-1] ^= 0xFF
                corrupt = tmp / "corrupt.profdata"
                corrupt.write_bytes(bytes(bad_bytes))
                ok, errs = pgo.validate_provenance(prov, corrupt)
                self.assertFalse(ok)
                self.assertTrue(any("digest mismatch" in e for e in errs))

                # Bad magic header even when provenance matches size + digest
                bad_magic = tmp / "badmagic.profdata"
                bad_magic.write_bytes(b"NOTAPROF" + b"\x00" * 32)
                bm_prov_data = json.loads(prov.read_text(encoding="utf-8"))
                bm_prov_data["profile"]["size_bytes"] = bad_magic.stat().st_size
                bm_prov_data["profile"]["sha256"] = pgo.sha256_file(bad_magic)
                bm_prov = tmp / "bm.json"
                bm_prov.write_text(json.dumps(bm_prov_data), encoding="utf-8")
                ok, errs = pgo.validate_provenance(bm_prov, bad_magic)
                self.assertFalse(ok)
                self.assertTrue(any("magic header" in e for e in errs))

                # Bad schema
                bad_schema = tmp / "badschema.json"
                bs_data = json.loads(prov.read_text(encoding="utf-8"))
                bs_data["schema"] = "wrong/99"
                bad_schema.write_text(json.dumps(bs_data), encoding="utf-8")
                ok, errs = pgo.validate_provenance(bad_schema, prof)
                self.assertFalse(ok)
                self.assertTrue(any("schema" in e for e in errs))

                # Zero raw_profile_count
                zero_raw = tmp / "zeroraw.json"
                zr_data = json.loads(prov.read_text(encoding="utf-8"))
                zr_data["raw_profile_count"] = 0
                zero_raw.write_text(json.dumps(zr_data), encoding="utf-8")
                ok, errs = pgo.validate_provenance(zero_raw, prof)
                self.assertFalse(ok)
                self.assertTrue(any("raw_profile_count" in e for e in errs))


    class ProfileCompilerTests(unittest.TestCase):
        def _write_sample_pair(self, tmp: Path, stem: str, *, with_detail: bool, scale: float) -> Path:
            base_path = tmp / f"{stem}.json"
            base = {
                "schema_version": "0.2",
                "cache_hit": False,
                "llvm_loaded": True,
                "milliseconds": {
                    "parse": 10.0 * scale,
                    "sema": 40.0 * scale,
                    "sema.borrow": 15.0 * scale,
                    "codegen": 50.0 * scale,
                },
                "nested_stages": ["sema.borrow"],
                "total_ms": 110.0 * scale,
                "untimed_ms": 10.0 * scale,
                "counters": {"modules_checked": 20},
                "memory": {"peak_rss_bytes": 1024, "working_set_bytes": 512},
            }
            base_path.write_text(json.dumps(base), encoding="utf-8")
            if with_detail:
                detail_path = Path(str(base_path) + ".detail.json")
                detail = {
                    "schema_version": "0.2-detail",
                    "cache_hit": False,
                    "llvm_loaded": True,
                    "total_ms": 110.0 * scale,
                    "untimed_ms": 10.0 * scale,
                    "top_level_stages_ms": {
                        "parse": 10.0 * scale,
                        "sema": 40.0 * scale,
                        "codegen": 50.0 * scale,
                    },
                    "nested_stages_ms": {"sema.borrow": 15.0 * scale},
                    "exclusive_stages_ms": {
                        "parse": 10.0 * scale,
                        "sema": 25.0 * scale,
                        "codegen": 50.0 * scale,
                    },
                    "attempted_stages_ms": {"sema": 5.0 * scale},
                    "adopted_stages_ms": {"parse": 10.0 * scale, "sema": 35.0 * scale, "codegen": 50.0 * scale},
                    "critical_path_stages": [
                        {"stage": "codegen", "ms": 50.0 * scale, "exclusive_ms": 50.0 * scale},
                        {"stage": "sema", "ms": 40.0 * scale, "exclusive_ms": 25.0 * scale},
                        {"stage": "parse", "ms": 10.0 * scale, "exclusive_ms": 10.0 * scale},
                    ],
                    "retry_count": 1,
                    "retries": {"summary_stale": 1},
                    "reason_histograms": {},
                    "memory": {"peak_rss_bytes": 2048, "working_set_bytes": 1024},
                }
                detail_path.write_text(json.dumps(detail), encoding="utf-8")
            return base_path

        def test_parse_and_aggregate_with_detail_and_fallback(self) -> None:
            with tempfile.TemporaryDirectory() as td:
                tmp = Path(td)
                p1 = self._write_sample_pair(tmp, "s1", with_detail=True, scale=1.0)
                p2 = self._write_sample_pair(tmp, "s2", with_detail=True, scale=3.0)
                s1 = pc.parse_timings_pair(p1)
                s2 = pc.parse_timings_pair(p2)
                self.assertTrue(s1["detail_available"])
                self.assertEqual(s1["peak_rss_bytes"], 2048)

                agg = pc.aggregate_samples([s1, s2])
                self.assertEqual(agg["sample_count"], 2)
                self.assertTrue(agg["detail_available"])
                self.assertEqual(agg["total_ms"]["median_ms"], 220.0)
                self.assertEqual(agg["retry_count_total"], 2)
                self.assertEqual([r["stage"] for r in agg["critical_path_stages"]], ["codegen", "sema", "parse"])
                self.assertAlmostEqual(agg["critical_path_stages"][1]["exclusive_median_ms"], 50.0)
                self.assertAlmostEqual(agg["critical_path_stages"][0]["share_of_total_pct"], 45.45, places=2)
                self.assertEqual(agg["nested_stages"][0]["stage"], "sema.borrow")

                # Fallback without 0.2-detail
                pf = self._write_sample_pair(tmp, "sf", with_detail=False, scale=1.0)
                sf = pc.parse_timings_pair(pf)
                self.assertFalse(sf["detail_available"])
                self.assertEqual(sf["exclusive_stages_ms"]["sema"], 25.0)
                self.assertEqual([c["stage"] for c in sf["critical_path_stages"]], ["codegen", "sema", "parse"])

                ranked = pc.rank_hotspots(
                    [
                        {"workload": "classic-10k-build", "summary": agg},
                        {"workload": "classic-10k-check", "summary": pc.aggregate_samples([sf])},
                    ]
                )
                self.assertEqual([r["stage"] for r in ranked], ["codegen", "sema", "parse"])
                self.assertEqual([r["rank"] for r in ranked], [1, 2, 3])
                self.assertEqual(ranked[0]["total_median_ms"], 150.0)

                report = {
                    "schema": pc.PROFILE_SCHEMA,
                    "created_at_utc": "2026-12-26T20:00:00+00:00",
                    "binary": "agni.exe",
                    "binary_version": "agni 0.12.1",
                    "workloads": [
                        {"workload": "classic-10k-build", "summary": agg},
                        {"workload": "classic-10k-check", "summary": pc.aggregate_samples([sf])},
                    ],
                    "ranked_hotspots": ranked,
                }
                md = pc.render_markdown(report)
                self.assertIn("# Agni Stock Compiler Profile", md)
                self.assertIn("| 1 | `codegen` | 150.000 |", md)
                self.assertIn("no (0.2 fallback)", md)

    return [("TrainHostPgoTests", TrainHostPgoTests), ("ProfileCompilerTests", ProfileCompilerTests)]


def _section_perf_evidence() -> list[tuple[str, type[unittest.TestCase]]]:
    """Unit tests for scripts/perf_evidence.py (Appendix B validator, P00.4 stats, guards)."""


    import copy
    import json
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest

    ROOT = _AGNI_REPO_ROOT
    SCRIPT = ROOT / "scripts" / "perf_evidence.py"
    sys.path.insert(0, str(ROOT / "scripts"))
    import perf_evidence  # noqa: E402


    def make_valid_doc(status: str = "ok", n_pairs: int = 4) -> dict:
        samples = []
        for i in range(n_pairs):
            samples.append({
                "pair_id": i,
                "session": "s1" if i % 2 == 0 else "s2",
                "order": "AB" if i % 2 == 0 else "BA",
                "baseline": {
                    "duration_ms": 100.0 + i,
                    "input_digest": "deadbeef",
                    "flags": ["--release"],
                },
                "candidate": {
                    "duration_ms": 95.0 + i,
                    "input_digest": "deadbeef",
                    "flags": ["--release"],
                },
            })
        return {
            "schema": "agni-performance-evidence/1",
            "phase": "P00",
            "experiment": "P00.4-baseline-aa",
            "status": status,
            "baseline": {"commit": "abc1234", "binary_digest": "sha256:base"},
            "candidate": {"commit": "def5678", "binary_digest": "sha256:cand"},
            "host": {"os": "windows", "cpu": "AMD Ryzen 9"},
            "fixture": {"id": "classic-10k", "input_digest": "sha256:input"},
            "configuration": {"samples": n_pairs, "warmup": 2},
            "samples": samples,
            "excluded_pairs": [],
            "verification": {"clean_reference": True},
            "summary": {},
            "evidence": [],
            "decision": {"outcome": "keep"},
        }


    class SchemaValidationTests(unittest.TestCase):
        def test_valid_ok_document(self) -> None:
            self.assertEqual(perf_evidence.validate_evidence(make_valid_doc()), [])

        def test_non_dict_document_rejected(self) -> None:
            errs = perf_evidence.validate_evidence(["not", "an", "object"])
            self.assertTrue(errs)

        def test_wrong_schema_rejected(self) -> None:
            doc = make_valid_doc()
            doc["schema"] = "agni-performance-evidence/99"
            errs = perf_evidence.validate_evidence(doc)
            self.assertTrue(any("schema" in e for e in errs))

        def test_missing_each_required_top_level_field(self) -> None:
            for field in perf_evidence.REQUIRED_TOP_LEVEL:
                with self.subTest(field=field):
                    doc = make_valid_doc()
                    del doc[field]
                    errs = perf_evidence.validate_evidence(doc)
                    self.assertTrue(any(field in e for e in errs), f"missing error for {field}: {errs}")

        def test_status_values(self) -> None:
            for status in ("unrun", "ok", "failed", "inconclusive", "blocked"):
                with self.subTest(status=status):
                    doc = make_valid_doc(status=status)
                    self.assertEqual(perf_evidence.validate_evidence(doc), [])
            doc = make_valid_doc()
            doc["status"] = "pending"
            self.assertTrue(any("status" in e for e in perf_evidence.validate_evidence(doc)))

        def test_ok_requires_metadata_fields(self) -> None:
            cases = [
                ("baseline", "commit"),
                ("baseline", "binary_digest"),
                ("candidate", "commit"),
                ("candidate", "binary_digest"),
                ("host", "os"),
                ("host", "cpu"),
                ("fixture", "input_digest"),
                ("verification", "clean_reference"),
            ]
            for section, key in cases:
                for bad in (None, ""):
                    with self.subTest(section=section, key=key, bad=bad):
                        doc = make_valid_doc(status="ok")
                        doc[section][key] = bad
                        errs = perf_evidence.validate_evidence(doc)
                        self.assertTrue(any(f"{section}.{key}" in e for e in errs), errs)

            doc = make_valid_doc(status="ok")
            doc["verification"]["clean_reference"] = False
            self.assertTrue(any("clean_reference" in e for e in perf_evidence.validate_evidence(doc)))

        def test_unrun_allows_null_metadata_and_empty_samples(self) -> None:
            doc = make_valid_doc(status="unrun", n_pairs=0)
            doc["baseline"]["commit"] = None
            doc["baseline"]["binary_digest"] = None
            doc["candidate"]["commit"] = None
            doc["candidate"]["binary_digest"] = None
            doc["host"]["os"] = None
            doc["host"]["cpu"] = None
            doc["fixture"]["input_digest"] = None
            doc["verification"]["clean_reference"] = None
            self.assertEqual(perf_evidence.validate_evidence(doc), [])

        def test_ok_rejects_empty_samples(self) -> None:
            doc = make_valid_doc(status="ok", n_pairs=0)
            errs = perf_evidence.validate_evidence(doc)
            self.assertTrue(any("non-empty samples" in e for e in errs), errs)

        def test_ok_rejects_all_pairs_excluded(self) -> None:
            doc = make_valid_doc(status="ok", n_pairs=2)
            doc["excluded_pairs"] = [
                {"pair_id": 0, "reason": "thermal spike"},
                {"pair_id": 1, "reason": "background update"},
            ]
            errs = perf_evidence.validate_evidence(doc)
            self.assertTrue(any("at least one valid complete pair" in e for e in errs), errs)

        def test_pair_form_missing_arm_rejected(self) -> None:
            doc = make_valid_doc()
            del doc["samples"][0]["candidate"]
            errs = perf_evidence.validate_evidence(doc)
            self.assertTrue(any("missing candidate" in e for e in errs), errs)

        def test_long_form_paired_samples_and_missing_arm(self) -> None:
            doc = make_valid_doc(n_pairs=0)
            doc["samples"] = [
                {"pair_id": "p1", "arm": "baseline", "duration_ms": 10.0, "input_digest": "x", "flags": []},
                {"pair_id": "p1", "arm": "candidate", "duration_ms": 9.0, "input_digest": "x", "flags": []},
                {"pair_id": "p2", "arm": "baseline", "duration_ms": 11.0, "input_digest": "x", "flags": []},
            ]
            errs = perf_evidence.validate_evidence(doc)
            self.assertTrue(any("p2" in e and "candidate" in e for e in errs), errs)

            doc["samples"].append({"pair_id": "p2", "arm": "candidate", "duration_ms": 10.0, "input_digest": "x", "flags": []})
            self.assertEqual(perf_evidence.validate_evidence(doc), [])

        def test_non_positive_null_nan_and_bool_durations_rejected(self) -> None:
            for bad in (0, -5.0, None, float("nan"), float("inf"), True):
                with self.subTest(bad=bad):
                    doc = make_valid_doc()
                    doc["samples"][1]["candidate"]["duration_ms"] = bad
                    errs = perf_evidence.validate_evidence(doc)
                    self.assertTrue(errs, f"expected error for duration {bad!r}")

        def test_mismatched_inputs_and_flags_rejected(self) -> None:
            doc = make_valid_doc()
            doc["samples"][0]["candidate"]["input_digest"] = "cafebabe"
            errs = perf_evidence.validate_evidence(doc)
            self.assertTrue(any("mismatched inputs" in e for e in errs), errs)

            doc2 = make_valid_doc()
            doc2["samples"][0]["candidate"]["flags"] = ["--debug"]
            errs2 = perf_evidence.validate_evidence(doc2)
            self.assertTrue(any("mismatched flags" in e for e in errs2), errs2)

            doc3 = make_valid_doc()
            del doc3["samples"][0]["candidate"]["flags"]
            errs3 = perf_evidence.validate_evidence(doc3)
            self.assertTrue(any("flags missing on one arm" in e for e in errs3), errs3)

        def test_excluded_pairs_require_explicit_reason_and_skip_partial_pair(self) -> None:
            doc = make_valid_doc()
            doc["samples"][0]["candidate"]["duration_ms"] = None
            doc["excluded_pairs"] = [{"pair_id": 0, "reason": "host contention spike"}]
            self.assertEqual(perf_evidence.validate_evidence(doc), [])

            for bad_reason in (None, "", "   "):
                with self.subTest(bad_reason=bad_reason):
                    doc2 = copy.deepcopy(doc)
                    doc2["excluded_pairs"] = [{"pair_id": 0, "reason": bad_reason}]
                    errs = perf_evidence.validate_evidence(doc2)
                    self.assertTrue(any("exclusion reason" in e for e in errs), errs)


    class StatsEngineTests(unittest.TestCase):
        def test_geometric_mean_valid_and_invalid(self) -> None:
            self.assertAlmostEqual(perf_evidence.geometric_mean([1.0, 4.0]), 2.0, places=12)
            self.assertAlmostEqual(perf_evidence.geometric_mean([0.5, 2.0]), 1.0, places=12)
            self.assertAlmostEqual(perf_evidence.geometric_mean([1.0, 1.0, 8.0]), 2.0, places=12)

            for bad in ([], [0.0, 1.0], [-1.0, 2.0], [None, 1.0], [float("nan")], [float("inf")], [True]):
                with self.subTest(bad=bad):
                    with self.assertRaises(ValueError):
                        perf_evidence.geometric_mean(bad)  # type: ignore[arg-type]

        def test_summary_metrics_median_iqr_and_reduction(self) -> None:
            samples = [
                {"pair_id": 0, "session": "s1", "order": "AB", "baseline_ms": 100.0, "candidate_ms": 90.0},
                {"pair_id": 1, "session": "s1", "order": "BA", "baseline_ms": 102.0, "candidate_ms": 91.8},
                {"pair_id": 2, "session": "s2", "order": "AB", "baseline_ms": 104.0, "candidate_ms": 93.6},
                {"pair_id": 3, "session": "s2", "order": "BA", "baseline_ms": 106.0, "candidate_ms": 95.4},
            ]
            summary = perf_evidence.summarize_pairs(samples, seed=1337, resamples=500)
            self.assertEqual(summary["n_pairs"], 4)
            self.assertAlmostEqual(summary["median_ratio"], 0.9, places=12)
            self.assertAlmostEqual(summary["reduction_pct"], 10.0, places=12)
            self.assertAlmostEqual(summary["median_abs_diff_ms"], -10.3, places=12)
            self.assertAlmostEqual(summary["baseline"]["median_ms"], 103.0, places=12)
            self.assertAlmostEqual(summary["baseline"]["q1_ms"], 101.5, places=12)
            self.assertAlmostEqual(summary["baseline"]["q3_ms"], 104.5, places=12)
            self.assertAlmostEqual(summary["baseline"]["iqr_ms"], 3.0, places=12)
            self.assertEqual(summary["bootstrap_ci_95"], [summary["bootstrap_ci_95"][0], summary["bootstrap_ci_95"][1]])
            self.assertAlmostEqual(summary["bootstrap_ci_95"][0], 0.9, places=12)
            self.assertAlmostEqual(summary["bootstrap_ci_95"][1], 0.9, places=12)

        def test_p95_nearest_rank_and_60_sample_threshold(self) -> None:
            # 59 samples: exploratory, nearest-rank ceil(0.95 * 59) = 57 -> value 57.0
            s59 = [
                {"pair_id": i, "session": "s1", "order": "AB", "baseline_ms": float(i + 1), "candidate_ms": float(i + 1)}
                for i in range(59)
            ]
            res59 = perf_evidence.summarize_pairs(s59, seed=1337, resamples=200)
            self.assertFalse(res59["p95_qualified"])
            self.assertEqual(res59["p95_status"], "exploratory")
            self.assertEqual(res59["baseline_p95_ms"], 57.0)
            self.assertEqual(res59["baseline"]["range_ms"], [1.0, 59.0])
            self.assertIn("exploratory_range_ms", res59)

            # 60 samples: qualified, nearest-rank ceil(0.95 * 60) = 57 -> value 57.0
            s60 = [
                {"pair_id": i, "session": "s1", "order": "AB", "baseline_ms": float(i + 1), "candidate_ms": float(i + 1)}
                for i in range(60)
            ]
            res60 = perf_evidence.summarize_pairs(s60, seed=1337, resamples=200)
            self.assertTrue(res60["p95_qualified"])
            self.assertEqual(res60["p95_status"], "qualified")
            self.assertEqual(res60["baseline_p95_ms"], 57.0)
            self.assertNotIn("exploratory_range_ms", res60)

        def test_bootstrap_determinism_and_seed_sensitivity(self) -> None:
            samples = [
                {
                    "pair_id": i,
                    "session": "s1" if i < 10 else "s2",
                    "order": "AB" if i % 2 == 0 else "BA",
                    "baseline_ms": 100.0,
                    "candidate_ms": 90.0 + (i * 1.5),
                }
                for i in range(20)
            ]
            a = perf_evidence.summarize_pairs(samples, seed=1337, resamples=2000)
            b = perf_evidence.summarize_pairs(samples, seed=1337, resamples=2000)
            self.assertEqual(a["bootstrap_ci_95"], b["bootstrap_ci_95"])
            self.assertLessEqual(a["bootstrap_ci_95"][0], a["median_ratio"])
            self.assertGreaterEqual(a["bootstrap_ci_95"][1], a["median_ratio"])
            self.assertEqual(a["stratification"]["strata_count"], 4)

        def test_cluster_resampling_preserves_clusters(self) -> None:
            # 6 clusters of 10 pairs each (60 total): high between-cluster spread, zero within-cluster spread.
            # Each cluster spans both AB and BA orders so we also verify clusters are never split across strata.
            cluster_ratios = [0.7, 0.8, 0.9, 1.1, 1.2, 1.3]
            samples = []
            pid = 0
            for cid_idx, ratio in enumerate(cluster_ratios):
                for j in range(10):
                    samples.append({
                        "pair_id": pid,
                        "session": "s1",
                        "order": "AB" if j % 2 == 0 else "BA",
                        "cluster_id": f"c{cid_idx}",
                        "baseline_ms": 100.0,
                        "candidate_ms": 100.0 * ratio,
                    })
                    pid += 1

            clustered = perf_evidence.summarize_pairs(samples, seed=42, resamples=2000)
            self.assertTrue(clustered["stratification"]["has_explicit_clusters"])
            self.assertEqual(clustered["stratification"]["cluster_count"], 6)
            self.assertEqual(clustered["stratification"]["strata_count"], 1)

            # Unclustered version resamples 60 independent pairs stratified across AB/BA, producing a strictly
            # narrower 95% CI on the median ratio than whole-cluster resampling (effective n = 6 vs 60).
            unclustered_samples = [{k: v for k, v in row.items() if k != "cluster_id"} for row in samples]
            unclustered = perf_evidence.summarize_pairs(unclustered_samples, seed=42, resamples=2000)
            self.assertFalse(unclustered["stratification"]["has_explicit_clusters"])
            self.assertEqual(unclustered["stratification"]["cluster_count"], 60)
            self.assertEqual(unclustered["stratification"]["strata_count"], 2)
            clustered_width = clustered["bootstrap_ci_95"][1] - clustered["bootstrap_ci_95"][0]
            unclustered_width = unclustered["bootstrap_ci_95"][1] - unclustered["bootstrap_ci_95"][0]
            self.assertGreater(clustered_width, unclustered_width)
            self.assertGreaterEqual(clustered_width, 0.35)
            self.assertLessEqual(unclustered_width, 0.25)

        def test_default_10000_resamples_deterministic(self) -> None:
            samples = [
                {
                    "pair_id": i,
                    "session": "s1",
                    "order": "AB" if i % 2 == 0 else "BA",
                    "baseline_ms": 100.0,
                    "candidate_ms": 96.0 + (i % 5),
                }
                for i in range(15)
            ]
            r1 = perf_evidence.summarize_pairs(samples)
            r2 = perf_evidence.summarize_pairs(samples)
            self.assertEqual(r1["resamples"], 10000)
            self.assertEqual(r1["seed"], 1337)
            self.assertEqual(r1["bootstrap_ci_95"], r2["bootstrap_ci_95"])


    class GuardRuleBoundaryTests(unittest.TestCase):
        def test_wall_median_boundaries(self) -> None:
            # Exactly 5% and >2ms -> PASS
            self.assertTrue(perf_evidence.evaluate_guards(wall={"median_ratio": 1.05, "median_delta_ms": 5.0})["passed"])
            # >5% and exactly 2ms -> PASS
            self.assertTrue(perf_evidence.evaluate_guards(wall={"median_ratio": 1.10, "median_delta_ms": 2.0})["passed"])
            # >5% and >2ms -> FAIL
            res = perf_evidence.evaluate_guards(wall={"median_ratio": 1.051, "median_delta_ms": 2.1})
            self.assertFalse(res["passed"])
            self.assertTrue(res["guards"]["wall"]["violations"])

        def test_wall_p95_boundaries_and_qualification(self) -> None:
            # Unqualified p95 regression MUST NOT flag
            res_unq = perf_evidence.evaluate_guards(
                wall={
                    "p95_qualified": False,
                    "baseline_p95_ms": 100.0,
                    "candidate_p95_ms": 150.0,
                }
            )
            self.assertTrue(res_unq["passed"])

            # Qualified exactly 10% -> PASS
            res_eq10 = perf_evidence.evaluate_guards(
                wall={"p95_qualified": True, "baseline_p95_ms": 100.0, "candidate_p95_ms": 110.0}
            )
            self.assertTrue(res_eq10["passed"])

            # Qualified >10% but exactly 5ms -> PASS (40 -> 45 is +12.5%, +5.0ms)
            res_eq5 = perf_evidence.evaluate_guards(
                wall={"p95_qualified": True, "baseline_p95_ms": 40.0, "candidate_p95_ms": 45.0}
            )
            self.assertTrue(res_eq5["passed"])

            # Qualified >10% AND >5ms -> FAIL
            res_fail = perf_evidence.evaluate_guards(
                wall={"p95_qualified": True, "baseline_p95_ms": 40.0, "candidate_p95_ms": 45.1}
            )
            self.assertFalse(res_fail["passed"])

        def test_cpu_gate_boundaries(self) -> None:
            # ratio == 1.05 and delta >= 5ms -> PASS
            self.assertTrue(perf_evidence.evaluate_guards(cpu={"ratio": 1.05, "median_delta_ms": 10.0})["passed"])
            # ratio > 1.05 and delta < 5ms -> PASS
            self.assertTrue(perf_evidence.evaluate_guards(cpu={"ratio": 1.06, "median_delta_ms": 4.99})["passed"])
            # ratio > 1.05 and delta == 5ms -> FAIL (>= 5ms)
            self.assertFalse(perf_evidence.evaluate_guards(cpu={"ratio": 1.051, "median_delta_ms": 5.0})["passed"])

        def test_codegen_guard_boundaries(self) -> None:
            # All exact boundaries -> PASS
            res_ok = perf_evidence.evaluate_guards(
                codegen={
                    "case_ratios": [1.03, 0.99, 1.01],
                    "text_ratio": 1.03,
                    "total_artifact_ratio": 1.05,
                }
            )
            self.assertTrue(res_ok["passed"], res_ok)

            # Single case > 1.03 -> FAIL
            res_case = perf_evidence.evaluate_guards(codegen={"case_ratios": [1.031, 0.95, 0.95]})
            self.assertFalse(res_case["passed"])
            self.assertTrue(any("case" in v for v in res_case["regressions"]))

            # Geomean > 1.01 with all cases <= 1.03 -> FAIL
            res_gm = perf_evidence.evaluate_guards(codegen={"case_ratios": [1.011, 1.011, 1.011]})
            self.assertFalse(res_gm["passed"])
            self.assertTrue(any("geomean" in v for v in res_gm["regressions"]))

            # Text > 1.03 -> FAIL
            self.assertFalse(
                perf_evidence.evaluate_guards(
                    codegen={"baseline_text_bytes": 1000, "candidate_text_bytes": 1031}
                )["passed"]
            )
            # Total artifact > 1.05 -> FAIL
            self.assertFalse(
                perf_evidence.evaluate_guards(
                    codegen={"baseline_total_bytes": 1000, "candidate_total_bytes": 1051}
                )["passed"]
            )

        def test_memory_guard_boundaries(self) -> None:
            # Exact boundaries -> PASS
            res_ok = perf_evidence.evaluate_guards(
                memory={"peak_active_ratio": 1.10, "steady_retained_ratio": 1.05}
            )
            self.assertTrue(res_ok["passed"])

            # Peak > 10% -> FAIL
            self.assertFalse(perf_evidence.evaluate_guards(memory={"peak_active_ratio": 1.101})["passed"])

            # Steady > 5% outside budget (default) -> FAIL
            self.assertFalse(perf_evidence.evaluate_guards(memory={"steady_retained_ratio": 1.051})["passed"])

            # Steady > 5% within explicit budget -> PASS
            res_budget_ok = perf_evidence.evaluate_guards(
                memory={
                    "baseline_steady_retained_bytes": 1000,
                    "candidate_steady_retained_bytes": 1080,
                    "steady_retained_budget_bytes": 1100,
                }
            )
            self.assertTrue(res_budget_ok["passed"])

            # Steady > 5% exceeding explicit budget -> FAIL
            res_budget_fail = perf_evidence.evaluate_guards(
                memory={
                    "baseline_steady_retained_bytes": 1000,
                    "candidate_steady_retained_bytes": 1101,
                    "steady_retained_budget_bytes": 1100,
                }
            )
            self.assertFalse(res_budget_fail["passed"])


    class CliTests(unittest.TestCase):
        def test_cli_validate_and_summarize(self) -> None:
            doc = make_valid_doc(n_pairs=6)
            with tempfile.TemporaryDirectory() as td:
                valid_path = Path(td) / "valid.json"
                valid_path.write_text(json.dumps(doc), encoding="utf-8")

                r_val = subprocess.run(
                    [sys.executable, "-I", str(SCRIPT), "validate", str(valid_path)],
                    capture_output=True,
                    text=True,
                )
                self.assertEqual(r_val.returncode, 0, r_val.stderr + r_val.stdout)
                self.assertTrue(json.loads(r_val.stdout)["valid"])

                r_sum = subprocess.run(
                    [sys.executable, "-I", str(SCRIPT), "summarize", str(valid_path), "--resamples", "200"],
                    capture_output=True,
                    text=True,
                )
                self.assertEqual(r_sum.returncode, 0, r_sum.stderr + r_sum.stdout)
                payload = json.loads(r_sum.stdout)
                self.assertEqual(payload["n_pairs"], 6)
                self.assertFalse(payload["p95_qualified"])
                self.assertEqual(payload["validation_errors"], [])

                bad_doc = copy.deepcopy(doc)
                bad_doc["status"] = "ok"
                bad_doc["baseline"]["commit"] = None
                bad_path = Path(td) / "bad.json"
                bad_path.write_text(json.dumps(bad_doc), encoding="utf-8")
                r_bad = subprocess.run(
                    [sys.executable, "-I", str(SCRIPT), "validate", str(bad_path)],
                    capture_output=True,
                    text=True,
                )
                self.assertEqual(r_bad.returncode, 1)
                self.assertFalse(json.loads(r_bad.stdout)["valid"])

    return [("SchemaValidationTests", SchemaValidationTests), ("StatsEngineTests", StatsEngineTests), ("GuardRuleBoundaryTests", GuardRuleBoundaryTests), ("CliTests", CliTests)]


def _section_baseline_runner() -> list[tuple[str, type[unittest.TestCase]]]:
    """Unit tests for scripts/run_p00_baseline.py."""
    import json
    from pathlib import Path
    import sys
    import tempfile
    import unittest
    from unittest import mock

    ROOT = _AGNI_REPO_ROOT
    sys.path.insert(0, str(ROOT / "scripts"))
    import run_p00_baseline as runner  # noqa: E402


    class TestRunP00Baseline(unittest.TestCase):
        def _make_fake_repo(self, root: Path, scripts=("perf_gate.py", "benchmark_builds.py", "benchmark_runtime.py")):
            scripts_dir = root / "scripts"
            scripts_dir.mkdir(parents=True, exist_ok=True)
            for name in scripts:
                (scripts_dir / name).write_text("# stub\n", encoding="utf-8")

        def test_build_plan_smoke_and_aa(self):
            with tempfile.TemporaryDirectory() as tmp:
                tmp_path = Path(tmp)
                self._make_fake_repo(tmp_path)
                smoke_plan = runner.build_plan(
                    baseline_agni=tmp_path / "agni.exe",
                    candidate_agni=tmp_path / "agni.exe",
                    work_dir=tmp_path / "work",
                    out_dir=tmp_path / "out",
                    mode="smoke",
                    samples=3,
                    cpu=0,
                    repo_root=tmp_path,
                )
                by_id = {step["id"]: step for step in smoke_plan}
                self.assertIn("perf_gate_counters", by_id)
                self.assertIn("perf_gate_timed", by_id)
                self.assertIn("builds_dev_o0_debug_full", by_id)
                self.assertIn("builds_rel_o2_debug_none", by_id)
                self.assertIn("builds_vortex_build", by_id)
                self.assertIn("builds_vortex_test", by_id)
                self.assertIn("checks_classic_10k", by_id)
                self.assertIn("runtime_all", by_id)
                self.assertIn("runtime_aggregates", by_id)
                self.assertIn("runtime_simd", by_id)

                dev_cmd = by_id["builds_dev_o0_debug_full"]["command"]
                self.assertIn("10k", dev_cmd)
                self.assertNotIn("10k,100k", dev_cmd)
                self.assertIn("full,full", dev_cmd)
                self.assertIn("O0", dev_cmd)

                rel_cmd = by_id["builds_rel_o2_debug_none"]["command"]
                self.assertIn("10k", rel_cmd)
                self.assertIn("none,none", rel_cmd)
                self.assertIn("O2", rel_cmd)

                vortex_cmd = by_id["builds_vortex_build"]["command"]
                self.assertIn("one-body,new-instance", vortex_cmd)
                self.assertIn("--agni-counters", vortex_cmd)

                vtest_cmd = by_id["builds_vortex_test"]["command"]
                self.assertIn("test-body", vtest_cmd)

                self.assertTrue(by_id["perf_gate_counters"]["script_exists"])
                self.assertFalse(by_id["checks_classic_10k"]["script_exists"])

                rt_cmd = by_id["runtime_simd"]["command"]
                self.assertIn("--cpu", rt_cmd)
                self.assertIn("0", rt_cmd)
                self.assertIn("simd", rt_cmd)

                full_plan = runner.build_plan(
                    baseline_agni=tmp_path / "base.exe",
                    candidate_agni=tmp_path / "cand.exe",
                    work_dir=tmp_path / "work",
                    out_dir=tmp_path / "out",
                    mode="full",
                    samples=15,
                    cpu=2,
                    repo_root=tmp_path,
                )
                full_by_id = {step["id"]: step for step in full_plan}
                self.assertIn("10k,100k", full_by_id["builds_dev_o0_debug_full"]["command"])
                self.assertIn("10k,100k", full_by_id["builds_rel_o2_debug_none"]["command"])
                self.assertIn("2", full_by_id["runtime_all"]["command"])
                self.assertIn("15", full_by_id["perf_gate_timed"]["command"])

        def test_runtime_samples_clamped(self):
            self.assertEqual(runner.clamp_runtime_samples(1), 3)
            self.assertEqual(runner.clamp_runtime_samples(15), 15)
            self.assertEqual(runner.clamp_runtime_samples(99), 31)

        def test_default_samples_by_mode(self):
            self.assertEqual(runner.default_samples("smoke"), 3)
            self.assertEqual(runner.default_samples("aa"), 15)
            self.assertEqual(runner.default_samples("full"), 15)

        def test_host_inventory_fields(self):
            inv = runner.collect_host_inventory(repo_root=ROOT)
            for key in (
                "git_head",
                "git_branch",
                "git_dirty",
                "os",
                "platform",
                "machine",
                "python",
                "cpu_model",
                "logical_cores",
                "physical_cores",
                "ram_bytes",
                "clang_version",
                "llvm_version",
            ):
                self.assertIn(key, inv)
            self.assertIsInstance(inv["logical_cores"], int)
            self.assertGreater(inv["logical_cores"], 0)
            self.assertIsInstance(inv["git_head"], str)
            self.assertEqual(len(inv["git_head"]), 40)

        def test_external_repo_audit_marks_missing_and_git_repo(self):
            with tempfile.TemporaryDirectory() as tmp:
                ext = Path(tmp)
                present = ext / "grain"
                present.mkdir()
                not_git = ext / "kiln"
                not_git.mkdir()

                def fake_run_text(cmd, cwd=None, timeout=30):
                    target = Path(cmd[2])
                    if target == present and "rev-parse" in cmd:
                        return 0, "a" * 40, ""
                    if target == present and "status" in cmd:
                        return 0, " M foo.agni", ""
                    return 128, "", "not a git repository"

                with mock.patch.object(runner, "run_text", side_effect=fake_run_text):
                    repos = runner.audit_external_repos(
                        external_root=ext,
                        repo_specs=(("grain", "grain"), ("kiln", "kiln"), ("veyl", "veyl")),
                    )
                by_name = {r["name"]: r for r in repos}
                self.assertEqual(by_name["grain"]["status"], "ok")
                self.assertEqual(by_name["grain"]["commit"], "a" * 40)
                self.assertTrue(by_name["grain"]["dirty"])
                self.assertEqual(by_name["kiln"]["status"], "not-a-git-repo")
                self.assertIsNone(by_name["kiln"]["commit"])
                self.assertEqual(by_name["veyl"]["status"], "missing")
                self.assertFalse(by_name["veyl"]["present"])

        def test_dry_run_writes_summary_and_report_with_missing_cells(self):
            with tempfile.TemporaryDirectory() as tmp:
                tmp_path = Path(tmp)
                fake_repo = tmp_path / "repo"
                self._make_fake_repo(fake_repo, scripts=("perf_gate.py", "benchmark_builds.py"))
                ext_root = tmp_path / "ext"
                ext_root.mkdir()
                out_dir = tmp_path / "out"
                fake_bin = tmp_path / "missing-agni.exe"

                args = runner.parse_args(
                    [
                        "--baseline-agni",
                        str(fake_bin),
                        "--out-dir",
                        str(out_dir),
                        "--mode",
                        "smoke",
                        "--external-root",
                        str(ext_root),
                        "--dry-run",
                    ]
                )
                fake_host = {
                    "git_head": "b" * 40,
                    "git_branch": "main",
                    "git_dirty": False,
                    "os": "windows",
                    "platform": "Windows-11",
                    "machine": "AMD64",
                    "python": "3.13.0",
                    "cpu_model": "Test CPU",
                    "logical_cores": 8,
                    "physical_cores": 4,
                    "ram_bytes": 16 * 1024 ** 3,
                    "clang_path": None,
                    "clang_version": None,
                    "llvm_version": None,
                }
                with mock.patch.object(runner, "collect_host_inventory", return_value=fake_host):
                    rc = runner.run(args, repo_root=fake_repo)
                self.assertEqual(rc, 0)

                summary_path = out_dir / "p00-summary.json"
                report_path = out_dir / "p00-report.md"
                self.assertTrue(summary_path.is_file())
                self.assertTrue(report_path.is_file())

                summary = json.loads(summary_path.read_text(encoding="utf-8"))
                self.assertEqual(summary["schema"], runner.SCHEMA)
                self.assertEqual(summary["status"], "dry-run")
                self.assertTrue(summary["dry_run"])
                self.assertEqual(summary["parameters"]["samples"], 3)
                self.assertEqual(summary["parameters"]["cpu"], 0)
                self.assertEqual(summary["parameters"]["baseline_agni"], summary["parameters"]["candidate_agni"])

                missing_ids = {(m["area"], m["id"]) for m in summary["missing_cells"]}
                self.assertIn(("host", "clang_version"), missing_ids)
                self.assertIn(("host", "llvm_version"), missing_ids)
                self.assertIn(("binary", "baseline"), missing_ids)
                self.assertIn(("script", "checks_classic_10k"), missing_ids)
                self.assertIn(("script", "runtime_all"), missing_ids)
                self.assertIn(("external_repo", "grain"), missing_ids)
                self.assertIn(("external_repo", "warp"), missing_ids)

                report = report_path.read_text(encoding="utf-8")
                self.assertIn("# P00 Baseline & A/A Report (smoke)", report)
                self.assertIn("## 1. Run Metadata & Scope", report)
                self.assertIn("## 2. Host & Toolchain Inventory", report)
                self.assertIn("## 3. Step Execution Matrix", report)
                self.assertIn("## 4. Benchmark Metrics Summary", report)
                self.assertIn("## 5. External Repository Audit", report)
                self.assertIn("## 6. Missing Cells & Gaps", report)
                self.assertIn("## 7. Verification & Artifacts", report)
                self.assertIn("checks_classic_10k", report)
                self.assertIn("clang_version", report)
                self.assertIn("grain", report)

        def test_execute_step_skips_missing_script(self):
            step = {
                "id": "checks_classic_10k",
                "group": "checks",
                "script": "scripts/benchmark_checks.py",
                "script_exists": False,
                "command": ["python", "-I", "missing.py"],
                "work_dir": "unused",
                "output_path": None,
                "status": "planned",
                "returncode": None,
                "duration_s": None,
                "reason": None,
                "metrics": None,
                "stdout_tail": "",
                "stderr_tail": "",
            }
            result = runner.execute_step(step, timeout_s=10)
            self.assertEqual(result["status"], "skipped")
            self.assertIn("not present", result["reason"])

        def test_render_report_includes_parsed_build_and_runtime_metrics(self):
            summary = {
                "schema": runner.SCHEMA,
                "mode": "aa",
                "status": "ok",
                "dry_run": False,
                "started_utc": "2026-01-01T00:00:00+00:00",
                "finished_utc": "2026-01-01T00:01:00+00:00",
                "parameters": {
                    "baseline_agni": "base",
                    "candidate_agni": "cand",
                    "sizes": "10k,100k",
                    "samples": 15,
                    "runtime_samples": 15,
                    "cpu": 0,
                    "timeout_s": 1800,
                    "work_dir": "work",
                    "out_dir": "out",
                },
                "host": {
                    "git_head": "c" * 40,
                    "git_branch": "main",
                    "git_dirty": False,
                    "os": "windows",
                    "platform": "Windows-11",
                    "machine": "AMD64",
                    "python": "3.13.0",
                    "cpu_model": "CPU",
                    "logical_cores": 8,
                    "physical_cores": 4,
                    "ram_bytes": 32 * 1024 ** 3,
                    "clang_version": "clang 23",
                    "llvm_version": "23.0.0",
                },
                "binaries": {
                    "baseline": {"version": "agni 0.9", "sha256": "1" * 64, "capabilities": {"features": ["a"]}},
                    "candidate": {"version": "agni 0.9", "sha256": "1" * 64, "capabilities": {"features": ["a"]}},
                },
                "external_repos": [
                    {"name": "grain", "path": "C:\\repos\\grain", "present": True, "commit": "d" * 40, "dirty": False, "status": "ok", "reason": None}
                ],
                "steps": [
                    {
                        "id": "builds_dev_o0_debug_full",
                        "group": "builds",
                        "script": "scripts/benchmark_builds.py",
                        "script_exists": True,
                        "status": "ok",
                        "duration_s": 12.345,
                        "reason": None,
                        "metrics": {
                            "ab": [
                                {
                                    "size": "10k",
                                    "opt": "O0",
                                    "scenario": "noop",
                                    "ratio_median": 1.0012,
                                    "cpu_ratio_median": 0.9987,
                                    "a_cpu_median_ms": 120.5,
                                    "b_cpu_median_ms": 120.7,
                                }
                            ]
                        },
                    },
                    {
                        "id": "runtime_all",
                        "group": "runtime",
                        "script": "scripts/benchmark_runtime.py",
                        "script_exists": True,
                        "status": "ok",
                        "duration_s": 5.0,
                        "reason": None,
                        "metrics": {
                            "workloads": {
                                "hash": {"agni_median_ms": 42.25},
                            }
                        },
                    },
                ],
                "missing_cells": [],
                "counts": {"ok": 2, "failed": 0, "skipped": 0, "planned": 0, "unavailable": 0, "timeout": 0},
            }
            report = runner.render_report_md(summary)
            self.assertIn("CPU ratio `0.9987`", report)
            self.assertIn("`runtime/hash`", report)
            self.assertIn("42.25", report)
            self.assertIn("None. All host fields", report)

    return [("TestRunP00Baseline", TestRunP00Baseline)]


def _section_timings_detail() -> list[tuple[str, type[unittest.TestCase]]]:
    """Tests for companion timings detail report and bounded reason histograms."""

    import json
    import os
    from pathlib import Path
    import re
    import subprocess
    import sys
    import tempfile
    import unittest

    ROOT = _AGNI_REPO_ROOT
    sys.path.insert(0, str(ROOT / "scripts"))
    import perf_gate  # noqa: E402

    STANDARD_BUCKETS = (
        "noop_outcome",
        "check_eligibility",
        "snapshot_outcome",
        "summary_outcome",
        "warm_outcome",
    )
    ALLOWED_BUCKETS = STANDARD_BUCKETS + (
        "build_fn_reuse_miss",
        "check_miss_reason",
        "fn_reuse_miss",
        "warm_ineligible_reason",
        "warm_miss_reason",
    )
    REQUIRED_DETAIL_KEYS = (
        "schema_version",
        "top_level_stages_ms",
        "nested_stages_ms",
        "exclusive_stages_ms",
        "attempted_stages_ms",
        "adopted_stages_ms",
        "critical_path_stages",
        "retry_count",
        "retries",
        "reason_histograms",
        "memory",
    )
    STATIC_FILES = (
        ROOT / "src" / "driver" / "NoopProbe.cpp",
        ROOT / "src" / "driver" / "SnapshotPlan.cpp",
        ROOT / "src" / "driver" / "SummaryPlan.cpp",
        ROOT / "src" / "driver" / "FileCheck.cpp",
        ROOT / "src" / "driver" / "FileSession.cpp",
        ROOT / "src" / "cli" / "ProjectBuild.cpp",
    )
    TIMINGS_WRITERS = (
        ROOT / "src" / "driver" / "FileSession.cpp",
        ROOT / "src" / "driver" / "NoopProbe.cpp",
        ROOT / "src" / "driver" / "CheckedActions.cpp",
        ROOT / "src" / "driver" / "ObjectBuild.cpp",
        ROOT / "src" / "cli" / "ProjectBuild.cpp",
    )
    RECORD_REASON_RE = re.compile(r'RecordReason\s*\(\s*"([^"]+)"\s*,\s*(.*?)\s*\)', re.DOTALL)
    RECORD_RETRY_RE = re.compile(r'RecordRetry\s*\(\s*"([^"]+)"\s*\)')


    def _is_static_label_expr(expr):
        """Allow string literals, ternaries of literals, or validated warm/check/fn reason fields."""
        expr = expr.strip()
        if re.fullmatch(r'"[a-z0-9_]+"', expr):
            return True
        if expr in ("warm.m_IneligibleReason", "warm.m_MissReason", "decision.m_Reason", "dec.m_Reason"):
            return True
        match = re.fullmatch(r'.+\?\s*"([a-z0-9_]+)"\s*:\s*"([a-z0-9_]+)"', expr, re.DOTALL)
        return bool(match)


    def _validate_detail_doc(doc):
        assert isinstance(doc, dict)
        for key in REQUIRED_DETAIL_KEYS:
            assert key in doc, f"missing detail key: {key}"
        assert doc["schema_version"] == "0.2-detail"
        assert isinstance(doc["top_level_stages_ms"], dict)
        assert isinstance(doc["nested_stages_ms"], dict)
        assert isinstance(doc["exclusive_stages_ms"], dict)
        assert isinstance(doc["attempted_stages_ms"], dict)
        assert isinstance(doc["adopted_stages_ms"], dict)
        assert isinstance(doc["retry_count"], int) and not isinstance(doc["retry_count"], bool)
        assert doc["retry_count"] >= 0
        assert isinstance(doc["retries"], dict)
        assert isinstance(doc["memory"], dict)
        for mem_key in ("peak_rss_bytes", "working_set_bytes"):
            assert mem_key in doc["memory"] and isinstance(doc["memory"][mem_key], int)

        for stage, ms in doc["top_level_stages_ms"].items():
            excl = doc["exclusive_stages_ms"].get(stage)
            assert excl is not None, f"missing exclusive duration for {stage}"
            assert 0.0 <= excl <= ms + 1e-9, f"invalid exclusive duration for {stage}: {excl} vs {ms}"

        crit = doc["critical_path_stages"]
        assert isinstance(crit, list)
        for prev, cur in zip(crit, crit[1:]):
            assert prev["ms"] > cur["ms"] or (prev["ms"] == cur["ms"] and prev["stage"] <= cur["stage"])

        hists = doc["reason_histograms"]
        assert isinstance(hists, dict)
        for bucket in STANDARD_BUCKETS:
            assert bucket in hists, f"missing bucket: {bucket}"
        for bucket, counts in hists.items():
            assert isinstance(counts, dict), f"bucket {bucket} must be dict"
            assert len(counts) <= 64, f"bucket {bucket} exceeded 64 categories: {len(counts)}"
            for cat, count in counts.items():
                assert isinstance(cat, str) and re.fullmatch(r"[a-z0-9_]+", cat), f"non-static category {cat!r}"
                assert isinstance(count, int) and not isinstance(count, bool) and count >= 0


    class TimingsDetailContractTests(unittest.TestCase):
        def test_schema_02_preserved_in_noop_cpp(self):
            noop_cpp = (ROOT / "src" / "Noop.cpp").read_text(encoding="utf-8")
            self.assertIn('\\"schema_version\\":\\"0.2\\"', noop_cpp)
            self.assertIn('\\"schema_version\\":\\"0.2-detail\\"', noop_cpp)
            self.assertIn("AGNI_INTERNAL_TIMINGS_DETAIL", noop_cpp)
            self.assertIn('.detail.json', noop_cpp)

        def test_bounded_histogram_cap_defined(self):
            noop_hpp = (ROOT / "src" / "Noop.hpp").read_text(encoding="utf-8")
            noop_cpp = (ROOT / "src" / "Noop.cpp").read_text(encoding="utf-8")
            self.assertIn("k_MaxReasonCategories = 64", noop_hpp)
            self.assertIn('counts["other"]', noop_cpp)
            for bucket in STANDARD_BUCKETS:
                self.assertIn(f'"{bucket}"', noop_cpp)

        def test_driver_instrumentation_uses_static_labels_only(self):
            seen_buckets = set()
            seen_retries = set()
            for path in STATIC_FILES:
                text = path.read_text(encoding="utf-8")
                for bucket, cat_expr in RECORD_REASON_RE.findall(text):
                    self.assertIn(bucket, ALLOWED_BUCKETS, f"{path}: unexpected bucket {bucket!r}")
                    self.assertTrue(_is_static_label_expr(cat_expr), f"{path}: non-static label {cat_expr!r}")
                    seen_buckets.add(bucket)
                for reason in RECORD_RETRY_RE.findall(text):
                    self.assertTrue(re.fullmatch(r"[a-z0-9_]+", reason), f"{path}: non-static retry {reason!r}")
                    seen_retries.add(reason)
            self.assertTrue(set(STANDARD_BUCKETS).issubset(seen_buckets))
            self.assertIn("snapshot_reload", seen_retries)
            for path in TIMINGS_WRITERS:
                self.assertIn("WriteCompanionDetail", path.read_text(encoding="utf-8"), f"missing writer wiring in {path}")
            file_session = (ROOT / "src" / "driver" / "FileSession.cpp").read_text(encoding="utf-8")
            self.assertIn('RecordSessionRetry("summary_stale")', file_session)
            self.assertIn("SaveRetryState()", file_session)
            self.assertIn("RestoreRetryState()", file_session)
            self.assertIn("ClearRetryState()", file_session)
            file_check = (ROOT / "src" / "driver" / "FileCheck.cpp").read_text(encoding="utf-8")
            self.assertIn("BeginAttempt()", file_check)
            self.assertNotIn('RecordRetry("summary_stale")', file_check)


    class TimingsDetailLiveTests(unittest.TestCase):
        def _agni_bin(self):
            raw = os.environ.get("AGNI_BIN", "").strip()
            if not raw:
                self.skipTest("AGNI_BIN not set")
            path = Path(raw)
            if not path.is_file():
                self.skipTest(f"AGNI_BIN missing: {path}")
            return path

        def _run_build(self, agni, src, out_exe, cache_dir, timings_path, detail_env):
            env = dict(os.environ)
            env["AGNI_DAEMON"] = "off"
            env["AGNI_CACHE_DIR"] = str(cache_dir)
            if detail_env is None:
                env.pop("AGNI_INTERNAL_TIMINGS_DETAIL", None)
            else:
                env["AGNI_INTERNAL_TIMINGS_DETAIL"] = detail_env
            cmd = [
                str(agni),
                "build",
                str(src),
                "-o",
                str(out_exe),
                "--cache-root",
                str(cache_dir),
                "--debug=none",
                "--timings",
                str(timings_path),
            ]
            res = subprocess.run(cmd, capture_output=True, text=True, timeout=180, env=env)
            self.assertEqual(res.returncode, 0, msg=f"{res.stdout}\n{res.stderr}")
            return json.loads(timings_path.read_text(encoding="utf-8"))

        def _run_check(self, agni, src, cache_dir, timings_path, detail_env):
            env = dict(os.environ)
            env["AGNI_DAEMON"] = "off"
            env["AGNI_CACHE_DIR"] = str(cache_dir)
            if detail_env is None:
                env.pop("AGNI_INTERNAL_TIMINGS_DETAIL", None)
            else:
                env["AGNI_INTERNAL_TIMINGS_DETAIL"] = detail_env
            cmd = [
                str(agni),
                "check",
                str(src),
                "--cache-root",
                str(cache_dir),
                "--timings",
                str(timings_path),
            ]
            res = subprocess.run(cmd, capture_output=True, text=True, timeout=180, env=env)
            self.assertEqual(res.returncode, 0, msg=f"{res.stdout}\n{res.stderr}")
            return json.loads(timings_path.read_text(encoding="utf-8"))

        def test_default_no_sidecar_and_opt_in_detail_report(self):
            agni = self._agni_bin()
            with tempfile.TemporaryDirectory(prefix="agni-timings-detail-") as tmp:
                work = Path(tmp)
                src = work / "main.agni"
                src.write_text("module main;\n\nfn main(): i32 {\n    return 0;\n}\n", encoding="utf-8")
                exe = work / ("main.exe" if os.name == "nt" else "main")
                cache_dir = work / "cache"
                timings = work / "timings.json"
                detail = Path(str(timings) + ".detail.json")

                cold = self._run_build(agni, src, exe, cache_dir, timings, detail_env=None)
                self.assertEqual(cold.get("schema_version"), "0.2")
                perf_gate.validate_counter_map(cold.get("counters"), "default_cold")
                self.assertFalse(detail.exists(), "sidecar must not be written when AGNI_INTERNAL_TIMINGS_DETAIL is unset")

                warm_default = self._run_build(agni, src, exe, cache_dir, timings, detail_env="0")
                self.assertEqual(warm_default.get("schema_version"), "0.2")
                self.assertTrue(warm_default.get("cache_hit"))
                self.assertFalse(detail.exists(), "sidecar must not be written when AGNI_INTERNAL_TIMINGS_DETAIL=0")

                warm_detail = self._run_build(agni, src, exe, cache_dir, timings, detail_env="1")
                self.assertEqual(warm_detail.get("schema_version"), "0.2")
                self.assertTrue(warm_detail.get("cache_hit"))
                perf_gate.validate_counter_map(warm_detail.get("counters"), "detail_warm")
                self.assertTrue(detail.is_file(), "sidecar missing when AGNI_INTERNAL_TIMINGS_DETAIL=1")
                doc = json.loads(detail.read_text(encoding="utf-8"))
                _validate_detail_doc(doc)
                self.assertEqual(doc["reason_histograms"]["noop_outcome"].get("hit"), 1)
                self.assertEqual(doc["reason_histograms"]["check_eligibility"].get("non_check"), 1)

        def test_cold_build_and_check_detail_reports(self):
            agni = self._agni_bin()
            with tempfile.TemporaryDirectory(prefix="agni-timings-detail-cold-") as tmp:
                work = Path(tmp)
                src = work / "main.agni"
                src.write_text("module main;\n\nfn main(): i32 {\n    return 0;\n}\n", encoding="utf-8")
                exe = work / ("main.exe" if os.name == "nt" else "main")
                cold_cache = work / "cold-cache"
                cold_timings = work / "cold.json"
                cold_detail = Path(str(cold_timings) + ".detail.json")

                cold = self._run_build(agni, src, exe, cold_cache, cold_timings, detail_env="1")
                self.assertEqual(cold.get("schema_version"), "0.2")
                self.assertFalse(cold.get("cache_hit"))
                perf_gate.validate_counter_map(cold.get("counters"), "detail_cold")
                self.assertTrue(cold_detail.is_file(), "cold detail sidecar missing")
                cold_doc = json.loads(cold_detail.read_text(encoding="utf-8"))
                _validate_detail_doc(cold_doc)
                self.assertEqual(cold_doc["reason_histograms"]["noop_outcome"].get("miss"), 1)
                self.assertEqual(cold_doc["reason_histograms"]["check_eligibility"].get("non_check"), 1)
                self.assertEqual(cold_doc["reason_histograms"]["warm_outcome"].get("ineligible"), 1)
                self.assertTrue(cold_doc["reason_histograms"]["summary_outcome"])
                self.assertTrue(cold_doc["adopted_stages_ms"])
                self.assertEqual(cold_doc["attempted_stages_ms"], {})
                self.assertEqual(cold_doc["retry_count"], 0)

                check_cache = work / "check-cache"
                check_timings = work / "check.json"
                check_detail = Path(str(check_timings) + ".detail.json")

                check_default = self._run_check(agni, src, check_cache, check_timings, detail_env=None)
                self.assertEqual(check_default.get("schema_version"), "0.2")
                perf_gate.validate_counter_map(check_default.get("counters"), "check_default")
                self.assertFalse(check_detail.exists(), "check sidecar must not be written when unset")

                check_on = self._run_check(agni, src, check_cache, check_timings, detail_env="1")
                self.assertEqual(check_on.get("schema_version"), "0.2")
                perf_gate.validate_counter_map(check_on.get("counters"), "check_detail")
                self.assertTrue(check_detail.is_file(), "check detail sidecar missing")
                check_doc = json.loads(check_detail.read_text(encoding="utf-8"))
                _validate_detail_doc(check_doc)
                self.assertEqual(check_doc["reason_histograms"]["check_eligibility"].get("check_command"), 1)
                self.assertEqual(check_doc["reason_histograms"]["noop_outcome"].get("skipped_check"), 1)
                self.assertTrue(check_doc["check_cache"]["exact_hits"] >= 1 or check_doc["reason_histograms"]["summary_outcome"])

    return [("TimingsDetailContractTests", TimingsDetailContractTests), ("TimingsDetailLiveTests", TimingsDetailLiveTests)]


for _factory in (
    _section_bench_units,
    _section_host_lease,
    _section_incremental_fuzz_replay,
    _section_runtime_struct_step,
    _section_benchmark_checks,
    _section_corpus_manifest,
    _section_gen_mixed_project,
    _section_host_pgo,
    _section_perf_evidence,
    _section_baseline_runner,
    _section_timings_detail,
):
    for _pub_name, _cls in _factory():
        _cls.__name__ = _pub_name
        _cls.__qualname__ = _pub_name
        globals()[_pub_name] = _cls


def _run_main() -> None:
    args = list(_REMAINING_ARGV)
    if os.environ.get("AGNI_TEST_SHARD") and not args:
        mod = sys.modules[__name__]
        suite = unittest.defaultTestLoader.loadTestsFromModule(mod)
        all_names: list[str] = []
        for group in suite:
            for case in group:
                all_names.append(f"{case.__class__.__name__}.{case._testMethodName}")
        all_names.sort()
        selected = ctest_shard.pick(all_names)
        if not selected:
            return
        args = selected
    unittest.main(argv=[sys.argv[0], *args])


if __name__ == "__main__":
    _run_main()
