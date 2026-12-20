"""Exercise early file-driver failures before the compiler reads a source file."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


class FileRequest(unittest.TestCase):
    def test_build_plan_diagnostics(self):
        cases = [
            (["--target", "missing"], "E0901", "unknown target profile 'missing'"),
            (["--source-plan", "absent", "--profile=dev"], "E0005",
             "--profile / --feature / --declare-feature are single-file options; "
             "a source plan carries the profile and package features"),
            (["--source-plan", "absent", "--module-root", "."], "E0005",
             "--source-plan and --module-root cannot be combined"),
            (["--fuzz-target=go"], "E0005",
             "--fuzz-target needs --sanitize=fuzzer or --sanitize=address,fuzzer"),
            (["--test-modules", "absent"], "E0005", "--test-modules needs --test or --bench"),
        ]
        with tempfile.TemporaryDirectory() as root:
            for cli in COMPILERS:
                for options, code, message in cases:
                    with self.subTest(compiler=cli, options=options):
                        result = subprocess.run([cli, "check", "input.agni", "--format", "json", *options],
                                                cwd=root, env=dict(os.environ, AGNI_DAEMON="off"),
                                                capture_output=True, timeout=30)
                        self.assertEqual(result.returncode, 1, result)
                        self.assertEqual(result.stderr, b"")
                        response = json.loads(result.stdout)
                        self.assertEqual(response["checks"], dict(ownership="not_run", syntax="not_run",
                                                                 types="not_run"))
                        diagnostic, = response["diagnostics"]
                        self.assertEqual((diagnostic["code"], diagnostic["message"]), (code, message))
                        self.assertEqual(Path(diagnostic["primary_span"]["file"]), Path(root) / "input.agni")

    def test_early_diagnostics(self):
        cases = [
            (["--unknown", "--format", "json", "--diagnostics-version", "1.2"],
             "1.2", "unknown option '--unknown'"),
            (["--format", "json", "--diagnostics-version", "1.1", "--diagnostics-version", "1.2"],
             "1.1", "specify --diagnostics-version once with 1.1 or 1.2"),
            (["--format", "json", "--format"], "1.1", "missing value after --format"),
            (["--format", "json", "--emit-deps="], "1.1", "missing value after --emit-deps="),
            (["--format", "json", "--debug=q"], "1.1", "--debug must be none, lines or full"),
            (["--format", "json", "-j", "0"], "1.1", "-j takes a positive decimal thread count"),
            (["--format", "json", "--color=bad"], "1.1", "--color takes auto, always or never"),
            (["--format", "json", "--veyl-out", "ui"], "1.1",
             "use check FILE --module-root DIR --veyl-export SELECTOR --veyl-out DIR for a standalone model export"),
        ]
        with tempfile.TemporaryDirectory() as root:
            for cli in COMPILERS:
                for options, version, message in cases:
                    with self.subTest(compiler=cli, options=options):
                        result = subprocess.run([cli, "check", "input.agni", *options],
                                                cwd=root, env=dict(os.environ, AGNI_DAEMON="off"),
                                                capture_output=True, timeout=30)
                        self.assertEqual(result.returncode, 1, result)
                        self.assertEqual(result.stderr, b"")
                        response = json.loads(result.stdout)
                        self.assertEqual(response["schema_version"], version)
                        self.assertEqual(response["status"], "error")
                        self.assertEqual(response["command"], "check")
                        self.assertEqual(response["checks"], dict(ownership="not_run", syntax="not_run",
                                                                  types="not_run"))
                        diagnostic, = response["diagnostics"]
                        self.assertEqual((diagnostic["code"], diagnostic["severity"], diagnostic["message"]),
                                         ("E0005", "error", message))
                        self.assertEqual(diagnostic["primary_span"], dict(file="<command>", start_byte=0,
                                         end_byte=0, start_line=1, start_column=1, end_line=1, end_column=1))
                        self.assertFalse((Path(root) / "ui").exists())


if __name__ == "__main__":
    if len(sys.argv) != 3:
        raise SystemExit("expected the installed-tool and bootstrap entry points")
    COMPILERS = [Path(path).resolve(strict=True) for path in sys.argv[1:]]
    unittest.main(argv=sys.argv[:1])
