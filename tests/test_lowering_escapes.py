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
        self.write("abi.cc", "Addr::assume(ptr);")
        self.write("nested/probe.cpp", "Addr::assume(ptr);")
        self.write("../ir/foo.cc", "Addr::assume(ptr);")
        self.write("../ir/abi.cpp", "Addr::assume(ptr);")
        self.write("../ir/nested/builder.cc", "fn.line(text);")
        self.write("../ir/text_sink.cpp", "code << text;")
        self.write("../ir/builder.cc", "fn.line(text);")
        self.write("ir/Builder.cpp", "fn.line(text);")
        self.write("ir/TextSink.cpp", "code << text;")
        self.check("nested/probe.cpp: escapes", "ir/foo.cc: escapes", "ir/abi.cpp: escapes",
                   "ir/nested/builder.cc: escapes", "ir/builder.cc: escapes", "ir/text_sink.cc: escapes")
        self.assertIn("ir/foo.cc: assume 1", self.check(report=True))

    def test_each_compiler_directory_requires_implementations(self):
        self.root /= "src/lowering"
        path = self.write("types.cpp", "int i;")
        self.check("no shared IR implementations")
        self.write("../ir/type_shape.cc", "int j;")
        self.check()
        path.unlink()
        self.check("no lowering implementations")

    def test_exact_budgets_across_renames(self):
        for name, limit in (("abi", 1), ("async", 2), ("expressions", 2), ("References", 1), ("DropHelpers", 1)):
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
        self.write("abi.cc", "fn.constant\n(x); fn.line (text); Value{t, v};")
        self.check(*(f"abi.cc: {kind} 1 exceeds the maximum 0" for kind in ("constant", "raw", "value")))
        self.write("nested/extra.cc", "Addr::\n  assume (ptr);")
        self.check("nested/extra.cc: escapes")

    def test_old_and_new_spellings_share_one_allowance(self):
        self.write("abi.cc", "Addr::assume(p); Addr::Assume(q);")
        self.write("types.cc", "fn.Constant(v); sink->constant(v); other.Line(t); "
                   "fn.FrameFlag(r); sink->instruction(t);")
        self.check("abi.cc: assume 2 exceeds the maximum 1", "types.cc: constant 2 exceeds",
                   "types.cc: raw 3 exceeds")

    def test_raw_stream_member_renames_do_not_bypass_the_budget(self):
        for stream in ("code", "globals", "declarations"):
            with self.subTest(stream=stream):
                self.write("types.cc", f"{stream} << text; sink.{stream}_ << text;")
                self.check("types.cc: raw 2 exceeds the maximum 0")

    def test_comments_and_literals_do_not_hide_or_invent_escapes(self):
        self.write("function_state.cc", 'auto url = "https://example"; Addr::assume(ptr);\n'
                   'return/* comment */Addr::assume(ptr);\n'
                   'auto marker = R"(Addr::assume(ptr);)"; // fn.line(x);\n'
                   'emit({type, "%name"});\n')
        self.check("function_state.cc: assume 2 exceeds", "function_state.cc: value 1 exceeds")
        self.assertIn("constant 0, raw 0", self.check(report=True))

    def test_budgets_and_exemptions_do_not_follow_basenames(self):
        self.write("builder.cc", "fn.line(text);")
        self.write("text_sink.cpp", "code << text;")
        self.write("nested/abi.cc", "Addr::assume(ptr);")
        self.write("other/abi.cpp", "Addr::assume(ptr);")
        self.write("nested/builder.cpp", "fn.line(text);")
        self.write("nested/text_sink.cc", "code << text;")
        self.write("abi.cpp.cc", "Addr::assume(ptr);")
        self.check("builder.cc: escapes", "text_sink.cpp: escapes",
                   "nested/abi.cc: escapes", "other/abi.cpp: escapes", "nested/builder.cpp: escapes",
                   "nested/text_sink.cc: escapes", "abi.cpp.cc: escapes")
        self.assertEqual(len(self.check(report=True).splitlines()), 8)

    def test_suffix_aliases_cannot_duplicate_an_allowance(self):
        for stem in ("abi", "DropHelpers", "builder", "text_sink"):
            with self.subTest(stem=stem):
                paths = [self.write(stem + suffix, "Addr::assume(ptr);") for suffix in (".cc", ".cpp")]
                self.check(f"{stem}.cc", f"{stem}.cpp", "duplicate")
                for path in paths:
                    path.unlink()

    def test_exemptions_require_exact_ir_paths_and_cannot_duplicate(self):
        self.root /= "src/lowering"
        self.write("types.cc", "int i;")
        self.write("../ir/builder.cc", "fn.Line(t);")
        self.write("../ir/text_sink.cc", "code << text;")
        self.check("no shared IR implementations")
        self.write("../ir/checked_shape.cc", "int i;")
        self.check()
        self.write("../ir/builder.cpp", "fn.Line(t);")
        self.check("duplicate lowering implementation: ir/builder.cc and ir/builder.cpp")

    def test_no_checked_implementations(self):
        self.check("no lowering implementations")
        self.write("nested/source.cpp.bak", "Addr::assume(ptr);")
        self.write("nested/source.h", "struct Header {};")
        self.check("no lowering implementations", report=True)
        self.root /= "absent"
        self.check("no lowering implementations")


if __name__ == "__main__":
    unittest.main()
