"""Immutable evidence directory writer and allowlisted public export with redaction canary."""

from __future__ import annotations

import json
import os
from pathlib import Path
import re
from typing import Any

from .stats import summarize_samples

PUBLIC_SAMPLE_ALLOWLIST: frozenset[str] = frozenset(
    {
        "schema",
        "run",
        "session",
        "trial",
        "pair",
        "arm",
        "order",
        "tool",
        "tool_revision",
        "case",
        "edit",
        "source_before",
        "source_after",
        "profile",
        "cache",
        "safety",
        "proof_mode",
        "measurement",
        "wall_ns",
        "cpu_ns",
        "peak_rss_bytes",
        "compiler_exit",
        "oracle",
        "status",
    }
)

_PRIVATE_PATH_RE = re.compile(
    r"([A-Za-z]:\\Users\\[^\\/\s\"']+|[A-Za-z]:/Users/[^/\s\"']+|/home/[^/\s\"']+|/Users/[^/\s\"']+)"
)


def write_evidence_bundle(
    out_dir: Path,
    *,
    manifest: dict[str, Any],
    samples: list[dict[str, Any]],
    reproduce_cmd: str,
    bootstrap_resamples: int = 10_000,
) -> dict[str, Any]:
    out_dir.mkdir(parents=True, exist_ok=True)
    summary = summarize_samples(samples, bootstrap_resamples=bootstrap_resamples)
    (out_dir / "manifest.json").write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    with (out_dir / "samples.ndjson").open("w", encoding="utf-8", newline="\n") as fh:
        for s in samples:
            fh.write(json.dumps(s, sort_keys=True) + "\n")
    (out_dir / "summary.json").write_text(json.dumps(summary, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    (out_dir / "reproduce.sh").write_text(f"#!/usr/bin/env bash\nset -euo pipefail\n{reproduce_cmd}\n", encoding="utf-8")
    return summary


def load_samples_ndjson(path: Path) -> list[dict[str, Any]]:
    samples: list[dict[str, Any]] = []
    for line in path.read_text(encoding="utf-8").splitlines():
        line = line.strip()
        if line:
            samples.append(json.loads(line))
    return samples


def scan_for_private_leaks(obj: Any, *, extra_canaries: tuple[str, ...] = ()) -> list[str]:
    """Recursively scans exported JSON/strings for private absolute paths, usernames, or canaries."""
    leaks: list[str] = []
    user = os.environ.get("USERNAME") or os.environ.get("USER") or ""
    canaries = tuple(c for c in extra_canaries if c)

    def _walk(val: Any, path: str) -> None:
        if isinstance(val, str):
            if _PRIVATE_PATH_RE.search(val):
                leaks.append(f"{path}: private absolute user path leaked")
            if user and len(user) >= 3 and (f"\\{user}\\" in val or f"/{user}/" in val):
                leaks.append(f"{path}: username path segment leaked")
            for c in canaries:
                if c in val:
                    leaks.append(f"{path}: canary token leaked ({c[:12]})")
        elif isinstance(val, dict):
            for k, v in val.items():
                _walk(k, f"{path}.{k}")
                _walk(v, f"{path}.{k}")
        elif isinstance(val, list):
            for idx, item in enumerate(val):
                _walk(item, f"{path}[{idx}]")

    _walk(obj, "$")
    return leaks


def export_public_bundle(
    src_dir: Path,
    dst_dir: Path,
    *,
    extra_canaries: tuple[str, ...] = (),
    bootstrap_resamples: int = 10_000,
) -> dict[str, Any]:
    """Allowlist-exports sanitized public dataset and recomputes summary from exported samples."""
    raw_manifest = json.loads((src_dir / "manifest.json").read_text(encoding="utf-8"))
    raw_samples = load_samples_ndjson(src_dir / "samples.ndjson")

    sanitized_tools: dict[str, Any] = {}
    for name, info in sorted(raw_manifest.get("tools", {}).items()):
        raw_caps = info.get("capabilities", {})
        sanitized_caps: dict[str, Any] = {}
        if isinstance(raw_caps, dict):
            for ck, cv in sorted(raw_caps.items()):
                if isinstance(cv, (bool, int, float)) or cv is None:
                    sanitized_caps[ck] = cv
                elif isinstance(cv, str):
                    # Preserve non-path labels/modes; replace host filesystem paths with boolean presence.
                    if _PRIVATE_PATH_RE.search(cv) or "\\" in cv or "/" in cv:
                        sanitized_caps[ck] = True
                    else:
                        sanitized_caps[ck] = cv
        sanitized_tools[name] = {
            "tool": info.get("tool", name),
            "status": info.get("status", "unknown"),
            "reason": info.get("reason", ""),
            "revision": info.get("revision", "unknown"),
            "capabilities": sanitized_caps,
        }

    pub_manifest = {
        "schema": raw_manifest.get("schema"),
        "run_id": raw_manifest.get("run_id"),
        "created_utc": raw_manifest.get("created_utc"),
        "repo_commit": raw_manifest.get("repo_commit"),
        "repo_dirty": raw_manifest.get("repo_dirty"),
        "host": {
            "os": raw_manifest.get("host", {}).get("os"),
            "machine": raw_manifest.get("host", {}).get("machine"),
            "logical_cpus": raw_manifest.get("host", {}).get("logical_cpus"),
            "memory_bytes": raw_manifest.get("host", {}).get("memory_bytes"),
            "wsl": raw_manifest.get("host", {}).get("wsl"),
        },
        "tools": sanitized_tools,
        "settings": raw_manifest.get("settings", {}),
    }

    pub_samples = [
        {k: v for k, v in s.items() if k in PUBLIC_SAMPLE_ALLOWLIST}
        for s in raw_samples
    ]
    pub_summary = summarize_samples(pub_samples, bootstrap_resamples=bootstrap_resamples)

    leaks = scan_for_private_leaks(
        {"manifest": pub_manifest, "samples": pub_samples, "summary": pub_summary},
        extra_canaries=extra_canaries,
    )
    if leaks:
        raise ValueError("public export blocked by redaction scanner: " + "; ".join(leaks[:5]))

    dst_dir.mkdir(parents=True, exist_ok=True)
    (dst_dir / "manifest.json").write_text(json.dumps(pub_manifest, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    with (dst_dir / "samples.ndjson").open("w", encoding="utf-8", newline="\n") as fh:
        for s in pub_samples:
            fh.write(json.dumps(s, sort_keys=True) + "\n")
    (dst_dir / "summary.json").write_text(json.dumps(pub_summary, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    return pub_summary
