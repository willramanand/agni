"""CLI contract at the boundary between file, project and tool commands."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


class ProjectDispatch(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.cwd = Path(temp.name).resolve()
        (self.cwd / "src").mkdir()
        (self.cwd / "agni.toml").write_text(
            '[package]\nname="route"\nversion="0.1.0"\nentry="src/main.agni"\n',
            encoding="utf-8",
        )
        (self.cwd / "src/main.agni").write_text(
            "module main;\nfn main(): i32 { return 0; }\n", encoding="utf-8"
        )

    def invoke(self, *args, status):
        result = subprocess.run(
            [AGNI, *args], cwd=self.cwd, text=True, capture_output=True,
            env=dict(os.environ, NO_COLOR="1", AGNI_DAEMON="off", AGNI_JOBS="1",
                     AGNI_BUILD_JOBS="1", AGNI_FRONTEND_THREADS="1"),
            stdin=subprocess.DEVNULL, timeout=45,
        )
        self.assertEqual(result.returncode, status, result)
        return result

    def report(self, *args, status):
        result = self.invoke(*args, status=status)
        self.assertEqual(result.stderr, "")
        data = json.loads(result.stdout)
        self.assertEqual(data["command"], args[0])
        self.assertEqual(data["status"], "success" if status == 0 else "error")
        return data

    def test_file_and_project_success(self):
        project = self.report("check", "--manifest-path", "agni.toml", "--format", "json", status=0)
        self.assertEqual(project["diagnostics"], [])
        self.assertEqual([pkg["name"] for pkg in project["packages"]], ["route"])
        self.assertNotIn("checks", project)
        for args in (["--format", "json", "src/main.agni"],
                     ["--module-root", "src", "src/main.agni", "--format", "json"]):
            with self.subTest(args=args):
                file = self.report("check", *args, status=0)
                self.assertEqual(file["diagnostics"], [])
                self.assertEqual(file["checks"], dict(ownership="passed", syntax="passed", types="passed"))
                self.assertNotIn("packages", file)

    def test_file_and_project_errors(self):
        project = self.report("check", "--manifest-path", "bad.agni", "--json", status=1)
        self.assertEqual(project["packages"], [])
        self.assertEqual(project["diagnostics"], [
            dict(code="PKG0002", message=f"requested manifest/directory does not exist: {self.cwd / 'bad.agni'}")
        ])
        file = self.report("check", "bad.agni", "--format", "json", status=1)
        self.assertEqual(file["checks"], dict(ownership="not_run", syntax="not_run", types="not_run"))
        self.assertEqual([d["code"] for d in file["diagnostics"]], ["E9000"])
        self.assertEqual(file["diagnostics"][0]["message"], "cannot read bad.agni")

    def test_report_mode_on_error(self):
        for args in (["check", "--bad", "--json"], ["doc", "--bad", "--format", "json"],
                     ["lint", "--bad", "--json"], ["check", "--target", "--json", "--bad"]):
            # The reporting pre-scan intentionally sees --json even as an option value.
            with self.subTest(args=args):
                data = self.report(*args, status=1)
                self.assertEqual(data["packages"], [])
                self.assertEqual(data["diagnostics"], [dict(code="PKG0001", message="unknown option: --bad")])

    def test_option_errors_and_precedence(self):
        invalid = "option does not apply to the requested command"
        for args, code, message in (
            (["check", "--quiet", "--verbose"], "PKG0001", "--quiet and --verbose cannot be combined"),
            (["check", "--features", "ok,"], "PKG0001", "--features takes comma-separated feature names"),
            (["check", "--lib"], "PKG0001", invalid),
            (["check", "--target", "nonsense", "--lib"], "PKG0901", "unknown target profile: nonsense"),
            (["check", "--diagnostics-version", "1.2", "--diagnostics-version", "1.2"],
             "PKG0001", "specify --diagnostics-version once with 1.1 or 1.2"),
            (["test", "--test-jobs", "0"], "PKG0001", "--test-jobs takes a positive decimal thread count"),
            (["bench", "--max-ratio", "0"], "PKG0001", "--max-ratio takes a positive number"),
            (["build", "--test-jobs", "1"], "PKG0001", invalid),
            (["fix", "--dry-run", "--apply"], "PKG0001", invalid),
        ):
            with self.subTest(args=args):
                data = self.report(*args, "--json", status=1)
                self.assertEqual(data["diagnostics"], [dict(code=code, message=message)])

    def test_package_commands(self):
        created = self.report("new", "dep", "--lib", "--json", status=0)
        self.assertEqual(created["diagnostics"], [])
        self.assertTrue((self.cwd / "dep/agni.toml").is_file())
        for args in (["add", "dep", "--path", "dep"], ["update", "dep"]):
            with self.subTest(args=args):
                data = self.report(*args, "--json", status=0)
                self.assertEqual(data["diagnostics"], [])
                self.assertEqual([pkg["name"] for pkg in data["packages"]], ["dep", "route"])

    def test_invalid_package_commands(self):
        for args, message in (
            (["new"], "new requires one destination and cannot use --locked"),
            (["login", "extra"], "login takes [--registry R] and at most one of --device | --token"),
            (["logout", "extra"], "logout takes [--registry R] with no positional args"),
            (["publish", "extra"], "publish takes no positional arguments (use [--dry-run] "
             "[--allow-dirty] [--registry R])"),
            (["yank", "malformed"], "yank target must be <PKG>@<VER>"),
            (["owner"], "owner requires (add|remove|list) PKG [LOGIN] or "
             "(--add|--remove|--list) PKG"),
            (["upgrade", "extra"], "upgrade takes no positional arguments"),
            (["add", "--git", ""], "add requires <PKG>[@<VER>] [--registry R], or ALIAS "
             "--path DIRECTORY | --git URL [--rev H | --tag T | --branch B | --version V] "
             "[--subdir D | --package P]"),
            (["update", "one", "two"], "update takes at most one dependency alias and cannot use --locked"),
        ):
            with self.subTest(args=args):
                data = self.report(*args, "--json", status=1)
                self.assertEqual(data["diagnostics"], [dict(code="PKG0001", message=message)])

    def test_human_diagnostics(self):
        for args, status, error in (
            (["check", "--format", "json", "--format", "human", "--bad"], 1, "PKG0001: unknown option: --bad"),
            (["check", "--format", "human", "--bad", "--json"], 1, "PKG0001: unknown option: --bad"),
            (["run", "--bad", "--", "--json"], 1, "PKG0001: unknown option: --bad"),
            (["run", "--bad", "--", "--format", "json"], 1, "PKG0001: unknown option: --bad"),
            (["build", "--manifest-path"], 1, "PKG0001: missing value after --manifest-path"),
            (["--unknown"], 1, "PKG0901: command is not implemented; consult agni capabilities"),
            (["bind-c", "--vendor", "--bad"], 1, "PKG0001: unknown option: --bad"),
            (["lsp", "--bad"], 1, "agni lsp: unsupported option '--bad'; usage: agni lsp [--stdio] [--language=<legacy|2026>]"),
            (["symbolize"], 2, "usage: agni symbolize <exe> [<log>]"),
            (["daemon", "unknown"], 1, "usage: agni daemon start [--idle-timeout=N] [--max-rss-mib=M] [--budget-profile=P] [--cache-budget=SIZE] | status [--format json] | stop"),
            (["daemon", "start", "--idle-timeout=invalid"], 1, "agni: error: --idle-timeout takes a positive integer"),
            (["explain", "--format", "json"], 2, "usage: agni explain CODE [--color=auto|always|never]   (for example agni explain E0202)"),
        ):
            with self.subTest(args=args):
                result = self.invoke(*args, status=status)
                self.assertEqual(result.stdout, "")
                self.assertEqual(result.stderr, error + "\n")

    def test_tool_specific_help(self):
        result = self.invoke("bind-c", "--bad", status=2)
        self.assertEqual(result.stdout, "")
        self.assertTrue(result.stderr.startswith("error: bind-c: unknown bind-c option (see agni bind-c --help)\n"))
        result = self.invoke("fmt", "--help", status=0)
        self.assertIn("agni fmt", result.stdout)
        self.assertEqual(result.stderr, "")


if __name__ == "__main__":
    AGNI = Path(sys.argv.pop(1)).resolve()
    unittest.main()
