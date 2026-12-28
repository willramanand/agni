"""Independent semantic oracle and negative-control harness checks for I01."""

from __future__ import annotations

from dataclasses import dataclass
from pathlib import Path
from typing import Any

from .config import sha256_tree
from .stats import validate_sample


@dataclass(frozen=True)
class OracleVerdict:
    passed: bool
    reason: str


def verify_flat_output(stdout: str, expected_token: str, returncode: int | None) -> OracleVerdict:
    if returncode != 0:
        return OracleVerdict(False, f"expected exit 0, got {returncode}")
    if expected_token not in stdout:
        return OracleVerdict(False, f"stale or wrong output: missing token {expected_token!r} in {stdout.strip()!r}")
    return OracleVerdict(True, "ok")


def verify_classic_exit(returncode: int | None, expected_exit: int) -> OracleVerdict:
    if returncode != expected_exit:
        return OracleVerdict(False, f"expected classic exit {expected_exit}, got {returncode}")
    return OracleVerdict(True, "ok")


def verify_source_restored(root: Path, expected_digest: str) -> OracleVerdict:
    actual = sha256_tree(root)
    if actual != expected_digest:
        return OracleVerdict(False, f"broken source restoration: expected {expected_digest[:12]}, got {actual[:12]}")
    return OracleVerdict(True, "ok")


def audit_run_integrity(
    samples: list[dict[str, Any]],
    *,
    expected_revisions: dict[str, str] | None = None,
    expected_pairs: int | None = None,
) -> list[str]:
    """Detects dropped samples, mismatched versions, cold cache reuse, inverted timers, and unequal semantics."""
    findings: list[str] = []
    seen_arms_by_pair: dict[tuple[str, int, str, str, str], set[str]] = {}
    safety_by_group: dict[tuple[str, str, str], set[str]] = {}

    for i, s in enumerate(samples):
        errs = validate_sample(s)
        for e in errs:
            findings.append(f"sample[{i}]: {e}")
        if errs:
            continue
        arm = s["arm"]
        if expected_revisions and arm in expected_revisions:
            if s["status"] == "measured" and s["tool_revision"] != expected_revisions[arm]:
                findings.append(
                    f"sample[{i}]: mismatched compiler revision for {arm}: expected {expected_revisions[arm]}, got {s['tool_revision']}"
                )
        if s["status"] == "measured" and s["cache"] == "cold" and s.get("reused_cache") is True:
            findings.append(f"sample[{i}]: cold sample illegally reused cache")
        if s["status"] == "measured" and (s.get("wall_ns", 0) < 0 or (s.get("t_end_ns", 0) < s.get("t_start_ns", 0))):
            findings.append(f"sample[{i}]: inverted monotonic timer detected")

        pkey = (str(s.get("session", "s1")), int(s["pair"]), s["case"], s["edit"], s["measurement"])
        seen_arms_by_pair.setdefault(pkey, set()).add(arm)

        gkey = (s["case"], s["edit"], s["measurement"])
        if s["status"] == "measured":
            safety_by_group.setdefault(gkey, set()).add(f"{s['safety']}:{s['proof_mode']}")

    if expected_pairs is not None:
        by_group_pairs: dict[tuple[str, str, str], int] = {}
        for (_, _, case, edit, meas), arms in seen_arms_by_pair.items():
            if len(arms) == 2:
                by_group_pairs[(case, edit, meas)] = by_group_pairs.get((case, edit, meas), 0) + 1
        for gkey, count in sorted(by_group_pairs.items()):
            if count < expected_pairs:
                findings.append(f"group {gkey}: dropped samples ({count} < expected {expected_pairs} pairs)")

    for gkey, modes in sorted(safety_by_group.items()):
        if len(modes) > 1:
            findings.append(f"group {gkey}: unequal semantics mixed in same comparison group: {sorted(modes)}")

    return findings
