"""Tests for companion timings detail report and bounded reason histograms."""

import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import perf_gate  # noqa: E402

STANDARD_BUCKETS = (
    "noop_outcome",
    "check_eligibility",
    "snapshot_outcome",
    "summary_outcome",
    "warm_outcome",
)
ALLOWED_BUCKETS = STANDARD_BUCKETS + (
    "check_miss_reason",
    "fn_reuse_miss",
    "warm_ineligible_reason",
    "warm_miss_reason",
)
REQUIRED_DETAIL_KEYS = (
    "schema_version",
    "top_level_stages_ms",
    "nested_stages_ms",
    "exclusive_stages_ms",
    "attempted_stages_ms",
    "adopted_stages_ms",
    "critical_path_stages",
    "retry_count",
    "retries",
    "reason_histograms",
    "memory",
)
STATIC_FILES = (
    ROOT / "src" / "driver" / "NoopProbe.cpp",
    ROOT / "src" / "driver" / "SnapshotPlan.cpp",
    ROOT / "src" / "driver" / "SummaryPlan.cpp",
    ROOT / "src" / "driver" / "FileCheck.cpp",
    ROOT / "src" / "driver" / "FileSession.cpp",
    ROOT / "src" / "cli" / "ProjectBuild.cpp",
)
TIMINGS_WRITERS = (
    ROOT / "src" / "driver" / "FileSession.cpp",
    ROOT / "src" / "driver" / "NoopProbe.cpp",
    ROOT / "src" / "driver" / "CheckedActions.cpp",
    ROOT / "src" / "driver" / "ObjectBuild.cpp",
    ROOT / "src" / "cli" / "ProjectBuild.cpp",
)
RECORD_REASON_RE = re.compile(r'RecordReason\s*\(\s*"([^"]+)"\s*,\s*(.*?)\s*\)', re.DOTALL)
RECORD_RETRY_RE = re.compile(r'RecordRetry\s*\(\s*"([^"]+)"\s*\)')


def _is_static_label_expr(expr):
    """Allow string literals, ternaries of literals, or validated warm/check/fn reason fields."""
    expr = expr.strip()
    if re.fullmatch(r'"[a-z0-9_]+"', expr):
        return True
    if expr in ("warm.m_IneligibleReason", "warm.m_MissReason", "decision.m_Reason"):
        return True
    match = re.fullmatch(r'.+\?\s*"([a-z0-9_]+)"\s*:\s*"([a-z0-9_]+)"', expr, re.DOTALL)
    return bool(match)


def _validate_detail_doc(doc):
    assert isinstance(doc, dict)
    for key in REQUIRED_DETAIL_KEYS:
        assert key in doc, f"missing detail key: {key}"
    assert doc["schema_version"] == "0.2-detail"
    assert isinstance(doc["top_level_stages_ms"], dict)
    assert isinstance(doc["nested_stages_ms"], dict)
    assert isinstance(doc["exclusive_stages_ms"], dict)
    assert isinstance(doc["attempted_stages_ms"], dict)
    assert isinstance(doc["adopted_stages_ms"], dict)
    assert isinstance(doc["retry_count"], int) and not isinstance(doc["retry_count"], bool)
    assert doc["retry_count"] >= 0
    assert isinstance(doc["retries"], dict)
    assert isinstance(doc["memory"], dict)
    for mem_key in ("peak_rss_bytes", "working_set_bytes"):
        assert mem_key in doc["memory"] and isinstance(doc["memory"][mem_key], int)

    for stage, ms in doc["top_level_stages_ms"].items():
        excl = doc["exclusive_stages_ms"].get(stage)
        assert excl is not None, f"missing exclusive duration for {stage}"
        assert 0.0 <= excl <= ms + 1e-9, f"invalid exclusive duration for {stage}: {excl} vs {ms}"

    crit = doc["critical_path_stages"]
    assert isinstance(crit, list)
    for prev, cur in zip(crit, crit[1:]):
        assert prev["ms"] > cur["ms"] or (prev["ms"] == cur["ms"] and prev["stage"] <= cur["stage"])

    hists = doc["reason_histograms"]
    assert isinstance(hists, dict)
    for bucket in STANDARD_BUCKETS:
        assert bucket in hists, f"missing bucket: {bucket}"
    for bucket, counts in hists.items():
        assert isinstance(counts, dict), f"bucket {bucket} must be dict"
        assert len(counts) <= 64, f"bucket {bucket} exceeded 64 categories: {len(counts)}"
        for cat, count in counts.items():
            assert isinstance(cat, str) and re.fullmatch(r"[a-z0-9_]+", cat), f"non-static category {cat!r}"
            assert isinstance(count, int) and not isinstance(count, bool) and count >= 0


class TimingsDetailContractTests(unittest.TestCase):
    def test_schema_02_preserved_in_noop_cpp(self):
        noop_cpp = (ROOT / "src" / "Noop.cpp").read_text(encoding="utf-8")
        self.assertIn('\\"schema_version\\":\\"0.2\\"', noop_cpp)
        self.assertIn('\\"schema_version\\":\\"0.2-detail\\"', noop_cpp)
        self.assertIn("AGNI_INTERNAL_TIMINGS_DETAIL", noop_cpp)
        self.assertIn('.detail.json', noop_cpp)

    def test_bounded_histogram_cap_defined(self):
        noop_hpp = (ROOT / "src" / "Noop.hpp").read_text(encoding="utf-8")
        noop_cpp = (ROOT / "src" / "Noop.cpp").read_text(encoding="utf-8")
        self.assertIn("k_MaxReasonCategories = 64", noop_hpp)
        self.assertIn('counts["other"]', noop_cpp)
        for bucket in STANDARD_BUCKETS:
            self.assertIn(f'"{bucket}"', noop_cpp)

    def test_driver_instrumentation_uses_static_labels_only(self):
        seen_buckets = set()
        seen_retries = set()
        for path in STATIC_FILES:
            text = path.read_text(encoding="utf-8")
            for bucket, cat_expr in RECORD_REASON_RE.findall(text):
                self.assertIn(bucket, ALLOWED_BUCKETS, f"{path}: unexpected bucket {bucket!r}")
                self.assertTrue(_is_static_label_expr(cat_expr), f"{path}: non-static label {cat_expr!r}")
                seen_buckets.add(bucket)
            for reason in RECORD_RETRY_RE.findall(text):
                self.assertTrue(re.fullmatch(r"[a-z0-9_]+", reason), f"{path}: non-static retry {reason!r}")
                seen_retries.add(reason)
        self.assertTrue(set(STANDARD_BUCKETS).issubset(seen_buckets))
        self.assertIn("snapshot_reload", seen_retries)
        for path in TIMINGS_WRITERS:
            self.assertIn("WriteCompanionDetail", path.read_text(encoding="utf-8"), f"missing writer wiring in {path}")
        file_session = (ROOT / "src" / "driver" / "FileSession.cpp").read_text(encoding="utf-8")
        self.assertIn('RecordSessionRetry("summary_stale")', file_session)
        self.assertIn("SaveRetryState()", file_session)
        self.assertIn("RestoreRetryState()", file_session)
        self.assertIn("ClearRetryState()", file_session)
        file_check = (ROOT / "src" / "driver" / "FileCheck.cpp").read_text(encoding="utf-8")
        self.assertIn("BeginAttempt()", file_check)
        self.assertNotIn('RecordRetry("summary_stale")', file_check)


class TimingsDetailLiveTests(unittest.TestCase):
    def _agni_bin(self):
        raw = os.environ.get("AGNI_BIN", "").strip()
        if not raw:
            self.skipTest("AGNI_BIN not set")
        path = Path(raw)
        if not path.is_file():
            self.skipTest(f"AGNI_BIN missing: {path}")
        return path

    def _run_build(self, agni, src, out_exe, cache_dir, timings_path, detail_env):
        env = dict(os.environ)
        env["AGNI_DAEMON"] = "off"
        env["AGNI_CACHE_DIR"] = str(cache_dir)
        if detail_env is None:
            env.pop("AGNI_INTERNAL_TIMINGS_DETAIL", None)
        else:
            env["AGNI_INTERNAL_TIMINGS_DETAIL"] = detail_env
        cmd = [
            str(agni),
            "build",
            str(src),
            "-o",
            str(out_exe),
            "--cache-root",
            str(cache_dir),
            "--debug=none",
            "--timings",
            str(timings_path),
        ]
        res = subprocess.run(cmd, capture_output=True, text=True, timeout=180, env=env)
        self.assertEqual(res.returncode, 0, msg=f"{res.stdout}\n{res.stderr}")
        return json.loads(timings_path.read_text(encoding="utf-8"))

    def _run_check(self, agni, src, cache_dir, timings_path, detail_env):
        env = dict(os.environ)
        env["AGNI_DAEMON"] = "off"
        env["AGNI_CACHE_DIR"] = str(cache_dir)
        if detail_env is None:
            env.pop("AGNI_INTERNAL_TIMINGS_DETAIL", None)
        else:
            env["AGNI_INTERNAL_TIMINGS_DETAIL"] = detail_env
        cmd = [
            str(agni),
            "check",
            str(src),
            "--cache-root",
            str(cache_dir),
            "--timings",
            str(timings_path),
        ]
        res = subprocess.run(cmd, capture_output=True, text=True, timeout=180, env=env)
        self.assertEqual(res.returncode, 0, msg=f"{res.stdout}\n{res.stderr}")
        return json.loads(timings_path.read_text(encoding="utf-8"))

    def test_default_no_sidecar_and_opt_in_detail_report(self):
        agni = self._agni_bin()
        with tempfile.TemporaryDirectory(prefix="agni-timings-detail-") as tmp:
            work = Path(tmp)
            src = work / "main.agni"
            src.write_text("module main;\n\nfn main(): i32 {\n    return 0;\n}\n", encoding="utf-8")
            exe = work / ("main.exe" if os.name == "nt" else "main")
            cache_dir = work / "cache"
            timings = work / "timings.json"
            detail = Path(str(timings) + ".detail.json")

            cold = self._run_build(agni, src, exe, cache_dir, timings, detail_env=None)
            self.assertEqual(cold.get("schema_version"), "0.2")
            perf_gate.validate_counter_map(cold.get("counters"), "default_cold")
            self.assertFalse(detail.exists(), "sidecar must not be written when AGNI_INTERNAL_TIMINGS_DETAIL is unset")

            warm_default = self._run_build(agni, src, exe, cache_dir, timings, detail_env="0")
            self.assertEqual(warm_default.get("schema_version"), "0.2")
            self.assertTrue(warm_default.get("cache_hit"))
            self.assertFalse(detail.exists(), "sidecar must not be written when AGNI_INTERNAL_TIMINGS_DETAIL=0")

            warm_detail = self._run_build(agni, src, exe, cache_dir, timings, detail_env="1")
            self.assertEqual(warm_detail.get("schema_version"), "0.2")
            self.assertTrue(warm_detail.get("cache_hit"))
            perf_gate.validate_counter_map(warm_detail.get("counters"), "detail_warm")
            self.assertTrue(detail.is_file(), "sidecar missing when AGNI_INTERNAL_TIMINGS_DETAIL=1")
            doc = json.loads(detail.read_text(encoding="utf-8"))
            _validate_detail_doc(doc)
            self.assertEqual(doc["reason_histograms"]["noop_outcome"].get("hit"), 1)
            self.assertEqual(doc["reason_histograms"]["check_eligibility"].get("non_check"), 1)

    def test_cold_build_and_check_detail_reports(self):
        agni = self._agni_bin()
        with tempfile.TemporaryDirectory(prefix="agni-timings-detail-cold-") as tmp:
            work = Path(tmp)
            src = work / "main.agni"
            src.write_text("module main;\n\nfn main(): i32 {\n    return 0;\n}\n", encoding="utf-8")
            exe = work / ("main.exe" if os.name == "nt" else "main")
            cold_cache = work / "cold-cache"
            cold_timings = work / "cold.json"
            cold_detail = Path(str(cold_timings) + ".detail.json")

            cold = self._run_build(agni, src, exe, cold_cache, cold_timings, detail_env="1")
            self.assertEqual(cold.get("schema_version"), "0.2")
            self.assertFalse(cold.get("cache_hit"))
            perf_gate.validate_counter_map(cold.get("counters"), "detail_cold")
            self.assertTrue(cold_detail.is_file(), "cold detail sidecar missing")
            cold_doc = json.loads(cold_detail.read_text(encoding="utf-8"))
            _validate_detail_doc(cold_doc)
            self.assertEqual(cold_doc["reason_histograms"]["noop_outcome"].get("miss"), 1)
            self.assertEqual(cold_doc["reason_histograms"]["check_eligibility"].get("non_check"), 1)
            self.assertEqual(cold_doc["reason_histograms"]["warm_outcome"].get("ineligible"), 1)
            self.assertTrue(cold_doc["reason_histograms"]["summary_outcome"])
            self.assertTrue(cold_doc["adopted_stages_ms"])
            self.assertEqual(cold_doc["attempted_stages_ms"], {})
            self.assertEqual(cold_doc["retry_count"], 0)

            check_cache = work / "check-cache"
            check_timings = work / "check.json"
            check_detail = Path(str(check_timings) + ".detail.json")

            check_default = self._run_check(agni, src, check_cache, check_timings, detail_env=None)
            self.assertEqual(check_default.get("schema_version"), "0.2")
            perf_gate.validate_counter_map(check_default.get("counters"), "check_default")
            self.assertFalse(check_detail.exists(), "check sidecar must not be written when unset")

            check_on = self._run_check(agni, src, check_cache, check_timings, detail_env="1")
            self.assertEqual(check_on.get("schema_version"), "0.2")
            perf_gate.validate_counter_map(check_on.get("counters"), "check_detail")
            self.assertTrue(check_detail.is_file(), "check detail sidecar missing")
            check_doc = json.loads(check_detail.read_text(encoding="utf-8"))
            _validate_detail_doc(check_doc)
            self.assertEqual(check_doc["reason_histograms"]["check_eligibility"].get("check_command"), 1)
            self.assertEqual(check_doc["reason_histograms"]["noop_outcome"].get("skipped_check"), 1)
            self.assertTrue(check_doc["check_cache"]["exact_hits"] >= 1 or check_doc["reason_histograms"]["summary_outcome"])


if __name__ == "__main__":
    unittest.main()
