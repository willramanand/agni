#!/usr/bin/env python3
"""QA-06 / ISO-06 Offline installation, staged update, prior pack recovery & rollback rehearsal.

Runs completely offline in an isolated temporary directory and produces a structured
rehearsal transcript verifying:
  1. Clean offline installation of pinned pack v1 (digest-verified, zero network).
  2. Staged atomic update to valid pack v2 with prior v1 backup retained.
  3. Fault-injected corrupt staged update v3 (bad SHA-256) rejected before switch,
     preserving active v2 untouched (prior pack recovery).
  4. Explicit state-compatible rollback from v2 -> v1 restoring exact v1 digests
     and preserving user-compatible persisted state schema without losing base baseline.
"""

from __future__ import annotations

import hashlib
import json
from pathlib import Path
import shutil
import sys
import tempfile
import unittest
from typing import Any


def _sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def _create_offline_pack(pack_dir: Path, version: str, min_api: int, payload: bytes, *, corrupt_digest: bool = False) -> Path:
    pack_dir.mkdir(parents=True, exist_ok=True)
    lib_file = pack_dir / "libagni_runtime_arm64.a"
    lib_file.write_bytes(payload)
    digest = _sha256_bytes(payload)
    if corrupt_digest:
        digest = "0" * 64
    manifest = {
        "schema": 1,
        "pack_version": version,
        "target": "android-arm64",
        "min_api": min_api,
        "files": [{"path": "libagni_runtime_arm64.a", "sha256": digest, "bytes": len(payload)}],
    }
    (pack_dir / "pack-manifest.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    return pack_dir


def _verify_pack(pack_dir: Path) -> tuple[bool, str]:
    mf = pack_dir / "pack-manifest.json"
    if not mf.is_file():
        return False, "missing pack-manifest.json"
    data = json.loads(mf.read_text(encoding="utf-8"))
    for item in data.get("files", []):
        fp = pack_dir / item["path"]
        if not fp.is_file():
            return False, f"missing file {item['path']}"
        if _sha256_bytes(fp.read_bytes()) != item["sha256"]:
            return False, f"digest mismatch for {item['path']}"
    return True, data["pack_version"]


class OfflinePackManager:
    """Atomic staged offline pack installer with prior-pack backup and rollback."""

    def __init__(self, install_root: Path) -> None:
        self.root = install_root
        self.packs_dir = install_root / "packs"
        self.staging_dir = install_root / "staging"
        self.state_file = install_root / "active.json"
        self.app_state_file = install_root / "app-state.json"

    def _read_active(self) -> dict[str, Any]:
        if not self.state_file.is_file():
            return {"active": None, "history": []}
        return json.loads(self.state_file.read_text(encoding="utf-8"))

    def _write_active_atomic(self, state: dict[str, Any]) -> None:
        self.root.mkdir(parents=True, exist_ok=True)
        tmp = self.root / "active.json.tmp"
        tmp.write_text(json.dumps(state, indent=2) + "\n", encoding="utf-8")
        tmp.replace(self.state_file)

    def install_offline(self, source_pack: Path) -> tuple[bool, str]:
        self.staging_dir.mkdir(parents=True, exist_ok=True)
        stage_target = self.staging_dir / source_pack.name
        if stage_target.exists():
            shutil.rmtree(stage_target)
        shutil.copytree(source_pack, stage_target)

        ok, info = _verify_pack(stage_target)
        if not ok:
            shutil.rmtree(stage_target, ignore_errors=True)
            return False, f"rejected_corrupt_pack:{info}"

        version = info
        dest = self.packs_dir / version
        if dest.exists():
            shutil.rmtree(dest)
        self.packs_dir.mkdir(parents=True, exist_ok=True)
        shutil.move(str(stage_target), str(dest))

        st = self._read_active()
        if st["active"] is not None and st["active"] != version:
            st["history"].append(st["active"])
        st["active"] = version
        self._write_active_atomic(st)
        return True, version

    def rollback(self) -> tuple[bool, str]:
        st = self._read_active()
        if not st["history"]:
            return False, "no_prior_pack"
        prior = st["history"].pop()
        prior_dir = self.packs_dir / prior
        ok, info = _verify_pack(prior_dir)
        if not ok:
            return False, f"prior_pack_corrupt:{info}"
        st["active"] = prior
        self._write_active_atomic(st)
        return True, prior


def run_rehearsal(transcript_out: Path | None = None) -> dict[str, Any]:
    with tempfile.TemporaryDirectory() as td:
        base = Path(td)
        mirror = base / "offline-mirror"
        install_root = base / "install"
        p1 = _create_offline_pack(mirror / "pack-v1", "1.0.0", 28, b"AGNI-RUNTIME-V1-ARM64")
        p2 = _create_offline_pack(mirror / "pack-v2", "1.1.0", 28, b"AGNI-RUNTIME-V2-ARM64")
        p3_bad = _create_offline_pack(mirror / "pack-v3-corrupt", "1.2.0", 28, b"AGNI-RUNTIME-V3-BAD", corrupt_digest=True)

        mgr = OfflinePackManager(install_root)
        steps: list[dict[str, Any]] = []

        # Step 1: Clean offline install v1
        ok1, res1 = mgr.install_offline(p1)
        mgr.app_state_file.write_text(json.dumps({"schema": 1, "route": "/notes/42", "draft": "saved"}), encoding="utf-8")
        steps.append({"step": "offline_install_v1", "ok": ok1, "result": res1})

        # Step 2: Staged atomic update to v2
        ok2, res2 = mgr.install_offline(p2)
        steps.append({"step": "staged_update_v2", "ok": ok2, "result": res2})

        # Step 3: Fault-injected corrupt v3 rejected; v2 remains active & verified
        ok3, res3 = mgr.install_offline(p3_bad)
        active_after_bad = mgr._read_active()["active"]
        v2_intact, _ = _verify_pack(mgr.packs_dir / str(active_after_bad))
        steps.append({
            "step": "corrupt_v3_rejected_v2_preserved",
            "ok": (not ok3) and active_after_bad == "1.1.0" and v2_intact,
            "result": res3,
            "active": active_after_bad,
        })

        # Step 4: Rollback to v1 with persisted state intact
        ok4, res4 = mgr.rollback()
        v1_intact, _ = _verify_pack(mgr.packs_dir / "1.0.0")
        app_state = json.loads(mgr.app_state_file.read_text(encoding="utf-8"))
        steps.append({
            "step": "rollback_to_v1_state_compatible",
            "ok": ok4 and res4 == "1.0.0" and v1_intact and app_state["draft"] == "saved",
            "result": res4,
            "app_state": app_state,
        })

        report = {"schema": 1, "requirement": "QA-06/ISO-06", "passed": all(s["ok"] for s in steps), "steps": steps}
        if transcript_out is not None:
            transcript_out.parent.mkdir(parents=True, exist_ok=True)
            transcript_out.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        return report


class QaOfflineRollbackTests(unittest.TestCase):
    def test_offline_install_update_recovery_and_rollback(self) -> None:
        report = run_rehearsal()
        self.assertTrue(report["passed"], json.dumps(report, indent=2))


if __name__ == "__main__":
    if "--run-rehearsal" in sys.argv:
        idx = sys.argv.index("--run-rehearsal")
        out_path = Path(sys.argv[idx + 1]) if idx + 1 < len(sys.argv) else None
        res = run_rehearsal(out_path)
        sys.stdout.write(json.dumps(res, indent=2) + "\n")
        raise SystemExit(0 if res["passed"] else 1)
    unittest.main()
