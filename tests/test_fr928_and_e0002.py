import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
AGNI = Path(os.environ.get("AGNI_BIN", ROOT / "build-release" / ("agni.exe" if sys.platform == "win32" else "agni")))
sys.path.insert(0, str(ROOT / "tests"))
import borrow_shapes as shapes  # noqa: E402


class Fr928AndSeq54Tests(unittest.TestCase):
    def test_fr928_primitive_cast_followed_by_less_than_both_fmt_engines(self) -> None:
        self.assertTrue(AGNI.is_file(), f"missing compiler binary: {AGNI}")
        src = (
            "module cast_lt;\n\n"
            "fn f(a: u32, b: i32, c: bool): bool {\n"
            "    if (c && (a / 4096 % 100) as i32 < b * 2 && a as usize < 10) {\n"
            "        return true;\n"
            "    }\n"
            "    return false;\n"
            "}\n"
        )
        outputs = {}
        for engine in ("agni", "cxx"):
            env = os.environ.copy()
            env["AGNI_FMT_ENGINE"] = engine
            with tempfile.NamedTemporaryFile("w", suffix=".agni", delete=False, encoding="utf-8") as tf:
                tf.write(src)
                path = Path(tf.name)
            try:
                r_check = subprocess.run(
                    [str(AGNI), "fmt", "--check", str(path)],
                    env=env,
                    capture_output=True,
                    text=True,
                    check=False,
                )
                self.assertEqual(r_check.returncode, 0, f"engine={engine}: {r_check.stderr}")
                r_stdin = subprocess.run(
                    [str(AGNI), "fmt", "--stdin", "--stdin-filepath", "cast_lt.agni"],
                    input=src,
                    env=env,
                    capture_output=True,
                    text=True,
                    check=False,
                )
                self.assertEqual(r_stdin.returncode, 0, f"engine={engine}: {r_stdin.stderr}")
                outputs[engine] = r_stdin.stdout
            finally:
                path.unlink(missing_ok=True)
        self.assertEqual(outputs["agni"], outputs["cxx"])

    def test_seq54_w0978_warning_and_e0002_hot_spot_breakdown(self) -> None:
        self.assertTrue(AGNI.is_file(), f"missing compiler binary: {AGNI}")
        r_exp = subprocess.run([str(AGNI), "explain", "W0978"], capture_output=True, text=True, check=False)
        self.assertEqual(r_exp.returncode, 0, r_exp.stderr)
        self.assertIn("W0978", r_exp.stdout)

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            # ~91% of default 5.2M budget -> W0978 warning with related breakdown and hot spots.
            warn_file = root / "warn.agni"
            warn_file.write_text("module bw;\n" + shapes.live_borrowers(720) + "\nfn main() {}\n", encoding="utf-8")
            r_warn = subprocess.run(
                [str(AGNI), "check", str(warn_file), "--format", "json"],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(r_warn.returncode, 0, r_warn.stderr + r_warn.stdout)
            j_warn = json.loads(r_warn.stdout)
            w978 = [d for d in j_warn.get("diagnostics", []) if d.get("code") == "W0978"]
            self.assertEqual(len(w978), 1, j_warn)
            self.assertEqual(w978[0].get("severity"), "warning")
            related_w = [rel["message"] for rel in w978[0].get("related", [])]
            self.assertTrue(any("borrow-check work breakdown: liveness=" in m for m in related_w), related_w)
            self.assertTrue(any("costliest borrow-check statement #1:" in m for m in related_w), related_w)

            # Over 5.2M budget -> E0002 error preserving canonical message + breakdown note.
            over_file = root / "over.agni"
            over_file.write_text("module bo;\n" + shapes.live_borrowers(820) + "\nfn main() {}\n", encoding="utf-8")
            r_over = subprocess.run(
                [str(AGNI), "check", str(over_file), "--format", "json"],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(r_over.returncode, 1, r_over.stderr + r_over.stdout)
            j_over = json.loads(r_over.stdout)
            e0002 = [d for d in j_over.get("diagnostics", []) if d.get("code") == "E0002"]
            self.assertEqual(len(e0002), 1, j_over)
            related_e = [rel["message"] for rel in e0002[0].get("related", [])]
            self.assertTrue(any("borrow-check work breakdown: liveness=" in m for m in related_e), related_e)


if __name__ == "__main__":
    unittest.main()
