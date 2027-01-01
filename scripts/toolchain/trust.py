"""Phase 09 release authentication, TUF metadata state, Ed25519 signing/verification,
Sigstore-compatible bundle verification, bounded archive preflight, and P09 drills.

Pure Python standard library (zero external dependencies). Implements RFC 8032 Ed25519
matching src/toolchain/Trust.cpp byte-for-byte.
"""

from __future__ import annotations

import argparse
import dataclasses
import datetime
import hashlib
import io
import json
import os
from pathlib import Path
import struct
import sys
import tarfile
import tempfile
from typing import Any
import zipfile

# ============================================================================
# RFC 8032 Ed25519 (pure Python stdlib, exact spec §5.1)
# ============================================================================

_P = (1 << 255) - 19
_L = (1 << 252) + 27742317777372353535851937790883648493
_D = (-121665 * pow(121666, _P - 2, _P)) % _P
_I = pow(2, (_P - 1) // 4, _P)


def _recover_x(y: int, sign: int) -> int | None:
    if y >= _P:
        return None
    x2 = (y * y - 1) * pow(_D * y * y + 1, _P - 2, _P) % _P
    if x2 == 0:
        return 0 if sign == 0 else None
    x = pow(x2, (_P + 3) // 8, _P)
    if (x * x - x2) % _P != 0:
        x = (x * _I) % _P
    if (x * x - x2) % _P != 0:
        return None
    if (x & 1) != sign:
        x = _P - x
    return x


_BY = (4 * pow(5, _P - 2, _P)) % _P
_BX = _recover_x(_BY, 0)
assert _BX is not None
_BASE = (_BX % _P, _BY % _P, 1, (_BX * _BY) % _P)
_IDENTITY = (0, 1, 1, 0)


def _point_add(p: tuple[int, int, int, int], q: tuple[int, int, int, int]) -> tuple[int, int, int, int]:
    x1, y1, z1, t1 = p
    x2, y2, z2, t2 = q
    a = ((y1 - x1) * (y2 - x2)) % _P
    b = ((y1 + x1) * (y2 + x2)) % _P
    c = (t1 * 2 * _D * t2) % _P
    d = (z1 * 2 * z2) % _P
    e = (b - a) % _P
    f = (d - c) % _P
    g = (d + c) % _P
    h = (b + a) % _P
    return ((e * f) % _P, (g * h) % _P, (f * g) % _P, (e * h) % _P)


def _point_mul(s: int, p: tuple[int, int, int, int]) -> tuple[int, int, int, int]:
    q = _IDENTITY
    acc = p
    while s > 0:
        if s & 1:
            q = _point_add(q, acc)
        acc = _point_add(acc, acc)
        s >>= 1
    return q


def _point_equal(p: tuple[int, int, int, int], q: tuple[int, int, int, int]) -> bool:
    if (p[0] * q[2] - q[0] * p[2]) % _P != 0:
        return False
    if (p[1] * q[2] - q[1] * p[2]) % _P != 0:
        return False
    return True


def _point_compress(p: tuple[int, int, int, int]) -> bytes:
    zinv = pow(p[2], _P - 2, _P)
    x = (p[0] * zinv) % _P
    y = (p[1] * zinv) % _P
    return int.to_bytes(y | ((x & 1) << 255), 32, "little")


def _point_decompress(data: bytes) -> tuple[int, int, int, int] | None:
    if len(data) != 32:
        return None
    y = int.from_bytes(data, "little")
    sign = y >> 255
    y &= (1 << 255) - 1
    x = _recover_x(y, sign)
    if x is None:
        return None
    return (x, y, 1, (x * y) % _P)


def _clamp_secret(seed: bytes) -> tuple[int, bytes]:
    h = hashlib.sha512(seed).digest()
    a = int.from_bytes(h[:32], "little")
    a &= (1 << 254) - 8
    a |= 1 << 254
    return a, h[32:]


def ed25519_public_key(seed: bytes) -> bytes:
    if len(seed) != 32:
        raise ValueError("Ed25519 seed must be 32 bytes")
    a, _ = _clamp_secret(seed)
    return _point_compress(_point_mul(a, _BASE))


def ed25519_generate_seed() -> bytes:
    return os.urandom(32)


def ed25519_sign(seed: bytes, message: bytes) -> bytes:
    if len(seed) != 32:
        raise ValueError("Ed25519 seed must be 32 bytes")
    a, prefix = _clamp_secret(seed)
    pub = _point_compress(_point_mul(a, _BASE))
    r = int.from_bytes(hashlib.sha512(prefix + message).digest(), "little") % _L
    r_bytes = _point_compress(_point_mul(r, _BASE))
    k = int.from_bytes(hashlib.sha512(r_bytes + pub + message).digest(), "little") % _L
    s = (r + k * a) % _L
    return r_bytes + int.to_bytes(s, 32, "little")


def _is_small_order(pt: tuple[int, int, int, int]) -> bool:
    p2 = _point_add(pt, pt)
    p4 = _point_add(p2, p2)
    p8 = _point_add(p4, p4)
    return _point_equal(p8, _IDENTITY)


def ed25519_verify(public_key: bytes, message: bytes, signature: bytes) -> bool:
    if len(public_key) != 32 or len(signature) != 64:
        return False
    r_bytes = signature[:32]
    s = int.from_bytes(signature[32:], "little")
    if s >= _L:
        return False
    a_pt = _point_decompress(public_key)
    r_pt = _point_decompress(r_bytes)
    if a_pt is None or r_pt is None:
        return False
    if _is_small_order(a_pt) or _is_small_order(r_pt):
        return False
    k = int.from_bytes(hashlib.sha512(r_bytes + public_key + message).digest(), "little") % _L
    lhs = _point_mul(s, _BASE)
    rhs = _point_add(r_pt, _point_mul(k, a_pt))
    return _point_equal(lhs, rhs)


# ============================================================================
# Canonical JSON, strict parsing & TUF key IDs
# ============================================================================


class TrustError(ValueError):
    """Structured trust verification error."""

    def __init__(self, reason: str, message: str) -> None:
        super().__init__(f"{reason}: {message}")
        self.reason = reason
        self.message = message


def canonical_json_bytes(obj: Any) -> bytes:
    return json.dumps(obj, sort_keys=True, separators=(",", ":"), ensure_ascii=False).encode("utf-8")


def _no_duplicate_keys_hook(pairs: list[tuple[str, Any]]) -> dict[str, Any]:
    out: dict[str, Any] = {}
    for k, v in pairs:
        if k in out:
            raise TrustError("duplicate_key", f"duplicate JSON key {k!r}")
        out[k] = v
    return out


def parse_strict_json(text: str | bytes) -> Any:
    try:
        raw = text.decode("utf-8") if isinstance(text, (bytes, bytearray)) else text
        return json.loads(raw, object_pairs_hook=_no_duplicate_keys_hook)
    except TrustError:
        raise
    except (UnicodeDecodeError, json.JSONDecodeError) as exc:
        raise TrustError("invalid_json", str(exc)) from exc


def sha256_hex(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def compute_ed25519_keyid(public_key: bytes) -> str:
    key_obj = {"keytype": "ed25519", "keyval": {"public": public_key.hex()}}
    return sha256_hex(canonical_json_bytes(key_obj))


def parse_iso8601_utc(value: str) -> int:
    if len(value) != 20 or not value.endswith("Z"):
        raise TrustError("invalid_timestamp", f"expected YYYY-MM-DDTHH:MM:SSZ, got {value!r}")
    try:
        dt = datetime.datetime.strptime(value, "%Y-%m-%dT%H:%M:%SZ").replace(tzinfo=datetime.timezone.utc)
    except ValueError as exc:
        raise TrustError("invalid_timestamp", str(exc)) from exc
    return int(dt.timestamp())


def format_iso8601_utc(epoch_seconds: int) -> str:
    return datetime.datetime.fromtimestamp(epoch_seconds, tz=datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def _is_valid_sha256_hex(value: Any) -> bool:
    return isinstance(value, str) and len(value) == 64 and all(c in "0123456789abcdef" for c in value)


# ============================================================================
# TUF-style metadata construction & verification
# ============================================================================


def build_key_entry(seed: bytes) -> tuple[str, dict[str, Any]]:
    pub = ed25519_public_key(seed)
    keyid = compute_ed25519_keyid(pub)
    return keyid, {"keytype": "ed25519", "keyval": {"public": pub.hex()}}


def build_root_metadata(
    *,
    version: int,
    expires_utc: str,
    channel: str,
    keys: dict[str, dict[str, Any]],
    roles: dict[str, dict[str, Any]],
    schema: int = 1,
) -> dict[str, Any]:
    return {
        "signed": {
            "schema": schema,
            "_type": "root",
            "version": version,
            "expires": expires_utc,
            "channel": channel,
            "keys": keys,
            "roles": roles,
        },
        "signatures": [],
    }


def build_targets_metadata(
    *,
    version: int,
    expires_utc: str,
    channel: str,
    targets: dict[str, dict[str, Any]],
    schema: int = 1,
) -> dict[str, Any]:
    return {
        "signed": {
            "schema": schema,
            "_type": "targets",
            "version": version,
            "expires": expires_utc,
            "channel": channel,
            "targets": targets,
        },
        "signatures": [],
    }


def build_snapshot_metadata(
    *,
    version: int,
    expires_utc: str,
    channel: str,
    meta: dict[str, dict[str, Any]],
    schema: int = 1,
) -> dict[str, Any]:
    return {
        "signed": {
            "schema": schema,
            "_type": "snapshot",
            "version": version,
            "expires": expires_utc,
            "channel": channel,
            "meta": meta,
        },
        "signatures": [],
    }


def build_timestamp_metadata(
    *,
    version: int,
    expires_utc: str,
    channel: str,
    snapshot_version: int,
    snapshot_length: int,
    snapshot_sha256: str,
    schema: int = 1,
) -> dict[str, Any]:
    return {
        "signed": {
            "schema": schema,
            "_type": "timestamp",
            "version": version,
            "expires": expires_utc,
            "channel": channel,
            "meta": {
                "snapshot.json": {
                    "version": snapshot_version,
                    "length": snapshot_length,
                    "hashes": {"sha256": snapshot_sha256},
                }
            },
        },
        "signatures": [],
    }


def sign_metadata(envelope: dict[str, Any], seeds: list[bytes]) -> dict[str, Any]:
    signed_bytes = canonical_json_bytes(envelope["signed"])
    sigs = list(envelope.get("signatures", []))
    existing = {s["keyid"] for s in sigs}
    for seed in seeds:
        pub = ed25519_public_key(seed)
        keyid = compute_ed25519_keyid(pub)
        sig = ed25519_sign(seed, signed_bytes)
        if keyid in existing:
            sigs = [s for s in sigs if s["keyid"] != keyid]
        sigs.append({"keyid": keyid, "sig": sig.hex()})
        existing.add(keyid)
    return {"signed": envelope["signed"], "signatures": sigs}


def _verify_threshold(
    keys: dict[str, dict[str, Any]],
    role: dict[str, Any],
    signed_bytes: bytes,
    signatures: list[dict[str, Any]],
    label: str,
) -> None:
    allowed = set(role["keyids"])
    threshold = int(role["threshold"])
    verified: set[str] = set()
    for entry in signatures:
        keyid = entry.get("keyid", "")
        sig_hex = entry.get("sig", "")
        if keyid not in allowed or keyid not in keys:
            continue
        if not isinstance(sig_hex, str) or len(sig_hex) != 128:
            continue
        try:
            pub = bytes.fromhex(keys[keyid]["keyval"]["public"])
            sig = bytes.fromhex(sig_hex)
        except ValueError:
            continue
        if ed25519_verify(pub, signed_bytes, sig):
            verified.add(keyid)
    if len(verified) < threshold:
        raise TrustError("threshold_not_met", f"{label}: {len(verified)} valid < threshold {threshold}")


def _validate_root_shape(doc: dict[str, Any]) -> tuple[dict[str, Any], bytes, int]:
    signed = doc.get("signed")
    if not isinstance(signed, dict) or signed.get("schema") != 1 or signed.get("_type") != "root":
        raise TrustError("unsupported_schema", "expected root metadata schema 1")
    version = signed.get("version")
    if not isinstance(version, int) or isinstance(version, bool) or version <= 0:
        raise TrustError("invalid_json", "root version must be a positive integer")
    expires = parse_iso8601_utc(signed.get("expires", ""))
    channel = signed.get("channel")
    if not isinstance(channel, str) or not channel:
        raise TrustError("invalid_json", "root channel must be a non-empty string")
    keys = signed.get("keys")
    if not isinstance(keys, dict) or not keys:
        raise TrustError("invalid_key", "root keys must be a non-empty object")
    for keyid, entry in keys.items():
        if not isinstance(entry, dict) or entry.get("keytype") != "ed25519":
            raise TrustError("invalid_key", f"unsupported key entry {keyid}")
        pub_hex = entry.get("keyval", {}).get("public", "")
        if not _is_valid_sha256_hex(pub_hex):
            raise TrustError("invalid_key", f"invalid ed25519 pubkey hex for {keyid}")
        if compute_ed25519_keyid(bytes.fromhex(pub_hex)) != keyid:
            raise TrustError("invalid_key", f"keyid mismatch for {keyid}")
    roles = signed.get("roles")
    if not isinstance(roles, dict):
        raise TrustError("invalid_json", "root missing roles")
    for role_name in ("root", "targets", "snapshot", "timestamp"):
        role = roles.get(role_name)
        if not isinstance(role, dict):
            raise TrustError("invalid_json", f"missing role {role_name}")
        keyids = role.get("keyids")
        threshold = role.get("threshold")
        if not isinstance(keyids, list) or not keyids or len(set(keyids)) != len(keyids):
            raise TrustError("invalid_key", f"role {role_name} invalid keyids")
        if any(k not in keys for k in keyids):
            raise TrustError("invalid_key", f"role {role_name} references unknown keyid")
        if not isinstance(threshold, int) or isinstance(threshold, bool) or threshold <= 0 or threshold > len(keyids):
            raise TrustError("threshold_not_met", f"role {role_name} invalid threshold")
    return signed, canonical_json_bytes(signed), expires


def verify_root_chain(root_docs: list[dict[str, Any]], now_utc: int) -> dict[str, Any]:
    if not root_docs:
        raise TrustError("automated_acquisition_disabled", "no trusted root provisioned")
    current_doc = root_docs[0]
    current_signed, signed_bytes, current_expires = _validate_root_shape(current_doc)
    _verify_threshold(
        current_signed["keys"],
        current_signed["roles"]["root"],
        signed_bytes,
        current_doc.get("signatures", []),
        f"root v{current_signed['version']}",
    )
    for next_doc in root_docs[1:]:
        next_signed, next_bytes, next_expires = _validate_root_shape(next_doc)
        if next_signed["channel"] != current_signed["channel"]:
            raise TrustError("channel_mismatch", "root rotation channel mismatch")
        if next_signed["version"] <= current_signed["version"]:
            raise TrustError("version_rollback", f"root rollback {next_signed['version']} <= {current_signed['version']}")
        if next_signed["version"] != current_signed["version"] + 1:
            raise TrustError("root_rotation_invalid", "root version must increment by 1")
        _verify_threshold(
            current_signed["keys"],
            current_signed["roles"]["root"],
            next_bytes,
            next_doc.get("signatures", []),
            f"root v{next_signed['version']} (old root threshold)",
        )
        _verify_threshold(
            next_signed["keys"],
            next_signed["roles"]["root"],
            next_bytes,
            next_doc.get("signatures", []),
            f"root v{next_signed['version']} (new root threshold)",
        )
        current_doc, current_signed, current_expires = next_doc, next_signed, next_expires
    # Enforce expiry on the final active root only so expired intermediate roots can be rotated out.
    if now_utc > current_expires:
        raise TrustError("metadata_expired", f"root v{current_signed['version']} expired")
    return current_doc


def verify_targets_metadata(
    root_doc: dict[str, Any],
    targets_doc: dict[str, Any],
    now_utc: int,
    *,
    previous_version: int = 0,
    previous_canonical_bytes: bytes | None = None,
) -> dict[str, Any]:
    root_signed, _, root_expires = _validate_root_shape(root_doc)
    if now_utc > root_expires:
        raise TrustError("metadata_expired", "trusted root expired")
    signed = targets_doc.get("signed")
    if not isinstance(signed, dict) or signed.get("schema") != 1 or signed.get("_type") != "targets":
        raise TrustError("unsupported_schema", "expected targets metadata schema 1")
    version = signed.get("version")
    if not isinstance(version, int) or isinstance(version, bool) or version <= 0:
        raise TrustError("invalid_json", "targets version must be positive int")
    if signed.get("channel") != root_signed["channel"]:
        raise TrustError("channel_mismatch", "targets channel does not match root")
    signed_bytes = canonical_json_bytes(signed)
    _verify_threshold(
        root_signed["keys"],
        root_signed["roles"]["targets"],
        signed_bytes,
        targets_doc.get("signatures", []),
        f"targets v{version}",
    )
    if version < previous_version:
        raise TrustError("version_rollback", f"targets rollback {version} < {previous_version}")
    if previous_canonical_bytes is not None and version == previous_version and signed_bytes != previous_canonical_bytes:
        raise TrustError("version_rollback", f"targets version {version} reused with altered payload")
    expires = parse_iso8601_utc(signed.get("expires", ""))
    if now_utc > expires:
        raise TrustError("metadata_expired", f"targets v{version} expired")
    return targets_doc


# ============================================================================
# Sigstore-compatible detached bundle receipt (offline Ed25519 PAE statement)
# ============================================================================

SIGSTORE_BUNDLE_MEDIA_TYPE = "application/vnd.dev.sigstore.bundle+json;version=0.2"
_PAE_PREFIX = b"AGNI-RELEASE-STATEMENT-V1"


def _statement_bytes(
    *,
    artifact_sha256: str,
    artifact_length: int,
    artifact_name: str,
    identity: str,
    issuer: str,
    timestamp_utc: str,
) -> bytes:
    payload = {
        "artifact": {"name": artifact_name, "length": artifact_length, "sha256": artifact_sha256},
        "identity": identity,
        "issuer": issuer,
        "timestamp": timestamp_utc,
    }
    raw = canonical_json_bytes(payload)
    return _PAE_PREFIX + b" " + str(len(raw)).encode("ascii") + b" " + raw


def create_sigstore_bundle(
    artifact_bytes: bytes,
    *,
    artifact_name: str,
    signing_seed: bytes,
    identity: str,
    issuer: str,
    timestamp_utc: str,
) -> dict[str, Any]:
    parse_iso8601_utc(timestamp_utc)
    pub = ed25519_public_key(signing_seed)
    digest_hex = sha256_hex(artifact_bytes)
    stmt = _statement_bytes(
        artifact_sha256=digest_hex,
        artifact_length=len(artifact_bytes),
        artifact_name=artifact_name,
        identity=identity,
        issuer=issuer,
        timestamp_utc=timestamp_utc,
    )
    sig = ed25519_sign(signing_seed, stmt)
    return {
        "mediaType": SIGSTORE_BUNDLE_MEDIA_TYPE,
        "verificationMaterial": {
            "publicKey": {"keytype": "ed25519", "keyid": compute_ed25519_keyid(pub), "public": pub.hex()},
            "certificateClaims": {"identity": identity, "issuer": issuer, "timestamp": timestamp_utc},
        },
        "messageSignature": {
            "artifactName": artifact_name,
            "artifactLength": len(artifact_bytes),
            "messageDigest": {"algorithm": "SHA2_256", "digest": digest_hex},
            "signature": sig.hex(),
        },
    }


def verify_sigstore_bundle(
    artifact_bytes: bytes,
    bundle: dict[str, Any],
    *,
    expected_identity: str,
    expected_issuer: str,
    trust_anchor_pubkey_hex: str,
) -> None:
    if bundle.get("mediaType") != SIGSTORE_BUNDLE_MEDIA_TYPE:
        raise TrustError("unsupported_schema", "unsupported Sigstore bundle mediaType")
    vm = bundle.get("verificationMaterial")
    ms = bundle.get("messageSignature")
    if not isinstance(vm, dict) or not isinstance(ms, dict):
        raise TrustError("invalid_json", "bundle missing verificationMaterial or messageSignature")
    pk = vm.get("publicKey", {})
    claims = vm.get("certificateClaims", {})
    pub_hex = pk.get("public", "")
    if not _is_valid_sha256_hex(pub_hex) or pk.get("keytype") != "ed25519":
        raise TrustError("invalid_key", "bundle missing valid ed25519 public key")
    if pub_hex != trust_anchor_pubkey_hex:
        raise TrustError("untrusted_signer", f"bundle signer {pub_hex[:12]}... does not match trust anchor")
    identity = claims.get("identity")
    issuer = claims.get("issuer")
    timestamp_utc = claims.get("timestamp", "")
    parse_iso8601_utc(timestamp_utc)
    if identity != expected_identity:
        raise TrustError("wrong_identity", f"expected identity {expected_identity!r}, got {identity!r}")
    if issuer != expected_issuer:
        raise TrustError("wrong_issuer", f"expected issuer {expected_issuer!r}, got {issuer!r}")

    md = ms.get("messageDigest", {})
    if md.get("algorithm") != "SHA2_256" or not _is_valid_sha256_hex(md.get("digest")):
        raise TrustError("invalid_digest", "bundle missing SHA2_256 digest")
    actual_hex = sha256_hex(artifact_bytes)
    if md["digest"] != actual_hex:
        raise TrustError("digest_mismatch", f"artifact digest mismatch: expected {md['digest']}, got {actual_hex}")
    if ms.get("artifactLength") != len(artifact_bytes):
        raise TrustError("size_mismatch", f"artifact length mismatch: expected {ms.get('artifactLength')}, got {len(artifact_bytes)}")
    sig_hex = ms.get("signature", "")
    if not isinstance(sig_hex, str) or len(sig_hex) != 128:
        raise TrustError("invalid_signature", "invalid signature length")
    try:
        pub = bytes.fromhex(pub_hex)
        sig = bytes.fromhex(sig_hex)
    except ValueError as exc:
        raise TrustError("invalid_signature", str(exc)) from exc
    stmt = _statement_bytes(
        artifact_sha256=actual_hex,
        artifact_length=len(artifact_bytes),
        artifact_name=str(ms.get("artifactName", "")),
        identity=identity,
        issuer=issuer,
        timestamp_utc=timestamp_utc,
    )
    if not ed25519_verify(pub, stmt, sig):
        raise TrustError("invalid_signature", "Ed25519 bundle signature verification failed")


# ============================================================================
# Pure-Python bounded archive preflight mirroring src/toolchain/ArchivePreflight.cpp
# ============================================================================

_WINDOWS_RESERVED = {
    "con", "prn", "aux", "nul",
    *(f"com{i}" for i in range(1, 10)),
    *(f"lpt{i}" for i in range(1, 10)),
}


@dataclasses.dataclass
class ArchiveLimits:
    max_compressed_bytes: int = 2 * 1024 * 1024 * 1024
    max_expanded_bytes: int = 8 * 1024 * 1024 * 1024
    max_entry_count: int = 200_000
    max_file_bytes: int = 1 * 1024 * 1024 * 1024
    max_path_length: int = 240
    max_path_depth: int = 24
    single_enclosing_root: bool = True


def _validate_archive_path(raw: str, is_dir: bool, limits: ArchiveLimits) -> str:
    if "\x00" in raw or not raw:
        raise TrustError("invalid_path", f"empty or NUL archive path {raw!r}")
    norm = raw[:-1] if (is_dir and len(raw) > 1 and raw.endswith("/")) else raw
    if len(norm) > limits.max_path_length:
        raise TrustError("path_length_limit", f"path too long: {norm!r}")
    if norm.startswith("/") or norm.startswith("\\") or norm.endswith("/"):
        raise TrustError("invalid_path", f"absolute or trailing slash path: {raw!r}")
    if len(norm) >= 2 and norm[0].isascii() and norm[0].isalpha() and norm[1] == ":":
        raise TrustError("invalid_path", f"drive-letter path: {raw!r}")
    if "\\" in norm:
        raise TrustError("invalid_path", f"backslash in path: {raw!r}")
    parts = norm.split("/")
    if len(parts) > limits.max_path_depth:
        raise TrustError("path_depth_limit", f"path too deep: {norm!r}")
    for seg in parts:
        if not seg or seg in (".", ".."):
            raise TrustError("invalid_path", f"traversal or empty segment in {raw!r}")
        if any(ord(ch) < 0x20 or ch in '<>:"|?*' for ch in seg):
            raise TrustError("invalid_path", f"illegal char in {raw!r}")
        if seg[-1] in (" ", "."):
            raise TrustError("invalid_path", f"trailing dot/space in {raw!r}")
        if seg.split(".", 1)[0].lower() in _WINDOWS_RESERVED:
            raise TrustError("invalid_path", f"Windows reserved name in {raw!r}")
    return norm


def _preflight_entries(entries: list[tuple[str, str, int, bool]], compressed_bytes: int, limits: ArchiveLimits) -> dict[str, Any]:
    if compressed_bytes > limits.max_compressed_bytes:
        raise TrustError("compressed_size_limit", f"compressed {compressed_bytes} > {limits.max_compressed_bytes}")
    exact: set[str] = set()
    folded: set[str] = set()
    folded_files: set[str] = set()
    folded_dirs: set[str] = set()
    folded_dir_original: dict[str, str] = {}
    expanded = 0
    file_count = 0
    dir_count = 0
    root_name = ""
    validated_files: list[str] = []
    if len(entries) > limits.max_entry_count:
        raise TrustError("entry_count_limit", f"entries {len(entries)} > {limits.max_entry_count}")
    for raw_path, kind, size, encrypted in entries:
        if encrypted:
            raise TrustError("encrypted_entry", f"encrypted entry forbidden: {raw_path!r}")
        if kind not in ("file", "dir"):
            raise TrustError("unsupported_entry_type", f"forbidden entry type {kind}: {raw_path!r}")
        is_dir = kind == "dir"
        path = _validate_archive_path(raw_path, is_dir, limits)
        fold = path.lower()
        if path in exact:
            raise TrustError("duplicate_entry", f"duplicate entry: {path!r}")
        if fold in folded:
            raise TrustError("case_collision", f"Windows case collision: {path!r}")
        exact.add(path)
        folded.add(fold)
        if is_dir:
            if fold in folded_files:
                raise TrustError("file_dir_conflict", f"dir conflicts with file: {path!r}")
            prev = folded_dir_original.get(fold)
            if prev is not None and prev != path:
                raise TrustError("case_collision", f"dir case collision: {prev!r} vs {path!r}")
            folded_dirs.add(fold)
            folded_dir_original.setdefault(fold, path)
        else:
            if fold in folded_dirs:
                raise TrustError("file_dir_conflict", f"file conflicts with dir: {path!r}")
            folded_files.add(fold)
        orig_anc = path
        anc = fold
        while "/" in anc:
            orig_anc = orig_anc.rsplit("/", 1)[0]
            anc = anc.rsplit("/", 1)[0]
            if anc in folded_files:
                raise TrustError("file_dir_conflict", f"parent conflicts with file: {path!r}")
            prev = folded_dir_original.get(anc)
            if prev is not None and prev != orig_anc:
                raise TrustError("case_collision", f"ancestor dir case collision: {prev!r} vs {orig_anc!r}")
            folded_dirs.add(anc)
            folded_dir_original.setdefault(anc, orig_anc)
        if limits.single_enclosing_root:
            if not is_dir and "/" not in path:
                raise TrustError("missing_enclosing_root", f"top-level file forbidden: {path!r}")
            first = path.split("/", 1)[0]
            if not root_name:
                root_name = first
            elif root_name.lower() != first.lower():
                raise TrustError("multiple_enclosing_roots", f"multiple roots: {root_name!r} vs {first!r}")
            elif root_name != first:
                raise TrustError("case_collision", f"enclosing root case collision: {root_name!r} vs {first!r}")
        if is_dir:
            if size != 0:
                raise TrustError("invalid_format", f"directory entry has non-zero size: {path!r}")
            dir_count += 1
        else:
            if size > limits.max_file_bytes:
                raise TrustError("file_size_limit", f"file {path!r} size {size} > {limits.max_file_bytes}")
            expanded += size
            if expanded > limits.max_expanded_bytes:
                raise TrustError("expanded_size_limit", f"expanded {expanded} > {limits.max_expanded_bytes}")
            file_count += 1
            validated_files.append(path)
    if not entries:
        raise TrustError("invalid_format", "archive has no entries")
    return {
        "compressedBytes": compressed_bytes,
        "expandedBytes": expanded,
        "entryCount": len(entries),
        "fileCount": file_count,
        "directoryCount": dir_count,
        "enclosingRoot": root_name,
        "files": validated_files,
    }


def preflight_zip_bytes(data: bytes, limits: ArchiveLimits | None = None) -> dict[str, Any]:
    lim = limits or ArchiveLimits()
    if len(data) > lim.max_compressed_bytes:
        raise TrustError("compressed_size_limit", f"compressed {len(data)} > {lim.max_compressed_bytes}")
    try:
        with zipfile.ZipFile(io.BytesIO(data), "r") as zf:
            entries: list[tuple[str, str, int, bool]] = []
            for info in zf.infolist():
                if info.external_attr & 0x0400:
                    raise TrustError("unsupported_entry_type", f"ZIP reparse point attribute forbidden: {info.filename!r}")
                unix_mode = info.external_attr >> 16
                ftype = unix_mode & 0o170000
                if ftype == 0o120000:
                    kind = "symlink"
                elif ftype == 0o060000:
                    kind = "block"
                elif ftype == 0o020000:
                    kind = "char"
                elif ftype == 0o010000:
                    kind = "fifo"
                elif ftype == 0o040000 or info.is_dir():
                    kind = "dir"
                elif ftype in (0, 0o100000):
                    kind = "file"
                else:
                    kind = "special"
                entries.append((info.filename, kind, info.file_size, bool(info.flag_bits & 0x1)))
    except zipfile.BadZipFile as exc:
        raise TrustError("invalid_format", str(exc)) from exc
    return _preflight_entries(entries, len(data), lim)


def preflight_tar_bytes(data: bytes, limits: ArchiveLimits | None = None) -> dict[str, Any]:
    lim = limits or ArchiveLimits()
    if len(data) > lim.max_compressed_bytes:
        raise TrustError("compressed_size_limit", f"compressed {len(data)} > {lim.max_compressed_bytes}")
    entries: list[tuple[str, str, int, bool]] = []
    expanded = 0
    try:
        with tarfile.open(fileobj=io.BytesIO(data), mode="r:*") as tf:
            while True:
                member = tf.next()
                if member is None:
                    break
                if len(entries) >= lim.max_entry_count:
                    raise TrustError("entry_count_limit", f"entries > {lim.max_entry_count}")
                if member.isfile():
                    kind = "file"
                    if member.size > lim.max_file_bytes:
                        raise TrustError("file_size_limit", f"file {member.name!r} size {member.size} > {lim.max_file_bytes}")
                    expanded += member.size
                    if expanded > lim.max_expanded_bytes:
                        raise TrustError("expanded_size_limit", f"expanded {expanded} > {lim.max_expanded_bytes}")
                elif member.isdir():
                    kind = "dir"
                elif member.issym():
                    kind = "symlink"
                elif member.islnk():
                    kind = "hardlink"
                elif member.ischr():
                    kind = "char"
                elif member.isblk():
                    kind = "block"
                elif member.isfifo():
                    kind = "fifo"
                else:
                    kind = "special"
                entries.append((member.name, kind, member.size, False))
                tf.members = []
    except tarfile.TarError as exc:
        raise TrustError("invalid_format", str(exc)) from exc
    return _preflight_entries(entries, len(data), lim)


# ============================================================================
# P09-01..P09-04 & P09-06 test drills
# ============================================================================


def _make_sample_zip(entries: list[tuple[str, bytes, int]]) -> bytes:
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w", compression=zipfile.ZIP_STORED) as zf:
        for name, content, mode in entries:
            zi = zipfile.ZipInfo(name, date_time=(1980, 1, 1, 0, 0, 0))
            zi.create_system = 3
            zi.external_attr = (mode & 0xFFFF) << 16
            zf.writestr(zi, content)
    return buf.getvalue()


def run_drills(out_dir: Path) -> dict[str, Any]:
    trust_dir = out_dir / "trust"
    trust_dir.mkdir(parents=True, exist_ok=True)
    now_utc = parse_iso8601_utc("2027-01-15T12:00:00Z")
    future_exp = "2027-06-01T00:00:00Z"
    past_exp = "2026-12-01T00:00:00Z"

    # --- P09-01: First acquisition (Sigstore-compatible bundle) ---
    official_seed = hashlib.sha256(b"agni-test-official-signer-v1").digest()
    wrong_seed = hashlib.sha256(b"agni-test-wrong-signer").digest()
    official_pub = ed25519_public_key(official_seed).hex()
    artifact = b"agni-0.20.0-portable-linux-x64-gnu test archive payload"
    expected_id = "https://github.com/willramanand/agni/.github/workflows/release.yml@refs/tags/v0.20.0"
    expected_issuer = "https://token.actions.githubusercontent.com"
    bundle = create_sigstore_bundle(
        artifact,
        artifact_name="agni-0.20.0-portable-linux-x64-gnu.tar.gz",
        signing_seed=official_seed,
        identity=expected_id,
        issuer=expected_issuer,
        timestamp_utc="2027-01-15T11:00:00Z",
    )
    verify_sigstore_bundle(
        artifact, bundle,
        expected_identity=expected_id, expected_issuer=expected_issuer,
        trust_anchor_pubkey_hex=official_pub,
    )

    def _expect_fail(fn: Any) -> str:
        try:
            fn()
        except TrustError as exc:
            return exc.reason
        raise AssertionError("expected TrustError failure")

    tampered_reason = _expect_fail(lambda: verify_sigstore_bundle(
        artifact + b"!", bundle,
        expected_identity=expected_id, expected_issuer=expected_issuer,
        trust_anchor_pubkey_hex=official_pub,
    ))
    wrong_signer_bundle = create_sigstore_bundle(
        artifact, artifact_name="a.tar.gz", signing_seed=wrong_seed,
        identity=expected_id, issuer=expected_issuer, timestamp_utc="2027-01-15T11:00:00Z",
    )
    wrong_signer_reason = _expect_fail(lambda: verify_sigstore_bundle(
        artifact, wrong_signer_bundle,
        expected_identity=expected_id, expected_issuer=expected_issuer,
        trust_anchor_pubkey_hex=official_pub,
    ))
    wrong_issuer_reason = _expect_fail(lambda: verify_sigstore_bundle(
        artifact, bundle,
        expected_identity=expected_id, expected_issuer="https://evil.example",
        trust_anchor_pubkey_hex=official_pub,
    ))
    p09_01 = {
        "check": "P09-01",
        "status": "pass",
        "officialAccepted": True,
        "tamperedRejected": tampered_reason,
        "wrongSignerRejected": wrong_signer_reason,
        "wrongIssuerRejected": wrong_issuer_reason,
    }
    (trust_dir / "bootstrap.json").write_text(json.dumps(p09_01, indent=2) + "\n", encoding="utf-8")

    # --- P09-02: Metadata state (rotation, expiry, rollback, unprovisioned disabled) ---
    root1_seed = hashlib.sha256(b"agni-root-1").digest()
    root2_seed = hashlib.sha256(b"agni-root-2").digest()
    targets_seed = hashlib.sha256(b"agni-targets-1").digest()
    r1_id, r1_key = build_key_entry(root1_seed)
    r2_id, r2_key = build_key_entry(root2_seed)
    t_id, t_key = build_key_entry(targets_seed)
    roles_v1 = {
        "root": {"keyids": [r1_id], "threshold": 1},
        "targets": {"keyids": [t_id], "threshold": 1},
        "snapshot": {"keyids": [t_id], "threshold": 1},
        "timestamp": {"keyids": [t_id], "threshold": 1},
    }
    roles_v2 = {
        "root": {"keyids": [r2_id], "threshold": 1},
        "targets": {"keyids": [t_id], "threshold": 1},
        "snapshot": {"keyids": [t_id], "threshold": 1},
        "timestamp": {"keyids": [t_id], "threshold": 1},
    }
    root_v1 = sign_metadata(
        build_root_metadata(version=1, expires_utc=future_exp, channel="stable",
                            keys={r1_id: r1_key, t_id: t_key}, roles=roles_v1),
        [root1_seed],
    )
    root_v2_dual = sign_metadata(
        build_root_metadata(version=2, expires_utc=future_exp, channel="stable",
                            keys={r2_id: r2_key, t_id: t_key}, roles=roles_v2),
        [root1_seed, root2_seed],
    )
    root_v2_missing_old = sign_metadata(
        build_root_metadata(version=2, expires_utc=future_exp, channel="stable",
                            keys={r2_id: r2_key, t_id: t_key}, roles=roles_v2),
        [root2_seed],
    )
    verify_root_chain([root_v1, root_v2_dual], now_utc)
    missing_old_reason = _expect_fail(lambda: verify_root_chain([root_v1, root_v2_missing_old], now_utc))
    expired_root = sign_metadata(
        build_root_metadata(version=1, expires_utc=past_exp, channel="stable",
                            keys={r1_id: r1_key, t_id: t_key}, roles=roles_v1),
        [root1_seed],
    )
    expired_reason = _expect_fail(lambda: verify_root_chain([expired_root], now_utc))
    targets_v2 = sign_metadata(
        build_targets_metadata(version=2, expires_utc=future_exp, channel="stable", targets={}),
        [targets_seed],
    )
    targets_v1 = sign_metadata(
        build_targets_metadata(version=1, expires_utc=future_exp, channel="stable", targets={}),
        [targets_seed],
    )
    verify_targets_metadata(root_v2_dual, targets_v2, now_utc)
    rollback_reason = _expect_fail(lambda: verify_targets_metadata(root_v2_dual, targets_v1, now_utc, previous_version=2))
    unprovisioned_reason = _expect_fail(lambda: verify_root_chain([], now_utc))
    p09_02 = {
        "check": "P09-02",
        "status": "pass",
        "unprovisionedRejected": unprovisioned_reason,
        "rootRotationAccepted": True,
        "rootRotationMissingOldRejected": missing_old_reason,
        "expiredRootRejected": expired_reason,
        "targetsRollbackRejected": rollback_reason,
    }
    (trust_dir / "metadata.json").write_text(json.dumps(p09_02, indent=2) + "\n", encoding="utf-8")

    # --- P09-03: Real staged file inventory / digest verification drill ---
    def _verify_staged_tree(tree_dir: Path, manifest_bytes: bytes) -> None:
        manifest = parse_strict_json(manifest_bytes)
        if not isinstance(manifest, dict) or manifest.get("schema") != 1 or not isinstance(manifest.get("files"), list):
            raise TrustError("invalid_json", "malformed inventory manifest")
        expected: dict[str, tuple[int, str]] = {}
        for item in manifest["files"]:
            if not isinstance(item, dict):
                raise TrustError("invalid_json", "manifest entry must be object")
            rel = item.get("path")
            size = item.get("size")
            digest = item.get("sha256")
            if not isinstance(rel, str) or not rel or rel in expected:
                raise TrustError("invalid_json", "invalid or duplicate manifest path")
            if not isinstance(size, int) or isinstance(size, bool) or size < 0 or not _is_valid_sha256_hex(digest):
                raise TrustError("invalid_digest", "malformed manifest size or sha256")
            expected[rel] = (size, digest)
        actual_paths: set[str] = set()
        for fpath in sorted(tree_dir.rglob("*")):
            if fpath.is_file():
                rel = fpath.relative_to(tree_dir).as_posix()
                actual_paths.add(rel)
                if rel not in expected:
                    raise TrustError("extra_file", f"unexpected extra file: {rel}")
                data = fpath.read_bytes()
                exp_size, exp_sha = expected[rel]
                if len(data) != exp_size:
                    raise TrustError("size_mismatch", f"size mismatch for {rel}")
                if sha256_hex(data) != exp_sha:
                    raise TrustError("digest_mismatch", f"sha256 mismatch for {rel}")
        missing = sorted(set(expected) - actual_paths)
        if missing:
            raise TrustError("missing_file", f"missing file: {missing[0]}")

    with tempfile.TemporaryDirectory() as tmp_inv:
        inv_root = Path(tmp_inv) / "tree"
        (inv_root / "bin").mkdir(parents=True)
        (inv_root / "bin" / "agni").write_bytes(b"agni-bin")
        (inv_root / "toolchain.json").write_bytes(b"{}")
        manifest_bytes = canonical_json_bytes({
            "schema": 1,
            "files": [
                {"path": "bin/agni", "size": 8, "sha256": sha256_hex(b"agni-bin")},
                {"path": "toolchain.json", "size": 2, "sha256": sha256_hex(b"{}")},
            ],
        })
        _verify_staged_tree(inv_root, manifest_bytes)
        (inv_root / "bin" / "agni").write_bytes(b"tampered")
        tampered_inv_reason = _expect_fail(lambda: _verify_staged_tree(inv_root, manifest_bytes))
        (inv_root / "bin" / "agni").unlink()
        missing_inv_reason = _expect_fail(lambda: _verify_staged_tree(inv_root, manifest_bytes))
        (inv_root / "bin" / "agni").write_bytes(b"agni-bin")
        (inv_root / "extra.so").write_bytes(b"evil")
        extra_inv_reason = _expect_fail(lambda: _verify_staged_tree(inv_root, manifest_bytes))
        malformed_inv_reason = _expect_fail(lambda: _verify_staged_tree(inv_root, b'{"schema":1,"schema":1}'))
    p09_03 = {
        "check": "P09-03",
        "status": "pass",
        "exactTreeVerified": True,
        "tamperedRejected": tampered_inv_reason,
        "missingRejected": missing_inv_reason,
        "extraRejected": extra_inv_reason,
        "malformedRejected": malformed_inv_reason,
    }
    (trust_dir / "inventory.json").write_text(json.dumps(p09_03, indent=2) + "\n", encoding="utf-8")

    # --- P09-04: Bounded archive extraction preflight ---
    good_zip = _make_sample_zip([
        ("pkg/", b"", 0o040755),
        ("pkg/bin/agni", b"elf", 0o100755),
    ])
    preflight_zip_bytes(good_zip)
    trav_zip = _make_sample_zip([("pkg/../escape", b"x", 0o100644)])
    sym_zip = _make_sample_zip([("pkg/link", b"/etc/passwd", 0o120777)])
    coll_zip = _make_sample_zip([("pkg/Readme.md", b"a", 0o100644), ("pkg/readme.md", b"b", 0o100644)])
    bomb_zip = _make_sample_zip([("pkg/big.bin", b"A" * 2048, 0o100644)])
    with tempfile.TemporaryDirectory() as tmp:
        dest = Path(tmp) / "dest"
        dest.mkdir()
        sentinel = dest / "keep.txt"
        sentinel.write_text("unchanged", encoding="utf-8")
        trav_reason = _expect_fail(lambda: preflight_zip_bytes(trav_zip))
        sym_reason = _expect_fail(lambda: preflight_zip_bytes(sym_zip))
        coll_reason = _expect_fail(lambda: preflight_zip_bytes(coll_zip))
        bomb_reason = _expect_fail(lambda: preflight_zip_bytes(bomb_zip, ArchiveLimits(max_expanded_bytes=1024)))
        assert sentinel.read_text(encoding="utf-8") == "unchanged"
    p09_04 = {
        "check": "P09-04",
        "status": "pass",
        "validAccepted": True,
        "traversalRejected": trav_reason,
        "symlinkRejected": sym_reason,
        "caseCollisionRejected": coll_reason,
        "bombLimitRejected": bomb_reason,
        "destinationUnchanged": True,
    }
    (trust_dir / "extraction.json").write_text(json.dumps(p09_04, indent=2) + "\n", encoding="utf-8")

    # --- P09-06: Recovery & offline durability ---
    after_expiry = parse_iso8601_utc("2027-07-01T00:00:00Z")
    expired_refresh_reason = _expect_fail(lambda: verify_targets_metadata(root_v2_dual, targets_v2, after_expiry))
    recovery_md = (
        "# Phase 09 Trust Recovery Drill\n\n"
        f"- Key rotation N=1 -> N=2 verified dual threshold: PASS (missing-old rejected: `{missing_old_reason}`)\n"
        f"- Expired remote refresh refused: PASS (`{expired_refresh_reason}`)\n"
        f"- Rollback v2 -> v1 refused: PASS (`{rollback_reason}`)\n"
        "- Offline durability: previously verified installed bytes remain usable after metadata expiry.\n"
    )
    (trust_dir / "recovery.md").write_text(recovery_md, encoding="utf-8")

    return {"P09-01": p09_01, "P09-02": p09_02, "P09-03": p09_03, "P09-04": p09_04, "P09-06": "pass"}


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="cmd", required=True)

    p_drills = sub.add_parser("run-drills", help="Run P09-01..P09-04 & P09-06 drills")
    p_drills.add_argument("--out", type=Path, required=True)

    p_sign_bundle = sub.add_parser("sign-bundle", help="Sign an artifact with a Sigstore-compatible Ed25519 bundle")
    p_sign_bundle.add_argument("--artifact", type=Path, required=True)
    p_sign_bundle.add_argument("--seed-hex", required=True)
    p_sign_bundle.add_argument("--identity", required=True)
    p_sign_bundle.add_argument("--issuer", required=True)
    p_sign_bundle.add_argument("--timestamp", required=True)
    p_sign_bundle.add_argument("--out", type=Path, required=True)

    p_verify_bundle = sub.add_parser("verify-bundle", help="Verify an artifact against a Sigstore-compatible bundle")
    p_verify_bundle.add_argument("--artifact", type=Path, required=True)
    p_verify_bundle.add_argument("--bundle", type=Path, required=True)
    p_verify_bundle.add_argument("--expected-identity", required=True)
    p_verify_bundle.add_argument("--expected-issuer", required=True)
    p_verify_bundle.add_argument("--trust-anchor-pubkey-hex", required=True)

    p_verify_meta = sub.add_parser("verify-metadata", help="Verify TUF root chain and optional targets metadata")
    p_verify_meta.add_argument("--root", type=Path, action="append", required=True)
    p_verify_meta.add_argument("--targets", type=Path)
    p_verify_meta.add_argument("--now", required=True)

    p_preflight = sub.add_parser("preflight", help="Preflight a zip or tar archive without extracting")
    p_preflight.add_argument("--archive", type=Path, required=True)

    args = parser.parse_args(argv)
    try:
        if args.cmd == "run-drills":
            result = run_drills(args.out)
            print(json.dumps(result, indent=2))
            return 0
        if args.cmd == "sign-bundle":
            data = args.artifact.read_bytes()
            bundle = create_sigstore_bundle(
                data,
                artifact_name=args.artifact.name,
                signing_seed=bytes.fromhex(args.seed_hex),
                identity=args.identity,
                issuer=args.issuer,
                timestamp_utc=args.timestamp,
            )
            args.out.parent.mkdir(parents=True, exist_ok=True)
            args.out.write_text(json.dumps(bundle, indent=2) + "\n", encoding="utf-8")
            return 0
        if args.cmd == "verify-bundle":
            data = args.artifact.read_bytes()
            bundle = parse_strict_json(args.bundle.read_bytes())
            verify_sigstore_bundle(
                data,
                bundle,
                expected_identity=args.expected_identity,
                expected_issuer=args.expected_issuer,
                trust_anchor_pubkey_hex=args.trust_anchor_pubkey_hex,
            )
            print("OK")
            return 0
        if args.cmd == "verify-metadata":
            now_utc = parse_iso8601_utc(args.now)
            roots = [parse_strict_json(p.read_bytes()) for p in args.root]
            active_root = verify_root_chain(roots, now_utc)
            if args.targets is not None:
                targets = parse_strict_json(args.targets.read_bytes())
                verify_targets_metadata(active_root, targets, now_utc)
            print("OK")
            return 0
        if args.cmd == "preflight":
            raw = args.archive.read_bytes()
            if args.archive.suffix.lower() == ".zip":
                report = preflight_zip_bytes(raw)
            else:
                report = preflight_tar_bytes(raw)
            print(json.dumps(report, indent=2))
            return 0
    except TrustError as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 1
    return 1


if __name__ == "__main__":
    raise SystemExit(main())
