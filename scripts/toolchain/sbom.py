"""Phase 09 SPDX 2.3 JSON SBOM, component review CSV, and aggregated NOTICE.txt generator.

Scans cmake/HostToolchains.json, cmake/PortableToolchains.json (when present),
third_party/vendor/*/MANIFEST & LICENSE/NOTICE files, third_party/*/MANIFEST & LICENSE*,
and optional staged target SDK manifests/licenses.
"""

from __future__ import annotations

import argparse
import csv
import datetime
import hashlib
import json
from pathlib import Path
import re
import sys
from typing import Any

STD_VENDOR_LIBRARIES = (
    "argon2",
    "aws-lc",
    "blake3",
    "c-ares",
    "llhttp",
    "lz4",
    "nghttp2",
    "ngtcp2",
    "sqlite",
    "zlib-ng",
    "zstd",
)

CSV_COLUMNS = (
    "component",
    "version",
    "origin_url",
    "sha256",
    "license",
    "exceptions",
    "license_file",
    "license_sha256",
    "patches",
    "build_recipe",
    "relationship",
    "redistribution_scope",
    "application_deployment_impact",
    "notices_present",
    "source_availability",
    "review_status",
    "artifacts",
)


def _sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def _parse_kv_manifest(path: Path) -> dict[str, str]:
    out: dict[str, str] = {}
    for raw_line in path.read_text(encoding="utf-8").splitlines():
        line = raw_line.strip()
        if not line or line.startswith("#"):
            continue
        if "=" in line:
            k, v = line.split("=", 1)
            out[k.strip()] = v.strip()
    return out


def _spdx_id(name: str) -> str:
    cleaned = re.sub(r"[^A-Za-z0-9.-]", "-", name)
    return f"SPDXRef-Package-{cleaned}"


def _extract_exceptions(license_expr: str) -> str:
    found = re.findall(r"\bWITH\s+([A-Za-z0-9.-]+)", license_expr)
    return ";".join(found)


def _find_license_and_notice_files(directory: Path) -> tuple[list[Path], list[Path]]:
    licenses: list[Path] = []
    notices: list[Path] = []
    if not directory.is_dir():
        return licenses, notices
    for item in sorted(directory.iterdir()):
        if not item.is_file():
            continue
        upper = item.name.upper()
        if upper.startswith("NOTICE"):
            notices.append(item)
        elif upper.startswith("LICENSE") or upper.startswith("COPYING"):
            licenses.append(item)
    return licenses, notices


def _parse_third_party_manifest_source(path: Path) -> tuple[str, str]:
    version = "unknown"
    origin = "NOASSERTION"
    for line in path.read_text(encoding="utf-8").splitlines():
        stripped = line.strip()
        if stripped.startswith("source "):
            parts = stripped.split()
            if len(parts) >= 3:
                origin = parts[1]
                version = parts[2]
            elif len(parts) == 2:
                version = parts[1]
    return version, origin


def _collect_components(
    repo_root: Path,
    target_sdk_dir: Path | None,
    notices_dir: Path | None,
) -> tuple[list[dict[str, Any]], list[tuple[str, Path, str]]]:
    components: list[dict[str, Any]] = []
    notice_sources: list[tuple[str, Path, str]] = []

    def _add_notice(comp_name: str, file_path: Path) -> str:
        digest = _sha256_file(file_path)
        notice_sources.append((comp_name, file_path, digest))
        return digest

    # 1. Host LLVM toolchain pins (cmake/HostToolchains.json)
    host_tc_path = repo_root / "cmake" / "HostToolchains.json"
    if host_tc_path.is_file():
        host_tc = json.loads(host_tc_path.read_text(encoding="utf-8"))
        release_ver = str(host_tc.get("release", "unknown"))
        ver_info = host_tc.get("versions", {}).get(release_ver, {})
        archives = ver_info.get("archives", {})
        for os_name, arch_map in sorted(archives.items()):
            for arch_name, entry in sorted(arch_map.items()):
                sha = str(entry.get("sha256", ""))
                comp_name = f"llvm-host-{os_name.lower()}-{arch_name}"
                lic_file = repo_root / "third_party" / "llvm" / "LICENSE.TXT"
                lic_sha = _add_notice(comp_name, lic_file) if lic_file.is_file() else ""
                components.append({
                    "component": comp_name,
                    "version": release_ver,
                    "origin_url": f"https://github.com/llvm/llvm-project/releases/tag/llvmorg-{release_ver}",
                    "sha256": sha,
                    "license": "Apache-2.0 WITH LLVM-exception",
                    "exceptions": "LLVM-exception",
                    "license_file": lic_file.relative_to(repo_root).as_posix() if lic_file.is_file() else "",
                    "license_sha256": lic_sha,
                    "patches": "none",
                    "build_recipe": "cmake/HostToolchains.json",
                    "relationship": "DYNAMIC_LINK",
                    "redistribution_scope": "compiler-sdk",
                    "application_deployment_impact": "none (compiler host tool only)",
                    "notices_present": "yes" if lic_file.is_file() else "no",
                    "source_availability": "upstream-release-tag",
                    "review_status": "reviewed-pin",
                    "artifacts": f"portable-{os_name.lower()}-{arch_name}",
                    "spdx_relationship": "RUNTIME_DEPENDENCY_OF",
                    "purpose": "COMPILER",
                })

    # 2. PortableToolchains.json policy provenance (if present)
    portable_tc_path = repo_root / "cmake" / "PortableToolchains.json"
    if portable_tc_path.is_file():
        portable_tc = json.loads(portable_tc_path.read_text(encoding="utf-8"))
        for comp in portable_tc.get("components", []):
            if not isinstance(comp, dict) or not comp.get("name"):
                continue
            name = str(comp["name"])
            if any(c["component"] == name for c in components):
                continue
            components.append({
                "component": name,
                "version": str(comp.get("version", "pinned")),
                "origin_url": str(comp.get("origin", "NOASSERTION")),
                "sha256": str(comp.get("sha256", "")),
                "license": str(comp.get("license", "NOASSERTION")),
                "exceptions": _extract_exceptions(str(comp.get("license", ""))),
                "license_file": str(comp.get("license_file", "")),
                "license_sha256": str(comp.get("license_sha256", "")),
                "patches": str(comp.get("patches", "none")),
                "build_recipe": "cmake/PortableToolchains.json",
                "relationship": str(comp.get("relationship", "DYNAMIC_LINK")),
                "redistribution_scope": str(comp.get("redistribution_scope", "compiler-sdk")),
                "application_deployment_impact": str(comp.get("application_deployment_impact", "review-required")),
                "notices_present": str(comp.get("notices_present", "unknown")),
                "source_availability": str(comp.get("source_availability", "upstream")),
                "review_status": str(comp.get("review_status", "pending-legal-review")),
                "artifacts": str(comp.get("artifacts", "all")),
                "spdx_relationship": "DEPENDS_ON",
                "purpose": "LIBRARY",
            })

    # 3. Vendored C libraries (all 11 std libraries + optional curl)
    vendor_root = repo_root / "third_party" / "vendor"
    if vendor_root.is_dir():
        for vendor_dir in sorted(vendor_root.iterdir()):
            if not vendor_dir.is_dir() or vendor_dir.name.startswith("_"):
                continue
            manifest_path = vendor_dir / "MANIFEST"
            if not manifest_path.is_file():
                continue
            kv = _parse_kv_manifest(manifest_path)
            name = kv.get("name", vendor_dir.name)
            lic_files, not_files = _find_license_and_notice_files(vendor_dir)
            if notices_dir is not None:
                staged_notice = notices_dir / name / "NOTICE.txt"
                if staged_notice.is_file():
                    not_files.append(staged_notice)
                flat_notice = notices_dir / f"{name}-NOTICE.txt"
                if flat_notice.is_file():
                    not_files.append(flat_notice)
            lic_file_path = lic_files[0] if lic_files else None
            lic_sha = kv.get("license_sha256", "")
            if lic_file_path is not None:
                disk_sha = _add_notice(f"vendor/{name}", lic_file_path)
                if not lic_sha:
                    lic_sha = disk_sha
            for nf in not_files:
                _add_notice(f"vendor/{name}", nf)
            is_std = name in STD_VENDOR_LIBRARIES
            lic_expr = kv.get("license", "NOASSERTION")
            recipe_path = vendor_dir / "recipe.toml"
            rel_recipe = recipe_path.relative_to(repo_root).as_posix() if recipe_path.is_file() else ""
            components.append({
                "component": f"vendor-{name}",
                "version": kv.get("version", "unknown"),
                "origin_url": kv.get("url", "NOASSERTION"),
                "sha256": kv.get("sha256", ""),
                "license": lic_expr,
                "exceptions": _extract_exceptions(lic_expr),
                "license_file": lic_file_path.relative_to(repo_root).as_posix() if lic_file_path else kv.get("license_file", ""),
                "license_sha256": lic_sha,
                "patches": "vendor-recipe" if rel_recipe else "none",
                "build_recipe": rel_recipe,
                "relationship": "STATIC_LINK",
                "redistribution_scope": "application-deployment" if is_std else "optional-non-std",
                "application_deployment_impact": (
                    "statically linked into programs using corresponding std module"
                    if is_std
                    else "not linked by std"
                ),
                "notices_present": "yes" if (not_files or lic_files) else "no",
                "source_availability": "pinned-upstream-tarball",
                "review_status": "reviewed-manifest" if lic_sha else "needs-license-check",
                "artifacts": "std-vendor-stage" if is_std else "non-std-optional",
                "spdx_relationship": "STATIC_LINK",
                "purpose": "LIBRARY",
            })

    # 4. In-tree third_party components (blake3, compiler-rt, core-math, llvm, llvm-libc, JSONTestSuite, tomlplusplus)
    third_party_root = repo_root / "third_party"
    in_tree_licenses = {
        "blake3": "Apache-2.0 OR CC0-1.0",
        "compiler-rt": "Apache-2.0 WITH LLVM-exception",
        "core-math": "MIT",
        "JSONTestSuite": "MIT",
        "llvm": "Apache-2.0 WITH LLVM-exception",
        "llvm-libc": "Apache-2.0 WITH LLVM-exception",
        "tomlplusplus": "MIT",
    }
    in_tree_scope = {
        "blake3": ("compiler-sdk", "compiler internal hashing only", "STATIC_LINK"),
        "compiler-rt": ("application-deployment", "builtins linked into compiled programs", "STATIC_LINK"),
        "core-math": ("application-deployment", "math routines linked into std::math users", "STATIC_LINK"),
        "JSONTestSuite": ("test-only", "none (test fixtures only)", "TEST_DEPENDENCY_OF"),
        "llvm": ("compiler-sdk", "none (host compiler headers/libs)", "BUILD_TOOL_OF"),
        "llvm-libc": ("application-deployment", "shared math/hdr helpers in runtime", "STATIC_LINK"),
        "tomlplusplus": ("compiler-sdk", "none (host compiler TOML parser)", "STATIC_LINK"),
    }
    if third_party_root.is_dir():
        for tp_dir in sorted(third_party_root.iterdir()):
            if not tp_dir.is_dir() or tp_dir.name == "vendor":
                continue
            name = tp_dir.name
            manifest_path = tp_dir / "MANIFEST"
            ver, origin = _parse_third_party_manifest_source(manifest_path) if manifest_path.is_file() else ("in-tree", "NOASSERTION")
            lic_files, not_files = _find_license_and_notice_files(tp_dir)
            lic_sha = ""
            if lic_files:
                lic_sha = _add_notice(f"third_party/{name}", lic_files[0])
            for extra_lic in lic_files[1:]:
                _add_notice(f"third_party/{name}", extra_lic)
            for nf in not_files:
                _add_notice(f"third_party/{name}", nf)
            patches_file = tp_dir / "PATCHES.md"
            lic_expr = in_tree_licenses.get(name, "NOASSERTION")
            scope, impact, spdx_rel = in_tree_scope.get(name, ("compiler-sdk", "review-required", "DEPENDS_ON"))
            components.append({
                "component": f"third-party-{name}",
                "version": ver,
                "origin_url": origin,
                "sha256": _sha256_file(manifest_path) if manifest_path.is_file() else "",
                "license": lic_expr,
                "exceptions": _extract_exceptions(lic_expr),
                "license_file": lic_files[0].relative_to(repo_root).as_posix() if lic_files else "",
                "license_sha256": lic_sha,
                "patches": patches_file.relative_to(repo_root).as_posix() if patches_file.is_file() else "none",
                "build_recipe": manifest_path.relative_to(repo_root).as_posix() if manifest_path.is_file() else "",
                "relationship": spdx_rel,
                "redistribution_scope": scope,
                "application_deployment_impact": impact,
                "notices_present": "yes" if (not_files or lic_files) else "no",
                "source_availability": "in-tree",
                "review_status": "reviewed-in-tree" if lic_files else "needs-license-check",
                "artifacts": "compiler-and-runtime" if scope == "application-deployment" else scope,
                "spdx_relationship": spdx_rel,
                "purpose": "SOURCE",
            })

    # 5. Optional extra vendor/staged NOTICE files
    if notices_dir is not None and notices_dir.is_dir():
        seen_paths = {p.resolve() for _, p, _ in notice_sources}
        for nfile in sorted(notices_dir.rglob("NOTICE*")):
            if nfile.is_file() and nfile.resolve() not in seen_paths:
                _add_notice(nfile.parent.name, nfile)
                seen_paths.add(nfile.resolve())

    # 6. Optional target SDK directory scan
    if target_sdk_dir is not None and target_sdk_dir.is_dir():
        sdk_manifest_path = target_sdk_dir / "target-sdk.json"
        if sdk_manifest_path.is_file():
            sdk = json.loads(sdk_manifest_path.read_text(encoding="utf-8"))
            profile = str(sdk.get("profile", target_sdk_dir.name))
            lic_files, not_files = _find_license_and_notice_files(target_sdk_dir)
            lic_sha = _add_notice(f"target-sdk/{profile}", lic_files[0]) if lic_files else ""
            for nf in not_files:
                _add_notice(f"target-sdk/{profile}", nf)
            components.append({
                "component": f"target-sdk-{profile}",
                "version": str(sdk.get("sdkVersion", "1")),
                "origin_url": "NOASSERTION",
                "sha256": _sha256_file(sdk_manifest_path),
                "license": "NOASSERTION",
                "exceptions": "",
                "license_file": lic_files[0].name if lic_files else "",
                "license_sha256": lic_sha,
                "patches": "none",
                "build_recipe": "scripts/build_target_sdk.py",
                "relationship": "DYNAMIC_LINK",
                "redistribution_scope": "compiler-sdk",
                "application_deployment_impact": "sysroot headers/import libs; target OS baseline at runtime",
                "notices_present": "yes" if (lic_files or not_files) else "no",
                "source_availability": "see-sdk-provenance",
                "review_status": "needs-legal-review",
                "artifacts": f"target-sdk-{profile}",
                "spdx_relationship": "CONTAINS",
                "purpose": "ARCHIVE",
            })

    return components, notice_sources


def build_spdx_document(
    components: list[dict[str, Any]],
    *,
    release_id: str,
    created_utc: str,
) -> dict[str, Any]:
    root_spdx_id = _spdx_id(f"agni-{release_id}")
    packages: list[dict[str, Any]] = [
        {
            "SPDXID": root_spdx_id,
            "name": "agni-toolchain",
            "versionInfo": release_id,
            "downloadLocation": "NOASSERTION",
            "filesAnalyzed": False,
            "licenseConcluded": "NOASSERTION",
            "licenseDeclared": "NOASSERTION",
            "primaryPackagePurpose": "COMPILER",
        }
    ]
    relationships: list[dict[str, str]] = [
        {
            "spdxElementId": "SPDXRef-DOCUMENT",
            "relationshipType": "DESCRIBES",
            "relatedSpdxElement": root_spdx_id,
        }
    ]
    for comp in components:
        pkg_id = _spdx_id(comp["component"])
        checksums = []
        if comp["sha256"]:
            checksums.append({"algorithm": "SHA256", "checksumValue": comp["sha256"]})
        packages.append({
            "SPDXID": pkg_id,
            "name": comp["component"],
            "versionInfo": comp["version"],
            "downloadLocation": comp["origin_url"] or "NOASSERTION",
            "filesAnalyzed": False,
            "checksums": checksums,
            "licenseConcluded": comp["license"] or "NOASSERTION",
            "licenseDeclared": comp["license"] or "NOASSERTION",
            "primaryPackagePurpose": comp.get("purpose", "LIBRARY"),
            "annotations": [
                {
                    "annotator": "Tool: agni-sbom-generator",
                    "annotationDate": created_utc,
                    "annotationType": "REVIEW",
                    "comment": (
                        f"redistribution_scope={comp['redistribution_scope']}; "
                        f"application_deployment_impact={comp['application_deployment_impact']}; "
                        f"review_status={comp['review_status']}; "
                        f"build_recipe={comp['build_recipe']}"
                    ),
                }
            ],
        })
        rel_type = comp.get("spdx_relationship", "DEPENDS_ON")
        if rel_type in ("STATIC_LINK", "DYNAMIC_LINK", "CONTAINS", "DEPENDS_ON"):
            relationships.append({
                "spdxElementId": root_spdx_id,
                "relationshipType": rel_type,
                "relatedSpdxElement": pkg_id,
            })
        else:
            relationships.append({
                "spdxElementId": pkg_id,
                "relationshipType": rel_type,
                "relatedSpdxElement": root_spdx_id,
            })
    return {
        "spdxVersion": "SPDX-2.3",
        "dataLicense": "CC0-1.0",
        "SPDXID": "SPDXRef-DOCUMENT",
        "name": f"agni-toolchain-{release_id}",
        "documentNamespace": f"https://agni-lang.org/spdx/{release_id}",
        "creationInfo": {
            "created": created_utc,
            "creators": ["Tool: agni-scripts-toolchain-sbom"],
        },
        "packages": packages,
        "relationships": relationships,
    }


def generate_sbom_bundle(
    repo_root: Path,
    out_dir: Path,
    *,
    release_id: str = "dev",
    target_sdk_dir: Path | None = None,
    notices_dir: Path | None = None,
    created_utc: str | None = None,
) -> dict[str, Any]:
    timestamp = created_utc or datetime.datetime.now(tz=datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    components, notice_sources = _collect_components(repo_root, target_sdk_dir, notices_dir)

    out_dir.mkdir(parents=True, exist_ok=True)
    trust_dir = out_dir / "trust"
    trust_dir.mkdir(parents=True, exist_ok=True)

    spdx_doc = build_spdx_document(components, release_id=release_id, created_utc=timestamp)
    spdx_path = out_dir / "sbom.spdx.json"
    spdx_path.write_text(json.dumps(spdx_doc, indent=2) + "\n", encoding="utf-8")

    csv_path = trust_dir / "component-review.csv"
    with csv_path.open("w", encoding="utf-8", newline="") as fh:
        writer = csv.DictWriter(fh, fieldnames=CSV_COLUMNS)
        writer.writeheader()
        for comp in components:
            writer.writerow({col: comp.get(col, "") for col in CSV_COLUMNS})

    notice_parts = [
        f"Agni Toolchain Third-Party Notices and License Attributions (release: {release_id})",
        f"Generated: {timestamp}",
        "",
    ]
    for comp_name, file_path, digest in notice_sources:
        try:
            display = file_path.relative_to(repo_root).as_posix()
        except ValueError:
            display = file_path.name
        notice_parts.append("=" * 72)
        notice_parts.append(f"Component: {comp_name}")
        notice_parts.append(f"Source: {display}")
        notice_parts.append(f"SHA-256: {digest}")
        notice_parts.append("=" * 72)
        notice_parts.append(file_path.read_text(encoding="utf-8", errors="replace").rstrip())
        notice_parts.append("")
    notice_path = out_dir / "NOTICE.txt"
    notice_path.write_text("\n".join(notice_parts) + "\n", encoding="utf-8")

    return {
        "spdxPath": str(spdx_path),
        "componentReviewCsv": str(csv_path),
        "noticePath": str(notice_path),
        "componentCount": len(components),
        "noticeSourceCount": len(notice_sources),
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--repo-root", type=Path, default=Path(__file__).resolve().parents[2])
    parser.add_argument("--out-dir", type=Path, required=True)
    parser.add_argument("--release-id", default="dev")
    parser.add_argument("--target-sdk", type=Path)
    parser.add_argument("--notices-dir", type=Path)
    parser.add_argument("--created-utc")
    args = parser.parse_args(argv)
    summary = generate_sbom_bundle(
        args.repo_root.resolve(),
        args.out_dir.resolve(),
        release_id=args.release_id,
        target_sdk_dir=args.target_sdk.resolve() if args.target_sdk else None,
        notices_dir=args.notices_dir.resolve() if args.notices_dir else None,
        created_utc=args.created_utc,
    )
    print(json.dumps(summary, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
