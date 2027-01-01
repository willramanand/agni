#!/usr/bin/env python3
"""A5-01..A5-05 structural, isolation, workflow, sample, and bindgen contract tests."""

from __future__ import annotations

import json
import subprocess
import sys
import tempfile
import tomllib
import unittest
from pathlib import Path


REPO_ROOT = Path(__file__).resolve().parents[2]


class WorkflowAndProjectTests(unittest.TestCase):
    def test_android_workflow_isolated(self) -> None:
        wf = REPO_ROOT / ".github" / "workflows" / "android.yml"
        self.assertTrue(wf.is_file())
        text = wf.read_text(encoding="utf-8")
        self.assertIn("AGNI_DAEMON: '0'", text)
        self.assertIn("GRADLE_USER_HOME:", text)
        self.assertIn("contents: read", text)
        self.assertIn("30.0.16248370", text)
        self.assertIn("verify_packaging.py", text)
        # Ensure android.yml never triggers desktop/remediation files or silently skips builds.
        self.assertNotIn("fix-native-audit-remediation", text)
        self.assertNotIn("fix-stdlib-audit-remediation", text)
        self.assertNotIn("if [ -x ./gradlew ]", text)
        self.assertNotIn("if-no-files-found: warn", text)
        self.assertIn("AGNI_GRADLE_VERSION: '8.10.2'", text)
        self.assertIn("if-no-files-found: error", text)

    def test_template_manifest_revision(self) -> None:
        manifest = json.loads((REPO_ROOT / "tools" / "android" / "templates" / "template-manifest.json").read_text(encoding="utf-8"))
        self.assertEqual(manifest["schema"], 1)
        self.assertEqual(manifest["template_id"], "agni-android")
        self.assertTrue(manifest["preserve_user_modified"])
        self.assertIn("*.kt", manifest["never_overwrite_patterns"])

    def test_kotlin_sample_descriptor_and_manifest_clean(self) -> None:
        sample = REPO_ROOT / "examples" / "android" / "kotlin-sample"
        toml_data = tomllib.loads((sample / "android.toml").read_text(encoding="utf-8"))
        self.assertEqual(toml_data["app_id"], "dev.agni.sample")
        self.assertEqual(toml_data["min_sdk"], 28)
        self.assertEqual(toml_data["abis"], ["arm64-v8a", "x86_64"])
        self.assertEqual(toml_data["host"], "kotlin")
        self.assertEqual(toml_data["module_type"], "hybrid")
        for bad in ("sdk_dir", "ndk_dir", "keystore_password", "key_password", "private_key"):
            self.assertNotIn(bad, toml_data)

        # Single authority: agni.toml must NOT have [android]
        agni_data = tomllib.loads((sample / "agni.toml").read_text(encoding="utf-8"))
        self.assertNotIn("android", agni_data)

        # App manifest adds zero unnecessary permissions
        manifest_xml = (sample / "app" / "src" / "main" / "AndroidManifest.xml").read_text(encoding="utf-8")
        self.assertNotIn("uses-permission", manifest_xml)

        # Bindings descriptor matches frozen A4 schema
        bindings = json.loads((sample / "bindings.json").read_text(encoding="utf-8"))
        self.assertEqual(bindings["schema"], 1)
        self.assertEqual(bindings["library"], "kotlin_sample")
        self.assertFalse(bindings["emit_on_unload"])
        for m in bindings["methods"]:
            self.assertIn("is_static", m)
            self.assertFalse(m["is_static"])

    def test_aar_consumer_zero_agni_dependency(self) -> None:
        consumer = REPO_ROOT / "examples" / "android" / "aar-consumer"
        for f in consumer.rglob("*"):
            if f.is_file() and f.suffix in {".kts", ".properties", ".xml", ".pro"}:
                text = f.read_text(encoding="utf-8")
                self.assertNotIn("dev.agni.android", text, str(f))
                self.assertNotIn("includeBuild", text, str(f))
                self.assertNotIn("AGNI_ANDROID_NDK", text, str(f))
        app_gradle = (consumer / "app" / "build.gradle.kts").read_text(encoding="utf-8")
        self.assertIn("isMinifyEnabled = true", app_gradle)
        self.assertIn("isShrinkResources = true", app_gradle)
        self.assertIn("dev.agni.sample:agni-sample-lib:1.0.0", app_gradle)
        self.assertIn("arm64-v8a", app_gradle)
        self.assertIn("x86_64", app_gradle)

    def test_gradle_plugin_no_console_scraping_and_isolated_roots(self) -> None:
        plugin_dir = REPO_ROOT / "tools" / "android" / "gradle-plugin" / "src" / "main"
        all_kt = "\n".join(p.read_text(encoding="utf-8") for p in plugin_dir.rglob("*.kt"))
        for task_name in (
            "ResolveAgniAndroidTask",
            "GenerateAgniBindingsTask",
            "CompileVeylBundleTask",
            "BuildAgniNativeTask",
            "LinkAgniBridgeTask",
            "VerifyAgniNativeTask",
            "RecordAgniArtifactsTask",
        ):
            self.assertIn(task_name, all_kt)
        self.assertIn("native/$varName/$abi", all_kt)
        self.assertIn("bridge/$varName/$abi/stripped", all_kt)
        self.assertIn("bridge/$varName/$abi/symbols", all_kt)
        self.assertIn("variant.proguardFiles.add", all_kt)
        self.assertIn("ALLOWED_NEEDED_LIBS", all_kt)
        self.assertIn("DT_SONAME mismatch", all_kt)
        self.assertIn("Build ID mismatch", all_kt)
        self.assertIn("max-page-size=16384", all_kt)
        self.assertIn("addGeneratedSourceDirectory", all_kt)
        self.assertIn("@CacheableTask", all_kt)

    def test_bindgen_integration_if_present(self) -> None:
        bindgen = REPO_ROOT / "tools" / "android" / "bindgen" / "agni_bindgen.py"
        if not bindgen.is_file():
            self.skipTest("a4-jni-kotlin bindgen not yet landed")
        sample = REPO_ROOT / "examples" / "android" / "kotlin-sample"
        with tempfile.TemporaryDirectory(prefix="agni-a5-bindgen-") as tmp:
            t = Path(tmp)
            proc = subprocess.run(
                [
                    sys.executable, str(bindgen),
                    "--descriptor", str(sample / "bindings.json"),
                    "--header", str(sample / "include" / "kotlin_sample.h"),
                    "--kotlin-out", str(t / "kotlin"),
                    "--c-out", str(t / "c"),
                    "--version-script-out", str(t / "exports.map"),
                    "--keep-rules-out", str(t / "keep.pro"),
                    "--manifest-out", str(t / "manifest.json"),
                ],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            self.assertTrue((t / "manifest.json").is_file())


if __name__ == "__main__":
    unittest.main()
