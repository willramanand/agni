"""Agni Android Benchmark Comparator & Harness (QA-05, Section 13.3).

Supports paired whole-run ingestion (JSON/CSV), nearest-rank p50/p95,
geometric mean, 10,000-resample seeded bootstrap 95% confidence intervals,
and hard/target/mixed/count gate adjudication across all 22 budgets (B01-B22).
"""

from __future__ import annotations

SCHEMA_VERSION = 1
SCHEMA_FORMAT = "agni-android-bench-compare/1"
DEFAULT_RESAMPLES = 10_000
DEFAULT_SEED = 20261231

__all__ = [
    "SCHEMA_VERSION",
    "SCHEMA_FORMAT",
    "DEFAULT_RESAMPLES",
    "DEFAULT_SEED",
]
