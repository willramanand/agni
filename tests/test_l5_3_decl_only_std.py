"""L5.3 declaration-only std loading tests (Part 1: frontend/loader parity & snapshot behavior)."""

import json
import os
import pathlib
import subprocess
import sys
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tests"))
from frontend_probe import stage_probe  # noqa: E402

STDLIB_ROOT = ROOT / "stdlib"
DOC_PATH = ROOT / "docs" / "architecture" / "decl-only-std-loading.md"
EXE = ".exe" if os.name == "nt" else ""


def find_agni() -> pathlib.Path:
    if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
        arg_path = pathlib.Path(sys.argv[1])
        if arg_path.is_file():
            sys.argv.pop(1)
            return arg_path.resolve()
    if selected := os.environ.get("AGNI_CLI"):
        return pathlib.Path(selected).resolve()
    candidates = (
        ROOT / "build-release" / f"agni{EXE}",
        ROOT / "build-debug" / f"agni{EXE}",
        ROOT / "build" / f"agni{EXE}",
    )
    for cand in candidates:
        if cand.is_file():
            return cand
    raise RuntimeError("agni binary not found")


CLI = find_agni()


def run_agni(args, cwd, env_extra=None):
    env = os.environ.copy()
    env.pop("AGNI_STD_CACHE", None)
    env["AGNI_DAEMON"] = "0"
    if env_extra:
        env.update(env_extra)
    return subprocess.run(
        [str(CLI), *args],
        cwd=str(cwd),
        env=env,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=180,
    )


class DeclOnlyStdLoadingPart1Tests(unittest.TestCase):
    def test_architecture_doc_present(self) -> None:
        self.assertTrue(DOC_PATH.is_file(), f"missing architecture note: {DOC_PATH}")

    def test_uuid_check_and_build_cold_warm_parity(self) -> None:
        code = (
            "module main;\n"
            "import std::uuid::Uuid;\n"
            "fn main(): i32 {\n"
            "    let u = Uuid::nil();\n"
            "    if (u.is_nil()) { return 0; }\n"
            "    return 1;\n"
            "}\n"
        )
        with tempfile.TemporaryDirectory(prefix="l5_3_uuid_") as td:
            td_path = pathlib.Path(td)
            src = td_path / "uuid_app.agni"
            src.write_text(code, encoding="utf-8")

            check_timings = td_path / "check_cold.json"
            check_res = run_agni(
                [
                    "check",
                    str(src),
                    "--cache-root",
                    str(td_path / "cache_cold"),
                    "--no-incremental",
                    "--no-daemon",
                    "--timings",
                    str(check_timings),
                ],
                cwd=td_path,
                env_extra={"AGNI_STD_SNAPSHOT": "off"},
            )
            self.assertEqual(check_res.returncode, 0, check_res.stderr or check_res.stdout)
            check_counters = json.loads(check_timings.read_text(encoding="utf-8"))["counters"]
            self.assertEqual(check_counters["modules_checked"], 26)
            self.assertGreaterEqual(check_counters["bodies_unparsed"], 400, check_counters)

            build_timings = td_path / "build_cold.json"
            exe_path = td_path / f"uuid_app{EXE}"
            build_res = run_agni(
                [
                    "build",
                    str(src),
                    "-o",
                    str(exe_path),
                    "--cache-root",
                    str(td_path / "cache_cold"),
                    "--no-incremental",
                    "--no-daemon",
                    "--timings",
                    str(build_timings),
                ],
                cwd=td_path,
                env_extra={"AGNI_STD_SNAPSHOT": "off"},
            )
            self.assertEqual(build_res.returncode, 0, build_res.stderr or build_res.stdout)
            build_counters = json.loads(build_timings.read_text(encoding="utf-8"))["counters"]
            self.assertEqual(build_counters["modules_checked"], 26)
            self.assertEqual(build_counters["bodies_unparsed"], 0, build_counters)
            self.assertLess(
                check_counters["std_bodies_checked"],
                build_counters["std_bodies_checked"] // 2 + 100,
                (check_counters, build_counters),
            )
            self.assertLess(
                check_counters["borrow_work"],
                build_counters["borrow_work"],
                (check_counters, build_counters),
            )

            # Explicit --std-root, --lint, and --doc-check disable decl_only_std so full std bodies check.
            stdroot_timings = td_path / "check_stdroot.json"
            stdroot_res = run_agni(
                [
                    "check",
                    str(src),
                    "--std-root",
                    str(STDLIB_ROOT),
                    "--cache-root",
                    str(td_path / "cache_stdroot"),
                    "--no-incremental",
                    "--no-daemon",
                    "--timings",
                    str(stdroot_timings),
                ],
                cwd=td_path,
                env_extra={"AGNI_STD_SNAPSHOT": "off"},
            )
            self.assertEqual(stdroot_res.returncode, 0, stdroot_res.stderr or stdroot_res.stdout)
            stdroot_counters = json.loads(stdroot_timings.read_text(encoding="utf-8"))["counters"]
            self.assertEqual(stdroot_counters["bodies_unparsed"], 0, stdroot_counters)

            # Build seeds complete std.agnimod (decl-only check never corrupts snapshot), and warm
            # build hits std_snapshot cleanly.
            warm_cache = td_path / "cache_warm"
            env_warm = {
                "AGNI_STD_CACHE": str(warm_cache),
                "AGNI_STD_SNAPSHOT": "on",
                "AGNI_INTERNAL_STD_SNAPSHOT_STRICT": "1",
            }
            seed_res = run_agni(
                [
                    "build",
                    str(src),
                    "-o",
                    str(td_path / f"uuid_seed{EXE}"),
                    "--cache-root",
                    str(td_path / "cache_seed"),
                    "--no-daemon",
                ],
                cwd=td_path,
                env_extra=env_warm,
            )
            self.assertEqual(seed_res.returncode, 0, seed_res.stderr or seed_res.stdout)

            warm_timings = td_path / "build_warm.json"
            warm_res = run_agni(
                [
                    "build",
                    str(src),
                    "-o",
                    str(td_path / f"uuid_warm{EXE}"),
                    "--cache-root",
                    str(td_path / "cache_warm_build"),
                    "--no-daemon",
                    "--timings",
                    str(warm_timings),
                ],
                cwd=td_path,
                env_extra=env_warm,
            )
            self.assertEqual(warm_res.returncode, 0, warm_res.stderr or warm_res.stdout)
            warm_counters = json.loads(warm_timings.read_text(encoding="utf-8"))["counters"]
            self.assertEqual(warm_counters.get("std_snapshot_hit"), 1)
            self.assertEqual(warm_counters.get("modules_checked"), 1)
            self.assertEqual(warm_counters.get("std_bodies_checked"), 0)

    def test_const_fn_generics_and_diagnostics_parity(self) -> None:
        ok_code = (
            "module main;\n"
            "import std::option;\n"
            "const fn make_len(x: usize): usize { return x + 2; }\n"
            "fn main(): i32 {\n"
            "    let arr: u8[make_len(2)] = [1, 2, 3, 4];\n"
            "    let opt: u8? = arr[0];\n"
            "    return (opt.unwrap_or(0) as i32) - 1;\n"
            "}\n"
        )
        bad_code = (
            "module main;\n"
            "import std::uuid::Uuid;\n"
            "fn main(): i32 {\n"
            "    let u = Uuid::nil(1);\n"
            "    return if u.is_nil() { 0 } else { 1 };\n"
            "}\n"
        )
        with tempfile.TemporaryDirectory(prefix="l5_3_parity_") as td:
            td_path = pathlib.Path(td)
            ok_src = td_path / "ok_generics.agni"
            ok_src.write_text(ok_code, encoding="utf-8")
            for mode, extra in (
                ("check", []),
                ("build", ["-o", str(td_path / f"ok_generics{EXE}")]),
            ):
                res = run_agni(
                    [
                        mode,
                        str(ok_src),
                        *extra,
                        "--cache-root",
                        str(td_path / f"cache_{mode}"),
                        "--no-incremental",
                        "--no-daemon",
                    ],
                    cwd=td_path,
                    env_extra={"AGNI_STD_SNAPSHOT": "off"},
                )
                self.assertEqual(res.returncode, 0, (mode, res.stderr, res.stdout))

            bad_src = td_path / "bad_call.agni"
            bad_src.write_text(bad_code, encoding="utf-8")
            outputs = {}
            for mode, extra in (
                ("check", []),
                ("build", ["-o", str(td_path / f"bad_call{EXE}")]),
            ):
                res = run_agni(
                    [
                        mode,
                        str(bad_src),
                        *extra,
                        "--cache-root",
                        str(td_path / f"cache_bad_{mode}"),
                        "--no-incremental",
                        "--no-daemon",
                    ],
                    cwd=td_path,
                    env_extra={"AGNI_STD_SNAPSHOT": "off"},
                )
                self.assertNotEqual(res.returncode, 0, f"{mode} unexpectedly passed")
                outputs[mode] = res.stderr + res.stdout
                self.assertIn("E0102", outputs[mode])
            self.assertEqual(outputs["check"], outputs["build"])

    def test_range_closure_and_interpolated_string_cli_parity(self) -> None:
        code = (
            "module main;\n"
            "import std::string::StringView;\n"
            "const TAG: StringView = \"sum\";\n"
            "fn run_work(xs: Slice<i32>): i32 {\n"
            "    var sum: i32 = 0;\n"
            "    for (i in 0..3) { sum = sum + i; }\n"
            "    let r = 0..=2;\n"
            "    let sub = xs[0..=1];\n"
            "    let f = fn(n: i32): i32 => n + sub[0] + r.end;\n"
            "    let msg: StringView = $\"{TAG}=ok\";\n"
            "    if (msg == \"bad\") { return -1; }\n"
            "    return f(sum);\n"
            "}\n"
            "fn main(): i32 {\n"
            "    let xs: i32[3] = [1, 2, 3];\n"
            "    return run_work(xs[0..3]) - 6;\n"
            "}\n"
        )
        with tempfile.TemporaryDirectory(prefix="l5_3_features_") as td:
            td_path = pathlib.Path(td)
            src = td_path / "features.agni"
            src.write_text(code, encoding="utf-8")
            for mode, extra in (
                ("check", []),
                ("build", ["-o", str(td_path / f"features{EXE}")]),
            ):
                res = run_agni(
                    [
                        mode,
                        str(src),
                        *extra,
                        "--cache-root",
                        str(td_path / f"cache_{mode}"),
                        "--no-incremental",
                        "--no-daemon",
                    ],
                    cwd=td_path,
                    env_extra={"AGNI_STD_SNAPSHOT": "off"},
                )
                self.assertEqual(res.returncode, 0, (mode, res.stderr, res.stdout))

    def test_decl_only_frontend_regression_guards(self) -> None:
        with tempfile.TemporaryDirectory(prefix="l5_3_cpp_regr_") as td:
            probe = stage_probe(pathlib.Path(td), CLI.parent, "agni-decl-only-std-probe")
            res = subprocess.run([str(probe)], capture_output=True, text=True, timeout=120)
            self.assertEqual(res.returncode, 0, (res.stdout, res.stderr))
            self.assertIn("L53_REGR_OK", res.stdout)


if __name__ == "__main__":
    unittest.main()
