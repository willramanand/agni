"""Regression tests for Fable Language Ergonomics Compiler Batch 1 (P0-4, P1-1, P1-2, P1-7, P2-10).

Usage:
  python -I tests/test_fable_lang_ergonomics_1.py [<agni>] [-v]
"""

from __future__ import annotations

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
from agni_tool import unittest_agni

HERE = Path(__file__).resolve().parent
REPO = HERE.parent
EXE = ".exe" if os.name == "nt" else ""


AGNI = unittest_agni()


def base_env() -> dict[str, str]:
    env = os.environ.copy()
    env.setdefault("CRUX_STDLIB_DIR", str(REPO / "stdlib"))
    if "AGNI_INTERNAL_VENDOR_ROOT" not in env:
        for cand in (
            REPO / "build-release" / "vendor-stage",
            REPO.parent / "cairn" / "build-release" / "vendor-stage",
        ):
            if cand.is_dir():
                env["AGNI_INTERNAL_VENDOR_ROOT"] = str(cand)
                break
    return env


def run_agni(args: list[str], cwd: Path) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [str(AGNI), *args],
        cwd=cwd,
        env=base_env(),
        capture_output=True,
        text=True,
        timeout=120,
    )


class FableLangErgonomicsBatch1Tests(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = Path(tempfile.mkdtemp(prefix="fable_erg1_"))

    def tearDown(self) -> None:
        import shutil

        shutil.rmtree(self.tmp, ignore_errors=True)

    def _compile_and_run(self, name: str, src_text: str, expect_exit: int = 0) -> None:
        src = self.tmp / f"{name}.agni"
        src.write_text(src_text, encoding="utf-8")
        for opt_flags, tag in (([], "dbg"), (["--release"], "rel")):
            out = self.tmp / f"{name}_{tag}{EXE}"
            res = run_agni(["build", *opt_flags, str(src), "-o", str(out)], self.tmp)
            self.assertEqual(res.returncode, 0, f"{name} ({tag}) failed:\n{res.stdout}\n{res.stderr}")
            run_r = subprocess.run([str(out)], capture_output=True, text=True, timeout=30)
            self.assertEqual(
                run_r.returncode,
                expect_exit,
                f"{name} ({tag}) exit mismatch: got {run_r.returncode}, stderr={run_r.stderr}",
            )

    def _expect_check_error(
        self,
        name: str,
        src_text: str,
        code: str | None = None,
        extra_args: list[str] | None = None,
    ) -> list[dict]:
        src = self.tmp / f"{name}.agni"
        src.write_text(src_text, encoding="utf-8")
        res = run_agni(["check", *(extra_args or []), "--format", "json", str(src)], self.tmp)
        self.assertNotEqual(res.returncode, 0, f"{name} unexpectedly succeeded:\n{res.stdout}\n{res.stderr}")
        diags = json.loads(res.stdout)["diagnostics"]
        self.assertTrue(diags, f"{name} produced no diagnostics")
        if code is not None:
            self.assertTrue(
                any(d["code"] == code for d in diags),
                f"{name} missing {code} in {diags}",
            )
        return diags

    def _expect_build_error(self, name: str, src_text: str, code: str | None = None) -> None:
        src = self.tmp / f"{name}.agni"
        src.write_text(src_text, encoding="utf-8")
        out = self.tmp / f"{name}{EXE}"
        res = run_agni(["build", "--format", "json", str(src), "-o", str(out)], self.tmp)
        self.assertNotEqual(res.returncode, 0, f"{name} build unexpectedly succeeded:\n{res.stdout}\n{res.stderr}")
        combined = res.stdout + "\n" + res.stderr
        if code is not None:
            self.assertIn(code, combined, f"{name} missing {code} in {combined}")

    def test_p0_4_meta_field_has_default_and_default(self) -> None:
        src = r'''module main;

import std::meta;

pub interface ToU32 {
    fn to_u32(self: &Self): u32;
}

u8 impl ToU32;
pub fn u8.to_u32(self: &Self): u32 { return *self as u32; }
u16 impl ToU32;
pub fn u16.to_u32(self: &Self): u32 { return *self as u32; }
u32 impl ToU32;
pub fn u32.to_u32(self: &Self): u32 { return *self; }
i32 impl ToU32;
pub fn i32.to_u32(self: &Self): u32 { return *self as u32; }
bool impl ToU32;
pub fn bool.to_u32(self: &Self): u32 { return if *self { 1 } else { 0 }; }

pub struct ServerCfg impl Copy {
    pub retries: u8 = 3;
    pub port: u16 = 8080;
    pub tls: bool;
}

pub struct MetricsCfg impl Copy {
    pub count: u32 = 7;
    pub limit: i32;
}

pub enum Tag {
    Empty,
    Num { val: i32 },
}

const fn count_defaults<T: meta::Record>(): usize {
    var total: usize = 0;
    const for (f in meta::fields<T>()) {
        if (f.has_default()) {
            total += 1;
        }
    }
    return total;
}

const fn default_u16_size(): usize {
    var total: usize = 0;
    const for <F: ToU32> (f in meta::fields<ServerCfg>()) {
        if (f.has_default() && f.is<u16>()) {
            let _v: F = f.default();
            total += size_of<F>();
        }
    }
    return total;
}

fn check_variant_has_no_defaults(): usize {
    var hits: usize = 0;
    const for (v in meta::variants<Tag>()) {
        const for (f in v.fields()) {
            if (f.has_default()) {
                hits += 1;
            }
        }
    }
    return hits;
}

fn main(): i32 {
    static_assert(count_defaults<ServerCfg>() == 2, "expected 2 defaults on ServerCfg");
    static_assert(default_u16_size() == 2, "expected u16 default size 2 in const fn");
    static_assert(count_defaults<MetricsCfg>() == 1, "expected 1 default on MetricsCfg");

    var cfg_sum: u32 = 0;
    const for <F: ToU32> (f in meta::fields<ServerCfg>()) {
        if (f.has_default()) {
            let v: F = f.default();
            cfg_sum += v.to_u32();
        }
    }
    var g_count: u32 = 0;
    const for <F: ToU32> (f in meta::fields<MetricsCfg>()) {
        if (f.has_default()) {
            let v: F = f.default();
            g_count += v.to_u32();
        }
    }
    if (cfg_sum != 8083 || g_count != 7) {
        return 1;
    }
    if (check_variant_has_no_defaults() != 0) {
        return 2;
    }
    return 0;
}
'''
        self._compile_and_run("p0_4_ok", src, expect_exit=0)

        bad_no_default = r'''module main;
import std::meta;
struct S { pub a: i32 = 1; pub b: i32; }
fn main(): i32 {
    const for (f in meta::fields<S>()) {
        let _x = f.default();
    }
    return 0;
}
'''
        self._expect_build_error("p0_4_bad_build", bad_no_default, code="E0102")

        bad_no_default_const = r'''module main;
import std::meta;
struct S { pub a: i32 = 1; pub b: i32; }
const fn check_s(): i32 {
    const for (f in meta::fields<S>()) {
        let _x = f.default();
    }
    return 0;
}
fn main(): i32 {
    static_assert(check_s() == 0, "should fail");
    return 0;
}
'''
        self._expect_check_error("p0_4_bad_const", bad_no_default_const, code="E0835")

    def test_p1_1_indexing_widening_and_range_contextual_typing(self) -> None:
        src = r'''module main;

import std::ops::Index;

struct Table impl Index {
    data: i32[8];
}
type Table.Output = i32;
fn Table.index(self: &Self, idx: usize): &i32 from self {
    return &self.data[idx];
}

fn fn_i32(x: i32): usize {
    return x as usize;
}

fn sum_slice(s: Slice<i32>, a: u8, b: u16): i32 {
    let part = &s[a..b];
    return part[0] + s[b];
}

fn main(): i32 {
    var raw: i32[8] = [0; 8];
    for (i in 0..8) {
        raw[i] = (i * 2) as i32;
    }
    for (i in 0..=7) {
        raw[i] = raw[i] + 1;
    }
    var fn_idx_sum: i32 = 0;
    for (i in 0..4) {
        fn_idx_sum += raw[fn_i32(i)];
    }

    let i8u: u8 = 1;
    let i16u: u16 = 3;
    let i32u: u32 = 7;
    let tbl = Table { data: raw };

    let total = raw[i8u] + raw[i16u] + tbl[i32u] + sum_slice(&raw[..], i8u, i16u);
    // raw = [1, 3, 5, 7, 9, 11, 13, 15]
    // raw[1]=3, raw[3]=7, tbl[7]=15, part[0]=raw[1]=3, s[3]=7 => 35
    if (total != 35 || fn_idx_sum != 16) {
        return 1;
    }
    return 0;
}
'''
        self._compile_and_run("p1_1_ok", src, expect_exit=0)

        bad_signed = r'''module main;
fn main(): i32 {
    let a: i32[4] = [1, 2, 3, 4];
    let idx: i32 = 1;
    return a[idx];
}
'''
        self._expect_check_error("p1_1_signed_idx", bad_signed, code="E0102")

        bad_u64_idx = r'''module main;
fn main(): i32 {
    let a: i32[4] = [1, 2, 3, 4];
    let x: u64 = 1;
    return a[x];
}
'''
        self._expect_check_error("p1_1_u64_idx_no_widen", bad_u64_idx, code="E0102")

        bad_oob = r'''module main;
const IDX: u32 = 9;
fn main(): i32 {
    let a: i32[4] = [1, 2, 3, 4];
    return a[IDX];
}
'''
        self._expect_check_error("p1_1_oob", bad_oob, code="E0501")

    def test_range_indexing_loop_local_values(self) -> None:
        self._compile_and_run("range_local", r'''module main;
fn signed(i: i32): i32 { return i; }
fn main(): i32 {
    let items: i32[3] = [11, 13, 17];
    var total: i32 = 0;
    for (i in 0..2) {
        let view = &items[..];
        total += view[0] + signed(i);
    }
    for (i in 0..=1) {
        let view = &items[..];
        total += view[i + 1];
    }
    return total;
}
''', expect_exit=53)
        self._expect_check_error("range_missing", r'''module main;
fn main() {
    for (i in 0..2) {
        discard missing[i];
    }
}
''', code="E0100")

    def test_range_indexing_pattern_bindings(self) -> None:
        self._compile_and_run("range_patterns", r'''module main;
enum Message {
    Pair { values: i32[2] },
    Empty,
}

fn main(): i32 {
    var total: i32 = 0;
    for (i in 0..2) {
        let pair: i32[2]? = [3, 4];
        if let view = pair {
            total += view[i];
        }
    }
    for (i in 0..2) {
        let msg = Message.Pair { values: [5, 6] };
        match msg {
            .Pair { values: view } => { total += view[i]; },
            .Empty => { return 1; },
        }
    }
    return total;
}
''', expect_exit=18)

    def test_p1_2_auto_deref_indexing_call_and_raw_pointers(self) -> None:
        src = r'''module main;

import std::ops::Index;
import std::ops::IndexMut;
import std::ops::Deref;

struct Pairs impl Index, IndexMut {
    vals: i32[4];
}
type Pairs.Output = i32;
fn Pairs.index(self: &Self, idx: usize): &i32 from self {
    return &self.vals[idx];
}
fn Pairs.index_mut(self: &mut Self, idx: usize): &mut i32 from self {
    return &mut self.vals[idx];
}

struct DerefBox impl Deref {
    inner: Pairs;
}
type DerefBox.Target = Pairs;
fn DerefBox.deref(self: &Self): &Pairs from self {
    return &self.inner;
}

struct ArrBox impl Deref {
    items: i32[2];
}
type ArrBox.Target = i32[2];
fn ArrBox.deref(self: &Self): &i32[2] from self {
    return &self.items;
}

struct Client {
    pub closed: bool;
    pub count: i32;
}
fn Client.bump(self: &mut Self, delta: i32): i32 {
    self.count += delta;
    return self.count;
}
fn Client.read_count(self: &Self): i32 {
    return self.count;
}

ref struct RefHolder {
    pub view: &i32;
    pub len: i32;
}
fn RefHolder.read_val(self: &Self): i32 {
    return *self.view + self.len;
}

fn add2(a: i32, b: i32): i32 {
    return a + b;
}

fn call_ref_iface(f: &Fn(i32, i32): i32, a: i32, b: i32): i32 {
    let rf: & &Fn(i32, i32): i32 = &f;
    return f(a, b) + rf(a, b);
}

fn call_mut_ref_iface(f: &mut FnMut(i32, i32): i32, a: i32, b: i32): i32 {
    return f(a, b);
}

fn main(): i32 {
    // 1. Indexing through &T / &mut T / Deref
    var p = Pairs { vals: [10, 20, 30, 40] };
    let rp: &Pairs = &p;
    if (rp[1] != 20) { return 1; }
    let rmp: &mut Pairs = &mut p;
    rmp[2] = 33;
    if (rmp[2] != 33) { return 2; }
    let bx = DerefBox { inner: p };
    if (bx[2] != 33) { return 3; }
    let ab = ArrBox { items: [7, 8] };
    if (ab[0] + ab[1] != 15) { return 4; }

    // 2. Calling through &Fn / &mut Fn / &fn(...)
    let fn_ptr: fn(i32, i32): i32 = add2;
    let ref_fn: &fn(i32, i32): i32 = &fn_ptr;
    if (ref_fn(3, 4) != 7) { return 5; }
    var mut_fn = add2;
    let mref_fn: &mut fn(i32, i32): i32 = &mut mut_fn;
    if (mref_fn(5, 6) != 11) { return 6; }
    let bias: i32 = 2;
    let c1 = fn(a: i32, b: i32): i32 => a + b + bias;
    if (call_ref_iface(&c1, 1, 2) != 10) { return 7; }
    var acc: i32 = 0;
    var c2 = fn(a: i32, b: i32): i32 { acc += a + b; return acc; };
    if (call_mut_ref_iface(&mut c2, 4, 5) != 9 || acc != 9) { return 8; }

    // 3. Raw pointer auto-deref for fields & methods inside unsafe, pointer methods still safe
    var cl = Client { closed: false, count: 10 };
    let raw: Client* = &raw mut cl;
    if (raw.addr() == 0) { return 9; }
    var got: i32 = 0;
    unsafe {
        raw.closed = true;
        got = raw.bump(5);
        let craw: const Client* = &raw cl;
        if (!craw.closed || craw.read_count() != 15) {
            return 10;
        }
    }
    if (!cl.closed || got != 15) { return 11; }
    let sl: Slice<i32> = &p.vals[..];
    let rsl: &Slice<i32> = &sl;
    if ((*rsl)[1] != 20) { return 12; }
    let base_v: i32 = 77;
    let rh = RefHolder { view: &base_v, len: 5 };
    let prh: const RefHolder* = &raw rh;
    unsafe {
        if (prh.len != 5 || prh.read_val() != 82) { return 13; }
    }
    return 0;
}
'''
        self._compile_and_run("p1_2_ok", src, expect_exit=0)

        bad_field_safe = r'''module main;
struct Cl { pub closed: bool; }
fn main(): i32 {
    var c = Cl { closed: false };
    let p: Cl* = &raw mut c;
    return if p.closed { 1 } else { 0 };
}
'''
        self._expect_check_error("p1_2_field_outside_unsafe", bad_field_safe, code="E0830")

        bad_method_safe = r'''module main;
struct Cl { pub v: i32; }
fn Cl.get(self: &Self): i32 { return self.v; }
fn main(): i32 {
    let c = Cl { v: 1 };
    let p: const Cl* = &raw c;
    return p.get();
}
'''
        self._expect_check_error("p1_2_method_outside_unsafe", bad_method_safe, code="E0830")

        bad_const_write = r'''module main;
struct Cl { pub closed: bool; }
fn main(): i32 {
    let c = Cl { closed: false };
    let p: const Cl* = &raw c;
    unsafe {
        p.closed = true;
    }
    return 0;
}
'''
        self._expect_check_error("p1_2_const_ptr_write", bad_const_write, code="E0104")

        bad_ptr_index = r'''module main;
fn main(): i32 {
    let a: i32[2] = [1, 2];
    let p: const i32[2]* = &raw a;
    unsafe {
        return p[0];
    }
}
'''
        self._expect_check_error("p1_2_ptr_index", bad_ptr_index, code="E0830")

        bad_raw_by_val_borrow = r'''module main;
ref struct Holder { pub view: &i32; }
fn Holder.consume(self: Self): i32 { return *self.view; }
fn main(): i32 {
    let x: i32 = 5;
    let h = Holder { view: &x };
    let p: const Holder* = &raw h;
    unsafe {
        return p.consume();
    }
}
'''
        self._expect_check_error("p1_2_raw_by_val_borrow", bad_raw_by_val_borrow, code="E0102")

    def test_p1_7_enum_variant_or_patterns(self) -> None:
        src = r'''module main;

enum Blend {
    Zero,
    One,
    Src1Color,
    OneMinusSrc1Color,
}

interface DefaultOrMatcher {
    fn is_dual_default(self: &Self): bool {
        return match (Blend.Src1Color) {
            .Src1Color | .OneMinusSrc1Color => true,
            .Zero | .One => false,
        };
    }
}

struct BlendHarness impl DefaultOrMatcher {
    pub dummy: i32;
}

enum Msg {
    Pair { x: i32, y: i32 },
    Swapped { y: i32, x: i32 },
    Empty,
}

fn is_dual_src(b: Blend): bool {
    return match (b) {
        .Src1Color | .OneMinusSrc1Color => true,
        .Zero | .One => false,
    };
}

fn extract_msg(m: Msg, flag: bool): i32 {
    return match (m) {
        .Pair { x, y } | .Swapped { y, x } if flag => x * 10 + y,
        .Pair { x, y: _ } | .Swapped { y: _, x } => x,
        .Empty => -1,
    };
}

fn unwrap_both(r: Result<i32, i32>): i32 {
    return match (r) {
        ok(v) | err(v) => v,
    };
}

fn main(): i32 {
    if (!is_dual_src(Blend.Src1Color) || !is_dual_src(Blend.OneMinusSrc1Color)) {
        return 1;
    }
    if (is_dual_src(Blend.Zero) || is_dual_src(Blend.One)) {
        return 2;
    }
    if (extract_msg(Msg.Pair { x: 2, y: 3 }, true) != 23) {
        return 3;
    }
    if (extract_msg(Msg.Swapped { y: 5, x: 4 }, true) != 45) {
        return 4;
    }
    if (extract_msg(Msg.Swapped { y: 5, x: 4 }, false) != 4) {
        return 5;
    }
    if (extract_msg(Msg.Empty, true) != -1) {
        return 6;
    }
    if (unwrap_both(ok(9)) != 9 || unwrap_both(err(12)) != 12) {
        return 7;
    }
    let bh = BlendHarness { dummy: 0 };
    if (!bh.is_dual_default()) {
        return 9;
    }
    if let .Zero | .One = Blend.One {
        return 0;
    }
    return 8;
}
'''
        self._compile_and_run("p1_7_ok", src, expect_exit=0)

        bad_names = r'''module main;
enum E { A { x: i32 }, B { y: i32 } }
fn f(e: E): i32 {
    return match (e) {
        .A { x } | .B { y } => 1,
    };
}
fn main(): i32 { return 0; }
'''
        self._expect_check_error("p1_7_bad_names", bad_names, code="E0102")

        bad_missing_bind = r'''module main;
enum E { A { x: i32 }, B }
fn f(e: E): i32 {
    return match (e) {
        .A { x } | .B => 1,
    };
}
fn main(): i32 { return 0; }
'''
        self._expect_check_error("p1_7_missing_bind", bad_missing_bind, code="E0102")

        bad_types = r'''module main;
enum E { A { v: i32 }, B { v: f64 } }
fn f(e: E): i32 {
    return match (e) {
        .A { v } | .B { v } => 1,
    };
}
fn main(): i32 { return 0; }
'''
        self._expect_check_error("p1_7_bad_types", bad_types, code="E0102")

        bad_dup = r'''module main;
enum E { A, B }
fn f(e: E): i32 {
    return match (e) {
        .A | .A => 1,
        .B => 2,
    };
}
fn main(): i32 { return 0; }
'''
        self._expect_check_error("p1_7_dup", bad_dup, code="E0311")

        bad_wild = r'''module main;
enum E { A, B }
fn f(e: E): i32 {
    return match (e) {
        .A | _ => 1,
    };
}
fn main(): i32 { return 0; }
'''
        self._expect_check_error("p1_7_wild", bad_wild, code="E0003")

    def test_p2_10_w0928_diverging_and_err_mapping_arms(self) -> None:
        clean_src = self.tmp / "p2_10_clean.agni"
        clean_src.write_text(
            r'''module main;

import std::process;

fn work(ok_flag: bool): i32 fails i32 {
    if (ok_flag) {
        return ok(7);
    }
    return err(4);
}

fn propagate_block(flag: bool): i32 fails i32 {
    match (work(flag)) {
        ok(v) => { return ok(v); },
        err(_) => { return err(99); },
    }
}

fn map_err_expr(flag: bool): Result<i32, i32> {
    return match (work(flag)) {
        ok(v) => ok(v),
        err(_) => err(42),
    };
}

fn loop_break_continue(flag: bool): i32 {
    var i: i32 = 0;
    while (i < 2) {
        i += 1;
        match (work(flag)) {
            ok(_) => { continue; },
            err(_) => { break; },
        }
    }
    return i;
}

fn panic_arm(flag: bool): i32 {
    return match (work(flag)) {
        ok(v) => v,
        err(_) => process::exit(1),
    };
}

fn main(): i32 {
    discard propagate_block(true);
    discard map_err_expr(false);
    if (loop_break_continue(true) != 2) {
        return 1;
    }
    if (false && panic_arm(true) < 0) {
        return 2;
    }
    return 0;
}
''',
            encoding="utf-8",
        )
        res = run_agni(["check", "--lint", "--deny-warnings", "--format", "json", str(clean_src)], self.tmp)
        self.assertEqual(res.returncode, 0, f"unexpected lint/warning:\n{res.stdout}\n{res.stderr}")
        diags = json.loads(res.stdout)["diagnostics"]
        w928 = [d for d in diags if d["code"] == "W0928"]
        self.assertEqual(w928, [], f"expected zero W0928 warnings, got {w928}")

        swallow_src = self.tmp / "p2_10_swallow.agni"
        swallow_src.write_text(
            r'''module main;
fn work(): i32 fails i32 { return err(1); }
fn main(): i32 {
    return match (work()) {
        ok(v) => v,
        err(_) => 0,
    };
}
''',
            encoding="utf-8",
        )
        res_bad = run_agni(["check", "--lint", "--format", "json", str(swallow_src)], self.tmp)
        self.assertEqual(res_bad.returncode, 0, res_bad.stdout + res_bad.stderr)
        diags_bad = json.loads(res_bad.stdout)["diagnostics"]
        self.assertTrue(any(d["code"] == "W0928" for d in diags_bad), f"expected W0928 in {diags_bad}")


if __name__ == "__main__":
    unittest.main()
