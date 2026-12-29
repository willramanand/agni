import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
AGNI = Path(os.environ.get("AGNI_BIN", ROOT / "build-release" / ("agni.exe" if sys.platform == "win32" else "agni")))


class Fr929Seq51ParallelSurfacesTests(unittest.TestCase):
    def test_parallel_surfaces_and_o2_copy_keys_match_verified_delta(self) -> None:
        self.assertTrue(AGNI.is_file(), f"missing compiler binary: {AGNI}")
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            src = root / "src"
            src.mkdir()
            (root / "agni.toml").write_text(
                '[package]\nname = "fr929_seq51_probe"\nversion = "0.1.0"\nlanguage = "2026"\n',
                encoding="utf-8",
            )
            for i in range(16):
                lines = [f"module m{i};"]
                if i > 0:
                    lines.append(f"import m{i - 1};")
                lines.append(f"pub struct S{i}: Copy {{ pub v: i32; }}")
                body = f"m{i - 1}::f{i - 1}(x) + {i}" if i > 0 else "x + 1"
                lines.append(f"pub fn f{i}(x: i32): i32 {{ return {body}; }}")
                (src / f"m{i}.agni").write_text("\n".join(lines) + "\n", encoding="utf-8")
            (src / "main.agni").write_text(
                "module main;\nimport m15;\nfn main(): i32 { return m15::f15(1) - 122; }\n",
                encoding="utf-8",
            )

            check_timings = root / "check.json"
            r_check = subprocess.run(
                [str(AGNI), "check", "--test", "--timings", str(check_timings)],
                cwd=root,
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(r_check.returncode, 0, r_check.stderr + r_check.stdout)
            check_data = json.loads(check_timings.read_text(encoding="utf-8"))
            ms = check_data.get("milliseconds", {})
            self.assertIn("resolve_and_typecheck.surfaces", ms)
            self.assertIn("post_borrow_surfaces", ms)
            self.assertIn("post_borrow_verify", ms)

            env = os.environ.copy()
            env["AGNI_INTERNAL_CGU_KEY_DELTA"] = "verify"
            build_timings = root / "build_cold.json"
            r_build = subprocess.run(
                [str(AGNI), "build", "--release", "-j", "4", "--timings", str(build_timings)],
                cwd=root,
                env=env,
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(r_build.returncode, 0, r_build.stderr + r_build.stdout)
            build_data = json.loads(build_timings.read_text(encoding="utf-8"))
            bms = build_data.get("milliseconds", {})
            self.assertIn("artifact_validation.copy_keys", bms)
            self.assertIn("cgu_codegen.copy_keys", bms)

            # Warm O2 build should hit cache cleanly with verified CGU keys.
            r_warm = subprocess.run(
                [str(AGNI), "build", "--release", "-j", "4"],
                cwd=root,
                env=env,
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(r_warm.returncode, 0, r_warm.stderr + r_warm.stdout)
            self.assertIn("cache hit", (r_warm.stdout + r_warm.stderr).lower())

            # Running built binary returns 0 (m15::f15(1) == 1 + 1 + sum(1..15) == 122).
            exe = root / ".agni" / "bin" / "release" / "fr929_seq51_probe.exe"
            if not exe.is_file():
                exe = root / ".agni" / "bin" / "fr929_seq51_probe.exe"
            if exe.is_file():
                r_run = subprocess.run([str(exe)], cwd=root, capture_output=True, text=True, check=False)
                self.assertEqual(r_run.returncode, 0, r_run.stderr + r_run.stdout)


if __name__ == "__main__":
    unittest.main()
