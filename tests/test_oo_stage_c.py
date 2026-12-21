"""Stage C executable and compile-fail tests (Edition 3 §3.1, C01-C03)."""
import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

AGNI_EXE = Path(sys.argv[1]).resolve()
WORK_ROOT = Path(sys.argv[2]).resolve()
WORK_ROOT.mkdir(parents=True, exist_ok=True)
ENV_BASE = {
    "AGNI_DAEMON": "off",
    "AGNI_COLOR": "never",
    "AGNI_DIAGNOSTIC_STYLE": "plain",
    "AGNI_STD_CACHE": "off",
}


def run_cmd(exe, *args, cwd=None, env=None, expected=0):
    merged = {k: v for k, v in os.environ.items() if k not in {"AGNI_BUILD_DIR", "AGNI_CACHE_DIR"}}
    merged.update(ENV_BASE)
    if env:
        merged.update(env)
    proc = subprocess.run(
        [str(exe), *(str(a) for a in args)],
        cwd=str(cwd) if cwd else None,
        env=merged,
        capture_output=True,
        text=True,
    )
    if expected is not None:
        assert proc.returncode == expected, (
            f"{Path(exe).name} {' '.join(str(a) for a in args)} exited {proc.returncode} "
            f"(expected {expected}):\nSTDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}"
        )
    return proc


class OoStageCTests(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="agni-oo-c-", dir=str(WORK_ROOT)))
        self.cache = self.tmp / "cache"

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def write_file(self, rel, text):
        p = self.tmp / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(text, encoding="utf-8")
        return p

    def check_ok(self, src, extra=()):
        return run_cmd(
            AGNI_EXE,
            "check",
            src,
            "--language=2026",
            "--cache-root",
            self.cache,
            *extra,
            expected=0,
        )

    def check_fail(self, src, extra=(), code=None, contains=None):
        proc = run_cmd(
            AGNI_EXE,
            "check",
            src,
            "--language=2026",
            "--cache-root",
            self.cache,
            *extra,
            expected=1,
        )
        if code is not None:
            self.assertIn(f"error {code}:", proc.stderr)
        if contains is not None:
            self.assertIn(contains, proc.stderr)
        return proc

    def check_fail_json(self, src, extra=()):
        proc = run_cmd(
            AGNI_EXE,
            "check",
            src,
            "--language=2026",
            "--cache-root",
            self.cache,
            "--format",
            "json",
            *extra,
            expected=1,
        )
        return json.loads(proc.stdout)

    def build_and_run(self, src, extra=(), expected_rc=0):
        exe = self.tmp / (src.stem + (".exe" if os.name == "nt" else ""))
        run_cmd(
            AGNI_EXE,
            "build",
            src,
            "--language=2026",
            "--cache-root",
            self.cache,
            "-o",
            exe,
            *extra,
            expected=0,
        )
        return run_cmd(exe, cwd=self.tmp, expected=expected_rc)

    # C01: colon conformance headers on ordinary structs, generic structs, and native enums;
    # legacy `impl` header rejected in Beta2026; missing requirement fails.
    def test_c01_struct_generic_enum_colon_conformance(self):
        src = self.write_file(
            "c01_ok.agni",
            """module c01_ok;
interface Drawable {
    fn draw(): i32;
}
interface Debug {
    fn tag(): i32;
}
interface Score {
    fn score(): i32;
}

struct Sprite: Drawable, Debug {
    id: i32;
}
fn Sprite.draw(): i32 { return self.id * 2; }
fn Sprite.tag(): i32 { return self.id + 10; }

struct Holder<T: Score>: Score {
    item: T;
}
fn Holder.score(): i32 { return self.item.score() + 1; }

struct Token: Score {
    points: i32;
}
fn Token.score(): i32 { return self.points; }

enum Shape: Drawable {
    dot,
    bar { len: i32 },
}
fn Shape.draw(): i32 {
    match (*self) {
        Shape::dot => { return 1; }
        Shape::bar { len } => { return len; }
    }
}

fn render<T: Drawable>(x: &T): i32 { return x.draw(); }
fn inspect<T: Debug>(x: &T): i32 { return x.tag(); }
fn total<T: Score>(x: &T): i32 { return x.score(); }

fn main(): i32 {
    let sp = Sprite { id: 5 };
    let h = Holder<Token> { item: Token { points: 8 } };
    let s1 = Shape::dot;
    let s2 = Shape::bar { len: 4 };
    if (render<Sprite>(&sp) != 10) { return 1; }
    if (inspect<Sprite>(&sp) != 15) { return 2; }
    if (total<Holder<Token>>(&h) != 9) { return 3; }
    if (render<Shape>(&s1) != 1) { return 4; }
    if (render<Shape>(&s2) != 4) { return 5; }
    return 0;
}
""",
        )
        self.build_and_run(src, expected_rc=0)

    def test_c01_missing_requirement_fails(self):
        src = self.write_file(
            "c01_missing.agni",
            """module c01_missing;
interface Drawable {
    fn draw(): i32;
}
struct Broken: Drawable {
    x: i32;
}
fn main(): i32 { return 0; }
""",
        )
        self.check_fail(src, code="E0412", contains="missing method 'draw'")

    def test_c01_rejects_legacy_impl_on_struct_and_enum_in_2026(self):
        bad_struct = self.write_file(
            "c01_legacy_struct.agni",
            """module c01_legacy_struct;
interface I { fn v(): i32; }
struct S impl I { x: i32; }
fn S.v(): i32 { return self.x; }
fn main(): i32 { return 0; }
""",
        )
        self.check_fail(bad_struct, code="E0003", contains="use ':', not 'impl'")

        bad_enum = self.write_file(
            "c01_legacy_enum.agni",
            """module c01_legacy_enum;
interface I { fn v(): i32; }
enum E impl I { a, b }
fn E.v(): i32 { return 0; }
fn main(): i32 { return 0; }
""",
        )
        self.check_fail(bad_enum, code="E0003", contains="use ':', not 'impl'")

    # C02: backed native enums, single-colon repr and type alias repr, C enums (explicit & default repr),
    # discriminants, size_of/align_of, match baseline, and diagnostic span at invalid name.
    def test_c02_backed_native_and_c_enums(self):
        src = self.write_file(
            "c02_ok.agni",
            """module c02_ok;
import std::memory;

interface Hash {
    fn hash(): u64;
}

enum MsgId: u16 impl Hash {
    hello = 1,
    bye = 7,
}
fn MsgId.hash(): u64 { return self.raw() as u64; }

enum Code: u16 {
    ok = 0,
    err = 1,
}

type RawId = u16;
enum Tag: RawId {
    a = 1,
    b = 3,
}

c enum Color: u32 impl Hash {
    red = 2,
    green = 9,
}
fn Color.hash(): u64 { return self.raw() as u64; }

c enum Flag impl Hash {
    a = 0,
    b = 1,
}
fn Flag.hash(): u64 { return self.raw() as u64; }

fn msg_value(m: MsgId): i32 {
    match (m) {
        MsgId::hello => { return 10; }
        MsgId::bye => { return 20; }
    }
}

fn code_value(c: Code): i32 {
    match (c) {
        Code::ok => { return 0; }
        Code::err => { return 5; }
    }
}

fn main(): i32 {
    let m = MsgId::hello;
    let m2 = MsgId::bye;
    if (m.raw() != 1 || m2.raw() != 7) { return 1; }
    if (m.hash() != 1 || m2.hash() != 7) { return 2; }
    if (msg_value(m) != 10 || msg_value(m2) != 20) { return 3; }
    if (memory::size_of<MsgId>() != memory::size_of<u16>()) { return 4; }
    if (memory::align_of<MsgId>() != memory::align_of<u16>()) { return 5; }

    let cd = Code::err;
    if (cd.raw() != 1 || code_value(cd) != 5) { return 6; }
    if (memory::size_of<Code>() != memory::size_of<u16>()) { return 7; }
    if (memory::align_of<Code>() != memory::align_of<u16>()) { return 8; }

    let t = Tag::b;
    if (t.raw() != 3) { return 9; }
    if (memory::size_of<Tag>() != memory::size_of<u16>()) { return 10; }
    if (memory::align_of<Tag>() != memory::align_of<u16>()) { return 11; }

    let col = Color::green;
    if (col.raw() != 9 || col.hash() != 9) { return 12; }
    if (memory::size_of<Color>() != memory::size_of<u32>()) { return 13; }
    if (memory::align_of<Color>() != memory::align_of<u32>()) { return 14; }

    let fa = Flag::a;
    let fb = Flag::b;
    if (fa.raw() != 0 || fb.raw() != 1) { return 15; }
    if (fa.hash() != 0 || fb.hash() != 1) { return 16; }
    if (memory::size_of<Flag>() != memory::size_of<c_int>()) { return 17; }
    if (memory::align_of<Flag>() != memory::align_of<c_int>()) { return 18; }
    return 0;
}
""",
        )
        self.build_and_run(src, expected_rc=0)

    def test_c02_single_colon_invalid_name_diagnosed_at_name(self):
        src = self.write_file(
            "c02_bad_name.agni",
            """module c02_bad_name;
enum Bad: NoSuchName {
    one = 1,
}
fn main(): i32 { return 0; }
""",
        )
        report = self.check_fail_json(src)
        diags = report.get("diagnostics", [])
        self.assertGreaterEqual(len(diags), 1)
        # Span column must point at `NoSuchName` (line 2, col 11), not `enum` (col 1) or `:` (col 9).
        span = diags[0]["primary_span"]
        self.assertEqual(span["start_line"], 2)
        self.assertEqual(span["start_column"], 11)

    # C03: standalone, foreign-type, conditional, unsafe, negative, contradictory, coherence/visibility.
    def test_c03_standalone_foreign_and_conditional_conformances(self):
        src = self.write_file(
            "c03_ok.agni",
            """module c03_ok;
interface Show {
    fn code(): u32;
}
interface Eq {
    fn eq(other: &Self): bool;
}

u32 impl Show;
fn u32.code(): u32 { return *self; }

i32 impl Eq;
fn i32.eq(other: &i32): bool { return *self == *other; }

struct Box<T> {
    val: T;
}
Box<T: Eq> impl Eq;
fn Box<T: Eq>.eq(other: &Box<T>): bool {
    return self.val.eq(&other.val);
}

unsafe interface UnsafeI {
    fn mark(): i32;
}
struct Raw: unsafe UnsafeI {
    v: i32;
}
fn Raw.mark(): i32 { return self.v; }

struct Pinned: not Transfer {
    v: i32;
}

fn show_it<T: Show>(x: &T): u32 { return x.code(); }
fn same<T: Eq>(a: &T, b: &T): bool { return a.eq(b); }

fn main(): i32 {
    let n: u32 = 42;
    if (show_it<u32>(&n) != 42) { return 1; }
    let b1 = Box<i32> { val: 7 };
    let b2 = Box<i32> { val: 7 };
    let b3 = Box<i32> { val: 9 };
    if (!same<Box<i32>>(&b1, &b2)) { return 2; }
    if (same<Box<i32>>(&b1, &b3)) { return 3; }
    let r = Raw { v: 13 };
    if (r.mark() != 13) { return 4; }
    let p = Pinned { v: 1 };
    discard move p;
    return 0;
}
""",
        )
        self.build_and_run(src, expected_rc=0)

    def test_c03_negative_marker_blocks_bound_and_contradictory_rejected(self):
        neg_used = self.write_file(
            "c03_neg_used.agni",
            """module c03_neg_used;
struct Pinned: not Transfer {
    v: i32;
}
fn send<T: Transfer>(x: T): T { return move x; }
fn main(): i32 {
    let p = Pinned { v: 1 };
    let q = send<Pinned>(move p);
    discard move q;
    return 0;
}
""",
        )
        self.check_fail(neg_used, code="E0863", contains="opted out of Transfer")

        contra = self.write_file(
            "c03_contra.agni",
            """module c03_contra;
struct Both: Transfer, not Transfer {
    v: i32;
}
fn main(): i32 { return 0; }
""",
        )
        self.check_fail(contra, code="E0863", contains="Transfer")

    def test_c03_coherence_duplicate_and_orphan_rejected(self):
        dup = self.write_file(
            "c03_dup.agni",
            """module c03_dup;
interface Show {
    fn code(): u32;
}
struct Item: Show {
    v: u32;
}
Item impl Show;
fn Item.code(): u32 { return self.v; }
fn main(): i32 { return 0; }
""",
        )
        self.check_fail(dup, code="E0415")

        self.write_file(
            "c03_iface.agni",
            """module c03_iface;
pub interface ExtShow {
    fn code(): u32;
}
""",
        )
        self.write_file(
            "c03_type.agni",
            """module c03_type;
pub struct ExtItem {
    pub v: u32;
}
""",
        )
        orphan = self.write_file(
            "c03_orphan.agni",
            """module c03_orphan;
import c03_iface;
import c03_type;
c03_type::ExtItem impl c03_iface::ExtShow;
fn c03_type::ExtItem.code(): u32 { return self.v; }
fn main(): i32 { return 0; }
""",
        )
        self.check_fail(orphan, extra=("--module-root", self.tmp), code="E0415",
                        contains="must be in the module defining one of its parts")


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0], *sys.argv[3:]], verbosity=2)
