"""Positive and negative fixtures for Agni C++ Engineering Standard 1.1."""
import argparse
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import check_host_standard as policy


class HostFixtures(unittest.TestCase):
    def test_header_protection(self):
        policy.check_pragma("// licence\n#pragma once\n#ifdef _WIN32\n#endif")
        for source in ("// #pragma once", "#define BEFORE\n#pragma once",
                       "#pragma once\n#pragma once",
                       "#pragma once\nnamespace A {}\n#pragma once\n",
                       "#pragma once\n#ifndef FILE\n#define FILE\n#endif",
                       "#ifndef FILE_HPP\n#define FILE_HPP\n#endif",
                       "#include <string_view>\n",
                       "#pragma once extra\n"):
            with self.subTest(source=source), self.assertRaises(RuntimeError):
                policy.check_pragma(source)
        for folder, roles in policy.MODULES.items():
            for name, role in roles.items():
                if role == "cpp_header":
                    with self.subTest(header=f"{folder}/{name}"):
                        policy.check_pragma((ROOT / folder / name).read_text(encoding="utf-8"))

    def test_json_escape_module_registration(self):
        self.assertEqual(policy.FILES.get("JsonEscapeTests.cpp"), "cpp_test")
        module = "src/support/json_escape"
        self.assertEqual(
            policy.MODULES.get(module),
            {"JsonEscape.cpp": "cpp_source", "JsonEscape.hpp": "cpp_header"},
        )
        policy.check_no_nested_configs(ROOT)
        module_keys = sorted(policy.MODULES.keys())
        for folder, roles in policy.MODULES.items():
            directory = ROOT / folder
            submodules = [
                other[len(folder) + 1:]
                for other in module_keys
                if other != folder and other.startswith(folder + "/")
            ] + list(policy.NON_HOST_SUBDIRS.get(folder, ()))
            with self.subTest(folder=folder):
                self.assertTrue(policy.inventory(directory, roles, submodules=submodules))
        with tempfile.TemporaryDirectory() as raw:
            copy = Path(raw)
            (copy / "src").mkdir()
            (copy / "src/.clang-format").write_text("", encoding="utf-8")
            with self.assertRaisesRegex(RuntimeError, "nested"):
                policy.check_no_nested_configs(copy)
            (copy / "src/.clang-format").unlink()
            (copy / "JsonEscape.hpp").touch()
            (copy / "JsonEscape.cpp").touch()
            (copy / "Extra.cpp").touch()
            with self.assertRaisesRegex(RuntimeError, "unclassified"):
                policy.inventory(copy, policy.MODULES[module])

    def test_role_inventory(self):
        with tempfile.TemporaryDirectory() as raw:
            folder = Path(raw)
            for name, role in [("Packet.hpp", "cpp_header"), ("Runtime.h", "c_header"),
                               ("ProbeTests.cpp", "cpp_test"), ("Old.h", "cpp_header"),
                               ("packet_reader.hpp", "cpp_header"), ("Wrong.cc", "cpp_source"),
                               ("Bad.cpp", "cpp_test"), ("Unknown.hpp", "unclassified")]:
                with self.subTest(name=name):
                    path = folder / name
                    path.touch()
                    if name in {"Packet.hpp", "Runtime.h", "ProbeTests.cpp"}:
                        self.assertEqual(policy.inventory(folder, {name: role}), [path])
                    else:
                        with self.assertRaisesRegex(RuntimeError, "invalid"):
                            policy.inventory(folder, {name: role})
                    path.unlink()
            (folder / "Untracked.cpp").touch()
            with self.assertRaisesRegex(RuntimeError, "unclassified"):
                policy.inventory(folder, {})
            (folder / "Untracked.cpp").unlink()
            sub = folder / "sub"
            sub.mkdir()
            (sub / "Child.cpp").touch()
            (folder / "Root.cpp").touch()
            self.assertEqual(
                policy.inventory(folder, {"Root.cpp": "cpp_source"}, submodules=("sub",)),
                [folder / "Root.cpp"],
            )

    def test_flags(self):
        flags = sorted(policy.REQUIRED)
        policy.validate_flags(flags)
        for arg in flags:
            with self.assertRaisesRegex(RuntimeError, "missing"):
                policy.validate_flags([flag for flag in flags if flag != arg])
        for arg in ("-std=c++20", "-std=c++26", "-fexceptions", "-fcxx-exceptions", "-frtti", "-w",
                    "-Wno-switch-enum", "-Wno-error", "-include-pch", "-include", "/FIforced.h", "-FIforced.h"):
            with self.subTest(arg=arg), self.assertRaisesRegex(RuntimeError, "conflicting"):
                policy.validate_flags(flags + [arg])

    def test_missing_registration(self):
        with self.assertRaisesRegex(RuntimeError, "missing host command"):
            policy.commands_for(policy.STANDARD / "MissingTests.cpp", [])
        other = ROOT / "src/support/json_escape/Other.cpp"
        row = {"directory": str(ROOT), "file": str(other)}
        with self.assertRaisesRegex(RuntimeError, "missing host command"):
            policy.commands_for(ROOT / "src/support/json_escape/JsonEscape.cpp", [row])

    def test_format(self):
        text = b"template<class T> [[nodiscard]] auto Get( T* items )->T{\n\n\nif( items ){return items[ 0 ];}\nreturn T{};}\n"
        formatted = policy.format_twice(PROGRAMS["clang-format"], policy.STANDARD / "Sample.cpp", text)
        self.assertIn(b"template <class T>\n[[nodiscard]]\nauto Get(T* items) -> T\n{", formatted)
        self.assertIn(b"    if (items)\n    {\n        return items[0];", formatted)
        self.assertNotIn(b"\n\n\n", formatted)

    def lint(self, source, checks, errors=()):
        with tempfile.TemporaryDirectory() as raw:
            path = Path(raw) / "PolicyTests.cpp"
            path.write_bytes(source.encode())
            command = [PROGRAMS["clang-tidy"], f"--config-file={policy.STANDARD / '.clang-tidy'}",
                       "--checks=-*," + checks, path, "--", "-std=c++23", "-fno-exceptions", "-fno-rtti"]
            result = subprocess.run(command, capture_output=True, text=True)
            output = result.stdout + result.stderr
            self.assertEqual(result.returncode != 0, bool(errors), output)
            for error in errors:
                self.assertIn(error, output, output)
            self.assertNotIn("clang-diagnostic-error", output, output)

    def test_names(self):
        self.lint("""
            int g_FrameIndex = 0;
            constexpr int k_MaxFrames = 8;
            struct Frame {
                int m_CurrentToken;
                inline static int s_Active;
                const int k_Width;
                void Change(const int& byteCount) {
                    const int k_Bytes = byteCount;
                    int frameIndex = k_Bytes;
                }
            };
        """, "readability-identifier-naming")
        self.lint("""
            enum class Mode { active };
            struct Frame { int m_pToken; int index; };
            void Check() { int ByteCount = 1; }
        """, "readability-identifier-naming", ("'active'", "'m_pToken'", "'index'", "'ByteCount'"))

    def test_signatures(self):
        self.lint("""
            struct Unit { Unit() = default; explicit operator bool() const { return true; } };
            void Clear() {}
            auto Read() -> int { return [] { return 1; }(); }
        """, "modernize-use-trailing-return-type")
        self.lint("int Read(int byteCount); int Read(int elementCount) { return elementCount; }",
                  "modernize-use-trailing-return-type,readability-inconsistent-declaration-parameter-name",
                  ("modernize-use-trailing-return-type", "readability-inconsistent-declaration-parameter-name"))
        self.lint("auto Read(int byteCount) -> int; auto Read(int byteCount) -> int { return byteCount; }",
                  "readability-inconsistent-declaration-parameter-name")
        self.lint("auto Read(int byteCount) -> int; auto Read(int elementCount) -> int { return elementCount; }",
                  "readability-inconsistent-declaration-parameter-name",
                  ("readability-inconsistent-declaration-parameter-name",))

    def test_results(self):
        self.lint("""
            #include <expected>
            #include <optional>
            std::expected<void, int> Write();
            std::expected<int, int> Read();
            void Check(std::optional<int> item) {
                Write();
                static_cast<void>(Read());
                int a = item.value();
                int b = Read().value();
            }
        """, "bugprone-unused-return-value,bugprone-unsafe-functions",
                  ("bugprone-unused-return-value", "bugprone-unsafe-functions", "Write();",
                   "static_cast<void>(Read());", "item.value()", "Read().value()"))

    def test_statements(self):
        checks = ("google-explicit-constructor", "readability-braces-around-statements",
                  "modernize-avoid-c-style-cast", "bugprone-assert-side-effect")
        self.lint("""
            #include <cassert>
            struct Size { Size(int value); };
            void Test(double value) {
                if (value > 0) value = 0;
                int index = (int)value;
                assert(++index > 0);
            }
        """, ",".join(checks), checks)

    def test_stringview_data_usage(self):
        self.lint("""
            #include <cstdio>
            #include <string>
            #include <string_view>
            void PrintBounded(std::string_view text) {
                static_cast<void>(std::fwrite(text.data(), 1, text.size(), stdout));
                std::string owned(text);
                static_cast<void>(std::puts(owned.c_str()));
            }
        """, "bugprone-suspicious-stringview-data-usage")
        self.lint("""
            #include <cstdio>
            #include <string_view>
            void PrintUnsafe(std::string_view text) {
                static_cast<void>(std::puts(text.data()));
            }
        """, "bugprone-suspicious-stringview-data-usage",
                  ("bugprone-suspicious-stringview-data-usage",))

    def test_switch_enum(self):
        self.lint("""
            enum class Mode { Alpha, Beta, Gamma };
            auto Code(Mode mode) -> int {
                switch (mode) {
                case Mode::Alpha:
                    return 1;
                case Mode::Beta:
                    return 2;
                case Mode::Gamma:
                    return 3;
                }
            }
        """, "readability-braces-around-statements,clang-diagnostic-switch-enum")
        self.lint("""
            enum class Mode { Alpha, Beta, Gamma };
            auto Code(Mode mode) -> int {
                switch (mode) {
                case Mode::Alpha:
                    return 1;
                case Mode::Gamma:
                    return 3;
                default:
                    return 0;
                }
            }
        """, "readability-braces-around-statements,clang-diagnostic-switch-enum",
                  ("clang-diagnostic-switch-enum",))

    def test_c_header_protection(self):
        policy.check_c_pragma("// clang-format Language: C\n#pragma once\nint Read(void);\n")
        policy.check_c_pragma("// License\n// clang-format Language: C\n#pragma once\nint Read(void);\n")
        for source in ("#pragma once\nint Read(void);\n",
                       "#pragma once\n// clang-format Language: C\nint Read(void);\n",
                       "// clang-format Language: Cpp\n#pragma once\nint Read(void);\n",
                       "/* // clang-format Language: C */\n#pragma once\nint Read(void);\n",
                       "// clang-format Language: C\n#ifndef RT_H\n#define RT_H\n#endif\n",
                       "// clang-format Language: C\n#pragma once\n#ifndef RT_H\n#define RT_H\n#endif\n"):
            with self.subTest(source=source), self.assertRaises(RuntimeError):
                policy.check_c_pragma(source)

    def test_c_header_dual_probe(self):
        valid = (
            "// clang-format Language: C\n"
            "#pragma once\n\n"
            "#include <stdint.h>\n\n"
            "#ifdef __cplusplus\n"
            'extern "C"\n'
            "{\n"
            "#endif\n\n"
            "uint32_t GetRuntimeVersion(void);\n\n"
            "#ifdef __cplusplus\n"
            "}\n"
            "#endif\n"
        )
        cpp_only = (
            "// clang-format Language: C\n"
            "#pragma once\n"
            "namespace Agni { int Version(void); }\n"
        )
        with tempfile.TemporaryDirectory() as raw:
            folder = Path(raw)
            header = folder / "Runtime.h"
            header.write_text(valid, encoding="utf-8")
            self.assertEqual(policy.inventory(folder, {"Runtime.h": "c_header"}), [header])
            policy.check_c_header(PROGRAMS, header)
            header.write_text(cpp_only, encoding="utf-8")
            with self.assertRaises(RuntimeError) as caught:
                policy.check_c_header(PROGRAMS, header)
            self.assertIn(str(PROGRAMS["c_compiler"]), str(caught.exception))

    def test_repeat_inclusion_fragment(self):
        for valid in ("ENTRY(Alpha, 1)\nENTRY(Beta, 2)\n",
                      "// #pragma once\nENTRY(Alpha, 1)\n",
                      "#ifndef ENTRY\n#define ENTRY(name, value)\n#endif\nENTRY(Alpha, 1)\n"):
            with self.subTest(valid=valid):
                policy.check_fragment(valid)
        for invalid in ("#pragma once\nENTRY(Alpha, 1)\n",
                        "#ifndef ITEMS_INC\n#define ITEMS_INC\nENTRY(Alpha, 1)\n#endif\n",
                        "#ifndef ITEMS_INC\n#define ITEMS_INC 1\nENTRY(Alpha, 1)\n#endif\n",
                        "#if !defined(ITEMS_INC)\n#define ITEMS_INC\nENTRY(Alpha, 1)\n#endif\n",
                        "#ifndef ITEMS_INC\n#define ITEMS_INC\n#ifdef EXTRA\nENTRY(Alpha, 1)\n#endif\n#endif\n"):
            with self.subTest(invalid=invalid), self.assertRaises(RuntimeError):
                policy.check_fragment(invalid)
        for bad_hpp in ("int Value(void);\n",
                        "#pragma once\n#ifndef ORDINARY_HPP\n#define ORDINARY_HPP\n#endif\n"):
            with self.subTest(bad_hpp=bad_hpp), self.assertRaises(RuntimeError):
                policy.check_pragma(bad_hpp)
        with tempfile.TemporaryDirectory() as raw:
            folder = Path(raw)
            inc = folder / "Items.inc"
            inc.write_text("ITEM(Alpha, 1)\nITEM(Beta, 2)\n", encoding="utf-8")
            policy.check_fragment(inc.read_text(encoding="utf-8"))
            self.assertEqual(policy.inventory(folder, {"Items.inc": "inc_fragment"}), [inc])
            driver = folder / "RepeatProbe.cpp"
            driver.write_text(
                "constexpr int k_Sum =\n"
                "#define ITEM(name, value) (value) +\n"
                f'#include "{inc.as_posix()}"\n'
                "0;\n"
                "#undef ITEM\n"
                "constexpr int k_Count =\n"
                "#define ITEM(name, value) 1 +\n"
                f'#include "{inc.as_posix()}"\n'
                "0;\n"
                "#undef ITEM\n"
                "static_assert(k_Sum == 3);\n"
                "static_assert(k_Count == 2);\n",
                encoding="utf-8",
            )
            policy.run([PROGRAMS["compiler"], *policy.CXX_PROBE_FLAGS, driver])
            driver.unlink()
            def_file = folder / "Tokens.def"
            def_file.write_text("TOKEN(Plus)\n", encoding="utf-8")
            inc.unlink()
            self.assertEqual(policy.inventory(folder, {"Tokens.def": "def_fragment"}), [def_file])
            with self.assertRaisesRegex(RuntimeError, "invalid"):
                policy.inventory(folder, {"Tokens.def": "inc_fragment"})


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--build-dir", type=Path, required=True)
    args, extra = parser.parse_known_args()
    PROGRAMS = policy.tools(policy.check_cpp.cmake_cache(args.build_dir))
    unittest.main(argv=[sys.argv[0], *extra])
