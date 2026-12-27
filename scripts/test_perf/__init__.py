"""Agni test performance and verification orchestration package (Test-Perf P00-P11).

Pure repository tooling kept outside the installed `agni` CLI binary:
- P00: inventory, accounting, evidence, benchmark
- P01: duration-based scheduling (scheduler)
- P02: compile-once binary batch transport helpers (batch_codec)
- P04: persistent isolated worker pool (worker_pool)
- P05: immutable fixture registry and unified admission (fixtures, admission)
- P06: conservative test impact analysis (impact)
- P07: content-addressed local verdict cache (verdict_cache)
- P10: CI fan-out aggregation and multiset reconciliation (ci_aggregate)
"""

from __future__ import annotations

SCHEMA_EVIDENCE = "agni-test-evidence/1"
SCHEMA_PLAN = "agni-test-plan/1"
SCHEMA_INVENTORY = "agni-test-inventory/1"
