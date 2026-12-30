"""Exercise the focused benchmark modes without launching a compiler."""

import contextlib
import importlib.util
import io
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

spec = importlib.util.spec_from_file_location("incremental", Path(__file__).with_name("incremental.py"))
bench = importlib.util.module_from_spec(spec)
spec.loader.exec_module(bench)


class IncrementalHarnessTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.argv = ["incremental.py", str(self.root / "out"), "--compiler", "A=" + __file__]

    def exercise(self, kind, daemon):
        work = self.root / (kind + str(daemon))
        log = io.StringIO()
        builds = []
        tools = []
        results = iter([30, 30, 40, 45, 52])
        result = None

        def fake(cmd, **opts):
            nonlocal result
            if cmd[0] != "cc":
                return subprocess.CompletedProcess(cmd, result)
            tools.append(cmd)
            self.assertFalse(dirty.keys() & opts["env"].keys())
            self.assertTrue(Path(opts["env"]["AGNI_HOME"]).is_relative_to(work))
            if cmd[1] == "build":
                builds.append(cmd)
                Path(cmd[cmd.index("-o") + 1]).write_bytes(b"program")
                if "--no-incremental" not in cmd:
                    result = next(results)
            return subprocess.CompletedProcess(cmd, 0, stderr=b"")

        dirty = dict(CRUX_VERIFY_INCREMENTAL="1", AGNI_INTERNAL_BUILD_RECORD="record",
                     AGNI_NO_INCREMENTAL="1", AGNI_DAEMON_SOCKET="other", CRUX_DAEMON_SOCKET="old",
                     CRUX_HOME="elsewhere", AGNI_DAEMON_IDLE_SECS="1", CRUX_DAEMON_MAX_RSS_MIB="16",
                     AGNI_DAEMON_MAX_WORKERS="12", CRUX_DAEMON_AST_TRACE="trace",
                     AGNI_DAEMON_SNAPSHOT_TRACE="snapshot", AGNI_BACKEND="fast")
        with mock.patch.dict(os.environ, dirty), mock.patch.object(subprocess, "run", fake):
            rows = list(bench.sequence(work, "cc", 2, daemon, kind, log))
        observations = [json.loads(line) for line in log.getvalue().splitlines()]
        self.assertEqual(len(observations), 6)
        self.assertEqual([s for s, _ in rows], ["check", "clean", "warm", "private", "public", "instance"])
        self.assertEqual([r["output"] for r in observations], [None, 30, 30, 40, 45, 52])
        for row in observations:
            self.assertEqual("ms" in row, kind == "wall")
            self.assertEqual("timings" in row, kind == "counters")
            self.assertEqual("--timings" in row["command"], kind == "counters")
            if kind == "wall":
                self.assertFalse(any("trace" in arg or "sanitize" in arg or "verify" in arg
                                     for arg in row["command"] if arg.startswith("--")))
        self.assertEqual(sum("--timings" in cmd for cmd in tools), 6 if kind == "counters" else 0)
        self.assertEqual(sum("--verify-incremental" in cmd for cmd in builds),
                         5 if kind == "verify" and not daemon else 0)
        self.assertEqual(sum("--no-incremental" in cmd for cmd in builds),
                         5 if kind == "verify" and daemon else 0)
        return [r["sources"] for r in observations]

    def test_modes_and_source_changes(self):
        for daemon in (False, True):
            wall = self.exercise("wall", daemon)
            self.assertEqual(wall, self.exercise("counters", daemon))
            self.assertEqual(wall, self.exercise("verify", daemon))
            self.assertEqual(wall[0], wall[1])
            self.assertEqual(wall[1], wall[2])
            for i, changed in enumerate([{"lib.agni"}, {"lib.agni", "main.agni"}, {"main.agni"}], 2):
                self.assertEqual({k for k in wall[i] if wall[i][k] != wall[i+1][k]}, changed)

    def test_invalid_plans_fail_before_writing(self):
        for args in ([], ["--reference", "missing"], ["--counters", "--verify"],
                     ["--reference", "A", "--reps", "4"]):
            with self.subTest(args=args), mock.patch.object(sys, "argv", self.argv + args):
                with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as e:
                    bench.main()
                self.assertEqual(e.exception.code, 2)
                self.assertFalse((self.root / "out").exists())

    def test_reference_is_explicit_and_warmup_excluded(self):
        def stub(root, exe, opt, daemon, kind, log, target=None, target_sdk=None, runner=None, target_sysroot=None):
            ms = 1000 if "--1-" in root.name else 12 if root.name.endswith("-A") else 8
            yield "public", ms

        args = self.argv + ["--compiler", "B=" + __file__, "--reference", "B", "--reps", "5",
                            "--o2-direct"]
        with mock.patch.object(sys, "argv", args), mock.patch.object(bench, "sequence", stub):
            with contextlib.redirect_stdout(io.StringIO()):
                bench.main()
        out = self.root / "out"
        self.assertEqual(json.loads((out / "plan.json").read_text())["reference"], "B")
        results = json.loads((out / "summary.json").read_text())["O2-direct"]["public"]
        self.assertEqual(results["A"]["paired_ms"]["min"], 4)
        self.assertEqual(results["A"]["ms"]["max"], 12)
        self.assertEqual(results["B"]["paired_ms"]["max"], 0)


if __name__ == "__main__":
    unittest.main()
