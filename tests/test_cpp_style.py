"""Regression fixtures for the Google C++ directory pilot, run with a configured build."""
import argparse
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import check_cpp_style as style  # noqa: E402


GOOD = """\
namespace agni {
struct Data { int field_name; };
class Named {
 public:
  explicit Named(int value) : value_(value) {}
  int id() const { return value_; }
  int size() const { return value_; }
  virtual void Visit() {}
 private:
  int value_;
};
class Other : public Named { void Visit() override {} };
enum class Kind { kZero, kOne };
constexpr int kMaximum = 1;
int AddOne(int number) {
  auto add = [number](int other) { return number + other; };
  return add(1);
}
extern "C" int public_abi();
}  // namespace agni
"""

BAD = """\
namespace BadSpace {
class wrong_class { int value; void bad_method(); };
struct wrong_record { int bad_field_; };
enum class wrong_enum { bad_value };
constexpr int bad_constant = 42;
int wrong_function(int BadParam) { int BadLocal = BadParam; return BadLocal; }
struct Implicit { Implicit(int); };
using namespace BadSpace;
long Convert(int value) { return (long)value; }
}
#include <vector>
"""


class Style(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.header = self.root / "src/base/sample.h"
        self.header.parent.mkdir(parents=True)
        self.source = self.header.with_suffix(".cc")
        self.valid = ("#ifndef AGNI_SRC_BASE_SAMPLE_H_\n#define AGNI_SRC_BASE_SAMPLE_H_\n\n"
                      "struct Sample {};\n\n#endif  // AGNI_SRC_BASE_SAMPLE_H_\n")
        self.header.write_bytes(self.valid.encode())
        self.source.write_bytes(b'#include "base/sample.h"\n')

    def test_tool_versions(self):
        style.require_version("Ubuntu LLVM version 23.1.8", "23.1.8")
        for text in ("LLVM version 23.1.10", "LLVM version 23.1.1git", "unknown"):
            with self.subTest(text=text), self.assertRaises(RuntimeError):
                style.require_version(text, "23.1.1")

    def test_path_guard_and_matching_header(self):
        style.validate_paths([self.source, self.header], self.root)
        with self.assertRaisesRegex(RuntimeError, "unique include guard"):
            style.validate_paths([self.header, self.header], self.root)
        for broken in ("#pragma once\n", self.valid.replace("#define AGNI", "#define OTHER"),
                       self.valid.replace("// AGNI", "// OTHER"), self.valid + "int outside;\n"):
            self.header.write_bytes(broken.encode())
            with self.assertRaisesRegex(RuntimeError, "guard"):
                style.validate_paths([self.source, self.header], self.root)
        self.header.write_bytes(self.valid.encode())
        self.source.write_bytes(b'#include <string>\n#include "base/sample.h"\n')
        with self.assertRaisesRegex(RuntimeError, "first include"):
            style.validate_paths([self.source, self.header], self.root)
        for bad in ("src/base/Sample.h", "src/base/foo.hpp", "tests/base/foo.cc", "src/base/foo.cpp"):
            with self.subTest(path=bad), self.assertRaisesRegex(RuntimeError, "path"):
                style.validate_paths([self.root / bad], self.root)

    def test_format_and_standalone(self):
        style.check_format(TOOLS, self.header)
        self.header.write_bytes(self.valid.replace("struct Sample {};", "struct Sample{  };").encode())
        with self.assertRaisesRegex(RuntimeError, "format"):
            style.check_format(TOOLS, self.header)
        self.header.write_bytes(self.valid.replace("struct Sample {};", "using Alias = Missing;").encode())
        row = dict(directory=str(self.root), file=str(self.source),
                   arguments=[str(TOOLS.cxx), "-std=c++20", "-DTEST_FLAG", "-c", str(self.source),
                              "-o", "do-not-write.obj"])
        with self.assertRaisesRegex(RuntimeError, "Missing"):
            style.check_header(TOOLS, self.header, row)
        self.header.write_bytes(b"#ifndef TEST_FLAG\n#error Missing target definition\n#endif\n")
        style.check_header(TOOLS, self.header, row)
        self.assertFalse((self.root / "do-not-write.obj").exists())

    def test_format_disables_are_rejected(self):
        self.source.write_bytes(b"// clang-format off\nint   Value( ){return   1;}\n// clang-format on\n")
        with self.assertRaisesRegex(RuntimeError, "clang-format off"):
            style.check_format(TOOLS, self.source)

    def test_matching_header_must_be_active(self):
        self.source.write_bytes(b'#if 0\n#include "base/sample.h"\n#endif\n')
        with self.assertRaisesRegex(RuntimeError, "first include"):
            style.validate_paths([self.source, self.header], self.root)

    def test_local_constexpr_naming(self):
        self.source.write_bytes(b"int Value() { constexpr int bad_constant = 1; return bad_constant; }\n")
        with self.assertRaisesRegex(RuntimeError, "bad_constant"):
            style.run([*TOOLS.tidy_command(), str(self.source), "--", "-std=c++20"])
        self.source.write_bytes(b"int Value() { constexpr int kGood = 1; const int local = kGood; return local; }\n")
        style.run([*TOOLS.tidy_command(), str(self.source), "--", "-std=c++20"])

    def test_request_policy_cannot_be_mutable_package_state(self):
        source = self.root / "src/package/resolve.cc"
        source.parent.mkdir(parents=True)
        command = [*TOOLS.tidy_command(style.ROOT / "src/package/resolve.cc"),
                   str(source), "--", "-std=c++20"]
        source.write_text("namespace { int mode = 0; }\n", encoding="utf-8")
        with self.assertRaisesRegex(RuntimeError, "avoid-non-const-global-variables"):
            style.run(command)
        source.write_text("int Mode(int mode) { return mode; }\n", encoding="utf-8")
        style.run(command)

    def pilot(self):
        self.header.with_name(".clang-format").write_bytes(("\n".join(style.FORMAT) + "\n").encode())
        self.source.write_bytes(b'#include "base/sample.h"\n\nSample Create() { return {}; }\n')
        self.test = self.root / "tests/base/sample_test.cc"
        self.test.parent.mkdir(parents=True)
        self.test.with_name(".clang-format").write_bytes(("\n".join(style.FORMAT) + "\n").encode())
        self.test.write_bytes(b'int main() { return 0; }\n')
        extra = ("src/platform/sample.cc", "tests/platform/sample_test.cc", "src/driver/sample.cc",
                 "src/integrations/veyl/sample.cc", "src/package/sample.cc", "tests/package/sample_test.cc",
                 "tests/driver/sample_test.cc",
                 "src/cli/sample.cc", "tests/cli/sample_test.cc",
                 "src/syntax/sample.cc", "tests/syntax/sample_test.cc",
                 "src/backend/llvm/sample.cc", "tests/backend/llvm/sample_test.cc",
                 "src/backend/x64/sample.cc", "tests/backend/x64/sample_test.cc",
                 "src/link/sample.cc", "tests/link/sample_test.cc", "src/partition/sample.cc",
                 "tests/partition/sample_test.cc", "src/daemon/sample.cc", "tests/daemon/sample_test.cc",
                 "src/cache/sample.cc", "src/cache/snapshot/sample.cc", "tests/cache/sample_test.cc",
                 "src/doc/sample.cc", "src/protocol/sample.cc", "tests/protocol/sample_test.cc",
                 "src/lsp/sample.cc",
                 "src/format/sample.cc")
        sources = [self.source, self.test]
        for relative in extra:
            source = self.root / relative
            source.parent.mkdir(parents=True)
            if source.parent.relative_to(self.root).as_posix() in style.PILOTS:
                source.with_name(".clang-format").write_bytes(self.header.with_name(".clang-format").read_bytes())
            source.write_bytes(b"int Value() { return 1; }\n")
            sources.append(source)
        self.expected = ["src/base/sample.cc", "src/base/sample.h", "tests/base/sample_test.cc", *extra]
        commands = [dict(directory=str(self.root), file=str(source),
                         arguments=[str(TOOLS.cxx), "-std=c++20", "-Isrc", "-c", str(source)])
                    for source in sources]
        path = self.root / "compile_commands.json"
        path.write_text(json.dumps(commands), encoding="utf-8")
        return argparse.Namespace(build_dir=self.root, config=None)

    def test_unknown_cpp_suffixes(self):
        args = self.pilot()
        with mock.patch.object(style, "ROOT", self.root), mock.patch.object(style, "Tools", return_value=TOOLS):
            for name in ("extra.c++", "extra.h++"):
                with self.subTest(name=name):
                    extra = self.header.with_name(name)
                    extra.write_bytes(b"int WrongFunctionName();\n")
                    try:
                        with self.assertRaisesRegex(RuntimeError, "invalid migrated"):
                            style.check(args, {})
                    finally:
                        extra.unlink()

    def test_complete_directory_uses_owner_and_checks_included_header(self):
        args = self.pilot()
        path = self.root / "compile_commands.json"
        report = {}
        with mock.patch.object(style, "ROOT", self.root), mock.patch.object(style, "Tools", return_value=TOOLS):
            style.check(args, report)
            self.assertEqual(report["files"], self.expected)
            self.header.write_bytes(self.valid.replace("struct Sample {};", "struct Sample {};\n"
                                                       "struct bad_name {};").encode())
            with self.assertRaisesRegex(RuntimeError, "bad_name"):
                style.check(args, {})
            path.write_text("[]", encoding="utf-8")
            with self.assertRaisesRegex(RuntimeError, "empty or malformed"):
                style.check(args, {})

    def test_header_only_requires_owning_test(self):
        args = self.pilot()
        self.source.unlink()
        self.test.write_bytes(b'#include "base/sample.h"\n\nSample Create() { return {}; }\n')
        with mock.patch.object(style, "ROOT", self.root), mock.patch.object(style, "Tools", return_value=TOOLS):
            style.check(args, {})
            self.test.write_bytes(b'int main() { return 0; }\n')
            with self.assertRaisesRegex(RuntimeError, "first include"):
                style.check(args, {})
            self.test.unlink()
            with self.assertRaisesRegex(RuntimeError, "no migrated C[+][+] files"):
                style.check(args, {})

    def test_standalone_header_uses_every_consumer_configuration(self):
        args = self.pilot()
        standalone = self.header.with_name("detail.h")
        body = self.valid.replace("SAMPLE", "DETAIL").replace("Sample", "Detail")
        standalone.write_bytes(body.encode())
        self.header.write_bytes(self.valid.replace(
            "struct Sample {};", '#include "base/detail.h"\n\nstruct Sample {\n  Detail data;\n};'
        ).encode())
        commands = self.root / "compile_commands.json"
        rows = json.loads(commands.read_text(encoding="utf-8"))
        other = dict(rows[0], arguments=[*rows[0]["arguments"], "-DSECOND_CONFIG"])
        commands.write_text(json.dumps([*rows, other]), encoding="utf-8")
        with mock.patch.object(style, "ROOT", self.root), mock.patch.object(style, "Tools", return_value=TOOLS):
            report = {}
            style.check(args, report)
            self.assertEqual(report["standalone"]["src/base/detail.h"], 2)
            failure = "#ifdef SECOND_CONFIG\nstruct bad_name {};\n#endif\n\nstruct Detail {};"
            standalone.write_bytes(body.replace("struct Detail {};", failure).encode())
            with self.assertRaisesRegex(RuntimeError, "bad_name"):
                style.check(args, {})
            self.header.write_bytes(self.valid.encode())
            with self.assertRaisesRegex(RuntimeError, "no compiled consumer"):
                style.check(args, {})

    def test_all_migrated_headers_are_checked(self):
        headers = ("src/platform", "tests/platform", "src/driver", "src/integrations/veyl", "src/package",
                   "tests/package", "tests/driver", "src/cli", "tests/cli", "src/syntax", "tests/syntax",
                   "src/backend/llvm", "tests/backend/llvm",
                   "src/backend/x64", "tests/backend/x64", "src/link", "tests/link", "src/partition",
                   "tests/partition", "src/daemon", "tests/daemon",
                   "src/cache", "tests/cache",
                   "src/doc", "src/protocol", "tests/protocol",
                   "src/lsp",
                   "src/format")
        for i, directory in enumerate(headers):
            header = self.root / directory / "sample.h"
            header.parent.mkdir(parents=True)
            header.write_bytes(f"struct bad_name_{i} {{}};\n".encode())
        self.source.write_bytes("".join(f'#include "{name}/sample.h"\n' for name in headers).encode())
        with self.assertRaises(RuntimeError) as error:
            style.run([*TOOLS.tidy_command(), str(self.source), "--", "-std=c++20", "-I", str(self.root)])
        for i, directory in enumerate(headers):
            with self.subTest(directory=directory):
                self.assertIn(f"bad_name_{i}", str(error.exception))

    def test_project_headers_do_not_inherit_sdk_exceptions(self):
        # The Windows SDK exposes these APIs via windows.h. A project header
        # with the same basename must still be included directly.
        directory = self.root / "src/platform"
        directory.mkdir()
        (directory / "fileapi.h").write_bytes(b"#pragma once\nstruct ProjectFile {};\n")
        (directory / "files.h").write_bytes(b'#include "fileapi.h"\nstruct Files {};\n')
        self.source.write_bytes(b'#include "platform/files.h"\nFiles files;\nProjectFile project;\n')
        with self.assertRaisesRegex(RuntimeError, 'no header providing "ProjectFile"'):
            style.run([*TOOLS.tidy_command(), str(self.source), "--", "-std=c++20", "-I", str(self.root / "src")])
        self.source.write_bytes(b'#include "platform/fileapi.h"\n' + self.source.read_bytes())
        style.run([*TOOLS.tidy_command(), str(self.source), "--", "-std=c++20", "-I", str(self.root / "src")])

    def test_only_imported_llvm_symbols_keep_c_spelling(self):
        def check(table, body):
            source = ('#define AGNI_LLVM_FN(name) void (*name)() = nullptr;\n'
                      'namespace crux { struct ' + table + ' { ' + body + ' }; }\n')
            self.source.write_bytes(source.encode())
            style.run([*TOOLS.tidy_command(), str(self.source), "--", "-std=c++20"])

        check("LlvmApi", "AGNI_LLVM_FN(LLVMGetVersion)")
        for table, field in (("LlvmApi", "int LLVMManual;"),
                             ("LlvmApi", "AGNI_LLVM_FN(LocalMethod)"),
                             ("AnotherApi", "AGNI_LLVM_FN(LLVMGetVersion)")):
            with self.subTest(table=table, field=field):
                with self.assertRaisesRegex(RuntimeError, "custom-agni-struct-field"):
                    check(table, field)

    def test_naming_and_google_checks(self):
        self.source.write_bytes(GOOD.encode())
        style.run([*TOOLS.tidy_command(), str(self.source), "--", "-std=c++20"])
        self.source.write_bytes(BAD.encode())
        with self.assertRaises(RuntimeError) as error:
            style.run([*TOOLS.tidy_command(), str(self.source), "--", "-std=c++20"])
        for expected in (*style.CHECKS, "BadSpace", "wrong_class", "wrong_record", "wrong_enum",
                         "bad_value", "bad_constant", "bad_method", "BadParam", "BadLocal"):
            with self.subTest(diagnostic=expected):
                self.assertIn(expected, str(error.exception))


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--build-dir", type=Path, required=True)
    args, remaining = parser.parse_known_args()
    TOOLS = style.Tools(args.build_dir.resolve())
    unittest.main(argv=[sys.argv[0], *remaining])
