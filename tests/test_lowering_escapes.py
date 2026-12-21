"""Exercise lowering escape discovery and budgets without a compiler build."""

import contextlib
import io
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
import check_lowering_escapes as guard  # noqa: E402


class LoweringEscapesTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)

    def write(self, name, text):
        path = self.root / name
        path.parent.mkdir(exist_ok=True, parents=True)
        path.write_text(text, encoding="utf-8")
        return path

    def check(self, *errors, report=False):
        argv = ["check_lowering_escapes", str(self.root)]
        if report:
            argv.append("--report")
        out, err = io.StringIO(), io.StringIO()
        with patch.object(sys, "argv", argv), contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            status = guard.main()
        self.assertEqual(status, int(bool(errors)), out.getvalue() + err.getvalue())
        for message in errors:
            self.assertIn(message, err.getvalue())
        return out.getvalue()

    def test_both_suffixes_at_every_depth(self):
        for prefix in ("", "nested/deeper/"):
            for suffix in (".cc", ".cpp"):
                name = prefix + "probe" + suffix
                with self.subTest(name=name):
                    self.write(name, "// Addr::assume(ptr);\nValue{};")
                    self.assertIn(name + ": assume 0", self.check())
                    path = self.write(name, "Addr::assume(ptr);")
                    self.check(name + ": escapes")
                    self.assertIn(name + ": assume 1", self.check(report=True))
                    path.unlink()

    def test_shared_ir_never_inherits_lowering_budgets_or_exemptions(self):
        self.root /= "src/lowering"
        self.write("Abi.cpp", "Addr::assume(ptr);")
        self.write("nested/probe.cpp", "Addr::assume(ptr);")
        self.write("../ir/foo.cc", "Addr::assume(ptr);")
        self.write("../ir/Abi.cpp", "Addr::assume(ptr);")
        self.write("../ir/nested/Builder.cpp", "fn.line(text);")
        self.write("../ir/TextSink.cpp", "code << text;")
        self.write("../ir/Builder.cpp", "fn.line(text);")
        self.write("ir/Builder.cpp", "fn.line(text);")
        self.write("ir/TextSink.cpp", "code << text;")
        self.check("nested/probe.cpp: escapes", "ir/foo.cc: escapes", "ir/Abi.cpp: escapes",
                   "ir/nested/Builder.cpp: escapes", "ir/Builder.cpp: escapes", "ir/TextSink.cpp: escapes")
        self.assertIn("ir/foo.cc: assume 1", self.check(report=True))

    def test_each_compiler_directory_requires_implementations(self):
        self.root /= "src/lowering"
        path = self.write("Types.cpp", "int i;")
        self.check("no shared IR implementations")
        self.write("../ir/TypeShape.cpp", "int j;")
        self.check()
        path.unlink()
        self.check("no lowering implementations")

    def test_exact_budgets_across_renames(self):
        for name, limit in (("Abi", 1), ("Async", 2), ("Expressions", 2), ("References", 1), ("DropHelpers", 1)):
            for suffix in (".cpp", ".cc"):
                with self.subTest(name=name, suffix=suffix):
                    path = self.write(name + suffix, "Addr::assume(ptr);\n" * limit)
                    self.assertIn(f"{path.name}: assume {limit}", self.check())
                    path.write_text("Addr::assume(ptr);\n" * (limit + 1), encoding="utf-8")
                    self.check(f"{path.name}: assume {limit + 1} exceeds the maximum {limit}")
                    path.unlink()

    def test_old_module_and_nested_helpers_cannot_borrow_drop_budget(self):
        self.write("DropHelpers.cpp", "Addr::assume(ptr);")
        self.write("module.cc", "Addr::assume(ptr);")
        self.write("nested/DropHelpers.cc", "Addr::assume(ptr);")
        self.check("module.cc: escapes", "nested/DropHelpers.cc: escapes")

    def test_other_escape_kinds_stay_at_zero(self):
        self.write("Abi.cpp", "fn.constant\n(x); fn.line (text); Value{t, v};")
        self.check(*(f"Abi.cpp: {kind} 1 exceeds the maximum 0" for kind in ("constant", "raw", "value")))
        self.write("nested/extra.cc", "Addr::\n  assume (ptr);")
        self.check("nested/extra.cc: escapes")

    def test_old_and_new_spellings_share_one_allowance(self):
        self.write("Abi.cpp", "Addr::assume(p); Addr::Assume(q);")
        self.write("Types.cpp", "fn.Constant(v); sink->constant(v); other.Line(t); "
                   "fn.FrameFlag(r); sink->instruction(t);")
        self.check("Abi.cpp: assume 2 exceeds the maximum 1", "Types.cpp: constant 2 exceeds",
                   "Types.cpp: raw 3 exceeds")

    def test_raw_stream_member_renames_do_not_bypass_the_budget(self):
        for stream in ("code", "globals", "declarations"):
            with self.subTest(stream=stream):
                self.write("Types.cpp", f"{stream} << text; sink.{stream}_ << text;")
                self.check("Types.cpp: raw 2 exceeds the maximum 0")

    def test_comments_and_literals_do_not_hide_or_invent_escapes(self):
        self.write("FunctionState.cpp", 'auto url = "https://example"; Addr::assume(ptr);\n'
                   'return/* comment */Addr::assume(ptr);\n'
                   'auto marker = R"(Addr::assume(ptr);)"; // fn.line(x);\n'
                   'emit({type, "%name"});\n')
        self.check("FunctionState.cpp: assume 2 exceeds", "FunctionState.cpp: value 1 exceeds")
        self.assertIn("constant 0, raw 0", self.check(report=True))

    def test_budgets_and_exemptions_do_not_follow_basenames(self):
        self.write("Builder.cpp", "fn.line(text);")
        self.write("TextSink.cpp", "code << text;")
        self.write("nested/Abi.cpp", "Addr::assume(ptr);")
        self.write("other/Abi.cpp", "Addr::assume(ptr);")
        self.write("nested/Builder.cpp", "fn.line(text);")
        self.write("nested/TextSink.cpp", "code << text;")
        self.write("Abi.cpp.cc", "Addr::assume(ptr);")
        self.check("Builder.cpp: escapes", "TextSink.cpp: escapes",
                   "nested/Abi.cpp: escapes", "other/Abi.cpp: escapes", "nested/Builder.cpp: escapes",
                   "nested/TextSink.cpp: escapes", "Abi.cpp.cc: escapes")
        self.assertEqual(len(self.check(report=True).splitlines()), 8)

    def test_suffix_aliases_cannot_duplicate_an_allowance(self):
        for stem in ("Abi", "DropHelpers", "Builder", "TextSink"):
            with self.subTest(stem=stem):
                paths = [self.write(stem + suffix, "Addr::assume(ptr);") for suffix in (".cc", ".cpp")]
                self.check(f"{stem}.cc", f"{stem}.cpp", "duplicate")
                for path in paths:
                    path.unlink()

    def test_exemptions_require_exact_ir_paths_and_cannot_duplicate(self):
        self.root /= "src/lowering"
        self.write("Types.cpp", "int i;")
        self.write("../ir/Builder.cc", "fn.Line(t);")
        self.write("../ir/TextSink.cc", "code << text;")
        self.check("no shared IR implementations")
        self.write("../ir/CheckedShape.cpp", "int i;")
        self.check()
        self.write("../ir/Builder.cpp", "fn.Line(t);")
        self.check("duplicate lowering implementation: ir/Builder.cc and ir/Builder.cpp")

    def test_no_checked_implementations(self):
        self.check("no lowering implementations")
        self.write("nested/source.cpp.bak", "Addr::assume(ptr);")
        self.write("nested/source.h", "struct Header {};")
        self.check("no lowering implementations", report=True)
        self.root /= "absent"
        self.check("no lowering implementations")


if __name__ == "__main__":
    unittest.main()
