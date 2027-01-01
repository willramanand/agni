"""Module entrypoint for `python -m bench_comparator` or script invocation."""

from __future__ import annotations

from .cli import main

if __name__ == "__main__":
    raise SystemExit(main())
