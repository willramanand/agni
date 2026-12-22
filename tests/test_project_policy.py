"""End-to-end checks for package policies, workspace ownership, formatting and cache hits."""
from pathlib import Path
import hashlib
import json
import os
import subprocess
import sys
import tempfile
import unittest


AGNI = Path(sys.argv.pop(1)).resolve()
STRICT = 'profile = "strict"\n'
DEFAULT = 'profile = "recommended"\n'
SOURCE = 'module main;\nfn main(): i32 { return 0; }\n'
RECURSIVE = """module main;
fn down(n: i32): i32 {
    if (n == 0) { return 0; }
    return down(n - 1);
}
fn main(): i32 { return down(1); }
"""


def write(path, text):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8", newline="\n")


def package(folder, name="demo", source=SOURCE):
    write(folder / "agni.toml", f'[package]\nname = "{name}"\nversion = "0.1.0"\nentry = "src/main.agni"\n')
    file = folder / "src/main.agni"
    write(file, source)
    return file


class ProjectPolicy(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        self.app = self.root / "app"
        self.source = package(self.app)
        self.policy = self.app / "agni-lint.toml"

    def cli(self, *args, cwd=None, fail=False):
        proc = subprocess.run([AGNI, *args], cwd=cwd or self.app, text=True,
                              encoding="utf-8", errors="replace", capture_output=True,
                              env={**os.environ, "AGNI_DAEMON": "off"}, timeout=100)
        output = proc.stdout + proc.stderr
        self.assertEqual(proc.returncode, int(fail), (args, proc.returncode, output[:3000]))
        return output

    def inspect(self, *args, cwd=None):
        return json.loads(self.cli("lint", "--policy", *args, "--json", cwd=cwd))

    def test_generated_integration_tree_has_exact_component_boundaries(self):
        for directory, generated in (
                (".agni/veyl/dev/1/src", True),
                ("member/.agni/veyl/release/2/src", True),
                (".agni/veyl-other/dev", False),
                ("custom.agni/veyl/dev", False),
                (".agni/other/dev", False),
                ("src/veyl", False)):
            with self.subTest(directory=directory):
                file = self.app / directory / "module.agni"
                write(file, SOURCE)
                self.assertIs(self.inspect(file)["generated"], generated)

    def test_defaults_and_strict_read_only(self):
        before = self.inspect()
        write(self.policy, DEFAULT)
        self.assertFalse(self.inspect()["build_checks"])
        self.assertEqual(before["profile"], "recommended")
        bad = "module main;\nfn main():i32{return 0;}\n"
        write(self.source, bad)
        self.cli("build")
        write(self.policy, STRICT)
        self.assertTrue(self.inspect()["build_checks"])
        self.assertIn("F0002", self.cli("build", fail=True))
        self.assertEqual(self.source.read_text(), bad)
        self.cli("check")
        self.cli("fmt")
        self.cli("build", "--locked")
        self.cli("fmt", "--check")

    def test_strict_rechecks_the_cached_product(self):
        write(self.source, RECURSIVE)
        self.cli("fmt")
        self.cli("build")
        product = self.app / ".agni/build/dev" / ("demo.exe" if os.name == "nt" else "demo")
        lock = self.app / "agni.lock"
        def identity():
            return [(hashlib.sha256(p.read_bytes()).hexdigest(), p.stat().st_mtime_ns)
                    for p in (product, self.source, lock)]
        baseline = identity()
        write(self.policy, STRICT)
        self.cli("build", "--locked")
        self.assertEqual(identity(), baseline)
        write(self.policy, STRICT + '[rules]\n"recursion.direct" = "forbid"\n')
        self.assertIn("W0940", self.cli("build", "--locked", fail=True))
        self.assertEqual(identity(), baseline)
        write(self.policy, STRICT + '[rules]\n"recursion.direct" = "info"\n')
        self.cli("lint", "--deny-warnings")
        write(self.app / "agni-fmt.toml", "indent_width = 2\n")
        self.assertIn("F0002", self.cli("build", "--locked", fail=True))
        self.assertEqual(identity(), baseline)

    def test_workspace_lock_and_paths(self):
        sibling = self.root / "lib"
        package(sibling, "sibling")
        write(self.root / "agni.toml", '[workspace]\nmembers = ["app", "lib"]\n')
        write(self.root / "agni-lint.toml", STRICT + '[rules]\n"recursion.direct" = "forbid"\n')
        for member in (self.app, sibling):
            rules = self.inspect(cwd=member)["rules"]
            self.assertTrue(rules["recursion.direct"]["locked"])
        self.assertEqual(self.inspect("src/main.agni"), self.inspect("main.agni", cwd=self.app/"src"))
        write(self.policy, '[rules]\n"recursion.direct" = "off"\n')
        msg = self.cli("lint", "--policy", fail=True)
        self.assertIn("forbidden at", msg)
        write(self.policy, '[[overrides]]\nfiles = ["tests/**"]\n[overrides.rules]\n"recursion.direct" = "warn"\n')
        self.assertIn("forbidden at", self.cli("lint", "--policy", fail=True))
        write(self.policy, '[[overrides]]\nfiles = ["tests/**"]\n[overrides.rules]\n"discard.needless" = "info"\n')
        write(self.app / "tests/test.agni", SOURCE)
        self.assertEqual(self.inspect("tests/test.agni")["rules"]["discard.needless"]["level"], "info")
        self.assertEqual(self.inspect("src/main.agni")["rules"]["discard.needless"]["level"], "error")
        other = self.root / "unlisted"
        package(other, "independent")
        self.assertFalse(self.inspect(cwd=other)["build_checks"])

    def test_workspace_member_same_profile_allowed(self):
        sibling = self.root / "lib"
        package(sibling, "sibling")
        write(self.root / "agni.toml", '[workspace]\nmembers = ["app", "lib"]\n')
        write(self.root / "agni-lint.toml", 'profile = "first-party"\n')
        write(self.policy, 'profile = "first-party"\n')
        policy = self.inspect(cwd=self.app)
        self.assertEqual(policy["profile"], "first-party")
        self.assertTrue(policy["rules"]["import.unused"]["origin"].startswith(str(self.root / "agni-lint.toml")))
        write(self.policy, STRICT)
        self.assertIn("profile already selected", self.cli("lint", "--policy", fail=True))
        self.cli("fetch")
        lint_msg = self.cli("lint", fail=True)
        self.assertIn("E0005", lint_msg)
        self.assertIn("profile already selected", lint_msg)
        write(self.policy, DEFAULT)
        self.assertIn("profile already selected", self.cli("lint", "--policy", fail=True))
        # Root config without explicit profile uses default "recommended".
        write(self.root / "agni-lint.toml", '[rules]\n"recursion.direct" = "warn"\n')
        write(self.policy, DEFAULT)
        self.assertEqual(self.inspect(cwd=self.app)["profile"], "recommended")
        write(self.policy, STRICT)
        self.assertIn("profile already selected", self.cli("lint", "--policy", fail=True))

    def test_nonoverlapping_and_contradictory_patterns(self):
        config = ('[[overrides]]\nfiles=["src/**"]\n[overrides.rules]\n"recursion.direct"="forbid"\n'
                  '[[overrides]]\nfiles=["tests/**"]\n[overrides.rules]\n"recursion.direct"="warn"\n')
        write(self.policy, config)
        self.assertTrue(self.inspect("src/main.agni")["rules"]["recursion.direct"]["locked"])
        for overlapping in ("src/inner/**", "src/extra.agni", "src/**"):
            write(self.policy, config.replace("tests/**", overlapping))
            self.assertIn("forbidden at", self.cli("lint", "--policy", fail=True))

    def test_configuration_errors(self):
        for invalid in ('profile = "typo"', 'profile="strict"\nprofile="strict"',
                        '[rules]\n"bogus"="off"', '[rules]\n"import.unused"="sometimes"',
                        'generated = ["../lib.agni"]', 'generated = ["src/**"]',
                        '[[overrides]]\nfiles=["src/*.agni"]\n[overrides.rules]\n"recursion.direct"="error"',
                        'unknown = true', '#' * 65537):
            with self.subTest(invalid=invalid[:50]):
                write(self.policy, invalid)
                self.assertIn("agni-lint.toml", self.cli("lint", "--policy", fail=True))
        self.cli("check")
        self.assertIn("agni-lint.toml", self.cli("build", fail=True))

    def test_fix_is_explicit_and_idempotent(self):
        write(self.policy, STRICT)
        write(self.source, 'module main;\nfn main(): i32 { discard 1; return 0; }\n')
        self.cli("fmt")
        before = self.source.read_bytes()
        self.assertIn("W0938", self.cli("build", fail=True))
        self.cli("fix", "--dry-run", "--code", "W0938")
        self.assertEqual(self.source.read_bytes(), before)
        self.cli("fix", "--code", "W0938")
        self.cli("fmt")
        after = self.source.read_bytes()
        self.assertNotIn(b"discard", after)
        self.cli("fix", "--code", "W0938")
        self.cli("fmt", "--check")
        self.assertEqual(self.source.read_bytes(), after)
        self.cli("build")

    def test_safety_checks_are_unconditional(self):
        write(self.source, "module main;\nunsafe fn raw() {}\nfn main(): i32 { raw(); return 0; }\n")
        off = '[rules]\n' + ''.join(f'"{name}" = "off"\n' for name in self.inspect()["rules"])
        for settings in ("", DEFAULT, STRICT, off):
            write(self.policy, settings)
            for command in ("check", "lint", "build"):
                self.assertIn("unsafe", self.cli(command, fail=True).lower())


if __name__ == "__main__":
    unittest.main()
