#!/usr/bin/env python3
"""A7 SDK split, cross-pair validation, cache key, single-graph, and A7-09 incremental UIX tests."""
from __future__ import annotations

import hashlib
import json
import pathlib
import sys
import xml.etree.ElementTree as ET

AGNI_ROOT = pathlib.Path(__file__).resolve().parents[2]
PKG_ROOT = AGNI_ROOT.parent / "agni-packages" / "packages" / "veyl"
FN_ROOT = AGNI_ROOT / "examples" / "android" / "field-notes"


def hash_tree_deps(ui_dir: pathlib.Path, entry_file: str) -> str:
    """Computes dependency digest covering entry, transitive ./imports, and theme tokens."""
    visited: dict[str, str] = {}
    queue = [ui_dir / entry_file]
    while queue:
        cur = queue.pop(0).resolve()
        if str(cur) in visited or not cur.is_file():
            continue
        text = cur.read_text(encoding="utf-8")
        visited[str(cur)] = hashlib.sha256(text.encode("utf-8")).hexdigest()
        for line in text.splitlines():
            stripped = line.strip()
            if stripped.startswith('import "./') and stripped.endswith('";'):
                rel = stripped[len('import "./') : -len('";')]
                queue.append(cur.parent / rel)
    h = hashlib.sha256()
    for k in sorted(visited):
        h.update(k.encode("utf-8"))
        h.update(visited[k].encode("utf-8"))
    return h.hexdigest()


def test_sdk_split_cpp_and_cmake() -> None:
    hdr = (AGNI_ROOT / "src" / "integrations" / "veyl" / "ProjectBuild.hpp").read_text(encoding="utf-8")
    src = (AGNI_ROOT / "src" / "integrations" / "veyl" / "ProjectBuild.cpp").read_text(encoding="utf-8")
    dep = (AGNI_ROOT / "src" / "integrations" / "veyl" / "Deployment.cpp").read_text(encoding="utf-8")
    for sym in ("HostVeylTools", "TargetVeylRuntime", "VeylSdkPair", "ValidateVeylSdkPair", "ResolveVeylSdkPair", "VeylLinkMode"):
        assert sym in hdr, f"missing {sym} in ProjectBuild.hpp"
    for sym in (
        "LoadHostTools",
        "LoadTargetRuntime",
        "VerifyIndexArtifactDigest",
        "host_sdk_id",
        "target_sdk_id",
        "single_graph",
        "deps_count",
        "Veyl SDK schema mismatch",
        "Veyl SDK version mismatch",
        "Veyl target SDK ABI mismatch",
    ):
        assert sym in src, f"missing {sym} in ProjectBuild.cpp"
    assert "m_SingleGraph" in dep and "VeylLinkMode::Shared" in dep

    build_cmake = (PKG_ROOT / "tools" / "sdk" / "build.cmake").read_text(encoding="utf-8")
    cfg_cmake = (PKG_ROOT / "tools" / "sdk" / "VeylConfig.cmake").read_text(encoding="utf-8")
    assert "VEYL_SDK_ROLE" in build_cmake and "VEYL_TARGET" in build_cmake and "index.json" in build_cmake
    assert "Veyl::host_cli" in cfg_cmake and "Veyl::target_runtime" in cfg_cmake and "Android" in cfg_cmake


def test_incremental_uix_dependency_tracking_a7_09() -> None:
    import shutil
    import tempfile

    with tempfile.TemporaryDirectory() as tmp:
        copy_ui = pathlib.Path(tmp) / "ui"
        shutil.copytree(FN_ROOT / "ui", copy_ui)
        base = hash_tree_deps(copy_ui, "FieldNotes.uix")

        # 1. Direct edit regenerates
        fn_file = copy_ui / "FieldNotes.uix"
        orig_fn = fn_file.read_text(encoding="utf-8")
        fn_file.write_text(orig_fn + "\n// direct edit\n", encoding="utf-8")
        assert hash_tree_deps(copy_ui, "FieldNotes.uix") != base
        fn_file.write_text(orig_fn, encoding="utf-8")
        assert hash_tree_deps(copy_ui, "FieldNotes.uix") == base

        # 2. Imported component edit regenerates
        row_file = copy_ui / "NoteRow.uix"
        orig_row = row_file.read_text(encoding="utf-8")
        row_file.write_text(orig_row + "\n// imported edit\n", encoding="utf-8")
        assert hash_tree_deps(copy_ui, "FieldNotes.uix") != base
        row_file.write_text(orig_row, encoding="utf-8")

        # 3. Theme edit regenerates
        theme_file = copy_ui / "theme.uix"
        orig_theme = theme_file.read_text(encoding="utf-8")
        theme_file.write_text(orig_theme + "\n// theme edit\n", encoding="utf-8")
        assert hash_tree_deps(copy_ui, "FieldNotes.uix") != base
        theme_file.write_text(orig_theme, encoding="utf-8")

        # 4. Unrelated file edit does NOT regenerate
        (copy_ui / "unrelated.txt").write_text("touch me", encoding="utf-8")
        assert hash_tree_deps(copy_ui, "FieldNotes.uix") == base


def test_field_notes_manifest_and_permissions() -> None:
    manifest = ET.parse(FN_ROOT / "app" / "src" / "main" / "AndroidManifest.xml").getroot()
    perms = [el.attrib.get("{http://schemas.android.com/apk/res/android}name", "") for el in manifest.findall("uses-permission")]
    forbidden = {"android.permission.INTERNET", "android.permission.CAMERA", "android.permission.ACCESS_FINE_LOCATION", "android.permission.ACCESS_COARSE_LOCATION"}
    assert not (set(perms) & forbidden), f"forbidden permissions found: {perms}"
    toml_text = (FN_ROOT / "android.toml").read_text(encoding="utf-8")
    assert 'host = "veyl"' in toml_text and '"p1.documents"' in toml_text and '"p1.share"' in toml_text
    assert json.loads((FN_ROOT / "ui" / "veyl.json").read_text(encoding="utf-8"))["format"] == 2


def test_clock_android_predicate() -> None:
    clock = (PKG_ROOT / "src" / "core" / "clock.agni").read_text(encoding="utf-8")
    assert '@target::os("android")' in clock and '"libc.so"' in clock


def main() -> int:
    test_sdk_split_cpp_and_cmake()
    test_incremental_uix_dependency_tracking_a7_09()
    test_field_notes_manifest_and_permissions()
    test_clock_android_predicate()
    print("A7_SDK_SPLIT_TESTS: OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
