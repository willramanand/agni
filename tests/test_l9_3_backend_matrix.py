"""L9.3 / N12 backend safety-check & cleanup matrix across fast_x64, LLVM -O0, and LLVM -O2."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


COMPILER = Path(sys.argv[1]).resolve(strict=True)
WORK_ARG = Path(sys.argv[2]).resolve() if len(sys.argv) > 2 else None


RUNTIME_INPUT_HELPER = """
extern C fn getenv(name: const u8*): (const u8*)?;

@codegen::noinline fn runtime_bad(): bool {
    unsafe {
        let ptr = getenv("L93_BAD\\0".bytes().as_ptr());
        if let p = ptr {
            return *p == 49;
        }
        return false;
    }
}
"""

PROBE_SOURCES = {
    "bounds_check": f"""module main;
{RUNTIME_INPUT_HELPER}
@codegen::noinline fn read_at(xs: Slice<i32>, idx: usize): i32 {{
    return xs[idx];
}}
fn main(): i32 {{
    let arr: i32[4] = [10, 20, 30, 40];
    let idx: usize = if (runtime_bad()) {{ 4 }} else {{ 1 }};
    let v = read_at(&arr[0..4], idx);
    return if (v == 20) {{ 0 }} else {{ 1 }};
}}
""",
    "integer_overflow": f"""module main;
{RUNTIME_INPUT_HELPER}
@codegen::noinline fn add_checked(a: i32, b: i32): i32 {{
    return a + b;
}}
fn main(): i32 {{
    let a: i32 = if (runtime_bad()) {{ 2147483640 }} else {{ 10 }};
    let b: i32 = 20;
    let sum = add_checked(a, b);
    return if (sum == 30) {{ 0 }} else {{ 1 }};
}}
""",
    "shift_overflow": f"""module main;
{RUNTIME_INPUT_HELPER}
@codegen::noinline fn shl_checked(x: u32, sh: u32): u32 {{
    return x << sh;
}}
fn main(): i32 {{
    let sh: u32 = if (runtime_bad()) {{ 32 }} else {{ 3 }};
    let v = shl_checked(1, sh);
    return if (v == 8) {{ 0 }} else {{ 1 }};
}}
""",
    "misaligned_access": f"""module main;
{RUNTIME_INPUT_HELPER}
@codegen::noinline fn read_u32_unaligned(p: const u32*): u32 {{
    unsafe {{
        return p.read();
    }}
}}
fn main(): i32 {{
    let words: u32[2] = [1, 2];
    let off: usize = if (runtime_bad()) {{ 1 }} else {{ 0 }};
    var v: u32 = 0;
    unsafe {{
        let addr = (&raw words[0]).cast<u8>().add(off).cast<u32>();
        v = read_u32_unaligned(addr);
    }}
    discard v;
    return 0;
}}
""",
    "destructor_cleanup": f"""module main;
{RUNTIME_INPUT_HELPER}
extern C fn putchar(ch: c_int): c_int;

struct TraceErr {{ tag: i32; }}

struct Tracer {{
    id: i32;
}}
drop fn Tracer(self: &mut Tracer) {{
    unsafe {{ discard putchar((48 + self.id) as c_int); }}
}}

@codegen::noinline fn may_fail(fail_early: bool): i32 fails TraceErr {{
    let a = Tracer {{ id: 1 }};
    let b = Tracer {{ id: 2 }};
    if (fail_early) {{
        let c = Tracer {{ id: 3 }};
        discard c.id;
        return err(TraceErr {{ tag: 9 }});
    }}
    return ok(a.id + b.id);
}}

fn run_case(fail_early: bool): i32 fails TraceErr {{
    let outer = Tracer {{ id: 9 }};
    let r = try may_fail(fail_early);
    return ok(r + outer.id);
}}

fn main(): i32 {{
    match (run_case(runtime_bad())) {{
        ok(v) => {{ discard v; }},
        err(e) => {{ discard e.tag; }},
    }}
    unsafe {{ discard putchar(10); }}
    return 0;
}}
""",
}


class BackendSafetyMatrixTests(unittest.TestCase):
    def setUp(self):
        if WORK_ARG is not None:
            WORK_ARG.mkdir(parents=True, exist_ok=True)
            td = tempfile.TemporaryDirectory(prefix="l9_3-", dir=WORK_ARG)
        else:
            td = tempfile.TemporaryDirectory(prefix="l9_3-")
        self.addCleanup(td.cleanup)
        self.root = Path(td.name)
        self.env = dict(
            os.environ,
            AGNI_DAEMON="off",
            AGNI_STD_CACHE=str(self.root / "std-cache"),
        )
        self.env.pop("CRUX_DAEMON", None)

    def build_cell(self, probe_name, backend_label, flags, expect_fast):
        case_dir = self.root / f"{probe_name}_{backend_label}"
        case_dir.mkdir(parents=True, exist_ok=True)
        src = case_dir / "main.agni"
        exe = case_dir / ("main.exe" if os.name == "nt" else "main")
        timings_path = case_dir / "timings.json"
        src.write_text(PROBE_SOURCES[probe_name], encoding="utf-8")
        cmd = [
            str(COMPILER),
            "build",
            str(src),
            "-o",
            str(exe),
            "--cache-root",
            str(case_dir / "cache"),
            "--no-incremental",
            "--timings",
            str(timings_path),
            *flags,
        ]
        res = subprocess.run(cmd, cwd=case_dir, env=self.env, capture_output=True, text=True, timeout=120)
        self.assertEqual(res.returncode, 0, f"{probe_name}/{backend_label} build failed:\n{res.stdout}\n{res.stderr}")
        timings = json.loads(timings_path.read_text(encoding="utf-8"))
        counters = timings["counters"]
        if expect_fast:
            self.assertGreater(counters["fast_cgus"], 0, f"{probe_name}/{backend_label}: silent fallback from fast_x64! {counters}")
            self.assertEqual(counters["llvm_cgus"], 0, f"{probe_name}/{backend_label}: fast_x64 fell back to LLVM! {counters}")
            self.assertFalse(timings["llvm_loaded"], f"{probe_name}/{backend_label}: LLVM loaded unexpectedly")
            actual_backend = "fast_x64"
        else:
            self.assertGreater(counters["llvm_cgus"], 0, f"{probe_name}/{backend_label}: expected LLVM cgus! {counters}")
            self.assertEqual(counters["fast_cgus"], 0, f"{probe_name}/{backend_label}: unexpected fast_x64 cgus! {counters}")
            actual_backend = "llvm"
        return exe, actual_backend, counters

    def run_binary(self, exe, bad):
        run_env = dict(self.env, L93_BAD="1" if bad else "0")
        return subprocess.run([str(exe)], env=run_env, capture_output=True, text=True, timeout=30)

    def test_n12_backend_safety_and_cleanup_matrix(self):
        backends = [
            ("fast_x64", ["--backend=fast", "--opt-level=0"], True),
            ("llvm_debug", ["--backend=llvm", "--opt-level=0"], False),
            ("llvm_opt", ["--backend=llvm", "--release"], False),
        ]
        matrix_report = []

        # 1. Safe-language checks MUST trigger in all 3 backends (N12: no checks lost in -O2).
        safe_panic_specs = [
            ("bounds_check", "P0006"),
            ("integer_overflow", "P0001"),
            ("shift_overflow", "P0003"),
        ]
        for probe_name, panic_prefix in safe_panic_specs:
            for backend_label, flags, expect_fast in backends:
                exe, actual_backend, counters = self.build_cell(probe_name, backend_label, flags, expect_fast)
                ok_run = self.run_binary(exe, bad=False)
                self.assertEqual(ok_run.returncode, 0, f"{probe_name}/{backend_label} ok path failed: {ok_run.stderr}")
                bad_run = self.run_binary(exe, bad=True)
                self.assertNotEqual(bad_run.returncode, 0, f"{probe_name}/{backend_label} missed panic {panic_prefix}")
                self.assertIn(panic_prefix, bad_run.stderr, f"{probe_name}/{backend_label}: {bad_run.stderr}")
                matrix_report.append({
                    "probe": probe_name,
                    "cell": backend_label,
                    "actual_backend": actual_backend,
                    "fast_cgus": counters["fast_cgus"],
                    "llvm_cgus": counters["llvm_cgus"],
                    "status": f"PASS ({panic_prefix})",
                })

        # 2. Misaligned pointer access check (P0008.alignment): enforced on fast_x64, LLVM -O0,
        # and LLVM -O2 with explicit `--unsafe-checks=on` (no silent check drop when enabled).
        misalign_backends = [
            ("fast_x64", ["--backend=fast", "--opt-level=0"], True),
            ("llvm_debug", ["--backend=llvm", "--opt-level=0"], False),
            ("llvm_opt_unsafe_on", ["--backend=llvm", "--release", "--unsafe-checks=on"], False),
        ]
        for backend_label, flags, expect_fast in misalign_backends:
            exe, actual_backend, counters = self.build_cell("misaligned_access", backend_label, flags, expect_fast)
            ok_run = self.run_binary(exe, bad=False)
            self.assertEqual(ok_run.returncode, 0, f"misaligned_access/{backend_label} ok failed: {ok_run.stderr}")
            bad_run = self.run_binary(exe, bad=True)
            self.assertNotEqual(bad_run.returncode, 0, f"misaligned_access/{backend_label} missed P0008")
            self.assertIn("P0008", bad_run.stderr, bad_run.stderr)
            self.assertIn("alignment", bad_run.stderr, bad_run.stderr)
            matrix_report.append({
                "probe": "misaligned_access",
                "cell": backend_label,
                "actual_backend": actual_backend,
                "fast_cgus": counters["fast_cgus"],
                "llvm_cgus": counters["llvm_cgus"],
                "status": "PASS (P0008.alignment)",
            })

        # 3. Destructor cleanup trace parity (normal LIFO drop + early error-return drop).
        cleanup_traces = {}
        for backend_label, flags, expect_fast in backends:
            exe, actual_backend, counters = self.build_cell("destructor_cleanup", backend_label, flags, expect_fast)
            normal = self.run_binary(exe, bad=False)
            early = self.run_binary(exe, bad=True)
            self.assertEqual(normal.returncode, 0, normal.stderr)
            self.assertEqual(early.returncode, 0, early.stderr)
            # may_fail(false): drops b(2), a(1), then outer(9) -> "219"
            self.assertEqual(normal.stdout.strip(), "219", f"{backend_label} normal drop: {normal.stdout!r}")
            # may_fail(true): drops c(3), b(2), a(1), then outer(9) on early return -> "3219"
            self.assertEqual(early.stdout.strip(), "3219", f"{backend_label} error-path drop: {early.stdout!r}")
            cleanup_traces[backend_label] = (normal.stdout.strip(), early.stdout.strip())
            matrix_report.append({
                "probe": "destructor_cleanup",
                "cell": backend_label,
                "actual_backend": actual_backend,
                "fast_cgus": counters["fast_cgus"],
                "llvm_cgus": counters["llvm_cgus"],
                "status": f"PASS (normal={normal.stdout.strip()},err={early.stdout.strip()})",
            })

        self.assertEqual(len(set(cleanup_traces.values())), 1, cleanup_traces)
        print("L93_BACKEND_MATRIX:", json.dumps(matrix_report))


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0]])
