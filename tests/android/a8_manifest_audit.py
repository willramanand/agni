#!/usr/bin/env python3
"""A8-09 Automated Merged-Manifest & Dependency Closure Audit.

Proves:
1. Empty baseline adds ZERO optional permissions, features, providers, services,
   receivers, dependencies, or provider initializers.
2. Enabling any single service adds ONLY its exact declared closure from
   schema/service-closures.json — no undeclared permissions or initializer leaks.
3. Negative controls: injecting an undeclared permission or initializer MUST fail.
"""
from __future__ import annotations

import json
import sys
import xml.etree.ElementTree as ET
from pathlib import Path

ANDROID_NS = "{http://schemas.android.com/apk/res/android}"
AGNI_PKG_ROOT = Path(r"C:\repos\android-work\agni-packages\packages\android-services")
HOST_ROOT = Path(r"C:\repos\android-work\agni\tools\android\services-host")


def parse_manifest_xml(xml_text: str) -> dict[str, list[str]]:
    root = ET.fromstring(xml_text)
    perms = sorted({el.attrib.get(f"{ANDROID_NS}name", "") for el in root.findall("uses-permission")})
    features = sorted({el.attrib.get(f"{ANDROID_NS}name", "") for el in root.findall("uses-feature")})
    providers, services, receivers, initializers = set(), set(), set(), set()
    app = root.find("application")
    if app is not None:
        for p in app.findall("provider"):
            name = p.attrib.get(f"{ANDROID_NS}name", "")
            if name:
                providers.add(name)
            for md in p.findall("meta-data"):
                if md.attrib.get(f"{ANDROID_NS}value") == "androidx.startup":
                    mname = md.attrib.get(f"{ANDROID_NS}name", "")
                    if mname:
                        initializers.add(mname)
        for s in app.findall("service"):
            name = s.attrib.get(f"{ANDROID_NS}name", "")
            if name:
                services.add(name)
        for r in app.findall("receiver"):
            name = r.attrib.get(f"{ANDROID_NS}name", "")
            if name:
                receivers.add(name)
    return {
        "permissions": [x for x in perms if x],
        "features": [x for x in features if x],
        "providers": sorted(providers),
        "services": sorted(services),
        "receivers": sorted(receivers),
        "provider_initializers": sorted(initializers),
    }


def parse_gradle_deps(build_gradle: Path) -> list[str]:
    deps = []
    if not build_gradle.exists():
        return deps
    for line in build_gradle.read_text(encoding="utf-8").splitlines():
        s = line.strip()
        if s.startswith(("implementation(", "api(")) and "project(" not in s:
            start = s.find('"')
            end = s.rfind('"')
            if start >= 0 and end > start:
                deps.append(s[start + 1 : end])
    return sorted(set(deps))


def audit_one(name: str, manifest_xml: str, declared: dict, gradle_deps: list[str] | None) -> list[str]:
    errors: list[str] = []
    actual = parse_manifest_xml(manifest_xml)
    expected_features = sorted(
        f["name"] if isinstance(f, dict) else str(f) for f in declared.get("features", [])
    )
    for key, exp in [
        ("permissions", sorted(declared.get("permissions", []))),
        ("features", expected_features),
        ("providers", sorted(declared.get("providers", []))),
        ("services", sorted(declared.get("services", []))),
        ("receivers", sorted(declared.get("receivers", []))),
        ("provider_initializers", sorted(declared.get("provider_initializers", []))),
    ]:
        if actual[key] != exp:
            errors.append(f"{name}: {key} mismatch actual={actual[key]} expected={exp}")
    if gradle_deps is not None:
        exp_deps = sorted(declared.get("dependencies", []))
        if gradle_deps != exp_deps:
            errors.append(f"{name}: dependencies mismatch actual={gradle_deps} expected={exp_deps}")
    return errors


def main() -> int:
    closures = json.loads((AGNI_PKG_ROOT / "schema" / "service-closures.json").read_text(encoding="utf-8"))
    errors: list[str] = []

    # 1. Empty baseline MUST be 100% clean.
    base_manifest = (HOST_ROOT / "service-manifests" / "empty-baseline" / "AndroidManifest.xml").read_text(encoding="utf-8")
    base_deps = parse_gradle_deps(HOST_ROOT / "core" / "build.gradle.kts")
    errors.extend(audit_one("empty-baseline", base_manifest, closures["baseline"], base_deps))

    # 2. Each opt-in service module MUST match ONLY its declared closure.
    for svc_name, decl in closures["services"].items():
        mf_path = HOST_ROOT / decl["manifest_file"]
        if not mf_path.exists():
            errors.append(f"{svc_name}: missing manifest {mf_path}")
            continue
        gradle_path = HOST_ROOT / svc_name / "build.gradle.kts"
        actual_deps = parse_gradle_deps(gradle_path)
        errors.extend(audit_one(svc_name, mf_path.read_text(encoding="utf-8"), decl, actual_deps))

        # Check settings.gradle.kts includes it conditionally (not unconditionally).
        settings = (HOST_ROOT / "settings.gradle.kts").read_text(encoding="utf-8")
        if f'include(":{svc_name}")' in settings:
            errors.append(f"{svc_name}: unconditionally included in settings.gradle.kts")

    # 3. Negative controls: audit MUST catch injected permission & initializer leaks.
    neg_perm = '<manifest xmlns:android="http://schemas.android.com/apk/res/android"><uses-permission android:name="android.permission.CAMERA" /></manifest>'
    neg_perm_errs = audit_one("neg-perm", neg_perm, closures["baseline"], [])
    if not neg_perm_errs:
        errors.append("negative_control_failed: injected CAMERA permission was not caught")

    neg_init = '''<manifest xmlns:android="http://schemas.android.com/apk/res/android">
        <application><provider android:name="androidx.startup.InitializationProvider" android:authorities="a">
            <meta-data android:name="androidx.work.WorkManagerInitializer" android:value="androidx.startup" />
        </provider></application></manifest>'''
    neg_init_errs = audit_one("neg-init", neg_init, closures["baseline"], [])
    if not neg_init_errs:
        errors.append("negative_control_failed: injected WorkManagerInitializer was not caught")

    if errors:
        for e in errors:
            print(f"FAIL: {e}", file=sys.stderr)
        return 1
    print(f"A8_MANIFEST_AUDIT: OK (baseline + {len(closures['services'])} services + 2 negative controls)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
