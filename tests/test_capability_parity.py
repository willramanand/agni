"""Exercise capture, replay and failure controls with a real compiler."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


class ParityTests(unittest.TestCase):
    def test_replay(self):
        script = Path(__file__).with_name("capability_parity.py")
        with tempfile.TemporaryDirectory() as work:
            path = Path(work) / "baseline.json"

            def run(mode, expected):
                result = subprocess.run([sys.executable, "-I", script, COMPILER, "--focused",
                                         mode, path], capture_output=True, text=True, timeout=180)
                self.assertEqual(result.returncode, expected, result.stdout + result.stderr)
                return result.stdout + result.stderr

            run("--capture", 0)
            self.assertIn("refusing to overwrite", run("--capture", 2))
            self.assertIn("0 differences", run("--compare", 0))
            data = json.loads(path.read_bytes())
            reports = data["reports"]
            # Exercise a changed rejection, a changed acceptance, an explanation
            # change with the same code and loss of an entire result.
            reports["p06-24"], reports["p06-24-late"] = reports["p06-24-late"], reports["p06-24"]
            reports["conditional-fail"]["report"]["diagnostics"][0]["message"] = "different"
            del reports["closure"]
            path.write_text(json.dumps(data), encoding="utf-8")
            result = run("--compare", 1)
            self.assertIn("4 differences", result)
            for name in ("p06-24", "p06-24-late", "conditional-fail", "closure"):
                self.assertIn(name + ":", result)
            data["inputs"]["p06-24"] = "0" * 64
            path.write_text(json.dumps(data), encoding="utf-8")
            self.assertIn("corpus differ", run("--compare", 2))


if __name__ == "__main__":
    COMPILER = Path(sys.argv.pop(1)).resolve(strict=True)
    unittest.main()
