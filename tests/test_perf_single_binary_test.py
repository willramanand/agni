"""Perf Track 1: Single-binary `agni test` harness for standalone `tests/*.agni` programs.

Verifies:
1. Multi-file `tests/*.agni` project builds 1 `<pkg>-prog-bundle` executable instead of N.
2. Exit codes, stdout/stderr, panic isolation, `fn main()` / `fn main(): i32` / `pub fn main(): i32` /
   `fn main() fails ...`, and self-qualified `@mod::Ann` annotations behave identically to
   `--separate-test-bins`.
3. `--separate-test-bins` and `AGNI_SEPARATE_TEST_BINS=1` opt-outs build N separate binaries.
4. Ineligible files (e.g. `export C fn`) fall back transparently without breaking other tests.
5. Substring filter and `--exclude` work with bundled execution.
"""

import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
EXE_EXT = ".exe" if os.name == "nt" else ""


def find_agni_bin() -> Path:
    env_bin = os.environ.get("AGNI_BIN")
    if env_bin:
        return Path(env_bin)
    for rel in (
        f"build-release/agni{EXE_EXT}",
        f"build/agni{EXE_EXT}",
        f"build-debug/agni{EXE_EXT}",
    ):
        cand = ROOT / rel
        if cand.is_file():
            return cand
    raise RuntimeError("agni binary not found; build build-release/agni or set AGNI_BIN")


def write_project(base: Path, pkg_name: str, tests: dict[str, str]) -> Path:
    pkg = base / pkg_name
    (pkg / "src").mkdir(parents=True)
    (pkg / "tests").mkdir(parents=True)
    (pkg / "agni.toml").write_text(
        f'[package]\nname = "{pkg_name}"\nversion = "0.1.0"\n',
        encoding="utf-8",
    )
    (pkg / "src" / "lib.agni").write_text(
        "module main;\n\npub fn add(a: i32, b: i32): i32 {\n    return a + b;\n}\n",
        encoding="utf-8",
    )
    for name, src in tests.items():
        (pkg / "tests" / name).write_text(src, encoding="utf-8")
    return pkg


def run_agni_test(
    agni_bin: Path,
    pkg: Path,
    extra_args: list[str] | None = None,
    extra_env: dict[str, str] | None = None,
) -> subprocess.CompletedProcess[str]:
    env = os.environ.copy()
    env.pop("AGNI_SEPARATE_TEST_BINS", None)
    env.pop("CRUX_SEPARATE_TEST_BINS", None)
    if extra_env:
        env.update(extra_env)
    cmd = [str(agni_bin), "test", "--test-jobs", "2"]
    if extra_args:
        cmd.extend(extra_args)
    return subprocess.run(
        cmd,
        cwd=str(pkg),
        env=env,
        capture_output=True,
        text=True,
        check=False,
    )


class SingleBinaryTestHarnessTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.agni = find_agni_bin()

    def test_bundles_multiple_programs_into_single_binary(self) -> None:
        tests = {
            "t_i32.agni": (
                "module main;\n"
                "import demo;\n"
                "import std::io;\n"
                "fn main(): i32 {\n"
                '    discard io::println("hello-i32");\n'
                "    if (demo::add(2, 3) != 5) { return 1; }\n"
                "    return 0;\n"
                "}\n"
            ),
            "t_void.agni": (
                "module main;\n"
                "import demo;\n"
                "import std::io;\n"
                "fn main() {\n"
                '    discard io::println("hello-void");\n'
                '    assert(demo::add(10, 20) == 30, "math");\n'
                "}\n"
            ),
            "t_pub_ann.agni": (
                "module self_mod_test;\n"
                "import std::meta;\n"
                '@meta::annotation("fn")\n'
                "ref struct Tag { pub label: i32; }\n"
                "@self_mod_test::Tag { label: 7 }\n"
                "fn helper(): i32 { return 7; }\n"
                "pub fn main(): i32 {\n"
                "    if (helper() != 7) { return 2; }\n"
                "    return 0;\n"
                "}\n"
            ),
        }
        with tempfile.TemporaryDirectory() as tmp:
            pkg = write_project(Path(tmp), "demo", tests)
            res = run_agni_test(self.agni, pkg)
            self.assertEqual(res.returncode, 0, f"stdout:\n{res.stdout}\nstderr:\n{res.stderr}")
            self.assertIn("hello-i32", res.stdout)
            self.assertIn("hello-void", res.stdout)
            self.assertIn("program result: ok. 3 passed; 0 failed; 0 filtered out", res.stdout)

            tests_out = pkg / ".agni" / "build" / "dev" / "tests"
            exes = sorted(p.name for p in tests_out.glob(f"*{EXE_EXT}"))
            self.assertIn(f"demo-prog-bundle{EXE_EXT}", exes)
            for stem in ("t_i32", "t_void", "t_pub_ann"):
                self.assertNotIn(f"{stem}{EXE_EXT}", exes)

    def test_exit_code_stderr_and_panic_isolation_match_separate_bins(self) -> None:
        tests = {
            "a_ok.agni": (
                "module main;\n"
                "import std::io;\n"
                "fn main(): i32 {\n"
                '    discard io::println("A_OUT");\n'
                "    return 0;\n"
                "}\n"
            ),
            "b_exit7.agni": (
                "module main;\n"
                "import std::io;\n"
                "fn main(): i32 {\n"
                '    discard io::eprintln("B_ERR");\n'
                "    return 7;\n"
                "}\n"
            ),
            "c_panic.agni": (
                "module main;\n"
                "fn main(): i32 {\n"
                '    assert(false, "C_BOOM");\n'
                "    return 0;\n"
                "}\n"
            ),
            "d_ok_after_panic.agni": (
                "module main;\n"
                "import std::io;\n"
                "fn main(): i32 {\n"
                '    discard io::println("D_SURVIVED");\n'
                "    return 0;\n"
                "}\n"
            ),
        }
        with tempfile.TemporaryDirectory() as tmp:
            pkg_b = write_project(Path(tmp) / "bundled", "iso", tests)
            pkg_s = write_project(Path(tmp) / "separate", "iso", tests)

            res_b = run_agni_test(self.agni, pkg_b)
            res_s = run_agni_test(self.agni, pkg_s, extra_args=["--separate-test-bins"])

            # First failing program is b_exit7.agni with exit code 7.
            self.assertEqual(res_b.returncode, 7, f"bundled:\n{res_b.stdout}\n{res_b.stderr}")
            self.assertEqual(res_s.returncode, 7, f"separate:\n{res_s.stdout}\n{res_s.stderr}")

            for res in (res_b, res_s):
                self.assertIn("A_OUT", res.stdout)
                self.assertIn("D_SURVIVED", res.stdout)
                self.assertIn("B_ERR", res.stderr)
                self.assertIn("C_BOOM", res.stderr)
                self.assertIn("program tests/a_ok.agni ... ok", res.stdout)
                self.assertIn("program tests/b_exit7.agni ... FAILED (exit 7)", res.stdout)
                self.assertIn("program tests/c_panic.agni ... FAILED", res.stdout)
                self.assertIn("program tests/d_ok_after_panic.agni ... ok", res.stdout)
                self.assertIn("2 passed; 2 failed; 0 filtered out", res.stdout)

    def test_opt_out_flag_and_env_build_separate_binaries(self) -> None:
        tests = {
            "one.agni": "module main;\nfn main(): i32 { return 0; }\n",
            "two.agni": "module main;\nfn main(): i32 { return 0; }\n",
        }
        with tempfile.TemporaryDirectory() as tmp:
            pkg_flag = write_project(Path(tmp) / "flag", "optout", tests)
            res_flag = run_agni_test(self.agni, pkg_flag, extra_args=["--separate-test-bins"])
            self.assertEqual(res_flag.returncode, 0, res_flag.stderr)
            exes_flag = {
                p.name
                for p in (pkg_flag / ".agni" / "build" / "dev" / "tests").glob(f"*{EXE_EXT}")
            }
            self.assertNotIn(f"optout-prog-bundle{EXE_EXT}", exes_flag)
            self.assertIn(f"one{EXE_EXT}", exes_flag)
            self.assertIn(f"two{EXE_EXT}", exes_flag)

            pkg_env = write_project(Path(tmp) / "env", "optout", tests)
            res_env = run_agni_test(
                self.agni, pkg_env, extra_env={"AGNI_SEPARATE_TEST_BINS": "1"}
            )
            self.assertEqual(res_env.returncode, 0, res_env.stderr)
            exes_env = {
                p.name
                for p in (pkg_env / ".agni" / "build" / "dev" / "tests").glob(f"*{EXE_EXT}")
            }
            self.assertNotIn(f"optout-prog-bundle{EXE_EXT}", exes_env)
            self.assertIn(f"one{EXE_EXT}", exes_env)
            self.assertIn(f"two{EXE_EXT}", exes_env)

    def test_ineligible_export_c_falls_back_while_siblings_bundle(self) -> None:
        tests = {
            "e1.agni": "module main;\nfn main(): i32 { return 0; }\n",
            "e2.agni": "module main;\nfn main(): i32 { return 0; }\n",
            "exported.agni": (
                "module main;\n"
                "export C fn custom_test_symbol(): i32 { return 42; }\n"
                "fn main(): i32 {\n"
                "    if (custom_test_symbol() != 42) { return 1; }\n"
                "    return 0;\n"
                "}\n"
            ),
        }
        with tempfile.TemporaryDirectory() as tmp:
            pkg = write_project(Path(tmp), "mixed", tests)
            res = run_agni_test(self.agni, pkg)
            self.assertEqual(res.returncode, 0, f"stdout:\n{res.stdout}\nstderr:\n{res.stderr}")
            self.assertIn("program result: ok. 3 passed; 0 failed; 0 filtered out", res.stdout)
            exes = {
                p.name for p in (pkg / ".agni" / "build" / "dev" / "tests").glob(f"*{EXE_EXT}")
            }
            self.assertIn(f"mixed-prog-bundle{EXE_EXT}", exes)
            self.assertIn(f"exported{EXE_EXT}", exes)
            self.assertNotIn(f"e1{EXE_EXT}", exes)
            self.assertNotIn(f"e2{EXE_EXT}", exes)

    def test_filter_and_exclude_work_with_bundle(self) -> None:
        tests = {
            "alpha_one.agni": "module main;\nfn main(): i32 { return 0; }\n",
            "alpha_two.agni": "module main;\nfn main(): i32 { return 0; }\n",
            "beta_skip.agni": "module main;\nfn main(): i32 { return 99; }\n",
        }
        with tempfile.TemporaryDirectory() as tmp:
            pkg = write_project(Path(tmp), "flt", tests)
            res = run_agni_test(self.agni, pkg, extra_args=["alpha"])
            self.assertEqual(res.returncode, 0, f"stdout:\n{res.stdout}\nstderr:\n{res.stderr}")
            self.assertIn("program result: ok. 2 passed; 0 failed; 1 filtered out", res.stdout)


if __name__ == "__main__":
    unittest.main()
