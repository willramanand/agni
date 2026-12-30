"""End-to-end verification of I06 safe numeric range proof & SIMD vectorization at O2."""

from __future__ import annotations

import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import time
import unittest

REPO_ROOT = Path(__file__).resolve().parents[1]
CAND_AGNI = Path(os.environ.get("AGNI_BIN", REPO_ROOT / "build-release" / ("agni.exe" if sys.platform == "win32" else "agni")))

DOT_PROGRAM = r"""module main;
import std::collection::array_list::ArrayList;
import std::io::stdio as io;

pub fn dot_u8_to_i32(a: Slice<u8>, b: Slice<u8>): i32 {
    var acc: i32 = 0;
    for (var i: usize = 0; i < a.len(); i += 1) {
        let x: i32 = a[i] as i32;
        let y: i32 = b[i] as i32;
        acc += x * y;
    }
    return acc;
}

fn fill_const(n: usize, v: u8): ArrayList<u8> {
    var out = ArrayList<u8>::new();
    for (_i in 0..n) {
        out.push(v);
    }
    return out;
}

fn fill_pattern(n: usize, salt: u8): ArrayList<u8> {
    var out = ArrayList<u8>::new();
    for (i in 0..n) {
        out.push((((i * 13) + (salt as usize)) & 255) as u8);
    }
    return out;
}

fn main(): i32 {
    // Test lengths: 0, 1, 7, 15, 16, 17, 255, 256, 257, 33025
    let lens: usize[10] = [0, 1, 7, 15, 16, 17, 255, 256, 257, 33025];
    for (li in 0..10) {
        let n = lens[li];
        let a = fill_const(n, 255);
        let b = fill_const(n, 255);
        let got = dot_u8_to_i32(a.as_slice(), b.as_slice());
        let expected: i32 = (n as i32) * 65025;
        assert(got == expected, "const dot product mismatch");
    }

    // Patterned differential check + hot benchmark loop (256-byte dot product x 200,000 iters)
    let pa = fill_pattern(256, 7);
    let pb = fill_pattern(256, 29);
    var ref_sum: i64 = 0;
    for (i in 0..256) {
        ref_sum += (pa[i] as i64) * (pb[i] as i64);
    }
    let one = dot_u8_to_i32(pa.as_slice(), pb.as_slice());
    assert((one as i64) == ref_sum, "patterned 256 dot mismatch");

    var sink: i64 = 0;
    for (var rep: usize = 0; rep < 3000000; rep += 1) {
        sink += dot_u8_to_i32(pa.as_slice(), pb.as_slice()) as i64;
    }
    discard io::println($"I06_OK:{one}:{sink}");
    return 0;
}
"""

OVERFLOW_33026_PROGRAM = r"""module main;
import std::collection::array_list::ArrayList;

pub fn dot_u8_to_i32(a: Slice<u8>, b: Slice<u8>): i32 {
    var acc: i32 = 0;
    for (var i: usize = 0; i < a.len(); i += 1) {
        let x: i32 = a[i] as i32;
        let y: i32 = b[i] as i32;
        acc += x * y;
    }
    return acc;
}

fn main(): i32 {
    var a = ArrayList<u8>::new();
    var b = ArrayList<u8>::new();
    for (_i in 0..33026) {
        a.push(255);
        b.push(255);
    }
    let _r = dot_u8_to_i32(a.as_slice(), b.as_slice());
    return 0;
}
"""

SHORT_SLICE_PROGRAM = r"""module main;
import std::collection::array_list::ArrayList;

pub fn dot_u8_to_i32(a: Slice<u8>, b: Slice<u8>): i32 {
    var acc: i32 = 0;
    for (var i: usize = 0; i < a.len(); i += 1) {
        let x: i32 = a[i] as i32;
        let y: i32 = b[i] as i32;
        acc += x * y;
    }
    return acc;
}

fn main(): i32 {
    var a = ArrayList<u8>::new();
    var b = ArrayList<u8>::new();
    for (_i in 0..64) { a.push(10); }
    for (_i in 0..32) { b.push(10); }
    let _r = dot_u8_to_i32(a.as_slice(), b.as_slice());
    return 0;
}
"""


class RangeProofSimdTests(unittest.TestCase):
    def setUp(self) -> None:
        if not CAND_AGNI.is_file():
            self.skipTest(f"candidate compiler missing: {CAND_AGNI}")
        self.tmp = Path(tempfile.mkdtemp(prefix="agni-i06-test-"))

    def tearDown(self) -> None:
        shutil.rmtree(self.tmp, ignore_errors=True)

    def _build(
        self,
        src_text: str,
        name: str,
        *,
        release: bool,
        range_proof: bool,
        emit_ir: Path | None = None,
        emit_asm: Path | None = None,
    ) -> Path:
        src = self.tmp / f"{name}.agni"
        src.write_text(src_text, encoding="utf-8")
        out = self.tmp / (f"{name}.exe" if sys.platform == "win32" else name)
        cache = self.tmp / f"cache-{name}"
        env = dict(os.environ)
        env["AGNI_NO_DAEMON"] = "1"
        env["AGNI_INTERNAL_OPT_RANGE_PROOF"] = "1" if range_proof else "0"
        cmd = [str(CAND_AGNI), "build", str(src), "--cache-root", str(cache), "-o", str(out)]
        if release:
            cmd.append("--release")
        if emit_ir is not None:
            env["AGNI_INTERNAL_EMIT_OPT_IR"] = str(emit_ir)
        if emit_asm is not None:
            cmd.extend(["--emit-asm", str(emit_asm)])
        proc = subprocess.run(cmd, capture_output=True, text=True, env=env, timeout=120)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        return out

    def test_differential_parity_simd_ir_asm_and_overflow_fallback(self) -> None:
        ir_on = self.tmp / "dot_on.ll"
        asm_off = self.tmp / "dot_off.s"
        asm_on = self.tmp / "dot_on.s"
        exe_o0 = self._build(DOT_PROGRAM, "dot_o0", release=False, range_proof=True)
        exe_off = self._build(DOT_PROGRAM, "dot_o2_off", release=True, range_proof=False, emit_asm=asm_off)
        exe_on = self._build(DOT_PROGRAM, "dot_o2_on", release=True, range_proof=True, emit_ir=ir_on, emit_asm=asm_on)

        r_o0 = subprocess.run([str(exe_o0)], capture_output=True, text=True, timeout=60)
        self.assertEqual(r_o0.returncode, 0, r_o0.stderr)

        # Warmup + measure warm median (avoiding cold antivirus scan on first exe launch)
        r_off = subprocess.run([str(exe_off)], capture_output=True, text=True, timeout=60)
        self.assertEqual(r_off.returncode, 0, r_off.stderr)
        t_off = []
        for _ in range(3):
            t0 = time.perf_counter()
            subprocess.run([str(exe_off)], capture_output=True, text=True, timeout=60, check=True)
            t_off.append((time.perf_counter() - t0) * 1000.0)
        ms_off = sorted(t_off)[1]

        r_on = subprocess.run([str(exe_on)], capture_output=True, text=True, timeout=60)
        self.assertEqual(r_on.returncode, 0, r_on.stderr)
        t_on = []
        for _ in range(3):
            t0 = time.perf_counter()
            subprocess.run([str(exe_on)], capture_output=True, text=True, timeout=60, check=True)
            t_on.append((time.perf_counter() - t0) * 1000.0)
        ms_on = sorted(t_on)[1]

        # Exact identical output across O0, O2-off, and O2-on!
        self.assertEqual(r_o0.stdout.strip(), r_off.stdout.strip())
        self.assertEqual(r_off.stdout.strip(), r_on.stdout.strip())
        self.assertTrue(r_on.stdout.strip().startswith("I06_OK:"))

        # Verify actual SIMD vectorization SPECIFICALLY inside dot_u8_to_i32 in O2-on vs 0 vector ops in O2-off!
        def fn_vec_ops(asm_path: Path) -> list[str]:
            text = asm_path.read_text(encoding="utf-8", errors="replace")
            idx = text.find("dot_u8_to_i32:")
            self.assertGreaterEqual(idx, 0, f"dot_u8_to_i32 symbol missing in {asm_path}")
            end = text.find("\n\t.seh_endproc", idx)
            if end < 0:
                end = text.find("\n.Lfunc_end", idx)
            body = text[idx : end if end > idx else idx + 4000]
            return [
                ln.strip()
                for ln in body.splitlines()
                if re.search(
                    r"\b(v?pmul|v?pmadd|v?paddd|v?punpck|v?pmovzx)\b|\b(add|mla|umull2?|umlal2?|uaddl2?|saddw2?|addv|uaddlv|udot|sdot)\s+v\d+\.",
                    ln,
                )
            ]

        off_vecs = fn_vec_ops(asm_off)
        on_vecs = fn_vec_ops(asm_on)
        self.assertEqual(len(off_vecs), 0, f"expected 0 vector ops without range proof, got {off_vecs[:5]}")
        self.assertGreater(len(on_vecs), 0, "expected SIMD vector instructions inside dot_u8_to_i32 with range proof")
        speedup = ms_off / max(ms_on, 0.1)
        print(f"\n[I06 benchmark] 256B dot x 3M warm median: O2-off={ms_off:.1f} ms vs O2-range-proof={ms_on:.1f} ms (speedup={speedup:.2f}x, vec_ops={len(on_vecs)})")
        self.assertGreaterEqual(speedup, 1.15, f"expected >=15% runtime reduction, got {speedup:.2f}x")

        # Exact overflow panic P0001 at 33,026 elements (all 255) on BOTH off and on!
        ov_off = self._build(OVERFLOW_33026_PROGRAM, "ov_off", release=True, range_proof=False)
        ov_on = self._build(OVERFLOW_33026_PROGRAM, "ov_on", release=True, range_proof=True)
        po_off = subprocess.run([str(ov_off)], capture_output=True, text=True, timeout=30)
        po_on = subprocess.run([str(ov_on)], capture_output=True, text=True, timeout=30)
        self.assertNotEqual(po_off.returncode, 0)
        self.assertNotEqual(po_on.returncode, 0)
        self.assertIn("P0001", po_off.stderr)
        self.assertIn("P0001", po_on.stderr)

        # Exact bounds panic P0006 on short secondary slice!
        sh_on = self._build(SHORT_SLICE_PROGRAM, "sh_on", release=True, range_proof=True)
        ps_on = subprocess.run([str(sh_on)], capture_output=True, text=True, timeout=30)
        self.assertNotEqual(ps_on.returncode, 0)
        self.assertIn("P0006", ps_on.stderr)


if __name__ == "__main__":
    unittest.main(verbosity=2)
