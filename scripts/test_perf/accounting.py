"""Test-Perf P00/P01/P10: Independent obligation accounting and multiset verification."""

from __future__ import annotations

from collections import Counter
from dataclasses import dataclass
from typing import Iterable, Mapping

COMMON_FAST = frozenset({"llvm-smoke", "ergonomics-s09-lowering", "sanitize-address", "vendor-stage"})
SMOKE_FAST = frozenset({f"conformance-smoke-{i}" for i in range(3)})
REQUIRED_CONTROLS = frozenset({"gates-timeout-scale", "heavy-gate-lock"})

TERMINAL_DISPOSITIONS = frozenset({
    "fresh_pass",
    "fresh_fail",
    "skipped",
    "reused",
    "infra_error",
    "cancelled",
    "unstarted",
})


@dataclass(frozen=True)
class AccountingSummary:
    inventory: int
    selected: int
    user_filtered: int
    out_of_scope: int
    fresh_pass: int
    fresh_fail: int
    skipped: int
    reused: int
    infra_error: int
    cancelled: int
    unstarted: int

    def verify(self, *, require_complete_fresh: bool = False) -> list[str]:
        errors: list[str] = []
        if self.selected + self.user_filtered + self.out_of_scope != self.inventory:
            errors.append(
                f"planning accounting mismatch: selected({self.selected}) + user_filtered({self.user_filtered}) "
                f"+ out_of_scope({self.out_of_scope}) != inventory({self.inventory})"
            )
        terminal_sum = (
            self.fresh_pass
            + self.fresh_fail
            + self.skipped
            + self.reused
            + self.infra_error
            + self.cancelled
            + self.unstarted
        )
        if terminal_sum != self.selected:
            errors.append(
                f"execution accounting mismatch: terminal_sum({terminal_sum}) != selected({self.selected})"
            )
        if require_complete_fresh:
            if (
                self.fresh_fail != 0
                or self.infra_error != 0
                or self.cancelled != 0
                or self.unstarted != 0
                or self.reused != 0
            ):
                errors.append(
                    "complete fresh success violated: "
                    f"fail={self.fresh_fail} infra={self.infra_error} cancelled={self.cancelled} "
                    f"unstarted={self.unstarted} reused={self.reused}"
                )
        return errors


def verify_two_jobs(
    inventory: Iterable[str],
    job0: Iterable[str],
    job1: Iterable[str],
    *,
    common: Iterable[str] = COMMON_FAST,
    smoke: Iterable[str] = SMOKE_FAST,
    controls: Iterable[str] = REQUIRED_CONTROLS,
) -> tuple[int, int]:
    """Appendix B executable inventory invariant for two-job Fast execution.

    Rejects:
    - empty or duplicate inventory (V01)
    - missing required controls / common / smoke entries (V02)
    - duplicate assignments within a job (V01)
    - missing common replica or missing smoke coverage on either job (V02)
    - missing or unexpected obligations across the multiset union (V01)
    """
    common_set = set(common)
    smoke_set = set(smoke)
    controls_set = set(controls)

    source = Counter(inventory)
    if not source or any(n != 1 for n in source.values()):
        raise ValueError("empty or duplicate inventory")
    if not (common_set | smoke_set | controls_set) <= set(source):
        missing_req = sorted((common_set | smoke_set | controls_set) - set(source))
        raise ValueError(f"required controls absent from inventory: {missing_req}")
    actual: Counter[str] = Counter()
    for idx, names in enumerate((job0, job1)):
        counts = Counter(names)
        dups = sorted(k for k, v in counts.items() if v != 1)
        if dups:
            raise ValueError(f"duplicate within job {idx}: {dups}")
        if not common_set <= set(counts) or smoke_set.isdisjoint(counts):
            raise ValueError(f"job {idx} lacks required toolchain coverage")
        actual.update(counts)
    expected = source + Counter(common_set)
    if actual != expected:
        raise ValueError({
            "missing": dict(expected - actual),
            "unexpected": dict(actual - expected),
        })
    return len(source), sum(actual.values())


def verify_n_jobs(
    inventory: Iterable[str],
    jobs: list[Iterable[str]],
    *,
    common: Iterable[str] = COMMON_FAST,
    smoke: Iterable[str] = SMOKE_FAST,
    controls: Iterable[str] = REQUIRED_CONTROLS,
) -> tuple[int, int]:
    """General N-job obligation verifier preserving explicit common replicas and per-job smoke."""
    if not jobs:
        raise ValueError("no jobs provided")
    common_set = set(common)
    smoke_set = set(smoke)
    controls_set = set(controls)
    source = Counter(inventory)
    if not source or any(n != 1 for n in source.values()):
        raise ValueError("empty or duplicate inventory")
    if not (common_set | smoke_set | controls_set) <= set(source):
        raise ValueError("required controls absent from inventory")
    actual: Counter[str] = Counter()
    for idx, names in enumerate(jobs):
        counts = Counter(names)
        if any(n != 1 for n in counts.values()):
            raise ValueError(f"duplicate within job {idx}")
        if not common_set <= set(counts):
            raise ValueError(f"job {idx} missing common obligations")
        if smoke_set.isdisjoint(counts):
            raise ValueError(f"job {idx} missing smoke coverage")
        actual.update(counts)
    # Non-common, non-smoke tests must appear exactly once; common tests appear once per job;
    # smoke tests appear >= 1 time (with explicit replica allowance when len(jobs) > len(smoke)).
    for name in source:
        if name in common_set:
            if actual[name] != len(jobs):
                raise ValueError(f"common test {name} ran {actual[name]} times, expected {len(jobs)}")
        elif name in smoke_set:
            if actual[name] < 1:
                raise ValueError(f"smoke test {name} missing")
            if len(jobs) <= len(smoke_set) and actual[name] != 1:
                raise ValueError(f"unexpected smoke duplicate {name}: {actual[name]}")
        else:
            if actual[name] != 1:
                raise ValueError(f"test {name} ran {actual[name]} times, expected 1")
    unexpected = set(actual) - set(source)
    if unexpected:
        raise ValueError(f"unexpected tests outside inventory: {sorted(unexpected)}")
    return len(source), sum(actual.values())


def reconcile_obligations(
    planned: Iterable[str],
    results: Mapping[str, str],
    *,
    allowed_skips: Iterable[str] = (),
) -> tuple[AccountingSummary, list[str]]:
    """Verify every planned obligation has a single valid terminal disposition (V01/V28)."""
    planned_list = list(planned)
    planned_counts = Counter(planned_list)
    allowed_skip_set = set(allowed_skips)
    errors: list[str] = []
    if any(v != 1 for v in planned_counts.values()):
        errors.append(f"duplicate planned IDs: {sorted(k for k, v in planned_counts.items() if v != 1)}")
    planned_set = set(planned_counts)
    result_set = set(results)
    missing = sorted(planned_set - result_set)
    unexpected = sorted(result_set - planned_set)
    if missing:
        errors.append(f"missing obligations: {missing[:10]} (total {len(missing)})")
    if unexpected:
        errors.append(f"unexpected obligations: {unexpected[:10]} (total {len(unexpected)})")

    counts = Counter[str]()
    for oid in planned_set:
        status = results.get(oid, "unstarted")
        if status not in TERMINAL_DISPOSITIONS:
            errors.append(f"invalid disposition for {oid}: {status!r}")
            status = "infra_error"
        if status == "skipped" and oid not in allowed_skip_set:
            errors.append(f"unapproved skip for {oid}")
        counts[status] += 1

    summary = AccountingSummary(
        inventory=len(planned_set),
        selected=len(planned_set),
        user_filtered=0,
        out_of_scope=0,
        fresh_pass=counts["fresh_pass"],
        fresh_fail=counts["fresh_fail"],
        skipped=counts["skipped"],
        reused=counts["reused"],
        infra_error=counts["infra_error"],
        cancelled=counts["cancelled"],
        unstarted=counts["unstarted"],
    )
    errors.extend(summary.verify())
    return summary, errors
