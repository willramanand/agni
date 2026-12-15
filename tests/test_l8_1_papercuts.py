"""L8.1 Part 1 tests: check --target T --test, check --lint / lint on tests/, fmt long lines, lockfile LF."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


class L81PapercutsTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="l8_1-")
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)
        self.env = dict(
            os.environ,
            AGNI_DAEMON="off",
            AGNI_STD_CACHE=str(self.root / "std-cache"),
            CRUX_INTERNAL_SINK_CHECK="",
            CRUX_INTERNAL_BORROW_SMALL="",
        )
        self.env.pop("CRUX_DAEMON", None)

    def _run(self, args, cwd):
        return subprocess.run(
            [str(AGNI), *args],
            cwd=cwd,
            env=self.env,
            capture_output=True,
            text=True,
            timeout=120,
        )

    def _fmt(self, text, cfg_path=None, engine=None):
        args = ["fmt", "--stdin", "--stdin-filepath", str(self.root / "fmt_probe.agni")]
        if cfg_path is not None:
            args.extend(["--config", str(cfg_path)])
        fmt_env = dict(self.env)
        if engine:
            fmt_env["AGNI_FMT_ENGINE"] = engine
        else:
            fmt_env.pop("AGNI_FMT_ENGINE", None)
        return subprocess.run(
            [str(AGNI), *args],
            cwd=self.root,
            env=fmt_env,
            input=text.encode("utf-8"),
            capture_output=True,
            timeout=60,
        )

    def test_check_target_test_checks_test_programs(self):
        pkg = self.root / "target_test_pkg"
        (pkg / "src").mkdir(parents=True)
        (pkg / "tests").mkdir(parents=True)
        manifest = pkg / "agni.toml"
        manifest.write_text(
            '[package]\nname = "target_test_pkg"\nversion = "0.1.0"\nentry = "src/lib.agni"\n',
            encoding="utf-8",
        )
        (pkg / "src" / "lib.agni").write_text(
            "module lib;\npub fn answer(): i32 { return 42; }\nfn main(): void {}\n",
            encoding="utf-8",
        )
        # Linux-only broken test: passes host-independent `check`, fails `--target linux-amd64 --test`.
        (pkg / "tests" / "linux_only.agni").write_text(
            'module linux_only;\nimport target_test_pkg;\n'
            '@target::os("linux") fn broken_on_linux(): i32 { return "bad"; }\n'
            'fn main(): i32 { return target_test_pkg::answer(); }\n',
            encoding="utf-8",
        )

        # Plain check without --test ignores tests/*.agni.
        plain_chk = self._run(
            ["check", "--manifest-path", str(manifest), "--target", "linux-x64"], pkg
        )
        self.assertEqual(plain_chk.returncode, 0, plain_chk.stdout + plain_chk.stderr)

        # Cross-target check with --test catches the linux-gated error.
        linux_chk = self._run(
            [
                "check",
                "--manifest-path",
                str(manifest),
                "--target",
                "linux-x64",
                "--test",
                "--format",
                "json",
            ],
            pkg,
        )
        self.assertNotEqual(linux_chk.returncode, 0, linux_chk.stdout + linux_chk.stderr)
        linux_report = json.loads(linux_chk.stdout)
        self.assertTrue(linux_report["tests"])
        self.assertTrue(any("linux_only.agni" in t["path"] and t["exit_code"] != 0 for t in linux_report["tests"]))

        # Windows target skips @target::os("linux") test body cleanly.
        win_chk = self._run(
            ["check", "--manifest-path", str(manifest), "--target", "windows-x64", "--test"],
            pkg,
        )
        self.assertEqual(win_chk.returncode, 0, win_chk.stdout + win_chk.stderr)

        # Always-active broken test fails even on host target.
        (pkg / "tests" / "bad_host.agni").write_text(
            'module bad_host;\nimport target_test_pkg;\n'
            'fn main(): i32 { return "not_an_i32"; }\n',
            encoding="utf-8",
        )
        host_fail = self._run(
            ["check", "--manifest-path", str(manifest), "--target", "windows-x64", "--test"],
            pkg,
        )
        self.assertNotEqual(host_fail.returncode, 0, host_fail.stdout + host_fail.stderr)
        self.assertIn("E0102", host_fail.stdout + host_fail.stderr)

        # Fix tests -> both targets pass `--test`.
        (pkg / "tests" / "linux_only.agni").write_text(
            "module linux_only;\nimport target_test_pkg;\nfn main(): i32 { return target_test_pkg::answer(); }\n",
            encoding="utf-8",
        )
        (pkg / "tests" / "bad_host.agni").write_text(
            "module bad_host;\nimport target_test_pkg;\nfn main(): i32 { return target_test_pkg::answer(); }\n",
            encoding="utf-8",
        )
        for tgt in ("windows-x64", "linux-x64"):
            ok = self._run(["check", "--manifest-path", str(manifest), "--target", tgt, "--test"], pkg)
            self.assertEqual(ok.returncode, 0, ok.stdout + ok.stderr)

    def test_check_lint_and_lint_command_cover_tests_dir(self):
        pkg = self.root / "lint_pkg"
        (pkg / "src").mkdir(parents=True)
        (pkg / "tests").mkdir(parents=True)
        manifest = pkg / "agni.toml"
        manifest.write_text(
            '[package]\nname = "lint_pkg"\nversion = "0.1.0"\nentry = "src/lib.agni"\n',
            encoding="utf-8",
        )
        (pkg / "src" / "lib.agni").write_text(
            "module lib;\npub fn clean(): i32 { return 7; }\nfn main(): void {}\n",
            encoding="utf-8",
        )
        # Counting C-style for-loop triggers lint W0920 inside tests/*.agni.
        (pkg / "tests" / "lint_issue.agni").write_text(
            "module lint_issue;\nimport lint_pkg;\n"
            "fn main(): i32 {\n"
            "    var total: i32 = 0;\n"
            "    for (var i: i32 = 0; i < 3; i += 1) {\n"
            "        total += i;\n"
            "    }\n"
            "    return lint_pkg::clean() + total - total;\n"
            "}\n",
            encoding="utf-8",
        )

        chk_lint = self._run(
            ["check", "--manifest-path", str(manifest), "--lint", "--format", "json"], pkg
        )
        self.assertEqual(chk_lint.returncode, 0, chk_lint.stdout + chk_lint.stderr)
        data = json.loads(chk_lint.stdout)
        self.assertTrue(
            any("lint_issue.agni" in t["path"] and "W0920" in t["compiler_report_json"] for t in data["tests"]),
            data,
        )

        # `agni lint --deny-warnings` surfaces test violations and fails nonzero.
        cmd_lint_deny = self._run(
            ["lint", "--manifest-path", str(manifest), "--deny-warnings"], pkg
        )
        self.assertNotEqual(cmd_lint_deny.returncode, 0, cmd_lint_deny.stdout + cmd_lint_deny.stderr)
        self.assertIn("lint_issue.agni", cmd_lint_deny.stdout + cmd_lint_deny.stderr)

        chk_deny = self._run(
            ["check", "--manifest-path", str(manifest), "--lint", "--deny-warnings"], pkg
        )
        self.assertNotEqual(chk_deny.returncode, 0, chk_deny.stdout + chk_deny.stderr)

    def test_formatter_long_lines_wrap_and_stay_idempotent(self):
        samples = [
            # Long signature suffix pushing line > 100 columns.
            "module m;\npub fn TarReader.from_bytes_with(bytes: Slice<u8>, limits: ArchiveLimits): TarReader<SliceReader> fails ArchiveError { return err(ArchiveError.unexpected); }\n",
            # Long multi-parameter generic declaration.
            "module m;\nstruct LongGenericStruct<AlphaTypeParam, BetaTypeParam, GammaTypeParam, DeltaTypeParam, EpsilonTypeParam> { x: i32; }\n",
            # Long `if` logical condition chain (> 100 columns).
            "module m;\nfn f(a: i32, b: i32): bool { if (a == 1 && b == 2 && a + b > 10 && a * b < 1000 && a != b && b != 0 && a + 100 > b + 200 && a + b > 0) { return true; } return false; }\n",
            # Long `return` `&&` chain.
            "module m;\nfn eq(self: &Self, other: &Self): bool { return self.max_entries == other.max_entries && self.max_entry_bytes == other.max_entry_bytes && self.max_total_bytes == other.max_total_bytes && self.max_ratio == other.max_ratio; }\n",
            # Nested call + trailing args + comments across width boundary.
            "module m;\nfn outer(alpha: i32, beta: i32): i32 { let r = long_helper_fn(inner_compute_value(alpha, beta, 123456), second_very_long_argument_here, third_arg /* keep */); return r; }\n",
        ]
        for idx, src in enumerate(samples):
            with self.subTest(sample=idx):
                p1 = self._fmt(src, engine="cxx")
                self.assertEqual(p1.returncode, 0, p1.stderr.decode("utf-8", "replace"))
                p2 = self._fmt(p1.stdout.decode("utf-8"), engine="cxx")
                self.assertEqual(p2.returncode, 0, p2.stderr.decode("utf-8", "replace"))
                self.assertEqual(p1.stdout, p2.stdout, "second format drifted")
                p_cx = self._fmt(src)
                self.assertEqual(p_cx.returncode, 0, p_cx.stderr.decode("utf-8", "replace"))
                self.assertEqual(p_cx.stdout, p1.stdout, f"fmt-cx drifted from cxx on sample {idx}")
                p_cx2 = self._fmt(p_cx.stdout.decode("utf-8"))
                self.assertEqual(p_cx2.stdout, p_cx.stdout, f"fmt-cx second format drifted on sample {idx}")
                lines = p1.stdout.decode("utf-8").splitlines()
                max_len = max((len(l) for l in lines), default=0)
                self.assertLessEqual(max_len, 100, f"sample {idx} exceeded 100 cols ({max_len}):\n{p1.stdout.decode()}")

        # Sweep line_width=50/60 across wrap/commas combinations for strict idempotence and engine parity.
        cfg = self.root / "fmt.toml"
        for width in (50, 60):
            for wrap in ("width", "preserve", "always"):
                for commas in ("preserve", "multiline"):
                    cfg.write_text(f'line_width={width}\nwrap="{wrap}"\ntrailing_commas="{commas}"\n', encoding="utf-8")
                    for idx, src in enumerate(samples):
                        p1 = self._fmt(src, cfg, engine="cxx")
                        self.assertEqual(p1.returncode, 0, p1.stderr.decode("utf-8", "replace"))
                        p2 = self._fmt(p1.stdout.decode("utf-8"), cfg, engine="cxx")
                        self.assertEqual(p1.stdout, p2.stdout, (width, wrap, commas, idx))
                        pcx = self._fmt(src, cfg)
                        self.assertEqual(pcx.returncode, 0, pcx.stderr.decode("utf-8", "replace"))
                        self.assertEqual(pcx.stdout, p1.stdout, ("parity", width, wrap, commas, idx))

    def test_lockfile_line_endings_are_canonical_lf_and_idempotent(self):
        # Package with a local path dependency so agni.lock has full package rows.
        dep = self.root / "dep_pkg"
        res_new_dep = self._run(["new", str(dep), "--lib"], self.root)
        self.assertEqual(res_new_dep.returncode, 0, res_new_dep.stdout + res_new_dep.stderr)

        app = self.root / "app_pkg"
        res_new_app = self._run(["new", str(app)], self.root)
        self.assertEqual(res_new_app.returncode, 0, res_new_app.stdout + res_new_app.stderr)

        add_res = self._run(["add", "dep", "--path", str(dep)], app)
        self.assertEqual(add_res.returncode, 0, add_res.stdout + add_res.stderr)

        lock = app / "agni.lock"
        self.assertTrue(lock.exists())
        initial_bytes = lock.read_bytes()
        self.assertIn(b"\n", initial_bytes)
        self.assertNotIn(b"\r", initial_bytes)

        # Repeated fetch / update must keep exact byte-for-byte LF output.
        for cmd in (["fetch", "--offline"], ["update", "--offline"], ["fetch", "--offline"]):
            r = self._run(cmd, app)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertEqual(lock.read_bytes(), initial_bytes)
            self.assertNotIn(b"\r", lock.read_bytes())

        # Poison agni.lock with CRLF -> `agni fetch` normalizes back to canonical LF cleanly.
        crlf_bytes = initial_bytes.replace(b"\n", b"\r\n")
        self.assertIn(b"\r\n", crlf_bytes)
        lock.write_bytes(crlf_bytes)
        fix_fetch = self._run(["fetch", "--offline"], app)
        self.assertEqual(fix_fetch.returncode, 0, fix_fetch.stdout + fix_fetch.stderr)
        self.assertEqual(lock.read_bytes(), initial_bytes)
        self.assertNotIn(b"\r", lock.read_bytes())

    def test_slice_eq_generic_inference(self):
        agnic = AGNI.with_name("agnic.exe" if os.name == "nt" else "agnic")
        src = self.root / "slice_eq_infer.agni"
        src.write_text(
            """module main;
import std::collection::ArrayList;
import std::slice;

fn main(): i32 {
    let arr: u8[2] = [97, 98];
    var mut_arr: i32[3] = [1, 2, 3];
    let rhs_i32: i32[3] = [1, 2, 3];
    var xs = ArrayList<u8>.new();
    xs.push(97);
    xs.push(98);

    if (!slice::eq("ab".bytes(), b"ab")) { return 1; }
    if (!slice::eq(xs.as_slice(), b"ab")) { return 2; }
    if (!slice::eq(&arr, b"ab")) { return 3; }
    if (!slice::eq("ab".bytes(), &arr)) { return 4; }
    if (!slice::eq(&mut_arr[..], &rhs_i32[..])) { return 5; }
    if (!slice::eq(&mut_arr, &rhs_i32)) { return 6; }
    if (!slice::starts_with(&rhs_i32[..], &rhs_i32[0..2])) { return 7; }
    if (!slice::ends_with(&rhs_i32[..], &rhs_i32[1..3])) { return 8; }
    return 0;
}
""",
            encoding="utf-8",
        )
        res = subprocess.run(
            [str(agnic), "run", str(src)],
            cwd=self.root,
            env=self.env,
            capture_output=True,
            text=True,
            timeout=120,
        )
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)

    def test_u8_ascii_import_rule(self):
        agnic = AGNI.with_name("agnic.exe" if os.name == "nt" else "agnic")
        for idx, imp in enumerate(("std::string::ascii", "std::string", "std::string::StringView")):
            src = self.root / f"u8_ascii_ok_{idx}.agni"
            src.write_text(
                f"""module main;
import {imp};

fn main(): i32 {{
    let d: u8 = b'7';
    if (!d.is_ascii_digit() || d.is_ascii_alphabetic()) {{ return 1; }}
    if (!b'f'.is_ascii_hexdigit() || !b' '.is_ascii_whitespace()) {{ return 2; }}
    if (!b'Q'.is_ascii_alphanumeric()) {{ return 3; }}
    if (b'A'.to_ascii_lowercase() != b'a' || b'z'.to_ascii_uppercase() != b'Z') {{ return 4; }}
    return 0;
}}
""",
                encoding="utf-8",
            )
            res = subprocess.run(
                [str(agnic), "run", str(src)],
                cwd=self.root,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertEqual(res.returncode, 0, (imp, res.stdout + res.stderr))

        no_imp = self.root / "u8_ascii_missing_import.agni"
        no_imp.write_text(
            "module main;\nfn main(): i32 { return if (b'7'.is_ascii_digit()) { 0 } else { 1 }; }\n",
            encoding="utf-8",
        )
        chk = subprocess.run(
            [str(agnic), "check", str(no_imp), "--format", "json"],
            cwd=self.root,
            env=self.env,
            capture_output=True,
            text=True,
            timeout=120,
        )
        self.assertNotEqual(chk.returncode, 0)
        self.assertIn("E0102", chk.stdout + chk.stderr)


if __name__ == "__main__":
    AGNI = Path(sys.argv.pop(1)).resolve(strict=True)
    unittest.main()
