"""Exercise the rationale check on a source archive without Git or network."""

from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

SCRIPT = Path(__file__).resolve().parents[1] / "scripts" / "check_rationale.py"
REV = "a" * 40
ROW = f"| [D1088](https://github.com/willramanand/crux/blob/{REV}/docs/architecture/async.md#L150)"
NOTE = " | Keep the input loans with the operation. |\n"


class RationaleTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.write("docs/ledger.md", ROW + NOTE)
        self.write("src/main.cpp", "// Keep argument loans (D1088)\n")

    def write(self, path, text):
        out = self.root / path
        out.parent.mkdir(parents=True, exist_ok=True)
        out.write_text(text, encoding="utf8")

    def check(self, *errors):
        result = subprocess.run([sys.executable, "-I", SCRIPT, self.root],
                                capture_output=True, text=True)
        self.assertEqual(result.returncode, int(bool(errors)), result.stdout + result.stderr)
        for message in errors:
            self.assertIn(message, result.stdout)

    def test_non_decisions(self):
        self.write("stdlib/std/math/big/uint.cx", "// D5/" + "D" + "6: add back\n// D" + "8: unnormalize\n")
        self.write("docs/design.md", "D7.6 and LD-012 and a review probe LD-D" + "999\n")
        self.write("src/data.cpp", r'// D0 D011 U+D800 \u{D800} {n:D1000000}')
        self.check()

    def test_unknown_ids(self):
        missing = "D" + "123456"
        self.write("docs/reference.md", "See " + missing)
        self.write("src/main.cpp", "// D1088-" + missing)
        self.check(f"docs/reference.md:1: unresolved decision {missing}",
                   f"src/main.cpp:1: unresolved decision {missing}")

    def test_duplicate(self):
        self.write("docs/ledger.md", (ROW + NOTE) * 2)
        self.check("duplicate")

    def test_reused_numbers_have_distinct_topics(self):
        row = ROW.replace("D1088", "D700")
        layout = row.replace("async.md", "layout-control.md") + " (layout)" + NOTE
        self.write("docs/ledger.md", ROW + NOTE + layout)
        self.check("needs both interface and layout")
        interface = row.replace("async.md", "interface-syntax-revert.md") + " (interface)" + NOTE
        self.write("docs/ledger.md", ROW + NOTE + layout + interface)
        self.check()
        self.write("docs/ledger.md", ROW + NOTE + layout + interface.replace("interface-syntax-revert", "layout-control"))
        self.check("wrong interface record")

    def test_unpinned(self):
        self.write("docs/ledger.md", ROW.replace(REV, "main") + NOTE)
        self.check("pinned source line")

    def test_placeholder(self):
        self.write("docs/ledger.md", ROW + " | TODO |\n")
        self.check("missing rationale")


if __name__ == "__main__":
    unittest.main()
