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
import host_toolchain


def write(path, text=""):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8")


class ToolchainTests(unittest.TestCase):
    def setUp(self):
        self.pins = json.loads(host_toolchain.MANIFEST.read_text(encoding="utf-8"))

    def test_archive_selection(self):
        for index, version in enumerate(pair.VERSIONS):
            selected = host_toolchain.resolve(self.pins, "Linux", f"shard-{index}")
            self.assertEqual(selected, host_toolchain.resolve(self.pins, "Linux", version))
            self.assertEqual(selected[2], index)
        for host in ("Windows", "Linux"):
            version, digest, _ = host_toolchain.resolve(self.pins, host, "release")
            self.assertEqual(version, self.pins["release"])
            self.assertRegex(digest, r"^[a-f0-9]{64}$")

    def test_reject_unregistered_or_incomplete_archives(self):
        for selection in ("shard-2", "", "23.1.6git", "../release"):
            with self.assertRaises(ValueError):
                host_toolchain.resolve(self.pins, "Linux", selection)
        entry = self.pins["versions"][self.pins["release"]]
        for digest in ("", "x" * 64, "f" * 63, "0" * 65):
            entry["windows_sha256"] = digest
            with self.assertRaises(ValueError):
                host_toolchain.resolve(self.pins, "Windows", "release")
        self.pins["linux_shards"][1] = self.pins["linux_shards"][0]
        with self.assertRaises(ValueError):
            host_toolchain.resolve(self.pins, "Linux", "shard-0")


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
        write(self.pkg / pair.SDK_PRODUCER)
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
        prefix = self.work / "installed"
        installed = prefix / "bin/agni"
        output = self.work / "veyl"
        sdk = output / "work/veyl-sdk"

        def command(argv, *, cwd, env):
            self.assertNotIn("AGNI_COMPILER", env)
            suite = Path(argv[-2]).name if len(argv) > 1 else ""
            interop_suite = len(argv) >= 4 and Path(argv[-4]).name == "test_c_import_and_interop.py"
            producing = argv[-1] == str(self.pkg / pair.SDK_PRODUCER)
            if producing or suite.startswith("test_veyl_") or interop_suite:
                compiler = installed if producing else Path(argv[-3] if interop_suite else argv[-1])
                self.assertEqual(env["AGNI_BIN"], str(compiler))
                self.assertEqual(env["PATH"].split(os.pathsep)[0], str(compiler.parent))
                self.assertNotIn("AGNI_BUILD_DIR", env)
            else:
                self.assertEqual(env["AGNI_BIN"], str(build / "agni"))
                self.assertEqual(env["AGNI_BUILD_DIR"], str(self.work / "project-build"))
            if suite == "test_veyl_project.py":
                self.assertEqual(env["AGNI_VEYL_SDK"], str(sdk))
                if mutation == "skipped" and argv[-1] == str(installed):
                    return subprocess.CompletedProcess(argv, 77)
                if mutation == "changed-sdk":
                    write(sdk / "VERSION", "changed")
            else:
                self.assertNotIn("AGNI_VEYL_SDK", env)
            if argv[:2] == ["cmake", "--install"]:
                self.assertEqual(argv[2:], [str(build), "--prefix", str(prefix)])
                if mutation != "missing-install":
                    for item in pair.INSTALLED:
                        write(prefix / item, item)
            if producing:
                self.assertEqual(argv[1:4], [f"-DAGNI={installed}", f"-DOUTPUT={output}", "-P"])
                if mutation != "missing-sdk":
                    for item in pair.SDK_INPUTS:
                        write(sdk / item, item)
            self.assertEqual(env["AGNI_PACKAGES_DIR"], str(self.pkg / "packages"))
            self.assertNotIn("CRUX_PACKAGES_DIR", env)
            self.assertNotIn("CRUX_COMPILER", env)
            self.assertNotIn("AGNI_REGISTRY_TOKEN", env)
            if argv[:2] == ["cmake", "-S"]:
                self.assertIn(f"-DCMAKE_CXX_COMPILER={self.llvm / 'bin/clang++'}", argv)
                self.assertIn("-DAGNI_LLVM_VERSION=23.1.6", argv)
                stdlib = self.root / "other" if mutation == "stdlib" else self.src / "stdlib"
                write(build / "CMakeCache.txt", f"AGNI_SELECTED_LLD:INTERNAL={self.llvm}/bin/ld.lld\n")
                write(build / "generated/config.hpp",
                      f'#define AGNI_STDLIB_DIR R"({stdlib})"\n'
                      f'#define AGNI_CLANG_PATH R"({self.llvm / "bin/clang"})"\n'
                      f'#define AGNI_LLVM_LIBRARY R"({self.llvm / "lib/libLLVM-23.so"})"\n')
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
                        AGNI_PACKAGES_DIR="wrong", CRUX_PACKAGES_DIR="other", AGNI_VEYL_SDK="stale"), \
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
        installed = str(self.work / "installed/bin/agni")
        self.assertEqual(set(data["installed"]), set(pair.INSTALLED))
        self.assertEqual(set(data["veyl_sdk"]), set(pair.SDK_INPUTS))
        self.assertEqual(
            [line[-1] for line in cmd if line[-2] == str(self.src / "tests/test_veyl_project.py")],
            [cli, installed],
        )
        self.assertEqual(
            [line[-3] for line in cmd if len(line) >= 4 and line[-4] == str(self.src / "tests/integration/test_c_import_and_interop.py") and line[-2:] == ["SdkFree", "Export"]],
            [cli, installed],
        )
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
                             ("missing-sdk", FileNotFoundError), ("missing-install", FileNotFoundError),
                             ("changed-sdk", ValueError), ("skipped", subprocess.CalledProcessError),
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
        # The manually selected repository revision cannot choose the archive
        # run by this workflow. Check the independent pin against the release.
        pins = json.loads((ROOT / "cmake/HostToolchains.json").read_text(encoding="utf-8"))
        version = pins["release"]
        sha = pins["versions"][version]["linux_sha256"]
        self.assertIn(f"bundle=LLVM-{version}-Linux-X64", text)
        self.assertIn(f"llvmorg-{version}/$bundle.tar.zst", text)
        self.assertIn(f"--llvm-version {version}", text)
        self.assertIn(f"{sha}  llvm.tar.zst", text)
        self.assertIn("sha256sum --check -", text)


if __name__ == "__main__":
    unittest.main()
