"""Single-command behavior and rejection of retired project conventions."""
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

AGNI_EXE = Path(sys.argv[1]).resolve()
WORK_ROOT = Path(sys.argv[2]).resolve()
WORK_ROOT.mkdir(parents=True, exist_ok=True)


def run_cmd(exe, *args, cwd=None, env=None, expected=0):
    merged = {k: v for k, v in os.environ.items() if k not in {"AGNI_BUILD_DIR", "AGNI_CACHE_DIR"}}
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


class AgniMigrationTests(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="agni-", dir=str(WORK_ROOT)))

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def test_diagnostic_styles_and_explain_follow_the_invoked_driver(self):
        app = self.tmp / "limits"
        run_cmd(AGNI_EXE, "new", app, "--offline")
        source = app / "src/main.agni"
        source.write_text("module main; fn main(){var x=1;let r=&x;x=2;discard r;}")
        env = {"AGNI_COLOR":"never",
               "AGNI_DIAGNOSTIC_STYLE":"auto", "AGNI_DAEMON":"off"}
        rich = run_cmd(AGNI_EXE, "check", source, "--diagnostic-style=rich", env=env, expected=1)
        self.assertIn(f"`{AGNI_EXE.stem} explain E0202`", rich.stderr)
        self.assertIn("[rule violation]", rich.stderr)
        self.assertEqual(rich.stderr.count("shared loan taken here"), 1)
        self.assertIn("Finish using the borrowed value", rich.stderr)
        self.assertIn("E0202", run_cmd(AGNI_EXE, "explain", "E0202", env=env).stdout)
        default = run_cmd(AGNI_EXE, "check", source, env=env, expected=1)
        short = run_cmd(AGNI_EXE, "check", source, "--diagnostic-style=short",
                        env={**env, "AGNI_DIAGNOSTIC_STYLE":"plain"}, expected=1)
        self.assertEqual(default.stderr, short.stderr)
        self.assertNotIn("[rule violation]", short.stderr)
        self.assertNotIn("help:", short.stderr)
        project = ["--manifest-path", app / "agni.toml", "--offline"]
        for command in ("check", "build"):
            plain = run_cmd(AGNI_EXE, command, *project, "--diagnostic-style=plain",
                            env=env, expected=1)
            self.assertIn("error E0202: [rule violation]", plain.stderr)
            self.assertEqual(plain.stderr.count("shared loan taken here"), 1)
            self.assertIn("help: Finish using the borrowed value", plain.stderr)
            self.assertNotIn("-->", plain.stderr)
            self.assertNotIn("\x1b", plain.stderr)
        report = run_cmd(AGNI_EXE, "check", *project, "--format", "json",
                         "--diagnostic-style=plain", env=env, expected=1)
        nested = json.loads(json.loads(report.stdout)["compiler_report_json"])
        self.assertEqual(nested["schema_version"], "1.1")
        self.assertNotIn("[rule violation]", nested["diagnostics"][0]["message"])
        self.assertEqual(nested["diagnostics"][0]["notes"], [])

    def test_plain_and_rich_proof_limits(self):
        source = self.tmp / "main.agni"
        for body, code, kind, origin, step in [
            ("fn f(c:bool){var x=1;var y=2;var r=&y;if(c){r=&x;}x=3;discard r;}",
             "E0202", "analysis limit", "shared loan taken here", "End the loan on every incoming path"),
            ("ref struct View{v:&i32;} fn f(){let n=1;let v=View{v:&n};let arr:(&View)[1]=[&v];}",
             "E0902", "analysis limit", "this initializer", "top-level local"),
            ("async gen fn f():i32{yield 1;return 0;}", "E0901", "unsupported feature", "async generator syntax", "std::iter::Iterator"),
        ]:
            source.write_text("module main; " + body + " fn main(){}")
            for style in ("plain", "rich"):
                result = run_cmd(AGNI_EXE, "check", source, "--color=never", expected=1,
                                 env={"AGNI_DIAGNOSTIC_STYLE":style, "AGNI_DAEMON":"off"})
                self.assertIn(code, result.stderr)
                self.assertIn(f"[{kind}]", result.stderr)
                self.assertNotIn("[rule violation]", result.stderr)
                self.assertEqual(result.stderr.count(origin), 1)
                self.assertIn(step, result.stderr)
                self.assertEqual("-->" in result.stderr, style == "rich")
        source.write_text("module main; fn main(){let x:i32=true;}")
        unrelated = run_cmd(AGNI_EXE, "check", source, "--diagnostic-style=plain", expected=1)
        self.assertIn("E0102", unrelated.stderr)
        self.assertNotIn("[analysis limit]", unrelated.stderr)

    def test_imported_contract_and_style_isolation(self):
        folder = self.tmp / "p06"
        shutil.copytree(Path(__file__).parent / "fixtures/diagnostics_a7/p06_receiver", folder)
        args = ["check", folder / "main.agni", "--module-root", folder,
                "--cache-root", self.tmp / "cache", "--color=never"]
        env = {"AGNI_DAEMON_ID": self.tmp.name, "AGNI_DAEMON":"1", "AGNI_DIAGNOSTIC_STYLE":"auto"}
        try:
            for style in ("plain", "rich", "short", "plain"):
                cmd = [*args, "--diagnostic-style=" + style]
                text = run_cmd(AGNI_EXE, *cmd, env=env, expected=1).stderr
                direct = run_cmd(AGNI_EXE, *cmd, env={**env, "AGNI_DAEMON":"off"}, expected=1)
                self.assertEqual(text, direct.stderr)
                self.assertEqual(text.count("shared loan taken here"), 1)
                self.assertEqual("Finish using" in text, style != "short")
                self.assertIn("array_list.agni:", text)
                self.assertEqual("-->" in text, style == "rich")
            status = run_cmd(AGNI_EXE, "--daemon-status", "--format", "json", env=env)
            self.assertGreaterEqual(json.loads(status.stdout)["requests_served"], 4)
        finally:
            run_cmd(AGNI_EXE, "--daemon-stop", env=env, expected=None)

    def test_explain_examples_are_checked_as_printed(self):
        source = self.tmp / "main.agni"
        env = {"AGNI_DAEMON":"off"}
        for args, status in [((), 2), (("E9999",), 1), (("E0202", "--color=bad"), 2)]:
            proc = run_cmd(AGNI_EXE, "explain", *args, env=env, expected=status)
            self.assertIn(AGNI_EXE.stem + " explain", proc.stderr)
        for code, rule, context in [
            ("E0202", "borrow.exclusive-while-shared", "fn f(){var x=1;"),
            ("E0901", "async.async-generator", "import std::task; async fn work():i32{return 1;} async fn f(){"),
            ("E0902", "borrow.nested-binding", "ref struct View{v:&i32;} fn f(){let n=1;let v=View{v:&n};"),
        ]:
            out = run_cmd(AGNI_EXE, "explain", code, "--color=never", env=env).stdout
            rejected, accepted = out.split("rejects `",1)[1].split("` and accepts `",1)
            for statement, status in [(rejected, 1), (accepted.split("`",1)[0], 0)]:
                source.write_text("module main; " + context + statement + "} fn main(){}")
                run = run_cmd(AGNI_EXE, "check", source, "--format", "json",
                              "--diagnostics-version", "1.2", env=env, expected=status)
                diagnostics = json.loads(run.stdout)["diagnostics"]
                self.assertEqual([(d["code"], d["rule"]) for d in diagnostics],
                                 [(code, rule)] if status else [])

    def test_agni_new_build_run_test_clean_uses_agni_layout_and_agni_extension(self):
        app = self.tmp / "hello"
        run_cmd(AGNI_EXE, "new", app, "--offline")
        self.assertTrue((app / "agni.toml").is_file())
        self.assertFalse((app / "crux.toml").exists())
        self.assertTrue((app / "agni.lock").is_file())
        self.assertTrue((app / "src" / "main.agni").is_file())
        self.assertEqual((app / ".gitignore").read_text(), "/.agni/\n")

        (app / "src" / "main.agni").write_text(
            "module main;\n\nfn main(): i32 { return 7; }\n"
            'test "agni unit" { assert(2 + 2 == 4); }\n',
            encoding="utf-8",
        )
        build_proc = run_cmd(AGNI_EXE, "build", "--manifest-path", app / "agni.toml", "--offline", "--format", "json")
        report = json.loads(build_proc.stdout)
        self.assertEqual(report["status"], "success")
        exe_name = "hello" + (".exe" if os.name == "nt" else "")
        self.assertTrue((app / ".agni" / "build" / "dev" / exe_name).is_file())
        self.assertTrue((app / ".agni" / "compiler").exists())
        self.assertFalse((app / ".crux").exists())

        test_proc = run_cmd(AGNI_EXE, "test", "--manifest-path", app / "agni.toml", "--offline", "--format", "json")
        test_report = json.loads(test_proc.stdout)
        self.assertEqual(test_report["test_summary"], {"passed": 1, "failed": 0, "skipped": 0, "filtered": 0})

        run_cmd(AGNI_EXE, "clean", "--manifest-path", app / "agni.toml")
        self.assertFalse((app / ".agni").exists())

    def test_retired_manifest_never_builds_or_migrates(self):
        app = self.tmp / "old"
        app.mkdir()
        manifest = app / "crux.toml"
        source = app / "main.cx"
        manifest.write_text('[package]\nname="old"\nversion="1.0.0"\nentry="main.cx"\n')
        source.write_text("module main; fn main() {}")
        before = {p: p.read_bytes() for p in app.iterdir()}
        for arguments in [("check", "--offline"), ("check", "--manifest-path", manifest, "--offline"),
                          ("migrate", "--apply"), ("build", source)]:
            result = run_cmd(AGNI_EXE, *arguments, cwd=app, expected=None)
            self.assertNotEqual(result.returncode, 0, arguments)
            self.assertTrue(result.stderr.strip(), arguments)
            self.assertEqual(before, {p: p.read_bytes() for p in app.iterdir()})

    def test_retired_build_and_compiler_variables_are_ignored(self):
        app = self.tmp / "example"
        old = self.tmp / "old"
        new = self.tmp / "new"
        run_cmd(AGNI_EXE, "new", app, "--offline")
        env = {"CRUX_BUILD_DIR": str(old), "AGNI_COMPILER": "missing", "CRUX_COMPILER": "missing",
               "AGNI_DAEMON": "off"}
        run_cmd(AGNI_EXE, "build", "--offline", cwd=app, env=env)
        self.assertTrue((app / ".agni/build/dev").is_dir())
        self.assertFalse(old.exists())
        run_cmd(AGNI_EXE, "build", "--offline", cwd=app, env={**env, "AGNI_BUILD_DIR":str(new)})
        self.assertTrue((new / "dev").is_dir())
        self.assertFalse(old.exists())

    def assert_no_unexplained_crux(self, text, *, label="", allow=()):
        cleaned = text
        for pattern in allow:
            cleaned = re.sub(pattern, "", cleaned)
        matches = re.findall(r"\b[a-z0-9_]*crux[a-z0-9_]*\b", cleaned, flags=re.IGNORECASE)
        self.assertEqual(matches, [], f"Unexplained Crux spelling in {label}: {matches}\nTEXT:\n{text}")

    def test_canonical_cli_and_compiler_user_visible_output_has_no_crux(self):
        env = {"AGNI_DAEMON": "off", "AGNI_COLOR": "never", "AGNI_DIAGNOSTIC_STYLE": "plain"}
        help_out = run_cmd(AGNI_EXE, "--help", env=env)
        self.assertEqual(help_out.stderr, "")
        self.assert_no_unexplained_crux(help_out.stdout, label=f"agni --help")
        ver_out = run_cmd(AGNI_EXE, "--version", env=env)
        self.assertEqual(ver_out.stderr, "")
        self.assertTrue(ver_out.stdout.startswith("agni "), ver_out.stdout)
        self.assert_no_unexplained_crux(ver_out.stdout, label=f"agni --version")
        caps_out = run_cmd(AGNI_EXE, "capabilities", "--format", "json", env=env)
        caps = json.loads(caps_out.stdout)
        self.assertEqual(caps["component"], "agni")
        self.assertIn("fmt", caps["commands"])
        self.assert_no_unexplained_crux(caps_out.stdout, label=f"agni capabilities")

        fmt_help = run_cmd(AGNI_EXE, "fmt", "--help", env=env)
        self.assertIn("agni fmt [FILE|DIR|@LIST]...", fmt_help.stdout)
        self.assert_no_unexplained_crux(fmt_help.stdout, label="agni fmt --help")

        sym_usage = run_cmd(AGNI_EXE, "symbolize", env=env, expected=2)
        self.assertIn("usage: agni symbolize", sym_usage.stderr)
        self.assert_no_unexplained_crux(sym_usage.stderr, label="agni symbolize usage")

        bindc_help = run_cmd(AGNI_EXE, "bind-c", "--help", env=env)
        self.assertIn("usage: agni bind-c", bindc_help.stdout)
        self.assert_no_unexplained_crux(bindc_help.stdout, label="agni bind-c --help")

        # Compiler CLI errors, verbose output, and language diagnostics
        missing_in = run_cmd(AGNI_EXE, "check", cwd=self.tmp, env=env, expected=1)
        self.assertIn("no agni.toml", missing_in.stderr)
        self.assert_no_unexplained_crux(missing_in.stderr, label="agni missing input")

        bad_opt = run_cmd(AGNI_EXE, "check", "entry.agni", "--out", "x.json", env=env, expected=1)
        self.assertIn("agni doc FILE", bad_opt.stderr)
        self.assert_no_unexplained_crux(bad_opt.stderr, label="agni --out")

        app = self.tmp / "canon_app"
        run_cmd(AGNI_EXE, "new", app, "--offline", env=env)
        (app / "src" / "main.agni").write_text("module main;\nfn main(): i32 { return 0; }\n", encoding="utf-8")
        built = run_cmd(AGNI_EXE, "build", "--manifest-path", app / "agni.toml", "--offline", "-v", env=env)
        self.assertIn("[agni] target=", built.stderr)
        self.assertIn("[agni] running:", built.stderr)
        self.assertIn("[agni] link:", built.stderr)
        self.assert_no_unexplained_crux(built.stdout + built.stderr, label="agni build -v",
                                        allow=[r"\b" + re.escape(str(self.tmp)).replace("\\\\", r"[/\\]") + r"\S*"])
        noop = run_cmd(AGNI_EXE, "build", "--manifest-path", app / "agni.toml", "--offline", "-v", env=env)
        self.assertIn("[agni] cache hit (no-op):", noop.stderr)

        json_check = run_cmd(AGNI_EXE, "check", "--manifest-path", app / "agni.toml", "--offline", "--format", "json", env=env)
        rep = json.loads(json_check.stdout)
        self.assertEqual(rep["component"], "agni")
        self.assert_no_unexplained_crux(json_check.stdout, label="agni check json")

        bad_fuzz = run_cmd(AGNI_EXE, "build", "--manifest-path", app / "agni.toml", "--sanitize=fuzzer", expected=1, env=env)
        self.assertIn("`agni fuzz MODULE::FN`", bad_fuzz.stderr)
        self.assert_no_unexplained_crux(bad_fuzz.stderr, label="agni bad fuzz")

        # Diagnostic messages from parser, checker, source, layout
        bad_src = self.tmp / "diag.agni"
        for text in [
            "module m; fn f(): i32 { 1 } fn main() {}",
            "module m; fn f(v: &Vec<i32>) {} fn main() {}",
            "module m; fn f(x: &'a i32): i32 { return *x; } fn main() {}",
            'module m; @layout::gpu("scalar") c struct G { b: bool; } fn main() {}',
        ]:
            bad_src.write_text(text, encoding="utf-8")
            diag = run_cmd(AGNI_EXE, "check", bad_src, "--diagnostic-style=plain", env=env, expected=1)
            self.assertIn("Agni", diag.stderr)
            self.assert_no_unexplained_crux(diag.stderr, label="diagnostic: " + text)

        # Diagnostics JSON schemas use urn:agni:diagnostics:*
        root = Path(__file__).resolve().parents[1]
        for schema_name, expected_id in [
            ("diagnostics.schema.json", "urn:agni:diagnostics:1.0"),
            ("diagnostics-1.2.schema.json", "urn:agni:diagnostics:1.2"),
        ]:
            schema_text = (root / "docs" / schema_name).read_text(encoding="utf-8")
            schema_obj = json.loads(schema_text)
            self.assertEqual(schema_obj["$id"], expected_id)
            self.assertTrue(schema_obj["title"].startswith("Agni"), schema_obj["title"])
            self.assert_no_unexplained_crux(schema_obj["$id"] + " " + schema_obj["title"], label=schema_name)

    def test_standalone_cache_dir_and_env_aliases(self):
        standalone = self.tmp / "standalone"
        standalone.mkdir()
        src = standalone / "hello.agni"
        src.write_text("module hello;\nfn main(): i32 { return 5; }\n", encoding="utf-8")
        env = {"AGNI_DAEMON": "off", "AGNI_STD_CACHE": "off"}

        # Canonical agni uses .agni/compiler, .agni/build, and .hello*.agni-lock
        run_cmd(AGNI_EXE, "build", src, env=env, cwd=standalone)
        exe_name = "hello" + (".exe" if os.name == "nt" else "")
        self.assertTrue((standalone / ".agni" / "build" / exe_name).is_file())
        self.assertTrue(list((standalone / ".agni" / "compiler" / "cache").glob("*/metadata.json")))
        self.assertTrue((standalone / ".agni" / "build" / f".{exe_name}.agni-lock").is_file())
        self.assertFalse((standalone / ".crux").exists())

        # The formatter ignores the retired configuration file in both output modes.
        fmt_dir = self.tmp / "fmt_cfg"
        fmt_dir.mkdir()
        fmt_src = fmt_dir / "a.agni"
        unformatted = "module a;\nfn main() {\nlet x = 1;\n}\n"
        fmt_src.write_text(unformatted, encoding="utf-8")
        (fmt_dir / "crux-fmt.toml").write_text("indent_width = 2\n", encoding="utf-8")
        r_legacy = json.loads(run_cmd(AGNI_EXE, "fmt", fmt_src, "--check", "--format", "json", env=env, expected=1).stdout)
        self.assertEqual(r_legacy["component"], "agni")
        self.assertFalse(r_legacy["files"][0].get("config"))
        run_cmd(AGNI_EXE, "fmt", fmt_src, env=env)
        self.assertIn("\n    let x = 1;\n", fmt_src.read_text(encoding="utf-8"))

        (fmt_dir / "agni-fmt.toml").write_text("indent_width = 2\n", encoding="utf-8")
        r_canon = json.loads(run_cmd(AGNI_EXE, "fmt", fmt_src, "--check", "--format", "json", env=env, expected=1).stdout)
        self.assertEqual(Path(r_canon["files"][0]["config"]).name, "agni-fmt.toml")
        fmt_src.write_text(unformatted, encoding="utf-8")
        run_cmd(AGNI_EXE, "fmt", fmt_src, env=env)
        self.assertIn("\n  let x = 1;\n", fmt_src.read_text(encoding="utf-8"))

        # Check the public identity in generated headers.
        hdr_src = standalone / "export_lib.agni"
        hdr_src.write_text("module export_lib;\nexport C fn add_one(x: i32): i32 { return x + 1; }\n", encoding="utf-8")
        hdr_canon = standalone / "export_canon.h"
        run_cmd(AGNI_EXE, "build", hdr_src, "--lib", "static", "--emit-header", hdr_canon,
                "-o", standalone / ("export_canon" + (".lib" if os.name == "nt" else ".a")), env=env)
        hdr_canon_text = hdr_canon.read_text(encoding="utf-8")
        self.assertTrue(hdr_canon_text.startswith("// Generated by agni --emit-header; do not edit.\n"), hdr_canon_text)
        self.assertIn("(agni --emit-header).", hdr_canon_text)
        # AGNI_CACHE_DIR precedence over CRUX_CACHE_DIR
        app = self.tmp / "cache_env_app"
        run_cmd(AGNI_EXE, "new", app, "--offline", env=env)
        crux_cache = self.tmp / "cache-crux"
        crux_ignored = self.tmp / "cache-crux-ignored"
        agni_cache = self.tmp / "cache-agni"
        run_cmd(AGNI_EXE, "build", "--manifest-path", app / "agni.toml", "--offline",
                env={**env, "CRUX_CACHE_DIR": str(crux_cache)})
        self.assertFalse(crux_cache.exists())
        run_cmd(AGNI_EXE, "build", "--manifest-path", app / "agni.toml", "--offline",
                env={**env, "CRUX_CACHE_DIR": str(crux_ignored), "AGNI_CACHE_DIR": str(agni_cache)})
        self.assertTrue((agni_cache / "cache").is_dir())
        self.assertFalse(crux_ignored.exists())

        vi_err = run_cmd(AGNI_EXE, "build", src, "-o", standalone / "vi.exe",
                         env={**env, "AGNI_VERIFY_INCREMENTAL": "1", "AGNI_NO_INCREMENTAL": "1"},
                         expected=1)
        self.assertIn("agni: error: --verify-incremental with AGNI_NO_INCREMENTAL", vi_err.stderr)
        self.assert_no_unexplained_crux(vi_err.stderr, label="AGNI_VERIFY_INCREMENTAL error")

        # AGNI_GIT missing path and AGNI_HOME
        git_app = self.tmp / "git_env_app"
        run_cmd(AGNI_EXE, "new", git_app, "--offline", env=env)
        (git_app / "agni.toml").write_text(
            (git_app / "agni.toml").read_text(encoding="utf-8") +
            '\n[dependencies]\ndep = { git = "https://example.invalid/repo.git", rev = "' + ("a" * 40) + '" }\n',
            encoding="utf-8",
        )
        missing_git_home = self.tmp / "git-home"
        bad_git = run_cmd(
            AGNI_EXE, "fetch", "--manifest-path", git_app / "agni.toml",
            env={**env, "PATH": "", "AGNI_GIT": "relative/git", "AGNI_HOME": str(missing_git_home)},
            expected=1,
        )
        self.assertIn("AGNI_GIT", bad_git.stderr)
        self.assert_no_unexplained_crux(bad_git.stderr, label="AGNI_GIT error")

    def test_daemon_and_lsp_canonical(self):
        # Daemon CLI under agni
        daemon_env = {"AGNI_DAEMON_ID": f"{self.tmp.name}-canon", "AGNI_DAEMON": "1"}
        try:
            bad_opt = run_cmd(AGNI_EXE, "daemon", "start", "--idle-timeout=bad", env=daemon_env, expected=1)
            self.assertIn("agni: error:", bad_opt.stderr)
            self.assert_no_unexplained_crux(bad_opt.stderr, label="agni daemon bad option")
            started = run_cmd(AGNI_EXE, "daemon", "start", env=daemon_env)
            self.assert_no_unexplained_crux(started.stdout + started.stderr, label="agni daemon start")
            status = run_cmd(AGNI_EXE, "daemon", "status", "--format", "json", env=daemon_env)
            status_obj = json.loads(status.stdout)
            self.assertEqual(status_obj["status"], "running")
            self.assert_no_unexplained_crux(status.stdout, label="agni daemon status json")
        finally:
            run_cmd(AGNI_EXE, "daemon", "stop", env=daemon_env, expected=None)

        # LSP under agni: serverInfo, agni/stats, agni/dumpAnalysis, agni.* settings
        ws = self.tmp / "lsp_ws"
        ws.mkdir()
        main_agni = ws / "main.agni"
        main_agni.write_text("module main;\nfn main(): i32 { return 0; }\n", encoding="utf-8")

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
                    "textDocument": {"uri": main_agni.as_uri(), "languageId": "agni", "version": 1,
                                     "text": "module main;\nfn main(): i32 { let x: i32 = true; return 0; }\n"}
                }})
                diags = wait_for(lambda m: m.get("method") == "textDocument/publishDiagnostics")
                send({"jsonrpc": "2.0", "id": 2, "method": stats_method, "params": {}})
                stats_resp = wait_for(lambda m: m.get("id") == 2)
                send({"jsonrpc": "2.0", "id": 3, "method": dump_method,
                      "params": {"textDocument": {"uri": main_agni.as_uri()}, "full": True}})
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
            AGNI_EXE, {"agni": {"testing": True}}, "agni/stats", "agni/dumpAnalysis",
            {"agni.target": "bogus-target"},
        )
        self.assertEqual(init_c["serverInfo"]["name"], "agni-lsp")
        self.assertEqual(diags_c["diagnostics"][0]["source"], "agni")
        self.assertIn("result", stats_c)
        self.assertIn("result", dump_c)
        self.assertIn("unknown Agni target profile 'bogus-target'", msg_c["message"])
        self.assert_no_unexplained_crux(json.dumps([init_c, diags_c, stats_c, msg_c]) + err_c, label="agni lsp")

        # Bad LSP option error
        bad_lsp = run_cmd(AGNI_EXE, "lsp", "--bogus", expected=1)
        self.assertIn("agni lsp: unsupported option", bad_lsp.stderr)
        self.assert_no_unexplained_crux(bad_lsp.stderr, label="agni lsp --bogus")


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0], *sys.argv[3:]], verbosity=2)
