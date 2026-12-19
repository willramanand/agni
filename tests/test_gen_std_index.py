"""D1104 grouped re-exports must produce the same std-index rows as flat imports."""
from pathlib import Path
import runpy
import tempfile
import unittest


INDEX = runpy.run_path(str(Path(__file__).resolve().parents[1] / "scripts" / "gen_std_index.py"))


class StdIndexImports(unittest.TestCase):
    def render(self, body):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            path = root / "stdlib" / "facade.agni"
            path.parent.mkdir()
            path.write_text("module std::facade;\n" + body, encoding="utf-8")
            return INDEX["render"](root)

    def test_flat_imports(self):
        text = self.render("import internal::Helper;\npub import a::X;\npub import a::b::Y as Z;\n")
        self.assertIn("(2 items,", text)
        self.assertNotIn("Helper", text)
        self.assertIn("| `X` | re-export | `pub import a::X` |", text)
        self.assertIn("| `Z` | re-export | `pub import a::b::Y as Z` |", text)

    def test_wrapped_signature(self):
        params = [f"arg{i}: T" for i in range(14)]
        flat = "pub fn compare<T: Eq>(" + ", ".join(params) + "): bool {}\n"
        wrapped = ("pub fn compare<\n    T: Eq\n>(\n    " + ",\n    ".join(params) +
                   "\n): bool {}\n")
        self.assertEqual(self.render(wrapped), self.render(flat))
        self.assertEqual(self.render(flat.replace("): bool", ",): bool")), self.render(flat))
        self.assertEqual(self.render("pub fn Group.spawn (self: &Self) {}\n"),
                         self.render("pub fn Group.spawn(self: &Self) {}\n"))

    def test_inline_function_annotation(self):
        doc = "/// Compares the operands.\n@codegen::inline"
        body = "pub fn bool.eq(self: &Self, other: &Self): bool {}\n"
        before = self.render(doc + " " + body)
        self.assertIn("bool.eq", before)
        self.assertEqual(before, self.render(doc + "\n" + body))

    def test_nested_aliases_and_docs(self):
        doc = '/// Common types. Further details.\n@target::family("posix")\n'
        grouped = doc + "pub import a::{X, b::{Y as Z, d::Q,}, R as Alias};\n"
        flat = "".join(doc + "pub import a::" + item + ";\n"
                       for item in ("X", "b::Y as Z", "b::d::Q", "R as Alias"))
        self.assertEqual(self.render(grouped), self.render(flat))

    def test_multiline_and_comments(self):
        items = [f"Item{i}" for i in range(16)]
        source = ("pub import api::{ // } ;\n"
                  "    sub::{Leaf /* ignored as Other ; */ as PublicLeaf}, /*\n"
                  "pub import fake::Bogus;\n"
                  "    */\n" + "".join("    " + item + ",\n" for item in items) + "};\n")
        flat = ("pub import api::sub::Leaf as PublicLeaf;\n"
                + "".join(f"pub import api::{item};\n" for item in items))
        tail = "/// Retained separately.\npub fn after(): i32 { return 0; }\n"
        self.assertEqual(self.render(source + tail), self.render(flat + tail))

    def test_reject_incomplete_or_malformed_groups(self):
        for tail in ("{};", "{*};", "{X,,Y};", "{X} as Group;", "{X}::Y;", "{X as };", "{X", "{X}"):
            with self.subTest(tail=tail):
                with self.assertRaisesRegex(ValueError, "facade.agni:2"):
                    self.render("pub import a::" + tail + "\n")


if __name__ == "__main__":
    unittest.main()
