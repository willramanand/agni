"""Check generated schema labels even on hosts without the pinned Clang."""

import sys
import unittest
from pathlib import Path
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import gen_arch_intrinsics as generator


def schema(text):
    lines = text.splitlines()
    start = next(i for i, line in enumerate(lines) if line.startswith("// CRUX_ARCH_ROW("))
    return lines[start:start + 6]


class ArchGeneratorTest(unittest.TestCase):
    def test_row_descriptions_match_both_tables(self):
        with (patch.object(generator, "run", return_value=generator.PINNED),
              patch.object(generator, "surface", return_value=({}, "empty")),
              patch.object(generator, "recipes", return_value={}),
              patch.object(generator, "macro_rows", return_value=[])):
            for arch in generator.ARCHES.values():
                with self.subTest(target=arch["triple"]):
                    expected = (ROOT / "src" / "codegen" / arch["out"]).read_text(encoding="utf-8")
                    actual = schema(generator.generate("clang", arch))
                    self.assertIn("Agni result, Agni params", actual[0])
                    self.assertEqual(schema(expected), actual)


if __name__ == "__main__":
    unittest.main()
