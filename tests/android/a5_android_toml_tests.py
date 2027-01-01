#!/usr/bin/env python3
"""Parity test verifying C++ AndroidCommand.cpp and Gradle plugin AgniAndroidDescriptor.kt rules match."""

from __future__ import annotations

import re
import unittest
from pathlib import Path


REPO_ROOT = Path(__file__).resolve().parents[2]
CPP_PATH = REPO_ROOT / "src" / "cli" / "AndroidCommand.cpp"
KT_PATH = REPO_ROOT / "tools" / "android" / "gradle-plugin" / "src" / "main" / "kotlin" / "dev" / "agni" / "android" / "AgniAndroidDescriptor.kt"


def extract_quoted_set(text: str, marker: str, end_marker: str) -> set[str]:
    start = text.index(marker) + len(marker)
    end = text.index(end_marker, start)
    return set(re.findall(r'"([^"]+)"', text[start:end]))


class DescriptorParityTest(unittest.TestCase):
    def test_supported_abis_match(self) -> None:
        cpp = CPP_PATH.read_text(encoding="utf-8")
        kt = KT_PATH.read_text(encoding="utf-8")
        cpp_abis = extract_quoted_set(cpp, "k_SupportedAbis = {", "};")
        kt_abis = extract_quoted_set(kt, "SUPPORTED_ABIS = setOf(", ")")
        self.assertEqual(cpp_abis, kt_abis)
        self.assertEqual(cpp_abis, {"arm64-v8a", "x86_64"})

    def test_allowed_services_match(self) -> None:
        cpp = CPP_PATH.read_text(encoding="utf-8")
        kt = KT_PATH.read_text(encoding="utf-8")
        cpp_svcs = extract_quoted_set(cpp, "k_AllowedServices = {", "};")
        kt_svcs = extract_quoted_set(kt, "ALLOWED_SERVICES = setOf(", ")")
        self.assertEqual(cpp_svcs, kt_svcs)
        self.assertEqual(len(cpp_svcs), 19)

    def test_forbidden_keys_match(self) -> None:
        cpp = CPP_PATH.read_text(encoding="utf-8")
        kt = KT_PATH.read_text(encoding="utf-8")
        cpp_bad = extract_quoted_set(cpp, "k_ForbiddenKeys = {", "};")
        kt_bad = extract_quoted_set(kt, "FORBIDDEN_KEYS = setOf(", ")")
        self.assertEqual(cpp_bad, kt_bad)

    def test_cpp_layer_includes_clean(self) -> None:
        cpp = CPP_PATH.read_text(encoding="utf-8")
        self.assertIn("ParseAndValidateAndroidToml", cpp)
        self.assertIn("LoadAndValidateAndroidProject", cpp)
        self.assertIn("RunAndroidCommand", cpp)
        self.assertIn("TryRunAndroidNewCommand", cpp)
        # No forbidden cross-layer includes from compiler_layers.toml
        for forbidden in ('#include "link/', '#include "backend/', '#include "ir/', '#include "lowering/'):
            self.assertNotIn(forbidden, cpp)


if __name__ == "__main__":
    unittest.main()
