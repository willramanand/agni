"""Validation tests for benchmarks/performance/corpus-manifest.json and 500k generator preset."""

from __future__ import annotations

import json
import re
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
MANIFEST_PATH = ROOT / "benchmarks" / "performance" / "corpus-manifest.json"
OVERLAY_PATH = ROOT / "benchmarks" / "performance" / "host-overlay.example.json"
sys.path.insert(0, str(ROOT / "scripts"))
import gen_project  # noqa: E402

REQUIRED_FIELDS = (
    "id",
    "kind",
    "source_id",
    "commit",
    "entry",
    "lockfile_digest",
    "compatibility",
    "seed",
    "source_digest",
    "expected_oracle",
    "edit_procedure",
    "restore_check",
    "owner",
)

REQUIRED_FIXTURE_IDS = (
    "classic-10k",
    "classic-100k",
    "classic-500k",
    "classic-1m",
    "synthetic-vortex",
    "synthetic-mixed",
    "stdlib-everyday",
    "grain",
    "kiln",
    "rhift",
    "veyl",
    "vortex-crux",
    "warp",
    "spindle",
)

PINNED_10K_FULL = "0dedf007e3cdde75d09b3ac38b3d874afd86c4917a077a9932f8fb849d47bde7"
PINNED_10K_AGNI = "46172b90087aa6497316225a85b1fc524990fe448c27e9190dde507833140dcf"

ABS_PATH_PATTERNS = (
    re.compile(r"(?<![A-Za-z])[A-Za-z]:[\\/]"),
    re.compile(r"\\\\[^\\]"),
    re.compile(r"(?:^|[\s\"'])/(?:Users|home|mnt|var|tmp|opt)/"),
    re.compile(r"file://"),
)


def _iter_strings(value: object):
    if isinstance(value, str):
        yield value
    elif isinstance(value, list):
        for item in value:
            yield from _iter_strings(item)
    elif isinstance(value, dict):
        for k, v in value.items():
            yield from _iter_strings(k)
            yield from _iter_strings(v)


class CorpusManifestTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.manifest = json.loads(MANIFEST_PATH.read_text(encoding="utf-8"))
        cls.overlay = json.loads(OVERLAY_PATH.read_text(encoding="utf-8"))
        cls.by_id = {entry["id"]: entry for entry in cls.manifest["fixtures"]}

    def test_manifest_schema_and_fixtures(self) -> None:
        self.assertEqual(self.manifest.get("schema"), "agni-corpus-manifest/1")
        self.assertEqual(self.manifest.get("format_version"), gen_project.FORMAT_VERSION)
        fixtures = self.manifest.get("fixtures")
        self.assertIsInstance(fixtures, list)
        ids = [entry["id"] for entry in fixtures]
        self.assertEqual(len(ids), len(set(ids)), "duplicate fixture ids")
        for req_id in REQUIRED_FIXTURE_IDS:
            self.assertIn(req_id, self.by_id, f"missing fixture {req_id}")
        for entry in fixtures:
            with self.subTest(fixture=entry.get("id")):
                for field in REQUIRED_FIELDS:
                    self.assertIn(field, entry, f"missing field {field}")
                self.assertIn(entry["kind"], ("synthetic", "in-repo", "external"))
                self.assertIsInstance(entry["source_id"], str)
                self.assertTrue(entry["source_id"])
                self.assertIsInstance(entry["commit"], str)
                self.assertTrue(entry["commit"])
                self.assertIsInstance(entry["entry"], str)
                self.assertTrue(entry["entry"])
                self.assertIsInstance(entry["compatibility"], dict)
                self.assertIsInstance(entry["expected_oracle"], dict)
                self.assertIsInstance(entry["edit_procedure"], str)
                self.assertIsInstance(entry["restore_check"], str)
                self.assertIsInstance(entry["owner"], str)
                if entry["lockfile_digest"] is not None:
                    self.assertRegex(entry["lockfile_digest"], r"^[0-9a-f]{64}$")
                if entry["source_digest"] is not None:
                    self.assertRegex(entry["source_digest"], r"^[0-9a-f]{64}$")

    def test_no_absolute_host_paths_in_manifest(self) -> None:
        for text in _iter_strings(self.manifest):
            for pat in ABS_PATH_PATTERNS:
                self.assertIsNone(pat.search(text), f"host absolute path found in manifest: {text!r}")

    def test_spindle_uncloned_and_pinned(self) -> None:
        spindle = self.by_id["spindle"]
        self.assertEqual(spindle["commit"], "d2410f94")
        self.assertEqual(spindle["compatibility"]["status"], "uncloned-external")
        self.assertIsNone(self.overlay["sources"]["external:spindle"])

    def test_host_overlay_covers_external_sources(self) -> None:
        self.assertEqual(self.overlay.get("schema"), "agni-corpus-host-overlay/1")
        sources = self.overlay.get("sources")
        self.assertIsInstance(sources, dict)
        for entry in self.manifest["fixtures"]:
            if entry["kind"] == "external":
                self.assertIn(entry["source_id"], sources, f"overlay missing {entry['source_id']}")

    def test_10k_seed1_digest_invariance(self) -> None:
        self.assertEqual(gen_project.FORMAT_VERSION, 4)
        files, info = gen_project.generate(1, "10k")
        full = gen_project.tree_digest(files)
        agni = gen_project.tree_digest({p: d for p, d in files.items() if p.startswith("agni/")})
        self.assertEqual(full, PINNED_10K_FULL)
        self.assertEqual(agni, PINNED_10K_AGNI)
        c10k = self.by_id["classic-10k"]
        self.assertEqual(c10k["source_digest"], PINNED_10K_FULL)
        self.assertEqual(c10k["agni_subtree_digest"], PINNED_10K_AGNI)
        self.assertEqual(c10k["expected_oracle"]["expected_exit"], info["expected_exit"])

    def test_500k_preset_metadata_and_determinism(self) -> None:
        self.assertEqual(gen_project.SIZES["500k"], (500_000, 1000, 8))
        model_a = gen_project.build_model(1, 500_000, 1000, 8)
        model_b = gen_project.build_model(1, 500_000, 1000, 8)
        self.assertEqual(len(model_a["modules"]), 1000)
        self.assertEqual(len({m.package for m in model_a["modules"]}), 8)
        self.assertEqual(model_a["depth"], model_b["depth"])
        self.assertEqual(
            [m.name for m in model_a["modules"]],
            [m.name for m in model_b["modules"]],
        )
        self.assertEqual(
            [len(m.fns) for m in model_a["modules"]],
            [len(m.fns) for m in model_b["modules"]],
        )
        files_a, info_a = gen_project.generate(1, "500k")
        digest_a = gen_project.tree_digest(files_a)
        agni_a = gen_project.tree_digest({p: d for p, d in files_a.items() if p.startswith("agni/")})
        c500k = self.by_id["classic-500k"]
        self.assertEqual(info_a["shape"]["modules"], 1000)
        self.assertEqual(info_a["shape"]["packages"], 8)
        self.assertEqual(digest_a, c500k["source_digest"])
        self.assertEqual(agni_a, c500k["agni_subtree_digest"])
        self.assertEqual(info_a["expected_exit"], c500k["expected_oracle"]["expected_exit"])


if __name__ == "__main__":
    unittest.main()
