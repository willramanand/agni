"""Tests for scripts/toolchain/trust.py and scripts/toolchain/sbom.py."""

from __future__ import annotations

import csv
import hashlib
import io
import json
from pathlib import Path
import sys
import tarfile
import tempfile
import unittest
import zipfile

REPO_ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(REPO_ROOT / "scripts" / "toolchain"))

import sbom  # noqa: E402
import trust  # noqa: E402


def _make_zip(entries: list[tuple[str, bytes, int]]) -> bytes:
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w", compression=zipfile.ZIP_STORED) as zf:
        for name, data, mode in entries:
            zi = zipfile.ZipInfo(name, date_time=(1980, 1, 1, 0, 0, 0))
            zi.create_system = 3
            zi.external_attr = (mode & 0xFFFF) << 16
            zf.writestr(zi, data)
    return buf.getvalue()


def _make_tar(entries: list[tuple[str, bytes, bytes, str]]) -> bytes:
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode="w", format=tarfile.USTAR_FORMAT) as tf:
        for name, data, typeflag, linkname in entries:
            ti = tarfile.TarInfo(name)
            ti.type = typeflag
            ti.linkname = linkname
            ti.size = len(data) if typeflag == tarfile.REGTYPE else 0
            if typeflag == tarfile.REGTYPE:
                tf.addfile(ti, io.BytesIO(data))
            else:
                tf.addfile(ti)
    return buf.getvalue()


class Ed25519Rfc8032Tests(unittest.TestCase):
    def test_rfc8032_vectors_and_tamper_rejection(self) -> None:
        # RFC 8032 §7.1 TEST 1
        seed1 = bytes.fromhex("9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60")
        pub1 = bytes.fromhex("d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a")
        sig1 = bytes.fromhex(
            "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e06522490155"
            "5fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b"
        )
        self.assertEqual(trust.ed25519_public_key(seed1), pub1)
        self.assertEqual(trust.ed25519_sign(seed1, b""), sig1)
        self.assertTrue(trust.ed25519_verify(pub1, b"", sig1))

        # 1-bit flip rejection
        bad_sig = bytearray(sig1)
        bad_sig[0] ^= 0x01
        self.assertFalse(trust.ed25519_verify(pub1, b"", bytes(bad_sig)))
        self.assertFalse(trust.ed25519_verify(pub1, b"x", sig1))

        # Non-canonical S >= L rejection
        non_canon_s = sig1[:32] + (b"\xff" * 32)
        self.assertFalse(trust.ed25519_verify(pub1, b"", non_canon_s))

        # Small-order identity point A/R rejection (prevents trivial forgery)
        identity_pt = b"\x01" + (b"\x00" * 31)
        self.assertFalse(trust.ed25519_verify(identity_pt, b"forged", identity_pt + (b"\x00" * 32)))


class TrustMetadataAndBundleTests(unittest.TestCase):
    def test_tuf_rotation_expiry_rollback_and_bundle(self) -> None:
        now = trust.parse_iso8601_utc("2027-01-15T12:00:00Z")
        r1 = hashlib.sha256(b"r1").digest()
        r2 = hashlib.sha256(b"r2").digest()
        t1 = hashlib.sha256(b"t1").digest()
        r1_id, r1_key = trust.build_key_entry(r1)
        r2_id, r2_key = trust.build_key_entry(r2)
        t1_id, t1_key = trust.build_key_entry(t1)
        roles1 = {
            "root": {"keyids": [r1_id], "threshold": 1},
            "targets": {"keyids": [t1_id], "threshold": 1},
            "snapshot": {"keyids": [t1_id], "threshold": 1},
            "timestamp": {"keyids": [t1_id], "threshold": 1},
        }
        roles2 = {
            "root": {"keyids": [r2_id], "threshold": 1},
            "targets": {"keyids": [t1_id], "threshold": 1},
            "snapshot": {"keyids": [t1_id], "threshold": 1},
            "timestamp": {"keyids": [t1_id], "threshold": 1},
        }
        root1 = trust.sign_metadata(
            trust.build_root_metadata(version=1, expires_utc="2027-06-01T00:00:00Z",
                                      channel="stable", keys={r1_id: r1_key, t1_id: t1_key}, roles=roles1),
            [r1],
        )
        root2 = trust.sign_metadata(
            trust.build_root_metadata(version=2, expires_utc="2027-06-01T00:00:00Z",
                                      channel="stable", keys={r2_id: r2_key, t1_id: t1_key}, roles=roles2),
            [r1, r2],
        )
        self.assertEqual(trust.verify_root_chain([root1, root2], now)["signed"]["version"], 2)

        # Missing previous root signature rejected
        root2_only_new = trust.sign_metadata(
            trust.build_root_metadata(version=2, expires_utc="2027-06-01T00:00:00Z",
                                      channel="stable", keys={r2_id: r2_key, t1_id: t1_key}, roles=roles2),
            [r2],
        )
        with self.assertRaises(trust.TrustError) as ctx:
            trust.verify_root_chain([root1, root2_only_new], now)
        self.assertEqual(ctx.exception.reason, "threshold_not_met")

        # Expired intermediate root v1 can still rotate to unexpired v2
        root1_expired = trust.sign_metadata(
            trust.build_root_metadata(version=1, expires_utc="2026-01-01T00:00:00Z",
                                      channel="stable", keys={r1_id: r1_key, t1_id: t1_key}, roles=roles1),
            [r1],
        )
        root2_recover = trust.sign_metadata(
            trust.build_root_metadata(version=2, expires_utc="2027-06-01T00:00:00Z",
                                      channel="stable", keys={r2_id: r2_key, t1_id: t1_key}, roles=roles2),
            [r1, r2],
        )
        self.assertEqual(trust.verify_root_chain([root1_expired, root2_recover], now)["signed"]["version"], 2)

        # Boolean threshold True rejected (must not pass as integer 1)
        roles_bool = {
            "root": {"keyids": [r1_id], "threshold": True},
            "targets": {"keyids": [t1_id], "threshold": 1},
            "snapshot": {"keyids": [t1_id], "threshold": 1},
            "timestamp": {"keyids": [t1_id], "threshold": 1},
        }
        root_bool = trust.sign_metadata(
            trust.build_root_metadata(version=1, expires_utc="2027-06-01T00:00:00Z",
                                      channel="stable", keys={r1_id: r1_key, t1_id: t1_key}, roles=roles_bool),
            [r1],
        )
        with self.assertRaises(trust.TrustError) as ctx_bool:
            trust.verify_root_chain([root_bool], now)
        self.assertEqual(ctx_bool.exception.reason, "threshold_not_met")

        # Duplicate JSON key rejected
        with self.assertRaises(trust.TrustError) as ctx2:
            trust.parse_strict_json('{"a":1,"a":2}')
        self.assertEqual(ctx2.exception.reason, "duplicate_key")

        # Sigstore bundle verification
        payload = b"portable-release-bytes"
        pub_hex = trust.ed25519_public_key(t1).hex()
        bundle = trust.create_sigstore_bundle(
            payload,
            artifact_name="agni-0.20.0-portable-linux-x64-gnu.tar.gz",
            signing_seed=t1,
            identity="repo/workflow@v0.20.0",
            issuer="https://token.actions.githubusercontent.com",
            timestamp_utc="2027-01-15T12:00:00Z",
        )
        trust.verify_sigstore_bundle(
            payload, bundle,
            expected_identity="repo/workflow@v0.20.0",
            expected_issuer="https://token.actions.githubusercontent.com",
            trust_anchor_pubkey_hex=pub_hex,
        )
        with self.assertRaises(trust.TrustError):
            trust.verify_sigstore_bundle(
                payload + b"!", bundle,
                expected_identity="repo/workflow@v0.20.0",
                expected_issuer="https://token.actions.githubusercontent.com",
                trust_anchor_pubkey_hex=pub_hex,
            )

    def test_run_drills_outputs_all_evidence_files(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp)
            result = trust.run_drills(out)
            self.assertEqual(result["P09-01"]["status"], "pass")
            self.assertEqual(result["P09-02"]["status"], "pass")
            self.assertEqual(result["P09-03"]["status"], "pass")
            self.assertEqual(result["P09-04"]["status"], "pass")
            for rel in ("trust/bootstrap.json", "trust/metadata.json", "trust/inventory.json",
                        "trust/extraction.json", "trust/recovery.md"):
                self.assertTrue((out / rel).is_file(), f"missing {rel}")


class ArchivePreflightTests(unittest.TestCase):
    def test_zip_and_tar_preflight_invariants(self) -> None:
        ok_zip = _make_zip([("root/", b"", 0o040755), ("root/bin/agni", b"hi", 0o100755)])
        report = trust.preflight_zip_bytes(ok_zip)
        self.assertEqual(report["enclosingRoot"], "root")
        self.assertEqual(report["fileCount"], 1)

        with self.assertRaises(trust.TrustError):
            trust.preflight_zip_bytes(_make_zip([("root/../bad", b"x", 0o100644)]))
        with self.assertRaises(trust.TrustError):
            trust.preflight_zip_bytes(_make_zip([("root/sym", b"/etc/passwd", 0o120777)]))
        with self.assertRaises(trust.TrustError):
            trust.preflight_zip_bytes(_make_zip([("root/A.txt", b"1", 0o100644), ("root/a.txt", b"2", 0o100644)]))
        # Ancestor dir case collision rejected
        with self.assertRaises(trust.TrustError):
            trust.preflight_zip_bytes(_make_zip([("root/Dir/a.txt", b"1", 0o100644), ("root/dir/b.txt", b"2", 0o100644)]))
        # macOS (create_system=19) symlink rejected
        mac_buf = io.BytesIO()
        with zipfile.ZipFile(mac_buf, "w") as zf:
            zi = zipfile.ZipInfo("root/link", date_time=(1980, 1, 1, 0, 0, 0))
            zi.create_system = 19
            zi.external_attr = 0o120777 << 16
            zf.writestr(zi, b"/etc/passwd")
        with self.assertRaises(trust.TrustError):
            trust.preflight_zip_bytes(mac_buf.getvalue())
        # NTFS reparse point attribute 0x0400 rejected
        rp_buf = io.BytesIO()
        with zipfile.ZipFile(rp_buf, "w") as zf:
            zi = zipfile.ZipInfo("root/rp", date_time=(1980, 1, 1, 0, 0, 0))
            zi.create_system = 0
            zi.external_attr = 0x0400
            zf.writestr(zi, b"x")
        with self.assertRaises(trust.TrustError):
            trust.preflight_zip_bytes(rp_buf.getvalue())
        with self.assertRaises(trust.TrustError):
            trust.preflight_zip_bytes(_make_zip([("root/big", b"x" * 100, 0o100644)]),
                                      trust.ArchiveLimits(max_file_bytes=16))

        ok_tar = _make_tar([("root/", b"", tarfile.DIRTYPE, ""), ("root/bin/agni", b"hi", tarfile.REGTYPE, "")])
        self.assertEqual(trust.preflight_tar_bytes(ok_tar)["fileCount"], 1)
        with self.assertRaises(trust.TrustError):
            trust.preflight_tar_bytes(_make_tar([("root/hl", b"", tarfile.LNKTYPE, "root/bin/agni")]))


class SbomGeneratorTests(unittest.TestCase):
    def test_spdx_csv_and_notice_generation_on_real_repo(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp)
            summary = sbom.generate_sbom_bundle(REPO_ROOT, out, release_id="0.20.0-test",
                                                created_utc="2027-01-15T12:00:00Z")
            self.assertGreaterEqual(summary["componentCount"], 15)
            spdx_doc = json.loads((out / "sbom.spdx.json").read_text(encoding="utf-8"))
            self.assertEqual(spdx_doc["spdxVersion"], "SPDX-2.3")
            self.assertEqual(spdx_doc["dataLicense"], "CC0-1.0")
            pkg_names = {p["name"] for p in spdx_doc["packages"]}
            for lib in sbom.STD_VENDOR_LIBRARIES:
                self.assertIn(f"vendor-{lib}", pkg_names)
            self.assertIn("third-party-llvm", pkg_names)
            self.assertIn("third-party-compiler-rt", pkg_names)

            with (out / "trust" / "component-review.csv").open(encoding="utf-8") as fh:
                rows = list(csv.DictReader(fh))
            self.assertEqual(len(rows), summary["componentCount"])
            self.assertTrue(all(r["license"] and r["redistribution_scope"] for r in rows))

            notice_text = (out / "NOTICE.txt").read_text(encoding="utf-8")
            self.assertIn("vendor/aws-lc", notice_text)
            self.assertIn("vendor/sqlite", notice_text)
            self.assertIn("SHA-256:", notice_text)

            # Verify SPDX relationship direction: root STATIC_LINK pkg (not inverted)
            static_rels = [r for r in spdx_doc["relationships"] if r["relationshipType"] == "STATIC_LINK"]
            self.assertTrue(static_rels)
            root_id = next(p["SPDXID"] for p in spdx_doc["packages"] if p["name"] == "agni-toolchain")
            self.assertTrue(all(r["spdxElementId"] == root_id for r in static_rels))


if __name__ == "__main__":
    unittest.main()
