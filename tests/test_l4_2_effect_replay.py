"""L4.2 tests: body effect capture, replay, SummaryStale tamper fallback, and Vortex-scale savings.

Usage:
  python -I tests/test_l4_2_effect_replay.py [<agni>] [<agnic>] [<work_dir>]
"""

import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time
import unittest

HERE = Path(__file__).resolve().parent
REPO = HERE.parent
EXE = ".exe" if os.name == "nt" else ""


def find_bin(name: str, explicit: str | None = None) -> Path:
    if explicit:
        return Path(explicit).resolve()
    for cand in (
        REPO / "build-release" / f"{name}{EXE}",
        REPO / "build" / f"{name}{EXE}",
        REPO / "build" / "Release" / f"{name}{EXE}",
    ):
        if cand.is_file():
            return cand
    raise RuntimeError(f"{name} binary not found")


AGNI_EXE = find_bin("agni", sys.argv.pop(1) if len(sys.argv) > 1 and not sys.argv[1].startswith("-") else None)
AGNIC_EXE = find_bin("agnic", sys.argv.pop(1) if len(sys.argv) > 1 and not sys.argv[1].startswith("-") else None)
WORK_ROOT = Path(sys.argv.pop(1)).resolve() if len(sys.argv) > 1 and not sys.argv[1].startswith("-") else None


def run_cmd(exe: Path, *args, cwd=None, env=None, expected=0, timeout=240):
    merged = dict(os.environ)
    merged["AGNI_DAEMON"] = "off"
    merged["AGNI_STD_CACHE"] = "off"
    merged["AGNI_COLOR"] = "never"
    if env:
        merged.update(env)
    proc = subprocess.run(
        [str(exe), *(str(a) for a in args)],
        cwd=str(cwd) if cwd else None,
        env=merged,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=timeout,
    )
    if expected is not None and proc.returncode != expected:
        raise AssertionError(
            f"{exe.name} {' '.join(str(a) for a in args)} exited {proc.returncode} "
            f"(expected {expected})\nSTDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}"
        )
    return proc


def write_module_tree(root: Path, files: dict[str, str]) -> Path:
    root.mkdir(parents=True, exist_ok=True)
    for rel, content in files.items():
        path = root / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(content, encoding="utf-8")
    return root / "main.agni"


def find_summary_file(cache_dir: Path) -> Path:
    matches = [p for p in cache_dir.rglob("summaries") if p.is_file()]
    if len(matches) != 1:
        raise AssertionError(f"expected 1 summaries cache file under {cache_dir}, found {matches}")
    return matches[0]


def make_synthetic_vortex_tree(root: Path, leaf_count: int = 1500, main_offset: int = 1) -> Path:
    files: dict[str, str] = {
        "shared.agni": (
            "module shared;\n"
            "pub struct Err { pub code: i32; }\n"
            "pub struct Box<T: Copy> impl Copy { pub v: T; }\n"
            "pub fn wrap<T: Copy>(x: T): Box<T> { return Box<T> { v: x }; }\n"
            "pub fn check_pos(x: i32): i32 fails Err {\n"
            "    if (x < 0) { return err(Err { code: 1 }); }\n"
            "    return ok(x + 1);\n"
            "}\n"
        )
    }
    group_size = 50
    group_count = (leaf_count + group_size - 1) // group_size
    for i in range(leaf_count):
        files[f"m{i:04d}.agni"] = (
            f"module m{i:04d};\n"
            "import shared;\n"
            f"pub fn step_{i:04d}(x: i32): i32 {{\n"
            "    let b = shared::wrap<i32>(x);\n"
            "    let pair = (b.v, x + 2);\n"
            "    let r = match shared::check_pos(pair.0) { ok(v) => v, err(_) => 0, };\n"
            f"    return r + pair.1 + ({i % 7});\n"
            "}\n"
        )
    for g in range(group_count):
        start = g * group_size
        end = min(leaf_count, start + group_size)
        imports = "".join(f"import m{i:04d};\n" for i in range(start, end))
        calls = " + ".join(f"m{i:04d}::step_{i:04d}(x)" for i in range(start, end))
        files[f"g{g:02d}.agni"] = (
            f"module g{g:02d};\n"
            + imports
            + f"pub fn sum_{g:02d}(x: i32): i32 {{ return {calls}; }}\n"
        )
    root_imports = "".join(f"import g{g:02d};\n" for g in range(group_count))
    root_calls = " + ".join(f"g{g:02d}::sum_{g:02d}(1)" for g in range(group_count))
    files["main.agni"] = (
        "module app;\n"
        + root_imports
        + f"fn main(): i32 {{ return ({root_calls}) % 97 + {main_offset}; }}\n"
    )
    return write_module_tree(root, files)


class L42EffectReplayTests(unittest.TestCase):
    def setUp(self):
        if WORK_ROOT is not None:
            case_dir = WORK_ROOT / self._testMethodName
            shutil.rmtree(case_dir, ignore_errors=True)
            case_dir.mkdir(parents=True, exist_ok=True)
            self.root = case_dir
        else:
            tmp = tempfile.TemporaryDirectory(prefix="l4_2-")
            self.addCleanup(tmp.cleanup)
            self.root = Path(tmp.name)

    def _classic_files(self, main_extra: int) -> dict[str, str]:
        return {
            "shared.agni": (
                "module shared;\n"
                "import std::task::Cx;\n"
                "import std::task::Operation;\n"
                "import std::task::Poll;\n"
                "pub struct Err { pub code: i32; }\n"
                "pub interface Score { fn score(self: &Self): i32; }\n"
                "pub struct Box<T> impl Score { pub v: T; }\n"
                "pub fn Box.score(self: &Self): i32 { return 7; }\n"
                "pub enum Choice<T> { one { pub v: T }, empty }\n"
                "pub struct ReadyOp<T: Copy> impl Operation { pub val: T; }\n"
                "type ReadyOp.Output = T;\n"
                "pub fn ReadyOp.poll(self: &mut Self, _cx: &mut Cx): Poll<T> {\n"
                "    return Poll<T>.ready { value: self.val };\n"
                "}\n"
                "pub async fn async_add<T>(a: i32, b: i32, _tag: T): i32 {\n"
                "    return a + b;\n"
                "}\n"
                "pub fn make_box<T>(x: T): Box<T> { return Box<T> { v: move x }; }\n"
                "pub fn checked_inc(x: i32): i32 fails Err {\n"
                "    if (x < 0) { return err(Err { code: 1 }); }\n"
                "    return ok(x + 1);\n"
                "}\n"
            ),
            "effects.agni": (
                "module effects;\n"
                "import shared;\n"
                "import std::collection::ArrayList;\n"
                "import std::task;\n"
                "fn read_dyn(s: &shared::Score): i32 { return s.score(); }\n"
                "pub fn exercise_all(x: i32): i32 {\n"
                "    let b = shared::make_box<(i32, bool)>((x, true));\n"
                "    let choice = shared::Choice<i32>.one { v: b.v.0 };\n"
                "    var cscore = 0;\n"
                "    match move choice {\n"
                "        .one { v } => { cscore = v; },\n"
                "        .empty => { cscore = 0; },\n"
                "    }\n"
                "    let boxed_i32 = shared::Box<i32> { v: x };\n"
                "    let d = read_dyn(&boxed_i32);\n"
                "    let r = match shared::checked_inc(cscore) { ok(v) => v, err(_) => 0, };\n"
                "    var list = ArrayList<i32>.new();\n"
                "    list.push(x);\n"
                "    list[0] = list[0] + 3;\n"
                "    let ar = task::block_on(shared::async_add<i32>(d, list[0], 0));\n"
                "    let op = shared::ReadyOp<i32> { val: 5 };\n"
                "    let opr = task::block_on(move op);\n"
                "    return r + ar + opr;\n"
                "}\n"
            ),
            "closure_mod.agni": (
                "module closure_mod;\n"
                "pub fn with_closure(x: i32): i32 {\n"
                "    let k = 4;\n"
                "    let f = fn(y: i32): i32 { return y + k; };\n"
                "    return f(x);\n"
                "}\n"
            ),
            "main.agni": (
                "module app;\n"
                "import effects;\n"
                "import closure_mod;\n"
                "fn main(): i32 {\n"
                f"    return effects::exercise_all(10) + closure_mod::with_closure(1) + {main_extra};\n"
                "}\n"
            ),
        }

    def test_classic_all_replayable_effects_and_verify_incremental(self):
        proj = self.root / "classic"
        clean_proj = self.root / "classic_clean"
        cache_dir = self.root / "cache"
        exe = self.root / f"classic_bin{EXE}"
        clean_exe = self.root / f"classic_clean_bin{EXE}"

        main_src = write_module_tree(proj, self._classic_files(1))
        clean_src = write_module_tree(clean_proj, self._classic_files(1))

        t1 = self.root / "t1.json"
        r1 = run_cmd(
            AGNIC_EXE, "build", main_src, "--verify-incremental", "--cache-root", cache_dir,
            "-o", exe, "--timings", t1, "--format", "json",
        )
        self.assertIn("matches a clean build", r1.stderr)
        out1 = run_cmd(exe, expected=None)

        run_cmd(AGNIC_EXE, "build", clean_src, "-o", clean_exe, "--format", "json")
        clean_out1 = run_cmd(clean_exe, expected=None)
        self.assertEqual(out1.returncode, clean_out1.returncode)
        self.assertEqual(out1.stdout, clean_out1.stdout)

        summary_file = find_summary_file(cache_dir)
        summary_bytes = summary_file.read_bytes()
        self.assertTrue(
            summary_bytes.startswith((b"crux-summary-4\nmac ", b"crux-summary-5\nmac ")),
            summary_bytes[:80],
        )
        self.assertIn(b"\nfx ", summary_bytes)

        # Warm edit 1: edit main.agni only -> shared & effects replay their fx and summarize!
        (proj / "main.agni").write_text(self._classic_files(2)["main.agni"], encoding="utf-8")
        (clean_proj / "main.agni").write_text(self._classic_files(2)["main.agni"], encoding="utf-8")
        t2 = self.root / "t2.json"
        r2 = run_cmd(
            AGNIC_EXE, "build", main_src, "--verify-incremental", "--cache-root", cache_dir,
            "-o", exe, "--timings", t2, "--format", "json",
        )
        self.assertIn("matches a clean build", r2.stderr)
        c2 = json.loads(t2.read_text(encoding="utf-8"))["counters"]
        self.assertGreaterEqual(c2["units_summarized"], 2, c2)
        out2 = run_cmd(exe, expected=None)
        run_cmd(AGNIC_EXE, "build", clean_src, "-o", clean_exe, "--format", "json")
        clean_out2 = run_cmd(clean_exe, expected=None)
        self.assertEqual(out2.returncode, clean_out2.returncode)

        # Warm edit 2: verifies carried-forward `recorded` effects survive Build 2 -> Build 3.
        (proj / "main.agni").write_text(self._classic_files(3)["main.agni"], encoding="utf-8")
        (clean_proj / "main.agni").write_text(self._classic_files(3)["main.agni"], encoding="utf-8")
        t3 = self.root / "t3.json"
        r3 = run_cmd(
            AGNIC_EXE, "build", main_src, "--verify-incremental", "--cache-root", cache_dir,
            "-o", exe, "--timings", t3, "--format", "json",
        )
        self.assertIn("matches a clean build", r3.stderr)
        c3 = json.loads(t3.read_text(encoding="utf-8"))["counters"]
        self.assertGreaterEqual(c3["units_summarized"], 2, c3)
        out3 = run_cmd(exe, expected=None)
        run_cmd(AGNIC_EXE, "build", clean_src, "-o", clean_exe, "--format", "json")
        clean_out3 = run_cmd(clean_exe, expected=None)
        self.assertEqual(out3.returncode, clean_out3.returncode)

    def test_tampered_fx_triggers_summary_stale_fallback(self):
        proj = self.root / "tamper"
        cache_dir = self.root / "cache"
        exe = self.root / f"tamper_bin{EXE}"
        main_src = write_module_tree(proj, self._classic_files(10))

        t1 = self.root / "t1.json"
        run_cmd(
            AGNIC_EXE, "build", main_src, "--cache-root", cache_dir,
            "-o", exe, "--timings", t1, "--format", "json",
        )
        summary_file = find_summary_file(cache_dir)
        orig = summary_file.read_bytes()
        fx_pos = orig.find(b"\nfx ")
        self.assertNotEqual(fx_pos, -1, orig[:200])

        # Corrupt one byte in the first `fx ` line and also edit main.agni so it builds.
        corrupt = bytearray(orig)
        corrupt[fx_pos + 4] = ord("X") if corrupt[fx_pos + 4] != ord("X") else ord("Y")
        summary_file.write_bytes(bytes(corrupt))
        (proj / "main.agni").write_text(self._classic_files(11)["main.agni"], encoding="utf-8")

        t2 = self.root / "t2.json"
        run_cmd(
            AGNIC_EXE, "build", main_src, "--cache-root", cache_dir,
            "-o", exe, "--timings", t2, "--format", "json",
        )
        c2 = json.loads(t2.read_text(encoding="utf-8"))["counters"]
        self.assertEqual(c2["units_summarized"], 0, c2)
        warm_out = run_cmd(exe, expected=None)

        clean_exe = self.root / f"tamper_clean{EXE}"
        run_cmd(AGNIC_EXE, "build", main_src, "-o", clean_exe, "--format", "json")
        clean_out = run_cmd(clean_exe, expected=None)
        self.assertEqual(warm_out.returncode, clean_out.returncode)
        self.assertEqual(warm_out.stdout, clean_out.stdout)

        # Follow-up warm edit uses the regenerated summary file cleanly.
        (proj / "main.agni").write_text(self._classic_files(12)["main.agni"], encoding="utf-8")
        t3 = self.root / "t3.json"
        run_cmd(
            AGNIC_EXE, "build", main_src, "--cache-root", cache_dir,
            "-o", exe, "--timings", t3, "--format", "json",
        )
        c3 = json.loads(t3.read_text(encoding="utf-8"))["counters"]
        self.assertGreaterEqual(c3["units_summarized"], 2, c3)

    def test_error_diagnostics_parity_with_summarized_effects(self):
        proj = self.root / "diag"
        clean_proj = self.root / "diag_clean"
        cache_dir = self.root / "cache"
        exe = self.root / f"diag_bin{EXE}"
        main_src = write_module_tree(proj, self._classic_files(1))
        run_cmd(AGNIC_EXE, "build", main_src, "--cache-root", cache_dir, "-o", exe, "--format", "json")

        bad_main = (
            "module app;\n"
            "import effects;\n"
            "fn main(): i32 { return effects::exercise_all(\"wrong\"); }\n"
        )
        (proj / "main.agni").write_text(bad_main, encoding="utf-8")
        clean_src = write_module_tree(clean_proj, {**self._classic_files(1), "main.agni": bad_main})

        warm_err = run_cmd(
            AGNIC_EXE, "build", main_src, "--cache-root", cache_dir,
            "-o", exe, "--format", "json", expected=1,
        )
        clean_err = run_cmd(
            AGNIC_EXE, "build", clean_src, "-o", self.root / f"diag_clean_bin{EXE}",
            "--format", "json", expected=1,
        )
        warm_codes = [d["code"] for d in json.loads(warm_err.stdout)["diagnostics"]]
        clean_codes = [d["code"] for d in json.loads(clean_err.stdout)["diagnostics"]]
        self.assertEqual(warm_codes, clean_codes)
        self.assertTrue(len(warm_codes) > 0)

    def test_synthetic_vortex_private_edit(self):
        proj = self.root / "vortex"
        clean_proj = self.root / "vortex_clean"
        cache_dir = self.root / "vortex_cache"
        exe = self.root / f"vortex_bin{EXE}"
        clean_exe = self.root / f"vortex_clean_bin{EXE}"

        main_src = make_synthetic_vortex_tree(proj, leaf_count=1500, main_offset=1)
        clean_src = make_synthetic_vortex_tree(clean_proj, leaf_count=1500, main_offset=2)

        t_cold = self.root / "t_cold.json"
        run_cmd(
            AGNIC_EXE, "build", main_src, "--cache-root", cache_dir,
            "-o", exe, "--timings", t_cold, "--format", "json", timeout=300,
        )
        c_cold = json.loads(t_cold.read_text(encoding="utf-8"))["counters"]

        # Private edit to root main.agni only.
        lines = (proj / "main.agni").read_text(encoding="utf-8").replace("+ 1;", "+ 2;")
        (proj / "main.agni").write_text(lines, encoding="utf-8")

        t_warm = self.root / "t_warm.json"
        run_cmd(
            AGNIC_EXE, "build", main_src, "--cache-root", cache_dir,
            "-o", exe, "--timings", t_warm, "--format", "json", timeout=300,
        )
        c_warm = json.loads(t_warm.read_text(encoding="utf-8"))["counters"]
        borrow_cold = c_cold["borrow_work"]
        borrow_warm = c_warm["borrow_work"]
        ratio = (borrow_warm / borrow_cold) if borrow_cold > 0 else 1.0
        print(
            f"[VORTEX_METRICS] units_summarized={c_warm['units_summarized']} "
            f"borrow_cold={borrow_cold} borrow_warm={borrow_warm} ratio={ratio:.4f}",
            flush=True,
        )
        self.assertGreaterEqual(c_warm["units_summarized"], 1400, c_warm)
        self.assertGreater(borrow_cold, 0, c_cold)
        self.assertLessEqual(borrow_warm, borrow_cold * 0.30, (c_cold, c_warm))

        warm_run = run_cmd(exe, expected=None)
        run_cmd(AGNIC_EXE, "build", clean_src, "-o", clean_exe, "--format", "json", timeout=300)
        clean_run = run_cmd(clean_exe, expected=None)
        self.assertEqual(warm_run.returncode, clean_run.returncode)
        self.assertEqual(warm_run.stdout, clean_run.stdout)

    def test_std_cache_effect_replay(self):
        std_cache = self.root / "std_cache"
        p1 = self.root / "p1"
        p2 = self.root / "p2"
        m1 = write_module_tree(
            p1,
            {
                "main.agni": (
                    "module app1;\n"
                    "import std::collection::ArrayList;\n"
                    "import std::io::stdio;\n"
                    "fn main(): i32 {\n"
                    "    var xs = ArrayList<i32>.new();\n"
                    "    xs.push(19);\n"
                    "    return xs[0];\n"
                    "}\n"
                )
            },
        )
        m2 = write_module_tree(
            p2,
            {
                "main.agni": (
                    "module app2;\n"
                    "import std::collection::ArrayList;\n"
                    "import std::io::stdio;\n"
                    "fn main(): i32 {\n"
                    "    var xs = ArrayList<u64>.new();\n"
                    "    xs.push(23);\n"
                    "    return xs[0] as i32;\n"
                    "}\n"
                )
            },
        )
        exe1 = self.root / f"p1_bin{EXE}"
        exe2 = self.root / f"p2_bin{EXE}"
        t1 = self.root / "std_t1.json"
        t2 = self.root / "std_t2.json"
        env = {"AGNI_STD_CACHE": str(std_cache)}

        run_cmd(
            AGNIC_EXE, "build", m1, "--cache-root", self.root / "c1",
            "-o", exe1, "--timings", t1, "--format", "json", env=env,
        )
        self.assertEqual(run_cmd(exe1, expected=None).returncode, 19)

        sum_files = list((std_cache / "summary").glob("*.sum"))
        self.assertTrue(sum_files, "expected std_cache summary files")
        self.assertTrue(
            any(b"\nfx " in p.read_bytes() for p in sum_files),
            "expected fx lines in std_cache summary files",
        )
        # Second build disables std snapshot so stdlib populates via summary/*.sum effect replay.
        env_sum = {**env, "AGNI_STD_SNAPSHOT": "0"}
        run_cmd(
            AGNIC_EXE, "build", m2, "--cache-root", self.root / "c2",
            "-o", exe2, "--timings", t2, "--format", "json", env=env_sum,
        )
        c2 = json.loads(t2.read_text(encoding="utf-8"))["counters"]
        self.assertGreater(c2["units_summarized"], 0, c2)
        self.assertEqual(run_cmd(exe2, expected=None).returncode, 23)

        # Clean build parity without AGNI_STD_CACHE.
        clean_exe = self.root / "clean.exe"
        clean_env = os.environ.copy()
        clean_env.pop("AGNI_STD_CACHE", None)
        run_cmd(
            AGNIC_EXE, "build", m2, "--cache-root", self.root / "c_clean",
            "-o", clean_exe, env=clean_env,
        )
        self.assertEqual(run_cmd(clean_exe, expected=None).returncode, 23)

    def test_randomized_incremental_edit_sequence(self):
        import random

        rng = random.Random(20261212)
        proj = self.root / "fuzz_seq"
        cache_dir = self.root / "fuzz_cache"
        exe = self.root / f"fuzz{EXE}"
        clean_exe = self.root / f"fuzz_clean{EXE}"

        files = {
            "base.agni": (
                "module base;\n"
                "pub struct Err { pub code: i32; }\n"
                "pub struct Holder<T: Copy> impl Copy { pub v: T; }\n"
                "pub fn hold<T: Copy>(x: T): Holder<T> { return Holder<T> { v: x }; }\n"
                "pub fn ok_add(a: i32, b: i32): i32 fails Err {\n"
                "    if (a < 0) { return err(Err { code: 1 }); }\n"
                "    return ok(a + b);\n"
                "}\n"
            ),
            "mid_a.agni": (
                "module mid_a;\n"
                "import base;\n"
                "pub fn calc_a(x: i32): i32 {\n"
                "    let h = base::hold<i32>(x);\n"
                "    let p = (h.v, x + 3);\n"
                "    return match base::ok_add(p.0, p.1) { ok(v) => v, err(_) => 0, };\n"
                "}\n"
            ),
            "mid_b.agni": (
                "module mid_b;\n"
                "import base;\n"
                "pub fn calc_b(x: i32): i32 {\n"
                "    let h = base::hold<(i32, i32)>((x, x + 1));\n"
                "    return h.v.0 + h.v.1;\n"
                "}\n"
            ),
            "main.agni": (
                "module app;\n"
                "import mid_a;\n"
                "import mid_b;\n"
                "fn main(): i32 { return (mid_a::calc_a(5) + mid_b::calc_b(4)) % 120; }\n"
            ),
        }
        main_src = write_module_tree(proj, files)
        run_cmd(AGNIC_EXE, "build", main_src, "--cache-root", cache_dir, "-o", exe, "--format", "json")

        for step in range(8):
            target = rng.choice(["main", "mid_a", "mid_b"])
            k = rng.randint(1, 20)
            if target == "main":
                files["main.agni"] = (
                    "module app;\nimport mid_a;\nimport mid_b;\n"
                    f"fn main(): i32 {{ return (mid_a::calc_a({k}) + mid_b::calc_b({k + 1})) % 120; }}\n"
                )
            elif target == "mid_a":
                files["mid_a.agni"] = (
                    "module mid_a;\nimport base;\n"
                    f"pub fn calc_a(x: i32): i32 {{\n"
                    f"    let h = base::hold<i32>(x + {k});\n"
                    "    let p = (h.v, x + 3);\n"
                    "    return match base::ok_add(p.0, p.1) { ok(v) => v, err(_) => 0, };\n"
                    "}\n"
                )
            else:
                files["mid_b.agni"] = (
                    "module mid_b;\nimport base;\n"
                    f"pub fn calc_b(x: i32): i32 {{\n"
                    f"    let h = base::hold<(i32, i32)>((x, x + {k}));\n"
                    "    return h.v.0 + h.v.1;\n"
                    "}\n"
                )
            write_module_tree(proj, files)
            res = run_cmd(
                AGNIC_EXE, "build", main_src, "--verify-incremental",
                "--cache-root", cache_dir, "-o", exe, "--format", "json",
            )
            self.assertIn("matches a clean build", res.stderr, f"step {step} ({target})")
            warm_out = run_cmd(exe, expected=None)

            clean_dir = self.root / f"fuzz_clean_{step}"
            clean_src = write_module_tree(clean_dir, files)
            run_cmd(AGNIC_EXE, "build", clean_src, "-o", clean_exe, "--format", "json")
            clean_out = run_cmd(clean_exe, expected=None)
            self.assertEqual(warm_out.returncode, clean_out.returncode, f"step {step}")

    def test_const_generic_arg_warm_replay(self) -> None:
        proj = self.root / "const_generic"
        cache_dir = proj / ".agni"
        exe = self.root / f"const_gen{EXE}"
        timings_path = self.root / "const_timings.json"
        files = {
            "defs.agni": (
                "module defs;\n"
                "pub struct Fixed<T: Copy, const N: usize> impl Copy {\n"
                "    pub items: T[N];\n"
                "}\n"
                "pub fn add_const<const K: i32>(x: i32): i32 {\n"
                "    return x + K;\n"
                "}\n"
            ),
            "helper.agni": (
                "module helper;\n"
                "import defs;\n"
                "pub fn compute(x: i32): i32 {\n"
                "    let a = defs::Fixed<i32, 4> { items: [x, 1, 2, 3] };\n"
                "    return defs::add_const<-3>(a.items[0] + a.items[3]);\n"
                "}\n"
            ),
            "main.agni": (
                "module app;\n"
                "import helper;\n"
                "fn main(): i32 {\n"
                "    return helper::compute(10);\n"
                "}\n"
            ),
        }
        main_src = write_module_tree(proj, files)
        run_cmd(
            AGNIC_EXE, "build", main_src, "--verify-incremental",
            "--cache-root", cache_dir, "-o", exe, "--format", "json",
        )
        self.assertEqual(run_cmd(exe, expected=None).returncode, 10)

        summary_bytes = find_summary_file(cache_dir).read_bytes()
        self.assertIn(b"N1:4", summary_bytes)
        self.assertIn(b"N2:-3", summary_bytes)

        # Warm edit in app must replay helper cleanly without SummaryStale on const-generic args.
        files["main.agni"] = (
            "module app;\n"
            "import helper;\n"
            "fn main(): i32 {\n"
            "    return helper::compute(10) + 5;\n"
            "}\n"
        )
        write_module_tree(proj, files)
        res = run_cmd(
            AGNIC_EXE, "build", main_src, "--verify-incremental",
            "--cache-root", cache_dir, "-o", exe,
            "--explain-cache", "--timings", timings_path, "--format", "json",
        )
        self.assertIn("matches a clean build", res.stderr)
        self.assertNotIn("SummaryStale", res.stderr)
        counters = json.loads(timings_path.read_text(encoding="utf-8"))["counters"]
        self.assertGreater(counters["units_summarized"], 0, counters)
        self.assertEqual(run_cmd(exe, expected=None).returncode, 15)


if __name__ == "__main__":
    unittest.main()
