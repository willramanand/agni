"""Offline archive and layout contracts using inert executables and synthetic vendor bytes."""
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile
import tempfile
import unittest
import zipfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import release_payload as payload
import stage_vendors
import vendor_c


def update_agent_manifest(stage, *names):
    manifest_path = stage / payload.AGENT_BUNDLE_MANIFEST
    bundle = json.loads(manifest_path.read_text(encoding="utf-8"))
    for name in names:
        file_path = stage / "share/agni/agents" / name
        if file_path.is_file():
            data = file_path.read_bytes()
            bundle["files"][name] = {
                "bytes": len(data),
                "sha256": hashlib.sha256(data).hexdigest(),
            }
        else:
            bundle["files"].pop(name, None)
    manifest_path.write_bytes(
        (json.dumps(bundle, indent=2, sort_keys=True, ensure_ascii=False) + "\n").encode("utf-8")
    )


def synthetic_stage(stage, windows):
    for name, src in payload.share_files().items():
        dst = stage / name
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(src, dst)
    manifest_dst = stage / payload.AGENT_BUNDLE_MANIFEST
    manifest_dst.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(ROOT / "data/agents/bundle.json", manifest_dst)
    for name in payload.GENERATED_AGENT_FILES:
        dst = stage / name
        dst.parent.mkdir(parents=True, exist_ok=True)
        dst.write_bytes(b'{"schema_version": 1}\n')
    update_agent_manifest(stage, *(Path(name).name for name in payload.GENERATED_AGENT_FILES))
    tool = stage / ("bin/agni.exe" if windows else "bin/agni")
    tool.parent.mkdir()
    tool.write_bytes(b"inert CLI fixture\n")
    tool.chmod(0o755)
    for name in stage_vendors.LIBRARIES:
        lib = stage / payload.VENDOR / name
        lib.mkdir(parents=True)
        _, archives, metadata = vendor_c.stage_layout(vendor_c.VENDOR / name)
        for archive in archives:
            (lib / archive).write_bytes(("inert fixture " + archive).encode())
        for key, text in metadata.items():
            (lib / key).write_bytes(text.encode())


class Distribution(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory(prefix="agni release ")
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)

    def package(self, stage, target, *options, want=0):
        proc = subprocess.run([sys.executable, "-IB", ROOT / "scripts/package_release.py",
                               "--staged-dir", stage, "--version", "v0.5.0", "--target", target,
                               "--out-dir", self.root / "dist", *options], cwd=self.root,
                              capture_output=True, timeout=120)
        self.assertEqual(proc.returncode, want, (proc.stdout, proc.stderr))

    def test_both_formats_and_manifest(self):
        names = []
        for windows, target, ext in [(False, "linux-x64", "tar.gz"), (True, "windows-x64", "zip")]:
            stage = self.root / target
            synthetic_stage(stage, windows)
            self.package(stage, target)
            archive = self.root / "dist" / f"agni-0.5.0-{target}.{ext}"
            entries = payload.staged_files(stage, windows)
            payload.verify_archive(archive, entries, windows)
            self.assertEqual([n for _, n in entries if n.startswith("bin/")],
                             ["bin/agni.exe" if windows else "bin/agni"])
            entry_names = {n for _, n in entries}
            for name in ("bundle.json", "guide.json", "examples.json", "explain_links.json",
                         "std-index.json", "std-coverage.json"):
                self.assertIn(f"share/agni/agents/{name}", entry_names)
            self.assertFalse(any(n.startswith("stdlib/") for _, n in entries))
            names.append(f"{hashlib.sha256(archive.read_bytes()).hexdigest()}  {archive.name}")
        self.assertEqual((self.root / "dist/SHA256SUMS.txt").read_text().splitlines(), names)

    def test_reject_stale_or_missing_data(self):
        stage = self.root / "stage"
        synthetic_stage(stage, True)
        for name in ("bin/agni.exe", "share/agni/stdlib/std/math.agni", "share/licenses/agni/LICENSE-LLVM.txt",
                     "share/agni/debug/agni_gdb.py", payload.VENDOR + "/zlib-ng/ARCHIVES"):
            with self.subTest(name=name):
                p = stage / name
                original = p.read_bytes()
                p.unlink()
                with self.assertRaises((OSError, ValueError, vendor_c.Refused)):
                    payload.staged_files(stage, True)
                p.write_bytes(original)
        for name in ("bin/agnic.exe", "bin/crux.exe", "bin/cruxc.exe", "bin/fmt-cx.exe",
                     "stdlib/std/math.agni", "share/agni/stdlib/std/extra.agni", "lib/crux/vendor/legacy.a"):
            with self.subTest(name=name):
                p = stage / name
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_bytes(b"old")
                with self.assertRaises(ValueError):
                    payload.staged_files(stage, True)
                p.unlink()
                if name.startswith("stdlib/"):
                    p.parent.rmdir()
                    p.parent.parent.rmdir()
        (stage / "share/agni/stdlib/std/math.agni").write_bytes(b"stale")
        self.package(stage, "windows-x64", want=2)
        self.package(stage, "windows-x64", "--stdlib-dir", ROOT / "stdlib", want=2)
        self.assertEqual(list((self.root / "dist").iterdir()), [])

    def test_vendor_completeness(self):
        stage = self.root / "stage"
        synthetic_stage(stage, True)
        vendor = stage / payload.VENDOR
        archive = next((vendor / "aws-lc").glob("*.a"))
        archive.write_bytes(b"")
        with self.assertRaises(ValueError):
            payload.staged_files(stage, True)
        archive.write_bytes(b"fixture")
        (vendor / "aws-lc" / "DEPS").write_bytes(b"modified")
        with self.assertRaises(vendor_c.Refused):
            payload.staged_files(stage, True)
        (vendor / "aws-lc").rename(self.root / "held")
        with self.assertRaises(ValueError):
            payload.staged_files(stage, True)
        payload.staged_files(stage, True, release=False)

    def test_agent_data_and_generated_index(self):
        stage = self.root / "stage"
        synthetic_stage(stage, True)
        static_agents = [f"share/agni/agents/{name}" for name in payload.STATIC_AGENT_NAMES]
        entries = payload.staged_files(stage, True)
        names = {name for _, name in entries}
        for name in (payload.AGENT_BUNDLE_MANIFEST, *static_agents, *payload.GENERATED_AGENT_FILES):
            self.assertIn(name, names)
        for name in static_agents:
            with self.subTest(static=name):
                p = stage / name
                original = p.read_bytes()
                self.assertEqual(original, (ROOT / "data/agents" / p.name).read_bytes())
                p.unlink()
                for release in (True, False):
                    with self.assertRaises(ValueError):
                        payload.staged_files(stage, True, release=release)
                p.write_bytes(b'{"stale": true}\n')
                for release in (True, False):
                    with self.assertRaises(ValueError):
                        payload.staged_files(stage, True, release=release)
                p.write_bytes(original)
        manifest_path = stage / payload.AGENT_BUNDLE_MANIFEST
        original_manifest = manifest_path.read_bytes()
        with self.subTest(manifest="missing"):
            manifest_path.unlink()
            for release in (True, False):
                with self.assertRaises(ValueError):
                    payload.staged_files(stage, True, release=release)
            manifest_path.write_bytes(original_manifest)
        for bad in (b"{bad json", b"[]", b"null"):
            with self.subTest(manifest=bad):
                manifest_path.write_bytes(bad)
                for release in (True, False):
                    with self.assertRaises(ValueError):
                        payload.staged_files(stage, True, release=release)
                manifest_path.write_bytes(original_manifest)
        for key, bad_val in (("schema_version", "2.0"), ("generator_version", 99)):
            with self.subTest(manifest_meta=key):
                mutated = json.loads(original_manifest.decode("utf-8"))
                mutated[key] = bad_val
                manifest_path.write_bytes(json.dumps(mutated).encode("utf-8"))
                for release in (True, False):
                    with self.assertRaises(ValueError):
                        payload.staged_files(stage, True, release=release)
                manifest_path.write_bytes(original_manifest)
        for name in payload.GENERATED_AGENT_FILES:
            with self.subTest(generated=name):
                p = stage / name
                original = p.read_bytes()
                base = p.name
                # Missing while still referenced in bundle.json fails for both.
                p.unlink()
                for release in (True, False):
                    with self.assertRaises(ValueError):
                        payload.staged_files(stage, True, release=release)
                # Missing AND omitted from bundle.json fails for release=True, passes for release=False.
                update_agent_manifest(stage, base)
                with self.assertRaises(ValueError):
                    payload.staged_files(stage, True, release=True)
                payload.staged_files(stage, True, release=False)
                # Tampered valid JSON with stale bundle.json hash/bytes fails for both.
                manifest_path.write_bytes(original_manifest)
                p.write_bytes(b'{"schema_version": 1, "tampered": true}\n')
                for release in (True, False):
                    with self.assertRaises(ValueError):
                        payload.staged_files(stage, True, release=release)
                # Invalid JSON even if bundle.json hash matches fails for both.
                for bad in (b"", b"   \n", b"{bad json", b"null", b"123"):
                    p.write_bytes(bad)
                    update_agent_manifest(stage, base)
                    for release in (True, False):
                        with self.assertRaises(ValueError):
                            payload.staged_files(stage, True, release=release)
                p.write_bytes(original)
                manifest_path.write_bytes(original_manifest)
        with self.subTest(manifest="unbacked_entry"):
            mutated = json.loads(original_manifest.decode("utf-8"))
            mutated["files"]["unbacked.json"] = {
                "bytes": 2,
                "sha256": hashlib.sha256(b"{}").hexdigest(),
            }
            manifest_path.write_bytes(json.dumps(mutated).encode("utf-8"))
            for release in (True, False):
                with self.assertRaises(ValueError):
                    payload.staged_files(stage, True, release=release)
            manifest_path.write_bytes(original_manifest)
        extra = stage / "share/agni/agents/extra.json"
        extra.write_bytes(b"{}\n")
        with self.assertRaises(ValueError):
            payload.staged_files(stage, True)
        extra.unlink()

    def test_archive_readback(self):
        stage = self.root / "stage"
        synthetic_stage(stage, True)
        entries = payload.staged_files(stage, True)
        path = self.root / "trial.zip"
        for name, error in (("bin/agni.exe", "mismatched"), ("bin/extra.exe", "unexpected")):
            with zipfile.ZipFile(path, "w") as z:
                z.writestr(name, b"wrong")
            with self.assertRaisesRegex(ValueError, error):
                payload.verify_archive(path, entries, True)
        with zipfile.ZipFile(path, "w") as z:
            z.write(stage / "bin/agni.exe", "bin/agni.exe")
        with self.assertRaisesRegex(ValueError, "omitted"):
            payload.verify_archive(path, entries, True)


def synthetic_portable_stage(stage: Path, target: str) -> None:
    """Build a complete valid synthetic portable host tree for packaging tests."""
    import stage_install

    _, ext = payload.PORTABLE_HOST_SLUGS[target]
    windows = ext == "zip"
    for name, src in payload.share_files().items():
        dst = stage / name
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(src, dst)
    manifest_dst = stage / payload.AGENT_BUNDLE_MANIFEST
    manifest_dst.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(ROOT / "data/agents/bundle.json", manifest_dst)
    for name in payload.GENERATED_AGENT_FILES:
        dst = stage / name
        dst.parent.mkdir(parents=True, exist_ok=True)
        dst.write_bytes(b'{"schema_version": 1}\n')
    update_agent_manifest(stage, *(Path(name).name for name in payload.GENERATED_AGENT_FILES))

    exe = stage / ("bin/agni.exe" if windows else "bin/agni")
    exe.parent.mkdir(parents=True, exist_ok=True)
    exe.write_bytes(b"inert portable agni fixture\n")
    exe.chmod(0o755)

    # Bundled host LLVM fixtures (multicall names + resource headers).
    llvm_bin = stage / "lib/agni/llvm/bin"
    llvm_lib = stage / "lib/agni/llvm/lib"
    llvm_res = llvm_lib / "clang/23/include"
    llvm_bin.mkdir(parents=True, exist_ok=True)
    llvm_res.mkdir(parents=True, exist_ok=True)
    if windows:
        for tool_name in ("clang.exe", "lld-link.exe", "ld.lld.exe", "llvm-ar.exe", "LLVM-C.dll", "libclang.dll"):
            p = llvm_bin / tool_name
            p.write_bytes(f"fixture {tool_name}\n".encode())
        (llvm_lib / "placeholder.txt").write_bytes(b"llvm lib fixture\n")
    else:
        for tool_name in ("clang", "ld.lld", "llvm-ar", "llvm-symbolizer"):
            p = llvm_bin / tool_name
            p.write_bytes(f"#!/bin/sh\n# {tool_name}\n".encode())
            p.chmod(0o755)
        for lib_name in ("libLLVM-23.so", "libclang.so"):
            (llvm_lib / lib_name).write_bytes(f"so fixture {lib_name}\n".encode())
    (llvm_res / "stddef.h").write_bytes(b"#pragma once\n")

    # Minimal valid bundled native target SDK under share/agni/targets/<profile>/.
    sdk_dir = stage / "share/agni/targets" / target
    sdk_rt = sdk_dir / "runtime"
    sdk_rt.mkdir(parents=True, exist_ok=True)
    rt_file = sdk_rt / "libagni_rt.a"
    rt_file.write_bytes(b"!<arch>\n")
    sdk_inv = {
        "schema": 1,
        "files": [
            {
                "path": "runtime/libagni_rt.a",
                "size": rt_file.stat().st_size,
                "sha256": hashlib.sha256(rt_file.read_bytes()).hexdigest(),
                "mode": "0644",
            }
        ],
    }
    (sdk_dir / "files.json").write_bytes(
        (json.dumps(sdk_inv, indent=2, sort_keys=True) + "\n").encode("utf-8")
    )
    sdk_manifest = {
        "schema": 2 if target == "windows-x64-gnu" else 1,
        "profile": target,
        "triple": "x86_64-w64-windows-gnu" if target == "windows-x64-gnu" else (
            "aarch64-unknown-linux-gnu" if target == "linux-arm64" else "x86_64-unknown-linux-gnu"
        ),
        "runtimeAbi": 1,
        "interpreter": "" if windows else (
            "/lib/ld-linux-aarch64.so.1" if target == "linux-arm64" else "/lib64/ld-linux-x86-64.so.2"
        ),
    }
    (sdk_dir / "target-sdk.json").write_bytes(
        (json.dumps(sdk_manifest, indent=2, sort_keys=True) + "\n").encode("utf-8")
    )

    (stage / "README.md").write_bytes(b"# Agni Portable Toolchain\n")
    (stage / "LICENSE").write_bytes(b"MIT OR Apache-2.0\n")

    stage_install.generate_portable_manifests(
        stage,
        target,
        compiler_build_id="deadbeef1234",
        version="0.20.0",
        llvm_version="23.1.6",
    )


class PortableDistribution(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory(prefix="agni portable ")
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)

    def test_naming_separation_v17(self):
        legacy_names = [
            payload.host_archive_name("0.20.0", "windows-x64"),
            payload.host_archive_name("0.20.0", "linux-x64"),
            payload.host_archive_name("0.20.0", "linux-arm64"),
            payload.host_archive_name("0.20.0", "macos-x64"),
            payload.host_archive_name("0.20.0", "macos-arm64"),
            payload.target_sdk_archive_name("0.20.0", "linux-arm64", "gnu"),
        ]
        portable_names = [
            payload.portable_host_archive_name("0.20.0", "windows-x64-gnu"),
            payload.portable_host_archive_name("0.20.0", "linux-x64"),
            payload.portable_host_archive_name("0.20.0", "linux-arm64"),
            payload.portable_sdk_archive_name("0.20.0", "linux-arm64", 1),
            payload.portable_sdk_archive_name("0.20.0", "windows-x64-gnu", 1),
        ]
        self.assertEqual(portable_names[0], "agni-0.20.0-portable-windows-x64-ucrt.zip")
        self.assertEqual(portable_names[1], "agni-0.20.0-portable-linux-x64-gnu.tar.gz")
        self.assertEqual(portable_names[2], "agni-0.20.0-portable-linux-arm64-gnu.tar.gz")
        self.assertEqual(portable_names[3], "agni-0.20.0-portable-sdk-linux-arm64-r1.tar.gz")
        self.assertEqual(portable_names[4], "agni-0.20.0-portable-sdk-windows-x64-gnu-r1.tar.gz")
        for name in legacy_names:
            self.assertFalse(payload.is_portable_asset_name(name), name)
        for name in portable_names:
            self.assertTrue(payload.is_portable_asset_name(name), name)
            self.assertFalse(payload.is_legacy_asset_name(name), name)
        with self.assertRaises(ValueError):
            payload.portable_host_archive_name("0.20.0", "windows-x64")
        with self.assertRaises(ValueError):
            payload.portable_sdk_archive_name("0.20.0", "linux-arm64", 0)
        with self.assertRaises(ValueError):
            payload.portable_sdk_archive_name("0.20.0", "../bad", 1)

    def test_deterministic_repack_zip_and_tar_p11_01(self):
        for target, ext in (
            ("linux-x64", "tar.gz"),
            ("linux-arm64", "tar.gz"),
            ("windows-x64-gnu", "zip"),
        ):
            with self.subTest(target=target):
                stage = self.root / f"stage-{target}"
                synthetic_portable_stage(stage, target)
                out1 = self.root / f"out1-{target}"
                out2 = self.root / f"out2-{target}"
                for out_dir in (out1, out2):
                    # Alter source file mtimes between repacks; archive bytes must remain identical.
                    for p in stage.rglob("*"):
                        if p.is_file():
                            os.utime(p, (1700000000 + (100 if out_dir == out2 else 0),
                                         1700000000 + (100 if out_dir == out2 else 0)))
                    proc = subprocess.run(
                        [sys.executable, "-IB", ROOT / "scripts/package_release.py",
                         "--flavor", "portable", "--staged-dir", stage,
                         "--version", "0.20.0", "--target", target, "--out-dir", out_dir],
                        cwd=self.root, capture_output=True, timeout=120,
                    )
                    self.assertEqual(proc.returncode, 0, (proc.stdout, proc.stderr))
                archive_name = payload.portable_host_archive_name("0.20.0", target)
                a1 = out1 / archive_name
                a2 = out2 / archive_name
                self.assertEqual(a1.read_bytes(), a2.read_bytes(), f"non-deterministic repack for {target}")
                entries = payload.portable_staged_files(stage, target)
                enclosing = payload.portable_enclosing_dir("0.20.0", target)
                payload.verify_portable_archive(a1, entries, enclosing, windows=(ext == "zip"))

    def test_single_enclosing_folder_and_symlink_rejection(self):
        stage = self.root / "stage-linux"
        synthetic_portable_stage(stage, "linux-x64")
        entries = payload.portable_staged_files(stage, "linux-x64")
        enclosing = payload.portable_enclosing_dir("0.20.0", "linux-x64")

        # Reject member outside enclosing folder (tar).
        bad_tar = self.root / "outside.tar.gz"
        with tarfile.open(bad_tar, "w:gz") as tf:
            ti = tarfile.TarInfo("bin/agni")
            ti.size = 1
            ti.mode = 0o755
            tf.addfile(ti, __import__("io").BytesIO(b"x"))
        with self.assertRaisesRegex(ValueError, "outside enclosing folder"):
            payload.verify_portable_archive(bad_tar, entries, enclosing, windows=False)

        # Reject symlink entry inside tar.gz.
        sym_tar = self.root / "symlink.tar.gz"
        with tarfile.open(sym_tar, "w:gz") as tf:
            ti = tarfile.TarInfo(f"{enclosing}/bin/agni")
            ti.type = tarfile.SYMTYPE
            ti.linkname = "/usr/bin/true"
            tf.addfile(ti)
        with self.assertRaisesRegex(ValueError, "non-regular"):
            payload.verify_portable_archive(sym_tar, entries, enclosing, windows=False)

        # Reject symlink entry inside zip.
        sym_zip = self.root / "symlink.zip"
        with zipfile.ZipFile(sym_zip, "w") as zf:
            zi = zipfile.ZipInfo(f"{enclosing}/bin/agni.exe", date_time=(1980, 1, 1, 0, 0, 0))
            zi.external_attr = 0o120777 << 16
            zf.writestr(zi, b"target")
        with self.assertRaisesRegex(ValueError, "regular member"):
            payload.verify_portable_archive(sym_zip, entries, enclosing, windows=True)

        # Reject member outside enclosing folder (zip).
        bad_zip = self.root / "outside.zip"
        with zipfile.ZipFile(bad_zip, "w") as zf:
            zi = zipfile.ZipInfo("bin/agni.exe", date_time=(1980, 1, 1, 0, 0, 0))
            zf.writestr(zi, b"x")
        with self.assertRaisesRegex(ValueError, "outside enclosing folder"):
            payload.verify_portable_archive(bad_zip, entries, enclosing, windows=True)

    def test_manifest_and_inventory_consistency(self):
        stage = self.root / "stage-inv"
        synthetic_portable_stage(stage, "linux-x64")
        # Baseline passes.
        payload.portable_staged_files(stage, "linux-x64")

        tc_path = stage / "toolchain.json"
        hf_path = stage / "host-files.json"
        orig_tc = tc_path.read_bytes()
        orig_hf = hf_path.read_bytes()

        # Tampered host file fails SHA-256 verification.
        readme = stage / "README.md"
        orig_readme = readme.read_bytes()
        readme.write_bytes(b"TAMPERED\n")
        with self.assertRaisesRegex(ValueError, "sha256 mismatch|size mismatch"):
            payload.portable_staged_files(stage, "linux-x64")
        readme.write_bytes(orig_readme)

        # Extra unlisted host file fails.
        extra = stage / "share/agni/debug/rogue.txt"
        extra.write_bytes(b"rogue\n")
        with self.assertRaisesRegex(ValueError, "host-files.json mismatch"):
            payload.portable_staged_files(stage, "linux-x64")
        extra.unlink()

        # Absolute host path in toolchain.json fails.
        tc_doc = json.loads(orig_tc.decode("utf-8"))
        tc_doc["tools"]["clang"] = "/usr/bin/clang"
        tc_path.write_bytes(json.dumps(tc_doc).encode("utf-8"))
        with self.assertRaisesRegex(ValueError, "absolute host path"):
            payload.portable_staged_files(stage, "linux-x64")
        tc_path.write_bytes(orig_tc)

        # Duplicate JSON key fails.
        tc_path.write_bytes(b'{"schema": 1, "schema": 1}\n')
        with self.assertRaisesRegex(ValueError, "duplicate JSON key"):
            payload.portable_staged_files(stage, "linux-x64")
        tc_path.write_bytes(orig_tc)

        # Stale inventory.sha256 in toolchain.json fails.
        hf_doc = json.loads(orig_hf.decode("utf-8"))
        hf_doc["files"].reverse()
        hf_path.write_bytes(json.dumps(hf_doc).encode("utf-8"))
        with self.assertRaisesRegex(ValueError, "inventory.sha256"):
            payload.portable_staged_files(stage, "linux-x64")
        hf_path.write_bytes(orig_hf)

        # SDK file mismatch fails.
        sdk_rt = stage / "share/agni/targets/linux-x64/runtime/libagni_rt.a"
        orig_rt = sdk_rt.read_bytes()
        sdk_rt.write_bytes(b"corrupted")
        with self.assertRaisesRegex(ValueError, "SDK file (size|sha256) mismatch"):
            payload.portable_staged_files(stage, "linux-x64")
        sdk_rt.write_bytes(orig_rt)

        # Legacy file rejected in portable stage.
        legacy_bin = stage / "bin/agnic"
        legacy_bin.write_bytes(b"old")
        with self.assertRaisesRegex(ValueError, "legacy path forbidden"):
            payload.portable_staged_files(stage, "linux-x64")
        legacy_bin.unlink()

        # Unknown mandatoryFeature fails.
        tc_doc = json.loads(orig_tc.decode("utf-8"))
        tc_doc["mandatoryFeatures"] = ["native", "quantum-magic"]
        tc_path.write_bytes(json.dumps(tc_doc).encode("utf-8"))
        with self.assertRaisesRegex(ValueError, "mandatory feature"):
            payload.portable_staged_files(stage, "linux-x64")
        tc_path.write_bytes(orig_tc)

        # Missing resourceDir files on disk fails.
        tc_doc = json.loads(orig_tc.decode("utf-8"))
        tc_doc["llvm"]["resourceDir"] = "lib/agni/llvm/lib/clang/99"
        tc_path.write_bytes(json.dumps(tc_doc).encode("utf-8"))
        with self.assertRaisesRegex(ValueError, "resourceDir missing or empty"):
            payload.portable_staged_files(stage, "linux-x64")
        tc_path.write_bytes(orig_tc)

        # SDK files.json omitting required size/sha256 fails.
        sdk_inv_path = stage / "share/agni/targets/linux-x64/files.json"
        orig_sdk_inv = sdk_inv_path.read_bytes()
        bad_inv = json.loads(orig_sdk_inv.decode("utf-8"))
        bad_inv["files"][0].pop("sha256")
        sdk_inv_path.write_bytes(json.dumps(bad_inv).encode("utf-8"))
        with self.assertRaisesRegex(ValueError, "missing valid sha256"):
            payload.portable_staged_files(stage, "linux-x64")
        sdk_inv_path.write_bytes(orig_sdk_inv)

    def test_release_plan_portable_paths(self):
        import release_plan

        self.assertTrue(release_plan.releasable(["scripts/toolchain/inventory.py"]))
        self.assertTrue(release_plan.releasable(["cmake/PortableToolchains.json"]))
        self.assertTrue(release_plan.releasable(["scripts/release_payload.py"]))
        self.assertFalse(release_plan.releasable(["docs/manual/02-toolchain.md"]))


if __name__ == "__main__":
    unittest.main()
