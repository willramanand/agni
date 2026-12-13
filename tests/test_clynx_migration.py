"""Clynx rename and backwards-compatible migration path tests.

Usage: test_clynx_migration.py <crux> <clynx> <cruxc> <clynxc> <work-dir> [unittest args]
"""
import json
import os
import queue
import re
import shutil
import subprocess
import sys
import tempfile
import threading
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
            ("async gen fn f():i32{yield 1;return 0;}", "E0901", "unsupported feature", "async generators combine", "synchronous generators"),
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

    def assert_no_unexplained_crux(self, text, *, label="", allow=()):
        cleaned = text
        for pattern in allow:
            cleaned = re.sub(pattern, "", cleaned)
        matches = re.findall(r"\b[a-z0-9_]*crux[a-z0-9_]*\b", cleaned, flags=re.IGNORECASE)
        self.assertEqual(matches, [], f"Unexplained Crux spelling in {label}: {matches}\nTEXT:\n{text}")

    def test_canonical_cli_and_compiler_user_visible_output_has_no_crux(self):
        env = {"CLYNX_DAEMON": "off", "CLYNX_COLOR": "never", "CLYNX_DIAGNOSTIC_STYLE": "plain"}
        for exe, label in [(CLYNX_EXE, "clynx"), (CLYNXC_EXE, "clynxc")]:
            help_out = run_cmd(exe, "--help", env=env)
            self.assertEqual(help_out.stderr, "")
            self.assert_no_unexplained_crux(help_out.stdout, label=f"{label} --help")
            ver_out = run_cmd(exe, "--version", env=env)
            self.assertEqual(ver_out.stderr, "")
            self.assertTrue(ver_out.stdout.startswith(label + " "), ver_out.stdout)
            self.assert_no_unexplained_crux(ver_out.stdout, label=f"{label} --version")
            caps_out = run_cmd(exe, "capabilities", "--format", "json", env=env)
            caps = json.loads(caps_out.stdout)
            if label == "clynx":
                self.assertEqual(caps["component"], "clynx")
                self.assertIn("fmt", caps["commands"])
            self.assert_no_unexplained_crux(caps_out.stdout, label=f"{label} capabilities")

        fmt_help = run_cmd(CLYNX_EXE, "fmt", "--help", env=env)
        self.assertIn("clynx fmt [FILE|DIR|@LIST]...", fmt_help.stdout)
        self.assert_no_unexplained_crux(fmt_help.stdout, label="clynx fmt --help")

        sym_usage = run_cmd(CLYNX_EXE, "symbolize", env=env, expected=2)
        self.assertIn("usage: clynx symbolize", sym_usage.stderr)
        self.assert_no_unexplained_crux(sym_usage.stderr, label="clynx symbolize usage")

        bindc_help = run_cmd(CLYNX_EXE, "bind-c", "--help", env=env)
        self.assertIn("usage: clynx bind-c", bindc_help.stdout)
        self.assert_no_unexplained_crux(bindc_help.stdout, label="clynx bind-c --help")

        # Compiler CLI errors, verbose output, and language diagnostics
        missing_in = run_cmd(CLYNXC_EXE, "check", env=env, expected=1)
        self.assertIn("use clynx for manifest builds", missing_in.stderr)
        self.assert_no_unexplained_crux(missing_in.stderr, label="clynxc missing input")

        bad_opt = run_cmd(CLYNXC_EXE, "check", "--out", "x.json", env=env, expected=1)
        self.assertIn("clynxc doc FILE", bad_opt.stderr)
        self.assert_no_unexplained_crux(bad_opt.stderr, label="clynxc --out")

        app = self.tmp / "canon_app"
        run_cmd(CLYNX_EXE, "new", app, "--offline", env=env)
        (app / "src" / "main.cx").write_text("module main;\nfn main(): i32 { return 0; }\n", encoding="utf-8")
        built = run_cmd(CLYNX_EXE, "build", "--manifest-path", app / "clynx.toml", "--offline", "-v", env=env)
        self.assertIn("[clynx] target=", built.stderr)
        self.assertIn("[clynx] running:", built.stderr)
        self.assertIn("[clynxc] target=", built.stderr)
        self.assertIn("[clynxc] link:", built.stderr)
        self.assert_no_unexplained_crux(built.stdout + built.stderr, label="clynx build -v",
                                        allow=[r"\b" + re.escape(str(self.tmp)).replace("\\\\", r"[/\\]") + r"\S*"])
        noop = run_cmd(CLYNX_EXE, "build", "--manifest-path", app / "clynx.toml", "--offline", "-v", env=env)
        self.assertIn("[clynx] cache hit (no-op):", noop.stderr)

        json_check = run_cmd(CLYNX_EXE, "check", "--manifest-path", app / "clynx.toml", "--offline", "--format", "json", env=env)
        rep = json.loads(json_check.stdout)
        self.assertEqual(rep["component"], "clynx")
        self.assert_no_unexplained_crux(json_check.stdout, label="clynx check json")

        bad_fuzz = run_cmd(CLYNX_EXE, "build", "--manifest-path", app / "clynx.toml", "--sanitize=fuzzer", expected=1, env=env)
        self.assertIn("`clynx fuzz MODULE::FN`", bad_fuzz.stderr)
        self.assert_no_unexplained_crux(bad_fuzz.stderr, label="clynx bad fuzz")

        # Diagnostic messages from parser, checker, source, layout
        bad_src = self.tmp / "diag.cx"
        for text in [
            "module m; fn f(): i32 { 1 } fn main() {}",
            "module m; fn f(v: &Vec<i32>) {} fn main() {}",
            "module m; fn f(x: &'a i32): i32 { return *x; } fn main() {}",
            'module m; @layout::gpu("scalar") c struct G { b: bool; } fn main() {}',
        ]:
            bad_src.write_text(text, encoding="utf-8")
            diag = run_cmd(CLYNXC_EXE, "check", bad_src, "--diagnostic-style=plain", env=env, expected=1)
            self.assertIn("Clynx", diag.stderr)
            self.assert_no_unexplained_crux(diag.stderr, label="diagnostic: " + text)

        # Diagnostics JSON schemas use urn:clynx:diagnostics:*
        root = Path(__file__).resolve().parents[1]
        for schema_name, expected_id in [
            ("diagnostics.schema.json", "urn:clynx:diagnostics:1.0"),
            ("diagnostics-1.2.schema.json", "urn:clynx:diagnostics:1.2"),
        ]:
            schema_text = (root / "docs" / schema_name).read_text(encoding="utf-8")
            schema_obj = json.loads(schema_text)
            self.assertEqual(schema_obj["$id"], expected_id)
            self.assertTrue(schema_obj["title"].startswith("Clynx"), schema_obj["title"])
            self.assert_no_unexplained_crux(schema_obj["$id"] + " " + schema_obj["title"], label=schema_name)

    def test_standalone_cache_dir_and_env_aliases(self):
        standalone = self.tmp / "standalone"
        standalone.mkdir()
        src = standalone / "hello.cx"
        src.write_text("module hello;\nfn main(): i32 { return 5; }\n", encoding="utf-8")
        env = {"CLYNX_DAEMON": "off", "CLYNX_STD_CACHE": "off"}

        # Canonical clynxc uses .clynx/compiler, .clynx/build, and .hello*.clynx-lock
        run_cmd(CLYNXC_EXE, "build", src, env=env, cwd=standalone)
        exe_name = "hello" + (".exe" if os.name == "nt" else "")
        self.assertTrue((standalone / ".clynx" / "build" / exe_name).is_file())
        self.assertTrue(list((standalone / ".clynx" / "compiler" / "cache").glob("*/metadata.json")))
        self.assertTrue((standalone / ".clynx" / "build" / f".{exe_name}.clynx-lock").is_file())
        self.assertFalse((standalone / ".crux").exists())

        # Legacy cruxc preserves .crux/compiler and .crux/build
        legacy_dir = self.tmp / "legacy_standalone"
        legacy_dir.mkdir()
        legacy_src = legacy_dir / "hello.cx"
        legacy_src.write_text("module hello;\nfn main(): i32 { return 5; }\n", encoding="utf-8")
        run_cmd(CRUXC_EXE, "build", legacy_src, env={**env, "CLYNX_NO_DEPRECATION_WARNINGS": "1"}, cwd=legacy_dir)
        self.assertTrue((legacy_dir / ".crux" / "build" / exe_name).is_file())
        self.assertTrue(list((legacy_dir / ".crux" / "compiler" / "cache").glob("*/metadata.json")))

        # Formatter config: clynx-fmt.toml canonical, crux-fmt.toml legacy fallback (both JSON and default fmt-cx path)
        fmt_dir = self.tmp / "fmt_cfg"
        fmt_dir.mkdir()
        fmt_src = fmt_dir / "a.cx"
        unformatted = "module a;\nfn main() {\nlet x = 1;\n}\n"
        fmt_src.write_text(unformatted, encoding="utf-8")
        (fmt_dir / "crux-fmt.toml").write_text("indent_width = 2\n", encoding="utf-8")
        r_legacy = json.loads(run_cmd(CLYNX_EXE, "fmt", fmt_src, "--check", "--format", "json", env=env, expected=1).stdout)
        self.assertEqual(r_legacy["component"], "clynx")
        self.assertEqual(Path(r_legacy["files"][0]["config"]).name, "crux-fmt.toml")
        run_cmd(CLYNX_EXE, "fmt", fmt_src, env=env)
        self.assertIn("\n  let x = 1;\n", fmt_src.read_text(encoding="utf-8"))

        (fmt_dir / "clynx-fmt.toml").write_text("indent_width = 4\n", encoding="utf-8")
        r_canon = json.loads(run_cmd(CLYNX_EXE, "fmt", fmt_src, "--check", "--format", "json", env=env, expected=1).stdout)
        self.assertEqual(Path(r_canon["files"][0]["config"]).name, "clynx-fmt.toml")
        fmt_src.write_text(unformatted, encoding="utf-8")
        run_cmd(CLYNX_EXE, "fmt", fmt_src, env=env)
        self.assertIn("\n    let x = 1;\n", fmt_src.read_text(encoding="utf-8"))

        # --emit-header banner and comment follow invoked compiler brand (clynxc vs cruxc)
        hdr_src = standalone / "export_lib.cx"
        hdr_src.write_text("module export_lib;\nexport C fn add_one(x: i32): i32 { return x + 1; }\n", encoding="utf-8")
        hdr_canon = standalone / "export_canon.h"
        run_cmd(CLYNXC_EXE, "build", hdr_src, "--lib", "static", "--emit-header", hdr_canon,
                "-o", standalone / ("export_canon" + (".lib" if os.name == "nt" else ".a")), env=env)
        hdr_canon_text = hdr_canon.read_text(encoding="utf-8")
        self.assertTrue(hdr_canon_text.startswith("// Generated by clynxc --emit-header; do not edit.\n"), hdr_canon_text)
        self.assertIn("(clynxc --emit-header).", hdr_canon_text)
        hdr_legacy = standalone / "export_legacy.h"
        run_cmd(CRUXC_EXE, "build", hdr_src, "--lib", "static", "--emit-header", hdr_legacy,
                "-o", standalone / ("export_legacy" + (".lib" if os.name == "nt" else ".a")),
                env={**env, "CLYNX_NO_DEPRECATION_WARNINGS": "1"})
        hdr_legacy_text = hdr_legacy.read_text(encoding="utf-8")
        self.assertTrue(hdr_legacy_text.startswith("// Generated by cruxc --emit-header; do not edit.\n"), hdr_legacy_text)
        self.assertIn("(cruxc --emit-header).", hdr_legacy_text)

        # CLYNX_CACHE_DIR precedence over CRUX_CACHE_DIR
        app = self.tmp / "cache_env_app"
        run_cmd(CLYNX_EXE, "new", app, "--offline", env=env)
        crux_cache = self.tmp / "cache-crux"
        crux_ignored = self.tmp / "cache-crux-ignored"
        clynx_cache = self.tmp / "cache-clynx"
        run_cmd(CLYNX_EXE, "build", "--manifest-path", app / "clynx.toml", "--offline",
                env={**env, "CRUX_CACHE_DIR": str(crux_cache)})
        self.assertTrue((crux_cache / "cache").is_dir())
        run_cmd(CLYNX_EXE, "build", "--manifest-path", app / "clynx.toml", "--offline",
                env={**env, "CRUX_CACHE_DIR": str(crux_ignored), "CLYNX_CACHE_DIR": str(clynx_cache)})
        self.assertTrue((clynx_cache / "cache").is_dir())
        self.assertFalse(crux_ignored.exists())

        # CLYNX_COMPILER error message and CLYNX_VERIFY_INCREMENTAL + CLYNX_NO_INCREMENTAL
        bad_cc = run_cmd(CLYNX_EXE, "check", "--manifest-path", app / "clynx.toml", "--offline",
                         env={**env, "CLYNX_COMPILER": str(self.tmp / "missing-cc")}, expected=1)
        self.assertIn("check CLYNX_COMPILER", bad_cc.stderr)
        self.assert_no_unexplained_crux(bad_cc.stderr, label="CLYNX_COMPILER error")

        vi_err = run_cmd(CLYNXC_EXE, "build", src, "-o", standalone / "vi.exe",
                         env={**env, "CLYNX_VERIFY_INCREMENTAL": "1", "CLYNX_NO_INCREMENTAL": "1"},
                         expected=1)
        self.assertIn("clynxc: error: --verify-incremental with CLYNX_NO_INCREMENTAL", vi_err.stderr)
        self.assert_no_unexplained_crux(vi_err.stderr, label="CLYNX_VERIFY_INCREMENTAL error",
                                        allow=[r"\bCRUX_NO_INCREMENTAL\b"])

        # CLYNX_GIT / CRUX_GIT missing path and CLYNX_HOME / CRUX_HOME
        git_app = self.tmp / "git_env_app"
        run_cmd(CLYNX_EXE, "new", git_app, "--offline", env=env)
        (git_app / "clynx.toml").write_text(
            (git_app / "clynx.toml").read_text(encoding="utf-8") +
            '\n[dependencies]\ndep = { git = "https://example.invalid/repo.git", rev = "' + ("a" * 40) + '" }\n',
            encoding="utf-8",
        )
        missing_git_home = self.tmp / "git-home"
        bad_git = run_cmd(
            CLYNX_EXE, "fetch", "--manifest-path", git_app / "clynx.toml",
            env={**env, "PATH": "", "CLYNX_GIT": "relative/git", "CLYNX_HOME": str(missing_git_home)},
            expected=1,
        )
        self.assertIn("CLYNX_GIT", bad_git.stderr)
        self.assert_no_unexplained_crux(bad_git.stderr, label="CLYNX_GIT error")

    def test_daemon_and_lsp_canonical_and_legacy_aliases(self):
        # Daemon CLI under clynx
        daemon_env = {"CLYNX_DAEMON_ID": f"{self.tmp.name}-canon", "CLYNX_DAEMON": "1"}
        try:
            bad_opt = run_cmd(CLYNX_EXE, "daemon", "start", "--idle-timeout=bad", env=daemon_env, expected=1)
            self.assertIn("clynx: error:", bad_opt.stderr)
            self.assert_no_unexplained_crux(bad_opt.stderr, label="clynx daemon bad option")
            started = run_cmd(CLYNX_EXE, "daemon", "start", env=daemon_env)
            self.assert_no_unexplained_crux(started.stdout + started.stderr, label="clynx daemon start")
            status = run_cmd(CLYNX_EXE, "daemon", "status", "--format", "json", env=daemon_env)
            status_obj = json.loads(status.stdout)
            self.assertEqual(status_obj["status"], "running")
            self.assert_no_unexplained_crux(status.stdout, label="clynx daemon status json")
        finally:
            run_cmd(CLYNX_EXE, "daemon", "stop", env=daemon_env, expected=None)

        # LSP under clynx: serverInfo, clynx/stats, clynx/dumpAnalysis, clynx.* settings, and legacy crux aliases
        ws = self.tmp / "lsp_ws"
        ws.mkdir()
        main_cx = ws / "main.cx"
        main_cx.write_text("module main;\nfn main(): i32 { return 0; }\n", encoding="utf-8")

        def run_lsp(tool, init_options, stats_method, dump_method, target_settings):
            proc = subprocess.Popen(
                [str(tool), "lsp", "--stdio"],
                stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, cwd=ws,
            )
            inbox = queue.Queue()
            def reader():
                try:
                    while True:
                        length = None
                        while True:
                            line = proc.stdout.readline()
                            if not line:
                                inbox.put(None); return
                            if line == b"\r\n":
                                break
                            k, _, v = line.decode().partition(":")
                            if k.lower() == "content-length":
                                length = int(v)
                        inbox.put(json.loads(proc.stdout.read(length)))
                except Exception:
                    inbox.put(None)
            threading.Thread(target=reader, daemon=True).start()

            def send(obj):
                body = json.dumps(obj).encode()
                proc.stdin.write(f"Content-Length: {len(body)}\r\n\r\n".encode() + body)
                proc.stdin.flush()

            def wait_for(pred):
                seen = []
                while True:
                    msg = inbox.get(timeout=30)
                    self.assertIsNotNone(msg, "LSP closed unexpectedly")
                    if pred(msg):
                        for item in seen:
                            inbox.put(item)
                        return msg
                    seen.append(msg)

            try:
                send({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {
                    "processId": None, "rootUri": None, "capabilities": {},
                    "initializationOptions": init_options,
                }})
                init_resp = wait_for(lambda m: m.get("id") == 1)
                send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
                send({"jsonrpc": "2.0", "method": "textDocument/didOpen", "params": {
                    "textDocument": {"uri": main_cx.as_uri(), "languageId": "clynx", "version": 1,
                                     "text": "module main;\nfn main(): i32 { let x: i32 = true; return 0; }\n"}
                }})
                diags = wait_for(lambda m: m.get("method") == "textDocument/publishDiagnostics")
                send({"jsonrpc": "2.0", "id": 2, "method": stats_method, "params": {}})
                stats_resp = wait_for(lambda m: m.get("id") == 2)
                send({"jsonrpc": "2.0", "id": 3, "method": dump_method,
                      "params": {"textDocument": {"uri": main_cx.as_uri()}, "full": True}})
                dump_resp = wait_for(lambda m: m.get("id") == 3)
                send({"jsonrpc": "2.0", "method": "workspace/didChangeConfiguration",
                      "params": {"settings": target_settings}})
                bad_target = wait_for(lambda m: m.get("method") == "window/showMessage")
                send({"jsonrpc": "2.0", "id": 4, "method": "shutdown", "params": None})
                wait_for(lambda m: m.get("id") == 4)
                send({"jsonrpc": "2.0", "method": "exit", "params": None})
                proc.wait(timeout=15)
                stderr_text = proc.stderr.read().decode(errors="replace")
                return init_resp["result"], diags["params"], stats_resp, dump_resp, bad_target["params"], stderr_text
            finally:
                if proc.poll() is None:
                    proc.kill()
                    proc.wait()
                for stream in (proc.stdin, proc.stdout, proc.stderr):
                    if stream is not None:
                        stream.close()

        init_c, diags_c, stats_c, dump_c, msg_c, err_c = run_lsp(
            CLYNX_EXE, {"clynx": {"testing": True}}, "clynx/stats", "clynx/dumpAnalysis",
            {"clynx.target": "bogus-target"},
        )
        self.assertEqual(init_c["serverInfo"]["name"], "clynx-lsp")
        self.assertEqual(diags_c["diagnostics"][0]["source"], "clynx")
        self.assertIn("result", stats_c)
        self.assertIn("result", dump_c)
        self.assertIn("unknown Clynx target profile 'bogus-target'", msg_c["message"])
        self.assert_no_unexplained_crux(json.dumps([init_c, diags_c, stats_c, msg_c]) + err_c, label="clynx lsp")

        # Legacy Crux LSP methods & settings remain supported on clynx lsp, and crux lsp identifies as crux-lsp
        init_l, diags_l, stats_l, dump_l, msg_l, _ = run_lsp(
            CRUX_EXE, {"crux": {"testing": True}}, "crux/stats", "crux/dumpAnalysis",
            {"crux.target": "bogus-target"},
        )
        self.assertEqual(init_l["serverInfo"]["name"], "crux-lsp")
        self.assertEqual(diags_l["diagnostics"][0]["source"], "crux")
        self.assertIn("result", stats_l)
        self.assertIn("result", dump_l)
        self.assertIn("unknown Clynx target profile 'bogus-target'", msg_l["message"])

        # Bad LSP option error
        bad_lsp = run_cmd(CLYNX_EXE, "lsp", "--bogus", expected=1)
        self.assertIn("clynx lsp: unsupported option", bad_lsp.stderr)
        self.assert_no_unexplained_crux(bad_lsp.stderr, label="clynx lsp --bogus")


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0], *sys.argv[6:]], verbosity=2)
