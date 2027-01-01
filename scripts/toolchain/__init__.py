"""Portable toolchain policy, inventory, and baseline probe utilities (Phase 01+)."""

from __future__ import annotations

import hashlib
import json
from pathlib import Path
from typing import Any

REPO_ROOT = Path(__file__).resolve().parents[2]
POLICY_PATH = REPO_ROOT / "cmake" / "PortableToolchains.json"
HOST_TOOLCHAINS_PATH = REPO_ROOT / "cmake" / "HostToolchains.json"


def _reject_duplicate_keys(pairs: list[tuple[str, Any]]) -> dict[str, Any]:
    obj: dict[str, Any] = {}
    for key, value in pairs:
        if key in obj:
            raise ValueError(f"duplicate JSON key: {key!r}")
        obj[key] = value
    return obj


def load_strict_json(path: Path) -> dict[str, Any]:
    data = json.loads(path.read_text(encoding="utf-8"), object_pairs_hook=_reject_duplicate_keys)
    if not isinstance(data, dict):
        raise ValueError(f"expected JSON object in {path}")
    return data


def load_portable_policy(path: Path | None = None) -> dict[str, Any]:
    target = path or POLICY_PATH
    return load_strict_json(target)


def load_host_toolchains(path: Path | None = None) -> dict[str, Any]:
    target = path or HOST_TOOLCHAINS_PATH
    return load_strict_json(target)


def resolve_profile_llvm_pin(
    policy: dict[str, Any],
    host_toolchains: dict[str, Any],
    profile: str,
    *,
    pin_kind: str = "release",
) -> str:
    """Resolve the concrete LLVM version string for a profile from HostToolchains.json."""
    profiles = policy["profiles"]
    if profile not in profiles:
        raise ValueError(f"unknown portable profile: {profile!r}")
    entry = profiles[profile]
    host_os = entry["host"]["os"]
    host_arch = entry["host"]["arch"]
    pin_key = entry["llvmPinKey"] if pin_kind == "release" else entry["devLlvmPinKey"]
    host_entry = host_toolchains.get("hosts", {}).get(host_os, {}).get(host_arch)
    if isinstance(host_entry, dict) and pin_key in host_entry:
        return str(host_entry[pin_key])
    top = host_toolchains.get(pin_key)
    if isinstance(top, str):
        return top
    if isinstance(top, dict) and host_os in top:
        return str(top[host_os])
    raise ValueError(f"cannot resolve LLVM pin {pin_key!r} for {profile} ({host_os}/{host_arch})")


def sha256_file(path: Path) -> tuple[str, int]:
    digest = hashlib.sha256()
    total = 0
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 16), b""):
            digest.update(chunk)
            total += len(chunk)
    return digest.hexdigest(), total
