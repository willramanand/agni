"""Perf Track 2: fast-x64 default-on backend selection, cache isolation, and ABI parity."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


COMPILER = Path(sys.argv[1]).resolve(strict=True)
WORK_ARG = Path(sys.argv[2]).resolve() if len(sys.argv) > 2 else None


PARITY_SOURCE = r"""module main;

extern C fn printf(fmt: const u8*, ...): c_int;

struct Empty {}

struct Vec3f {
    x: f32;
    y: f32;
    z: f32;
}

struct Vec4f {
    x: f32;
    y: f32;
    z: f32;
    w: f32;
}

struct Vec3d {
    x: f64;
    y: f64;
    z: f64;
}

struct Inner {
    a: i32;
    b: i32;
}

struct Outer {
    inner: Inner;
    scale: f64;
}

@codegen::noinline fn make_vec3f(x: f32, y: f32, z: f32): Vec3f {
    return Vec3f { x: x, y: y, z: z };
}

@codegen::noinline fn make_vec4f(x: f32, y: f32, z: f32, w: f32): Vec4f {
    return Vec4f { x: x, y: y, z: z, w: w };
}

@codegen::noinline fn make_vec3d(x: f64, y: f64, z: f64): Vec3d {
    return Vec3d { x: x, y: y, z: z };
}

@codegen::noinline fn take_empty(_e: Empty, v: i32): i32 {
    return v + 7;
}

@codegen::noinline fn roundtrip_nested(o: Outer): Outer {
    return Outer {
        inner: Inner { a: o.inner.a + 1, b: o.inner.b + 2 },
        scale: o.scale * 2.0,
    };
}

@codegen::noinline fn abs_sum(a: i32, b: i64): i64 {
    let x: i32 = if (a < 0) { -a } else { a };
    let y: i64 = if (b < 0) { -b } else { b };
    return (x as i64) + y;
}

fn main(): i32 {
    // Discard 3-float and 4-float returns repeatedly to verify x87 stack stays balanced.
    var i: i32 = 0;
    while (i < 16) {
        discard make_vec3f(1.0, 2.0, 3.0);
        discard make_vec4f(1.0, 2.0, 3.0, 4.0);
        i = i + 1;
    }
    let v3 = make_vec3f(1.5, 2.5, 3.5);
    let v4 = make_vec4f(1.25, 2.25, 3.25, 4.25);
    let vd = make_vec3d(10.5, 20.5, 30.5);
    let e = take_empty(Empty {}, 35);
    let o = roundtrip_nested(Outer { inner: Inner { a: 10, b: 20 }, scale: 3.5 });
    let s = abs_sum(-13, -29);
    unsafe {
        discard printf(
            "v3=%.1f,%.1f,%.1f v4=%.2f,%.2f,%.2f,%.2f vd=%.1f,%.1f,%.1f e=%d o=%d,%d,%.1f s=%lld\n\0"
                .bytes()
                .as_ptr(),
            v3.x as f64,
            v3.y as f64,
            v3.z as f64,
            v4.x as f64,
            v4.y as f64,
            v4.z as f64,
            v4.w as f64,
            vd.x,
            vd.y,
            vd.z,
            e as c_int,
            o.inner.a as c_int,
            o.inner.b as c_int,
            o.scale,
            s as c_longlong,
        );
    }
    return 0;
}
"""


class FastX64PerfTests(unittest.TestCase):
    def setUp(self):
        if WORK_ARG is not None:
            WORK_ARG.mkdir(parents=True, exist_ok=True)
            td = tempfile.TemporaryDirectory(prefix="perf_fast_x64-", dir=WORK_ARG)
        else:
            td = tempfile.TemporaryDirectory(prefix="perf_fast_x64-")
        self.addCleanup(td.cleanup)
        self.root = Path(td.name)
        self.env = dict(
            os.environ,
            CLYNX_DAEMON="off",
            CLYNX_STD_CACHE=str(self.root / "std-cache"),
        )
        self.env.pop("CRUX_DAEMON", None)
        self.env.pop("CLYNX_BACKEND", None)
        self.env.pop("CRUX_BACKEND", None)

    def build_and_run(self, label, flags, env_override=None, cache_dir=None, incremental=False):
        case_dir = self.root / label
        case_dir.mkdir(parents=True, exist_ok=True)
        src = case_dir / "main.cx"
        exe = case_dir / ("main.exe" if os.name == "nt" else "main")
        timings_path = case_dir / "timings.json"
        src.write_text(PARITY_SOURCE, encoding="utf-8")
        run_env = dict(self.env)
        if env_override:
            run_env.update(env_override)
        cmd = [
            str(COMPILER),
            "build",
            str(src),
            "-o",
            str(exe),
            "--cache-root",
            str(cache_dir or (case_dir / "cache")),
            "--timings",
            str(timings_path),
            *flags,
        ]
        if not incremental:
            cmd.append("--no-incremental")
        res = subprocess.run(cmd, cwd=case_dir, env=run_env, capture_output=True, text=True, timeout=120)
        self.assertEqual(res.returncode, 0, f"{label} build failed:\n{res.stdout}\n{res.stderr}")
        timings = json.loads(timings_path.read_text(encoding="utf-8"))
        run = subprocess.run([str(exe)], env=run_env, capture_output=True, text=True, timeout=30)
        self.assertEqual(run.returncode, 0, f"{label} run failed:\n{run.stdout}\n{run.stderr}")
        return timings, run.stdout

    def test_backend_selection_and_runtime_parity(self):
        # 1. Default -O0 uses fast-x64 with zero LLVM fallback and never loads LLVM-C.
        t_default, out_default = self.build_and_run("default_o0", [])
        c_def = t_default["counters"]
        self.assertGreater(c_def["fast_cgus"], 0, f"default -O0 did not use fast_x64: {c_def}")
        self.assertEqual(c_def["llvm_cgus"], 0, f"default -O0 fell back to LLVM: {c_def}")
        self.assertFalse(t_default["llvm_loaded"], "default -O0 loaded LLVM unexpectedly")

        # 2. Explicit --backend=llvm forces LLVM.
        t_llvm_flag, out_llvm_flag = self.build_and_run("flag_llvm", ["--backend=llvm"])
        c_lf = t_llvm_flag["counters"]
        self.assertEqual(c_lf["fast_cgus"], 0, f"--backend=llvm used fast_x64: {c_lf}")
        self.assertGreater(c_lf["llvm_cgus"], 0, f"--backend=llvm did not use LLVM: {c_lf}")

        # 3. CLYNX_BACKEND=llvm env override forces LLVM.
        t_llvm_env, out_llvm_env = self.build_and_run(
            "env_llvm", [], env_override={"CLYNX_BACKEND": "llvm"}
        )
        c_le = t_llvm_env["counters"]
        self.assertEqual(c_le["fast_cgus"], 0, f"CLYNX_BACKEND=llvm used fast_x64: {c_le}")
        self.assertGreater(c_le["llvm_cgus"], 0, f"CLYNX_BACKEND=llvm did not use LLVM: {c_le}")

        # 4. --release uses LLVM.
        t_release, out_release = self.build_and_run("release_o2", ["--release"])
        c_rel = t_release["counters"]
        self.assertEqual(c_rel["fast_cgus"], 0, f"--release used fast_x64: {c_rel}")
        self.assertGreater(c_rel["llvm_cgus"], 0, f"--release did not use LLVM: {c_rel}")

        # 5. Runtime output matches LLVM 100%.
        expected = "v3=1.5,2.5,3.5 v4=1.25,2.25,3.25,4.25 vd=10.5,20.5,30.5 e=42 o=11,22,7.0 s=42\n"
        self.assertEqual(out_default, expected)
        self.assertEqual(out_llvm_flag, expected)
        self.assertEqual(out_llvm_env, expected)
        self.assertEqual(out_release, expected)

    def test_cache_isolation_fast_vs_llvm(self):
        shared_cache = self.root / "shared-cache"
        t_fast, out_fast = self.build_and_run("iso_fast", [], cache_dir=shared_cache, incremental=True)
        self.assertGreater(t_fast["counters"]["fast_cgus"], 0)
        self.assertEqual(t_fast["counters"]["llvm_cgus"], 0)

        t_llvm, out_llvm = self.build_and_run(
            "iso_llvm", ["--backend=llvm"], cache_dir=shared_cache, incremental=True
        )
        self.assertEqual(t_llvm["counters"]["fast_cgus"], 0)
        self.assertGreater(t_llvm["counters"]["llvm_cgus"], 0)
        self.assertEqual(out_fast, out_llvm)


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0]])
