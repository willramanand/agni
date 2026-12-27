"""Offline archive and layout contracts using inert executables and synthetic vendor bytes."""
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import sys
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


if __name__ == "__main__":
    unittest.main()
