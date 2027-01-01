#!/usr/bin/env python3
"""Direct script entrypoint for Agni Android Benchmark Comparator."""

from __future__ import annotations

import importlib.util
from pathlib import Path
import sys


def _bootstrap_package() -> None:
    here = Path(__file__).resolve().parent
    pkg_name = "bench_comparator"
    if pkg_name not in sys.modules:
        spec = importlib.util.spec_from_file_location(
            pkg_name,
            here / "__init__.py",
            submodule_search_locations=[str(here)],
        )
        assert spec and spec.loader
        mod = importlib.util.module_from_spec(spec)
        sys.modules[pkg_name] = mod
        spec.loader.exec_module(mod)


def main() -> int:
    _bootstrap_package()
    from bench_comparator.cli import main as cli_main  # type: ignore[import-not-found]

    return cli_main(sys.argv[1:])


if __name__ == "__main__":
    raise SystemExit(main())
