#!/usr/bin/env python3
"""Lightweight controls for scripts/validate_pair.py. No compiler build or network."""
import contextlib
import io
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import validate_pair as pair


def write(path, text=""):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8")


class PairTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = root = Path(temp.name).resolve()
        self.src = root / "agni"
        self.pkg = root / "chosen"
        self.llvm = root / "LLVM 23"
        self.work = root / "work"
        self.args = SimpleNamespace(agni=self.src, packages=self.pkg, llvm_root=self.llvm,
                                    llvm_version="23.1.6", jobs=2, work=self.work, agni_sha=None,
                                    packages_sha=None, vendor_cache=root / "archives")
        write(self.src / "stdlib/std/math.agni")
        write(self.src / "tests/package_plan.py", (ROOT / "tests/package_plan.py").read_text(encoding="utf-8"))
        write(root / "agni-packages/packages" / pair.SQL)  # Deliberate wrong sibling.
        write(self.pkg / "packages" / pair.SQL)
        write(self.pkg / "packages/http3/agni.toml")
        self.lock = self.pkg / "packages/sql-sqlite/agni.lock"
        write(self.lock, 'root = "sqlite"')
        write(self.pkg / pair.CHECK, """
def discover_projects(root):
    return list(root.rglob("agni.toml")), set(root.rglob("agni.lock"))
""")
        write(self.pkg / pair.FIXTURES)
        for item in ("bin/clang", "bin/clang++", "bin/ld.lld", "bin/llvm-ar", "bin/llvm-nm",
                     "bin/llvm-symbolizer", "bin/llvm-readobj", "bin/llvm-objcopy", "lib/libLLVM-23.so", "lib/libclang.so"):
            write(self.llvm / item, item)

    def test_working_inputs_and_frozen_revisions(self):
        previous = pair.source_identity(self.pkg)
        write(self.lock, 'root = "other"')
        self.assertNotEqual(previous, pair.source_identity(self.pkg))
        with self.assertRaises(ValueError):
            pair.source_identity(self.pkg, "a" * 40)
        (self.pkg / ".git").mkdir()
        sha = "b" * 40
        for commit, status in [(sha, ""), ("a" * 40, ""), ("", ""), (sha[:10], ""), (sha, " M agni.lock")]:
            with self.subTest(commit=commit, status=status), patch.object(
                    subprocess, "check_output", side_effect=[str(self.pkg), sha, status]):
                if commit == sha and not status:
                    self.assertEqual(pair.source_identity(self.pkg, commit)["head"], sha)
                else:
                    with self.assertRaises(ValueError):
                        pair.source_identity(self.pkg, commit)

    def test_foreign_dependencies(self):
        for path, table in ((self.pkg / "packages" / pair.SQL, "[dependencies]\ndep"),
                            (self.lock, "[[packages]]\npath")):
            with self.subTest(path=path):
                value = '"../../../other"'
                write(path, f"{table} = " + (value if path == self.lock else "{path=" + value + "}"))
                with self.assertRaisesRegex(ValueError, "outside package root"):
                    pair.verify_packages(self.pkg)
                write(path)

    def simulate(self, mutation=""):
        # Only command formation and fail-closed orchestration. Actual compilation
        # and package checks run separately in the pair job.
        build = self.work / "build"

        def command(argv, *, cwd, env):
            self.assertNotIn("AGNI_COMPILER", env)
            self.assertEqual(env["AGNI_BIN"], str(build / "agni"))
            self.assertEqual(env["AGNI_PACKAGES_DIR"], str(self.pkg / "packages"))
            self.assertNotIn("CRUX_PACKAGES_DIR", env)
            self.assertNotIn("CRUX_COMPILER", env)
            self.assertNotIn("AGNI_REGISTRY_TOKEN", env)
            if argv[:2] == ["cmake", "-S"]:
                self.assertIn(f"-DCMAKE_CXX_COMPILER={self.llvm / 'bin/clang++'}", argv)
                self.assertIn("-DAGNI_LLVM_VERSION=23.1.6", argv)
                stdlib = self.root / "other" if mutation == "stdlib" else self.src / "stdlib"
                write(build / "CMakeCache.txt", f"CRUX_SELECTED_LLD:INTERNAL={self.llvm}/bin/ld.lld\n")
                write(build / "generated/config.hpp",
                      f'#define CRUX_STDLIB_DIR R"({stdlib})"\n'
                      f'#define CRUX_CLANG_PATH R"({self.llvm / "bin/clang"})"\n'
                      f'#define CRUX_LLVM_LIBRARY R"({self.llvm / "lib/libLLVM-23.so"})"\n')
            if argv[:2] == ["cmake", "--build"]:
                self.assertEqual(argv[argv.index("--target") + 1:], ["agni"])
                if mutation != "missing":
                    write(build / "agni")
            if "--agni" in argv and mutation == "locks":
                write(self.lock, 'root = "different"')
            if argv[-1] == "version" and mutation == "binary":
                write(build / "agni", "replacement")
            return subprocess.CompletedProcess(argv, 1 if mutation == "failed" else 0)

        with patch.dict(os.environ, AGNI_COMPILER="stale", AGNI_BIN="stale", CRUX_COMPILER="stale",
                        AGNI_PACKAGES_DIR="wrong", CRUX_PACKAGES_DIR="other"), \
                patch.object(pair.platform, "system", return_value="Linux"), \
                patch.object(pair.platform, "machine", return_value="x86_64"), \
                patch.object(subprocess, "run", side_effect=command), contextlib.redirect_stdout(io.StringIO()):
            pair.validate(self.args)

    def test_exact_pair_commands(self):
        self.simulate()
        data = json.loads((self.work / "pair.json").read_text(encoding="utf-8"))
        self.assertEqual(data["status"], "passed")
        cli = str(self.work / "build/agni")
        cmd = [entry["argv"] for entry in data["commands"]]
        self.assertEqual([line[-1] for line in cmd if "--agni" in line], [cli, cli])
        self.assertEqual(sum("--no-agni" in line for line in cmd), 2)
        self.assertEqual(set(data["executables"]), {"agni"})
        self.assertEqual(data["executables"]["agni"]["path"], cli)
        self.assertEqual(sum("--test" in line for line in cmd), 6)
        for line in cmd:
            if "--test" in line:
                self.assertEqual(line[:2], [cli, "check"])
        self.assertEqual([line[:2] for line in cmd if "--source-plan" in line], [[cli, "build"]])
        self.assertTrue(any(line[:2] == [cli, "check"] and "--locked" in line and "--offline" in line
                            for line in cmd))
        self.assertFalse(any("publish" in part for line in cmd for part in line))
        plan = (self.work / "sql.plan.toml").read_text(encoding="utf-8")
        self.assertIn((self.pkg / "packages/sql-sqlite").as_posix(), plan)
        self.assertNotIn((self.root / "agni-packages").as_posix(), plan)

    def test_failures_cannot_validate(self):
        for case, reason in (("missing", FileNotFoundError), ("binary", ValueError),
                             ("stdlib", ValueError), ("locks", ValueError),
                             ("failed", subprocess.CalledProcessError)):
            with self.subTest(case=case):
                self.work = self.args.work = self.root / case
                with self.assertRaises(reason):
                    self.simulate(case)
                record = json.loads((self.work / "pair.json").read_text(encoding="utf-8"))
                self.assertEqual(record["status"], "incomplete")

    def test_no_fallback_and_no_shared_build(self):
        self.args.agni_sha = "0" * 40
        with self.assertRaisesRegex(ValueError, "both commit IDs"):
            self.simulate()
        self.args.agni_sha = None
        self.work.mkdir()
        with self.assertRaises(FileExistsError):
            self.simulate()
        self.work = self.args.work = self.root / "clean"
        (self.pkg / "packages" / pair.SQL).unlink()
        with self.assertRaises(FileNotFoundError):
            self.simulate()

    def test_workflow_has_no_release_path(self):
        text = (ROOT / ".github/workflows/validate-pair.yml").read_text(encoding="utf-8")
        self.assertEqual(re.findall(r"^  (\w+):", text.split("permissions:")[0], re.M), ["workflow_dispatch"])
        self.assertIn("permissions:\n  contents: read\n", text)
        self.assertEqual(re.findall(r"uses: (\S+?)@[a-f0-9]{40}", text), ["actions/checkout"] * 2)
        self.assertEqual(text.count("persist-credentials: false"), 2)
        self.assertNotRegex(text, r"secrets\.|: write\b|publish_package|workflow_call:|gh workflow")
        self.assertIn("--agni-sha \"$AGNI_SHA\"", text)
        self.assertIn("--packages-sha \"$PACKAGES_SHA\"", text)
        self.assertEqual(text.count("^[0-9a-f]{40}$"), 2)
        ci = (ROOT / "scripts/ci-linux.sh").read_text(encoding="utf-8")
        sha = re.search(r"23\.1\.6\) shard=0; digest=([0-9a-f]{64})", ci)[1]
        self.assertIn(f"{sha}  llvm.tar.zst", text)
        self.assertIn("sha256sum --check -", text)


if __name__ == "__main__":
    unittest.main()
