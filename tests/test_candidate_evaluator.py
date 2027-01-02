"""Unit tests for W01 candidate descriptor & fail-closed release evaluator (R01 / R02 / R22)."""

from __future__ import annotations

import copy
import json
from pathlib import Path
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))

from toolchain.candidate_descriptor import (  # noqa: E402
    DEFAULT_PLAN_PATH,
    DescriptorError,
    descriptor_sha256,
    load_release_plan,
    parse_strict_json,
    requirements_sha256,
    validate_descriptor,
)
from toolchain.evaluate_candidate import (  # noqa: E402
    HOLD_VERDICT,
    READY_VERDICT,
    evaluate_release,
)


def _synthetic_descriptor(plan: dict, profile: str, *, version: str = "0.22.0", commit: str = "a" * 40) -> dict:
    cfg = plan["hosts"][profile]
    return {
        "schema": 1,
        "releaseVersion": version,
        "sourceCommit": commit,
        "workflowRun": "99999999-1",
        "flavor": "portable",
        "host": cfg["host"],
        "profile": cfg["profile"],
        "triple": cfg["triple"],
        "runtimeAbi": cfg["runtimeAbi"],
        "archive": {
            "filename": cfg["archivePattern"].format(version=version),
            "bytes": 180_000_000,
            "sha256": "1" * 64,
        },
        "compilerSha256": "2" * 64,
        "toolchainManifestSha256": "3" * 64,
        "hostInventorySha256": "4" * 64,
        "sdkManifestSha256": "5" * 64,
        "sdkInventorySha256": "6" * 64,
        "recipeSha256": "7" * 64,
        "requirementsSha256": requirements_sha256(plan, profile),
        "synthetic": True,
    }


def _synthetic_host_bundle(plan: dict, profile: str, desc: dict) -> dict:
    cfg = plan["hosts"][profile]
    dsha = descriptor_sha256(desc)
    asha = desc["archive"]["sha256"]
    commit = desc["sourceCommit"]
    bind = {
        "descriptorSha256": dsha,
        "archiveSha256": asha,
        "sourceCommit": commit,
        "profile": profile,
    }
    jobs = {
        name: {**bind, "status": "completed", "conclusion": "success", "workflowRun": desc["workflowRun"]}
        for name in cfg["requiredJobs"]
    }
    cases = {vid: {"status": "PASS"} for vid in cfg["requiredVerifications"]}
    policy = plan["benchmarkPolicy"]
    bench_results: dict[str, dict] = {}
    for bid in policy["hardGates"]:
        rec: dict = {"status": "PASS"}
        if bid == "B17":
            rec.update({"traceCaptured": True, "collectorSelfTestPassed": True, "violations": 0})
        if bid == "B20":
            rec["evaluatedSources"] = list(policy["b20RequiredSources"])
        bench_results[bid] = rec
    for bid in policy["advisoryTargets"]:
        bench_results[bid] = {"status": "PASS"}
    r_checks = {rid: {"status": "PASS"} for rid in cfg["requiredReleaseChecks"] if rid != "R32"}
    return {
        "jobs": jobs,
        "consumer": {
            **bind,
            "status": "PASS",
            "offline": True,
            "readOnlyToolchain": True,
            "noFlagDefaultVerified": True,
            "testsDiscovered": 3,
            "testsPassed": 3,
            "vendorsVerified": list(plan["mandatoryVendors"]),
            "osFloorsPassed": list(cfg["osFloors"]),
        },
        "deploy": {
            **bind,
            "status": "PASS",
            "toolchainPresent": False,
        },
        "verification": {
            **bind,
            "cases": cases,
        },
        "benchmarks": {
            **bind,
            "results": bench_results,
        },
        "trust": {
            **bind,
            "signatureVerified": True,
            "sbomVerified": True,
            "redistributionApproved": True,
            "redistributionReviewer": "synthetic-test-reviewer",
        },
        "releaseChecks": r_checks,
    }


def _complete_synthetic_record(plan: dict) -> dict:
    version = "0.22.0"
    commit = "a" * 40
    descriptors = {}
    hosts = {}
    assets = []
    for profile in plan["requiredHosts"]:
        desc = _synthetic_descriptor(plan, profile, version=version, commit=commit)
        descriptors[profile] = desc
        hosts[profile] = _synthetic_host_bundle(plan, profile, desc)
        assets.append(desc["archive"]["filename"])
    return {
        "releaseVersion": version,
        "sourceCommit": commit,
        "publishedAssets": assets,
        "descriptors": descriptors,
        "hosts": hosts,
    }


class CandidateEvaluatorTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.plan = load_release_plan(DEFAULT_PLAN_PATH)

    def test_v0_21_0_legacy_only_release_qualifies_zero_portable_archives(self) -> None:
        v21 = self.plan["baselineRelease"]
        record = {
            "releaseVersion": v21["version"],
            "sourceCommit": v21["sourceCommit"],
            "publishedAssets": list(v21["assets"].keys()),
            "descriptors": {},
            "hosts": {},
        }
        decision = evaluate_release(plan=self.plan, release_record=record)
        self.assertEqual(decision["initiativeVerdict"], HOLD_VERDICT)
        self.assertEqual(decision["qualifiedCount"], 0)
        self.assertEqual(decision["qualifiedPortableArchives"], [])
        for profile in self.plan["requiredHosts"]:
            self.assertEqual(decision["hosts"][profile]["verdict"], HOLD_VERDICT)
            codes = {r["code"] for r in decision["hosts"][profile]["holdReasons"]}
            self.assertIn("missing_portable_archive", codes)

    def test_synthetic_fixture_passes_only_in_synthetic_mode(self) -> None:
        record = _complete_synthetic_record(self.plan)
        # Real release mode MUST reject synthetic=true fixtures.
        real = evaluate_release(plan=self.plan, release_record=record, allow_synthetic=False)
        self.assertEqual(real["initiativeVerdict"], HOLD_VERDICT)
        self.assertEqual(real["qualifiedCount"], 0)
        # Unit-test synthetic mode accepts the complete fixture.
        unit = evaluate_release(plan=self.plan, release_record=record, allow_synthetic=True)
        self.assertEqual(unit["initiativeVerdict"], READY_VERDICT)
        self.assertEqual(unit["qualifiedCount"], 3)

    def test_missing_one_archive_holds_affected_host_and_initiative(self) -> None:
        record = _complete_synthetic_record(self.plan)
        del record["descriptors"]["windows-x64-gnu"]
        decision = evaluate_release(plan=self.plan, release_record=record, allow_synthetic=True)
        self.assertEqual(decision["initiativeVerdict"], HOLD_VERDICT)
        self.assertEqual(decision["hosts"]["linux-x64"]["verdict"], READY_VERDICT)
        self.assertEqual(decision["hosts"]["linux-arm64"]["verdict"], READY_VERDICT)
        self.assertEqual(decision["hosts"]["windows-x64-gnu"]["verdict"], HOLD_VERDICT)

    def test_duplicate_slug_holds_all_hosts(self) -> None:
        record = _complete_synthetic_record(self.plan)
        record["publishedAssets"].append(record["publishedAssets"][0])
        decision = evaluate_release(plan=self.plan, release_record=record, allow_synthetic=True)
        self.assertEqual(decision["initiativeVerdict"], HOLD_VERDICT)
        self.assertEqual(decision["qualifiedCount"], 0)

    def test_canceled_deployment_and_skipped_job_hold(self) -> None:
        record = _complete_synthetic_record(self.plan)
        record["hosts"]["linux-x64"]["jobs"]["deploy"]["conclusion"] = "cancelled"
        record["hosts"]["linux-arm64"]["jobs"]["consumer"]["conclusion"] = "skipped"
        decision = evaluate_release(plan=self.plan, release_record=record, allow_synthetic=True)
        self.assertEqual(decision["hosts"]["linux-x64"]["verdict"], HOLD_VERDICT)
        self.assertEqual(decision["hosts"]["linux-arm64"]["verdict"], HOLD_VERDICT)
        self.assertEqual(decision["hosts"]["windows-x64-gnu"]["verdict"], READY_VERDICT)

    def test_wrong_source_sha_holds(self) -> None:
        record = _complete_synthetic_record(self.plan)
        record["descriptors"]["linux-x64"]["sourceCommit"] = "b" * 40
        decision = evaluate_release(plan=self.plan, release_record=record, allow_synthetic=True)
        self.assertEqual(decision["hosts"]["linux-x64"]["verdict"], HOLD_VERDICT)

    def test_compiler_digest_substituted_for_archive_digest_rejected(self) -> None:
        record = _complete_synthetic_record(self.plan)
        desc = record["descriptors"]["linux-x64"]
        desc["archive"]["sha256"] = desc["compilerSha256"]
        errs = validate_descriptor(desc, plan=self.plan, allow_synthetic=True)
        self.assertTrue(any("compilerSha256" in e for e in errs), errs)

    def test_stale_consumer_run_rejected(self) -> None:
        record = _complete_synthetic_record(self.plan)
        record["hosts"]["linux-x64"]["consumer"]["descriptorSha256"] = "f" * 64
        decision = evaluate_release(plan=self.plan, release_record=record, allow_synthetic=True)
        self.assertEqual(decision["hosts"]["linux-x64"]["verdict"], HOLD_VERDICT)

    def test_dry_run_output_rejected(self) -> None:
        record = _complete_synthetic_record(self.plan)
        record["hosts"]["linux-x64"]["consumer"]["dryRun"] = True
        decision = evaluate_release(plan=self.plan, release_record=record, allow_synthetic=True)
        self.assertEqual(decision["hosts"]["linux-x64"]["verdict"], HOLD_VERDICT)

    def test_absent_b17_trace_rejected(self) -> None:
        record = _complete_synthetic_record(self.plan)
        record["hosts"]["linux-x64"]["benchmarks"]["results"]["B17"]["traceCaptured"] = False
        decision = evaluate_release(plan=self.plan, release_record=record, allow_synthetic=True)
        self.assertEqual(decision["hosts"]["linux-x64"]["verdict"], HOLD_VERDICT)

    def test_missing_test_count_rejected(self) -> None:
        record = _complete_synthetic_record(self.plan)
        record["hosts"]["linux-x64"]["consumer"]["testsDiscovered"] = 0
        decision = evaluate_release(plan=self.plan, release_record=record, allow_synthetic=True)
        self.assertEqual(decision["hosts"]["linux-x64"]["verdict"], HOLD_VERDICT)

    def test_incomplete_b20_sources_rejected(self) -> None:
        record = _complete_synthetic_record(self.plan)
        record["hosts"]["linux-x64"]["benchmarks"]["results"]["B20"]["evaluatedSources"].remove("B19")
        decision = evaluate_release(plan=self.plan, release_record=record, allow_synthetic=True)
        self.assertEqual(decision["hosts"]["linux-x64"]["verdict"], HOLD_VERDICT)

    def test_non_empty_failure_list_rejected_despite_pass_status(self) -> None:
        record = _complete_synthetic_record(self.plan)
        record["hosts"]["linux-x64"]["verification"]["failures"] = ["V03 unicode failed"]
        decision = evaluate_release(plan=self.plan, release_record=record, allow_synthetic=True)
        self.assertEqual(decision["hosts"]["linux-x64"]["verdict"], HOLD_VERDICT)

    def test_duplicate_json_key_rejected(self) -> None:
        with self.assertRaises(DescriptorError):
            parse_strict_json('{"schema": 1, "schema": 1}', label="dup")

    def test_advisory_miss_requires_reviewed_disposition(self) -> None:
        record = _complete_synthetic_record(self.plan)
        b13 = record["hosts"]["linux-x64"]["benchmarks"]["results"]["B13"]
        b13["status"] = "FAIL"
        d1 = evaluate_release(plan=self.plan, release_record=record, allow_synthetic=True)
        self.assertEqual(d1["hosts"]["linux-x64"]["verdict"], HOLD_VERDICT)
        b13.update({"dispositionApproved": True, "owner": "release-eng", "reviewer": "perf-lead"})
        d2 = evaluate_release(plan=self.plan, release_record=record, allow_synthetic=True)
        self.assertEqual(d2["hosts"]["linux-x64"]["verdict"], READY_VERDICT)


if __name__ == "__main__":
    unittest.main()
