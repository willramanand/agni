"""Regression tests for Kiln Batch 2 P2 items 5 (FR-34/48) and 6 (FR-56)."""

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
        # Fallback for mangled suffixes/prefixes containing name_fragment.
        pattern = re.compile(rf"^define [^\n]*@[^\s(]*{re.escape(name_fragment)}[^\s(]*\(", re.M)
        match = pattern.search(ir_text)
    assert match, f"missing LLVM define matching {name_fragment!r}"
    rest = ir_text[match.start():]
    end = rest.find("\n}\n")
    if end == -1:
        end = rest.find("\n}")
    assert end != -1, f"unterminated LLVM define for {name_fragment!r}"
    return rest[:end + 2]


class KilnBatch2P2Tests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="kiln-b2p2-")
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

    def invoke(self, *args, env_extra=None):
        env = dict(self.env, **(env_extra or {}))
        return subprocess.run(
            [str(COMPILER), *args],
            cwd=self.root,
            env=env,
            capture_output=True,
            text=True,
            timeout=120,
        )

    def check_err(self, source: str, code: str):
        path = self.root / "bad.agni"
        path.write_text(source, encoding="utf-8")
        res = self.invoke("check", str(path), "--cache-root", str(self.root / "cache"))
        self.assertNotEqual(res.returncode, 0, (source, res.stdout, res.stderr))
        self.assertIn(code, res.stdout + res.stderr, (res.stdout, res.stderr))

    def build_and_run(self, source: str, release: bool = False, emit_llvm: bool = False):
        src = self.root / "main.agni"
        exe = self.root / ("main.exe" if os.name == "nt" else "main")
        cache_dir = self.root / ("cache-rel" if release else "cache-dev")
        src.write_text(source, encoding="utf-8")
        args = ["build", str(src), "-o", str(exe), "--cache-root", str(cache_dir)]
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
        return run, ir_text

    def test_fr48_repro_explicit_inline_closure(self):
        source = """module main;

@codegen::inline
fn apply<F: FnMut(usize): void>(count: usize, body: F) {
    var call = move body;
    for (row in 0..count) {
        call(row);
    }
}

fn main() {
    var sum: usize = 0;
    apply(
        4,
        @codegen::inline fn(row: usize) {
            sum += row;
        }
    );
    assert(sum == 6);
}
"""
        self.build_and_run(source, release=True)
        src = self.root / "main.agni"
        fmt = self.invoke("fmt", str(src), "--check")
        self.assertEqual(fmt.returncode, 0, (fmt.stdout, fmt.stderr))

    def test_fr48_large_closure_inlined_explicit_and_implicit(self):
        source = """module main;

@codegen::inline
fn each<F: FnMut(usize): void>(count: usize, body: F) {
    var call = move body;
    for (row in 0..count) {
        call(row);
    }
}

@codegen::noinline
fn run_explicit(n: usize, pos: &mut f32[64], vel: &f32[64], acc: &f32[64], mass: &f32[64], dt: f32): f32 {
    var total: f32 = 0.0;
    each(n, @codegen::inline fn(row: usize) {
        let p = pos[row];
        let v = vel[row] + acc[row] * dt;
        let m = mass[row];
        let next = p + v * dt;
        pos[row] = next;
        total += next * m + v * 0.5 + acc[row] * 0.25;
    });
    return total;
}

@codegen::noinline
fn run_implicit(n: usize, pos: &mut f32[64], vel: &f32[64], acc: &f32[64], mass: &f32[64], dt: f32): f32 {
    var total: f32 = 0.0;
    each(n, fn(row: usize) {
        let p = pos[row];
        let v = vel[row] + acc[row] * dt;
        let m = mass[row];
        let next = p + v * dt;
        pos[row] = next;
        total += next * m + v * 0.5 + acc[row] * 0.25;
    });
    return total;
}

fn main() {
    var p1: f32[64] = [1.0; 64];
    var p2: f32[64] = [1.0; 64];
    let vel: f32[64] = [2.0; 64];
    let acc: f32[64] = [4.0; 64];
    let mass: f32[64] = [3.0; 64];
    let r1 = run_explicit(64, &mut p1, &vel, &acc, &mass, 0.5);
    let r2 = run_implicit(64, &mut p2, &vel, &acc, &mass, 0.5);
    assert(r1 == r2);
    assert(p1[0] == p2[0]);
    assert(p1[63] == p2[63]);
}
"""
        _, ir_text = self.build_and_run(source, release=True, emit_llvm=True)
        for fn_name in ("run_explicit", "run_implicit"):
            body = extract_llvm_define(ir_text, fn_name)
            self.assertNotRegex(body, r"\bcall\b[^\n]*\$closure", body)

    def test_fr48_closure_noinline_and_diagnostics(self):
        source = """module main;

@codegen::inline
fn apply<F: FnMut(usize): void>(count: usize, body: F) {
    var call = move body;
    for (row in 0..count) {
        call(row);
    }
}

fn main() {
    var sum: usize = 0;
    apply(4, @codegen::noinline fn(row: usize) {
        sum += row;
    });
    assert(sum == 6);
}
"""
        _, ir_text = self.build_and_run(source, release=True, emit_llvm=True)
        self.assertRegex(ir_text, r"define[^\n]*\$closure[^\n]*\bnoinline\b|attributes\s+#\d+\s*=\s*\{[^}]*\bnoinline\b")

        self.check_err(
            "module main;\nfn main() { let f = @codegen::inline @codegen::noinline fn(x: i32): i32 => x; }\n",
            "E0803",
        )
        self.check_err(
            "module main;\nfn main() { let f = @codegen::inline @codegen::inline fn(x: i32): i32 => x; }\n",
            "E0803",
        )
        self.check_err(
            "module main;\nfn main() { let f = @codegen::inline(1) fn(x: i32): i32 => x; }\n",
            "E0802",
        )
        self.check_err(
            "module main;\nfn main() { let x = @codegen::inline 123; }\n",
            "E0122",
        )
        self.check_err(
            'module main;\nfn main() { let f = @target::os("linux") fn(x: i32): i32 => x; }\n',
            "E0122",
        )

    def test_fr56_enum64_tag_first_eq(self):
        variants = ",\n    ".join(f"a{i}" for i in range(64))
        source = f"""module main;

import std::meta;
import std::ops;

pub enum Op: Copy, ops::Eq {{
    {variants}
}}

@codegen::noinline
fn same(a: &Op, b: &Op): bool => *a == *b;

fn main() {{
    let first: Op = .a0;
    let mid: Op = .a31;
    let last: Op = .a63;
    assert(meta::enum_tag(&first) == 0);
    assert(meta::enum_tag(&mid) == 31);
    assert(meta::enum_tag(&last) == 63);
    assert(same(&first, &first));
    assert(same(&mid, &mid));
    assert(same(&last, &last));
    assert(!same(&first, &last));
    assert(!same(&mid, &last));
}}
"""
        _, ir_text = self.build_and_run(source, release=True, emit_llvm=True)
        same_ir = extract_llvm_define(ir_text, "same")
        icmps = re.findall(r"\bicmp\b", same_ir)
        branches = re.findall(r"\bbr\b", same_ir)
        self.assertLessEqual(len(icmps), 2, same_ir)
        self.assertLessEqual(len(branches), 1, same_ir)
        self.assertNotIn("switch ", same_ir, same_ir)

    def test_fr56_payload_and_backed_enum_eq(self):
        source = """module main;

import std::meta;
import std::ops;

pub enum Msg: Copy, ops::Eq {
    idle,
    ping { value: i32 },
    pair { a: i32, b: i32 },
    quit
}

pub enum Code: u16 impl Copy, ops::Eq {
    ok = 10,
    fail = 42
}

fn main() {
    let i1: Msg = .idle;
    let i2: Msg = .idle;
    let p1: Msg = .ping { value: 7 };
    let p2: Msg = .ping { value: 7 };
    let p3: Msg = .ping { value: 9 };
    let q1: Msg = .pair { a: 1, b: 2 };
    let q2: Msg = .pair { a: 1, b: 2 };
    let q3: Msg = .pair { a: 1, b: 3 };
    let e: Msg = .quit;

    assert(i1 == i2);
    assert(i1 != e);
    assert(i1 != p1);
    assert(p1 == p2);
    assert(p1 != p3);
    assert(q1 == q2);
    assert(q1 != q3);
    assert(meta::enum_tag(&i1) == 0);
    assert(meta::enum_tag(&p1) == 1);
    assert(meta::enum_tag(&q1) == 2);
    assert(meta::enum_tag(&e) == 3);

    let c1: Code = .ok;
    let c2: Code = .fail;
    assert(meta::enum_tag(&c1) == 10);
    assert(meta::enum_tag(&c2) == 42);
    assert(c1 == .ok);
    assert(c1 != c2);
}
"""
        self.build_and_run(source, release=True)


if __name__ == "__main__":
    COMPILER = Path(sys.argv.pop(1)).resolve(strict=True)
    unittest.main()
