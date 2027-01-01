"""Exercise early file-driver failures before the compiler reads a source file."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


class FileRequest(unittest.TestCase):
    def test_invalid_option_without_source_selects_project_only_in_unified_tool(self):
        args = ["check", "--invalid-option", "--format", "json", "--diagnostics-version", "1.2"]
        with tempfile.TemporaryDirectory() as root:
            reports = []
            for cli in COMPILERS:
                result = subprocess.run([cli, *args], cwd=root, env=dict(os.environ, AGNI_DAEMON="off"),
                                        capture_output=True, timeout=30)
                self.assertEqual(result.returncode, 1, result)
                reports.append(json.loads(result.stdout))
            project, bootstrap = reports
            self.assertEqual(project["schema_version"], "1.0")
            self.assertEqual(project["diagnostics"], [
                {"code": "PKG0001", "message": "unknown option: --invalid-option"}])
            self.assertEqual(bootstrap["schema_version"], "1.2")
            diagnostic, = bootstrap["diagnostics"]
            self.assertEqual(diagnostic["code"], "E0005")
            self.assertNotIn("kind", diagnostic)

    def test_depfile_preserves_loaded_inputs(self):
        with tempfile.TemporaryDirectory() as root:
            directory = Path(root)
            entry = directory / "main.agni"
            helper = directory / "helper.agni"
            asset = directory / "greeting.txt"
            alias = directory / "alias.txt"
            entry.write_text("module app; import helper; fn main(): i32 { return helper::size(); }",
                             encoding="utf-8")
            helper.write_text('module helper; pub fn size(): i32 { let s = '
                              '@build::embed_text("greeting.txt"); return s.byte_len() as i32; }',
                              encoding="utf-8")
            asset.write_text("hello", encoding="utf-8")
            os.link(helper, alias)
            for cli in COMPILERS:
                args = [cli, "check", entry, "--format", "json", "--emit-deps"]
                env = dict(os.environ, AGNI_DAEMON="off")
                depfile = directory / "ok.d"
                depfile.write_bytes(b"other")
                control = subprocess.run([*args, depfile], cwd=root, env=env, capture_output=True, timeout=30)
                self.assertEqual(control.returncode, 0, control)
                self.assertIn(b"greeting.txt", depfile.read_bytes())
                for target in (helper, alias, asset):
                    with self.subTest(compiler=cli, target=target):
                        original = target.read_bytes()
                        result = subprocess.run([*args, target], cwd=root, env=env,
                                                capture_output=True, timeout=30)
                        self.assertEqual(target.read_bytes(), original)
                        self.assertEqual(result.returncode, 1, result)
                        diagnostic, = json.loads(result.stdout)["diagnostics"]
                        self.assertEqual((diagnostic["code"], diagnostic["message"]),
                                         ("E0005", "depfile must not overwrite an input source"))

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

    def test_lto_choices_and_reloadable_profile_refusals(self):
        with tempfile.TemporaryDirectory() as root:
            directory = Path(root)
            entry = directory / "lib.agni"
            entry.write_text("module lib;\nexport C fn value(): i32 { return 1; }\n", encoding="utf-8")
            rel_plan = directory / "rel_plan.toml"
            rel_plan.write_text(
                'schema_version = 2\n'
                'entry_package = "p"\n'
                'profiles = ["ship", "release"]\n'
                '[[packages]]\n'
                'id = "p"\n'
                'name = "p"\n'
                'version = "0.1.0"\n'
                f'root = "{directory.as_posix()}"\n'
                'source_root = "."\n'
                'entry = "lib.agni"\n'
                'declared_features = []\n'
                'features = []\n'
                '[packages.dependencies]\n',
                encoding="utf-8",
            )
            env = dict(os.environ, AGNI_DAEMON="off")
            for cli in COMPILERS:
                with self.subTest(compiler=cli):
                    bad_lto = subprocess.run(
                        [cli, "build", entry, "--lto=bad", "--format", "json"],
                        cwd=root, env=env, capture_output=True, timeout=30,
                    )
                    self.assertEqual(bad_lto.returncode, 1, bad_lto)
                    diag, = json.loads(bad_lto.stdout)["diagnostics"]
                    self.assertEqual((diag["code"], diag["message"]), ("E0005", "--lto must be off, full or thin"))
                    for mode in ("off", "full", "thin"):
                        res = subprocess.run(
                            [cli, "build", entry, f"--lto={mode}", "--format", "json", "-o", directory / f"out_{mode}"],
                            cwd=root, env=env, capture_output=True, timeout=60,
                        )
                        diags = json.loads(res.stdout)["diagnostics"]
                        self.assertFalse(any("--lto must be" in d["message"] for d in diags), diags)

                    for bad_args in (
                        ["--lib", "reloadable", "--release"],
                        ["--lib", "reloadable", "--profile=release"],
                        ["--lib", "reloadable", "--source-plan", str(rel_plan)],
                    ):
                        with self.subTest(cli=cli, bad_args=bad_args):
                            res = subprocess.run(
                                [cli, "build", entry, *bad_args, "--format", "json"],
                                cwd=root, env=env, capture_output=True, timeout=30,
                            )
                            self.assertEqual(res.returncode, 1, res)
                            diag, = json.loads(res.stdout)["diagnostics"]
                            self.assertEqual(diag["code"], "E0005", diag)


if __name__ == "__main__":
    if len(sys.argv) != 3:
        raise SystemExit("expected the installed-tool and bootstrap entry points")
    COMPILERS = [Path(path).resolve(strict=True) for path in sys.argv[1:]]
    unittest.main(argv=sys.argv[:1])
