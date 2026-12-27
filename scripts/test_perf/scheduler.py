"""Test-Perf P01: Deterministic, duration-balanced, resource-aware CTest scheduler."""

from __future__ import annotations

from dataclasses import dataclass, field
import hashlib
import json
from pathlib import Path
from typing import Any, Iterable

from test_perf import SCHEMA_PLAN
from test_perf.accounting import COMMON_FAST, REQUIRED_CONTROLS, SMOKE_FAST, verify_n_jobs, verify_two_jobs
from test_perf.inventory import CTestEntry

DEFAULT_HISTORY_PATH = Path(__file__).resolve().parent / "history.json"


@dataclass(frozen=True)
class GroupTask:
    group_id: str
    members: tuple[str, ...]
    predicted_score: float
    processors: int
    run_serial: bool
    resource_locks: tuple[str, ...]
    pinned_jobs: tuple[int, ...] | None = None


@dataclass
class SchedulePlan:
    mode: str
    num_jobs: int
    outer_slots: int
    assignments: list[list[str]]
    predicted_job_makespans: list[float]
    predicted_max_makespan: float
    imbalance_ratio: float
    fallback_reason: str | None
    plan_digest: str
    post_stage_seconds: list[float] = field(default_factory=list)

    def to_dict(self) -> dict[str, Any]:
        return {
            "schema": SCHEMA_PLAN,
            "mode": self.mode,
            "num_jobs": self.num_jobs,
            "outer_slots": self.outer_slots,
            "assignments": self.assignments,
            "predicted_job_makespans": [round(x, 3) for x in self.predicted_job_makespans],
            "predicted_max_makespan": round(self.predicted_max_makespan, 3),
            "imbalance_ratio": round(self.imbalance_ratio, 4),
            "fallback_reason": self.fallback_reason,
            "post_stage_seconds": [round(x, 3) for x in self.post_stage_seconds],
            "plan_digest": self.plan_digest,
        }


def load_history(path: Path | None = None) -> dict[str, Any] | None:
    target = path or DEFAULT_HISTORY_PATH
    if not target.is_file():
        return None
    try:
        data = json.loads(target.read_text(encoding="utf-8"))
        if data.get("schema") != "agni-test-duration-history/1":
            return None
        if not isinstance(data.get("durations"), dict):
            return None
        return data
    except (OSError, json.JSONDecodeError, TypeError):
        return None


def predict_score(entry: CTestEntry, history: dict[str, Any] | None) -> float:
    """score = median + 0.25 * max(0, p90 - median); fallback family -> COST -> default."""
    if history:
        rec = history.get("durations", {}).get(entry.name)
        if isinstance(rec, dict) and "median" in rec:
            med = float(rec["median"])
            p90 = float(rec.get("p90", med))
            return max(0.05, med + 0.25 * max(0.0, p90 - med))
        fam_map = history.get("family_medians", {})
        for prefix in sorted(fam_map, key=len, reverse=True):
            if entry.name.startswith(prefix):
                return max(0.05, float(fam_map[prefix]))
    if entry.cost is not None and entry.cost > 0:
        return float(entry.cost)
    if history and "default_seconds" in history:
        return max(0.05, float(history["default_seconds"]))
    return 1.5


def simulate_ctest_makespan(
    entries: list[CTestEntry],
    scores: dict[str, float],
    *,
    slots: int = 2,
    post_stage_sec: float = 0.0,
) -> float:
    """Simulate CTest `-j <slots>` with PROCESSORS, RUN_SERIAL, and RESOURCE_LOCK."""
    ordered = sorted(entries, key=lambda e: (-scores.get(e.name, 1.5), e.name))
    remaining = list(ordered)
    running: list[tuple[float, CTestEntry]] = []  # (end_time, entry)
    now = 0.0

    def used_slots() -> int:
        return sum(min(slots, max(1, e.processors)) for _, e in running)

    def held_locks() -> set[str]:
        out: set[str] = set()
        for _, e in running:
            out.update(e.resource_locks)
        return out

    def has_serial_running() -> bool:
        return any(e.run_serial for _, e in running)

    while remaining or running:
        started_any = True
        while started_any and remaining:
            started_any = False
            if has_serial_running():
                break
            cur_used = used_slots()
            cur_locks = held_locks()
            for idx, cand in enumerate(remaining):
                need = slots if cand.run_serial else min(slots, max(1, cand.processors))
                if cand.run_serial and running:
                    continue
                if cur_used + need > slots:
                    continue
                if any(lk in cur_locks for lk in cand.resource_locks):
                    continue
                remaining.pop(idx)
                running.append((now + scores.get(cand.name, 1.5), cand))
                started_any = True
                break
        if running:
            next_end = min(t for t, _ in running)
            now = next_end
            running = [(t, e) for t, e in running if t > next_end + 1e-9]
    return now + post_stage_sec


def _build_dependency_groups(entries: list[CTestEntry]) -> list[list[CTestEntry]]:
    """Group tests coupled by DEPENDS or FIXTURES_* so dependencies never split across jobs (V05)."""
    by_name = {e.name: e for e in entries}
    parent = {e.name: e.name for e in entries}

    def find(x: str) -> str:
        while parent[x] != x:
            parent[x] = parent[parent[x]]
            x = parent[x]
        return x

    def union(a: str, b: str) -> None:
        if a not in parent or b not in parent:
            return
        ra, rb = find(a), find(b)
        if ra != rb:
            if ra < rb:
                parent[rb] = ra
            else:
                parent[ra] = rb

    fixture_owners: dict[str, list[str]] = {}
    for e in entries:
        for dep in e.depends:
            union(e.name, dep)
        for fx in (*e.fixtures_setup, *e.fixtures_cleanup, *e.fixtures_required):
            fixture_owners.setdefault(fx, []).append(e.name)
    for members in fixture_owners.values():
        first = members[0]
        for other in members[1:]:
            union(first, other)

    grouped: dict[str, list[CTestEntry]] = {}
    for e in entries:
        grouped.setdefault(find(e.name), []).append(e)
    result: list[list[CTestEntry]] = []
    for key in sorted(grouped):
        result.append(sorted(grouped[key], key=lambda x: x.name))
    return result


def plan_fast_jobs(
    entries: list[CTestEntry],
    *,
    num_jobs: int = 2,
    outer_slots: int = 2,
    mode: str = "balanced",
    history: dict[str, Any] | None = None,
    common: Iterable[str] = COMMON_FAST,
    smoke: Iterable[str] = SMOKE_FAST,
    controls: Iterable[str] = REQUIRED_CONTROLS,
    pinned_map: dict[str, int] | None = None,
) -> SchedulePlan:
    """Build a deterministic, obligation-verified multi-job test plan."""
    if mode not in ("legacy", "shadow", "balanced"):
        raise ValueError(f"unsupported plan mode: {mode!r}")
    if num_jobs < 1:
        raise ValueError("num_jobs must be >= 1")
    by_name = {e.name: e for e in entries}
    names = sorted(by_name)
    common_set = set(common)
    smoke_set = set(smoke)
    controls_set = set(controls)
    missing = (common_set | smoke_set | controls_set) - set(names)
    if missing:
        raise ValueError(f"required Fast tests missing from inventory: {sorted(missing)}")

    scores = {e.name: predict_score(e, history) for e in entries}
    post_sec: list[float] = []
    for j in range(num_jobs):
        p_total = 0.0
        if history and isinstance(history.get("post_stages"), dict):
            stage_map = history["post_stages"].get(str(j), {})
            for rec in stage_map.values():
                med = float(rec.get("median", 0.0))
                p90 = float(rec.get("p90", med))
                p_total += med + 0.25 * max(0.0, p90 - med)
        post_sec.append(p_total)

    fallback_reason: str | None = None
    effective_mode = mode
    if mode == "balanced" and history is None:
        effective_mode = "legacy"
        fallback_reason = "missing_or_corrupt_history"

    if effective_mode == "legacy":
        rest = sorted(set(names) - common_set)
        job_names = [sorted(set(rest[j::num_jobs]) | common_set) for j in range(num_jobs)]
    else:
        non_common_entries = [by_name[n] for n in names if n not in common_set]
        groups = _build_dependency_groups(non_common_entries)
        job_entries: list[list[CTestEntry]] = [[by_name[n] for n in sorted(common_set)] for _ in range(num_jobs)]
        job_groups: list[list[list[CTestEntry]]] = [[] for _ in range(num_jobs)]
        assigned_groups: set[int] = set()

        def group_score(grp: list[CTestEntry]) -> float:
            return sum(scores[e.name] for e in grp)

        def group_id(grp: list[CTestEntry]) -> str:
            return grp[0].name

        # 1. Place explicitly pinned groups first.
        pinned = pinned_map or {}
        for gi, grp in enumerate(groups):
            pins = {pinned[e.name] for e in grp if e.name in pinned}
            if len(pins) > 1:
                raise ValueError(f"conflicting job pins for coupled group {[e.name for e in grp]}: {pins}")
            if len(pins) == 1:
                target_j = next(iter(pins))
                if not (0 <= target_j < num_jobs):
                    raise ValueError(f"invalid pinned job {target_j}")
                job_entries[target_j].extend(grp)
                job_groups[target_j].append(grp)
                assigned_groups.add(gi)

        # 2. Seed smoke coverage on every job so no lane ever lacks compiler smoke (V02).
        smoke_groups = [
            gi for gi, grp in enumerate(groups)
            if gi not in assigned_groups and any(e.name in smoke_set for e in grp)
        ]
        smoke_groups.sort(key=lambda gi: (-group_score(groups[gi]), group_id(groups[gi])))
        for gi in smoke_groups:
            grp = groups[gi]
            jobs_needing_smoke = [
                j for j in range(num_jobs) if not any(e.name in smoke_set for e in job_entries[j])
            ]
            candidates = jobs_needing_smoke if jobs_needing_smoke else list(range(num_jobs))
            best_j = min(
                candidates,
                key=lambda j: (
                    simulate_ctest_makespan(
                        job_entries[j] + grp, scores, slots=outer_slots, post_stage_sec=post_sec[j]
                    ),
                    j,
                ),
            )
            job_entries[best_j].extend(grp)
            job_groups[best_j].append(grp)
            assigned_groups.add(gi)
        # If num_jobs > len(smoke_set), replicate the fastest smoke test onto uncovered lanes.
        for j in range(num_jobs):
            if not any(e.name in smoke_set for e in job_entries[j]):
                fastest_smoke = min(sorted(smoke_set), key=lambda n: (scores[n], n))
                job_entries[j].append(by_name[fastest_smoke])

        # 3. Assign remaining portable groups in descending predicted cost, breaking ties by stable ID.
        remaining_gi = [gi for gi in range(len(groups)) if gi not in assigned_groups]
        remaining_gi.sort(key=lambda gi: (-group_score(groups[gi]), group_id(groups[gi])))
        for gi in remaining_gi:
            grp = groups[gi]
            best_j = min(
                range(num_jobs),
                key=lambda j: (
                    simulate_ctest_makespan(
                        job_entries[j] + grp, scores, slots=outer_slots, post_stage_sec=post_sec[j]
                    ),
                    j,
                ),
            )
            job_entries[best_j].extend(grp)
            job_groups[best_j].append(grp)

        # 4. Bounded deterministic single-group move refinement to improve worst-job makespan.
        for _ in range(16):
            cur_spans = [
                simulate_ctest_makespan(job_entries[j], scores, slots=outer_slots, post_stage_sec=post_sec[j])
                for j in range(num_jobs)
            ]
            worst_j = max(range(num_jobs), key=lambda j: (cur_spans[j], -j))
            cur_max = cur_spans[worst_j]
            best_move: tuple[float, int, int, int] | None = None
            for idx_g, grp in enumerate(job_groups[worst_j]):
                if any(e.name in pinned for e in grp):
                    continue
                if any(e.name in smoke_set for e in grp):
                    other_smoke = sum(
                        1 for e in job_entries[worst_j] if e.name in smoke_set
                    ) - sum(1 for e in grp if e.name in smoke_set)
                    if other_smoke < 1:
                        continue
                grp_set = {e.name for e in grp}
                without_grp = [e for e in job_entries[worst_j] if e.name not in grp_set]
                src_span = simulate_ctest_makespan(
                    without_grp, scores, slots=outer_slots, post_stage_sec=post_sec[worst_j]
                )
                for dst_j in range(num_jobs):
                    if dst_j == worst_j:
                        continue
                    dst_span = simulate_ctest_makespan(
                        job_entries[dst_j] + grp, scores, slots=outer_slots, post_stage_sec=post_sec[dst_j]
                    )
                    new_max = max(
                        max(src_span, dst_span),
                        max((cur_spans[k] for k in range(num_jobs) if k not in (worst_j, dst_j)), default=0.0),
                    )
                    if new_max + 0.05 < cur_max:
                        cand_key = (new_max, dst_j, idx_g)
                        if best_move is None or cand_key < (best_move[0], best_move[2], best_move[1]):
                            best_move = (new_max, idx_g, dst_j, worst_j)
            if best_move is None:
                break
            _, idx_g, dst_j, src_j = best_move
            grp = job_groups[src_j].pop(idx_g)
            grp_set = {e.name for e in grp}
            job_entries[src_j] = [e for e in job_entries[src_j] if e.name not in grp_set]
            job_entries[dst_j].extend(grp)
            job_groups[dst_j].append(grp)

        job_names = [sorted(e.name for e in job_entries[j]) for j in range(num_jobs)]

    # 5. Independent multiset obligation check before publishing plan.
    if num_jobs == 2:
        verify_two_jobs(names, job_names[0], job_names[1], common=common_set, smoke=smoke_set, controls=controls_set)
    else:
        verify_n_jobs(names, job_names, common=common_set, smoke=smoke_set, controls=controls_set)

    spans = [
        simulate_ctest_makespan([by_name[n] for n in job_names[j]], scores, slots=outer_slots, post_stage_sec=post_sec[j])
        for j in range(num_jobs)
    ]
    max_span = max(spans) if spans else 0.0
    min_span = min(spans) if spans else 0.0
    imbalance = (max_span - min_span) / max_span if max_span > 0 else 0.0

    digest_input = json.dumps(
        {"mode": effective_mode, "num_jobs": num_jobs, "assignments": job_names},
        sort_keys=True,
        separators=(",", ":"),
    ).encode("utf-8")
    digest = hashlib.sha256(digest_input).hexdigest()
    return SchedulePlan(
        mode=effective_mode,
        num_jobs=num_jobs,
        outer_slots=outer_slots,
        assignments=job_names,
        predicted_job_makespans=spans,
        predicted_max_makespan=max_span,
        imbalance_ratio=imbalance,
        fallback_reason=fallback_reason,
        plan_digest=digest,
        post_stage_seconds=post_sec,
    )
