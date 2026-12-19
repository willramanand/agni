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

    def pilot(self):
        self.header.with_name(".clang-format").write_bytes(("\n".join(style.FORMAT) + "\n").encode())
        self.source.write_bytes(b'#include "base/sample.h"\n\nSample Create() { return {}; }\n')
        self.test = self.root / "tests/base/sample_test.cc"
        self.test.parent.mkdir(parents=True)
        self.test.with_name(".clang-format").write_bytes(("\n".join(style.FORMAT) + "\n").encode())
        self.test.write_bytes(b'int main() { return 0; }\n')
        commands = [dict(directory=str(self.root), file=str(source),
                         arguments=[str(TOOLS.cxx), "-std=c++20", "-Isrc", "-c", str(source)])
                    for source in (self.source, self.test)]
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
            self.assertEqual(report["files"], ["src/base/sample.cc", "src/base/sample.h",
                                               "tests/base/sample_test.cc"])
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
