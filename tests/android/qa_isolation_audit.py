#!/usr/bin/env python3
"""ISO-04, ISO-06, QA-02, QA-07 automated scope, isolation, layering, and evidence audit."""

from __future__ import annotations

import csv
import json
from pathlib import Path
import subprocess
import sys
from typing import Any

GUARDED_REMEDIATION_PATHS: frozenset[str] = frozenset(
    {
        "tests/TargetModelTests.cpp",
        "tests/RuntimeEmbedTests.cpp",
        "tests/CAbiProbeTests.cpp",
        "runtime/args.c",
        "runtime/crash.c",
        "runtime/panic.c",
        "src/Daemon.cpp",
        "src/Daemon.hpp",
        "src/VerifyIncremental.cpp",
        "src/VerifyIncremental.hpp",
        "src/ConstEval.cpp",
        "src/cli/BenchRunner.cpp",
        "src/cli/TestBundle.cpp",
        "src/cli/TestCommand.cpp",
        "src/cli/TestCommand.hpp",
        "src/cli/TestInputs.cpp",
        "src/cli/TestInputs.hpp",
        "src/cli/UnitTestRunner.cpp",
        "src/cli/UnitTestRunner.hpp",
        "tests/test_benchmark_compare.py",
    }
)

REQUIRED_ADRS: tuple[str, ...] = (
    "docs/android/adr/ADR-01-android-target-identity.md",
    "docs/android/adr/ADR-02-ndk-ownership.md",
    "docs/android/adr/ADR-03-runtime-api-floor.md",
    "docs/android/adr/ADR-04-packaging-model.md",
    "docs/android/adr/ADR-05-jni-safety-contract.md",
    "docs/android/adr/ADR-06-renderer-compatibility.md",
    "docs/android/adr/ADR-07-veyl-sdk-split.md",
    "docs/android/adr/ADR-08-lifecycle-synchronization.md",
)

VALID_LEDGER_STATUSES: frozenset[str] = frozenset(
    {"Pending", "Running", "Passed", "Failed", "Blocked", "Inconclusive", "Investigated"}
)


def _git(repo: Path, *args: str) -> str:
    return subprocess.check_output(
        ["git", "-C", str(repo), *args],
        text=True,
        stderr=subprocess.STDOUT,
        timeout=30,
    ).strip()


def changed_files(repo: Path, base_ref: str) -> list[str]:
    tracked = _git(repo, "diff", "--name-only", base_ref).splitlines()
    untracked = _git(repo, "ls-files", "--others", "--exclude-standard").splitlines()
    return sorted({p.strip().replace("\\", "/") for p in tracked + untracked if p.strip()})


def audit_isolation(agni_root: Path, packages_root: Path) -> dict[str, Any]:
    findings: list[dict[str, str]] = []

    agni_branch = _git(agni_root, "rev-parse", "--abbrev-ref", "HEAD")
    pkg_branch = _git(packages_root, "rev-parse", "--abbrev-ref", "HEAD")
    if agni_branch != "feat-android-platform":
        findings.append({"severity": "error", "code": "ISO-01", "detail": f"agni branch is {agni_branch!r}"})
    if pkg_branch != "feat-android-platform":
        findings.append({"severity": "error", "code": "ISO-01", "detail": f"agni-packages branch is {pkg_branch!r}"})

    agni_changed = changed_files(agni_root, "c010017ad7a1dd35f4318eb481f5227217f71c46")
    pkg_changed = changed_files(packages_root, "5e70f89d6497426c8a66192a32f06f55aa62533e")

    guarded_hits = [p for p in agni_changed if p in GUARDED_REMEDIATION_PATHS]
    for hit in guarded_hits:
        findings.append({
            "severity": "error",
            "code": "ISO-04",
            "detail": f"guarded remediation file modified in Android worktree: {hit}",
        })

    # Check ADR & setup guide existence
    for rel in (*REQUIRED_ADRS, "docs/android/android-setup-guide.md"):
        if not (agni_root / rel).is_file():
            findings.append({"severity": "error", "code": "QA-07", "detail": f"missing required doc: {rel}"})

    # Audit Acceptance Ledger integrity
    ledger_path = agni_root / "evidence" / "android" / "Agni-Android-Acceptance-Ledger.csv"
    ledger_summary: dict[str, int] = {}
    if not ledger_path.is_file():
        findings.append({"severity": "error", "code": "QA-07", "detail": "missing acceptance ledger CSV"})
    else:
        with ledger_path.open("r", encoding="utf-8", newline="") as fh:
            rows = list(csv.DictReader(fh))
        if len(rows) != 100:
            findings.append({"severity": "error", "code": "QA-07", "detail": f"expected 100 ledger rows, found {len(rows)}"})
        for row in rows:
            rid = row.get("ID", "")
            status = (row.get("Status") or "").strip()
            ledger_summary[status] = ledger_summary.get(status, 0) + 1
            if status not in VALID_LEDGER_STATUSES:
                findings.append({"severity": "error", "code": "QA-07", "detail": f"{rid}: invalid status {status!r}"})
            if status == "Passed" and not (row.get("Evidence location") or "").strip():
                findings.append({
                    "severity": "error",
                    "code": "QA-07",
                    "detail": f"{rid}: marked Passed with empty Evidence location",
                })

    # Check compiler layers script if present
    layers_ok = True
    layers_output = ""
    layers_script = agni_root / "scripts" / "check_compiler_layers.py"
    if layers_script.is_file():
        proc = subprocess.run(
            [sys.executable, str(layers_script)],
            cwd=str(agni_root),
            capture_output=True,
            text=True,
            timeout=60,
        )
        layers_ok = proc.returncode == 0
        layers_output = (proc.stdout + "\n" + proc.stderr).strip()
        if not layers_ok:
            findings.append({
                "severity": "error",
                "code": "LAYER",
                "detail": f"check_compiler_layers.py failed: {layers_output[:300]}",
            })

    return {
        "agni_branch": agni_branch,
        "packages_branch": pkg_branch,
        "agni_changed_count": len(agni_changed),
        "packages_changed_count": len(pkg_changed),
        "guarded_remediation_hits": guarded_hits,
        "compiler_layers_ok": layers_ok,
        "ledger_status_counts": ledger_summary,
        "findings": findings,
        "passed": not any(f["severity"] == "error" for f in findings),
    }


def main() -> int:
    agni_root = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(r"C:\repos\android-work\agni")
    pkg_root = Path(sys.argv[2]) if len(sys.argv) > 2 else Path(r"C:\repos\android-work\agni-packages")
    report = audit_isolation(agni_root, pkg_root)
    sys.stdout.write(json.dumps(report, indent=2) + "\n")
    return 0 if report["passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
