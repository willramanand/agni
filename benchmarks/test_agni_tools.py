"""Offline benchmark selector controls. No compiler, measurements, databases or servers."""
import argparse
import contextlib
import importlib.util
import io
import json
import os
import subprocess
import sys
import tempfile
import types
import unittest
from pathlib import Path
from unittest.mock import patch

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import agni_tools  # noqa: E402


def load(file):
    spec = importlib.util.spec_from_file_location("bench_driver", HERE / file)
    module = importlib.util.module_from_spec(spec)
    fixtures = {
        "package_plan": types.SimpleNamespace(benchmark_plan=lambda src, exe: "source.plan"),
        "sql_backends": types.SimpleNamespace(PORTS=dict(postgres=1, mysql=2, mssql=3)),
    }
    with patch.dict(sys.modules, fixtures), patch.object(sys, "path", sys.path.copy()):
        spec.loader.exec_module(module)
    return module


class StopProbe(Exception):
    """Stop at the workload boundary."""


class SelectAgni(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        self.parser = argparse.ArgumentParser()
        agni_tools.arguments(self.parser, paired=True)
        self.exe = "agni.exe" if os.name == "nt" else "agni"
        self.explicit = self.file("my tool")
        self.alternate = self.file("other")
        self.stack = contextlib.ExitStack()
        self.addCleanup(self.stack.close)
        self.stack.enter_context(patch.dict(os.environ, {"PATH": ""}, clear=True))
        self.stack.enter_context(patch("platform.system", return_value="offline"))
        self.stack.enter_context(patch.object(subprocess, "Popen", side_effect=AssertionError("spawn")))
        self.stack.enter_context(contextlib.redirect_stderr(io.StringIO()))
        self.stack.enter_context(contextlib.redirect_stdout(io.StringIO()))

    def file(self, directory):
        path = self.root / directory / self.exe
        path.parent.mkdir(parents=True, exist_ok=True)
        path.touch()
        path.chmod(0o755)
        return path

    def invoke(self, module, *args):
        with patch.object(sys, "argv", ["run.py", *map(str, args)]):
            module.main()

    def test_precedence_and_no_legacy_fallback(self):
        choose = lambda explicit=None: agni_tools.compiler(self.parser, self.root, explicit)
        os.environ["CRUXC"] = str(self.alternate)
        os.environ["AGNI_COMPILER"] = str(self.alternate)
        with self.assertRaises(SystemExit):
            choose()
        os.environ["PATH"] = str(self.alternate.parent)
        self.assertEqual(choose(), self.alternate)
        local = self.file("build-release")
        self.assertEqual(choose(), local)
        os.environ["AGNI_BIN"] = str(self.alternate)
        self.assertEqual(choose(), self.alternate)
        self.assertEqual(choose(str(self.explicit)), self.explicit)
        with self.assertRaises(SystemExit):
            choose(str(self.root / "missing"))
        os.environ["AGNI_BIN"] = ""
        with self.assertRaises(SystemExit):
            choose()

    def test_label_and_tool_collision(self):
        prebuilt = f"agni_b={self.explicit}"
        args = self.parser.parse_args(["--agni-exe", prebuilt])
        self.assertEqual(agni_tools.alternatives(self.parser, args), ({}, {"crux_b": self.explicit}))
        for invalid in ("--cruxc", "--agnic", "--crux-variant", "--crux-exe"):
            with self.assertRaises(SystemExit):
                self.parser.parse_args([invalid, prebuilt])
        for bad in ("crux", "crux_b", "agni_", "agni_../bad", "agni,agni", "unknown"):
            with self.assertRaises(SystemExit):
                agni_tools.requested(self.parser, bad, {"crux", "crux_b"})
        for extra in (["--agni-variant", prebuilt], ["--agni-exe", prebuilt],
                      ["--agni-variant", f"agni_z={self.root}/missing"]):
            with self.assertRaises(SystemExit):
                agni_tools.alternatives(self.parser, self.parser.parse_args(["--agni-exe", prebuilt, *extra]))

    def test_quic_and_everyday(self):
        quic = load("quic/run.py")
        with patch.object(quic, "check_msquic", return_value=(False, "offline")), \
                patch.object(subprocess, "run", side_effect=StopProbe) as run, self.assertRaises(StopProbe):
            self.invoke(quic, "--agni", self.explicit)
        command = run.call_args.args[0]
        self.assertEqual(command[:2], [str(self.explicit), "build"])
        self.assertIn("--source-plan", command)
        everyday = load("everyday/run_suite.py")
        os.environ["AGNI_BIN"] = str(self.explicit)
        with patch.object(everyday, "PROGRAMS_DIR", self.root), \
                patch.object(everyday, "agni_version", side_effect=StopProbe) as version, \
                patch.object(everyday, "git_head", return_value="offline"), self.assertRaises(StopProbe):
            (self.root / "sample.agni").touch()
            self.invoke(everyday, "--verify-only")
        version.assert_called_once_with(self.explicit)

    def test_http_compile_and_prebuilt(self):
        http = load("http/run.py")
        with patch.object(http, "build_all", side_effect=StopProbe) as build, self.assertRaises(StopProbe):
            self.invoke(http, "--impls", "agni", "--agni", self.explicit, "--work-dir", self.root,
                        "--agni-variant", f"agni_b={self.alternate}")
        args = build.call_args.args[0]
        self.assertEqual(args.agni, self.explicit)
        self.assertEqual(args.agni_variant, {"crux_b": self.alternate})
        self.assertEqual(args.impls, ["crux", "crux_b"])
        with patch.object(http, "build_all", side_effect=StopProbe) as build, self.assertRaises(StopProbe):
            self.invoke(http, "--impls", "agni", "--agni-exe", f"agni={self.explicit}",
                        "--work-dir", self.root)
        self.assertEqual(build.call_args.args[0].agni_exe, {"crux": self.explicit})
        self.assertIsNone(build.call_args.args[0].agni)

    def test_http_saved_results(self):
        http = load("http/run.py")
        flags = ["--impls", "agni_b", "--skip-build", "--work-dir", self.root]
        with self.assertRaises(SystemExit):
            self.invoke(http, *flags)
        saved = {"bins": {"loadgen": str(self.explicit), "crux_b": str(self.alternate)},
                 "metrics": {}, "skipped": {}}
        (self.root / "build.json").write_text(json.dumps(saved), encoding="utf-8")
        with patch.object(subprocess, "run", side_effect=StopProbe), self.assertRaises(StopProbe):
            self.invoke(http, *flags)
        with self.assertRaises(SystemExit):
            self.invoke(http, *flags, "--agni", self.explicit)

    def test_sql_prebuilt_does_not_need_a_compiler(self):
        sql = load("sql/run.py")
        with patch.object(sql, "windows_cpu_load", side_effect=StopProbe), self.assertRaises(StopProbe):
            self.invoke(sql, "--impls", "agni", "--agni-exe", f"agni={self.explicit}")
        with self.assertRaises(SystemExit):
            self.invoke(sql, "--impls", "crux")
        with self.assertRaises(SystemExit):
            self.invoke(sql, "--impls", "agni", "--agni", self.root / "absent")

    def test_remote_labels_and_vendor_selection(self):
        remote = load("sql_remote/run.py")
        remote.sql_backends.port_open = lambda port: False
        self.assertEqual(remote.agni_env()["AGNI_DAEMON"], "0")
        self.assertNotIn("CRUX_INTERNAL_VENDOR_ROOT", remote.agni_env())
        self.invoke(remote, "--impls", "agni_native,agni_async,agni_odbc")
        self.invoke(remote, "--server", "mysql", "--mysql-compress-ab",
                    "--impls", "agni_mysql_off,agni_mysql_zstd")
        with self.assertRaises(SystemExit):
            self.invoke(remote, "--impls", "crux_native")
        self.assertEqual(remote.base_impl("crux_async_b"), "crux_async")
        self.assertEqual(remote.base_impl("crux_odbc_b"), "crux_odbc")

    def test_incremental_keeps_only_native_inputs(self):
        inc = load("everyday/incremental.py")
        os.environ.update(AGNI_CLANG="host", AGNI_LLVM_LIBRARY="library",
                          AGNI_LLD="linker", AGNI_INTERNAL_BUILD_RECORD="omit", AGNI_BIN="omit")
        env = inc.environment(self.root)
        self.assertEqual((env["AGNI_CLANG"], env["AGNI_LLVM_LIBRARY"], env["AGNI_LLD"]),
                         ("host", "library", "linker"))
        self.assertNotIn("AGNI_INTERNAL_BUILD_RECORD", env)
        self.assertNotIn("AGNI_BIN", env)


if __name__ == "__main__":
    unittest.main()
