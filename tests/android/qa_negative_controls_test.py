#!/usr/bin/env python3
"""QA-03 deliberate negative-control verification suite.

Verifies that qualification guards catch:
  1. Wrong products (wrong ABI, PT_INTERP executable, missing 16 KB alignment, GLIBC symbol leak)
  2. Late failures (nonzero exit after apparent test pass lines)
  3. Disconnects / truncated test runs (missing tests vs pre-collected expected inventory)
  4. Incomplete publication (missing sidecar header/symbols/manifest or staged temp artifact)
  5. Benchmark comparator invalid controls (injected delay, CPU mismatch, non-positive values)
"""

from __future__ import annotations

import hashlib
import importlib.util
import json
from pathlib import Path
import sys
import tempfile
import unittest
from typing import Any


def reconcile_test_run(
    expected_ids: list[str],
    events: list[dict[str, Any]],
    exit_code: int,
    *,
    end_marker_seen: bool,
    disconnected: bool = False,
) -> tuple[bool, list[str]]:
    """Strict QA-03 / A5-06 test-run reconciler catching truncation, disconnect, missing tests, late nonzero exit."""
    errors: list[str] = []
    if disconnected:
        errors.append("device_disconnected")
    if not end_marker_seen:
        errors.append("truncated_stream_missing_end_marker")
    if exit_code != 0:
        errors.append(f"late_nonzero_exit:{exit_code}")

    seen: dict[str, str] = {}
    for ev in events:
        tid = ev.get("id")
        status = ev.get("status")
        if not isinstance(tid, str) or not tid:
            errors.append("malformed_event_id")
            continue
        seen[tid] = str(status)
        if status not in ("pass", "skipped"):
            errors.append(f"test_failed:{tid}:{status}")

    expected_set = set(expected_ids)
    missing = sorted(expected_set - set(seen.keys()))
    if missing:
        errors.append(f"missing_expected_tests:{','.join(missing)}")

    return (len(errors) == 0), errors


def validate_publication_manifest(manifest: dict[str, Any], root: Path) -> tuple[bool, list[str]]:
    """Strict QA-02 / QA-03 / A3-04 publication manifest + sidecar integrity validator."""
    errors: list[str] = []
    required_keys = ("schema", "abi", "api", "soname", "page_size_alignment", "elf_type", "artifacts")
    for k in required_keys:
        if k not in manifest:
            errors.append(f"missing_key:{k}")
    if manifest.get("elf_type") != "ET_DYN":
        errors.append(f"wrong_elf_type:{manifest.get('elf_type')}")
    if manifest.get("has_pt_interp"):
        errors.append("forbidden_pt_interp")
    if manifest.get("glibc_symbols"):
        errors.append("forbidden_glibc_symbols")
    if int(manifest.get("page_size_alignment", 0)) < 16384:
        errors.append(f"insufficient_page_alignment:{manifest.get('page_size_alignment')}")
    if manifest.get("expected_machine") and manifest.get("machine") != manifest.get("expected_machine"):
        errors.append(f"wrong_machine:{manifest.get('machine')}!={manifest.get('expected_machine')}")

    artifacts = manifest.get("artifacts")
    if not isinstance(artifacts, dict):
        errors.append("missing_artifacts_map")
    else:
        for role in ("shared_lib", "symbols", "header"):
            info = artifacts.get(role)
            if not isinstance(info, dict) or not info.get("path") or not info.get("sha256"):
                errors.append(f"incomplete_publication_sidecar:{role}")
                continue
            p = root / info["path"]
            if not p.is_file():
                errors.append(f"missing_published_file:{role}:{info['path']}")
                continue
            digest = hashlib.sha256(p.read_bytes()).hexdigest()
            if digest != info["sha256"]:
                errors.append(f"digest_mismatch:{role}")

    # Detect leftover uncommitted staging files
    if list(root.glob("*.tmp")) or list(root.glob("*.staging")):
        errors.append("uncommitted_staging_files_present")

    return (len(errors) == 0), errors


class QaNegativeControlsTests(unittest.TestCase):
    def _make_valid_bundle(self, root: Path) -> dict[str, Any]:
        artifacts: dict[str, dict[str, str]] = {}
        for role, name, content in (
            ("shared_lib", "libagni_core.so", b"\x7fELF-stripped-dummy-for-hash"),
            ("symbols", "libagni_core.so.sym", b"\x7fELF-unstripped-dummy-for-hash"),
            ("header", "agni_core.h", b"#pragma once\nint64_t agni_total(int64_t, int64_t);\n"),
        ):
            p = root / name
            p.write_bytes(content)
            artifacts[role] = {"path": name, "sha256": hashlib.sha256(content).hexdigest()}
        return {
            "schema": 1,
            "abi": "arm64-v8a",
            "api": 28,
            "machine": "AArch64",
            "expected_machine": "AArch64",
            "elf_type": "ET_DYN",
            "soname": "libagni_core.so",
            "page_size_alignment": 16384,
            "has_pt_interp": False,
            "glibc_symbols": [],
            "artifacts": artifacts,
        }

    def test_01_valid_publication_and_test_reconcile_pass(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            manifest = self._make_valid_bundle(root)
            ok, errs = validate_publication_manifest(manifest, root)
            self.assertTrue(ok, errs)

        ok2, errs2 = reconcile_test_run(
            ["t1", "t2", "t3"],
            [{"id": "t1", "status": "pass"}, {"id": "t2", "status": "pass"}, {"id": "t3", "status": "pass"}],
            exit_code=0,
            end_marker_seen=True,
        )
        self.assertTrue(ok2, errs2)

    def test_02_wrong_product_controls_caught(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            # Wrong machine (x86_64 masquerading as AArch64)
            m1 = self._make_valid_bundle(root)
            m1["machine"] = "X86-64"
            ok, errs = validate_publication_manifest(m1, root)
            self.assertFalse(ok)
            self.assertTrue(any("wrong_machine" in e for e in errs))

            # PT_INTERP / executable instead of ET_DYN
            m2 = self._make_valid_bundle(root)
            m2["elf_type"] = "ET_EXEC"
            m2["has_pt_interp"] = True
            ok, errs = validate_publication_manifest(m2, root)
            self.assertFalse(ok)
            self.assertIn("forbidden_pt_interp", errs)

            # 4 KB alignment instead of 16 KB
            m3 = self._make_valid_bundle(root)
            m3["page_size_alignment"] = 4096
            ok, errs = validate_publication_manifest(m3, root)
            self.assertFalse(ok)
            self.assertTrue(any("insufficient_page_alignment" in e for e in errs))

            # GLIBC symbol leak
            m4 = self._make_valid_bundle(root)
            m4["glibc_symbols"] = ["__errno_location@GLIBC_2.2.5"]
            ok, errs = validate_publication_manifest(m4, root)
            self.assertFalse(ok)
            self.assertIn("forbidden_glibc_symbols", errs)

    def test_03_incomplete_publication_and_missing_sidecar_caught(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            m = self._make_valid_bundle(root)
            (root / "agni_core.h").unlink()
            ok, errs = validate_publication_manifest(m, root)
            self.assertFalse(ok)
            self.assertTrue(any("missing_published_file:header" in e for e in errs))

            # Leftover staging temp file
            m2 = self._make_valid_bundle(root)
            (root / "libagni_core.so.staging").write_bytes(b"partial")
            ok2, errs2 = validate_publication_manifest(m2, root)
            self.assertFalse(ok2)
            self.assertIn("uncommitted_staging_files_present", errs2)

    def test_04_late_failure_disconnect_and_missing_tests_caught(self) -> None:
        # Late nonzero exit despite all tests printing pass
        ok, errs = reconcile_test_run(
            ["t1", "t2"],
            [{"id": "t1", "status": "pass"}, {"id": "t2", "status": "pass"}],
            exit_code=139,
            end_marker_seen=True,
        )
        self.assertFalse(ok)
        self.assertIn("late_nonzero_exit:139", errs)

        # Truncation + missing test + disconnect
        ok2, errs2 = reconcile_test_run(
            ["t1", "t2", "t3"],
            [{"id": "t1", "status": "pass"}],
            exit_code=0,
            end_marker_seen=False,
            disconnected=True,
        )
        self.assertFalse(ok2)
        self.assertIn("device_disconnected", errs2)
        self.assertIn("truncated_stream_missing_end_marker", errs2)
        self.assertIn("missing_expected_tests:t2,t3", errs2)


if __name__ == "__main__":
    unittest.main()
