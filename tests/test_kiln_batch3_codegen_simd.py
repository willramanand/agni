"""Regression tests for Kiln Batch 3 items 1 (FR-210), 21 (FR-211), 22 (FR-165), and 23 (FR-166)."""

import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest


def extract_llvm_define(ir_text: str, name_fragment: str) -> str:
    pattern = re.compile(rf"^define [^\n]*@{re.escape(name_fragment)}\(", re.M)
    match = pattern.search(ir_text)
    if not match:
        pattern = re.compile(rf"^define [^\n]*@[^\s(]*{re.escape(name_fragment)}[^\s(]*\(", re.M)
        match = pattern.search(ir_text)
    assert match, f"missing LLVM define matching {name_fragment!r}"
    rest = ir_text[match.start():]
    end = rest.find("\n}\n")
    if end == -1:
        end = rest.find("\n}")
    assert end != -1, f"unterminated LLVM define for {name_fragment!r}"
    return rest[:end + 2]


class KilnBatch3CodegenSimdTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="kiln-b3-")
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)
        self.env = dict(
            os.environ,
            AGNI_DAEMON="off",
            AGNI_STD_CACHE=str(self.root / "std-cache"),
            AGNI_INTERNAL_SINK_CHECK="",
            AGNI_INTERNAL_BORROW_SMALL="",
        )
        self.env.pop("CRUX_DAEMON", None)

    def invoke(self, *args, cwd=None, env_extra=None):
        env = dict(self.env, **(env_extra or {}))
        return subprocess.run(
            [str(COMPILER), *args],
            cwd=cwd or self.root,
            env=env,
            capture_output=True,
            text=True,
            timeout=120,
        )

    def check_err(self, source: str, code: str):
        path = self.root / "bad.agni"
        path.write_text(source, encoding="utf-8")
        res = self.invoke("check", str(path), "--cache-root", str(self.root / "cache-err"))
        self.assertNotEqual(res.returncode, 0, (source, res.stdout, res.stderr))
        self.assertIn(code, res.stdout + res.stderr, (res.stdout, res.stderr))

    def build_and_run(self, source: str, release: bool = False, emit_llvm: bool = False, extra_args=()):
        src = self.root / "main.agni"
        exe = self.root / ("main.exe" if os.name == "nt" else "main")
        cache_dir = self.root / ("cache-rel" if release else "cache-dev")
        src.write_text(source, encoding="utf-8")
        args = ["build", str(src), "-o", str(exe), "--cache-root", str(cache_dir), *extra_args]
        if release:
            args.append("--release")
        if emit_llvm:
            args.extend(["--backend=llvm", "--emit-llvm"])
        res = self.invoke(*args)
        self.assertEqual(res.returncode, 0, (res.stdout, res.stderr))
        run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
        self.assertEqual(run.returncode, 0, (run.stdout, run.stderr))
        ir_text = ""
        if emit_llvm:
            ll_files = sorted(cache_dir.rglob("*.ll"))
            self.assertTrue(ll_files, f"no .ll files emitted under {cache_dir}")
            ir_text = "\n".join(p.read_text(encoding="utf-8", errors="replace") for p in ll_files)
        return res, run, ir_text

    def test_fr210_cross_module_const_for_non_generic(self):
        proj = self.root / "const_for_pkg"
        (proj / "src").mkdir(parents=True)
        (proj / "agni.toml").write_text('[package]\nname = "const_for_pkg"\nversion = "0.1.0"\n', encoding="utf-8")
        (proj / "src" / "helper.agni").write_text(
            """module helper;

import std::meta;

pub struct Row {
    pub a: i32;
    pub b: f32;
    pub c: bool;
}

pub fn count_row_fields(): i32 {
    var count: i32 = 0;
    const for (f in meta::fields<Row>()) {
        if (f.index() >= 0) {
            count += 1;
        }
    }
    return count;
}

pub(pkg) fn count_row_fields_pkg(): i32 {
    var count: i32 = 0;
    const for (f in meta::fields<Row>()) {
        if (f.index() >= 0) {
            count += 10;
        }
    }
    return count;
}
""",
            encoding="utf-8",
        )
        (proj / "src" / "main.agni").write_text(
            """module main;

import helper;

fn main() {
    assert(helper::count_row_fields() == 3);
    assert(helper::count_row_fields_pkg() == 30);
}
""",
            encoding="utf-8",
        )
        for release in (False, True):
            exe = self.root / f"const_for_{'rel' if release else 'dev'}{'.exe' if os.name == 'nt' else ''}"
            cache_dir = self.root / f"cache_cf_{'rel' if release else 'dev'}"
            args = ["build", str(proj / "src" / "main.agni"), "-o", str(exe), "--cache-root", str(cache_dir)]
            if release:
                args.append("--release")
            res = self.invoke(*args, cwd=proj)
            self.assertEqual(res.returncode, 0, (release, res.stdout, res.stderr))
            run = subprocess.run([str(exe)], cwd=proj, capture_output=True, text=True, timeout=30)
            self.assertEqual(run.returncode, 0, (release, run.stdout, run.stderr))

    def test_fr211_lld_ignore_imported_dllmain(self):
        if os.name != "nt":
            self.skipTest("Windows lld-link xinput check only applies on Windows")
        source = """module main;

extern C fn XInputGetState(dwUserIndex: u32, pState: usize): u32;

fn main() {
    if (false) {
        unsafe {
            discard XInputGetState(0, 0);
        }
    }
    assert(true);
}
"""
        res, _, _ = self.build_and_run(source, release=False, extra_args=["--link-lib=xinput"])
        combined = res.stdout + res.stderr
        self.assertNotIn("skipping imported DllMain", combined, combined)

    def test_fr165_simd_min_max_fast(self):
        source = """module main;

@codegen::noinline
fn min_f32x4(a: f32x4, b: f32x4): f32x4 => a.min_fast(b);

@codegen::noinline
fn max_f32x4(a: f32x4, b: f32x4): f32x4 => a.max_fast(b);

@codegen::noinline
fn min_f64x2(a: f64x2, b: f64x2): f64x2 => a.min_fast(b);

@codegen::noinline
fn max_f64x2(a: f64x2, b: f64x2): f64x2 => a.max_fast(b);

@codegen::noinline
fn min_f32x8(a: f32x8, b: f32x8): f32x8 => a.min_fast(b);

@codegen::noinline
fn max_f32x8(a: f32x8, b: f32x8): f32x8 => a.max_fast(b);

fn main() {
    let a4: f32x4 = [1.0, 5.0, -3.0, 4.0];
    let b4: f32x4 = [2.0, 3.0, -1.0, 4.0];
    let lo4 = min_f32x4(a4, b4).to_array();
    let hi4 = max_f32x4(a4, b4).to_array();
    assert(lo4[0] == 1.0 && lo4[1] == 3.0 && lo4[2] == -3.0 && lo4[3] == 4.0);
    assert(hi4[0] == 2.0 && hi4[1] == 5.0 && hi4[2] == -1.0 && hi4[3] == 4.0);

    let a2: f64x2 = [10.5, -2.25];
    let b2: f64x2 = [7.5, 1.25];
    let lo2 = min_f64x2(a2, b2).to_array();
    let hi2 = max_f64x2(a2, b2).to_array();
    assert(lo2[0] == 7.5 && lo2[1] == -2.25);
    assert(hi2[0] == 10.5 && hi2[1] == 1.25);

    let a8: f32x8 = [0.0, 9.0, -5.0, 2.0, 8.0, -1.0, 3.0, 6.0];
    let b8: f32x8 = [1.0, 4.0, -2.0, 7.0, 5.0, -4.0, 3.0, 10.0];
    let lo8 = min_f32x8(a8, b8).to_array();
    let hi8 = max_f32x8(a8, b8).to_array();
    assert(lo8[0] == 0.0 && lo8[1] == 4.0 && lo8[2] == -5.0 && lo8[3] == 2.0);
    assert(lo8[4] == 5.0 && lo8[5] == -4.0 && lo8[6] == 3.0 && lo8[7] == 6.0);
    assert(hi8[0] == 1.0 && hi8[1] == 9.0 && hi8[2] == -2.0 && hi8[3] == 7.0);
    assert(hi8[4] == 8.0 && hi8[5] == -1.0 && hi8[6] == 3.0 && hi8[7] == 10.0);
}
"""
        _, _, ir_text = self.build_and_run(source, release=False, emit_llvm=True)
        for name, pred in (
            ("min_f32x4", "olt"),
            ("max_f32x4", "ogt"),
            ("min_f64x2", "olt"),
            ("max_f64x2", "ogt"),
            ("min_f32x8", "olt"),
            ("max_f32x8", "ogt"),
        ):
            body = extract_llvm_define(ir_text, name)
            self.assertRegex(body, rf"\bfcmp\s+{pred}\b", body)
            self.assertIn("select ", body, body)
            self.assertNotIn("minimumnum", body, body)
            self.assertNotIn("maximumnum", body, body)

        self.build_and_run(source, release=True)
        self.check_err(
            "module main;\nfn main() { let a: i32x4 = [1, 2, 3, 4]; let r = a.min_fast(a); }\n",
            "E0102",
        )
        self.check_err(
            "module main;\nfn main() { let a: i32x4 = [1, 2, 3, 4]; let r = a.max_fast(a); }\n",
            "E0102",
        )

    def test_fr166_simd_to_bitmask(self):
        source = """module main;

fn main() {
    let f4: f32x4 = [1.0, 2.0, 3.0, 4.0];
    let b4: u64 = f4.lanes_gt(f32x4::splat(2.5)).to_bitmask();
    assert(b4 == 12);

    let m4: i32x4 = [-1, 0, 5, -42];
    let mb4: u64 = m4.to_bitmask();
    assert(mb4 == 9);

    let m8: i32x8 = [-1, 2, 0, -3, -4, 7, -8, 1];
    let mb8: u64 = m8.to_bitmask();
    assert(mb8 == 0b01011001);

    let m16: i8x16 = [
        -1, 0, 1, -2,
        127, -128, 0, -1,
        -1, -1, 0, 0,
        5, -5, 0, -1
    ];
    let mb16: u64 = m16.to_bitmask();
    assert(mb16 == 0b1010001110101001);
}
"""
        self.build_and_run(source, release=False)
        self.build_and_run(source, release=True)
        self.check_err(
            "module main;\nfn main() { let a: f32x4 = [1.0, 2.0, 3.0, 4.0]; let r = a.to_bitmask(); }\n",
            "E0102",
        )


if __name__ == "__main__":
    COMPILER = Path(sys.argv.pop(1)).resolve(strict=True)
    unittest.main()
