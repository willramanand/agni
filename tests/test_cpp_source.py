"""Positive and negative controls for compiler source audits during moves."""

from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parent))
from cpp_source import check_ir_parser, check_runtime_hooks, parser_sources, source_paths  # noqa: E402
from test_build_identity import source_controls  # noqa: E402
import test_lang_item_inventory as inventory  # noqa: E402


FAULT = 'const auto fault = ir_fault(EnvironmentValue("AGNI_INTERNAL_IR_FAULT"));'
CALL = 'api.LLVMParseIRInContext2\n(context);'
GUARD = 'if (fault == IrFault::Text &&\n    cgu == 0) {'
VENDOR = 'if (a.m_Space == "link" && a.m_Name == "vendor") { markedVendor = true; }'


def hooks(prefix):
    fields = (
        (("args", "hooks.m_Args"), ("ignore_sigpipe", "hooks.m_IgnoreSigpipe"),
         ("main_thread", "hooks.m_MainThread"), ("executable", "hooks.m_Executable"))
        if prefix else
        (("args", "args"), ("ignore_sigpipe", "ignoreSigpipe"),
         ("main_thread", "mainThread"), ("executable", "executable"))
    )
    body = ['for (const auto& a : f.m_Annotations) {',
            '  if (a.m_Space != "runtime" ||\n a.m_Name != "hook" || !a.m_Text) { continue; }']
    for name, dest in fields:
        value = f"{dest} || k_Posix" if name in ("args", "ignore_sigpipe") else "true"
        body.append(f'  if (*a.m_Text == "{name}") {{ {dest} = {value}; }}')
    return "\n".join([*body, "}"])


class SourceTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)

    def write(self, name, text):
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")
        return path

    def test_parser_inventory_survives_split(self):
        with self.assertRaises(AssertionError):
            parser_sources(self.root)
        old = self.write("parser.cpp", "Module parse() {}")
        self.assertEqual(parser_sources(self.root), ["parser.cpp"])
        self.write("syntax/nested/expressions.cc", "diagnostic_rules::unsafe_use")
        self.write("syntax/ParserInternal.hpp", "class Parser {};")
        old.unlink()
        with self.assertRaises(AssertionError):
            parser_sources(self.root)
        self.write("syntax/Parser.cpp", "Module parse() {}")
        self.write("tools/parser.cc", "Module parse() {}")
        self.assertCountEqual(parser_sources(self.root), [
            "syntax/Parser.cpp", "syntax/nested/expressions.cc", "syntax/ParserInternal.hpp"])
        self.write("parser.cpp", "Module parse() {}")
        with self.assertRaises(AssertionError):
            parser_sources(self.root)

    def test_empty_discovery(self):
        for check in (source_paths, check_ir_parser, check_runtime_hooks, inventory.source_index):
            with self.subTest(check=check), self.assertRaisesRegex(AssertionError, "No C\\+\\+ sources"):
                check(self.root)
        self.write("empty.cc", "// no calls")
        for check in (check_ir_parser, check_runtime_hooks):
            with self.subTest(check=check), self.assertRaisesRegex(AssertionError, "Expected"):
                check(self.root)

    def test_ir_guard_survives_move_rewrap_and_nested_blocks(self):
        padding = '\n' * 20 + 'if (other) { auto s = R"({})"; } /* } */\n'
        for name in ("main.cpp", "codegen/worker.cc"):
            with self.subTest(name=name):
                path = self.write(name, FAULT + GUARD + padding + CALL + "}")
                check_ir_parser(self.root)
                path.unlink()

    def test_ir_requires_a_real_guarded_call_and_internal_input(self):
        for bad in (GUARD + "}" + CALL, GUARD + "// " + CALL + "}",
                    GUARD + 'R"(LLVMParseIRInContext2())"; }',
                    GUARD.replace("== 0", "!= 0") + CALL + "}", GUARD + CALL * 2 + "}"):
            with self.subTest(bad=bad), self.assertRaises(AssertionError):
                self.write("main.cpp", FAULT + bad)
                check_ir_parser(self.root)
        self.write("main.cpp", FAULT.replace("AGNI_INTERNAL", "OTHER") + GUARD + CALL + "}")
        unrelated = self.write("other.cc", FAULT)
        with self.assertRaisesRegex(AssertionError, "fault input"):
            check_ir_parser(self.root)
        unrelated.unlink()
        self.write("main.cpp", FAULT + GUARD + CALL + "}")
        for suffix in (".cc", ".cpp", ".h", ".hpp", ".inc", ".def"):
            extra = self.write("new/file" + suffix, CALL)
            with self.subTest(suffix=suffix), self.assertRaisesRegex(AssertionError, "outside"):
                check_ir_parser(self.root)
            extra.unlink()
        for sample in ("{" + FAULT + "}" + GUARD + CALL + "}",
                       GUARD + CALL + "}" + FAULT,
                       FAULT + GUARD + "if(false){" + CALL + "}}",
                       FAULT + GUARD + CALL + "}(api.LLVMParseIRInContext2)(ctx);"):
            self.write("main.cpp", sample)
            with self.subTest(sample=sample), self.assertRaises(AssertionError):
                check_ir_parser(self.root)

    def test_ir_plan_accepts_only_the_immutable_internal_setting(self):
        header = ("class IrFaultPlan final { public: IrFaultPlan(); "
                  "private: const IrFault fault_; };")
        init = ('IrFaultPlan::IrFaultPlan() : '
                'fault_(ir_fault(EnvironmentValue("AGNI_INTERNAL_IR_FAULT"))) {}')
        method = ("void IrFaultPlan::ParseText(size_t cgu) const {"
                  "if (this->fault_ == IrFault::Text && cgu == 0) {" + CALL + "}}")
        self.write("driver/plan.h", header)
        self.write("driver/plan.cc", init + method)
        check_ir_parser(self.root)
        for declaration, source in (
            ("", init + method),
            (header.replace("const IrFault", "IrFault"), init + method),
            (header.replace("private:", "public:"), init + method),
            (header.replace("IrFaultPlan();", "IrFaultPlan(); IrFaultPlan(int);"), init + method),
            (header, init.replace("AGNI_INTERNAL", "OTHER") + method),
            (header, init + method.replace("this->fault_", "fault_")),
            (header, init + method.replace("== 0", "== 1")),
            (header, init + method.replace("IrFaultPlan::ParseText", "Other::ParseText")),
            (header, init + method.replace("const {", "const { if(false) {") + "}"),
            (header, init + method + CALL),
            (header, init + init + method),
            (header, init + method + FAULT),
        ):
            self.write("driver/plan.h", declaration)
            self.write("driver/plan.cc", source)
            with self.subTest(declaration=declaration, source=source), self.assertRaises(AssertionError):
                check_ir_parser(self.root)

    def test_both_hook_consumers_and_vendor_demand(self):
        self.write("modules.cpp", VENDOR)
        self.write("lowering/Abi.cpp", hooks("hooks."))
        self.write("build_cache.cpp", hooks(""))
        check_runtime_hooks(self.root)
        (self.root / "lowering/Abi.cpp").unlink()
        (self.root / "build_cache.cpp").unlink()
        self.write("emit/startup.cc", hooks("hooks."))
        self.write("cache/startup.cc", hooks(""))
        check_runtime_hooks(self.root)
        for path, good, token in (("cache/startup.cc", hooks(""), '"args"'),
                                  ("emit/startup.cc", hooks("hooks."), '"runtime"'),
                                  ("modules.cpp", VENDOR, '"vendor"')):
            self.write(path, good.replace(token, '"other"') + "\n// " + token)
            with self.subTest(path=path), self.assertRaisesRegex(AssertionError, "dispatch"):
                check_runtime_hooks(self.root)
            self.write(path, good)
        for literal in ('"std.env"', 'R"(std.env)"', '"std." "env"'):
            self.write("new/check.cc", 'bool bad = name == ' + literal + ';')
            with self.subTest(literal=literal), self.assertRaisesRegex(AssertionError, "std.env"):
                check_runtime_hooks(self.root)

    def test_mixed_language_item_sources(self):
        for name in ("a.cc", "a.h", "nested/a.cpp", "nested/a.hpp", "a.inc", "a.def"):
            path = self.write(name, 'module_name == "std.env"')
            index = inventory.source_index(self.root)
            with self.subTest(name=name), patch.object(inventory, "INDEX", index):
                with self.assertRaisesRegex(AssertionError, "std.env"):
                    inventory.LangItemInventory().test_no_module_name_dispatch()
            path.write_text("// clean", encoding="utf-8")
        self.assertEqual(len(inventory.source_index(self.root)), 6)
        self.write("a.cpp", "// second spelling")
        with self.assertRaisesRegex(AssertionError, "Duplicate"):
            inventory.source_index(self.root)

    def test_identity_controls_are_independent_of_layout(self):
        for names in (("main.cpp", "diagnostic_index.inc", "codegen/llvm_api.def", "config.hpp.in"),
                      ("app/entry.cc", "diag/codes.inc", "llvm/functions.inc", "build/config.h.in")):
            paths = [self.write(name, text) for name, text in zip(names, (
                "auto Agni::RunFileAttempt(int argc, char** argv) -> int {}",
                "DIAGNOSTIC(E0001, text, chapters)", "API(LLVMParseIRInContext2)",
                '#define VERSION "@PROJECT_VERSION@"'))]
            self.assertCountEqual(source_controls(self.root).values(), paths)
            duplicate = self.write("clone.cc", paths[0].read_text(encoding="utf-8"))
            with self.assertRaisesRegex(SystemExit, "Ambiguous driver"):
                source_controls(self.root)
            duplicate.unlink()
            for path in paths:
                text = path.read_text(encoding="utf-8")
                path.unlink()
                with self.assertRaisesRegex(SystemExit, "Missing source controls"):
                    source_controls(self.root)
                path.write_text(text, encoding="utf-8")
            for path in paths:
                path.unlink()


if __name__ == "__main__":
    unittest.main()
