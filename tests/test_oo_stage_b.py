"""Stage B executable, compile-fail, and migrator tests (Edition 3 §§7.1-7.2, 8.1, 9)."""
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
FIXTURES_DIR = Path(__file__).resolve().parent / "fixtures" / "oo_baseline"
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


class OoStageBTests(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="agni-oo-b-", dir=str(WORK_ROOT)))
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

    def check_fail(self, src, extra=()):
        return run_cmd(
            AGNI_EXE,
            "check",
            src,
            "--language=2026",
            "--cache-root",
            self.cache,
            *extra,
            expected=1,
        )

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

    # R01: shared method read ok, exclusive call on immutable `let` fails
    def test_r01_shared_read_and_immutable_mut_reject(self):
        ok_src = self.write_file(
            "r01_ok.agni",
            """module r01_ok;
struct Player { hp: i32; }
fn Player.get_hp(): i32 { return self.hp; }
mut fn Player.heal(amount: i32) { self.hp += amount; }
fn main(): i32 {
    let p = Player { hp: 10 };
    var q = Player { hp: 5 };
    q.heal(7);
    return (p.get_hp() + q.get_hp()) - 22;
}
""",
        )
        self.build_and_run(ok_src, expected_rc=0)

        bad_src = self.write_file(
            "r01_bad.agni",
            """module r01_bad;
struct Player { hp: i32; }
mut fn Player.heal(amount: i32) { self.hp += amount; }
fn main(): i32 {
    let p = Player { hp: 10 };
    p.heal(5);
    return p.hp;
}
""",
        )
        self.check_fail(bad_src)

    # R02: shared method writes field -> fails suggesting `mut fn`; exclusive conflicts with live shared loan
    def test_r02_shared_write_suggests_mut_fn_and_loan_conflict(self):
        write_src = self.write_file(
            "r02_write.agni",
            """module r02_write;
struct Counter { value: i32; }
fn Counter.bump() { self.value += 1; }
fn main(): i32 {
    var c = Counter { value: 0 };
    c.bump();
    return c.value;
}
""",
        )
        res = self.check_fail(write_src)
        self.assertIn("mut fn", res.stderr)

        conflict_src = self.write_file(
            "r02_conflict.agni",
            """module r02_conflict;
struct Counter { value: i32; }
fn Counter.peek(): &i32 from self { return &self.value; }
mut fn Counter.reset() { self.value = 0; }
fn main(): i32 {
    var c = Counter { value: 9 };
    let r = c.peek();
    c.reset();
    return *r;
}
""",
        )
        self.check_fail(conflict_src)

    # R03: by-value `move fn` on copyable type & noncopyable owner, reuse after move fails, exact drop count
    def test_r03_move_fn_copyable_noncopyable_and_drop_count(self):
        ok_src = self.write_file(
            "r03_ok.agni",
            """module r03_ok;
struct CopyPair { a: i32; b: i32; }
move fn CopyPair.sum(): i32 { return self.a + self.b; }

ref struct Tracked { id: i32; counter: &mut i32; }
drop fn Tracked(self: &mut Tracked) { *self.counter += 1; }
move fn Tracked.consume(): i32 { return self.id; }

fn main(): i32 {
    let cp = CopyPair { a: 3, b: 4 };
    let s1 = cp.sum();
    let s2 = cp.sum();
    var drops: i32 = 0;
    {
        let t = Tracked { id: 12, counter: &mut drops };
        let got = (move t).consume();
        if (got != 12) { return 1; }
    }
    if (drops != 1) { return 2; }
    return (s1 + s2) - 14;
}
""",
        )
        self.build_and_run(ok_src, expected_rc=0)

        reuse_src = self.write_file(
            "r03_reuse.agni",
            """module r03_reuse;
struct Owner { data: own i32; }
move fn Owner.into_val(): i32 { return *self.data; }
fn main(): i32 {
    let o = Owner { data: new i32(7) };
    let a = (move o).into_val();
    let b = (move o).into_val();
    return a + b;
}
""",
        )
        self.check_fail(reuse_src)

    # R04: `fn T::spawn(): Self`, free fn, `fn Self::make(): Self` even when bodies never mention `self`
    def test_r04_associated_fn_and_free_fn_no_self(self):
        src = self.write_file(
            "r04.agni",
            """module r04;
interface Makeable {
    fn Self::make(v: i32): Self;
    fn tag(): i32;
}
struct Item: Makeable { n: i32; }
fn Item::spawn(v: i32): Item { return Item { n: v }; }
fn Item::make(v: i32): Item { return Item { n: v + 1 }; }
fn Item.tag(): i32 { return 99; }
fn helper(x: i32): i32 { return x * 2; }
fn main(): i32 {
    let a = Item::spawn(10);
    let b = Item::make(20);
    let c = helper(5);
    return (a.n + b.n + a.tag() + c) - (10 + 21 + 99 + 10);
}
""",
        )
        self.build_and_run(src, expected_rc=0)

    # R05: invalid receiver mode combinations all rejected
    def test_r05_invalid_receiver_modes_rejected(self):
        cases = {
            "mut_assoc": "struct T { x: i32; } mut fn T::f() {}",
            "move_assoc": "struct T { x: i32; } move fn T::f() {}",
            "mut_move": "struct T { x: i32; } mut move fn T.f() {}",
            "dup_mut": "struct T { x: i32; } mut mut fn T.f() {}",
            "dup_move": "struct T { x: i32; } move move fn T.f() {}",
            "explicit_self_conflict_mut": "struct T { x: i32; } mut fn T.f(self: &T) {}",
            "explicit_self_conflict_move": "struct T { x: i32; } move fn T.f(self: &mut T) {}",
            "explicit_self_on_fn": "struct T { x: i32; } fn T.f(self: &T) {}",
            "static_fn": "struct T { x: i32; } static fn T::f() {}",
            "mut_free_fn": "mut fn free_f() {}",
            "move_free_fn": "move fn free_f() {}",
        }
        for name, code in cases.items():
            with self.subTest(case=name):
                src = self.write_file(f"r05_{name}.agni", f"module r05_{name};\n{code}\nfn main(): i32 {{ return 0; }}\n")
                self.check_fail(src)

    # R06: type aliases, imported modules, qualified paths `mod::Type::make`, generic owners `Pair<u8, u16>::make`
    def test_r06_aliases_imports_qualified_and_generic_owners(self):
        self.write_file(
            "geom.agni",
            """module geom;
pub struct Vec2 { x: i32; y: i32; }
pub fn Vec2::origin(x: i32, y: i32): Vec2 { return Vec2 { x: x, y: y }; }
pub fn Vec2.sum(): i32 { return self.x + self.y; }
pub type Coord = Vec2;
""",
        )
        src = self.write_file(
            "r06_main.agni",
            """module r06_main;
import geom;
type LocalVec = geom::Vec2;
struct Pair<A: Copy, B: Copy> { first: A; second: B; }
fn Pair::make(a: A, b: B): Pair<A, B> { return Pair<A, B> { first: a, second: b }; }
fn Pair.left(): A { return self.first; }
fn main(): i32 {
    let v1 = geom::Vec2::origin(1, 2);
    let v2 = geom::Coord::origin(3, 4);
    let v3 = LocalVec::origin(5, 6);
    let p = Pair<u8, u16>::make(7, 8);
    return (v1.sum() + v2.sum() + v3.sum() + (p.left() as i32)) - 28;
}
""",
        )
        self.build_and_run(src, extra=("--module-root", self.tmp), expected_rc=0)

    # R07: static req via `T::make`, wrong receiver on impl rejected, `&I` dynamic call to `Self::make` rejected
    def test_r07_interface_static_req_and_receiver_mismatch(self):
        ok_src = self.write_file(
            "r07_ok.agni",
            """module r07_ok;
interface Factory {
    fn Self::make(v: i32): Self;
    fn read(): i32;
}
struct Boxed: Factory { v: i32; }
fn Boxed::make(v: i32): Boxed { return Boxed { v: v }; }
fn Boxed.read(): i32 { return self.v; }
fn build_val<T: Factory>(v: i32): i32 {
    let x = T::make(v);
    return x.read();
}
fn main(): i32 { return build_val<Boxed>(42) - 42; }
""",
        )
        self.build_and_run(ok_src, expected_rc=0)

        wrong_recv = self.write_file(
            "r07_wrong_recv.agni",
            """module r07_wrong_recv;
interface Reader { fn read(): i32; }
struct S: Reader { v: i32; }
mut fn S.read(): i32 { return self.v; }
fn main(): i32 { return 0; }
""",
        )
        self.check_fail(wrong_recv)

        dyn_static = self.write_file(
            "r07_dyn_static.agni",
            """module r07_dyn_static;
interface Factory {
    fn Self::make(v: i32): Self;
    fn read(): i32;
}
struct S: Factory { v: i32; }
fn S::make(v: i32): S { return S { v: v }; }
fn S.read(): i32 { return self.v; }
fn bad(f: &Factory): i32 { return f.make(1).read(); }
fn main(): i32 { return 0; }
""",
        )
        self.check_fail(dyn_static)

    # R08: field-scoped receiver `fn World.step(self: &mut World.{events, &velocities})`, `from self`, escaping borrow rejected, `mut fn` + view rejected
    def test_r08_receiver_view_and_from_self(self):
        ok_src = self.write_file(
            "r08_ok.agni",
            """module r08_ok;
struct World { events: i32; velocities: i32; }
fn World.step(self: &mut World.{events, &velocities}) {
    self.events += self.velocities;
}
fn World.events_ref(): &i32 from self {
    return &self.events;
}
fn main(): i32 {
    var w = World { events: 2, velocities: 5 };
    w.step();
    let e = w.events_ref();
    return *e - 7;
}
""",
        )
        self.build_and_run(ok_src, expected_rc=0)

        escape_src = self.write_file(
            "r08_escape.agni",
            """module r08_escape;
struct Holder { x: i32; }
fn Holder.bad(): &i32 {
    let tmp = 5;
    return &tmp;
}
fn main(): i32 { return 0; }
""",
        )
        self.check_fail(escape_src)

        mode_plus_view = self.write_file(
            "r08_mode_view.agni",
            """module r08_mode_view;
struct World { events: i32; velocities: i32; }
mut fn World.step(self: &mut World.{events, &velocities}) {
    self.events += self.velocities;
}
fn main(): i32 { return 0; }
""",
        )
        self.check_fail(mode_plus_view)

    # R09: explicit unbound call `T::get(&t)`, associated fn pointers, qualified `T::I::get(&t)`
    def test_r09_unbound_calls_fn_pointers_and_qualified(self):
        src = self.write_file(
            "r09.agni",
            """module r09;
interface I { fn get(): i32; }
interface J { fn get(): i32; }
struct S: I, J { v: i32; }
fn S::I.get(): i32 { return self.v; }
fn S::J.get(): i32 { return self.v + 10; }
fn S::make(v: i32): S { return S { v: v }; }
fn call_ctor(ctor: fn(i32): S, v: i32): S { return ctor(v); }
fn main(): i32 {
    let s = call_ctor(S::make, 5);
    let a = S::I::get(&s);
    let b = S::J::get(&s);
    return (a + b) - 20;
}
""",
        )
        self.build_and_run(src, expected_rc=0)

    # R10: conditional methods, `drop fn`, `async` methods, `unsafe mut fn`
    def test_r10_conditional_drop_async_and_unsafe_mut(self):
        src = self.write_file(
            "r10.agni",
            """module r10;
import std::task;
interface Marker {}
struct Wrap<T> { value: T; }
struct Flag: Marker { n: i32; }
fn Wrap<T: Marker>.read(): i32 { return 1; }
struct Guard { active: i32; }
drop fn Guard(self: &mut Guard) { self.active = 0; }
struct Worker { v: i32; }
unsafe mut fn Worker.bump(delta: i32) { self.v += delta; }
async fn Worker.fetch(): i32 { return self.v; }
fn main(): i32 {
    let w = Wrap<Flag> { value: Flag { n: 1 } };
    var wk = Worker { v: 3 };
    unsafe { wk.bump(4); }
    let g = Guard { active: 1 };
    discard move g;
    return (w.read() + wk.v) - 8;
}
""",
        )
        self.check_ok(src)

    # P01: associated type `T::Item`, const `Line::N`, variant `Direction::north`, payload `Event::resize`,
    # pattern `Event::resize { width, height }`, C enum, builtins `u32::from_le_bytes`, `MsgId::from_raw`, `H::m::Op`
    def test_p01_type_level_double_colon_paths(self):
        src = self.write_file(
            "p01.agni",
            """module p01;
interface Meta {
    type Item;
    const N: usize;
    fn size(): usize;
}
interface Outer {
    type Op;
}
struct Line: Meta { len: i32; }
type Line::Item = i32;
const Line::N: usize = 2;
fn Line.size(): usize { return Line::N; }
fn head<T: Meta>(x: T::Item): T::Item { return x; }

struct OpImpl {}
struct Host: Outer { v: i32; }
type Host::Op = OpImpl;

enum Direction { north, south }
enum Event {
    idle,
    resize { width: i32, height: i32 },
}
enum MsgId: u32 {
    ok = 1,
    err = 2,
}
c enum Color: u32 {
    red = 1,
    blue = 2,
}
fn area(ev: Event): i32 {
    match (ev) {
        Event::idle => { return 0; }
        Event::resize { width, height } => { return width * height; }
    }
}
fn main(): i32 {
    let d = Direction::north;
    discard d;
    let ev = Event::resize { width: 3, height: 4 };
    let bytes: u8[4] = [1, 0, 0, 0];
    let raw = u32::from_le_bytes(bytes);
    let mid = MsgId::from_raw(raw);
    let col = Color::red;
    let l = Line { len: head<Line>(7) };
    let h: Host::Op = OpImpl {};
    discard h;
    discard mid;
    discard col;
    return (area(ev) + l.len + (l.size() as i32)) - 21;
}
""",
        )
        self.build_and_run(src, expected_rc=0)

    # P02: dual owner+member generics `Store<User>::map<Key>(...)`, nested `>>`, comparisons
    def test_p02_dual_owner_and_member_generics_and_nested_angles(self):
        src = self.write_file(
            "p02.agni",
            """module p02;
struct Box<T> { val: T; }
struct Store<U> { count: i32; }
fn Store::map<K>(v: K): K { return v; }
fn unwrap_nested<T>(x: Box<Box<T>>): T { return x.val.val; }
fn main(): i32 {
    let mapped = Store<i32>::map<i32>(11);
    let nested = Box<Box<i32>> { val: Box<i32> { val: 9 } };
    let v = unwrap_nested<i32>(nested);
    let cmp = (mapped > 5) && (v < 20);
    if (!cmp) { return 1; }
    return (mapped + v) - 20;
}
""",
        )
        self.build_and_run(src, expected_rc=0)

    # P03: bound vs unbound vs associated calls, module/alias collision
    def test_p03_bound_unbound_associated_and_module_alias(self):
        self.write_file(
            "alpha.agni",
            """module alpha;
pub struct Counter { n: i32; }
pub fn Counter::make(n: i32): Counter { return Counter { n: n }; }
pub fn Counter.get(): i32 { return self.n; }
""",
        )
        src = self.write_file(
            "p03_main.agni",
            """module p03_main;
import alpha;
type C = alpha::Counter;
fn main(): i32 {
    let a = alpha::Counter::make(10);
    let b = C::make(20);
    let v1 = a.get();
    let v2 = alpha::Counter::get(&b);
    return (v1 + v2) - 30;
}
""",
        )
        self.build_and_run(src, extra=("--module-root", self.tmp), expected_rc=0)

    # M01: migrator preview & apply on `tests/fixtures/oo_baseline/*.agni`
    def test_m01_oo_syntax_migrator_baseline_and_idempotence(self):
        fixtures = sorted(FIXTURES_DIR.glob("*.agni"))
        self.assertGreaterEqual(len(fixtures), 3)
        for fixture in fixtures:
            with self.subTest(fixture=fixture.name):
                proj = self.tmp / f"mig_{fixture.stem}"
                src_dir = proj / "src"
                src_dir.mkdir(parents=True)
                target = src_dir / "main.agni"
                original = fixture.read_text(encoding="utf-8")
                target.write_text(original, encoding="utf-8")
                (proj / "agni.toml").write_text(
                    f'[package]\nname = "mig_{fixture.stem}"\nversion = "0.1.0"\nentry = "src/main.agni"\n',
                    encoding="utf-8",
                )

                # Dry-run preview must NOT modify source files.
                preview = run_cmd(
                    AGNI_EXE,
                    "fix",
                    "--migrate=oo-syntax",
                    "--manifest-path",
                    proj / "agni.toml",
                    "--offline",
                    "--format",
                    "json",
                    expected=0,
                )
                preview_json = json.loads(preview.stdout)
                self.assertEqual(preview_json["migrate_id"], "oo-syntax")
                self.assertTrue(preview_json["dry_run"])
                self.assertGreater(preview_json["applied_fixes"], 0)
                self.assertEqual(target.read_text(encoding="utf-8"), original)

                # Apply must transform source, preserve comments, and verify cleanly under 2026.
                applied = run_cmd(
                    AGNI_EXE,
                    "fix",
                    "--migrate=oo-syntax",
                    "--apply",
                    "--manifest-path",
                    proj / "agni.toml",
                    "--offline",
                    "--format",
                    "json",
                    expected=0,
                )
                applied_json = json.loads(applied.stdout)
                self.assertEqual(applied_json["migrate_id"], "oo-syntax")
                self.assertFalse(applied_json["dry_run"])
                self.assertTrue(applied_json["verified_empty_second_diff"])
                self.assertGreater(applied_json["applied_fixes"], 0)

                migrated = target.read_text(encoding="utf-8")
                self.assertNotEqual(migrated, original)
                self.assertIn("// Frozen Stage A baseline:", migrated)

                if fixture.name == "contracts_legacy.agni":
                    self.assertIn("struct S: Show", migrated)
                    self.assertIn("enum E: Show", migrated)
                    self.assertIn("enum B: u16 impl Show", migrated)
                    self.assertIn("c enum C: u32 impl Show", migrated)
                    self.assertIn("u32 impl Show;", migrated)
                    self.assertIn("type Pair::Item = u32;", migrated)
                    self.assertIn("const Pair::N: usize = 2;", migrated)
                    self.assertIn("return Pair::N;", migrated)
                    self.assertIn("E::B { v: 4 }", migrated)
                    self.assertIn("B::One", migrated)
                    self.assertIn("C::One", migrated)
                elif fixture.name == "inference_legacy.agni":
                    self.assertIn("u32::from_le_bytes(bytes)", migrated)
                    self.assertIn("Tag::from_raw(raw)", migrated)
                    self.assertIn(".Ping", migrated)
                elif fixture.name == "receivers_legacy.agni":
                    self.assertIn("fn Counter::make(start: i32): Counter", migrated)
                    self.assertIn("fn Counter.get(): i32", migrated)
                    self.assertIn("mut fn Counter.add(delta: i32)", migrated)
                    self.assertIn("move fn Counter.into_value(): i32", migrated)
                    self.assertIn("fn World.flush(self: &mut World.{events, &velocities})", migrated)
                    self.assertIn("drop fn Handle(self: &mut Handle)", migrated)
                    self.assertIn("Counter::make(10)", migrated)

                # Migrated file passes `agni check --language=2026`.
                self.check_ok(target)

                # Second run under `--language=2026` produces zero edits (strict idempotence).
                second = run_cmd(
                    AGNI_EXE,
                    "fix",
                    "--migrate=oo-syntax",
                    "--language=2026",
                    "--manifest-path",
                    proj / "agni.toml",
                    "--offline",
                    "--format",
                    "json",
                    expected=0,
                )
                second_json = json.loads(second.stdout)
                self.assertEqual(second_json["applied_fixes"], 0)
                self.assertEqual(second_json["diff"], "")


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0], *sys.argv[3:]], verbosity=2)
