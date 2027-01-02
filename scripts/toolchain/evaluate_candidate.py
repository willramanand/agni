"""Deterministic fail-closed portable release eligibility evaluator (W01 / R01 / R22 / R32).

Evaluates per-host portable release candidates against the reviewed release plan
(`cmake/PortableReleasePlan.json`) and immutable candidate descriptors. Every
missing, stale, skipped, canceled, failed, mismatched, dry-run, incomplete, or
unverified required condition holds the affected host.
"""

from __future__ import annotations

import argparse
from datetime import datetime, timezone
import json
from pathlib import Path
import sys
from typing import Any

if __package__ in (None, ""):
    sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from toolchain.candidate_descriptor import (  # noqa: E402
    DEFAULT_PLAN_PATH,
    DescriptorError,
    descriptor_sha256,
    load_release_plan,
    load_strict_json,
    validate_descriptor,
    verify_report_binding,
)

VALID_STATES = frozenset({"PASS", "FAIL", "BLOCKED", "INCONCLUSIVE", "NOT_RUN", "N/A"})
READY_VERDICT = "READY_FOR_AUTHORIZED_PROMOTION"
HOLD_VERDICT = "HOLD"


def _add_hold(reasons: list[dict[str, str]], code: str, detail: str, gate: str = "") -> None:
    entry: dict[str, str] = {"code": code, "detail": detail}
    if gate:
        entry["gate"] = gate
    reasons.append(entry)


def _check_non_empty_failures(report: dict[str, Any], label: str, reasons: list[dict[str, str]]) -> None:
    """Reject reports that exited 0 while still carrying failure records."""
    failures = report.get("failures")
    if isinstance(failures, list) and len(failures) > 0:
        _add_hold(reasons, "non_empty_failures", f"{label}: contains {len(failures)} failure(s) despite exit status", label)
    failed_count = report.get("failed")
    if isinstance(failed_count, int) and failed_count > 0:
        _add_hold(reasons, "nonzero_failed_count", f"{label}: failed={failed_count}", label)


def _evaluate_jobs(
    host_cfg: dict[str, Any],
    bundle: dict[str, Any],
    descriptor: dict[str, Any],
    desc_sha: str,
    reasons: list[dict[str, str]],
) -> None:
    jobs = bundle.get("jobs")
    if not isinstance(jobs, dict):
        _add_hold(reasons, "missing_jobs", "missing required jobs map", "jobs")
        return

    seen_run = descriptor.get("workflowRun")
    for job_name in host_cfg.get("requiredJobs", []):
        job = jobs.get(job_name)
        if not isinstance(job, dict):
            _add_hold(reasons, "missing_required_job", f"required job {job_name!r} is absent", f"job:{job_name}")
            continue
        status = str(job.get("status", "")).lower()
        conclusion = str(job.get("conclusion", "")).lower()
        if status != "completed" or conclusion != "success":
            _add_hold(
                reasons,
                f"job_{conclusion or status or 'incomplete'}",
                f"required job {job_name!r} did not succeed (status={status!r}, conclusion={conclusion!r})",
                f"job:{job_name}",
            )
        if job.get("workflowRun") != seen_run:
            _add_hold(
                reasons,
                "stale_job_run",
                f"required job {job_name!r} workflowRun={job.get('workflowRun')!r} != descriptor {seen_run!r}",
                f"job:{job_name}",
            )
        for err in verify_report_binding(job, descriptor, desc_sha=desc_sha, label=f"job:{job_name}"):
            _add_hold(reasons, "job_binding_mismatch", err, f"job:{job_name}")
        _check_non_empty_failures(job, f"job:{job_name}", reasons)


def _evaluate_consumer_and_deploy(
    host_cfg: dict[str, Any],
    bundle: dict[str, Any],
    descriptor: dict[str, Any],
    desc_sha: str,
    reasons: list[dict[str, str]],
) -> None:
    consumer = bundle.get("consumer")
    if not isinstance(consumer, dict):
        _add_hold(reasons, "missing_consumer_report", "clean consumer report is missing", "R20")
    else:
        for err in verify_report_binding(consumer, descriptor, desc_sha=desc_sha, label="consumer"):
            _add_hold(reasons, "consumer_binding_mismatch", err, "R20")
        _check_non_empty_failures(consumer, "consumer", reasons)
        if consumer.get("status") != "PASS":
            _add_hold(reasons, "consumer_failed", f"consumer status={consumer.get('status')!r}", "R20")
        if consumer.get("offline") is not True or consumer.get("readOnlyToolchain") is not True:
            _add_hold(reasons, "consumer_isolation_unverified", "consumer must verify offline=true and readOnlyToolchain=true", "R20")
        if consumer.get("noFlagDefaultVerified") is not True:
            _add_hold(reasons, "no_flag_default_unverified", "consumer did not prove no-flag default profile selection", "R04")
        tests_discovered = consumer.get("testsDiscovered")
        tests_passed = consumer.get("testsPassed")
        if type(tests_discovered) is not int or tests_discovered < 1:
            _add_hold(reasons, "missing_test_count", f"consumer must discover >=1 test, got {tests_discovered!r}", "R20")
        elif type(tests_passed) is not int or tests_passed < tests_discovered:
            _add_hold(reasons, "consumer_tests_incomplete", f"testsPassed={tests_passed!r} < testsDiscovered={tests_discovered!r}", "R20")
        vendors_verified = set(consumer.get("vendorsVerified", []))
        mandatory_vendors = set(host_cfg.get("_mandatoryVendors", []))
        missing_vendors = sorted(mandatory_vendors - vendors_verified)
        if missing_vendors:
            _add_hold(reasons, "missing_vendor_oracles", f"unverified mandatory vendors: {missing_vendors}", "R07")
        os_floors_passed = set(consumer.get("osFloorsPassed", []))
        required_floors = set(host_cfg.get("osFloors", []))
        missing_floors = sorted(required_floors - os_floors_passed)
        if missing_floors:
            _add_hold(reasons, "missing_os_floors", f"unverified OS floors: {missing_floors}", "R09")

    deploy = bundle.get("deploy")
    if not isinstance(deploy, dict):
        _add_hold(reasons, "missing_deploy_report", "secondary runtime-only deployment report is missing", "R21")
    else:
        for err in verify_report_binding(deploy, descriptor, desc_sha=desc_sha, label="deploy"):
            _add_hold(reasons, "deploy_binding_mismatch", err, "R21")
        _check_non_empty_failures(deploy, "deploy", reasons)
        if deploy.get("status") != "PASS":
            _add_hold(reasons, "deploy_failed", f"deploy status={deploy.get('status')!r}", "R21")
        if deploy.get("toolchainPresent") is not False:
            _add_hold(reasons, "deploy_toolchain_present", "secondary deployment must verify toolchainPresent=false", "R21")


def _evaluate_verifications(
    host_cfg: dict[str, Any],
    bundle: dict[str, Any],
    descriptor: dict[str, Any],
    desc_sha: str,
    reasons: list[dict[str, str]],
) -> None:
    neg = bundle.get("verification")
    if not isinstance(neg, dict):
        _add_hold(reasons, "missing_verification_report", "negative verification report (V01-V20) is missing", "R18")
        return
    for err in verify_report_binding(neg, descriptor, desc_sha=desc_sha, label="verification"):
        _add_hold(reasons, "verification_binding_mismatch", err, "R18")
    _check_non_empty_failures(neg, "verification", reasons)

    cases = neg.get("cases")
    if not isinstance(cases, dict):
        _add_hold(reasons, "malformed_verification_cases", "verification.cases must be a map of Vxx -> record", "R18")
        return

    for vid in host_cfg.get("requiredVerifications", []):
        rec = cases.get(vid)
        if not isinstance(rec, dict):
            _add_hold(reasons, "missing_verification_case", f"required verification case {vid} missing", vid)
            continue
        st = rec.get("status")
        if st != "PASS":
            _add_hold(reasons, "verification_not_pass", f"{vid} status={st!r} (required PASS)", vid)


def _evaluate_benchmarks(
    plan: dict[str, Any],
    bundle: dict[str, Any],
    descriptor: dict[str, Any],
    desc_sha: str,
    reasons: list[dict[str, str]],
) -> None:
    bench = bundle.get("benchmarks")
    if not isinstance(bench, dict):
        _add_hold(reasons, "missing_benchmark_report", "benchmark report (B01-B20) is missing", "R23")
        return
    for err in verify_report_binding(bench, descriptor, desc_sha=desc_sha, label="benchmarks"):
        _add_hold(reasons, "benchmark_binding_mismatch", err, "R23")
    _check_non_empty_failures(bench, "benchmarks", reasons)

    results = bench.get("results")
    if not isinstance(results, dict):
        _add_hold(reasons, "malformed_benchmark_results", "benchmarks.results must be a map of Bxx -> record", "R23")
        return

    policy = plan.get("benchmarkPolicy", {})
    for bid in policy.get("hardGates", []):
        rec = results.get(bid)
        if not isinstance(rec, dict):
            _add_hold(reasons, "missing_hard_benchmark", f"required hard benchmark {bid} missing", bid)
            continue
        st = rec.get("status")
        if st != "PASS":
            _add_hold(reasons, "hard_benchmark_not_pass", f"hard gate {bid} status={st!r} (required PASS)", bid)
        if bid == "B17":
            trace_present = rec.get("traceCaptured") is True
            self_test_ok = rec.get("collectorSelfTestPassed") is True
            violations = rec.get("violations")
            if not trace_present or not self_test_ok or violations != 0:
                _add_hold(
                    reasons,
                    "b17_trace_incomplete",
                    f"B17 requires traceCaptured=true, collectorSelfTestPassed=true, violations=0 "
                    f"(got trace={trace_present}, selfTest={self_test_ok}, violations={violations!r})",
                    "B17",
                )
        if bid == "B20":
            sources = set(rec.get("evaluatedSources", []))
            want_sources = set(policy.get("b20RequiredSources", []))
            missing_src = sorted(want_sources - sources)
            if missing_src:
                _add_hold(
                    reasons,
                    "b20_incomplete_sources",
                    f"B20 missing required tail sources: {missing_src}",
                    "B20",
                )

    for bid in policy.get("advisoryTargets", []):
        rec = results.get(bid)
        if not isinstance(rec, dict):
            _add_hold(reasons, "missing_advisory_benchmark", f"advisory target {bid} missing actual measurement", bid)
            continue
        st = rec.get("status")
        if st == "PASS":
            continue
        if st == "FAIL":
            if not (rec.get("dispositionApproved") is True and rec.get("owner") and rec.get("reviewer")):
                _add_hold(
                    reasons,
                    "advisory_miss_unreviewed",
                    f"advisory target {bid} missed budget without approved disposition, owner, and reviewer",
                    bid,
                )
        else:
            _add_hold(reasons, "advisory_incomplete", f"advisory target {bid} status={st!r}", bid)


def _evaluate_trust_and_release_checks(
    host_cfg: dict[str, Any],
    bundle: dict[str, Any],
    descriptor: dict[str, Any],
    desc_sha: str,
    reasons: list[dict[str, str]],
) -> None:
    trust = bundle.get("trust")
    if not isinstance(trust, dict):
        _add_hold(reasons, "missing_trust_report", "trust/SBOM/redistribution report is missing", "R27")
    else:
        for err in verify_report_binding(trust, descriptor, desc_sha=desc_sha, label="trust"):
            _add_hold(reasons, "trust_binding_mismatch", err, "R27")
        _check_non_empty_failures(trust, "trust", reasons)
        if trust.get("signatureVerified") is not True:
            _add_hold(reasons, "signature_unverified", "independent archive signature verification did not pass", "R28")
        if trust.get("sbomVerified") is not True:
            _add_hold(reasons, "sbom_unverified", "SBOM verification did not pass", "R27")
        if trust.get("redistributionApproved") is not True or not trust.get("redistributionReviewer"):
            _add_hold(reasons, "redistribution_unapproved", "redistribution review approval and reviewer required", "R27")

    r_checks = bundle.get("releaseChecks")
    if not isinstance(r_checks, dict):
        _add_hold(reasons, "missing_release_checks", "releaseChecks map (R01-R32) is missing", "R32")
        return
    for rid in host_cfg.get("requiredReleaseChecks", []):
        if rid == "R32":
            # R32 is derived from preceding rows; never circularly self-attested.
            continue
        rec = r_checks.get(rid)
        if not isinstance(rec, dict) or rec.get("status") != "PASS":
            st = rec.get("status") if isinstance(rec, dict) else "MISSING"
            _add_hold(reasons, "release_check_not_pass", f"{rid} status={st!r} (required PASS)", rid)


def evaluate_release(
    *,
    plan: dict[str, Any],
    release_record: dict[str, Any],
    allow_synthetic: bool = False,
) -> dict[str, Any]:
    """Evaluate a release record containing candidate descriptors and per-host evidence bundles."""
    required_hosts = list(plan.get("requiredHosts", []))
    if not required_hosts:
        raise DescriptorError("release plan has empty requiredHosts")

    expected_commit = release_record.get("sourceCommit")
    expected_version = release_record.get("releaseVersion")
    descriptors = release_record.get("descriptors", {})
    bundles = release_record.get("hosts", {})
    published_assets = release_record.get("publishedAssets", [])

    # Detect duplicate filenames / slugs across published assets or descriptors.
    asset_names: list[str] = []
    if isinstance(published_assets, list):
        for item in published_assets:
            if isinstance(item, str):
                asset_names.append(item)
            elif isinstance(item, dict) and isinstance(item.get("filename"), str):
                asset_names.append(item["filename"])
    duplicate_assets = sorted({n for n in asset_names if asset_names.count(n) > 1})

    host_verdicts: dict[str, Any] = {}
    qualified_portable_archives: list[str] = []

    for profile in required_hosts:
        host_cfg = dict(plan["hosts"][profile])
        host_cfg["_mandatoryVendors"] = list(plan.get("mandatoryVendors", []))
        reasons: list[dict[str, str]] = []

        if duplicate_assets:
            _add_hold(reasons, "duplicate_asset_slug", f"duplicate release asset filename(s): {duplicate_assets}", "R19")

        desc = descriptors.get(profile) if isinstance(descriptors, dict) else None
        if not isinstance(desc, dict):
            _add_hold(
                reasons,
                "missing_portable_archive",
                f"no portable candidate descriptor supplied for required host {profile}",
                "R01",
            )
            host_verdicts[profile] = {
                "profile": profile,
                "host": host_cfg["host"],
                "verdict": HOLD_VERDICT,
                "descriptorSha256": None,
                "archiveSha256": None,
                "holdReasons": reasons,
            }
            continue

        desc_errors = validate_descriptor(
            desc,
            plan=plan,
            expected_source_commit=expected_commit,
            expected_version=expected_version,
            allow_synthetic=allow_synthetic,
        )
        for e in desc_errors:
            _add_hold(reasons, "invalid_descriptor", e, "R02")

        desc_sha = descriptor_sha256(desc)
        arc_sha = desc.get("archive", {}).get("sha256") if isinstance(desc.get("archive"), dict) else None

        bundle = bundles.get(profile) if isinstance(bundles, dict) else None
        if not isinstance(bundle, dict):
            _add_hold(reasons, "missing_host_evidence", f"no qualification evidence bundle for {profile}", "R01")
        else:
            if not desc_errors:
                _evaluate_jobs(host_cfg, bundle, desc, desc_sha, reasons)
                _evaluate_consumer_and_deploy(host_cfg, bundle, desc, desc_sha, reasons)
                _evaluate_verifications(host_cfg, bundle, desc, desc_sha, reasons)
                _evaluate_benchmarks(plan, bundle, desc, desc_sha, reasons)
                _evaluate_trust_and_release_checks(host_cfg, bundle, desc, desc_sha, reasons)

        verdict = READY_VERDICT if not reasons else HOLD_VERDICT
        if verdict == READY_VERDICT:
            qualified_portable_archives.append(desc["archive"]["filename"])
        host_verdicts[profile] = {
            "profile": profile,
            "host": host_cfg["host"],
            "verdict": verdict,
            "descriptorSha256": desc_sha,
            "archiveFilename": desc.get("archive", {}).get("filename") if isinstance(desc.get("archive"), dict) else None,
            "archiveSha256": arc_sha,
            "holdReasons": reasons,
        }

    all_ready = all(v["verdict"] == READY_VERDICT for v in host_verdicts.values())
    return {
        "schema": 1,
        "evaluatedUtc": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "releaseVersion": expected_version,
        "sourceCommit": expected_commit,
        "syntheticMode": allow_synthetic,
        "initiativeVerdict": READY_VERDICT if all_ready else HOLD_VERDICT,
        "qualifiedPortableArchives": qualified_portable_archives,
        "qualifiedCount": len(qualified_portable_archives),
        "requiredCount": len(required_hosts),
        "hosts": host_verdicts,
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--plan", type=Path, default=DEFAULT_PLAN_PATH)
    parser.add_argument("--release-record", type=Path, required=True)
    parser.add_argument("--out", type=Path, default=None)
    parser.add_argument("--allow-synthetic", action="store_true", help="Unit-test only: accept synthetic=true fixtures")
    parser.add_argument("--require-host", action="append", default=[], help="Fail exit code unless this host is READY")
    args = parser.parse_args(argv)
    try:
        plan = load_release_plan(args.plan)
        record = load_strict_json(args.release_record)
        decision = evaluate_release(plan=plan, release_record=record, allow_synthetic=args.allow_synthetic)
    except DescriptorError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2

    text = json.dumps(decision, indent=2, sort_keys=True) + "\n"
    if args.out:
        args.out.parent.mkdir(parents=True, exist_ok=True)
        args.out.write_text(text, encoding="utf-8", newline="\n")
    else:
        print(text, end="")

    if args.require_host:
        for h in args.require_host:
            hv = decision["hosts"].get(h)
            if not hv or hv["verdict"] != READY_VERDICT:
                return 1
        return 0
    return 0 if decision["initiativeVerdict"] == READY_VERDICT else 1


if __name__ == "__main__":
    raise SystemExit(main())
