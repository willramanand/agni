"""L0.4-daemon tests: bounded C++ AST codec, live daemon AST reuse, invalidation, and corrupt fallback."""

import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import time
import unittest


CODEC_TEST_BIN = Path(sys.argv[1]).resolve(strict=True)
COMPILER_BIN = Path(sys.argv[2]).resolve(strict=True)
WORK_DIR = Path(sys.argv[3]).resolve()


def canonical_diag_payload(raw_stdout):
    data = json.loads(raw_stdout)
    diags = [
        (d.get("code"), d.get("severity"), Path(d["file"]).name if d.get("file") else None,
         d.get("line"), d.get("column"), d.get("message"))
        for d in data.get("diagnostics", [])
    ]
    return {"status": data.get("status"), "ok": data.get("ok"), "diagnostics": diags}


class DaemonAstCodecTests(unittest.TestCase):
    def setUp(self):
        WORK_DIR.mkdir(parents=True, exist_ok=True)

    def test_cpp_ast_codec_and_daemon_cache_selftest(self):
        res = subprocess.run(
            [str(CODEC_TEST_BIN)],
            capture_output=True,
            text=True,
            timeout=120,
        )
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        self.assertIn("AST_CODEC_SELFTEST: OK", res.stdout)

    def test_end_to_end_daemon_ast_reuse_invalidation_and_fallback(self):
        case_dir = WORK_DIR / f"e2e_{os.getpid()}_{time.monotonic_ns()}"
        if case_dir.exists():
            shutil.rmtree(case_dir, ignore_errors=True)
        case_dir.mkdir(parents=True, exist_ok=True)
        self.addCleanup(lambda: shutil.rmtree(case_dir, ignore_errors=True))

        body_lines = []
        for idx in range(1, 101):
            body_lines.append(f"pub struct S_{idx} {{ pub x: i32; pub y: i32; }}")
            body_lines.append(
                f"pub fn fn_{idx}(a: i32, b: i32): i32 {{ "
                f"if (a > b) {{ return a + {idx}; }} return b - {idx}; }}"
            )
        mod_body = "\n".join(body_lines)

        (case_dir / "m1.agni").write_text(
            f"module m1;\n"
            f"pub enum Tag {{ Alpha, Beta {{ v: i32 }} }}\n"
            f"pub interface Eval {{ fn eval(self: &Self): i32 {{ return 7; }} }}\n"
            f"pub struct OwnBox<linear T> {{ pub value: T; }}\n"
            f"OwnBox<T> impl not Copy;\n"
            f"{mod_body}\n",
            encoding="utf-8",
        )
        (case_dir / "m2.agni").write_text(
            f"module m2;\nimport m1;\n{mod_body}\n",
            encoding="utf-8",
        )
        (case_dir / "main1.agni").write_text(
            "module main1;\nimport m1;\nimport m2;\n"
            "fn main(): i32 { return m1::fn_1(1, 2) + m2::fn_2(3, 4); }\n",
            encoding="utf-8",
        )
        (case_dir / "main2.agni").write_text(
            "module main2;\nimport m1;\nimport m2;\n"
            "fn main(): i32 { let b = m1::OwnBox<i32> { value: 1 }; "
            "return m1::fn_3(5, 6) + m2::fn_4(7, 8) + b.value; }\n",
            encoding="utf-8",
        )
        (case_dir / "main3.agni").write_text(
            "module main3;\nimport m1;\nimport m2;\n"
            "fn main(): i32 { return m1::fn_5(9, 10); }\n",
            encoding="utf-8",
        )
        (case_dir / "main4.agni").write_text(
            "module main4;\nimport m1;\nimport m2;\n"
            "fn main(): i32 { return m1::fn_6(11, 12); }\n",
            encoding="utf-8",
        )
        (case_dir / "main5.agni").write_text(
            "module main5;\nimport m1;\nimport m2;\n"
            "fn main(): i32 { return m1::fn_7(13, 14); }\n",
            encoding="utf-8",
        )

        base_env = dict(os.environ)
        base_env.pop("CRUX_DAEMON", None)
        base_env["AGNI_DAEMON"] = "1"
        base_env["AGNI_DAEMON_ID"] = f"l04-e2e-{os.getpid()}-{time.monotonic_ns()}"
        base_env["AGNI_DAEMON_IDLE_SECS"] = "30"
        base_env["AGNI_STD_CACHE"] = str(case_dir / "std-cache")
        base_env["AGNI_DAEMON_AST_TRACE"] = "1"

        cold_env = dict(base_env, AGNI_DAEMON="off")
        cold_env.pop("AGNI_DAEMON_AST_TRACE", None)

        def run_cli(*args, env=base_env):
            return subprocess.run(
                [str(COMPILER_BIN), *args],
                cwd=case_dir,
                env=env,
                capture_output=True,
                text=True,
                timeout=120,
            )

        try:
            # 1. Cold daemon request warms AST cache for imported modules m1 & m2.
            t1_path = case_dir / "t1.json"
            r1 = run_cli("check", str(case_dir / "main1.agni"), "--format", "json",
                         "--timings", str(t1_path))
            self.assertEqual(r1.returncode, 0, r1.stdout + r1.stderr)
            self.assertIn("daemon-ast store path=", r1.stderr)
            self.assertIn("m1.agni", r1.stderr)
            self.assertIn("m2.agni", r1.stderr)

            # 2. Unchanged warm request with different root misses WarmProgramCache and hits
            # decoded AST cache for both m1 and m2 in PrefetchPool.
            t2_path = case_dir / "t2.json"
            r2 = run_cli("check", str(case_dir / "main2.agni"), "--format", "json",
                         "--timings", str(t2_path))
            self.assertEqual(r2.returncode, 0, r2.stdout + r2.stderr)
            t2 = json.loads(t2_path.read_text(encoding="utf-8"))
            self.assertEqual(t2["counters"]["daemon_program_hit"], 0)
            self.assertIn("daemon-ast hit path=", r2.stderr)
            self.assertIn("m1.agni reuse_count=", r2.stderr)
            self.assertIn("m2.agni reuse_count=", r2.stderr)

            cold_r2 = run_cli("check", str(case_dir / "main2.agni"), "--format", "json", env=cold_env)
            self.assertEqual(cold_r2.returncode, r2.returncode)
            self.assertEqual(canonical_diag_payload(r2.stdout), canonical_diag_payload(cold_r2.stdout))

            # 3. Serial open() path (-j 1) also hits decoded AST cache cleanly.
            r3 = run_cli("check", "-j", "1", str(case_dir / "main3.agni"), "--format", "json")
            self.assertEqual(r3.returncode, 0, r3.stdout + r3.stderr)
            self.assertIn("daemon-ast hit path=", r3.stderr)
            self.assertIn("m1.agni reuse_count=", r3.stderr)

            # 4. Truncated & corrupted cached AST blobs fall back safely to fresh parse.
            trunc_env = dict(base_env, AGNI_DAEMON_AST_FAULT="truncate")
            r4 = run_cli("check", str(case_dir / "main4.agni"), "--format", "json", env=trunc_env)
            self.assertEqual(r4.returncode, 0, r4.stdout + r4.stderr)
            self.assertIn("daemon-ast corrupt-fallback path=", r4.stderr)
            self.assertNotIn("daemon-ast hit path=", r4.stderr)

            corrupt_env = dict(base_env, AGNI_DAEMON_AST_FAULT="corrupt")
            r5 = run_cli("check", "-j", "1", str(case_dir / "main5.agni"), "--format", "json",
                         env=corrupt_env)
            self.assertEqual(r5.returncode, 0, r5.stdout + r5.stderr)
            self.assertIn("daemon-ast corrupt-fallback path=", r5.stderr)
            self.assertNotIn("daemon-ast hit path=", r5.stderr)

            # 5. Editing m2.agni invalidates its cached AST and re-parses cleanly.
            (case_dir / "m2.agni").write_text(
                f"module m2;\nimport m1;\npub fn fn_added(x: i32): i32 {{ return x + 99; }}\n"
                f"{mod_body}\n",
                encoding="utf-8",
            )
            (case_dir / "main6.agni").write_text(
                "module main6;\nimport m1;\nimport m2;\n"
                "fn main(): i32 { return m1::fn_1(1, 2) + m2::fn_added(3); }\n",
                encoding="utf-8",
            )
            r6 = run_cli("check", str(case_dir / "main6.agni"), "--format", "json")
            self.assertEqual(r6.returncode, 0, r6.stdout + r6.stderr)
            self.assertIn("daemon-ast miss path=", r6.stderr)
            self.assertIn("m2.agni", r6.stderr)
            self.assertIn("daemon-ast store path=", r6.stderr)
            self.assertIn("m1.agni reuse_count=", r6.stderr)

            # 6. Edit causing a parse error in m1 invalidates cache & matches cold diagnostics.
            (case_dir / "m1.agni").write_text("module m1;\npub fn broken( { }\n", encoding="utf-8")
            (case_dir / "main7.agni").write_text(
                "module main7;\nimport m1;\nfn main(): i32 { return 0; }\n",
                encoding="utf-8",
            )
            r7 = run_cli("check", str(case_dir / "main7.agni"), "--format", "json")
            cold_r7 = run_cli("check", str(case_dir / "main7.agni"), "--format", "json", env=cold_env)
            self.assertNotEqual(r7.returncode, 0)
            self.assertEqual(r7.returncode, cold_r7.returncode)
            self.assertEqual(canonical_diag_payload(r7.stdout), canonical_diag_payload(cold_r7.stdout))

            t1 = json.loads(t1_path.read_text(encoding="utf-8"))
            print(
                f"DAEMON_AST_E2E: cold_load_ms={t1['milliseconds'].get('load_modules', 0):.4f} "
                f"warm_ast_load_ms={t2['milliseconds'].get('load_modules', 0):.4f} "
                f"warm_ast_prefetch_ms={t2['milliseconds'].get('load_modules.prefetch', 0):.4f}"
            )
        finally:
            run_cli("--daemon-stop")


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0]])
