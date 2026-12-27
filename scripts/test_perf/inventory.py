"""Test-Perf P00: CTest and inner-harness inventory collection with stable typed IDs."""

from __future__ import annotations

from dataclasses import asdict, dataclass, field
import hashlib
import json
from pathlib import Path
import subprocess
import sys
from typing import Any

from test_perf import SCHEMA_INVENTORY

# Frozen reviewed list of system-sensitive, destructive, timing, random, fresh-process,
# or cache-transition CTest entries that must default to isolated fresh execution.
ISOLATED_FRESH_ONLY = frozenset({
    "litmus",
    "borrow-scaling",
    "lsp-rename-cap",
    "l4-3-instance-verdict-cache",
    "agni-upgrade",
    "heavy-gate-lock",
    "gates-timeout-scale",
    "perf-gate",
    "perf-daemon-warm",
    "p02-incremental-check",
    "p03-fn-reuse",
    "p04-daemon-budgets",
    "p05-generics-partition",
    "p06-dep-snapshots",
    "p07-lowering-ir-quality",
    "p08-safe-codegen-opt",
    "p09-pgo-and-lto",
    "p10-parallel-scalability",
    "p11-rollout-qualification",
    "incremental-fuzz-smoke",
    "incremental-fuzz-replay",
    "sanitize-address",
    "vendor-stage",
    "debug-info-corpus",
})


@dataclass(frozen=True)
class TestIdentity:
    layer: str  # ctest | python | cpp | corpus | agni_unit | agni_integration | generated
    suite: str
    name: str
    variant: str = "default"
    replica: int = 0

    def canonical_key(self) -> str:
        parts = (self.layer, self.suite, self.name, self.variant, str(self.replica))
        return "|".join(f"{len(p)}:{p}" for p in parts)


@dataclass
class CTestEntry:
    name: str
    config: str
    command: list[str]
    working_dir: str
    labels: list[str] = field(default_factory=list)
    cost: float | None = None
    processors: int = 1
    run_serial: bool = False
    resource_locks: list[str] = field(default_factory=list)
    fixtures_setup: list[str] = field(default_factory=list)
    fixtures_cleanup: list[str] = field(default_factory=list)
    fixtures_required: list[str] = field(default_factory=list)
    depends: list[str] = field(default_factory=list)
    environment: list[str] = field(default_factory=list)
    timeout: float | None = None
    disabled: bool = False
    isolated_fresh_only: bool = False
    command_digest: str = ""

    def to_dict(self) -> dict[str, Any]:
        return asdict(self)


def _prop_map(raw_test: dict[str, Any]) -> dict[str, Any]:
    return {p["name"]: p.get("value") for p in raw_test.get("properties", [])}


def _digest_strings(items: list[str]) -> str:
    h = hashlib.sha256()
    for item in items:
        raw = item.encode("utf-8")
        h.update(f"{len(raw)}:".encode("ascii"))
        h.update(raw)
    return h.hexdigest()[:16]


def parse_ctest_json(raw_json: dict[str, Any], *, config: str = "Fast") -> list[CTestEntry]:
    """Parse `ctest --show-only=json-v1` output into deterministic typed records."""
    entries: list[CTestEntry] = []
    seen: set[str] = set()
    for t in raw_json.get("tests", []):
        name = str(t["name"])
        if name in seen:
            raise ValueError(f"Duplicate CTest identity detected during collection: {name}")
        seen.add(name)
        props = _prop_map(t)
        cmd = [str(c) for c in t.get("command", [])]
        raw_locks = props.get("RESOURCE_LOCK") or []
        if isinstance(raw_locks, str):
            raw_locks = [x for x in raw_locks.split(";") if x]
        raw_labels = props.get("LABELS") or []
        if isinstance(raw_labels, str):
            raw_labels = [x for x in raw_labels.split(";") if x]
        raw_env = props.get("ENVIRONMENT") or []
        if isinstance(raw_env, str):
            raw_env = [raw_env]
        raw_deps = props.get("DEPENDS") or []
        if isinstance(raw_deps, str):
            raw_deps = [x for x in raw_deps.split(";") if x]
        def _as_list(val: Any) -> list[str]:
            if not val:
                return []
            if isinstance(val, str):
                return [x for x in val.split(";") if x]
            return [str(x) for x in val]

        cost_val = props.get("COST")
        timeout_val = props.get("TIMEOUT")
        procs_val = props.get("PROCESSORS")
        entry = CTestEntry(
            name=name,
            config=config,
            command=cmd,
            working_dir=str(props.get("WORKING_DIRECTORY", "")),
            labels=sorted(str(x) for x in raw_labels),
            cost=float(cost_val) if cost_val is not None else None,
            processors=max(1, int(procs_val)) if procs_val is not None else 1,
            run_serial=bool(props.get("RUN_SERIAL", False)),
            resource_locks=sorted(str(x) for x in raw_locks),
            fixtures_setup=sorted(_as_list(props.get("FIXTURES_SETUP"))),
            fixtures_cleanup=sorted(_as_list(props.get("FIXTURES_CLEANUP"))),
            fixtures_required=sorted(_as_list(props.get("FIXTURES_REQUIRED"))),
            depends=sorted(str(x) for x in raw_deps),
            environment=sorted(str(x) for x in raw_env),
            timeout=float(timeout_val) if timeout_val is not None else None,
            disabled=bool(props.get("DISABLED", False)),
            isolated_fresh_only=(name in ISOLATED_FRESH_ONLY),
            command_digest=_digest_strings(cmd),
        )
        entries.append(entry)
    entries.sort(key=lambda e: e.name)
    return entries


def export_ctest_inventory(
    build_dir: Path,
    *,
    config: str = "Fast",
    label_regex: str | None = "^fast$",
    extra_args: list[str] | None = None,
) -> dict[str, Any]:
    """Run `ctest --show-only=json-v1` and return a canonical inventory manifest."""
    cmd = ["ctest", "--test-dir", str(build_dir), "-C", config, "--show-only=json-v1"]
    if label_regex:
        cmd.extend(["-L", label_regex])
    if extra_args:
        cmd.extend(extra_args)
    raw = subprocess.check_output(cmd, text=True)
    entries = parse_ctest_json(json.loads(raw), config=config)
    payload = {
        "schema": SCHEMA_INVENTORY,
        "config": config,
        "label_regex": label_regex,
        "count": len(entries),
        "tests": [e.to_dict() for e in entries],
    }
    digest = hashlib.sha256(
        json.dumps(payload["tests"], sort_keys=True, separators=(",", ":")).encode("utf-8")
    ).hexdigest()
    payload["inventory_digest"] = digest
    return payload


def export_inner_cases(script_path: Path, args: list[str], *, cwd: Path | None = None) -> dict[str, Any]:
    """Invoke a harness's `--list-cases` mode in its own restricted process."""
    cmd = [sys.executable, str(script_path), "--list-cases", *args]
    raw = subprocess.check_output(cmd, cwd=str(cwd) if cwd else None, text=True)
    data = json.loads(raw)
    ids = [c["id"] for c in data.get("cases", [])]
    if len(ids) != len(set(ids)):
        raise ValueError(f"Duplicate inner case IDs from {script_path.name}")
    return data
