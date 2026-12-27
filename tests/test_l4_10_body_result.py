"""L4.10 Part 1: BodyResult & deterministic parallel body-check harness tests.

The CMake-built body result probe checks the following behaviors.
  1. `plan_body_tasks` deterministic `(unit_index, is_synthesized, decl_index)` scheduling,
     hydration/poisoned/skipped filtering, and non-overlapping local symbol intervals.
  2. `BodyResult::alloc_symbol` budget enforcement without corrupting adjacent tasks.
  3. Byte-identical merged diagnostics, warnings, sequence numbers, canonical instance
     deduplication, closure/async_poll/body-check tables, L4.2 effects, and local loan
     summaries between `explicit_jobs = 1` and `explicit_jobs = 8` even under reverse/jittered
     worker timings.
  4. `Stop` containment per task and `AGNI_PARALLEL_BODIES=off` kill switch.
"""

from __future__ import annotations

import json
import os
import subprocess
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
BUILD_DIR = Path(os.environ.get("AGNI_BUILD_DIR") or REPO / "build-release").resolve()
EXE = ".exe" if os.name == "nt" else ""
CLI = BUILD_DIR / f"agni{EXE}"


def run_probe() -> str:
    probe_exe = os.environ.get("AGNI_FRONTEND_PROBE") or BUILD_DIR / f"agni-body-result-probe{EXE}"
    run_res = subprocess.run([str(probe_exe)], capture_output=True, text=True, timeout=60)
    if run_res.returncode != 0:
        raise AssertionError(
            f"body_result_probe failed ({run_res.returncode}):\nSTDOUT:\n{run_res.stdout}\nSTDERR:\n{run_res.stderr}"
        )
    return run_res.stdout


class L410BodyResultTests(unittest.TestCase):
    def test_body_result_parallel_determinism_symbol_budget_and_kill_switch(self) -> None:
        self.assertIn("ok l4_10_body_result", run_probe())

    def _run_agni(
        self,
        args: list[str | Path],
        *,
        env_overrides: dict[str, str] | None = None,
        expected: int | None = 0,
    ) -> subprocess.CompletedProcess[str]:
        env = os.environ.copy()
        env.pop("AGNI_PARALLEL_BODIES", None)
        if env_overrides:
            env.update(env_overrides)
        res = subprocess.run(
            [str(CLI), *(str(a) for a in args)],
            capture_output=True,
            text=True,
            env=env,
            timeout=120,
        )
        if expected is not None and res.returncode != expected:
            raise AssertionError(
                f"agni {' '.join(str(a) for a in args)} exited {res.returncode} "
                f"(expected {expected}):\nSTDOUT:\n{res.stdout}\nSTDERR:\n{res.stderr}"
            )
        return res

    def test_end_to_end_parallel_vs_serial_parity(self) -> None:
        with tempfile.TemporaryDirectory(prefix="l4_10_e2e-") as tmp:
            root = Path(tmp)
            proj = root / "proj"
            proj.mkdir(parents=True)
            (proj / "shared.agni").write_text(
                "module shared;\n"
                "pub struct Err { pub code: i32; }\n"
                "pub struct Box<T: Copy>: Copy { pub v: T; }\n"
                "pub enum Mode: Copy { idle, scaled { pub factor: i32 } }\n"
                "pub fn wrap<T: Copy>(x: T): Box<T> { return Box<T> { v: x }; }\n"
                "pub fn check_pos(x: i32): i32 fails Err {\n"
                "    if (x < 0) { return err(Err { code: 1 }); }\n"
                "    return ok(x + 3);\n"
                "}\n"
                "pub fn score_mode(m: Mode): i32 {\n"
                "    return match m {\n"
                "        .idle => 1,\n"
                "        .scaled { factor } => factor + 2,\n"
                "    };\n"
                "}\n",
                encoding="utf-8",
            )
            (proj / "mod_a.agni").write_text(
                "module mod_a;\n"
                "import shared;\n"
                "pub fn a1(x: i32): i32 {\n"
                "    let b = shared::wrap<i32>(x);\n"
                "    let pair = (b.v, x + 4);\n"
                "    let r = match shared::check_pos(pair.0) { ok(v) => v, err(_) => 0, };\n"
                "    return r + pair.1 + shared::score_mode(shared::Mode::scaled { factor: x });\n"
                "}\n"
                "pub fn a2(x: i32): i32 {\n"
                "    let f = fn(z: i32): i32 => z + x;\n"
                "    return f(7) + shared::score_mode(shared::Mode::idle);\n"
                "}\n",
                encoding="utf-8",
            )
            (proj / "mod_b.agni").write_text(
                "module mod_b;\n"
                "import shared;\n"
                "import mod_a;\n"
                "pub fn b1(x: i32): i32 { return mod_a::a1(x) + mod_a::a2(x); }\n"
                "pub fn b2(x: i32): i32 {\n"
                "    let m = if (x % 2 == 0) { shared::Mode::idle } else { shared::Mode::scaled { factor: x } };\n"
                "    return shared::score_mode(m) + shared::wrap<i32>(x).v;\n"
                "}\n",
                encoding="utf-8",
            )
            main_source = proj / "main.agni"
            main_source.write_text(
                "module app;\n"
                "import mod_a;\n"
                "import mod_b;\n"
                "fn main(): i32 {\n"
                "    let v = (mod_b::b1(5) + mod_b::b2(6) + mod_a::a1(3)) % 97;\n"
                "    return v;\n"
                "}\n",
                encoding="utf-8",
            )

            t_off = root / "t_off.json"
            res_off = self._run_agni(
                ["check", main_source, "--format", "json", "--timings", t_off, "-j", "4"],
                env_overrides={"AGNI_PARALLEL_BODIES": "off"},
            )
            c_off = json.loads(t_off.read_text(encoding="utf-8"))["counters"]
            self.assertEqual(c_off["parallel_body_workers"], 1, c_off)
            self.assertEqual(c_off["parallel_body_tasks"], 0, c_off)

            t_j4 = root / "t_j4.json"
            res_j4 = self._run_agni(
                ["check", main_source, "--format", "json", "--timings", t_j4, "-j", "4"],
                env_overrides={"AGNI_INTERNAL_CHECK_CACHE": "off"},
            )
            c_j4 = json.loads(t_j4.read_text(encoding="utf-8"))["counters"]
            self.assertGreaterEqual(c_j4["parallel_body_workers"], 2, c_j4)
            self.assertGreater(c_j4["parallel_body_tasks"], 0, c_j4)

            t_j8 = root / "t_j8.json"
            res_j8 = self._run_agni(
                ["check", main_source, "--format", "json", "--timings", t_j8, "-j", "8"],
                env_overrides={"AGNI_INTERNAL_CHECK_CACHE": "off"},
            )
            c_j8 = json.loads(t_j8.read_text(encoding="utf-8"))["counters"]
            self.assertGreaterEqual(c_j8["parallel_body_workers"], 2, c_j8)
            self.assertEqual(c_j4["parallel_body_tasks"], c_j8["parallel_body_tasks"])
            self.assertEqual(res_off.stdout, res_j4.stdout)
            self.assertEqual(res_off.stdout, res_j8.stdout)

            ir_off = root / "out_off.ll"
            ir_j1 = root / "out_j1.ll"
            ir_j4 = root / "out_j4.ll"
            ir_j8 = root / "out_j8.ll"
            self._run_agni(
                ["build", main_source, "--emit-llvm", "-o", ir_off, "-j", "4"],
                env_overrides={"AGNI_PARALLEL_BODIES": "off"},
            )
            self._run_agni(["build", main_source, "--emit-llvm", "-o", ir_j1, "-j", "1"])
            self._run_agni(["build", main_source, "--emit-llvm", "-o", ir_j4, "-j", "4"])
            self._run_agni(["build", main_source, "--emit-llvm", "-o", ir_j8, "-j", "8"])
            base_ir = ir_off.read_bytes()
            self.assertEqual(base_ir, ir_j1.read_bytes())
            self.assertEqual(base_ir, ir_j4.read_bytes())
            self.assertEqual(base_ir, ir_j8.read_bytes())

            exe_off = root / f"app_off{EXE}"
            exe_j8 = root / f"app_j8{EXE}"
            self._run_agni(
                ["build", main_source, "-o", exe_off, "-j", "4"],
                env_overrides={"AGNI_PARALLEL_BODIES": "off"},
            )
            self._run_agni(["build", main_source, "-o", exe_j8, "-j", "8"])
            run_off = subprocess.run([str(exe_off)], capture_output=True, text=True, timeout=30)
            run_j8 = subprocess.run([str(exe_j8)], capture_output=True, text=True, timeout=30)
            self.assertEqual(run_off.returncode, run_j8.returncode)
            self.assertEqual(run_off.stdout, run_j8.stdout)
            self.assertNotEqual(run_j8.returncode, 0)

    def test_parallel_error_diagnostic_ordering_parity(self) -> None:
        with tempfile.TemporaryDirectory(prefix="l4_10_errs-") as tmp:
            root = Path(tmp)
            proj = root / "err_proj"
            proj.mkdir(parents=True)
            (proj / "u1.agni").write_text(
                "module u1;\n"
                "pub fn u1_a(): i32 { return \"bad_a\"; }\n"
                "pub fn u1_b(): i32 { let unused_1 = 10; return 1; }\n"
                "pub fn u1_c(): i32 { return \"bad_c\"; }\n",
                encoding="utf-8",
            )
            (proj / "u2.agni").write_text(
                "module u2;\n"
                "import u1;\n"
                "pub fn u2_a(): i32 { return \"bad_u2_a\"; }\n"
                "pub fn u2_b(): i32 { return u1::u1_b() + true; }\n",
                encoding="utf-8",
            )
            main_source = proj / "main.agni"
            main_source.write_text(
                "module app;\n"
                "import u1;\n"
                "import u2;\n"
                "fn helper(): i32 { return \"bad_helper\"; }\n"
                "fn main(): i32 { return helper() + u1::u1_a() + u2::u2_a(); }\n",
                encoding="utf-8",
            )

            serial_out = self._run_agni(
                ["check", main_source, "--format", "json", "-j", "4"],
                env_overrides={"AGNI_PARALLEL_BODIES": "off"},
                expected=1,
            ).stdout
            j1_out = self._run_agni(
                ["check", main_source, "--format", "json", "-j", "1"],
                expected=1,
            ).stdout
            self.assertEqual(serial_out, j1_out)

            parsed = json.loads(serial_out)
            self.assertGreaterEqual(len(parsed["diagnostics"]), 4, parsed)

            for jobs in ("4", "8"):
                par_out = self._run_agni(
                    ["check", main_source, "--format", "json", "-j", jobs],
                    expected=1,
                ).stdout
                self.assertEqual(serial_out, par_out)


if __name__ == "__main__":
    unittest.main()
