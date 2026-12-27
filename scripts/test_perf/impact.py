"""Test-Perf P06: Conservative test impact analysis for compiler repo and Agni projects."""

from __future__ import annotations

from collections import deque
from dataclasses import dataclass, field
import hashlib
import json
from typing import Iterable, Mapping

GLOBAL_CHANGE_PREFIXES = (
    "CMakeLists.txt",
    "cmake/CompilerTargets.cmake",
    "src/model/",
    "src/Target.",
    "src/base/",
    "src/platform/",
    "scripts/test_perf/",
)

# Conservative ownership rules: path prefix -> minimum test families.
CONSERVATIVE_OWNERSHIP_RULES: tuple[tuple[str, tuple[str, ...]], ...] = (
    ("tools/fmt/", ("fmt-lexer", "fmt-layout", "fmt-render", "fmt-cli", "formatter")),
    ("src/fmt/", ("fmt-lexer", "fmt-layout", "fmt-render", "fmt-cli", "formatter")),
    ("src/syntax/", ("type-parser", "fmt-lexer", "fmt-layout", "resolution-spans", "conformance-smoke-0")),
    ("src/sema/", ("conformance-smoke-0", "conformance-smoke-1", "borrow-regions", "test-session-in-process", "ui-tests")),
    ("src/borrow/", ("borrow-regions", "borrow-diff", "integration-borrow-ownership", "conformance-smoke-0")),
    ("src/lowering/", ("lowering-unit", "lowering-escapes", "ir-builder", "llvm-smoke")),
    ("src/backend/", ("llvm-smoke", "llvm-sink", "integration-codegen-0", "integration-codegen-1")),
    ("src/package/", ("package-resolution", "integration-cli-registry", "package-consumers")),
    ("src/cli/", ("integration-cli-registry", "agni-check-help", "conformance-smoke-0")),
    ("stdlib/std/", ("integration-lint-policy", "integration-modules-stdlib", "conformance-smoke-0", "conformance-smoke-1", "conformance-smoke-2")),
    ("docs/", ("doc-links", "doc-rationale", "integration-docs-tooling", "manual-doctest-0")),
)


@dataclass
class ImpactGraph:
    """Directed provider -> consumer dependency graph supporting transitive reverse walks."""

    generation: str
    # provider_node -> set of consumer_nodes (files, modules, or logical test IDs)
    provider_to_consumers: dict[str, set[str]] = field(default_factory=dict)
    # test_id -> set of prerequisite test_ids (fixtures / setup)
    test_prerequisites: dict[str, set[str]] = field(default_factory=dict)
    complete: bool = True

    def add_edge(self, provider: str, consumer: str) -> None:
        self.provider_to_consumers.setdefault(provider, set()).add(consumer)

    def reverse_closure(self, seeds: Iterable[str]) -> dict[str, int]:
        """BFS from changed providers to all reachable consumers; returns node -> hop distance."""
        dist: dict[str, int] = {}
        q: deque[tuple[str, int]] = deque()
        for s in sorted(set(seeds)):
            dist[s] = 0
            q.append((s, 0))
        while q:
            node, d = q.popleft()
            for nxt in sorted(self.provider_to_consumers.get(node, ())):
                if nxt not in dist:
                    dist[nxt] = d + 1
                    q.append((nxt, d + 1))
        return dist


@dataclass(frozen=True)
class ImpactSelection:
    selected: tuple[str, ...]
    reasons: dict[str, tuple[str, ...]]
    fallback_full: bool
    fallback_reason: str | None
    partial_due_to_filter: bool
    excluded_impacted: tuple[str, ...]
    plan_digest: str


def _matches_global_trigger(path: str) -> bool:
    norm = path.replace("\\", "/")
    return any(norm == p or norm.startswith(p) for p in GLOBAL_CHANGE_PREFIXES)


def _ownership_targets(path: str, inventory_set: set[str]) -> list[str]:
    norm = path.replace("\\", "/")
    hits: list[str] = []
    for prefix, families in CONSERVATIVE_OWNERSHIP_RULES:
        if norm.startswith(prefix):
            for fam in families:
                if fam in inventory_set:
                    hits.append(fam)
    return hits


def select_impacted(
    changed_paths: Iterable[str],
    inventory: Iterable[str],
    *,
    graph: ImpactGraph | None = None,
    old_graph: ImpactGraph | None = None,
    mandatory_smoke: Iterable[str] = (),
    new_tests: Iterable[str] = (),
    unresolved_failures: Iterable[str] = (),
    baseline_valid: bool = True,
    durations: Mapping[str, float] | None = None,
    explicit_filter: set[str] | None = None,
    allow_empty_fallback: bool = False,
) -> ImpactSelection:
    """Conservative impact selection (Test-Perf P06.2).

    Never silently drops a required failure; falls back to full scope on incomplete graph,
    invalid baseline, or global change triggers.
    """
    inv_sorted = sorted(set(inventory))
    inv_set = set(inv_sorted)
    changed_list = sorted({p.replace("\\", "/") for p in changed_paths})
    reasons: dict[str, list[str]] = {}
    proximity: dict[str, int] = {}

    def mark(tid: str, reason: str, dist: int) -> None:
        if tid not in inv_set:
            return
        reasons.setdefault(tid, [])
        if reason not in reasons[tid]:
            reasons[tid].append(reason)
        if tid not in proximity or dist < proximity[tid]:
            proximity[tid] = dist

    fallback_reason: str | None = None
    if not baseline_valid:
        fallback_reason = "invalid_or_missing_baseline"
    elif graph is None or not graph.complete:
        fallback_reason = "incomplete_impact_graph"
    elif any(_matches_global_trigger(p) for p in changed_list):
        triggers = [p for p in changed_list if _matches_global_trigger(p)]
        fallback_reason = f"global_change:{triggers[0]}"

    if fallback_reason is not None:
        for tid in inv_sorted:
            mark(tid, f"fallback:{fallback_reason}", 0)
        selected_all = set(inv_sorted)
    else:
        assert graph is not None
        # Walk reverse dependencies in both current and old graphs (handles deleted/renamed edges).
        for label, g in (("graph", graph), ("old_graph", old_graph)):
            if g is None:
                continue
            closure = g.reverse_closure(changed_list)
            for node, dist in closure.items():
                if node in inv_set:
                    mark(node, f"{label}:distance={dist}", dist)

        # Union conservative ownership rules.
        for path in changed_list:
            for tid in _ownership_targets(path, inv_set):
                mark(tid, f"ownership:{path}", 1)
            # Direct test file edits always select matching tests or trigger broad fallback if unmapped.
            if path.startswith("tests/") and not any(t in reasons for t in inv_set):
                fallback_reason = f"unmapped_test_change:{path}"

        if fallback_reason is not None:
            for tid in inv_sorted:
                mark(tid, f"fallback:{fallback_reason}", 0)
        else:
            for tid in sorted(set(new_tests)):
                mark(tid, "new_test", 0)
            for tid in sorted(set(unresolved_failures)):
                mark(tid, "unresolved_failure", -1)
            for tid in sorted(set(mandatory_smoke)):
                mark(tid, "mandatory_smoke", 2)

            # Expand prerequisites for all selected tests.
            queue = deque(sorted(reasons.keys()))
            while queue:
                cur = queue.popleft()
                for pre in sorted(graph.test_prerequisites.get(cur, ())):
                    if pre in inv_set and pre not in reasons:
                        mark(pre, f"prerequisite_of:{cur}", 1)
                        queue.append(pre)

            if changed_list and not reasons and not allow_empty_fallback:
                fallback_reason = "ambiguous_empty_selection"
                for tid in inv_sorted:
                    mark(tid, f"fallback:{fallback_reason}", 0)

        selected_all = set(reasons.keys())

    # Apply explicit local user filter while transparently disclosing excluded impacted tests.
    excluded_impacted: list[str] = []
    partial = False
    if explicit_filter is not None:
        filtered = selected_all & explicit_filter
        excluded_impacted = sorted(selected_all - filtered)
        partial = bool(excluded_impacted)
        final_set = filtered
    else:
        final_set = selected_all

    unresolved_set = set(unresolved_failures)
    dur_map = durations or {}

    ordered = sorted(
        final_set,
        key=lambda tid: (
            0 if tid in unresolved_set else 1,
            proximity.get(tid, 999),
            float(dur_map.get(tid, 1.0)),
            tid,
        ),
    )

    digest_payload = json.dumps(
        {
            "selected": ordered,
            "fallback": fallback_reason,
            "partial": partial,
            "excluded": excluded_impacted,
        },
        sort_keys=True,
        separators=(",", ":"),
    ).encode("utf-8")
    digest = hashlib.sha256(digest_payload).hexdigest()[:24]

    return ImpactSelection(
        selected=tuple(ordered),
        reasons={tid: tuple(reasons[tid]) for tid in ordered},
        fallback_full=(fallback_reason is not None),
        fallback_reason=fallback_reason,
        partial_due_to_filter=partial,
        excluded_impacted=tuple(excluded_impacted),
        plan_digest=digest,
    )


def evaluate_shadow_recall(
    observations: Iterable[tuple[str, set[str], set[str]]],
) -> dict[str, object]:
    """Compute shadow recall across (change_id, full_failures F, selected S) triples (P06.3)."""
    total_failures = 0
    matched_failures = 0
    misses: list[dict[str, object]] = []
    for change_id, full_failures, selected in observations:
        total_failures += len(full_failures)
        matched = full_failures & selected
        matched_failures += len(matched)
        missed = sorted(full_failures - selected)
        if missed:
            misses.append({"change_id": change_id, "missed_failures": missed})
    recall = None if total_failures == 0 else (matched_failures / total_failures)
    return {
        "total_failures": total_failures,
        "matched_failures": matched_failures,
        "recall": recall,
        "recall_status": "unmeasured" if recall is None else "measured",
        "misses": misses,
    }
