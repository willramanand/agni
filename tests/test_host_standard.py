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
                       "#pragma once\n#pragma once", "#pragma once\n#ifndef FILE\n#define FILE\n#endif"):
            with self.assertRaises(RuntimeError):
                policy.check_pragma(source)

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

    def test_flags(self):
        flags = sorted(policy.REQUIRED)
        policy.validate_flags(flags)
        for arg in flags:
            with self.assertRaisesRegex(RuntimeError, "missing"):
                policy.validate_flags([flag for flag in flags if flag != arg])
        for arg in ("-std=c++20", "-fexceptions", "-frtti", "-w", "-Wno-switch-enum", "-include-pch"):
            with self.assertRaisesRegex(RuntimeError, "conflicting"):
                policy.validate_flags(flags + [arg])

    def test_missing_registration(self):
        with self.assertRaisesRegex(RuntimeError, "missing host command"):
            policy.commands_for(policy.STANDARD / "MissingTests.cpp", [])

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


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--build-dir", type=Path, required=True)
    args, extra = parser.parse_known_args()
    PROGRAMS = policy.tools(policy.check_cpp.cmake_cache(args.build_dir))
    unittest.main(argv=[sys.argv[0], *extra])
