"""Immutable portable candidate descriptor builder and strict validator (W01 / R02).

Creates and validates the schema-1 candidate descriptor binding an exact archive
to its full source commit, release version, workflow run, host/profile/triple/ABI
tuple, compiler binary, host manifests, SDK manifests, build recipe, and frozen
host requirements.
"""

from __future__ import annotations

import argparse
import hashlib
import json
from pathlib import Path
import re
import sys
from typing import Any

ROOT = Path(__file__).resolve().parents[2]
DEFAULT_PLAN_PATH = ROOT / "cmake" / "PortableReleasePlan.json"
DEFAULT_POLICY_PATH = ROOT / "cmake" / "PortableToolchains.json"

DESCRIPTOR_SCHEMA = 1
HEX40_RE = re.compile(r"^[0-9a-f]{40}$")
HEX64_RE = re.compile(r"^[0-9a-f]{64}$")
SEMVER_RE = re.compile(r"^\d+\.\d+\.\d+(?:-[0-9A-Za-z.-]+)?$")

REQUIRED_DESCRIPTOR_FIELDS = frozenset({
    "schema",
    "releaseVersion",
    "sourceCommit",
    "workflowRun",
    "flavor",
    "host",
    "profile",
    "triple",
    "runtimeAbi",
    "archive",
    "compilerSha256",
    "toolchainManifestSha256",
    "hostInventorySha256",
    "sdkManifestSha256",
    "sdkInventorySha256",
    "recipeSha256",
    "requirementsSha256",
})

OPTIONAL_DESCRIPTOR_FIELDS = frozenset({
    "createdUtc",
    "synthetic",
    "notes",
})

ALL_DESCRIPTOR_FIELDS = REQUIRED_DESCRIPTOR_FIELDS | OPTIONAL_DESCRIPTOR_FIELDS


class DescriptorError(ValueError):
    """Raised when a JSON document or candidate descriptor fails strict validation."""


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: Path) -> tuple[str, int]:
    h = hashlib.sha256()
    size = 0
    with path.open("rb") as fh:
        while chunk := fh.read(1 << 20):
            h.update(chunk)
            size += len(chunk)
    return h.hexdigest(), size


def canonical_json_bytes(obj: Any) -> bytes:
    return (json.dumps(obj, sort_keys=True, separators=(",", ":"), ensure_ascii=False) + "\n").encode("utf-8")


def parse_strict_json(text: str, *, label: str = "JSON") -> Any:
    """Parse JSON rejecting duplicate keys anywhere in the object tree."""
    def _no_dups(pairs: list[tuple[str, Any]]) -> dict[str, Any]:
        out: dict[str, Any] = {}
        for k, v in pairs:
            if k in out:
                raise DescriptorError(f"{label}: duplicate JSON key {k!r}")
            out[k] = v
        return out

    try:
        return json.loads(text, object_pairs_hook=_no_dups)
    except DescriptorError:
        raise
    except json.JSONDecodeError as exc:
        raise DescriptorError(f"{label}: invalid JSON: {exc}") from exc


def load_strict_json(path: Path) -> Any:
    try:
        raw = path.read_text(encoding="utf-8")
    except OSError as exc:
        raise DescriptorError(f"cannot read {path}: {exc}") from exc
    return parse_strict_json(raw, label=str(path))


def load_release_plan(plan_path: Path = DEFAULT_PLAN_PATH) -> dict[str, Any]:
    doc = load_strict_json(plan_path)
    if not isinstance(doc, dict) or doc.get("schema") != 1:
        raise DescriptorError(f"invalid release plan schema in {plan_path}")
    return doc


def host_requirements_document(plan: dict[str, Any], profile: str) -> dict[str, Any]:
    """Build deterministic per-host frozen requirements from the reviewed release plan."""
    hosts = plan.get("hosts", {})
    if profile not in hosts:
        raise DescriptorError(f"profile {profile!r} not declared in release plan")
    host_cfg = hosts[profile]
    return {
        "schema": 1,
        "planId": plan.get("planId", "agni-portable-release-plan"),
        "profile": profile,
        "host": host_cfg["host"],
        "triple": host_cfg["triple"],
        "abi": host_cfg["abi"],
        "libc": host_cfg["libc"],
        "runtimeAbi": host_cfg["runtimeAbi"],
        "flavor": host_cfg["flavor"],
        "archivePattern": host_cfg["archivePattern"],
        "mandatoryVendors": list(plan.get("mandatoryVendors", [])),
        "mandatoryVendorArchiveCount": plan.get("mandatoryVendorArchiveCount", 12),
        "requiredJobs": list(host_cfg.get("requiredJobs", [])),
        "requiredVerifications": list(host_cfg.get("requiredVerifications", [])),
        "excludedVerifications": dict(host_cfg.get("excludedVerifications", {})),
        "requiredReleaseChecks": list(host_cfg.get("requiredReleaseChecks", [])),
        "osFloors": list(host_cfg.get("osFloors", [])),
        "benchmarkPolicy": plan.get("benchmarkPolicy", {}),
    }


def requirements_sha256(plan: dict[str, Any], profile: str) -> str:
    return sha256_bytes(canonical_json_bytes(host_requirements_document(plan, profile)))


def compute_recipe_sha256(repo_root: Path = ROOT) -> str:
    """Hash core pinned build/packaging recipe files."""
    files = [
        "cmake/HostToolchains.json",
        "cmake/PortableToolchains.json",
        "cmake/PortableReleasePlan.json",
        "scripts/build_target_sdk.py",
        "scripts/stage_vendors.py",
        "scripts/stage_install.py",
        "scripts/package_release.py",
        "scripts/toolchain/stage_host_llvm.py",
    ]
    h = hashlib.sha256()
    for rel in files:
        p = repo_root / rel
        if p.is_file():
            digest, size = sha256_file(p)
            h.update(f"{rel}:{size}:{digest}\n".encode("utf-8"))
        else:
            h.update(f"{rel}:MISSING\n".encode("utf-8"))
    return h.hexdigest()


def build_descriptor(
    *,
    release_version: str,
    source_commit: str,
    workflow_run: str,
    profile: str,
    archive_path: Path,
    staged_root: Path,
    plan: dict[str, Any],
    repo_root: Path = ROOT,
    recipe_sha: str | None = None,
    flavor: str = "portable",
) -> dict[str, Any]:
    """Build a schema-1 candidate descriptor from sealed archive + staged directory."""
    ver = release_version.strip().lstrip("v")
    if profile not in plan.get("hosts", {}):
        raise DescriptorError(f"unsupported profile {profile!r} for candidate descriptor")
    cfg = plan["hosts"][profile]

    arc_sha, arc_bytes = sha256_file(archive_path)
    exe_name = "agni.exe" if cfg["host"].startswith("windows-") else "agni"
    compiler_path = staged_root / "bin" / exe_name
    tc_manifest = staged_root / "toolchain.json"
    host_inv = staged_root / "host-files.json"
    sdk_dir = staged_root / "share" / "agni" / "targets" / profile
    sdk_manifest = sdk_dir / "target-sdk.json"
    sdk_inv = sdk_dir / "files.json"

    for label, p in (
        ("compiler", compiler_path),
        ("toolchain.json", tc_manifest),
        ("host-files.json", host_inv),
        ("target-sdk.json", sdk_manifest),
        ("files.json", sdk_inv),
    ):
        if not p.is_file():
            raise DescriptorError(f"cannot build descriptor: missing {label} at {p}")

    sdk_doc = load_strict_json(sdk_manifest)
    sdk_runtime_abi = sdk_doc.get("runtimeAbi")
    if type(sdk_runtime_abi) is not int or sdk_runtime_abi < 1:
        raise DescriptorError(f"invalid runtimeAbi in {sdk_manifest}: {sdk_runtime_abi!r}")

    desc: dict[str, Any] = {
        "schema": DESCRIPTOR_SCHEMA,
        "releaseVersion": ver,
        "sourceCommit": source_commit.strip().lower(),
        "workflowRun": workflow_run.strip(),
        "flavor": flavor,
        "host": cfg["host"],
        "profile": cfg["profile"],
        "triple": cfg["triple"],
        "runtimeAbi": sdk_runtime_abi,
        "archive": {
            "filename": archive_path.name,
            "bytes": arc_bytes,
            "sha256": arc_sha,
        },
        "compilerSha256": sha256_file(compiler_path)[0],
        "toolchainManifestSha256": sha256_file(tc_manifest)[0],
        "hostInventorySha256": sha256_file(host_inv)[0],
        "sdkManifestSha256": sha256_file(sdk_manifest)[0],
        "sdkInventorySha256": sha256_file(sdk_inv)[0],
        "recipeSha256": (recipe_sha or compute_recipe_sha256(repo_root)).lower(),
        "requirementsSha256": requirements_sha256(plan, profile),
    }
    errors = validate_descriptor(desc, plan=plan)
    if errors:
        raise DescriptorError("generated descriptor failed self-validation: " + "; ".join(errors))
    return desc


def validate_descriptor(
    doc: Any,
    *,
    plan: dict[str, Any] | None = None,
    expected_source_commit: str | None = None,
    expected_version: str | None = None,
    allow_synthetic: bool = False,
) -> list[str]:
    """Return a list of validation errors (empty means valid)."""
    errors: list[str] = []
    if not isinstance(doc, dict):
        return ["descriptor root must be a JSON object"]

    missing = sorted(REQUIRED_DESCRIPTOR_FIELDS - set(doc.keys()))
    if missing:
        errors.append(f"missing required fields: {missing}")

    unknown = sorted(set(doc.keys()) - ALL_DESCRIPTOR_FIELDS)
    if unknown:
        errors.append(f"unknown descriptor fields rejected: {unknown}")

    if doc.get("schema") != DESCRIPTOR_SCHEMA or type(doc.get("schema")) is not int:
        errors.append(f"unsupported schema: {doc.get('schema')!r} (expected {DESCRIPTOR_SCHEMA})")

    ver = doc.get("releaseVersion")
    if not isinstance(ver, str) or not SEMVER_RE.match(ver):
        errors.append(f"invalid releaseVersion: {ver!r}")
    elif expected_version and ver != expected_version.lstrip("v"):
        errors.append(f"releaseVersion mismatch: got {ver!r}, expected {expected_version.lstrip('v')!r}")

    commit = doc.get("sourceCommit")
    if not isinstance(commit, str) or not HEX40_RE.match(commit):
        errors.append(f"sourceCommit must be full 40-hex lowercase SHA: {commit!r}")
    elif expected_source_commit and commit != expected_source_commit.lower():
        errors.append(f"sourceCommit mismatch: got {commit}, expected {expected_source_commit.lower()}")

    wf_run = doc.get("workflowRun")
    if not isinstance(wf_run, str) or not wf_run.strip():
        errors.append("workflowRun must be a non-empty string")

    flavor = doc.get("flavor")
    if flavor != "portable":
        errors.append(f"descriptor flavor must be 'portable', got {flavor!r}")

    if doc.get("synthetic") is True and not allow_synthetic:
        errors.append("synthetic descriptor is forbidden outside unit tests")

    runtime_abi = doc.get("runtimeAbi")
    if type(runtime_abi) is not int or runtime_abi < 1:
        errors.append(f"runtimeAbi must be positive int, got {runtime_abi!r}")

    archive = doc.get("archive")
    if not isinstance(archive, dict):
        errors.append("archive must be an object {filename, bytes, sha256}")
    else:
        arc_keys = set(archive.keys())
        if arc_keys != {"filename", "bytes", "sha256"}:
            errors.append(f"archive must have exact keys filename/bytes/sha256, got {sorted(arc_keys)}")
        fname = archive.get("filename")
        if not isinstance(fname, str) or not fname or "/" in fname or "\\" in fname:
            errors.append(f"invalid archive.filename: {fname!r}")
        arc_bytes = archive.get("bytes")
        if type(arc_bytes) is not int or arc_bytes <= 0:
            errors.append(f"archive.bytes must be positive int, got {arc_bytes!r}")
        arc_sha = archive.get("sha256")
        if not isinstance(arc_sha, str) or not HEX64_RE.match(arc_sha):
            errors.append(f"archive.sha256 must be 64-hex lowercase SHA-256: {arc_sha!r}")

    for field in (
        "compilerSha256",
        "toolchainManifestSha256",
        "hostInventorySha256",
        "sdkManifestSha256",
        "sdkInventorySha256",
        "recipeSha256",
        "requirementsSha256",
    ):
        val = doc.get(field)
        if not isinstance(val, str) or not HEX64_RE.match(val):
            errors.append(f"{field} must be 64-hex lowercase SHA-256: {val!r}")

    # Guard against substituting compiler binary digest for archive digest.
    if (
        isinstance(archive, dict)
        and isinstance(archive.get("sha256"), str)
        and isinstance(doc.get("compilerSha256"), str)
        and archive.get("sha256") == doc.get("compilerSha256")
    ):
        errors.append("archive.sha256 equals compilerSha256 (archive digest cannot be compiler binary digest)")

    if plan is not None:
        profile = doc.get("profile")
        hosts = plan.get("hosts", {})
        if not isinstance(profile, str) or profile not in hosts:
            errors.append(f"profile {profile!r} not in release plan")
        else:
            cfg = hosts[profile]
            if doc.get("host") != cfg["host"]:
                errors.append(f"host mismatch for {profile}: got {doc.get('host')!r}, expected {cfg['host']!r}")
            if doc.get("triple") != cfg["triple"]:
                errors.append(f"triple mismatch for {profile}: got {doc.get('triple')!r}, expected {cfg['triple']!r}")
            if runtime_abi != cfg["runtimeAbi"]:
                errors.append(
                    f"runtimeAbi mismatch for {profile}: got {runtime_abi!r}, expected {cfg['runtimeAbi']!r}"
                )
            if isinstance(ver, str) and isinstance(archive, dict):
                expected_name = cfg["archivePattern"].format(version=ver)
                if archive.get("filename") != expected_name:
                    errors.append(
                        f"archive.filename mismatch: got {archive.get('filename')!r}, expected {expected_name!r}"
                    )
            expected_req_sha = requirements_sha256(plan, profile)
            if doc.get("requirementsSha256") != expected_req_sha:
                errors.append(
                    f"requirementsSha256 mismatch: got {doc.get('requirementsSha256')}, expected {expected_req_sha}"
                )

    return errors


def descriptor_sha256(doc: dict[str, Any]) -> str:
    return sha256_bytes(canonical_json_bytes(doc))


def verify_report_binding(
    report: dict[str, Any],
    descriptor: dict[str, Any],
    *,
    desc_sha: str | None = None,
    label: str = "report",
) -> list[str]:
    """Verify a qualification report is bound to the exact candidate descriptor and inner archive."""
    errors: list[str] = []
    if not isinstance(report, dict):
        return [f"{label}: must be a JSON object"]
    want_desc_sha = desc_sha or descriptor_sha256(descriptor)
    want_arc_sha = descriptor["archive"]["sha256"]
    want_commit = descriptor["sourceCommit"]
    want_profile = descriptor["profile"]

    if report.get("dryRun") is True or report.get("dry_run") is True:
        errors.append(f"{label}: dry-run output cannot qualify a candidate")

    got_desc = report.get("descriptorSha256") or report.get("descriptor_sha256")
    if got_desc != want_desc_sha:
        errors.append(f"{label}: descriptorSha256 mismatch (got {got_desc!r}, expected {want_desc_sha!r})")

    got_arc = report.get("archiveSha256") or report.get("archive_sha256")
    if got_arc != want_arc_sha:
        errors.append(f"{label}: archiveSha256 mismatch (got {got_arc!r}, expected {want_arc_sha!r})")

    got_commit = report.get("sourceCommit") or report.get("source_commit")
    if got_commit != want_commit:
        errors.append(f"{label}: sourceCommit mismatch (got {got_commit!r}, expected {want_commit!r})")

    got_profile = report.get("profile") or report.get("target")
    if got_profile != want_profile:
        errors.append(f"{label}: profile mismatch (got {got_profile!r}, expected {want_profile!r})")

    return errors


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="cmd", required=True)

    p_build = sub.add_parser("build", help="Generate candidate-descriptor.json from sealed archive + stage")
    p_build.add_argument("--version", required=True)
    p_build.add_argument("--source-commit", required=True)
    p_build.add_argument("--workflow-run", required=True)
    p_build.add_argument("--profile", required=True)
    p_build.add_argument("--archive", type=Path, required=True)
    p_build.add_argument("--staged-root", type=Path, required=True)
    p_build.add_argument("--plan", type=Path, default=DEFAULT_PLAN_PATH)
    p_build.add_argument("--out", type=Path, required=True)

    p_val = sub.add_parser("validate", help="Strictly validate candidate-descriptor.json")
    p_val.add_argument("descriptor", type=Path)
    p_val.add_argument("--plan", type=Path, default=DEFAULT_PLAN_PATH)
    p_val.add_argument("--source-commit", default=None)
    p_val.add_argument("--version", default=None)

    p_req = sub.add_parser("requirements", help="Emit frozen host requirements JSON + SHA-256")
    p_req.add_argument("--profile", required=True)
    p_req.add_argument("--plan", type=Path, default=DEFAULT_PLAN_PATH)
    p_req.add_argument("--out", type=Path, default=None)

    args = parser.parse_args(argv)
    try:
        plan = load_release_plan(args.plan)
        if args.cmd == "build":
            desc = build_descriptor(
                release_version=args.version,
                source_commit=args.source_commit,
                workflow_run=args.workflow_run,
                profile=args.profile,
                archive_path=args.archive.resolve(),
                staged_root=args.staged_root.resolve(),
                plan=plan,
            )
            args.out.parent.mkdir(parents=True, exist_ok=True)
            args.out.write_text(json.dumps(desc, indent=2, sort_keys=True) + "\n", encoding="utf-8", newline="\n")
            print(json.dumps({"descriptorSha256": descriptor_sha256(desc), "out": str(args.out)}))
            return 0
        if args.cmd == "validate":
            desc = load_strict_json(args.descriptor)
            errs = validate_descriptor(
                desc,
                plan=plan,
                expected_source_commit=args.source_commit,
                expected_version=args.version,
            )
            if errs:
                for e in errs:
                    print(f"error: {e}", file=sys.stderr)
                return 1
            print(json.dumps({"ok": True, "descriptorSha256": descriptor_sha256(desc)}))
            return 0
        if args.cmd == "requirements":
            req_doc = host_requirements_document(plan, args.profile)
            req_sha = requirements_sha256(plan, args.profile)
            if args.out:
                args.out.parent.mkdir(parents=True, exist_ok=True)
                args.out.write_text(json.dumps(req_doc, indent=2, sort_keys=True) + "\n", encoding="utf-8", newline="\n")
            print(json.dumps({"profile": args.profile, "requirementsSha256": req_sha}))
            return 0
    except DescriptorError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
