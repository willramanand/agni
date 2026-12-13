"""L5.3 declaration-only std loading tests (Part 1: frontend/loader parity & snapshot behavior)."""

import json
import os
import pathlib
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parent.parent
STDLIB_ROOT = ROOT / "stdlib"
DOC_PATH = ROOT / "docs" / "architecture" / "decl-only-std-loading.md"
EXE = ".exe" if os.name == "nt" else ""


def find_clynxc() -> pathlib.Path:
    for cand in (
        ROOT / "build-release" / f"clynxc{EXE}",
        ROOT / "build-debug" / f"clynxc{EXE}",
        ROOT / "build" / f"clynxc{EXE}",
    ):
        if cand.is_file():
            return cand
    raise RuntimeError("clynxc binary not found")


CLYNXC = find_clynxc()


def run_clynxc(args, cwd, env_extra=None):
    env = os.environ.copy()
    env.pop("CLYNX_STD_CACHE", None)
    env["CLYNX_DAEMON"] = "0"
    env["CRUX_DAEMON"] = "0"
    if env_extra:
        env.update(env_extra)
    return subprocess.run(
        [str(CLYNXC), *args],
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
            "    let u = Uuid.nil();\n"
            "    if (u.is_nil()) { return 0; }\n"
            "    return 1;\n"
            "}\n"
        )
        with tempfile.TemporaryDirectory(prefix="l5_3_uuid_") as td:
            td_path = pathlib.Path(td)
            src = td_path / "uuid_app.cx"
            src.write_text(code, encoding="utf-8")

            check_timings = td_path / "check_cold.json"
            check_res = run_clynxc(
                [
                    "check",
                    str(src),
                    "--std-root",
                    str(STDLIB_ROOT),
                    "--cache-root",
                    str(td_path / "cache_cold"),
                    "--no-incremental",
                    "--no-daemon",
                    "--timings",
                    str(check_timings),
                ],
                cwd=td_path,
                env_extra={"CLYNX_STD_SNAPSHOT": "off"},
            )
            self.assertEqual(check_res.returncode, 0, check_res.stderr or check_res.stdout)
            check_data = json.loads(check_timings.read_text(encoding="utf-8"))
            self.assertEqual(check_data["counters"]["modules_checked"], 25)

            build_timings = td_path / "build_cold.json"
            exe_path = td_path / f"uuid_app{EXE}"
            build_res = run_clynxc(
                [
                    "build",
                    str(src),
                    "-o",
                    str(exe_path),
                    "--std-root",
                    str(STDLIB_ROOT),
                    "--cache-root",
                    str(td_path / "cache_cold"),
                    "--no-incremental",
                    "--no-daemon",
                    "--timings",
                    str(build_timings),
                ],
                cwd=td_path,
                env_extra={"CLYNX_STD_SNAPSHOT": "off"},
            )
            self.assertEqual(build_res.returncode, 0, build_res.stderr or build_res.stdout)
            build_data = json.loads(build_timings.read_text(encoding="utf-8"))
            self.assertEqual(build_data["counters"]["modules_checked"], 25)

            # Warm std snapshot still hydrates cleanly after cold build (using shipped stdlib).
            warm_cache = td_path / "cache_warm"
            env_warm = {
                "CLYNX_STD_CACHE": str(warm_cache),
                "CLYNX_STD_SNAPSHOT": "on",
                "CRUX_INTERNAL_STD_SNAPSHOT_STRICT": "1",
            }
            seed_res = run_clynxc(
                [
                    "check",
                    str(src),
                    "--cache-root",
                    str(td_path / "cache_seed"),
                    "--no-daemon",
                ],
                cwd=td_path,
                env_extra=env_warm,
            )
            self.assertEqual(seed_res.returncode, 0, seed_res.stderr or seed_res.stdout)

            warm_timings = td_path / "check_warm.json"
            warm_res = run_clynxc(
                [
                    "check",
                    str(src),
                    "--cache-root",
                    str(td_path / "cache_warm_check"),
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
            "    let u = Uuid.nil(1);\n"
            "    return if u.is_nil() { 0 } else { 1 };\n"
            "}\n"
        )
        with tempfile.TemporaryDirectory(prefix="l5_3_parity_") as td:
            td_path = pathlib.Path(td)
            ok_src = td_path / "ok_generics.cx"
            ok_src.write_text(ok_code, encoding="utf-8")
            for mode, extra in (
                ("check", []),
                ("build", ["-o", str(td_path / f"ok_generics{EXE}")]),
            ):
                res = run_clynxc(
                    [
                        mode,
                        str(ok_src),
                        *extra,
                        "--std-root",
                        str(STDLIB_ROOT),
                        "--cache-root",
                        str(td_path / f"cache_{mode}"),
                        "--no-incremental",
                        "--no-daemon",
                    ],
                    cwd=td_path,
                    env_extra={"CLYNX_STD_SNAPSHOT": "off"},
                )
                self.assertEqual(res.returncode, 0, (mode, res.stderr, res.stdout))

            bad_src = td_path / "bad_call.cx"
            bad_src.write_text(bad_code, encoding="utf-8")
            outputs = {}
            for mode, extra in (
                ("check", []),
                ("build", ["-o", str(td_path / f"bad_call{EXE}")]),
            ):
                res = run_clynxc(
                    [
                        mode,
                        str(bad_src),
                        *extra,
                        "--std-root",
                        str(STDLIB_ROOT),
                        "--cache-root",
                        str(td_path / f"cache_bad_{mode}"),
                        "--no-incremental",
                        "--no-daemon",
                    ],
                    cwd=td_path,
                    env_extra={"CLYNX_STD_SNAPSHOT": "off"},
                )
                self.assertNotEqual(res.returncode, 0, f"{mode} unexpectedly passed")
                outputs[mode] = res.stderr + res.stdout
                self.assertIn("E0102", outputs[mode])
            self.assertEqual(outputs["check"], outputs["build"])


if __name__ == "__main__":
    unittest.main()
