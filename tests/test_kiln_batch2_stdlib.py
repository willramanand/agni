"""Regression tests for Kiln Batch 2 P4 stdlib items 26-30.

Covers:
- Item 26 (FR-80): `std::compress::zstd::Decoder` and `Encoder` implement `Transfer`.
- Item 27 (FR-40): `f64 as f32` rounds below `0x1.ffffffp127` without trapping `P0004`,
  traps at/above `0x1.ffffffp127`, and `f64.to_f32_ieee()` returns `+-inf` without trapping.
- Item 28 (FR-76): `std::hint::spin_loop()` and `std::thread::Builder.priority(.below_normal)`.
- Item 29 (FR-29): `std::memory::allocation_count`, `deallocation_count`,
  `thread_allocation_count`, and `thread_deallocation_count`.
- Item 30 (FR-120): `std::build::IS_RELEASE` / `std::build::IS_DEBUG` across debug and `--release`.
"""

import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

AGNI: Path = Path()


class KilnBatch2Stdlib(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory(prefix="agni-kiln-b2-")
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name).resolve()

    def _env(self):
        return dict(
            os.environ,
            NO_COLOR="1",
            AGNI_DAEMON="off",
            AGNI_JOBS="1",
            AGNI_BUILD_JOBS="1",
            AGNI_FRONTEND_THREADS="1",
        )

    def _compile(self, source: str, name: str, *flags: str) -> tuple[subprocess.CompletedProcess[str], Path]:
        src = self.root / f"{name}.agni"
        exe = self.root / (f"{name}.exe" if os.name == "nt" else name)
        src.write_text(source, encoding="utf-8")
        proc = subprocess.run(
            [str(AGNI), "build", str(src), "-o", str(exe), *flags],
            cwd=self.root,
            text=True,
            capture_output=True,
            env=self._env(),
            stdin=subprocess.DEVNULL,
            timeout=120,
        )
        return proc, exe

    def _run(self, source: str, name: str, *flags: str, expect_exit: int = 0) -> subprocess.CompletedProcess[str]:
        build_proc, exe = self._compile(source, name, *flags)
        self.assertEqual(build_proc.returncode, 0, f"build failed:\n{build_proc.stdout}\n{build_proc.stderr}")
        run_proc = subprocess.run(
            [str(exe)],
            cwd=self.root,
            text=True,
            capture_output=True,
            env=self._env(),
            stdin=subprocess.DEVNULL,
            timeout=60,
        )
        self.assertEqual(run_proc.returncode, expect_exit, f"run output:\n{run_proc.stdout}\n{run_proc.stderr}")
        return run_proc

    def test_item26_fr80_zstd_decoder_encoder_transfer(self):
        src = """module main;
import std::compress::zstd::Decoder;
import std::compress::zstd::Encoder;

fn needs_transfer<T: Owned + Transfer>(_value: &T) {}

fn main(): i32 {
    match Decoder::new({ max_output: 1024, window_log_max: 20 }) {
        ok(decoder) => {
            needs_transfer(&decoder);
        },
        err(_) => {
            return 1;
        },
    }
    match Encoder::new(3) {
        ok(encoder) => {
            needs_transfer(&encoder);
        },
        err(_) => {
            return 2;
        },
    }
    return 0;
}
"""
        self._run(src, "fr80_zstd_transfer")

    def test_item27_fr40_f64_to_f32_rounding_and_ieee(self):
        src = """module main;
import std::hint;
import std::math;

fn narrow(bits: u64): f32 {
    return hint::black_box(f64::from_bits(bits)) as f32;
}

fn narrow_ieee(bits: u64): f32 {
    return hint::black_box(f64::from_bits(bits)).to_f32_ieee();
}

fn main(): i32 {
    assert(narrow(0x7FF0_0000_0000_0000).to_bits() == 0x7F80_0000, "pos inf converts");
    assert(narrow(0xFFF0_0000_0000_0000).to_bits() == 0xFF80_0000, "neg inf converts");
    assert(narrow(0x7FF8_0000_0000_0000).is_nan(), "NaN converts");
    // One step above FLT_MAX: IEEE round-to-nearest-even yields FLT_MAX (0x7F7F_FFFF).
    assert(narrow(0x47EF_FFFF_E000_0001).to_bits() == 0x7F7F_FFFF, "rounds to FLT_MAX");
    // Largest f64 strictly below the tie midpoint 0x47EF_FFFF_F000_0000.
    assert(narrow(0x47EF_FFFF_EFFF_FFFF).to_bits() == 0x7F7F_FFFF, "just below tie rounds to FLT_MAX");
    assert(narrow(0xC7EF_FFFF_EFFF_FFFF).to_bits() == 0xFF7F_FFFF, "neg just below tie rounds to -FLT_MAX");

    // Non-trapping IEEE narrowing at and beyond the tie midpoint.
    assert(narrow_ieee(0x47EF_FFFF_E000_0001).to_bits() == 0x7F7F_FFFF, "ieee rounds to FLT_MAX");
    assert(narrow_ieee(0x47EF_FFFF_F000_0000).to_bits() == 0x7F80_0000, "ieee tie overflows to +inf");
    assert(narrow_ieee(0xC7EF_FFFF_F000_0000).to_bits() == 0xFF80_0000, "ieee neg tie overflows to -inf");
    assert(narrow_ieee(0x7FF0_0000_0000_0000).to_bits() == 0x7F80_0000, "ieee +inf");
    assert(narrow_ieee(0xFFF0_0000_0000_0000).to_bits() == 0xFF80_0000, "ieee -inf");
    assert(narrow_ieee(0x7FF8_0000_0000_0000).is_nan(), "ieee NaN");
    assert(narrow_ieee(0x8000_0000_0000_0000).to_bits() == 0x8000_0000, "ieee -0.0");
    return 0;
}
"""
        self._run(src, "fr40_ok")

        trap_src = """module main;
import std::hint;
import std::math;

fn main(): i32 {
    let x = hint::black_box(f64::from_bits(0x47EF_FFFF_F000_0000)) as f32;
    return if (x > 0.0) { 0 } else { 1 };
}
"""
        build_proc, exe = self._compile(trap_src, "fr40_trap")
        self.assertEqual(build_proc.returncode, 0, f"build failed:\n{build_proc.stdout}\n{build_proc.stderr}")
        trap_run = subprocess.run(
            [str(exe)],
            cwd=self.root,
            text=True,
            capture_output=True,
            env=self._env(),
            stdin=subprocess.DEVNULL,
            timeout=60,
        )
        self.assertNotEqual(trap_run.returncode, 0, "expected P0004 trap at 0x47EF_FFFF_F000_0000")
        self.assertIn("P0004", trap_run.stderr)

    def test_item28_fr76_thread_priority_and_spin_loop(self):
        src = """module main;
import std::hint;
import std::thread;

fn main(): i32 {
    hint::spin_loop();
    match thread::Builder::new().name("mesh").priority(.below_normal).start_void(
        fn() {
            hint::spin_loop();
        }
    ) {
        ok(worker) => {
            (move worker).join();
        },
        err(_) => {
            return 1;
        },
    }
    return 0;
}
"""
        self._run(src, "fr76_priority_spin")

    def test_item29_fr29_allocation_counts(self):
        src = """module main;
import std::collection::array_list::ArrayList;
import std::memory::allocation_count;
import std::memory::deallocation_count;
import std::memory::thread_allocation_count;
import std::memory::thread_deallocation_count;

fn main(): i32 {
    let g_alloc_before = allocation_count();
    let g_dealloc_before = deallocation_count();
    let t_alloc_before = thread_allocation_count();
    let t_dealloc_before = thread_deallocation_count();
    {
        var list = ArrayList<u32>::new();
        list.push(1);
        if (allocation_count() - g_alloc_before != 1) {
            return 1;
        }
        if (thread_allocation_count() - t_alloc_before != 1) {
            return 2;
        }
    }
    if (deallocation_count() - g_dealloc_before != 1) {
        return 3;
    }
    if (thread_deallocation_count() - t_dealloc_before != 1) {
        return 4;
    }
    return 0;
}
"""
        self._run(src, "fr29_alloc_count")

    def test_item30_fr120_build_profile_constants(self):
        src = """module main;
import std::build;

fn main(): i32 {
    assert(build::IS_RELEASE != build::IS_DEBUG, "release and debug must be opposite");
    return if (build::IS_RELEASE) { 10 } else { 20 };
}
"""
        self._run(src, "fr120_dev", expect_exit=20)
        self._run(src, "fr120_release", "--release", expect_exit=10)


if __name__ == "__main__":
    if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
        AGNI = Path(sys.argv.pop(1)).resolve()
    elif "AGNI_COMPILER" in os.environ:
        AGNI = Path(os.environ["AGNI_COMPILER"]).resolve()
    else:
        raise SystemExit("usage: test_kiln_batch2_stdlib.py <path-to-agni>")
    unittest.main()
