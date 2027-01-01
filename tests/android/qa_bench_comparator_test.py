"""QA-05 test suite wrapper under tests/android/ invoking the benchmark comparator self-tests."""

from __future__ import annotations

import importlib.util
from pathlib import Path
import sys
import unittest

_REPO_ROOT = Path(__file__).resolve().parents[2]
_TEST_FILE = _REPO_ROOT / "tools" / "android" / "bench-comparator" / "test_comparator.py"


def load_tests(loader: unittest.TestLoader, tests: unittest.TestSuite, pattern: str | None) -> unittest.TestSuite:
    spec = importlib.util.spec_from_file_location("qa_bench_comparator_impl", _TEST_FILE)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    sys.modules["qa_bench_comparator_impl"] = mod
    spec.loader.exec_module(mod)
    return loader.loadTestsFromModule(mod)


if __name__ == "__main__":
    unittest.main()
