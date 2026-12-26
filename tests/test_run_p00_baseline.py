"""Unit tests for scripts/run_p00_baseline.py."""
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import run_p00_baseline as runner  # noqa: E402


class TestRunP00Baseline(unittest.TestCase):
    def _make_fake_repo(self, root: Path, scripts=("perf_gate.py", "benchmark_builds.py", "benchmark_runtime.py")):
        scripts_dir = root / "scripts"
        scripts_dir.mkdir(parents=True, exist_ok=True)
        for name in scripts:
            (scripts_dir / name).write_text("# stub\n", encoding="utf-8")

    def test_build_plan_smoke_and_aa(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            self._make_fake_repo(tmp_path)
            smoke_plan = runner.build_plan(
                baseline_agni=tmp_path / "agni.exe",
                candidate_agni=tmp_path / "agni.exe",
                work_dir=tmp_path / "work",
                out_dir=tmp_path / "out",
                mode="smoke",
                samples=3,
                cpu=0,
                repo_root=tmp_path,
            )
            by_id = {step["id"]: step for step in smoke_plan}
            self.assertIn("perf_gate_counters", by_id)
            self.assertIn("perf_gate_timed", by_id)
            self.assertIn("builds_dev_o0_debug_full", by_id)
            self.assertIn("builds_rel_o2_debug_none", by_id)
            self.assertIn("builds_vortex_build", by_id)
            self.assertIn("builds_vortex_test", by_id)
            self.assertIn("checks_classic_10k", by_id)
            self.assertIn("runtime_all", by_id)
            self.assertIn("runtime_aggregates", by_id)
            self.assertIn("runtime_simd", by_id)

            dev_cmd = by_id["builds_dev_o0_debug_full"]["command"]
            self.assertIn("10k", dev_cmd)
            self.assertNotIn("10k,100k", dev_cmd)
            self.assertIn("full,full", dev_cmd)
            self.assertIn("O0", dev_cmd)

            rel_cmd = by_id["builds_rel_o2_debug_none"]["command"]
            self.assertIn("10k", rel_cmd)
            self.assertIn("none,none", rel_cmd)
            self.assertIn("O2", rel_cmd)

            vortex_cmd = by_id["builds_vortex_build"]["command"]
            self.assertIn("one-body,new-instance", vortex_cmd)
            self.assertIn("--agni-counters", vortex_cmd)

            vtest_cmd = by_id["builds_vortex_test"]["command"]
            self.assertIn("test-body", vtest_cmd)

            self.assertTrue(by_id["perf_gate_counters"]["script_exists"])
            self.assertFalse(by_id["checks_classic_10k"]["script_exists"])

            rt_cmd = by_id["runtime_simd"]["command"]
            self.assertIn("--cpu", rt_cmd)
            self.assertIn("0", rt_cmd)
            self.assertIn("simd", rt_cmd)

            full_plan = runner.build_plan(
                baseline_agni=tmp_path / "base.exe",
                candidate_agni=tmp_path / "cand.exe",
                work_dir=tmp_path / "work",
                out_dir=tmp_path / "out",
                mode="full",
                samples=15,
                cpu=2,
                repo_root=tmp_path,
            )
            full_by_id = {step["id"]: step for step in full_plan}
            self.assertIn("10k,100k", full_by_id["builds_dev_o0_debug_full"]["command"])
            self.assertIn("10k,100k", full_by_id["builds_rel_o2_debug_none"]["command"])
            self.assertIn("2", full_by_id["runtime_all"]["command"])
            self.assertIn("15", full_by_id["perf_gate_timed"]["command"])

    def test_runtime_samples_clamped(self):
        self.assertEqual(runner.clamp_runtime_samples(1), 3)
        self.assertEqual(runner.clamp_runtime_samples(15), 15)
        self.assertEqual(runner.clamp_runtime_samples(99), 31)

    def test_default_samples_by_mode(self):
        self.assertEqual(runner.default_samples("smoke"), 3)
        self.assertEqual(runner.default_samples("aa"), 15)
        self.assertEqual(runner.default_samples("full"), 15)

    def test_host_inventory_fields(self):
        inv = runner.collect_host_inventory(repo_root=ROOT)
        for key in (
            "git_head",
            "git_branch",
            "git_dirty",
            "os",
            "platform",
            "machine",
            "python",
            "cpu_model",
            "logical_cores",
            "physical_cores",
            "ram_bytes",
            "clang_version",
            "llvm_version",
        ):
            self.assertIn(key, inv)
        self.assertIsInstance(inv["logical_cores"], int)
        self.assertGreater(inv["logical_cores"], 0)
        self.assertIsInstance(inv["git_head"], str)
        self.assertEqual(len(inv["git_head"]), 40)

    def test_external_repo_audit_marks_missing_and_git_repo(self):
        with tempfile.TemporaryDirectory() as tmp:
            ext = Path(tmp)
            present = ext / "grain"
            present.mkdir()
            not_git = ext / "kiln"
            not_git.mkdir()

            def fake_run_text(cmd, cwd=None, timeout=30):
                target = Path(cmd[2])
                if target == present and "rev-parse" in cmd:
                    return 0, "a" * 40, ""
                if target == present and "status" in cmd:
                    return 0, " M foo.agni", ""
                return 128, "", "not a git repository"

            with mock.patch.object(runner, "run_text", side_effect=fake_run_text):
                repos = runner.audit_external_repos(
                    external_root=ext,
                    repo_specs=(("grain", "grain"), ("kiln", "kiln"), ("veyl", "veyl")),
                )
            by_name = {r["name"]: r for r in repos}
            self.assertEqual(by_name["grain"]["status"], "ok")
            self.assertEqual(by_name["grain"]["commit"], "a" * 40)
            self.assertTrue(by_name["grain"]["dirty"])
            self.assertEqual(by_name["kiln"]["status"], "not-a-git-repo")
            self.assertIsNone(by_name["kiln"]["commit"])
            self.assertEqual(by_name["veyl"]["status"], "missing")
            self.assertFalse(by_name["veyl"]["present"])

    def test_dry_run_writes_summary_and_report_with_missing_cells(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            fake_repo = tmp_path / "repo"
            self._make_fake_repo(fake_repo, scripts=("perf_gate.py", "benchmark_builds.py"))
            ext_root = tmp_path / "ext"
            ext_root.mkdir()
            out_dir = tmp_path / "out"
            fake_bin = tmp_path / "missing-agni.exe"

            args = runner.parse_args(
                [
                    "--baseline-agni",
                    str(fake_bin),
                    "--out-dir",
                    str(out_dir),
                    "--mode",
                    "smoke",
                    "--external-root",
                    str(ext_root),
                    "--dry-run",
                ]
            )
            fake_host = {
                "git_head": "b" * 40,
                "git_branch": "main",
                "git_dirty": False,
                "os": "windows",
                "platform": "Windows-11",
                "machine": "AMD64",
                "python": "3.13.0",
                "cpu_model": "Test CPU",
                "logical_cores": 8,
                "physical_cores": 4,
                "ram_bytes": 16 * 1024 ** 3,
                "clang_path": None,
                "clang_version": None,
                "llvm_version": None,
            }
            with mock.patch.object(runner, "collect_host_inventory", return_value=fake_host):
                rc = runner.run(args, repo_root=fake_repo)
            self.assertEqual(rc, 0)

            summary_path = out_dir / "p00-summary.json"
            report_path = out_dir / "p00-report.md"
            self.assertTrue(summary_path.is_file())
            self.assertTrue(report_path.is_file())

            summary = json.loads(summary_path.read_text(encoding="utf-8"))
            self.assertEqual(summary["schema"], runner.SCHEMA)
            self.assertEqual(summary["status"], "dry-run")
            self.assertTrue(summary["dry_run"])
            self.assertEqual(summary["parameters"]["samples"], 3)
            self.assertEqual(summary["parameters"]["cpu"], 0)
            self.assertEqual(summary["parameters"]["baseline_agni"], summary["parameters"]["candidate_agni"])

            missing_ids = {(m["area"], m["id"]) for m in summary["missing_cells"]}
            self.assertIn(("host", "clang_version"), missing_ids)
            self.assertIn(("host", "llvm_version"), missing_ids)
            self.assertIn(("binary", "baseline"), missing_ids)
            self.assertIn(("script", "checks_classic_10k"), missing_ids)
            self.assertIn(("script", "runtime_all"), missing_ids)
            self.assertIn(("external_repo", "grain"), missing_ids)
            self.assertIn(("external_repo", "warp"), missing_ids)

            report = report_path.read_text(encoding="utf-8")
            self.assertIn("# P00 Baseline & A/A Report (smoke)", report)
            self.assertIn("## 1. Run Metadata & Scope", report)
            self.assertIn("## 2. Host & Toolchain Inventory", report)
            self.assertIn("## 3. Step Execution Matrix", report)
            self.assertIn("## 4. Benchmark Metrics Summary", report)
            self.assertIn("## 5. External Repository Audit", report)
            self.assertIn("## 6. Missing Cells & Gaps", report)
            self.assertIn("## 7. Verification & Artifacts", report)
            self.assertIn("checks_classic_10k", report)
            self.assertIn("clang_version", report)
            self.assertIn("grain", report)

    def test_execute_step_skips_missing_script(self):
        step = {
            "id": "checks_classic_10k",
            "group": "checks",
            "script": "scripts/benchmark_checks.py",
            "script_exists": False,
            "command": ["python", "-I", "missing.py"],
            "work_dir": "unused",
            "output_path": None,
            "status": "planned",
            "returncode": None,
            "duration_s": None,
            "reason": None,
            "metrics": None,
            "stdout_tail": "",
            "stderr_tail": "",
        }
        result = runner.execute_step(step, timeout_s=10)
        self.assertEqual(result["status"], "skipped")
        self.assertIn("not present", result["reason"])

    def test_render_report_includes_parsed_build_and_runtime_metrics(self):
        summary = {
            "schema": runner.SCHEMA,
            "mode": "aa",
            "status": "ok",
            "dry_run": False,
            "started_utc": "2026-01-01T00:00:00+00:00",
            "finished_utc": "2026-01-01T00:01:00+00:00",
            "parameters": {
                "baseline_agni": "base",
                "candidate_agni": "cand",
                "sizes": "10k,100k",
                "samples": 15,
                "runtime_samples": 15,
                "cpu": 0,
                "timeout_s": 1800,
                "work_dir": "work",
                "out_dir": "out",
            },
            "host": {
                "git_head": "c" * 40,
                "git_branch": "main",
                "git_dirty": False,
                "os": "windows",
                "platform": "Windows-11",
                "machine": "AMD64",
                "python": "3.13.0",
                "cpu_model": "CPU",
                "logical_cores": 8,
                "physical_cores": 4,
                "ram_bytes": 32 * 1024 ** 3,
                "clang_version": "clang 23",
                "llvm_version": "23.0.0",
            },
            "binaries": {
                "baseline": {"version": "agni 0.9", "sha256": "1" * 64, "capabilities": {"features": ["a"]}},
                "candidate": {"version": "agni 0.9", "sha256": "1" * 64, "capabilities": {"features": ["a"]}},
            },
            "external_repos": [
                {"name": "grain", "path": "C:\\repos\\grain", "present": True, "commit": "d" * 40, "dirty": False, "status": "ok", "reason": None}
            ],
            "steps": [
                {
                    "id": "builds_dev_o0_debug_full",
                    "group": "builds",
                    "script": "scripts/benchmark_builds.py",
                    "script_exists": True,
                    "status": "ok",
                    "duration_s": 12.345,
                    "reason": None,
                    "metrics": {
                        "ab": [
                            {
                                "size": "10k",
                                "opt": "O0",
                                "scenario": "noop",
                                "ratio_median": 1.0012,
                                "cpu_ratio_median": 0.9987,
                                "a_cpu_median_ms": 120.5,
                                "b_cpu_median_ms": 120.7,
                            }
                        ]
                    },
                },
                {
                    "id": "runtime_all",
                    "group": "runtime",
                    "script": "scripts/benchmark_runtime.py",
                    "script_exists": True,
                    "status": "ok",
                    "duration_s": 5.0,
                    "reason": None,
                    "metrics": {
                        "workloads": {
                            "hash": {"agni_median_ms": 42.25},
                        }
                    },
                },
            ],
            "missing_cells": [],
            "counts": {"ok": 2, "failed": 0, "skipped": 0, "planned": 0, "unavailable": 0, "timeout": 0},
        }
        report = runner.render_report_md(summary)
        self.assertIn("CPU ratio `0.9987`", report)
        self.assertIn("`runtime/hash`", report)
        self.assertIn("42.25", report)
        self.assertIn("None. All host fields", report)


if __name__ == "__main__":
    unittest.main()
