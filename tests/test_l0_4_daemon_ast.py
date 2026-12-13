"""L0.4-daemon tests: bounded C++ AST codec, daemon AST cache lifecycle, and warm baseline."""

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

    def test_warm_daemon_reparsing_baseline_timings(self):
        case_dir = WORK_DIR / f"baseline_{os.getpid()}_{time.monotonic_ns()}"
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

        (case_dir / "m1.cx").write_text(f"module m1;\n{mod_body}\n", encoding="utf-8")
        (case_dir / "m2.cx").write_text(f"module m2;\nimport m1;\n{mod_body}\n", encoding="utf-8")
        (case_dir / "main1.cx").write_text(
            "module main1;\nimport m1;\nimport m2;\n"
            "fn main(): i32 { return m1::fn_1(1, 2) + m2::fn_2(3, 4); }\n",
            encoding="utf-8",
        )
        (case_dir / "main2.cx").write_text(
            "module main2;\nimport m1;\nimport m2;\n"
            "fn main(): i32 { return m1::fn_3(5, 6); }\n",
            encoding="utf-8",
        )

        env = dict(os.environ)
        env.pop("CRUX_DAEMON", None)
        env["CLYNX_DAEMON"] = "1"
        env["CLYNX_DAEMON_ID"] = f"l04-test-{os.getpid()}-{time.monotonic_ns()}"
        env["CLYNX_DAEMON_IDLE_SECS"] = "30"
        env["CLYNX_STD_CACHE"] = str(case_dir / "std-cache")

        try:
            t1_path = case_dir / "t1.json"
            t2_path = case_dir / "t2.json"

            r1 = subprocess.run(
                [str(COMPILER_BIN), "check", str(case_dir / "main1.cx"), "--timings", str(t1_path)],
                cwd=case_dir,
                env=env,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertEqual(r1.returncode, 0, r1.stdout + r1.stderr)

            # Different root importing the same unchanged m1/m2 bypasses WarmProgramCache so
            # load_modules walks & measures module loading/prefetching cleanly.
            r2 = subprocess.run(
                [str(COMPILER_BIN), "check", str(case_dir / "main2.cx"), "--timings", str(t2_path)],
                cwd=case_dir,
                env=env,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertEqual(r2.returncode, 0, r2.stdout + r2.stderr)

            t1 = json.loads(t1_path.read_text(encoding="utf-8"))
            t2 = json.loads(t2_path.read_text(encoding="utf-8"))
            self.assertGreater(t1["counters"]["modules_checked"], 0)
            self.assertGreater(t2["counters"]["modules_checked"], 0)
            self.assertIn("load_modules.prefetch", t2["milliseconds"])

            st = subprocess.run(
                [str(COMPILER_BIN), "--daemon-status", "--format", "json"],
                cwd=case_dir,
                env=env,
                capture_output=True,
                text=True,
                timeout=30,
            )
            self.assertEqual(st.returncode, 0, st.stdout + st.stderr)
            st_json = json.loads(st.stdout)
            self.assertEqual(st_json["status"], "running")
            self.assertGreaterEqual(st_json["requests_served"], 2)
            print(
                f"DAEMON_AST_BASELINE: cold_load_ms={t1['milliseconds'].get('load_modules', 0):.4f} "
                f"warm_miss_prefetch_ms={t2['milliseconds'].get('load_modules.prefetch', 0):.4f} "
                f"cache_entries={st_json['cache_entries']}"
            )
        finally:
            subprocess.run(
                [str(COMPILER_BIN), "--daemon-stop"],
                cwd=case_dir,
                env=env,
                capture_output=True,
                text=True,
                timeout=30,
            )


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0]])
