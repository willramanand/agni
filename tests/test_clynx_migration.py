"""Clynx rename and backwards-compatible migration path tests.

Usage: test_clynx_migration.py <crux> <clynx> <cruxc> <clynxc> <work-dir> [unittest args]
"""
import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

CRUX_EXE = Path(sys.argv[1]).resolve()
CLYNX_EXE = Path(sys.argv[2]).resolve()
CRUXC_EXE = Path(sys.argv[3]).resolve()
CLYNXC_EXE = Path(sys.argv[4]).resolve()
WORK_ROOT = Path(sys.argv[5]).resolve()
WORK_ROOT.mkdir(parents=True, exist_ok=True)


def run_cmd(exe, *args, cwd=None, env=None, expected=0):
    merged = os.environ.copy()
    if env:
        merged.update(env)
    proc = subprocess.run(
        [str(exe), *(str(a) for a in args)],
        cwd=str(cwd) if cwd else None,
        env=merged,
        capture_output=True,
        text=True,
    )
    if expected is not None:
        assert proc.returncode == expected, (
            f"{exe.name} {' '.join(str(a) for a in args)} exited {proc.returncode} "
            f"(expected {expected}):\nSTDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}"
        )
    return proc


class ClynxMigrationTests(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="clynx-", dir=str(WORK_ROOT)))

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def test_diagnostic_styles_and_explain_follow_the_invoked_driver(self):
        app = self.tmp / "limits"
        run_cmd(CLYNX_EXE, "new", app, "--offline")
        source = app / "src/main.cx"
        source.write_text("module main; fn main(){var x=1;let r=&x;x=2;discard r;}")
        env = {"CLYNX_NO_DEPRECATION_WARNINGS":"1", "CLYNX_COLOR":"never",
               "CLYNX_DIAGNOSTIC_STYLE":"auto", "CLYNX_DAEMON":"off"}
        for driver, compiler in [(CLYNX_EXE, CLYNXC_EXE), (CRUX_EXE, CRUXC_EXE)]:
            rich = run_cmd(compiler, "check", source, "--diagnostic-style=rich", env=env, expected=1)
            self.assertIn(f"`{driver.stem} explain E0202`", rich.stderr)
            self.assertIn("[rule violation]", rich.stderr)
            self.assertEqual(rich.stderr.count("shared loan taken here"), 1)
            self.assertIn("Finish using the borrowed value", rich.stderr)
            self.assertIn("E0202", run_cmd(driver, "explain", "E0202", env=env).stdout)
        default = run_cmd(CLYNXC_EXE, "check", source, env=env, expected=1)
        short = run_cmd(CLYNXC_EXE, "check", source, "--diagnostic-style=short",
                        env={**env, "CLYNX_DIAGNOSTIC_STYLE":"plain"}, expected=1)
        self.assertEqual(default.stderr, short.stderr)
        self.assertNotIn("[rule violation]", short.stderr)
        self.assertNotIn("help:", short.stderr)
        project = ["--manifest-path", app / "clynx.toml", "--offline"]
        for command in ("check", "build"):
            plain = run_cmd(CLYNX_EXE, command, *project, "--diagnostic-style=plain",
                            env=env, expected=1)
            self.assertIn("error E0202: [rule violation]", plain.stderr)
            self.assertEqual(plain.stderr.count("shared loan taken here"), 1)
            self.assertIn("help: Finish using the borrowed value", plain.stderr)
            self.assertNotIn("-->", plain.stderr)
            self.assertNotIn("\x1b", plain.stderr)
        report = run_cmd(CLYNX_EXE, "check", *project, "--format", "json",
                         "--diagnostic-style=plain", env=env, expected=1)
        nested = json.loads(json.loads(report.stdout)["compiler_report_json"])
        self.assertEqual(nested["schema_version"], "1.1")
        self.assertNotIn("[rule violation]", nested["diagnostics"][0]["message"])
        self.assertEqual(nested["diagnostics"][0]["notes"], [])

    def test_plain_and_rich_proof_limits(self):
        source = self.tmp / "main.cx"
        for body, code, kind, origin, step in [
            ("fn f(c:bool){var x=1;var y=2;var r=&y;if(c){r=&x;}x=3;discard r;}",
             "E0202", "analysis limit", "shared loan taken here", "End the loan on every incoming path"),
            ("ref struct View{v:&i32;} fn f(){let n=1;let v=View{v:&n};let arr:(&View)[1]=[&v];}",
             "E0902", "analysis limit", "this initializer", "top-level local"),
            ("async fn f(){tasks{}}", "E0901", "unsupported feature", "this keyword", "concurrently"),
        ]:
            source.write_text("module main; " + body + " fn main(){}")
            for style in ("plain", "rich"):
                result = run_cmd(CLYNXC_EXE, "check", source, "--color=never", expected=1,
                                 env={"CLYNX_DIAGNOSTIC_STYLE":style, "CLYNX_DAEMON":"off"})
                self.assertIn(code, result.stderr)
                self.assertIn(f"[{kind}]", result.stderr)
                self.assertNotIn("[rule violation]", result.stderr)
                self.assertEqual(result.stderr.count(origin), 1)
                self.assertIn(step, result.stderr)
                self.assertEqual("-->" in result.stderr, style == "rich")
        source.write_text("module main; fn main(){let x:i32=true;}")
        unrelated = run_cmd(CLYNXC_EXE, "check", source, "--diagnostic-style=plain", expected=1)
        self.assertIn("E0102", unrelated.stderr)
        self.assertNotIn("[analysis limit]", unrelated.stderr)

    def test_imported_contract_and_style_isolation(self):
        folder = self.tmp / "p06"
        shutil.copytree(Path(__file__).parent / "fixtures/diagnostics_a7/p06_receiver", folder)
        args = ["check", folder / "main.cx", "--module-root", folder,
                "--cache-root", self.tmp / "cache", "--color=never"]
        env = {"CLYNX_DAEMON_ID": self.tmp.name, "CLYNX_DAEMON":"1", "CLYNX_DIAGNOSTIC_STYLE":"auto"}
        try:
            for style in ("plain", "rich", "short", "plain"):
                cmd = [*args, "--diagnostic-style=" + style]
                text = run_cmd(CLYNXC_EXE, *cmd, env=env, expected=1).stderr
                direct = run_cmd(CLYNXC_EXE, *cmd, env={**env, "CLYNX_DAEMON":"off"}, expected=1)
                self.assertEqual(text, direct.stderr)
                self.assertEqual(text.count("shared loan taken here"), 1)
                self.assertEqual("whole receiver" in text, style != "short")
                self.assertEqual("world.cx:8:19" in text, style != "short")
                self.assertEqual("-->" in text, style == "rich")
            status = run_cmd(CLYNXC_EXE, "--daemon-status", "--format", "json", env=env)
            self.assertGreaterEqual(json.loads(status.stdout)["requests_served"], 4)
        finally:
            run_cmd(CLYNXC_EXE, "--daemon-stop", env=env, expected=None)

    def test_explain_examples_are_checked_as_printed(self):
        source = self.tmp / "main.cx"
        env = {"CLYNX_NO_DEPRECATION_WARNINGS":"1", "CLYNX_DAEMON":"off"}
        for tool in (CLYNX_EXE, CRUX_EXE):
            for args, status in [((), 2), (("E9999",), 1), (("E0202", "--color=bad"), 2)]:
                proc = run_cmd(tool, "explain", *args, env=env, expected=status)
                self.assertIn(tool.stem + " explain", proc.stderr)
        for code, rule, context in [
            ("E0202", "borrow.exclusive-while-shared", "fn f(){var x=1;"),
            ("E0901", "async.task-group", "import std::task; async fn work():i32{return 1;} async fn f(){"),
            ("E0902", "borrow.nested-binding", "ref struct View{v:&i32;} fn f(){let n=1;let v=View{v:&n};"),
        ]:
            out = run_cmd(CLYNX_EXE, "explain", code, "--color=never", env=env).stdout
            self.assertEqual(out, run_cmd(CRUX_EXE, "explain", code, "--color=never", env=env).stdout)
            rejected, accepted = out.split("rejects `",1)[1].split("` and accepts `",1)
            for statement, status in [(rejected, 1), (accepted.split("`",1)[0], 0)]:
                source.write_text("module main; " + context + statement + "} fn main(){}")
                run = run_cmd(CLYNXC_EXE, "check", source, "--format", "json",
                              "--diagnostics-version", "1.2", env=env, expected=status)
                diagnostics = json.loads(run.stdout)["diagnostics"]
                self.assertEqual([(d["code"], d["rule"]) for d in diagnostics],
                                 [(code, rule)] if status else [])

    def test_clynx_new_build_run_test_clean_uses_clynx_layout_and_cx_extension(self):
        app = self.tmp / "hello"
        run_cmd(CLYNX_EXE, "new", app, "--offline")
        self.assertTrue((app / "clynx.toml").is_file())
        self.assertFalse((app / "crux.toml").exists())
        self.assertTrue((app / "clynx.lock").is_file())
        self.assertTrue((app / "src" / "main.cx").is_file())
        self.assertEqual((app / ".gitignore").read_text(), "/.clynx/\n")

        (app / "src" / "main.cx").write_text(
            "module main;\n\nfn main(): i32 { return 7; }\n"
            'test "clynx unit" { assert(2 + 2 == 4); }\n',
            encoding="utf-8",
        )
        build_proc = run_cmd(CLYNX_EXE, "build", "--manifest-path", app / "clynx.toml", "--offline", "--format", "json")
        report = json.loads(build_proc.stdout)
        self.assertEqual(report["status"], "success")
        exe_name = "hello" + (".exe" if os.name == "nt" else "")
        self.assertTrue((app / ".clynx" / "build" / "dev" / exe_name).is_file())
        self.assertTrue((app / ".clynx" / "compiler").exists())
        self.assertFalse((app / ".crux").exists())

        test_proc = run_cmd(CLYNX_EXE, "test", "--manifest-path", app / "clynx.toml", "--offline", "--format", "json")
        test_report = json.loads(test_proc.stdout)
        self.assertEqual(test_report["test_summary"], {"passed": 1, "failed": 0, "skipped": 0, "filtered": 0})

        run_cmd(CLYNX_EXE, "clean", "--manifest-path", app / "clynx.toml")
        self.assertFalse((app / ".clynx").exists())

    def test_version_and_legacy_deprecation_warnings(self):
        clynx_ver = run_cmd(CLYNX_EXE, "--version")
        self.assertIn("clynx ", clynx_ver.stdout)
        clynxc_ver = run_cmd(CLYNXC_EXE, "--version")
        self.assertIn("clynxc ", clynxc_ver.stdout)
        crux_ver = run_cmd(CRUX_EXE, "--version")
        self.assertTrue(crux_ver.stdout.startswith("crux "))

        # Forced warning on legacy `crux` / `cruxc`
        warn_env = {"CLYNX_DEPRECATION_WARNINGS": "always"}
        p1 = run_cmd(CRUX_EXE, "--version", env=warn_env)
        self.assertIn("'crux' is deprecated; use 'clynx' instead", p1.stderr)
        p2 = run_cmd(CRUXC_EXE, "--version", env=warn_env)
        self.assertIn("'cruxc' is deprecated; use 'clynxc' instead", p2.stderr)

        # Suppressed by CLYNX_NO_DEPRECATION_WARNINGS=1, -q, and --format json
        quiet_env = {**warn_env, "CLYNX_NO_DEPRECATION_WARNINGS": "1"}
        self.assertEqual(run_cmd(CRUX_EXE, "--version", env=quiet_env).stderr, "")
        self.assertEqual(run_cmd(CRUXC_EXE, "--version", env=quiet_env).stderr, "")
        app = self.tmp / "json_suppressed"
        run_cmd(CRUX_EXE, "new", app, "--offline")
        self.assertEqual(run_cmd(CRUX_EXE, "check", "--manifest-path", app / "crux.toml", "--format", "json", env=warn_env).stderr, "")
        self.assertEqual(run_cmd(CRUX_EXE, "check", "--manifest-path", app / "crux.toml", "-q", env=warn_env).stderr, "")

    def test_legacy_crux_project_works_under_both_binaries_and_env_precedence(self):
        app = self.tmp / "legacy_app"
        run_cmd(CRUX_EXE, "new", app, "--offline")
        self.assertTrue((app / "crux.toml").is_file())
        self.assertTrue((app / "crux.lock").is_file())

        custom_crux_build = self.tmp / "custom-crux-build"
        custom_clynx_build = self.tmp / "custom-clynx-build"
        # Legacy CRUX_BUILD_DIR fallback works cleanly under `clynx`
        p_fallback = run_cmd(
            CLYNX_EXE, "build", "--manifest-path", app / "crux.toml", "--offline", "--format", "json",
            env={"CRUX_BUILD_DIR": str(custom_crux_build)},
        )
        rep1 = json.loads(p_fallback.stdout)
        self.assertEqual(rep1["status"], "success")
        exe_name = "legacy_app" + (".exe" if os.name == "nt" else "")
        self.assertTrue((custom_crux_build / "dev" / exe_name).is_file())
        # CLYNX_BUILD_DIR takes precedence over CRUX_BUILD_DIR
        p_override = run_cmd(
            CLYNX_EXE, "build", "--manifest-path", app / "crux.toml", "--offline", "--format", "json",
            env={"CRUX_BUILD_DIR": str(custom_crux_build), "CLYNX_BUILD_DIR": str(custom_clynx_build)},
        )
        rep2 = json.loads(p_override.stdout)
        self.assertEqual(rep2["status"], "success")
        self.assertTrue((custom_clynx_build / "dev" / exe_name).is_file())

    def test_clynx_migrate_single_and_workspace_dry_run_and_apply(self):
        # Single package migration
        single = self.tmp / "single"
        run_cmd(CRUX_EXE, "new", single, "--offline")
        cx_src = single / "src" / "main.cx"
        original_cx = 'module main;\n\nfn main(): i32 { return 0; }\ntest "ok" { assert(true); }\n'
        cx_src.write_text(original_cx, encoding="utf-8")
        run_cmd(CRUX_EXE, "build", "--manifest-path", single / "crux.toml", "--offline")
        self.assertTrue((single / ".crux").is_dir())

        dry = run_cmd(CLYNX_EXE, "migrate", "--dry-run", "--manifest-path", single, "--format", "json")
        dry_rep = json.loads(dry.stdout)
        self.assertTrue(dry_rep["dry_run"])
        self.assertTrue((single / "crux.toml").is_file())
        self.assertFalse((single / "clynx.toml").exists())

        applied = run_cmd(CLYNX_EXE, "migrate", "--manifest-path", single, "--format", "json")
        app_rep = json.loads(applied.stdout)
        self.assertFalse(app_rep["dry_run"])
        self.assertGreaterEqual(len(app_rep["steps"]), 3)
        self.assertTrue((single / "clynx.toml").is_file())
        self.assertTrue((single / "clynx.lock").is_file())
        self.assertTrue((single / ".clynx").is_dir())
        self.assertFalse((single / "crux.toml").exists())
        self.assertFalse((single / "crux.lock").exists())
        self.assertFalse((single / ".crux").exists())
        self.assertEqual((single / ".gitignore").read_text(), "/.clynx/\n")
        self.assertEqual(cx_src.read_text(encoding="utf-8"), original_cx)

        run_cmd(CLYNX_EXE, "test", "--manifest-path", single / "clynx.toml", "--offline")

        # Ambiguous dual manifest check
        (single / "crux.toml").write_text('[package]\nname = "single"\nversion = "0.1.0"\n')
        ambig = run_cmd(CLYNX_EXE, "check", "--manifest-path", single, "--format", "json", expected=1)
        ambig_rep = json.loads(ambig.stdout)
        self.assertEqual(ambig_rep["diagnostics"][0]["code"], "PKG0001")

        # Workspace migration across root + member
        ws = self.tmp / "ws"
        ws.mkdir()
        (ws / "crux.toml").write_text('[workspace]\nmembers = ["member_a"]\n', encoding="utf-8")
        (ws / ".gitignore").write_text("/.crux/\n", encoding="utf-8")
        mem = ws / "member_a"
        (mem / "src").mkdir(parents=True)
        (mem / "crux.toml").write_text(
            '[package]\nname = "member_a"\nversion = "0.1.0"\nentry = "src/main.cx"\n',
            encoding="utf-8",
        )
        (mem / "src" / "main.cx").write_text("module main;\n\nfn main(): i32 { return 0; }\n")
        (mem / ".gitignore").write_text("/.crux/\n", encoding="utf-8")
        run_cmd(CRUX_EXE, "fetch", "--manifest-path", ws / "crux.toml", "--offline")
        self.assertTrue((ws / "crux.lock").is_file())

        ws_mig = run_cmd(CLYNX_EXE, "migrate", "--manifest-path", ws, "--format", "json")
        ws_rep = json.loads(ws_mig.stdout)
        self.assertEqual(ws_rep["status"], "success")
        self.assertTrue((ws / "clynx.toml").is_file())
        self.assertTrue((ws / "clynx.lock").is_file())
        self.assertTrue((mem / "clynx.toml").is_file())
        self.assertFalse((ws / "crux.toml").exists())
        self.assertFalse((mem / "crux.toml").exists())
        run_cmd(CLYNX_EXE, "check", "--manifest-path", mem / "clynx.toml", "--locked", "--offline")


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0], *sys.argv[6:]], verbosity=2)
