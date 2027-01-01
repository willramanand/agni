"""Local helper fixtures only. Never source the installers or run a tool, download or change PATH."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1] / "site/public"


def write(root, name, text):
    p = root / name
    p.parent.mkdir(parents=True, exist_ok=True)
    p.write_bytes(text.encode())
    return p


def snapshot(root):
    return {f.relative_to(root).as_posix(): f.read_bytes() for f in root.rglob("*")
            if f.is_file() and not f.relative_to(root).parts[0].startswith(".agni-recovery.")}


class Payload:
    def setUp(self):
        temp = tempfile.TemporaryDirectory(prefix="agni payload ")
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.prefix = self.root / "prefix with space"
        self.input = self.root / "payload"
        self.exe = "bin/agni" + self.ext
        write(self.input, self.exe, "#!/inert\nnew").chmod(0o755)
        for name in ["share/agni/stdlib/std/math.agni", "lib/agni/vendor/zlib-ng/ARCHIVES",
                     "share/licenses/agni/LICENSE-LLVM.txt", "share/agni/debug/agni.natvis"]:
            write(self.input, name, "new")
        for name in ["bin/my-program", "lib/other/a", "share/other/b", "share/agni/examples/c",
                     "stdlib/other/d", "share/licenses/other/e"]:
            write(self.prefix, name, "user")
        self.users = snapshot(self.prefix)

    def legacy(self):
        for name in ("agni", "agnic", "crux", "cruxc", "fmt-cx"):
            write(self.prefix, "bin/" + name + self.ext, "previous")
        write(self.prefix, "stdlib/std/math.agni", "previous")

    def check(self, fail=False, success=True):
        proc = self.run_helper(fail)
        self.assertEqual(proc.returncode == 0, success, (proc.stdout, proc.stderr))
        if fail:
            self.assertIn(b"probe-failure", proc.stderr)
        for name, data in self.users.items():
            self.assertEqual((self.prefix / name).read_bytes(), data)
        if success:
            for name, data in snapshot(self.input).items():
                self.assertEqual((self.prefix / name).read_bytes(), data)

    def test_fresh_and_repeat(self):
        self.check()
        self.assertFalse(list(self.prefix.glob(".agni-recovery.*")))
        saved = write(self.prefix, "share/agni/stdlib/std/math.agni", "previous")
        self.check()
        backups = list(self.prefix.glob(".agni-recovery.*"))
        self.assertEqual(len(backups), 1)
        self.assertEqual((backups[0] / "old" / saved.relative_to(self.prefix)).read_bytes(), b"previous")

    def test_transition(self):
        self.legacy()
        self.check()
        previous = next(self.prefix.glob(".agni-recovery.*")) / "old"
        for name in ("agnic", "crux", "cruxc", "fmt-cx"):
            file = "bin/" + name + self.ext
            self.assertFalse((self.prefix / file).exists())
            self.assertEqual((previous / file).read_bytes(), b"previous")

    def test_unrelated_alias(self):
        self.legacy()
        alias = write(self.prefix, "bin/crux" + self.ext, "user")
        self.check()
        self.assertEqual(alias.read_bytes(), b"user")

    def test_unrecognized_destination(self):
        write(self.prefix, self.exe, "unrecognized")
        before = snapshot(self.prefix)
        self.check(success=False)
        self.assertEqual(snapshot(self.prefix), before)

    def test_wrong_layout(self):
        self.legacy()
        before = snapshot(self.prefix)
        write(self.input, "bin/agnic" + self.ext, "extra")
        self.check(success=False)
        self.assertEqual(snapshot(self.prefix), before)
        (self.input / ("bin/agnic" + self.ext)).unlink()
        (self.input / "share/agni/stdlib/std/math.agni").unlink()
        self.check(success=False)
        self.assertEqual(snapshot(self.prefix), before)

    def test_rollback(self):
        self.legacy()
        before = snapshot(self.prefix)
        self.check(fail=True, success=False)
        self.assertEqual(snapshot(self.prefix), before)

    def test_current_rollback(self):
        self.check()
        write(self.input, "share/agni/stdlib/std/math.agni", "replacement")
        write(self.input, "lib/agni/vendor/zlib-ng/ARCHIVES", "replacement")
        before = snapshot(self.prefix)
        self.check(fail=True, success=False)
        self.assertEqual(snapshot(self.prefix), before)

    def test_reject_portable_payload_in_legacy_installer(self):
        # Portable archives ship inside a single enclosing folder with toolchain.json/host-files.json.
        # Legacy installers must reject them without touching the existing destination.
        shutil.rmtree(self.input)
        enclosed = self.input / "agni-0.20.0-portable-fixture"
        write(enclosed, self.exe, "#!/inert\nportable").chmod(0o755)
        write(enclosed, "toolchain.json", '{"schema": 1, "mode": "bundled"}\n')
        write(enclosed, "host-files.json", '{"schema": 1, "files": []}\n')
        write(enclosed, "lib/agni/llvm/bin/clang" + self.ext, "inert")
        write(enclosed, "share/agni/stdlib/std/math.agni", "portable")
        before = snapshot(self.prefix)
        self.check(success=False)
        self.assertEqual(snapshot(self.prefix), before)


@unittest.skipUnless(shutil.which("sh"), "requires a POSIX shell")
class Posix(Payload, unittest.TestCase):
    ext = ""

    def run_helper(self, fail):
        text = (ROOT / "install.sh").read_text(encoding="utf-8")
        code = "set -eu\nINSTALL_DIR=\"$PWD/prefix with space\"\nBIN_LINK_DIR=\"$PWD/links\"\n"
        code += text[text.index("say() {"):text.index("need_cmd() {")]
        code += text[text.index('UNITS="'):text.index("main() {")]
        code += "trap restore_payload EXIT\n"
        code += "verify_tool() { " + ("err probe-failure" if fail else ":") + "; }\n"
        code += 'place_payload "$PWD/payload"\n'
        if os.name != "nt":
            code += "link_tool\n"
        return subprocess.run(["sh", "-c", code], cwd=self.root, capture_output=True, timeout=60)

    @unittest.skipIf(os.name == "nt", "native POSIX symlink behavior")
    def test_linked_parent(self):
        target = self.root / "unrelated"
        target.mkdir()
        write(target, "user", "kept")
        (self.prefix / "lib/agni").symlink_to(target, target_is_directory=True)
        self.check(success=False)
        self.assertEqual(snapshot(target), {"user": b"kept"})

    @unittest.skipIf(os.name == "nt", "native POSIX symlink behavior")
    def test_fresh_link(self):
        self.check()
        self.assertEqual((self.root / "links/agni").readlink(), self.prefix / "bin/agni")

    @unittest.skipIf(os.name == "nt", "native POSIX symlink behavior")
    def test_symlinks(self):
        self.legacy()
        links = self.root / "links"
        links.mkdir()
        (links / "agnic").symlink_to(self.prefix / "bin/agnic")
        (links / "agni").symlink_to(self.prefix / "bin/my-program")
        self.check()
        self.assertFalse((links / "agnic").is_symlink())
        self.assertEqual((links / "agni").readlink(), self.prefix / "bin/my-program")


@unittest.skipUnless(shutil.which("powershell") or shutil.which("pwsh"), "requires PowerShell")
class Windows(Payload, unittest.TestCase):
    ext = ".exe"

    def run_helper(self, fail):
        text = (ROOT / "install.ps1").read_text(encoding="utf-8")
        code = "$ErrorActionPreference = 'Stop'\n"
        code += text[text.index("    function Assert-LocalEntry"):text.index("    $rawVersion =")]
        code += "function Get-AgniVersion { " + ("throw 'probe-failure'" if fail else "'model'") + " }\n"
        code += "Set-AgniPayload (Join-Path $PWD 'payload') (Join-Path $PWD 'prefix with space')\n"
        shell = shutil.which("powershell") or shutil.which("pwsh")
        # Let a nested Windows PowerShell discover its own inbox modules from a PowerShell 7 host.
        env = {k: v for k, v in os.environ.items() if k.upper() != "PSMODULEPATH"}
        return subprocess.run([shell, "-NoProfile", "-NonInteractive", "-Command", code],
                              cwd=self.root, env=env, capture_output=True, timeout=60)


if __name__ == "__main__":
    unittest.main()
