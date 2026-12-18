"""Offline archive and layout contracts using inert executables and synthetic vendor bytes."""
import hashlib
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


def synthetic_stage(stage, windows):
    for name, src in payload.share_files().items():
        dst = stage / name
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(src, dst)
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
            self.assertFalse(any(n.startswith("stdlib/") for _, n in entries))
            names.append(f"{hashlib.sha256(archive.read_bytes()).hexdigest()}  {archive.name}")
        self.assertEqual((self.root / "dist/SHA256SUMS.txt").read_text().splitlines(), names)

    def test_reject_stale_or_missing_data(self):
        stage = self.root / "stage"
        synthetic_stage(stage, True)
        for name in ("bin/agni.exe", "share/agni/stdlib/std/math.agni", "share/licenses/agni/LICENSE-LLVM.txt",
                     "share/agni/debug/crux_gdb.py", payload.VENDOR + "/zlib-ng/ARCHIVES"):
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
