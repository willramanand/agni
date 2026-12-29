"""End-to-end verification of I09 public demonstrations and Drill D12 export validation."""

from __future__ import annotations

import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

REPO_ROOT = Path(__file__).resolve().parents[1]
CAND_AGNI = Path(os.environ.get("AGNI_BIN", REPO_ROOT / "build-release" / ("agni.exe" if sys.platform == "win32" else "agni")))
PUBLIC_ROOT = REPO_ROOT / "benchmarks" / "public"
sys.path.insert(0, str(REPO_ROOT / "scripts"))
from perf_compare.export import export_public_bundle, scan_for_private_leaks  # noqa: E402
from perf_compare.stats import summarize_samples  # noqa: E402


def _run_agni(cwd: Path, args: list[str]) -> subprocess.CompletedProcess[str]:
    env = dict(os.environ)
    env["AGNI_NO_DAEMON"] = "1"
    return subprocess.run([str(CAND_AGNI), *args], cwd=str(cwd), capture_output=True, text=True, env=env, timeout=180)


class PublicDemosAndExportTests(unittest.TestCase):
    def setUp(self) -> None:
        if not CAND_AGNI.is_file():
            self.skipTest(f"candidate compiler missing: {CAND_AGNI}")
        self.tmp = Path(tempfile.mkdtemp(prefix="agni-i09-test-"))

    def tearDown(self) -> None:
        shutil.rmtree(self.tmp, ignore_errors=True)

    def test_all_three_public_demos_positive_and_negative_cases(self) -> None:
        manifest = json.loads((PUBLIC_ROOT / "manifest.json").read_text(encoding="utf-8"))
        self.assertEqual(manifest["schema"], "agni-public-demos/1")
        self.assertEqual(len(manifest["demos"]), 3)

        # Copy each demo into clean temp workspace so repo stays clean of .agni/build artifacts!
        # 1. jsonl_filter
        d1 = self.tmp / "jsonl_filter"
        shutil.copytree(PUBLIC_ROOT / "demos" / "jsonl_filter", d1)
        p_t1 = _run_agni(d1, ["test"])
        self.assertEqual(p_t1.returncode, 0, p_t1.stdout + p_t1.stderr)
        p_v1 = _run_agni(d1, ["run", "--", "data/sample.jsonl"])
        self.assertEqual(p_v1.returncode, 0, p_v1.stdout + p_v1.stderr)
        self.assertIn("MATCHED_COUNT=2", p_v1.stdout)
        self.assertIn("RECORD:id=2:status=503:latency_ms=110", p_v1.stdout)
        self.assertIn("RECORD:id=3:status=200:latency_ms=275", p_v1.stdout)
        # Negative case: malformed row
        p_bad1 = _run_agni(d1, ["run", "--", "data/malformed.jsonl"])
        self.assertEqual(p_bad1.returncode, 1, p_bad1.stdout + p_bad1.stderr)
        self.assertIn("JSONL_PARSE_ERROR:line=2:", p_bad1.stderr)

        # 2. private_vs_public
        d2 = self.tmp / "private_vs_public"
        shutil.copytree(PUBLIC_ROOT / "demos" / "private_vs_public", d2)
        p_t2 = _run_agni(d2, ["test"])
        self.assertEqual(p_t2.returncode, 0, p_t2.stdout + p_t2.stderr)
        p_r2 = _run_agni(d2, ["run"])
        self.assertEqual(p_r2.returncode, 0, p_r2.stdout + p_r2.stderr)
        self.assertIn("QUOTE:subtotal=10000:total=10825", p_r2.stdout)

        # 3. gameplay_rule (clean-room restart path + incompatible layout refusal)
        d3 = self.tmp / "gameplay_rule"
        shutil.copytree(PUBLIC_ROOT / "demos" / "gameplay_rule", d3)
        p_t3 = _run_agni(d3, ["test"])
        self.assertEqual(p_t3.returncode, 0, p_t3.stdout + p_t3.stderr)
        p_ok3 = _run_agni(d3, ["run"])
        self.assertEqual(p_ok3.returncode, 0, p_ok3.stdout + p_ok3.stderr)
        self.assertIn("SCENE_OK:mode=restart-path:layout=1:tick=11:energy=45", p_ok3.stdout)
        p_bad3 = _run_agni(d3, ["run", "--", "--incompatible-layout"])
        self.assertEqual(p_bad3.returncode, 3, p_bad3.stdout + p_bad3.stderr)
        self.assertIn("LAYOUT_REFUSED:scene_layout=1:expected=2:action=restart-required", p_bad3.stderr)

    def test_drill_d12_exported_data_integrity_and_canary_rejection(self) -> None:
        index = json.loads((PUBLIC_ROOT / "data" / "latest.json").read_text(encoding="utf-8"))
        self.assertEqual(index["schema"], "agni-public-benchmarks-index/1")
        for run in index["runs"]:
            rdir = PUBLIC_ROOT / "data" / run["dir"]
            manifest = json.loads((rdir / "manifest.json").read_text(encoding="utf-8"))
            summary = json.loads((rdir / "summary.json").read_text(encoding="utf-8"))
            samples = [
                json.loads(line)
                for line in (rdir / "samples.ndjson").read_text(encoding="utf-8").splitlines()
                if line.strip()
            ]
            # Zero private path leaks
            self.assertEqual(scan_for_private_leaks({"m": manifest, "s": summary, "r": samples}), [])
            # Recomputed summary matches exported summary at full precision for medians!
            recomputed = summarize_samples(samples, bootstrap_resamples=200)
            self.assertEqual(recomputed["total_samples"], summary["total_samples"])
            self.assertEqual(len(recomputed["groups"]), len(summary["groups"]))
            self.assertAlmostEqual(
                recomputed["groups"][0]["paired"]["wall_ratio_median"],
                summary["groups"][0]["paired"]["wall_ratio_median"],
                places=12,
            )

        # Drill D12: inject private-path canary into a copy and verify export_public_bundle refuses & preserves prior dst!
        src_copy = self.tmp / "poison_src"
        shutil.copytree(PUBLIC_ROOT / "data" / "runs" / "2026-12-28-aa-flat25-build", src_copy)
        m_path = src_copy / "manifest.json"
        m_data = json.loads(m_path.read_text(encoding="utf-8"))
        m_data["run_id"] = "CANARY_SECRET_TOKEN_999"
        m_path.write_text(json.dumps(m_data), encoding="utf-8")

        dst_existing = self.tmp / "prev_dst"
        dst_existing.mkdir()
        prev_marker = dst_existing / "manifest.json"
        prev_marker.write_text('{"preserved": true}', encoding="utf-8")

        with self.assertRaises(ValueError):
            export_public_bundle(src_copy, dst_existing, extra_canaries=("CANARY_SECRET_TOKEN_999",))
        self.assertEqual(prev_marker.read_text(encoding="utf-8"), '{"preserved": true}')


if __name__ == "__main__":
    unittest.main(verbosity=2)
