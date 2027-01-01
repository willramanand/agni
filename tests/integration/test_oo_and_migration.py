"""Object-oriented surface, 2026 edition rules, and source migration/fixit integration suite."""

from __future__ import annotations

import os
from pathlib import Path
import sys
import tempfile
import unittest

_AGNI_REPO_ROOT = Path(__file__).resolve().parents[2]
_AGNI_TESTS_DIR = _AGNI_REPO_ROOT / "tests"
_AGNI_SCRIPTS_DIR = _AGNI_REPO_ROOT / "scripts"
REPO_ROOT = _AGNI_REPO_ROOT
TESTS_DIR = _AGNI_TESTS_DIR
SCRIPTS_DIR = _AGNI_SCRIPTS_DIR
for _p in (str(_AGNI_TESTS_DIR), str(_AGNI_SCRIPTS_DIR)):
    if _p not in sys.path:
        sys.path.insert(0, _p)

import ctest_shard  # noqa: E402
from support.agni_harness import find_compiler  # noqa: E402

_COMPILER_OVERRIDE: Path | None = None
_WORK_ROOT: Path | None = None
_TEMP_WORK: tempfile.TemporaryDirectory | None = None


def _init_cli_args() -> list[str]:
    global _COMPILER_OVERRIDE, _WORK_ROOT
    args = list(sys.argv[1:])
    if args and not args[0].startswith("-") and Path(args[0]).is_file():
        _COMPILER_OVERRIDE = Path(args.pop(0)).resolve()
    if args and not args[0].startswith("-") and ("/" in args[0] or "\\" in args[0] or ("." not in args[0] and not args[0][:1].isupper())):
        _WORK_ROOT = Path(args.pop(0)).resolve()
        _WORK_ROOT.mkdir(parents=True, exist_ok=True)
    return args


def get_compiler() -> Path:
    return find_compiler(_COMPILER_OVERRIDE)


def get_work_dir() -> Path:
    global _WORK_ROOT, _TEMP_WORK
    if _WORK_ROOT is not None:
        _WORK_ROOT.mkdir(parents=True, exist_ok=True)
        return _WORK_ROOT
    _TEMP_WORK = tempfile.TemporaryDirectory(prefix="agni-integration-")
    _WORK_ROOT = Path(_TEMP_WORK.name).resolve()
    return _WORK_ROOT


_REMAINING_ARGV = _init_cli_args()
AGNI = COMPILER = TOOL = AGNI_BIN = AGNI_EXE = get_compiler()
WORK = WORK_DIR = WORK_ROOT = OUT = get_work_dir()

def _section_oo_methods_and_mut() -> list[tuple[str, type[unittest.TestCase]]]:
    """Stage B executable, compile-fail, and migrator tests (Edition 3 §§7.1-7.2, 8.1, 9)."""
    import json
    import os
    import shutil
    import subprocess
    import sys
    import tempfile
    import unittest
    from pathlib import Path

    AGNI_EXE = get_compiler()
    WORK_ROOT = get_work_dir()
    WORK_ROOT.mkdir(parents=True, exist_ok=True)
    FIXTURES_DIR = _AGNI_TESTS_DIR / "fixtures" / "oo_baseline"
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

    return [("OoStageBTests", OoStageBTests)]


def _section_oo_interfaces() -> list[tuple[str, type[unittest.TestCase]]]:
    """Stage C executable and compile-fail tests (Edition 3 §3.1, C01-C03)."""
    import json
    import os
    import shutil
    import subprocess
    import sys
    import tempfile
    import unittest
    from pathlib import Path

    AGNI_EXE = get_compiler()
    WORK_ROOT = get_work_dir()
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

    return [("OoStageCTests", OoStageCTests)]


def _section_oo_inheritance_and_dispatch() -> list[tuple[str, type[unittest.TestCase]]]:
    """Stage D executable and compile-fail tests (Edition 3 §3.2, C04-C08)."""
    import json
    import os
    import shutil
    import subprocess
    import sys
    import tempfile
    import unittest
    from pathlib import Path

    AGNI_EXE = get_compiler()
    WORK_ROOT = get_work_dir()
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


    class OoStageDTests(unittest.TestCase):
        def setUp(self):
            self.tmp = Path(tempfile.mkdtemp(prefix="agni-oo-d-", dir=str(WORK_ROOT)))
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

        def check_fail(self, src, extra=(), code=None, contains=None, contains_all=()):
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
            for needle in contains_all:
                self.assertIn(needle, proc.stderr)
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

        # C04: interface Living: Damageable, Healable with default is_alive;
        # struct Health: Living satisfies parent bounds;
        # <T: Living> calls parent-bounded helpers (attack, persist);
        # implementing ONLY Damageable, Healable fails <T: Living>.
        def test_c04_parent_conformance_default_and_parent_bounds(self):
            src = self.write_file(
                "c04_ok.agni",
                """module c04_ok;
interface Damageable {
    mut fn take_damage(amount: i32);
    fn remaining(): i32;
}
interface Healable {
    mut fn heal(amount: i32);
}
interface Living: Damageable, Healable {
    fn is_alive(): bool => self.remaining() > 0;
}

struct Health: Living {
    current: i32;
    maximum: i32;
}
mut fn Health.take_damage(amount: i32) {
    if (amount >= self.current) {
        self.current = 0;
    } else {
        self.current -= amount;
    }
}
fn Health.remaining(): i32 => self.current;
mut fn Health.heal(amount: i32) {
    let next = self.current + amount;
    if (next > self.maximum) {
        self.current = self.maximum;
    } else {
        self.current = next;
    }
}

fn strike<T: Damageable>(target: &mut T, amount: i32) {
    target.take_damage(amount);
}
fn mend<T: Healable>(target: &mut T, amount: i32) {
    target.heal(amount);
}
fn attack<T: Living>(target: &mut T, amount: i32): bool {
    strike<T>(target, amount);
    return target.is_alive();
}
fn persist<T: Living>(target: &mut T, amount: i32): i32 {
    mend<T>(target, amount);
    return target.remaining();
}

fn main(): i32 {
    var h = Health { current: 20, maximum: 25 };
    strike<Health>(&mut h, 8);
    if (h.remaining() != 12) { return 1; }
    mend<Health>(&mut h, 5);
    if (h.remaining() != 17) { return 2; }
    if (!attack<Health>(&mut h, 10)) { return 3; }
    if (persist<Health>(&mut h, 12) != 19) { return 4; }
    if (attack<Health>(&mut h, 30)) { return 5; }
    if (h.is_alive()) { return 6; }
    return 0;
}
""",
            )
            self.build_and_run(src, expected_rc=0)

        def test_c04_parents_alone_fail_child_bound(self):
            src = self.write_file(
                "c04_only_parents.agni",
                """module c04_only_parents;
interface Damageable {
    mut fn take_damage(amount: i32);
    fn remaining(): i32;
}
interface Healable {
    mut fn heal(amount: i32);
}
interface Living: Damageable, Healable {
    fn is_alive(): bool => self.remaining() > 0;
}
struct OnlyParents: Damageable, Healable {
    hp: i32;
}
mut fn OnlyParents.take_damage(amount: i32) { self.hp -= amount; }
fn OnlyParents.remaining(): i32 => self.hp;
mut fn OnlyParents.heal(amount: i32) { self.hp += amount; }

fn require_living<T: Living>(x: &T): bool => x.is_alive();

fn main(): i32 {
    let op = OnlyParents { hp: 10 };
    if (require_living<OnlyParents>(&op)) { return 0; }
    return 1;
}
""",
            )
            self.check_fail(src, contains="Living")

        def test_c04_missing_parent_requirement_fails(self):
            src = self.write_file(
                "c04_missing_parent_req.agni",
                """module c04_missing_parent_req;
interface Damageable {
    mut fn take_damage(amount: i32);
    fn remaining(): i32;
}
interface Healable {
    mut fn heal(amount: i32);
}
interface Living: Damageable, Healable {
    fn is_alive(): bool => self.remaining() > 0;
}
struct Incomplete: Living {
    hp: i32;
}
fn Incomplete.remaining(): i32 => self.hp;
mut fn Incomplete.heal(amount: i32) { self.hp += amount; }
fn main(): i32 { return 0; }
""",
            )
            self.check_fail(src, contains="take_damage")

        # C05: diamond graph deduplication, distinct generic ancestors, and cycle diagnostics.
        def test_c05_diamond_deduplicates_ancestor_and_default(self):
            src = self.write_file(
                "c05_diamond.agni",
                """module c05_diamond;
interface A {
    fn base(): i32;
    fn tag(): i32 => self.base() + 10;
}
interface B: A {}
interface C: A {}
interface D: B, C {}

struct S: D {
    v: i32;
}
fn S.base(): i32 => self.v;

fn as_a<T: A>(x: &T): i32 => x.tag();
fn as_b<T: B>(x: &T): i32 => x.tag();
fn as_c<T: C>(x: &T): i32 => x.tag();
fn as_d<T: D>(x: &T): i32 => x.tag();

fn main(): i32 {
    let s = S { v: 7 };
    if (s.tag() != 17) { return 1; }
    if (as_a<S>(&s) != 17) { return 2; }
    if (as_b<S>(&s) != 17) { return 3; }
    if (as_c<S>(&s) != 17) { return 4; }
    if (as_d<S>(&s) != 17) { return 5; }
    return 0;
}
""",
            )
            self.build_and_run(src, expected_rc=0)

        def test_c05_distinct_generic_ancestors(self):
            src = self.write_file(
                "c05_generic_ancestors.agni",
                """module c05_generic_ancestors;
interface Reader<T> {
    fn read_val(): T;
}
interface Sub: Reader<i32>, Reader<u64> {}

struct Dual: Sub {
    a: i32;
    b: u64;
}
fn Dual::Reader<i32>.read_val(): i32 => self.a;
fn Dual::Reader<u64>.read_val(): u64 => self.b;

fn read_i32<T: Reader<i32>>(x: &T): i32 => x.read_val();
fn read_u64<T: Reader<u64>>(x: &T): u64 => x.read_val();

fn main(): i32 {
    let d = Dual { a: 13, b: 99 };
    if (read_i32<Dual>(&d) != 13) { return 1; }
    if (read_u64<Dual>(&d) != 99) { return 2; }
    if (Dual::Reader<i32>::read_val(&d) != 13) { return 3; }
    if (Dual::Reader<u64>::read_val(&d) != 99) { return 4; }
    return 0;
}
""",
            )
            self.build_and_run(src, expected_rc=0)

        def test_cr160_effective_slot_preserves_parent_args(self):
            ambig = self.write_file(
                "cr160_effective_slot_ambig.agni",
                """module cr160_effective_slot_ambig;
interface Reader<T> {
    fn read_val(): T;
}
interface Sub: Reader<i32>, Reader<u64> {}
fn call_sub(s: &Sub): u64 => s.read_val();
fn main(): i32 { return 0; }
""",
            )
            self.check_fail(
                ambig,
                code="E0416",
                contains_all=("is ambiguous between parent interfaces", "Reader<i32>", "Reader<u64>"),
            )

            distinct_dyn = self.write_file(
                "cr160_effective_slot_distinct_dyn.agni",
                """module cr160_effective_slot_distinct_dyn;
interface Reader<T> {
    fn read_val(): T;
}
interface SubI32: Reader<i32> {}
interface SubU64: Reader<u64> {}
struct Dual: SubI32, SubU64 {
    a: i32;
    b: u64;
}
fn Dual::Reader<i32>.read_val(): i32 => self.a;
fn Dual::Reader<u64>.read_val(): u64 => self.b;

fn via_i32(s: &SubI32): i32 => s.read_val();
fn via_u64(s: &SubU64): u64 => s.read_val();

fn main(): i32 {
    let d = Dual { a: 13, b: 99 };
    if (via_i32(&d) != 13) { return 1; }
    if (via_u64(&d) != 99) { return 2; }
    return 0;
}
""",
            )
            self.build_and_run(distinct_dyn, expected_rc=0)

        def test_c05_cycles_rejected_with_paths(self):
            direct = self.write_file(
                "c05_cycle_direct.agni",
                """module c05_cycle_direct;
interface A: A {}
fn main(): i32 { return 0; }
""",
            )
            self.check_fail(direct, code="E0102", contains_all=("interface inheritance cycle detected", "A -> A"))

            indirect = self.write_file(
                "c05_cycle_indirect.agni",
                """module c05_cycle_indirect;
interface A: B {}
interface B: A {}
fn main(): i32 { return 0; }
""",
            )
            self.check_fail(indirect, code="E0102", contains_all=("interface inheritance cycle detected", "A -> B -> A"))

            expanding = self.write_file(
                "c05_cycle_expanding.agni",
                """module c05_cycle_expanding;
struct Wrap<T> { inner: T; }
interface A<T>: A<Wrap<T>> {}
fn main(): i32 { return 0; }
""",
            )
            self.check_fail(
                expanding,
                code="E0102",
                contains_all=("exceeds expansion limit", "A<", "Wrap<", " -> "),
            )

        # C06: competing independent defaults from two parents diagnosed naming both origins;
        # explicit outer method resolves cleanly.
        def test_c06_competing_defaults_rejected_and_override_resolves(self):
            ambig = self.write_file(
                "c06_ambig.agni",
                """module c06_ambig;
interface Left {
    fn tag(): i32 => 1;
}
interface Right {
    fn tag(): i32 => 2;
}
struct S: Left, Right {
    v: i32;
}
fn main(): i32 { return 0; }
""",
            )
            self.check_fail(ambig, contains_all=("tag", "Left", "Right"))

            resolved = self.write_file(
                "c06_resolved.agni",
                """module c06_resolved;
interface Left {
    fn tag(): i32 => 1;
}
interface Right {
    fn tag(): i32 => 2;
}
struct S: Left, Right {
    v: i32;
}
fn S.tag(): i32 => self.v;

fn via_left<T: Left>(x: &T): i32 => x.tag();
fn via_right<T: Right>(x: &T): i32 => x.tag();

fn main(): i32 {
    let s = S { v: 42 };
    if (s.tag() != 42) { return 1; }
    if (via_left<S>(&s) != 42) { return 2; }
    if (via_right<S>(&s) != 42) { return 3; }
    return 0;
}
""",
            )
            self.build_and_run(resolved, expected_rc=0)

        # C07: private parent leakage, unsafe interface parent, rejecting `+` and `I(f)` in interface parents.
        def test_c07_private_parent_leak_rejected(self):
            src = self.write_file(
                "c07_priv_parent.agni",
                """module c07_priv_parent;
interface PrivateParent {
    fn ping(): i32;
}
pub interface Child: PrivateParent {}
fn main(): i32 { return 0; }
""",
            )
            self.check_fail(src, code="E0111", contains_all=("cannot inherit from private interface", "PrivateParent"))

        def test_c07_unsafe_interface_parent_requires_unsafe_conformance(self):
            bad = self.write_file(
                "c07_unsafe_missing.agni",
                """module c07_unsafe_missing;
unsafe interface Base {
    fn raw_id(): i32;
}
interface Child: Base {}
struct S: Child {
    id: i32;
}
fn S.raw_id(): i32 => self.id;
fn main(): i32 { return 0; }
""",
            )
            self.check_fail(bad, code="E0422", contains_all=("inherits from unsafe interface", "Base", "unsafe"))

            ok = self.write_file(
                "c07_unsafe_ok.agni",
                """module c07_unsafe_ok;
unsafe interface Base {
    fn raw_id(): i32;
}
interface Child: Base {}
struct S: unsafe Child {
    id: i32;
}
fn S.raw_id(): i32 => self.id;

fn main(): i32 {
    let s = S { id: 9 };
    return s.raw_id() - 9;
}
""",
            )
            self.build_and_run(ok, expected_rc=0)

        def test_c07_rejects_plus_and_delegation_in_interface_parents(self):
            plus_src = self.write_file(
                "c07_plus.agni",
                """module c07_plus;
interface B {}
interface C {}
interface A: B + C {}
fn main(): i32 { return 0; }
""",
            )
            self.check_fail(plus_src, code="E0003", contains="separate interface parents with ',', not '+'")

            deleg_src = self.write_file(
                "c07_deleg.agni",
                """module c07_deleg;
interface B {}
interface A: B(f) {}
fn main(): i32 { return 0; }
""",
            )
            self.check_fail(
                deleg_src,
                code="E0003",
                contains="field delegation is only valid in a struct conformance list, not on an interface parent",
            )

        # C08: concrete-to-parent borrowing, inherited calls on &Living / &mut Living,
        # rejecting interface-to-interface upcasting (&Living -> &Healable).
        def test_c08_concrete_to_parent_borrow_and_inherited_calls(self):
            src = self.write_file(
                "c08_ok.agni",
                """module c08_ok;
interface Damageable {
    mut fn take_damage(amount: i32);
    fn remaining(): i32;
}
interface Healable {
    mut fn heal(amount: i32);
}
interface Living: Damageable, Healable {
    fn is_alive(): bool => self.remaining() > 0;
}

struct Player: Living {
    hp: i32;
    max_hp: i32;
}
mut fn Player.take_damage(amount: i32) {
    if (amount >= self.hp) {
        self.hp = 0;
    } else {
        self.hp -= amount;
    }
}
fn Player.remaining(): i32 => self.hp;
mut fn Player.heal(amount: i32) {
    let next = self.hp + amount;
    if (next > self.max_hp) {
        self.hp = self.max_hp;
    } else {
        self.hp = next;
    }
}

fn mend_dyn(target: &mut Healable, amount: i32) {
    target.heal(amount);
}
fn inspect_living(entity: &Living): bool {
    return entity.is_alive() && entity.remaining() > 0;
}
fn hurt_living(entity: &mut Living, amount: i32): i32 {
    entity.take_damage(amount);
    return entity.remaining();
}

fn main(): i32 {
    var player = Player { hp: 10, max_hp: 20 };
    mend_dyn(&mut player, 5);
    if (player.remaining() != 15) { return 1; }
    if (!inspect_living(&player)) { return 2; }
    if (hurt_living(&mut player, 10) != 5) { return 3; }
    if (!inspect_living(&player)) { return 4; }
    if (hurt_living(&mut player, 10) != 0) { return 5; }
    if (inspect_living(&player)) { return 6; }
    return 0;
}
""",
            )
            self.build_and_run(src, expected_rc=0)

        def test_c08_rejects_interface_to_interface_upcast(self):
            src = self.write_file(
                "c08_iface_upcast.agni",
                """module c08_iface_upcast;
interface Damageable {
    mut fn take_damage(amount: i32);
    fn remaining(): i32;
}
interface Healable {
    mut fn heal(amount: i32);
}
interface Living: Damageable, Healable {
    fn is_alive(): bool => self.remaining() > 0;
}
fn take_healable(h: &Healable) { discard h; }
fn bad(entity: &Living) {
    take_healable(entity);
}
fn main(): i32 { return 0; }
""",
            )
            self.check_fail(
                src,
                code="E0102",
                contains_all=(
                    "expected &c08_iface_upcast::Healable",
                    "found &c08_iface_upcast::Living",
                ),
            )

    return [("OoStageDTests", OoStageDTests)]


def _section_oo_generics_and_bounds() -> list[tuple[str, type[unittest.TestCase]]]:
    """Stage E executable and compile-fail tests (Edition 3 §1.2, §4.4, §4.6, §4.7, acceptance D-01 through D-10)."""
    import json
    import os
    import shutil
    import subprocess
    import sys
    import tempfile
    import unittest
    from pathlib import Path

    AGNI_EXE = get_compiler()
    WORK_ROOT = get_work_dir()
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


    class OoStageETests(unittest.TestCase):
        def setUp(self):
            self.tmp = Path(tempfile.mkdtemp(prefix="agni-oo-e-", dir=str(WORK_ROOT)))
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

        def check_fail(self, src, extra=(), code=None, contains=None, contains_all=()):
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
            for needle in contains_all:
                self.assertIn(needle, proc.stderr)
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

        def build_and_run(self, src, extra=(), expected_rc=0, suffix=""):
            exe = self.tmp / (src.stem + suffix + (".exe" if os.name == "nt" else ""))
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

        # D01: complete §1.2 examples::living program + cross-module split fixture.
        def test_d01_examples_living_program(self):
            src = self.write_file(
                "d01_living.agni",
                """module examples::living;

interface Damageable {
    mut fn take_damage(amount: i32);
    fn remaining(): i32;
}
interface Healable {
    mut fn heal(amount: i32);
}
interface Living: Damageable, Healable {
    fn Self::spawn(): Self;
    fn is_alive(): bool => self.remaining() > 0;
}

struct Health: Living {
    current: i32;
    maximum: i32;
}
fn Health::create(maximum: i32): Health {
    return Health { current: maximum, maximum: maximum };
}
fn Health::spawn(): Health {
    return Health::create(100);
}
mut fn Health.take_damage(amount: i32) {
    if (amount >= self.current) {
        self.current = 0;
    } else {
        self.current -= amount;
    }
}
fn Health.remaining(): i32 => self.current;
mut fn Health.heal(amount: i32) {
    let next = self.current + amount;
    if (next > self.maximum) {
        self.current = self.maximum;
    } else {
        self.current = next;
    }
}

struct Player: Living(health) {
    health: Health;
}
fn Player::spawn(): Player {
    return Player { health: Health::create(100) };
}

fn strike<T: Damageable>(target: &mut T, amount: i32) {
    target.take_damage(amount);
}
fn mend(target: &mut Healable, amount: i32) {
    target.heal(amount);
}

fn main(): i32 {
    var player = Player::spawn();
    if (!player.is_alive() || player.remaining() != 100) { return 1; }
    strike<Player>(&mut player, 35);
    if (player.remaining() != 65) { return 2; }
    mend(&mut player, 20);
    if (player.remaining() != 85) { return 3; }
    strike<Player>(&mut player, 200);
    if (player.is_alive() || player.remaining() != 0) { return 4; }
    return 0;
}
""",
            )
            self.build_and_run(src, expected_rc=0)

        def test_d01_cross_module_split_private_health(self):
            self.write_file(
                "d01_contracts.agni",
                """module d01_contracts;
pub interface Damageable {
    mut fn take_damage(amount: i32);
    fn remaining(): i32;
}
pub interface Healable {
    mut fn heal(amount: i32);
}
pub interface Living: Damageable, Healable {
    fn Self::spawn(): Self;
    fn is_alive(): bool => self.remaining() > 0;
}
""",
            )
            self.write_file(
                "d01_impl.agni",
                """module d01_impl;
import d01_contracts;

struct Health: d01_contracts::Living {
    current: i32;
    maximum: i32;
}
fn Health::create(maximum: i32): Health {
    return Health { current: maximum, maximum: maximum };
}
fn Health::spawn(): Health {
    return Health::create(50);
}
mut fn Health.take_damage(amount: i32) {
    if (amount >= self.current) {
        self.current = 0;
    } else {
        self.current -= amount;
    }
}
fn Health.remaining(): i32 => self.current;
mut fn Health.heal(amount: i32) {
    let next = self.current + amount;
    if (next > self.maximum) {
        self.current = self.maximum;
    } else {
        self.current = next;
    }
}

pub struct Player: d01_contracts::Living(health) {
    health: Health;
}
pub fn Player::spawn(): Player {
    return Player { health: Health::create(50) };
}
""",
            )
            caller = self.write_file(
                "d01_caller.agni",
                """module d01_caller;
import d01_contracts;
import d01_impl;

fn hit<T: d01_contracts::Damageable>(target: &mut T, amount: i32) {
    target.take_damage(amount);
}
fn mend(target: &mut d01_contracts::Healable, amount: i32) {
    target.heal(amount);
}

fn main(): i32 {
    var p = d01_impl::Player::spawn();
    hit<d01_impl::Player>(&mut p, 30);
    if (p.remaining() != 20) { return 1; }
    mend(&mut p, 10);
    if (p.remaining() != 30 || !p.is_alive()) { return 2; }
    return 0;
}
""",
            )
            self.build_and_run(caller, extra=("--module-root", self.tmp), expected_rc=0)

            bad_caller = self.write_file(
                "d01_bad_caller.agni",
                """module d01_bad_caller;
import d01_contracts;
import d01_impl;

fn main(): i32 {
    let p = d01_impl::Player::spawn();
    return p.health.remaining();
}
""",
            )
            self.check_fail(
                bad_caller,
                extra=("--module-root", self.tmp),
                code="E0111",
                contains_all=("field 'health' is private", "d01_impl"),
            )

        # D02: §4.4 Specter override + §4.6 Door/SealedDoor/Werewolf + oracle sensitivity + negative controls.
        def test_d02_specter_override(self):
            src = self.write_file(
                "d02_specter.agni",
                """module d02_specter;
interface Damageable {
    mut fn take_damage(amount: i32);
    fn remaining(): i32;
}
interface Healable {
    mut fn heal(amount: i32);
}
interface Living: Damageable, Healable {
    fn is_alive(): bool => self.remaining() > 0;
}

struct Health: Living {
    current: i32;
    maximum: i32;
}
mut fn Health.take_damage(amount: i32) {
    if (amount >= self.current) {
        self.current = 0;
    } else {
        self.current -= amount;
    }
}
fn Health.remaining(): i32 => self.current;
mut fn Health.heal(amount: i32) {
    let next = self.current + amount;
    if (next > self.maximum) {
        self.current = self.maximum;
    } else {
        self.current = next;
    }
}

struct Specter: Living(health) {
    health: Health;
    banished: bool;
}
fn Specter.remaining(): i32 {
    if (self.banished) { return 0; }
    return self.health.remaining();
}

fn alive_generic<T: Living>(x: &T): bool => x.is_alive();
fn alive(x: &Living): bool => x.is_alive();

fn main(): i32 {
    let active = Specter {
        health: Health { current: 20, maximum: 20 },
        banished: false,
    };
    let banished = Specter {
        health: Health { current: 20, maximum: 20 },
        banished: true,
    };
    if (!active.is_alive()) { return 1; }
    if (!alive_generic<Specter>(&active)) { return 2; }
    if (!alive(&active)) { return 3; }
    if (banished.is_alive()) { return 4; }
    if (alive_generic<Specter>(&banished)) { return 5; }
    if (alive(&banished)) { return 6; }
    return 0;
}
""",
            )
            self.build_and_run(src, expected_rc=0)

        def test_d02_door_sealed_door_werewolf_debug_and_release(self):
            src = self.write_file(
                "d02_world.agni",
                """module d02_world;
interface Damageable {
    mut fn take_damage(amount: i32);
    fn remaining(): i32;
}
interface Healable {
    mut fn heal(amount: i32);
}
interface Living: Damageable, Healable {
    fn is_alive(): bool => self.remaining() > 0;
}

struct Health: Living {
    current: i32;
    maximum: i32;
}
mut fn Health.take_damage(amount: i32) {
    if (amount >= self.current) {
        self.current = 0;
    } else {
        self.current -= amount;
    }
}
fn Health.remaining(): i32 => self.current;
mut fn Health.heal(amount: i32) {
    let next = self.current + amount;
    if (next > self.maximum) {
        self.current = self.maximum;
    } else {
        self.current = next;
    }
}

struct Door: Damageable(health) {
    health: Health;
}

struct SealedDoor: Damageable(health) {
    health: Health;
    sealed: bool;
}
mut fn SealedDoor.take_damage(amount: i32) {
    if (!self.sealed) {
        self.health.take_damage(amount);
    }
}

struct Werewolf: Damageable(health) {
    health: Health;
}

fn hit<T: Damageable>(target: &mut T, amount: i32) {
    target.take_damage(amount);
}
fn hit_dyn(target: &mut Damageable, amount: i32) {
    target.take_damage(amount);
}

fn main(): i32 {
    var door = Door { health: Health { current: 40, maximum: 40 } };
    var sealed = SealedDoor { health: Health { current: 40, maximum: 40 }, sealed: true };
    var wolf = Werewolf { health: Health { current: 60, maximum: 60 } };

    hit<Door>(&mut door, 15);
    if (door.remaining() != 25) { return 1; }

    hit_dyn(&mut sealed, 25);
    if (sealed.remaining() != 40) { return 2; }
    sealed.sealed = false;
    hit_dyn(&mut sealed, 25);
    if (sealed.remaining() != 15) { return 3; }

    hit<Werewolf>(&mut wolf, 20);
    if (wolf.remaining() != 40) { return 4; }
    return 0;
}
""",
            )
            self.build_and_run(src, expected_rc=0, suffix="_debug")
            self.build_and_run(src, extra=("--release",), expected_rc=0, suffix="_release")

        def test_d02_oracle_sensitivity_exits_4(self):
            faulty = self.write_file(
                "d02_faulty.agni",
                """module d02_faulty;
interface Damageable {
    mut fn take_damage(amount: i32);
    fn remaining(): i32;
}
interface Healable {
    mut fn heal(amount: i32);
}
interface Living: Damageable, Healable {
    fn is_alive(): bool => self.remaining() > 0;
}

struct Health: Living {
    current: i32;
    maximum: i32;
}
mut fn Health.take_damage(amount: i32) {
    if (amount >= self.current) {
        self.current = 0;
    } else {
        self.current -= amount;
    }
}
fn Health.remaining(): i32 => self.current;
mut fn Health.heal(amount: i32) { self.current += amount; }

struct Specter: Living(health) {
    health: Health;
    banished: bool;
}
// Faulty override: ignores `self.banished`.
fn Specter.remaining(): i32 => self.health.remaining();

fn alive_generic<T: Living>(x: &T): bool => x.is_alive();
fn alive(x: &Living): bool => x.is_alive();

fn main(): i32 {
    let active = Specter {
        health: Health { current: 20, maximum: 20 },
        banished: false,
    };
    let banished = Specter {
        health: Health { current: 20, maximum: 20 },
        banished: true,
    };
    if (!active.is_alive()) { return 1; }
    if (!alive_generic<Specter>(&active)) { return 2; }
    if (!alive(&active)) { return 3; }
    if (banished.is_alive()) { return 4; }
    if (alive_generic<Specter>(&banished)) { return 5; }
    if (alive(&banished)) { return 6; }
    return 0;
}
""",
            )
            self.build_and_run(faulty, expected_rc=4)

        def test_d02_negative_controls_and_private_goblin(self):
            wolf_not_living = self.write_file(
                "d02_wolf_living.agni",
                """module d02_wolf_living;
interface Damageable {
    mut fn take_damage(amount: i32);
    fn remaining(): i32;
}
interface Healable {
    mut fn heal(amount: i32);
}
interface Living: Damageable, Healable {
    fn is_alive(): bool => self.remaining() > 0;
}
struct Health: Living { current: i32; maximum: i32; }
mut fn Health.take_damage(amount: i32) { self.current -= amount; }
fn Health.remaining(): i32 => self.current;
mut fn Health.heal(amount: i32) { self.current += amount; }

struct Werewolf: Damageable(health) { health: Health; }
fn need_living<T: Living>(x: &T): bool => x.is_alive();
fn main(): i32 {
    let w = Werewolf { health: Health { current: 10, maximum: 10 } };
    if (need_living<Werewolf>(&w)) { return 0; }
    return 1;
}
""",
            )
            self.check_fail(wolf_not_living, contains="Living")

            door_no_health_only = self.write_file(
                "d02_door_health_only.agni",
                """module d02_door_health_only;
interface Damageable {
    mut fn take_damage(amount: i32);
    fn remaining(): i32;
}
struct Health: Damageable { current: i32; }
mut fn Health.take_damage(amount: i32) { self.current -= amount; }
fn Health.remaining(): i32 => self.current;
fn Health.health_only(): i32 => self.current * 2;

struct Door: Damageable(health) { health: Health; }
fn main(): i32 {
    let d = Door { health: Health { current: 10 } };
    return d.health_only();
}
""",
            )
            self.check_fail(
                door_no_health_only,
                code="E0100",
                contains="unknown function 'health_only'",
            )

            self.write_file(
                "d02_goblin_mod.agni",
                """module d02_goblin_mod;
pub interface Damageable {
    mut fn take_damage(amount: i32);
    fn remaining(): i32;
}
pub interface Healable {
    mut fn heal(amount: i32);
}
pub interface Living: Damageable, Healable {
    fn is_alive(): bool => self.remaining() > 0;
}
struct Health: Living { current: i32; maximum: i32; }
mut fn Health.take_damage(amount: i32) {
    if (amount >= self.current) { self.current = 0; } else { self.current -= amount; }
}
fn Health.remaining(): i32 => self.current;
mut fn Health.heal(amount: i32) {
    let next = self.current + amount;
    if (next > self.maximum) { self.current = self.maximum; } else { self.current = next; }
}
pub struct Goblin: Living(health) {
    health: Health;
}
pub fn Goblin::spawn(hp: i32): Goblin {
    return Goblin { health: Health { current: hp, maximum: hp } };
}
""",
            )
            goblin_main = self.write_file(
                "d02_goblin_main.agni",
                """module d02_goblin_main;
import d02_goblin_mod;
fn main(): i32 {
    var g = d02_goblin_mod::Goblin::spawn(15);
    g.take_damage(5);
    if (!g.is_alive() || g.remaining() != 10) { return 1; }
    g.heal(2);
    if (g.remaining() != 12) { return 2; }
    return 0;
}
""",
            )
            self.build_and_run(goblin_main, extra=("--module-root", self.tmp), expected_rc=0)

        # D03: two fields delegating separate interfaces + handwritten interface; unrelated inner methods hidden.
        def test_d03_multi_field_delegation_and_hidden_inner_methods(self):
            src = self.write_file(
                "d03_ok.agni",
                """module d03_ok;
interface Movable {
    mut fn advance(dx: i32);
    fn pos(): i32;
}
interface Damageable {
    mut fn take_damage(amount: i32);
    fn remaining(): i32;
}
interface Named {
    fn id(): i32;
}

struct Motor: Movable { x: i32; }
mut fn Motor.advance(dx: i32) { self.x += dx; }
fn Motor.pos(): i32 => self.x;
fn Motor.motor_secret(): i32 => 999;

struct Health: Damageable { hp: i32; }
mut fn Health.take_damage(amount: i32) { self.hp -= amount; }
fn Health.remaining(): i32 => self.hp;
fn Health.health_secret(): i32 => 888;

struct Unit: Movable(motor), Damageable(health), Named {
    motor: Motor;
    health: Health;
    unit_id: i32;
}
fn Unit.id(): i32 => self.unit_id;

fn move_it<T: Movable>(x: &mut T, dx: i32): i32 { x.advance(dx); return x.pos(); }
fn hurt_it<T: Damageable>(x: &mut T, d: i32): i32 { x.take_damage(d); return x.remaining(); }
fn tag_of<T: Named>(x: &T): i32 => x.id();

fn main(): i32 {
    var u = Unit {
        motor: Motor { x: 1 },
        health: Health { hp: 30 },
        unit_id: 77,
    };
    if (move_it<Unit>(&mut u, 4) != 5) { return 1; }
    if (hurt_it<Unit>(&mut u, 12) != 18) { return 2; }
    if (tag_of<Unit>(&u) != 77) { return 3; }
    return 0;
}
""",
            )
            self.build_and_run(src, expected_rc=0)

            hidden = self.write_file(
                "d03_hidden.agni",
                """module d03_hidden;
interface Movable {
    mut fn advance(dx: i32);
    fn pos(): i32;
}
struct Motor: Movable { x: i32; }
mut fn Motor.advance(dx: i32) { self.x += dx; }
fn Motor.pos(): i32 => self.x;
fn Motor.motor_secret(): i32 => 999;

struct Unit: Movable(motor) {
    motor: Motor;
}
fn main(): i32 {
    let u = Unit { motor: Motor { x: 0 } };
    return u.motor_secret();
}
""",
            )
            self.check_fail(hidden, code="E0100", contains="unknown function 'motor_secret'")

        # D04: malformed/unavailable targets all rejected at source span.
        def test_d04_malformed_targets_and_retired_via(self):
            missing = self.write_file(
                "d04_missing_field.agni",
                """module d04_missing_field;
interface I { fn get(): i32; }
struct Inner: I { v: i32; }
fn Inner.get(): i32 => self.v;
struct Outer: I(nope) {
    alpha: Inner;
    beta: i32;
}
fn main(): i32 { return 0; }
""",
            )
            self.check_fail(
                missing,
                code="E0100",
                contains_all=("struct 'Outer' has no field 'nope'", "available fields:", "alpha", "beta"),
            )
            report = self.check_fail_json(missing)
            diags = report.get("diagnostics", [])
            self.assertGreaterEqual(len(diags), 1)
            self.assertEqual(diags[0]["code"], "E0100")
            self.assertEqual(diags[0]["primary_span"]["start_line"], 5)

            cases = [
                (
                    "d04_empty.agni",
                    "module d04_empty;\ninterface I { fn get(): i32; }\nstruct S: I() { f: i32; }\nfn main(): i32 { return 0; }\n",
                    3,
                    "E0003",
                    "expected a field name inside delegation parentheses",
                ),
                (
                    "d04_multi.agni",
                    "module d04_multi;\ninterface I { fn get(): i32; }\nstruct S: I(a, b) { a: i32; b: i32; }\nfn main(): i32 { return 0; }\n",
                    3,
                    "E0003",
                    "delegation accepts exactly one direct field name",
                ),
                (
                    "d04_self_dot.agni",
                    "module d04_self_dot;\ninterface I { fn get(): i32; }\nstruct S: I(self.f) { f: i32; }\nfn main(): i32 { return 0; }\n",
                    3,
                    "E0003",
                    "delegation target must be a direct field name, not 'self'",
                ),
                (
                    "d04_call.agni",
                    "module d04_call;\ninterface I { fn get(): i32; }\nfn make(): i32 => 1;\nstruct S: I(make()) { f: i32; }\nfn main(): i32 { return 0; }\n",
                    4,
                    "E0003",
                    "delegation target must be a direct field name, not an expression",
                ),
                (
                    "d04_index.agni",
                    "module d04_index;\ninterface I { fn get(): i32; }\nstruct S: I(f[0]) { f: i32[2]; }\nfn main(): i32 { return 0; }\n",
                    3,
                    "E0003",
                    "delegation target must be a direct field name, not an expression",
                ),
                (
                    "d04_neg_marker.agni",
                    "module d04_neg_marker;\nstruct S: not Transfer(f) { f: i32; }\nfn main(): i32 { return 0; }\n",
                    2,
                    "E0003",
                    "cannot delegate a negated contract",
                ),
                (
                    "d04_enum.agni",
                    "module d04_enum;\ninterface I { fn get(): i32; }\nenum E: I(f) { a }\nfn main(): i32 { return 0; }\n",
                    3,
                    "E0003",
                    "field delegation is only permitted in a struct direct conformance list",
                ),
                (
                    "d04_impl_stmt.agni",
                    "module d04_impl_stmt;\ninterface I { fn get(): i32; }\nstruct S { f: i32; }\nS impl I(f);\nfn main(): i32 { return 0; }\n",
                    4,
                    "E0003",
                    "field delegation is only permitted in a struct direct conformance list",
                ),
                (
                    "d04_via.agni",
                    "module d04_via;\ninterface I { fn get(): i32; }\nstruct S: I via f { f: i32; }\nfn main(): i32 { return 0; }\n",
                    3,
                    "E0003",
                    "'via' delegation is not supported; write 'Interface(field)'",
                ),
            ]
            for filename, content, expected_line, expected_code, expected_msg in cases:
                with self.subTest(case=filename):
                    path = self.write_file(filename, content)
                    report = self.check_fail_json(path)
                    diags = report.get("diagnostics", [])
                    self.assertGreaterEqual(len(diags), 1)
                    self.assertEqual(diags[0]["code"], expected_code)
                    self.assertIn(expected_msg, diags[0]["message"])
                    self.assertEqual(diags[0]["primary_span"]["start_line"], expected_line)

        # D05: nominal conformance required, wrong generic specialization rejected,
        # generic struct bounded works and unbounded fails.
        def test_d05_nominal_specialization_and_generic_delegation(self):
            non_nominal = self.write_file(
                "d05_non_nominal.agni",
                """module d05_non_nominal;
interface Damageable {
    mut fn take_damage(amount: i32);
    fn remaining(): i32;
}
struct Duck { hp: i32; }
mut fn Duck.take_damage(amount: i32) { self.hp -= amount; }
fn Duck.remaining(): i32 => self.hp;

struct Outer: Damageable(d) { d: Duck; }
fn main(): i32 { return 0; }
""",
            )
            self.check_fail(
                non_nominal,
                code="E0413",
                contains_all=("field 'd' of type 'd05_non_nominal::Duck'", "does not implement Damageable"),
            )

            wrong_spec = self.write_file(
                "d05_wrong_spec.agni",
                """module d05_wrong_spec;
interface Reader<T> { fn read_val(): T; }
struct IntReader: Reader<i32> { v: i32; }
fn IntReader.read_val(): i32 => self.v;

struct BadOuter: Reader<u8>(r_i32) { r_i32: IntReader; }
fn main(): i32 { return 0; }
""",
            )
            self.check_fail(
                wrong_spec,
                code="E0413",
                contains_all=("field 'r_i32' of type 'd05_wrong_spec::IntReader'", "does not implement Reader"),
            )

            bounded_ok = self.write_file(
                "d05_generic_ok.agni",
                """module d05_generic_ok;
interface Damageable {
    mut fn take_damage(amount: i32);
    fn remaining(): i32;
}
struct Health: Damageable { hp: i32; }
mut fn Health.take_damage(amount: i32) { self.hp -= amount; }
fn Health.remaining(): i32 => self.hp;

struct Wrap<T: Damageable>: Damageable(inner) {
    inner: T;
}
fn hit<T: Damageable>(x: &mut T, dmg: i32): i32 {
    x.take_damage(dmg);
    return x.remaining();
}
fn main(): i32 {
    var w = Wrap<Health> { inner: Health { hp: 25 } };
    if (hit<Wrap<Health>>(&mut w, 7) != 18) { return 1; }
    return 0;
}
""",
            )
            self.build_and_run(bounded_ok, expected_rc=0)

            unbounded_fail = self.write_file(
                "d05_generic_unbounded.agni",
                """module d05_generic_unbounded;
interface Damageable {
    mut fn take_damage(amount: i32);
    fn remaining(): i32;
}
struct BadWrap<T>: Damageable(inner) {
    inner: T;
}
fn main(): i32 { return 0; }
""",
            )
            self.check_fail(
                unbounded_fail,
                code="E0413",
                contains_all=("field 'inner' of type 'T'", "does not implement Damageable"),
            )

        def test_cr167_generic_field_delegated_generic_method(self):
            # Declare.cpp refuses generic interface requirements (E0901); verify both that gate
            # and generic-field delegation across a generic interface with generic owners.
            refused = self.write_file(
                "cr167_generic_req_refused.agni",
                """module cr167_generic_req_refused;
interface Picker {
    fn tag<M>(): usize;
}
fn main(): i32 { return 0; }
""",
            )
            self.check_fail(refused, code="E0901", contains="generic interface requirements are not supported")

            src = self.write_file(
                "cr167_delegated_generic_interface.agni",
                """module cr167_delegated_generic_interface;
import std::memory;

interface Picker<M> {
    fn tag(): usize;
    fn wrap_none(): M?;
}

struct GenBase<A>: Picker<A> {
    extra: A;
    bias: usize;
}
fn GenBase.tag(): usize => self.bias + memory::size_of<A>();
fn GenBase.wrap_none(): A? => null;

struct Wrap<A, T: Picker<A>>: Picker<A>(inner) {
    inner: T;
}

fn main(): i32 {
    let w2 = Wrap<u16, GenBase<u16>> { inner: GenBase<u16> { extra: 7, bias: 200 } };
    if (w2.tag() != 202) { return 5; }
    let o3: u16? = w2.wrap_none();
    if ((o3 ?? 33) != 33) { return 7; }
    return 0;
}
""",
            )
            self.build_and_run(src, expected_rc=0)

        # D06: competing fields rejected unless resolved, delegation cycle rejected, transitive delegation works.
        def test_d06_competing_fields_cycle_and_transitive(self):
            competing = self.write_file(
                "d06_competing.agni",
                """module d06_competing;
interface Left { fn ping(): i32; }
interface Right { fn ping(): i32; }
struct L: Left { v: i32; }
fn L.ping(): i32 => self.v;
struct R: Right { v: i32; }
fn R.ping(): i32 => self.v + 1;

struct Pair: Left(l), Right(r) {
    l: L;
    r: R;
}
fn main(): i32 { return 0; }
""",
            )
            self.check_fail(
                competing,
                code="E0416",
                contains_all=(
                    "'ping' is ambiguously delegated for d06_competing::Pair",
                    "through field 'l' (Left)",
                    "field 'r' (Right)",
                ),
            )

            resolved = self.write_file(
                "d06_competing_resolved.agni",
                """module d06_competing_resolved;
interface Left { fn ping(): i32; }
interface Right { fn ping(): i32; }
struct L: Left { v: i32; }
fn L.ping(): i32 => self.v;
struct R: Right { v: i32; }
fn R.ping(): i32 => self.v + 1;

struct Pair: Left(l), Right(r) {
    l: L;
    r: R;
}
fn Pair.ping(): i32 => self.l.ping() + self.r.ping();

fn main(): i32 {
    let p = Pair { l: L { v: 10 }, r: R { v: 20 } };
    return p.ping() - 31;
}
""",
            )
            self.build_and_run(resolved, expected_rc=0)

            cycle = self.write_file(
                "d06_cycle.agni",
                """module d06_cycle;
interface I { fn v(): i32; }
struct A: I(b) { b: B; }
struct B: I(a) { a: A; }
fn main(): i32 { return 0; }
""",
            )
            self.check_fail(
                cycle,
                code="E0102",
                contains_all=("delegation cycle detected for I", "A -> B -> A"),
            )

            transitive = self.write_file(
                "d06_transitive.agni",
                """module d06_transitive;
interface I {
    fn value(): i32;
    mut fn add(n: i32);
}
struct Leaf: I { v: i32; }
fn Leaf.value(): i32 => self.v;
mut fn Leaf.add(n: i32) { self.v += n; }

struct Mid: I(leaf) { leaf: Leaf; }
struct Outer: I(mid) { mid: Mid; }

fn bump<T: I>(x: &mut T, n: i32): i32 {
    x.add(n);
    return x.value();
}
fn main(): i32 {
    var o = Outer { mid: Mid { leaf: Leaf { v: 5 } } };
    return bump<Outer>(&mut o, 7) - 12;
}
""",
            )
            self.build_and_run(transitive, expected_rc=0)

        # D07: explicit fn Self::spawn() and move fn finish() alongside forwarded shared/mut methods;
        # omitting required non-forwardable static or move fn diagnosed.
        def test_d07_non_forwardable_static_and_move_methods(self):
            ok = self.write_file(
                "d07_ok.agni",
                """module d07_ok;
interface Session {
    fn Self::spawn(id: i32): Self;
    fn current(): i32;
    mut fn bump(delta: i32);
    move fn finish(): i32;
}
struct Cell { v: i32; }
struct Inner: Session {
    id: own Cell;
}
fn Inner::spawn(id: i32): Inner {
    return Inner { id: new Cell { v: id } };
}
fn Inner.current(): i32 => self.id.v;
mut fn Inner.bump(delta: i32) { self.id.v += delta; }
move fn Inner.finish(): i32 => self.id.v;

struct Outer: Session(inner) {
    inner: Inner;
}
fn Outer::spawn(id: i32): Outer {
    return Outer { inner: Inner::spawn(id) };
}
move fn Outer.finish(): i32 {
    return (move self.inner).finish();
}

fn drive<T: Session>(start: i32): i32 {
    var s = T::spawn(start);
    s.bump(5);
    let c = s.current();
    return c + (move s).finish();
}

fn main(): i32 {
    return drive<Outer>(10) - 30;
}
""",
            )
            self.build_and_run(ok, expected_rc=0)

            missing_static = self.write_file(
                "d07_missing_static.agni",
                """module d07_missing_static;
interface Session {
    fn Self::spawn(id: i32): Self;
    fn current(): i32;
    move fn finish(): i32;
}
struct Cell { v: i32; }
struct Inner: Session { id: own Cell; }
fn Inner::spawn(id: i32): Inner => Inner { id: new Cell { v: id } };
fn Inner.current(): i32 => self.id.v;
move fn Inner.finish(): i32 => self.id.v;

struct Outer: Session(inner) { inner: Inner; }
move fn Outer.finish(): i32 => (move self.inner).finish();
fn main(): i32 { return 0; }
""",
            )
            self.check_fail(
                missing_static,
                code="E0413",
                contains_all=("cannot be delegated through field 'inner'", "spawn"),
            )

            missing_move = self.write_file(
                "d07_missing_move.agni",
                """module d07_missing_move;
interface Session {
    fn Self::spawn(id: i32): Self;
    fn current(): i32;
    move fn finish(): i32;
}
struct Cell { v: i32; }
struct Inner: Session { id: own Cell; }
fn Inner::spawn(id: i32): Inner => Inner { id: new Cell { v: id } };
fn Inner.current(): i32 => self.id.v;
move fn Inner.finish(): i32 => self.id.v;

struct Outer: Session(inner) { inner: Inner; }
fn Outer::spawn(id: i32): Outer => Outer { inner: Inner::spawn(id) };
fn main(): i32 { return 0; }
""",
            )
            self.check_fail(
                missing_move,
                code="E0413",
                contains_all=("cannot be delegated through field 'inner'", "finish"),
            )

        # D08: private delegated field, public interface contract across module boundary,
        # returned borrow tied to self, escaping borrow rejected.
        def test_d08_private_field_cross_module_and_borrow_lifetime(self):
            self.write_file(
                "d08_mod.agni",
                """module d08_mod;
pub interface View {
    fn peek(): &i32 from self;
}
struct Secret: View {
    value: i32;
}
fn Secret.peek(): &i32 from self => &self.value;

pub struct Wrapper: View(secret) {
    secret: Secret;
}
pub fn Wrapper::make(v: i32): Wrapper {
    return Wrapper { secret: Secret { value: v } };
}
""",
            )
            ok_main = self.write_file(
                "d08_main.agni",
                """module d08_main;
import d08_mod;
fn read_view<T: d08_mod::View>(x: &T): i32 => *x.peek();
fn main(): i32 {
    let w = d08_mod::Wrapper::make(55);
    return read_view<d08_mod::Wrapper>(&w) - 55;
}
""",
            )
            self.build_and_run(ok_main, extra=("--module-root", self.tmp), expected_rc=0)

            escape = self.write_file(
                "d08_escape.agni",
                """module d08_escape;
import d08_mod;
fn escape(): &i32 {
    let w = d08_mod::Wrapper::make(55);
    return w.peek();
}
fn main(): i32 {
    return *escape();
}
""",
            )
            self.check_fail(
                escape,
                extra=("--module-root", self.tmp),
                code="E0204",
                contains="return",
            )

        # D09 & acceptance D-10 (§4.7 real std::io::Write comparison): handwritten vs delegated Output.
        def test_d09_d10_std_io_write_handwritten_vs_delegated(self):
            src = self.write_file(
                "d09_d10_write.agni",
                """module d09_d10_write;
import std::io;
import std::io::Write;
import std::io::IoError;
import std::io::ErrorKind;
import std::memory;
import std::collection::ArrayList;

struct TestSink: Write {
    written: ArrayList<u8>;
    max_chunk: usize;
    fail_after: usize;
    has_fail: bool;
    write_calls: usize;
}
fn TestSink::new(max_chunk: usize, has_fail: bool, fail_after: usize): TestSink {
    return TestSink {
        written: ArrayList<u8>::new(),
        max_chunk: max_chunk,
        fail_after: fail_after,
        has_fail: has_fail,
        write_calls: 0,
    };
}
mut fn TestSink.write(bytes: Slice<u8>): usize fails IoError {
    self.write_calls += 1;
    if (bytes.len() == 0) {
        return ok(0);
    }
    var n = bytes.len();
    if (n > self.max_chunk) {
        n = self.max_chunk;
    }
    if (self.has_fail) {
        let already = self.written.len();
        if (already >= self.fail_after) {
            return err(IoError { kind: ErrorKind::broken_pipe, code: 32 });
        }
        let room = self.fail_after - already;
        if (n > room) {
            n = room;
        }
    }
    self.written.extend_from_slice(bytes[0..n]);
    return ok(n);
}

struct HandOutput: Write {
    sink: TestSink;
}
mut fn HandOutput.write(bytes: Slice<u8>): usize fails IoError {
    return self.sink.write(bytes);
}

struct DelegOutput: Write(sink) {
    sink: TestSink;
}

fn bytes_equal(a: &ArrayList<u8>, b: &ArrayList<u8>): bool {
    if (a.len() != b.len()) { return false; }
    var i: usize = 0;
    while (i < a.len()) {
        if (a[i] != b[i]) { return false; }
        i += 1;
    }
    return true;
}

fn main(): i32 {
    // acceptance D-10: identical layout (size_of / align_of).
    if (memory::size_of<HandOutput>() != memory::size_of<DelegOutput>()) { return 1; }
    if (memory::align_of<HandOutput>() != memory::align_of<DelegOutput>()) { return 2; }

    // 1. Empty input.
    var h1 = HandOutput { sink: TestSink::new(3, false, 0) };
    var d1 = DelegOutput { sink: TestSink::new(3, false, 0) };
    match (io::write_all(&mut h1, "".bytes())) { ok() => {}, err(e) => { discard e; return 3; } }
    match (io::write_all(&mut d1, "".bytes())) { ok() => {}, err(e) => { discard e; return 4; } }
    if (h1.sink.write_calls != d1.sink.write_calls) { return 5; }
    if (!bytes_equal(&h1.sink.written, &d1.sink.written)) { return 6; }

    // 2. Short writes & complete write_all.
    let msg = "hello, agni world!";
    var h2 = HandOutput { sink: TestSink::new(3, false, 0) };
    var d2 = DelegOutput { sink: TestSink::new(3, false, 0) };
    match (io::write_all(&mut h2, msg.bytes())) { ok() => {}, err(e) => { discard e; return 7; } }
    match (io::write_all(&mut d2, msg.bytes())) { ok() => {}, err(e) => { discard e; return 8; } }
    if (h2.sink.written.len() != msg.bytes().len()) { return 9; }
    if (d2.sink.written.len() != msg.bytes().len()) { return 10; }
    if (h2.sink.write_calls != d2.sink.write_calls) { return 11; }
    if (h2.sink.write_calls != 6) { return 12; }
    if (!bytes_equal(&h2.sink.written, &d2.sink.written)) { return 13; }

    // 3. Injected IoError after accepted prefix (5 bytes).
    var h3 = HandOutput { sink: TestSink::new(3, true, 5) };
    var d3 = DelegOutput { sink: TestSink::new(3, true, 5) };
    var h_code: i32 = -1;
    var d_code: i32 = -2;
    var h_pipe = false;
    var d_pipe = false;
    match (io::write_all(&mut h3, msg.bytes())) {
        ok() => { return 14; },
        err(e) => {
            h_code = e.code;
            match (e.kind) { .broken_pipe => { h_pipe = true; }, _ => {} }
        }
    }
    match (io::write_all(&mut d3, msg.bytes())) {
        ok() => { return 15; },
        err(e) => {
            d_code = e.code;
            match (e.kind) { .broken_pipe => { d_pipe = true; }, _ => {} }
        }
    }
    if (!h_pipe || !d_pipe) { return 16; }
    if (h_code != 32 || d_code != 32) { return 17; }
    if (h3.sink.written.len() != 5 || d3.sink.written.len() != 5) { return 18; }
    if (h3.sink.write_calls != d3.sink.write_calls) { return 19; }
    if (h3.sink.write_calls != 3) { return 20; }
    if (!bytes_equal(&h3.sink.written, &d3.sink.written)) { return 21; }

    // Direct write call parity (no extra retry/flush).
    var h4 = HandOutput { sink: TestSink::new(4, false, 0) };
    var d4 = DelegOutput { sink: TestSink::new(4, false, 0) };
    var hn: usize = 0;
    var dn: usize = 0;
    match (h4.write(msg.bytes())) { ok(n) => { hn = n; }, err(e) => { discard e; return 22; } }
    match (d4.write(msg.bytes())) { ok(n) => { dn = n; }, err(e) => { discard e; return 23; } }
    if (hn != 4 || dn != 4) { return 24; }
    if (h4.sink.write_calls != 1 || d4.sink.write_calls != 1) { return 25; }
    if (!bytes_equal(&h4.sink.written, &d4.sink.written)) { return 26; }

    return 0;
}
""",
            )
            self.build_and_run(src, expected_rc=0, suffix="_debug")
            self.build_and_run(src, extra=("--release",), expected_rc=0, suffix="_release")

        def test_d09_noncopyable_payload_move_and_drop_counts(self):
            src = self.write_file(
                "d09_moves_drops.agni",
                """module d09_moves_drops;

ref struct Token {
    value: i32;
    drops: &mut i32;
}
drop fn Token(self: &mut Token) {
    *self.drops += 1;
}

interface Sink {
    mut fn accept(tok: Token): i32;
}

struct BaseSink: Sink {
    total: i32;
}
mut fn BaseSink.accept(tok: Token): i32 {
    self.total += tok.value;
    let v = tok.value;
    discard move tok;
    return v;
}

struct HandSink: Sink {
    inner: BaseSink;
}
mut fn HandSink.accept(tok: Token): i32 {
    return self.inner.accept(move tok);
}

struct DelegSink: Sink(inner) {
    inner: BaseSink;
}

fn send<S: Sink>(s: &mut S, tok: Token): i32 {
    return s.accept(move tok);
}

fn main(): i32 {
    var hand_drops: i32 = 0;
    var deleg_drops: i32 = 0;
    var h = HandSink { inner: BaseSink { total: 0 } };
    var d = DelegSink { inner: BaseSink { total: 0 } };

    let ht1 = Token { value: 11, drops: &mut hand_drops };
    let dt1 = Token { value: 11, drops: &mut deleg_drops };
    if (send<HandSink>(&mut h, move ht1) != send<DelegSink>(&mut d, move dt1)) { return 1; }

    let ht2 = Token { value: 29, drops: &mut hand_drops };
    let dt2 = Token { value: 29, drops: &mut deleg_drops };
    if (h.accept(move ht2) != d.accept(move dt2)) { return 2; }

    if (h.inner.total != 40 || d.inner.total != 40) { return 3; }
    if (hand_drops != 2 || deleg_drops != 2) { return 4; }
    if (hand_drops != deleg_drops) { return 5; }
    return 0;
}
""",
            )
            self.build_and_run(src, expected_rc=0)

    return [("OoStageETests", OoStageETests)]


def _section_oo_diagnostics_and_stdlib() -> list[tuple[str, type[unittest.TestCase]]]:
    """Stage F executable and compile-fail tests (Edition 3 §§1.2, 4.6, 5.4, I01-I07, P04-P05, G01-G11, B01-B05)."""
    import json
    import os
    import shutil
    import subprocess
    import sys
    import tempfile
    import unittest
    from pathlib import Path

    AGNI_EXE = get_compiler()
    WORK_ROOT = get_work_dir()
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


    class OoStageFTests(unittest.TestCase):
        def setUp(self):
            self.tmp = Path(tempfile.mkdtemp(prefix="agni-oo-f-", dir=str(WORK_ROOT)))
            self.cache = self.tmp / "cache"

        def tearDown(self):
            shutil.rmtree(self.tmp, ignore_errors=True)

        def write_file(self, rel, text):
            p = self.tmp / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_text(text, encoding="utf-8")
            return p

        def check_ok(self, src, extra=(), warn_contains=None):
            proc = run_cmd(
                AGNI_EXE,
                "check",
                src,
                "--language=2026",
                "--cache-root",
                self.cache,
                *extra,
                expected=0,
            )
            if warn_contains is not None:
                self.assertIn(warn_contains, proc.stderr)
            return proc

        def check_fail(self, src, extra=(), code=None, contains=None, contains_all=(), regex=None):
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
            for needle in contains_all:
                self.assertIn(needle, proc.stderr)
            if regex is not None:
                self.assertRegex(proc.stderr, regex)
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

        def build_and_run(self, src, extra=(), expected_rc=0, suffix=""):
            exe = self.tmp / (src.stem + suffix + (".exe" if os.name == "nt" else ""))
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

        # ------------------------------------------------------------------
        # Verbatim §1.2 examples::living (shorthand field + contextual call)
        # ------------------------------------------------------------------
        def test_verbatim_s12_examples_living(self):
            src = self.write_file(
                "s12_living.agni",
                """module examples::living;

interface Damageable {
    mut fn take_damage(amount: i32);
    fn remaining(): i32;
}
interface Healable {
    mut fn heal(amount: i32);
}
interface Living: Damageable, Healable {
    fn Self::spawn(): Self;
    fn is_alive(): bool => self.remaining() > 0;
}

struct Health: Living {
    current: i32;
    maximum: i32;
}
fn Health::create(maximum: i32): Health {
    return Health { current: maximum, maximum };
}
fn Health::spawn(): Health {
    return .create(100);
}
mut fn Health.take_damage(amount: i32) {
    if (amount >= self.current) {
        self.current = 0;
    } else {
        self.current -= amount;
    }
}
fn Health.remaining(): i32 => self.current;
mut fn Health.heal(amount: i32) {
    let next = self.current + amount;
    if (next > self.maximum) {
        self.current = self.maximum;
    } else {
        self.current = next;
    }
}

struct Player: Living(health) {
    health: Health;
}
fn Player::spawn(): Player {
    return Player { health: .create(100) };
}

fn strike<T: Damageable>(target: &mut T, amount: i32) {
    target.take_damage(amount);
}
fn mend(target: &mut Healable, amount: i32) {
    target.heal(amount);
}

fn main(): i32 {
    var player = Player::spawn();
    if (!player.is_alive() || player.remaining() != 100) { return 1; }
    strike<Player>(&mut player, 35);
    if (player.remaining() != 65) { return 2; }
    mend(&mut player, 20);
    if (player.remaining() != 85) { return 3; }
    strike<Player>(&mut player, 200);
    if (player.is_alive() || player.remaining() != 0) { return 4; }
    return 0;
}
""",
            )
            self.build_and_run(src, expected_rc=0)

        # ------------------------------------------------------------------
        # Verbatim §4.6 examples::wrappers (shorthand field + .create(80)/(100))
        # ------------------------------------------------------------------
        def test_verbatim_s46_examples_wrappers(self):
            src = self.write_file(
                "s46_wrappers.agni",
                """module examples::wrappers;

interface Damageable {
    mut fn take_damage(amount: i32);
    fn remaining(): i32;
}
interface Healable {
    mut fn heal(amount: i32);
}
interface Living: Damageable, Healable {
    fn Self::spawn(): Self;
    fn is_alive(): bool => self.remaining() > 0;
}

struct Health: Living {
    current: i32;
    maximum: i32;
}
fn Health::create(maximum: i32): Health {
    return Health { current: maximum, maximum };
}
fn Health::spawn(): Health {
    return .create(100);
}
mut fn Health.take_damage(amount: i32) {
    if (amount >= self.current) {
        self.current = 0;
    } else {
        self.current -= amount;
    }
}
fn Health.remaining(): i32 => self.current;
mut fn Health.heal(amount: i32) {
    let next = self.current + amount;
    if (next > self.maximum) {
        self.current = self.maximum;
    } else {
        self.current = next;
    }
}

struct Door: Damageable(health) {
    health: Health;
}
struct SealedDoor: Damageable(health) {
    health: Health;
    sealed: bool;
}
mut fn SealedDoor.take_damage(amount: i32) {
    if (!self.sealed) {
        self.health.take_damage(amount);
    }
}
struct Werewolf: Living(health) {
    health: Health;
}
fn Werewolf::spawn(): Werewolf {
    return Werewolf { health: .create(100) };
}

fn strike<T: Damageable>(target: &mut T, amount: i32) {
    target.take_damage(amount);
}
fn mend(target: &mut Healable, amount: i32) {
    target.heal(amount);
}

fn main(): i32 {
    var door = Door { health: .create(80) };
    var sealed = SealedDoor { health: .create(80), sealed: true };
    var wolf = Werewolf::spawn();

    strike<Door>(&mut door, 25);
    if (door.remaining() != 55) { return 1; }

    strike<SealedDoor>(&mut sealed, 40);
    if (sealed.remaining() != 80) { return 2; }
    sealed.sealed = false;
    strike<SealedDoor>(&mut sealed, 40);
    if (sealed.remaining() != 40) { return 3; }

    strike<Werewolf>(&mut wolf, 60);
    if (wolf.remaining() != 40) { return 4; }
    mend(&mut wolf, 15);
    if (wolf.remaining() != 55 || !wolf.is_alive()) { return 5; }
    return 0;
}
""",
            )
            self.build_and_run(src, expected_rc=0)

        # ------------------------------------------------------------------
        # I01-I02: Struct field shorthand & explicit/error cases
        # ------------------------------------------------------------------
        def test_i01_struct_field_shorthand_ok(self):
            src = self.write_file(
                "i01_ok.agni",
                """module i01_ok;
struct Config {
    x: i32;
    y: i32;
    z: i32 = 9;
    w: i32 = 12;
}
fn make_default(x: i32): Config {
    let y = x + 3;
    {
        let x = 100;
        let inner = Config { x, y, .. };
        if (inner.x != 100 || inner.y != 7 || inner.z != 9) {
            return Config { x: -1, y: -1, z: -1, w: -1 };
        }
    }
    return Config {
        x,
        y: y * 2,
        ..
    };
}
fn main(): i32 {
    let c = make_default(4);
    if (c.x != 4 || c.y != 14 || c.z != 9 || c.w != 12) { return 1; }
    let d: Config = Config { x: 1, y: 2, z: 3, w: 4, };
    if (d.x + d.y + d.z + d.w != 10) { return 2; }
    return 0;
}
""",
            )
            self.build_and_run(src, expected_rc=0)

        def test_i02_struct_field_shorthand_rejects(self):
            # Duplicate field via shorthand + explicit
            dup = self.write_file(
                "i02_dup.agni",
                """module i02_dup;
struct Point { x: i32; y: i32; }
fn main(): i32 {
    let x = 1;
    let y = 2;
    let p = Point { x, x: 3, y };
    return p.x;
}
""",
            )
            self.check_fail(dup, code="E0101", contains="duplicate initializer field 'x'")

            # Unknown field
            unknown = self.write_file(
                "i02_unknown.agni",
                """module i02_unknown;
struct Point { x: i32; y: i32; }
fn main(): i32 {
    let x = 1;
    let y = 2;
    let z = 3;
    let p = Point { x, y, z };
    return p.x;
}
""",
            )
            self.check_fail(unknown, code="E0100", contains="unknown field 'z'")

            # Missing field
            missing = self.write_file(
                "i02_missing.agni",
                """module i02_missing;
struct Point { x: i32; y: i32; }
fn main(): i32 {
    let x = 1;
    let p = Point { x };
    return p.x;
}
""",
            )
            self.check_fail(missing, code="E0103", contains="missing required initializer field 'y'")

            # Private field across modules
            self.write_file(
                "i02_priv_mod.agni",
                """module i02_priv_mod;
pub struct Secret {
    pub shown: i32;
    hidden: i32;
}
""",
            )
            priv = self.write_file(
                "i02_priv_use.agni",
                """module i02_priv_use;
import i02_priv_mod;
fn main(): i32 {
    let shown = 1;
    let hidden = 2;
    let s = i02_priv_mod::Secret { shown, hidden };
    return s.shown;
}
""",
            )
            self.check_fail(
                priv,
                extra=("--module-root", self.tmp),
                code="E0111",
                contains="field 'hidden' is private",
            )

            # Noncopyable field shorthand must reject implicit move; explicit `{ buf: move buf }` succeeds
            nc_fail = self.write_file(
                "i02_nc_fail.agni",
                """module i02_nc_fail;
struct Cell { v: i32; }
struct Buf { data: own Cell; }
struct Holder { buf: Buf; }
fn main(): i32 {
    let buf = Buf { data: new Cell { v: 42 } };
    let h = Holder { buf };
    return h.buf.data.v;
}
""",
            )
            self.check_fail(nc_fail, code="E0205", contains="requires explicit move")

            nc_ok = self.write_file(
                "i02_nc_ok.agni",
                """module i02_nc_ok;
struct Cell { v: i32; }
struct Buf { data: own Cell; }
struct Holder { buf: Buf; }
fn main(): i32 {
    let buf = Buf { data: new Cell { v: 42 } };
    let h = Holder { buf: move buf };
    return h.buf.data.v - 42;
}
""",
            )
            self.build_and_run(nc_ok, expected_rc=0)

        # ------------------------------------------------------------------
        # I03: Contextual enum variants and match arms
        # ------------------------------------------------------------------
        def test_i03_contextual_enum_variants(self):
            src = self.write_file(
                "i03_enum.agni",
                """module i03_enum;
enum Direction { north, south, east, west }
enum Event {
    quit,
    move_to { dir: Direction },
    resize { width: i32, height: i32 },
}
fn score_dir(d: Direction): i32 {
    return match d {
        .north => 1,
        .south => 2,
        .east => 3,
        .west => 4,
    };
}
fn handle(ev: Event): i32 {
    return match ev {
        .quit => 0,
        .move_to { dir } => score_dir(dir),
        .resize { width, height } => width * height,
    };
}
fn main(): i32 {
    let d: Direction = .north;
    if (score_dir(d) != 1) { return 1; }
    if (score_dir(.west) != 4) { return 2; }
    let ev: Event = .resize { width: 8, height: 6 };
    if (handle(ev) != 48) { return 3; }
    if (handle(.move_to { dir: .east }) != 3) { return 4; }
    if (handle(.quit) != 0) { return 5; }
    return 0;
}
""",
            )
            self.build_and_run(src, expected_rc=0)

        # ------------------------------------------------------------------
        # I04-I05: Contextual calls (ok + negative controls)
        # ------------------------------------------------------------------
        def test_i04_contextual_calls_ok(self):
            src = self.write_file(
                "i04_ok.agni",
                """module i04_ok;
import std::string::StringView;
enum LoadErr { missing }
struct Vec2 { x: i32; y: i32; }
fn Vec2::zero(): Vec2 => Vec2 { x: 0, y: 0 };
fn Vec2::create(n: i32): Vec2 => Vec2 { x: n, y: n };

struct Health { current: i32; maximum: i32; }
fn Health::create(maximum: i32): Health => Health { current: maximum, maximum };
fn Health::spawn(): Health => .create(100);
fn Health::load(path: StringView): Health fails LoadErr {
    if (path == "") { return err(.missing); }
    return ok(.create(75));
}

struct Outer { pos: Vec2; hp: Health; }
fn make_outer(): Outer {
    return Outer { pos: .zero(), hp: .spawn() };
}
fn take_vec(v: Vec2): i32 => v.x + v.y;
fn make_zero(): Vec2 => .zero();
fn load_hp(path: StringView): Health fails LoadErr {
    let h: Health = try .load(path);
    return ok(h);
}
async fn fetch_hp(): Health {
    return .create(55);
}
async fn use_async(): i32 {
    let h: Health = await fetch_hp();
    return h.current;
}
async fn fetch_hp_fallible(ok_flag: bool): Health fails LoadErr {
    if (!ok_flag) { return err(.missing); }
    return ok(.create(66));
}
async fn use_try_await(): i32 fails LoadErr {
    let h: Health = try await fetch_hp_fallible(true);
    return ok(h.current);
}

async fn main(): i32 {
    let p: Vec2 = .zero();
    if (p.x != 0 || p.y != 0) { return 1; }
    let q = make_zero();
    if (q.x != 0 || q.y != 0) { return 2; }
    if (take_vec(.create(5)) != 10) { return 3; }
    let o = make_outer();
    if (o.pos.x != 0 || o.hp.current != 100) { return 4; }
    match load_hp("save.dat") {
        ok(h) => { if (h.current != 75) { return 5; } },
        err(_) => { return 6; },
    }
    if (await use_async() != 55) { return 7; }
    match await use_try_await() {
        ok(v) => { if (v != 66) { return 8; } },
        err(_) => { return 9; },
    }
    return 0;
}
""",
            )
            self.build_and_run(src, expected_rc=0)

        def test_i05_contextual_calls_reject(self):
            # Untyped local `let p = .zero();`
            untyped = self.write_file(
                "i05_untyped.agni",
                """module i05_untyped;
struct Vec2 { x: i32; }
fn Vec2::zero(): Vec2 => Vec2 { x: 0 };
fn main(): i32 {
    let p = .zero();
    return p.x;
}
""",
            )
            self.check_fail(untyped, code="E0102", contains="without an expected type")

            # Instance method called contextually (`.damage(5)`)
            inst = self.write_file(
                "i05_instance.agni",
                """module i05_instance;
struct Health { current: i32; }
mut fn Health.damage(n: i32) { self.current -= n; }
fn main(): i32 {
    let h: Health = .damage(5);
    return h.current;
}
""",
            )
            self.check_fail(inst, code="E0102", contains="requires an instance receiver")

            # Private factory across modules
            self.write_file(
                "i05_priv_mod.agni",
                """module i05_priv_mod;
pub struct Token { id: i32; }
fn Token::secret(): Token => Token { id: 1 };
""",
            )
            priv = self.write_file(
                "i05_priv_use.agni",
                """module i05_priv_use;
import i05_priv_mod;
fn main(): i32 {
    let t: i05_priv_mod::Token = .secret();
    return 0;
}
""",
            )
            self.check_fail(priv, extra=("--module-root", self.tmp), code="E0111", contains="private")

            # Missing `try` on fallible contextual call
            miss_try = self.write_file(
                "i05_miss_try.agni",
                """module i05_miss_try;
import std::string::StringView;
enum Err { bad }
struct Doc { n: i32; }
fn Doc::load(s: StringView): Doc fails Err => ok(Doc { n: 1 });
fn run(): Doc fails Err {
    let d: Doc = .load("a");
    return ok(d);
}
fn main(): i32 => 0;
""",
            )
            self.check_fail(miss_try, code="E0102", contains_all=("Doc", "Result"))

            # Unconstrained generic consumer `consume(.empty())`
            uncon = self.write_file(
                "i05_unconstrained.agni",
                """module i05_unconstrained;
struct Box<T> { val: i32; }
fn Box::empty(): Box<T> => Box<T> { val: 0 };
fn consume<T>(x: T): i32 => 0;
fn main(): i32 {
    return consume(.empty());
}
""",
            )
            self.check_fail(uncon, code="E0102", contains="cannot infer type parameter 'T'")

            # Chained contextual call `.make().finish()`
            chain = self.write_file(
                "i05_chain.agni",
                """module i05_chain;
struct Builder { v: i32; }
struct Built { v: i32; }
fn Builder::make(): Builder => Builder { v: 1 };
fn Builder.finish(): Built => Built { v: self.v };
fn main(): i32 {
    let b: Built = .make().finish();
    return b.v;
}
""",
            )
            self.check_fail(chain, code="E0102", contains="cannot resolve contextual call")

            # Genuine cyclic / ungrounded contextual inference (no undeclared forward ref)
            cyc = self.write_file(
                "i05_cycle.agni",
                """module i05_cycle;
struct Vec2 { x: i32; }
fn Vec2::zero(): Vec2 => Vec2 { x: 0 };
fn identity<T>(x: T): T => x;
fn main(): i32 {
    let x = identity(.zero());
    return 0;
}
""",
            )
            self.check_fail(cyc, code="E0102", contains="cannot infer type parameter 'T'")

        # ------------------------------------------------------------------
        # I06-I07: §5.4 generic call inference & expr-bodied void vs value
        # ------------------------------------------------------------------
        def test_i06_s54_generic_tests(self):
            ok_src = self.write_file(
                "i06_ok.agni",
                """module i06_ok;
struct List<T> { len: usize; }
fn List::empty(): List<T> => List<T> { len: 0 };
fn empty<T>(): List<T> => List<T> { len: 0 };
fn identity<T>(x: T): T => x;

interface Spawnable {
    fn Self::spawn(): Self;
}
struct Player: Spawnable { hp: i32; }
fn Player::spawn(): Player => Player { hp: 100 };
struct Other { x: i32; }
fn spawn<T: Spawnable>(): T => T::spawn();

fn main(): i32 {
    let a = empty<u32>();
    let xs: List<u32> = empty();
    let b: List<u32> = .empty();
    let c: List<u32> = List<u32>::empty();
    let n: i32 = identity(42);
    let p: Player = spawn();
    if (a.len != 0 || xs.len != 0 || b.len != 0 || c.len != 0) { return 1; }
    if (n != 42 || p.hp != 100) { return 2; }
    return 0;
}
""",
            )
            self.build_and_run(ok_src, expected_rc=0)

            for label, body, code, contains_all in (
                ("unconstrained_empty", "let xs = empty();", "E0102", ("cannot infer", "T")),
                ("conflicting_empty", "let xs: List<u32> = empty<u8>();", "E0102", ("List<u32>", "List<u8>")),
                ("unconforming_spawn", "let bad: Other = spawn();", "E0414", ("Other", "Spawnable")),
            ):
                src = self.write_file(
                    f"i06_fail_{label}.agni",
                    f"""module i06_fail_{label};
    struct List<T> {{ len: usize; }}
    fn empty<T>(): List<T> => List<T> {{ len: 0 }};
    interface Spawnable {{ fn Self::spawn(): Self; }}
    struct Player: Spawnable {{ hp: i32; }}
    fn Player::spawn(): Player => Player {{ hp: 100 }};
    struct Other {{ x: i32; }}
    fn spawn<T: Spawnable>(): T => T::spawn();
    fn main(): i32 {{
        {body}
        return 0;
    }}
    """,
                )
                self.check_fail(src, code=code, contains_all=contains_all)

        def test_i07_expr_bodied_void_vs_value(self):
            src = self.write_file(
                "i07_ok.agni",
                """module i07_ok;
struct Counter { n: i32; }
mut fn Counter.bump() { self.n += 1; }
mut fn Counter.inc() => self.bump();
fn Counter.value(): i32 => self.n;
fn main(): i32 {
    var c = Counter { n: 3 };
    c.inc();
    c.inc();
    return c.value() - 5;
}
""",
            )
            self.build_and_run(src, expected_rc=0)

            bad = self.write_file(
                "i07_bad.agni",
                """module i07_bad;
struct Counter { n: i32; }
mut fn Counter.bump() { self.n += 1; }
mut fn Counter.bad(): i32 => self.bump();
fn main(): i32 => 0;
""",
            )
            self.check_fail(bad, code="E0102", contains_all=("i32", "void"))

        # ------------------------------------------------------------------
        # P04-P05: Import/order invariance, competing defaults, `_` rules
        # ------------------------------------------------------------------
        def test_p04_import_and_order_invariance_and_competing_defaults(self):
            self.write_file(
                "p04_unused_a.agni",
                """module p04_unused_a;
pub struct Noise { x: i32; }
pub fn Noise::zero(): Noise => Noise { x: 999 };
""",
            )
            self.write_file(
                "p04_unused_b.agni",
                """module p04_unused_b;
pub struct Extra { y: i32; }
pub fn Extra::zero(): Extra => Extra { y: 888 };
""",
            )
            base = self.write_file(
                "p04_base.agni",
                """module p04_base;
struct Target { x: i32; }
fn Target::zero(): Target => Target { x: 7 };
fn main(): i32 {
    let t: Target = .zero();
    return t.x - 7;
}
""",
            )
            with_imports = self.write_file(
                "p04_imports.agni",
                """module p04_imports;
import p04_unused_b;
import p04_unused_a;
fn main(): i32 {
    let t: Target = .zero();
    return t.x - 7;
}
fn Target::zero(): Target => Target { x: 7 };
struct Target { x: i32; }
""",
            )
            self.build_and_run(base, extra=("--module-root", self.tmp), expected_rc=0)
            self.build_and_run(with_imports, extra=("--module-root", self.tmp), expected_rc=0)

            compete = self.write_file(
                "p04_compete.agni",
                """module p04_compete;
interface A { fn ping(): i32 => 1; }
interface B { fn ping(): i32 => 2; }
interface C: A, B {}
struct S: C {}
fn main(): i32 => 0;
""",
            )
            self.check_fail(compete, code="E0416", contains_all=("ping", "A", "B"))

        def test_p05_underscore_preserved_and_rejected_as_generic_placeholder(self):
            ok_src = self.write_file(
                "p05_ok.agni",
                """module p05_ok;
enum Kind { a, b }
fn main(): i32 {
    let _hidden = 1_000;
    discard 2_000;
    let k: Kind = .a;
    let r = match k {
        .a => 3,
        _ => 4,
    };
    return (_hidden + r) - 1_003;
}
""",
            )
            self.build_and_run(ok_src, expected_rc=0)

            bad_ph = self.write_file(
                "p05_generic_placeholder.agni",
                """module p05_generic_placeholder;
struct Pair<A, B> { a: A; b: B; }
fn make_pair<A, B>(a: A, b: B): Pair<A, B> => Pair<A, B> { a, b };
fn main(): i32 {
    let p = make_pair<_, i32>(1, 2);
    return p.b;
}
""",
            )
            self.check_fail(bad_ph, code="E0102", contains="'_' is not a type-argument placeholder")

        # ------------------------------------------------------------------
        # G01-G03: Explicit prefix generics, malformed slots, const/phantom
        # ------------------------------------------------------------------
        def test_g01_prefix_generics_and_owner_member_generics(self):
            src = self.write_file(
                "g01_ok.agni",
                """module g01_ok;
enum IoErr { eof }
interface Reader { mut fn read_byte(): u8; }
interface Decode { fn Self::decode_from(b: u8): Self fails IoErr; }
struct FileReader: Reader { v: u8; }
mut fn FileReader.read_byte(): u8 => self.v;
struct Player: Decode { hp: u8; }
fn Player::decode_from(b: u8): Player fails IoErr => ok(Player { hp: b });

fn deserialize<T: Decode, R: Reader>(r: &mut R): T fails IoErr {
    return T::decode_from(r.read_byte());
}

struct Store<V> { value: V; }
fn Store::map<K>(k: K, v: V): i32 => 10;

fn run(): i32 fails IoErr {
    var file = FileReader { v: 100 };
    let p1 = try deserialize<Player, FileReader>(&mut file);
    let p2 = try deserialize<Player>(&mut file);
    let c: Player = try deserialize(&mut file);
    let m = Store<u32>::map<u64>(1, 2);
    return ok(((p1.hp as i32) + (p2.hp as i32) + (c.hp as i32) + m) - 310);
}
fn main(): i32 {
    match run() {
        ok(v) => { return v; },
        err(_) => { return 99; },
    }
}
""",
            )
            self.build_and_run(src, expected_rc=0)

        def test_g02_malformed_generic_slots_rejected(self):
            cases = (
                ("empty_angles", "let x = f<>();", "E0003", r"at least one argument"),
                ("empty_slot", "let x = f<i32,,u32>(1, 2);", "E0003", r"empty type argument in generic argument list"),
                ("excess_slot", "let x = f<i32, u32, bool>(1, 2);", "E0102", r"(takes 2 type arguments, got 3|too many type arguments)"),
                ("wrong_bound", "let x = bounded<No>(No { v: 0 });", "E0414", r"does not implement Yes"),
                ("invisible_fn_slot", "let x = call_cb<i32, i32>(1, fn(a) => a + 1);", "E0414", r"does not implement Fn"),
            )
            for label, stmt, code, rx in cases:
                src = self.write_file(
                    f"g02_{label}.agni",
                    f"""module g02_{label};
    interface Yes {{ fn ok(): i32; }}
    struct No {{ v: i32; }}
    fn f<A, B>(a: A, b: B): i32 => 0;
    fn bounded<T: Yes>(t: T): i32 => t.ok();
    fn call_cb<T, F: Fn(T): T>(x: T, cb: F): T => cb(x);
    fn main(): i32 {{
        {stmt}
        return 0;
    }}
    """,
                )
                self.check_fail(src, code=code, regex=rx)

        def test_g03_owner_fn_arity_defaults_const_len_and_phantom(self):
            ok_src = self.write_file(
                "g03_ok.agni",
                """module g03_ok;
interface Pair<T, U = i32> { fn first(): T; }
struct Box2<T: Copy, U: Copy>: Pair<T, U> { first_val: T; second: U; }
fn Box2.first(): T => self.first_val;
fn Box2.pair<V>(extra: V): i32 => 1;
fn sum_len<T, const N: usize>(arr: &T[N]): usize => N;
struct Marker<T> { tag: i32; }
fn make_marker<T>(tag: i32): Marker<T> => Marker<T> { tag };

fn main(): i32 {
    let b = Box2<u32, i32> { first_val: 1, second: 2 };
    let f = b.first();
    let r = b.pair<bool>(true);
    let arr: i32[4] = [1, 2, 3, 4];
    let n = sum_len(&arr);
    let m: Marker<u64> = make_marker(5);
    if (f != 1 || r != 1 || n != 4 || m.tag != 5) { return 1; }
    return 0;
}
""",
            )
            self.build_and_run(ok_src, expected_rc=0)

            phantom_fail = self.write_file(
                "g03_phantom_fail.agni",
                """module g03_phantom_fail;
struct Marker<T> { tag: i32; }
fn make_marker<T>(tag: i32): Marker<T> => Marker<T> { tag };
fn main(): i32 {
    let m = make_marker(5);
    return m.tag;
}
""",
            )
            self.check_fail(phantom_fail, code="E0102", contains_all=("cannot infer", "T"))

        # ------------------------------------------------------------------
        # G04-G06: Argument order symmetry, numeric literals, finalization
        # ------------------------------------------------------------------
        def test_g04_argument_order_symmetry(self):
            src = self.write_file(
                "g04_ok.agni",
                """module g04_ok;
struct Vec2 { x: f32; y: f32; }
fn Vec2::zero(): Vec2 => Vec2 { x: 0.0, y: 0.0 };
fn maximum<T>(a: T, b: T): T => a;
fn interpolate<T>(a: T, b: T, t: f32): T => a;
fn main(): i32 {
    let count: u64 = 42;
    let m1 = maximum(count, 10);
    let m2 = maximum(10, count);
    let origin = Vec2 { x: 1.0, y: 2.0 };
    let i1 = interpolate(origin, .zero(), 0.5);
    let i2 = interpolate(.zero(), origin, 0.5);
    if (m1 != 42 || m2 != 10) { return 1; }
    if (i1.x != 1.0 || i2.x != 0.0) { return 2; }
    return 0;
}
""",
            )
            self.build_and_run(src, expected_rc=0)

        def test_g05_g06_numeric_literals_finalization_and_range_errors(self):
            ok_src = self.write_file(
                "g05_ok.agni",
                """module g05_ok;
fn main(): i32 {
    let width: u32 = 20;
    let a = width / 2;
    let b = 2 * width;
    let speed: f32 = 4.0;
    let c = speed * 2.0;
    let d = 0.5 * speed;
    let ok_cmp = speed > 0.0;
    let n = 1;
    let check_n: i32 = n;
    if (a != 10 || b != 40) { return 1; }
    if (c != 8.0 || d != 2.0 || !ok_cmp) { return 2; }
    if (check_n != 1) { return 3; }
    return 0;
}
""",
            )
            self.build_and_run(ok_src, expected_rc=0)

            # Range error `maximum(count_u8, 300)` linking `count_u8`
            range_err = self.write_file(
                "g06_range.agni",
                """module g06_range;
fn maximum<T>(a: T, b: T): T => a;
fn main(): i32 {
    let count_u8: u8 = 5;
    let r = maximum(count_u8, 300);
    return 0;
}
""",
            )
            self.check_fail(
                range_err,
                code="E0102",
                contains_all=("integer literal '300' is outside the range of u8", "count_u8"),
            )

            # No retroactive retyping of `let n = 1;`
            no_retro = self.write_file(
                "g06_no_retro.agni",
                """module g06_no_retro;
fn take_u64(v: u64): u64 => v;
fn main(): i32 {
    let n = 1;
    let x = take_u64(n);
    return 0;
}
""",
            )
            self.check_fail(no_retro, code="E0102", contains_all=("u64", "i32"))

            # Mismatched concrete widths rejected
            mismatch = self.write_file(
                "g06_mismatch.agni",
                """module g06_mismatch;
fn maximum<T>(a: T, b: T): T => a;
fn main(): i32 {
    let a: u32 = 1;
    let b: u64 = 2;
    let r = maximum(a, b);
    return 0;
}
""",
            )
            self.check_fail(mismatch, code="E0102", contains_all=("u32", "u64"))

        # ------------------------------------------------------------------
        # G07-G08: Swapped branches, try/await/??/ok/err, deferred cleanup
        # ------------------------------------------------------------------
        def test_g07_g08_branches_try_await_nullish_and_defer(self):
            src = self.write_file(
                "g07_ok.agni",
                """module g07_ok;
import std::string::StringView;
enum Direction { north, south }
enum LoadErr { fail }
struct Vector3 { x: i32; y: i32; z: i32; }
fn Vector3::zero(): Vector3 => Vector3 { x: 0, y: 0, z: 0 };
fn Vector3::load(path: StringView): Vector3 fails LoadErr {
    if (path == "") { return err(.fail); }
    return ok(Vector3 { x: 1, y: 2, z: 3 });
}
async fn load_async(path: StringView): Vector3 fails LoadErr {
    return Vector3::load(path);
}
fn maybe_val(flag: bool): i32? {
    if (flag) { return 9; }
    return null;
}
fn run(c: bool, cleanup: &mut i32): i32 fails LoadErr {
    defer { *cleanup += 1; }
    let v1 = if (c) { .zero() } else { Vector3::zero() };
    let v2 = if (!c) { Vector3::zero() } else { .zero() };
    let dirs = [.north, Direction::south];
    let u64_val: u64 = 7;
    let nums = [1, u64_val];
    let loaded: Vector3 = try .load("ok");
    let got = maybe_val(false) ?? 4;
    if (v1.x != v2.x || nums[0] + nums[1] != 8 || loaded.z != 3 || got != 4) {
        return ok(1);
    }
    let d_ok = match dirs[0] { .north => true, .south => false, };
    if (!d_ok) { return ok(2); }
    return ok(0);
}
async fn main(): i32 {
    var cleanup = 0;
    match run(true, &mut cleanup) {
        ok(code) => {
            if (code != 0) { return code; }
        },
        err(_) => { return 9; },
    }
    if (cleanup != 1) { return 8; }
    match await load_async("ok") {
        ok(v) => { return v.y - 2; },
        err(_) => { return 10; },
    }
}
""",
            )
            self.build_and_run(src, expected_rc=0)

        # ------------------------------------------------------------------
        # G09: Generic callback before & after concrete arg, moved capture
        # ------------------------------------------------------------------
        def test_g09_generic_callback_inference_and_move_capture(self):
            src = self.write_file(
                "g09_ok.agni",
                """module g09_ok;
struct Cell { v: i32; }
struct Vec2 { x: i32; }
fn Vec2::unit(): Vec2 => Vec2 { x: 1 };
fn apply_cb_first<T, F: Fn(T): T>(cb: F, x: T): T => cb(move x);
fn apply_cb_last<T, F: Fn(T): T>(x: T, cb: F): T => cb(move x);
fn make_vec<F: Fn(): Vec2>(cb: F): Vec2 => cb();

fn main(): i32 {
    let count: u32 = 41;
    let r1 = apply_cb_first(fn(x) => x + 1, count);
    let r2 = apply_cb_last(count, fn(x) => x + 1);
    let v = make_vec(fn(): Vec2 => .unit());
    let owned = new Cell { v: 5 };
    let reader = fn [move owned](): i32 => owned.v;
    if (r1 != 42 || r2 != 42 || v.x != 1 || reader() != 5) { return 1; }
    return 0;
}
""",
            )
            self.build_and_run(src, expected_rc=0)

        # ------------------------------------------------------------------
        # G10: Unknown-owner cycle, unconstrained empty, nonreturning arm
        # ------------------------------------------------------------------
        def test_g10_cycles_empty_and_nonreturning_arm(self):
            nonret = self.write_file(
                "g10_nonret.agni",
                """module g10_nonret;
fn pick(c: bool): i32 {
    let x = if (c) { return 0; } else { 42 };
    return x - 42;
}
fn main(): i32 => pick(false) + pick(true);
""",
            )
            self.build_and_run(nonret, expected_rc=0)

            unk_cycle = self.write_file(
                "g10_cycle.agni",
                """module g10_cycle;
struct A { n: i32; }
fn A::zero(): A => A { n: 0 };
fn wrap<T>(v: T): T => v;
fn main(): i32 {
    let x = wrap(.from_y(wrap(.zero())));
    return 0;
}
""",
            )
            self.check_fail(unk_cycle, code="E0102", contains="cannot infer type parameter 'T'")

            uncon_empty = self.write_file(
                "g10_empty.agni",
                """module g10_empty;
struct Holder<T> { n: i32; }
fn empty<T>(): Holder<T> => Holder<T> { n: 0 };
fn main(): i32 {
    let e = empty();
    return e.n;
}
""",
            )
            self.check_fail(uncon_empty, code="E0102", contains_all=("cannot infer", "T"))

        # ------------------------------------------------------------------
        # G11: Move/borrow safety & observable argument evaluation order
        # ------------------------------------------------------------------
        def test_g11_move_borrow_and_eval_order(self):
            move_conflict = self.write_file(
                "g11_move_conflict.agni",
                """module g11_move_conflict;
struct Cell { v: i32; }
struct OwnBox { p: own Cell; }
fn pair(a: OwnBox, b: &OwnBox): i32 => a.p.v + b.p.v;
fn main(): i32 {
    let x = OwnBox { p: new Cell { v: 3 } };
    return pair(move x, &x);
}
""",
            )
            self.check_fail(move_conflict, code="E0201", contains="moved")

            borrow_conflict = self.write_file(
                "g11_borrow_conflict.agni",
                """module g11_borrow_conflict;
fn touch(a: &mut i32, b: &i32): i32 => *a + *b;
fn main(): i32 {
    var x = 1;
    return touch(&mut x, &x);
}
""",
            )
            self.check_fail(borrow_conflict, code="E0202", contains="conflicts with exclusive loan")

            order_src = self.write_file(
                "g11_order.agni",
                """module g11_order;
fn step(log: &mut i32, digit: i32): i32 {
    *log = *log * 10 + digit;
    return digit;
}
fn combine<T>(a: T, b: T, c: T): i32 => 6;
fn main(): i32 {
    var log = 0;
    let s = combine(step(&mut log, 1), step(&mut log, 2), step(&mut log, 3));
    if (s != 6 || log != 123) { return 1; }
    return 0;
}
""",
            )
            self.build_and_run(order_src, expected_rc=0)

        # ------------------------------------------------------------------
        # B01-B02: Borrow provenance defaults, narrowing, W0933, cross-module
        # ------------------------------------------------------------------
        def test_b01_b02_borrow_from_defaults_and_w0933(self):
            view_mod = self.write_file(
                "b01_view_mod.agni",
                """module b01_view_mod;
pub ref struct Table {
    pub a: &i32;
    pub b: &i32;
}
pub fn Table.view_a(): &i32 => self.a;
pub fn Table.view_a_explicit(): &i32 from self => self.a;
pub fn Table.view_a_field(): &i32 from self.a => self.a;
pub fn pick_first(x: &i32): &i32 => x;
pub fn pick_union(x: &i32, y: &i32): &i32 => x;
pub fn narrow_table(table: &Table, other: &i32): &i32 from table => table.a;
""",
            )
            caller = self.write_file(
                "b01_caller.agni",
                """module b01_caller;
import b01_view_mod;
async fn read_borrowed_field(t: &b01_view_mod::Table): i32 => *t.a;
async fn main(): i32 {
    let va = 7;
    let vb = 9;
    let t = b01_view_mod::Table { a: &va, b: &vb };
    var other = 3;
    let r1 = t.view_a();
    let r2 = b01_view_mod::pick_first(&other);
    let r3 = b01_view_mod::pick_union(t.a, &other);
    let r5 = await read_borrowed_field(&t);
    if (*r1 != 7 || *r2 != 3 || *r3 != 7 || r5 != 7) { return 1; }
    // Explicit `from table` narrows provenance so `other` remains disjoint and mutable.
    let r4 = b01_view_mod::narrow_table(&t, &other);
    other = 10;
    if (*r4 != 7 || other != 10) { return 2; }
    return 0;
}
""",
            )
            self.build_and_run(caller, extra=("--module-root", self.tmp), expected_rc=0)
            warn_proc = self.check_ok(
                view_mod,
                extra=("--module-root", self.tmp, "--lint"),
                warn_contains="W0933",
            )
            explicit_line = next(
                i for i, line in enumerate(view_mod.read_text(encoding="utf-8").splitlines(), 1)
                if "fn Table.view_a_explicit(" in line
            )
            w0933_lines = [line for line in warn_proc.stderr.splitlines() if "W0933" in line]
            self.assertTrue(
                any(f":{explicit_line}:" in line and "from self" in line for line in w0933_lines),
                f"expected W0933 targeting view_a_explicit (line {explicit_line}), got:\n{warn_proc.stderr}",
            )
            self.assertFalse(
                any("from self.a" in line for line in w0933_lines),
                f"did not expect W0933 on narrowed `from self.a`, got:\n{warn_proc.stderr}",
            )

        # ------------------------------------------------------------------
        # B03: Typed vs untyped destructuring, nested rename, private/linear
        # ------------------------------------------------------------------
        def test_b03_destructuring_typed_and_untyped(self):
            ok_src = self.write_file(
                "b03_ok.agni",
                """module b03_ok;
struct Inner { z: i32; }
struct Pos { x: i32; y: i32; inner: Inner; extra: i32; }
fn main(): i32 {
    let pos = Pos { x: 3, y: 4, inner: Inner { z: 5 }, extra: 9 };
    let { x, y, .. } = pos;
    let Pos { x: px, inner: Inner { z: pz }, .. } = pos;
    if (x + y != 7 || px + pz != 8) { return 1; }
    return 0;
}
""",
            )
            self.build_and_run(ok_src, expected_rc=0)

            self.write_file(
                "b03_priv_mod.agni",
                """module b03_priv_mod;
pub struct Secret { pub a: i32; b: i32; }
pub fn make(): Secret => Secret { a: 1, b: 2 };
""",
            )
            priv_fail = self.write_file(
                "b03_priv_use.agni",
                """module b03_priv_use;
import b03_priv_mod;
fn main(): i32 {
    let { a, b } = b03_priv_mod::make();
    return a + b;
}
""",
            )
            self.check_fail(
                priv_fail,
                extra=("--module-root", self.tmp),
                code="E0111",
                contains="field 'b' is private",
            )

            linear_fail = self.write_file(
                "b03_linear.agni",
                """module b03_linear;
linear struct Txn { id: i32; }
struct Wrap { n: i32; t: Txn; }
fn main(): i32 {
    let w = Wrap { n: 1, t: Txn { id: 2 } };
    let { n, .. } = move w;
    return n;
}
""",
            )
            self.check_fail(linear_fail, code="E0208", contains="linear field 't'")

        # ------------------------------------------------------------------
        # B04: §11.1 Shorthand closures (production Beta2026)
        # ------------------------------------------------------------------
        def test_b04_shorthand_closures_production_and_rejects(self):
            ok_src = self.write_file(
                "b04_ok.agni",
                """module b04_ok;
struct Item {
    active: bool;
    key: i32;
}
struct Cell {
    v: i32;
}
struct NonCopy {
    p: own Cell;
}
struct Holder {
    v: i32;
}
fn Holder.m(): i32 => self.v;
fn refresh(): i32 => 14;
fn consume_nc(r: NonCopy): i32 => r.p.v;

fn apply<T, F: Fn(T): T>(x: T, cb: F): T => cb(move x);
fn apply_cb<T, F: Fn(T): T>(cb: F, x: T): T => cb(move x);
fn apply_pair<F: Fn(i32, i32): i32>(a: i32, b: i32, cb: F): i32 => cb(a, b);
fn apply_item<F: Fn(Item): bool>(item: Item, cb: F): bool => cb(item);
fn apply_cmp<F: Fn(Item, Item): bool>(a: Item, b: Item, cb: F): bool => cb(a, b);
fn apply_zero<F: Fn(): i32>(cb: F): i32 => cb();
fn apply_mut_zero<F: FnMut()>(var cb: F) { cb(); }
fn apply_mut_arg<F: FnMut(i32)>(x: i32, var cb: F) { cb(x); }
fn apply_once<T, F: FnOnce(T): T>(x: T, cb: F): T => cb(move x);
fn apply_once_zero<F: FnOnce(): i32>(cb: F): i32 => cb();
fn apply_nested(cb: fn(i32): fn(i32): i32, a: i32, b: i32): i32 => cb(a)(b);
fn apply_pred<F: Fn(i32): bool>(cb: F, x: i32): bool => cb(x);
fn bump_counter(c: &mut i32) { *c += 1; }
fn add_to(c: &mut i32, delta: i32) { *c += delta; }

fn main(): i32 {
    let it_a = Item { active: true, key: 3 };
    let it_b = Item { active: false, key: 8 };

    // Single param expression & parenthesized single param
    if (!apply_item(it_a, x => x.active)) { return 1; }
    if (apply_item(it_b, x => x.active)) { return 2; }
    if (apply(10, x => x + 1) != 11) { return 3; }
    if (apply(6, (x) => x * 2) != 12) { return 4; }

    // Multi-param expressions
    if (!apply_cmp(it_a, it_b, (a, b) => a.key < b.key)) { return 5; }
    if (apply_cmp(it_b, it_a, (a, b) => a.key < b.key)) { return 6; }
    if (apply_pair(7, 8, (a, b) => a + b) != 15) { return 7; }

    // Zero-param expression & block
    if (apply_zero(() => refresh()) != 14) { return 8; }
    if (apply_zero(() => { return 7; }) != 7) { return 9; }

    // Block body with void side effect & explicit return
    var total = 0;
    apply_mut_arg(6, x => { total += x; });
    apply_mut_arg(4, x => { total += x; });
    if (total != 10) { return 10; }
    if (apply(5, x => { let d = x * 2; return d + 1; }) != 11) { return 11; }

    // Nested right-associative arrow (non-capturing inner fits fn(i32): fn(i32): i32)
    let nested: fn(i32): fn(i32): i32 = x => y => y * 2 + 1;
    if (apply_nested(nested, 9, 4) != 9) { return 12; }

    // Generic callback inference: forward & reversed argument order
    if (apply(10, x => x + 5) != 15) { return 13; }
    if (apply_cb(x => x + 5, 10) != 15) { return 14; }

    // Capture inference: immutable `&`, mutable `&mut` (FnMut), noncopyable move-out (FnOnce), Copy
    let shared_nc = NonCopy { p: new Cell { v: 13 } };
    if (apply_zero(() => shared_nc.p.v) != 13) { return 15; }
    var mut_acc = 1;
    apply_mut_zero(() => { mut_acc += 9; });
    if (mut_acc != 10) { return 16; }
    let move_nc = NonCopy { p: new Cell { v: 17 } };
    if (apply_once_zero(() => consume_nc(move move_nc)) != 17) { return 17; }
    let copy_bias: i32 = 5;
    if (apply(10, x => x + copy_bias) != 15) { return 18; }

    // Retained explicit forms side-by-side
    let r = NonCopy { p: new Cell { v: 20 } };
    if (apply(41, fn(x) => x + 1) != 42) { return 19; }
    if (apply(40, fn(x: i32): i32 => x + 1) != 41) { return 20; }
    if (apply_once(2, fn [move r](x: i32): i32 => r.p.v + x) != 22) { return 21; }

    // Parenthesized shorthand closure with typed callable context, then called
    let five: i32 = 5;
    let inc_p: fn(i32): i32 = (x => x + 1);
    let imm: i32 = inc_p(five);
    if (imm != 6) { return 22; }

    // Disambiguation: match arm, match guards (bare/paren/nested shorthand),
    // match returning shorthand closure, void expr-bodied shorthand,
    // expr-bodied method, parenthesized expr, tuple, bitwise OR
    let v = 9;
    let mv = match v {
        0 => 1,
        _ => 2,
    };
    if (mv != 2) { return 23; }
    let ready = true;
    let g1 = match 0 {
        0 if ready => 11,
        _ => 22,
    };
    let g2 = match 1 {
        1 if (ready) => 33,
        _ => 44,
    };
    let g3 = match 2 {
        _ if apply_pred(x => x > 0, 5) => 55,
        _ => 66,
    };
    if (g1 != 11 || g2 != 33 || g3 != 55) { return 27; }
    var void_cnt = 0;
    apply_mut_zero(() => bump_counter(&mut void_cnt));
    if (void_cnt != 1) { return 28; }
    apply_mut_arg(4, x => add_to(&mut void_cnt, x));
    if (void_cnt != 5) { return 29; }
    let k = 0;
    let picked0: fn(i32): i32 = match k {
        0 => x => x + 1,
        _ => x => x + 2,
    };
    let k2 = 1;
    let picked1: fn(i32): i32 = match k2 {
        0 => x => x + 1,
        _ => x => x + 2,
    };
    if (picked0(10) != 11 || picked1(10) != 12) { return 24; }
    let holder = Holder { v: 25 };
    if (holder.m() != 25) { return 25; }
    let a = 5;
    let b = 2;
    let paren = (a + b);
    let pair: (i32, i32) = (a, b);
    let (pa, pb) = pair;
    let bits = a | b;
    if (paren != 7 || pa != 5 || pb != 2 || bits != 7) { return 26; }

    return 0;
}
""",
            )
            self.build_and_run(ok_src, expected_rc=0)

            # a) Legacy mode rejects shorthand closure
            legacy_src = self.write_file(
                "b04_legacy.agni",
                """module b04_legacy;
fn apply<T, F: Fn(T): T>(x: T, cb: F): T {
    return cb(move x);
}
fn main(): i32 {
    return apply(41, x => x + 1) - 42;
}
""",
            )
            legacy_proc = run_cmd(
                AGNI_EXE,
                "check",
                legacy_src,
                "--language=legacy",
                "--cache-root",
                self.cache,
                expected=1,
            )
            self.assertRegex(legacy_proc.stderr, r"error E\d+:")

            # b) Typed shorthand `(x: i32) => x + 1` rejected with guidance to use `fn(...)`
            typed_src = self.write_file(
                "b04_typed.agni",
                """module b04_typed;
fn apply<T, F: Fn(T): T>(x: T, cb: F): T => cb(move x);
fn main(): i32 {
    return apply(41, (x: i32) => x + 1) - 42;
}
""",
            )
            self.check_fail(typed_src, code="E0003", contains="fn(")

            # c) Duplicate params `(a, a) => a` rejected
            dup_src = self.write_file(
                "b04_dup.agni",
                """module b04_dup;
fn apply_pair<F: Fn(i32, i32): i32>(a: i32, b: i32, cb: F): i32 => cb(a, b);
fn main(): i32 {
    return apply_pair(1, 2, (a, a) => a);
}
""",
            )
            self.check_fail(dup_src, regex=r"(?i)error E\d+:.*duplicate")

            # d) Unparenthesized immediate call `x => x + 1(5)` rejected
            unparen_src = self.write_file(
                "b04_unparen_call.agni",
                """module b04_unparen_call;
fn main(): i32 {
    let f: fn(i32): i32 = x => x + 1(5);
    return f(1);
}
""",
            )
            self.check_fail(unparen_src, regex=r"error E\d+:")

            # e) Missing expected type `let f = x => x + 1;` rejected cleanly (no `$closure` leak)
            missing_ctx_src = self.write_file(
                "b04_missing_ctx.agni",
                """module b04_missing_ctx;
fn main(): i32 {
    let f = x => x + 1;
    return 0;
}
""",
            )
            miss_proc = self.check_fail(missing_ctx_src, regex=r"error E\d+:")
            self.assertNotIn("$closure", miss_proc.stderr)

            # f) Pipe closure `|x|` still rejected
            pipe_src = self.write_file(
                "b04_pipe.agni",
                """module b04_pipe;
fn main(): i32 {
    let f = |x| x + 1;
    return 0;
}
""",
            )
            self.check_fail(pipe_src, code="E0003", contains="fn(")

            # g) Return-typed shorthand `(x): i32 => x + 1` rejected with E0003 suggesting `fn(...)`
            ret_typed_src = self.write_file(
                "b04_ret_typed.agni",
                """module b04_ret_typed;
fn apply<T, F: Fn(T): T>(x: T, cb: F): T => cb(move x);
fn main(): i32 {
    return apply(41, (x): i32 => x + 1) - 42;
}
""",
            )
            self.check_fail(ret_typed_src, code="E0003", contains="fn(")

        # ------------------------------------------------------------------
        # B05: Field-scoped receiver view across modules + unauthorized + mut fn
        # ------------------------------------------------------------------
        def test_b05_field_scoped_receiver_cross_module(self):
            self.write_file(
                "b05_world.agni",
                """module b05_world;
pub struct World {
    pub events: i32;
    pub velocities: i32;
    pub positions: i32;
}
pub fn World.step(self: &mut World.{events, &velocities}) {
    self.events += self.velocities;
}
""",
            )
            ok_caller = self.write_file(
                "b05_ok.agni",
                """module b05_ok;
import b05_world;
fn main(): i32 {
    var w = b05_world::World { events: 2, velocities: 5, positions: 100 };
    w.step();
    return w.events - 7;
}
""",
            )
            self.build_and_run(ok_caller, extra=("--module-root", self.tmp), expected_rc=0)

            unauth = self.write_file(
                "b05_unauth.agni",
                """module b05_unauth;
struct World { events: i32; velocities: i32; positions: i32; }
fn World.step(self: &mut World.{events, &velocities}) {
    self.positions += 1;
}
fn main(): i32 => 0;
""",
            )
            self.check_fail(unauth, code="E0201", contains="self.positions")

            ro_mutate = self.write_file(
                "b05_ro_mutate.agni",
                """module b05_ro_mutate;
struct World { events: i32; velocities: i32; }
fn World.step(self: &mut World.{events, &velocities}) {
    self.velocities += 1;
}
fn main(): i32 => 0;
""",
            )
            self.check_fail(
                ro_mutate,
                code="E0201",
                contains_all=("self.velocities", "not permitted by its receiver view"),
            )

            mut_plus_view = self.write_file(
                "b05_mut_view.agni",
                """module b05_mut_view;
struct World { events: i32; velocities: i32; }
mut fn World.step(self: &mut World.{events, &velocities}) {
    self.events += self.velocities;
}
fn main(): i32 => 0;
""",
            )
            self.check_fail(
                mut_plus_view,
                code="E0003",
                contains="cannot combine receiver modifier with explicit field-scoped or pinned receiver",
            )

    return [("OoStageFTests", OoStageFTests)]


def _section_oo_closures_and_calls() -> list[tuple[str, type[unittest.TestCase]]]:
    """Stage F1 executable and compile-fail tests (Edition 3 §5.10, V01-V11 default parameter values)."""
    import os
    import shutil
    import subprocess
    import sys
    import tempfile
    import unittest
    from pathlib import Path

    AGNI_EXE = get_compiler()
    WORK_ROOT = get_work_dir()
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


    class OoStageF1Tests(unittest.TestCase):
        def setUp(self):
            self.tmp = Path(tempfile.mkdtemp(prefix="agni-oo-f1-", dir=str(WORK_ROOT)))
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

        def check_fail(self, src, extra=(), code=None, contains=None, contains_all=(), regex=None):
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
            for needle in contains_all:
                self.assertIn(needle, proc.stderr)
            if regex is not None:
                self.assertRegex(proc.stderr, regex)
            return proc

        def build_and_run(self, src, extra=(), expected_rc=0, suffix=""):
            exe = self.tmp / (src.stem + suffix + (".exe" if os.name == "nt" else ""))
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

        # ------------------------------------------------------------------
        # V01: Verbatim §5.10 in_range + all-defaulted zero-arg function
        # ------------------------------------------------------------------
        def test_v01_in_range_and_all_defaulted_zero_arg(self):
            src = self.write_file(
                "v01_ok.agni",
                """module v01_ok;
const MAX_SCORE: i32 = 100;

fn in_range(value: i32, low: i32 = 0, high: i32 = MAX_SCORE): bool {
    return value >= low && value <= high;
}

fn configure(width: i32 = 800, height: i32 = 600): i32 {
    return width * 1000 + height;
}

fn main(): i32 {
    if (!in_range(75)) { return 1; }
    if (in_range(120)) { return 2; }
    if (!in_range(75, 50)) { return 3; }
    if (in_range(25, 50)) { return 4; }
    if (!in_range(75, 50, 80)) { return 5; }
    if (in_range(90, 50, 80)) { return 6; }
    if (configure() != 800600) { return 7; }
    if (configure(1024) != 1024600) { return 8; }
    if (configure(1024, 768) != 1024768) { return 9; }
    return 0;
}
""",
            )
            self.build_and_run(src, expected_rc=0)

        # ------------------------------------------------------------------
        # V02: Non-trailing, defaulted receiver, missing init, arity range,
        #      named arg, `_` value arg, recovery of next declaration
        # ------------------------------------------------------------------
        def test_v02_syntax_and_arity_diagnostics_and_recovery(self):
            non_trailing = self.write_file(
                "v02_non_trailing.agni",
                """module v02_non_trailing;
fn bad(a: i32 = 1, b: i32): i32 => a + b;
fn recovered(): i32 => 42;
fn main(): i32 => recovered();
""",
            )
            self.check_fail(
                non_trailing,
                code="E0003",
                contains="required parameter 'b' cannot follow a parameter with a default value ('a')",
            )

            # Defaulted receiver
            def_recv = self.write_file(
                "v02_def_recv.agni",
                """module v02_def_recv;
struct S { x: i32; }
fn S.get(self: &S = null): i32 => 0;
fn main(): i32 => 0;
""",
            )
            self.check_fail(
                def_recv,
                code="E0003",
                contains="the 'self' receiver cannot declare a default value",
            )

            # Missing initializer after `=`
            miss_init = self.write_file(
                "v02_miss_init.agni",
                """module v02_miss_init;
fn bad(a: i32 = ): i32 => a;
fn good(): i32 => 1;
fn main(): i32 => good();
""",
            )
            self.check_fail(miss_init, code="E0003", contains="parameter defaults must be")

            # Insufficient args (assert range message `1..3` or `1 to 3`)
            too_few = self.write_file(
                "v02_too_few.agni",
                """module v02_too_few;
fn in_range(value: i32, low: i32 = 0, high: i32 = 100): bool => value >= low && value <= high;
fn main(): i32 {
    if (in_range()) { return 1; }
    return 0;
}
""",
            )
            self.check_fail(too_few, code="E0102", regex=r"1(\.\.| to |-)3")

            # Excess args (assert range message `1..3` or `1 to 3`)
            too_many = self.write_file(
                "v02_too_many.agni",
                """module v02_too_many;
fn in_range(value: i32, low: i32 = 0, high: i32 = 100): bool => value >= low && value <= high;
fn main(): i32 {
    if (in_range(1, 2, 3, 4)) { return 1; }
    return 0;
}
""",
            )
            self.check_fail(too_many, code="E0102", regex=r"1(\.\.| to |-)3")

            # Named argument rejected
            named = self.write_file(
                "v02_named.agni",
                """module v02_named;
fn in_range(value: i32, low: i32 = 0, high: i32 = 100): bool => value >= low && value <= high;
fn main(): i32 {
    if (in_range(75, high: 50)) { return 1; }
    return 0;
}
""",
            )
            self.check_fail(named, code="E0003", contains=":")

            # `_` as value arg rejected
            us_arg = self.write_file(
                "v02_us_arg.agni",
                """module v02_us_arg;
fn in_range(value: i32, low: i32 = 0, high: i32 = 100): bool => value >= low && value <= high;
fn main(): i32 {
    if (in_range(75, _, 50)) { return 1; }
    return 0;
}
""",
            )
            self.check_fail(us_arg, code="E0102", contains="'_' cannot be used as a value argument")

            # Recovery: syntax error in `bad` must emit diagnostics for BOTH `bad` AND `next_decl`
            recovery = self.write_file(
                "v02_recovery.agni",
                """module v02_recovery;
fn bad(a: i32 = 1, b: i32): i32 => a + b;
fn next_decl(): i32 {
    let x: bool = 123;
    return 0;
}
fn main(): i32 => 0;
""",
            )
            proc = self.check_fail(
                recovery,
                code="E0003",
                contains="required parameter 'b' cannot follow a parameter with a default value ('a')",
            )
            self.assertIn("error E0102:", proc.stderr)
            self.assertIn("bool", proc.stderr)
            self.assertRegex(proc.stderr, r"v02_recovery\.agni:4:")

        # ------------------------------------------------------------------
        # V03: Valid default forms, shadowing, explicit zero/false/null overrides
        # ------------------------------------------------------------------
        def test_v03_valid_default_forms_shadowing_and_overrides(self):
            self.write_file(
                "v03_defs.agni",
                """module v03_defs;
pub const LIMIT: i32 = 50;
pub enum Mode: Copy { fast, safe }
""",
            )
            src = self.write_file(
                "v03_main.agni",
                """module v03_main;
import v03_defs;
const MAX_SCORE: i32 = 100;

fn check_i8(v: i8 = -128): i8 => v;
fn check_i32_min(v: i32 = -2147483648): i32 => v;
fn check_limit(v: i32 = v03_defs::LIMIT): i32 => v;
fn check_mode(m: v03_defs::Mode = v03_defs::Mode::safe): bool {
    return match m {
        .fast => false,
        .safe => true,
    };
}
fn check_opt(x: i32? = null): i32 => x ?? 7;
fn check_score(s: i32 = MAX_SCORE): i32 => s;
fn check_flag(b: bool = true): bool => b;
fn check_nonzero(n: i32 = 99): i32 => n;
fn check_opt_some(x: i32? = 42): i32 => x ?? -1;

fn main(): i32 {
    if (check_i8() != -128) { return 1; }
    if (check_i32_min() != -2147483648) { return 2; }
    if (check_limit() != 50) { return 3; }
    if (!check_mode()) { return 4; }
    if (check_mode(.fast)) { return 5; }
    if (check_opt() != 7) { return 6; }
    {
        let MAX_SCORE = 5;
        if (check_score() != 100) { return 7; }
    }
    if (check_nonzero(0) != 0) { return 8; }
    if (check_flag(false)) { return 9; }
    if (check_opt_some(null) != -1) { return 10; }
    return 0;
}
""",
            )
            self.build_and_run(src, extra=("--module-root", self.tmp), expected_rc=0)

        # ------------------------------------------------------------------
        # V04: Invalid default expressions rejected on BOTH unused decls
        #      AND fully supplied calls
        # ------------------------------------------------------------------
        def test_v04_invalid_defaults_unused_and_fully_supplied(self):
            invalid_cases = (
                ("u8_overflow", "", "fn f(a: u8 = 256): u8 => a;", "let _ = f(1);", "E0102", "outside the range of 'u8'"),
                ("wrong_type", "", "fn f(a: i32 = true): i32 => a;", "let _ = f(1);", "E0102", "bool"),
                ("unknown_name", "", "fn f(a: i32 = NO_SUCH): i32 => a;", "let _ = f(1);", "E0100", "unknown constant or enum variant 'NO_SUCH'"),
                ("cycle_const", "const A: i32 = B; const B: i32 = A;", "fn f(a: i32 = A): i32 => a;", "let _ = f(1);", None, r"error E0(100|102):.*(cyclic|cycle|unknown|constant)"),
                ("ref_self", "struct S { x: i32; }", "fn S.f(self: &S, a: i32 = self.x): i32 => a;", "let s = S { x: 1 }; let _ = s.f(2);", "E0003", "parameter defaults must be a literal"),
                ("earlier_param", "", "fn f(x: i32, a: i32 = x): i32 => a;", "let _ = f(1, 2);", "E0102", "cannot reference parameter 'x'"),
                ("later_param", "", "fn f(a: i32 = b, b: i32 = 1): i32 => a + b;", "let _ = f(1, 2);", "E0102", "cannot reference parameter 'b'"),
                ("static_var", "static SV: i32 = 5;", "fn f(a: i32 = SV): i32 => a;", "let _ = f(1);", "E0102", "non-constant global"),
                ("call_expr", "fn helper(): i32 => 5;", "fn f(a: i32 = helper()): i32 => a;", "let _ = f(1);", "E0003", "parameter defaults must be"),
                ("inline_arith", "", "fn f(a: i32 = 1 + 2): i32 => a;", "let _ = f(1);", "E0003", "parameter defaults must be"),
            )
            for label, prelude, decl, call_stmt, code, msg in invalid_cases:
                unused = self.write_file(
                    f"v04_{label}_unused.agni",
                    f"""module v04_{label}_unused;
    {prelude}
    {decl}
    fn main(): i32 => 0;
    """,
                )
                if code is None:
                    self.check_fail(unused, regex=msg)
                else:
                    self.check_fail(unused, code=code, contains=msg)

                supplied = self.write_file(
                    f"v04_{label}_supplied.agni",
                    f"""module v04_{label}_supplied;
    {prelude}
    {decl}
    fn main(): i32 {{
        {call_stmt}
        return 0;
    }}
    """,
                )
                if code is None:
                    self.check_fail(supplied, regex=msg)
                else:
                    self.check_fail(supplied, code=code, contains=msg)

        # ------------------------------------------------------------------
        # V05: Defaults + params, closures, extern C fn / variadic; ordinary params ok
        # ------------------------------------------------------------------
        def test_v05_params_closures_and_extern_c_rejected(self):
            cases = (
                ("default_then_params", "fn f(a: i32 = 1, params xs: Slice<i32>): i32 => a;", "E0003", "params"),
                ("params_then_default", "fn f(params xs: Slice<i32>, a: i32 = 1): i32 => a;", "E0124", "a `params` parameter must be the last parameter"),
                ("default_on_params", "fn f(params xs: Slice<i32> = null): i32 => 0;", "E0003", "a `params` parameter cannot declare a default value"),
                ("closure_default", "fn main(): i32 { let g = fn(x: i32 = 1): i32 => x; return 0; }", "E0003", "closures cannot declare parameter defaults"),
                ("extern_c_default", "extern C fn c_foo(x: c_int = 1): c_int;", "E0003", "foreign ABI functions cannot declare parameter defaults"),
                ("extern_c_variadic_default", "extern C fn c_var(x: c_int = 1, ...): c_int;", "E0003", "foreign ABI functions cannot declare parameter defaults"),
            )
            for label, code_body, code, msg in cases:
                if "fn main" in code_body:
                    text = f"module v05_{label};\n{code_body}\n"
                else:
                    text = f"module v05_{label};\n{code_body}\nfn main(): i32 => 0;\n"
                src = self.write_file(f"v05_{label}.agni", text)
                self.check_fail(src, code=code, contains=msg)

            ordinary_params = self.write_file(
                "v05_ordinary_params.agni",
                """module v05_ordinary_params;
fn sum_all(params xs: Slice<i32>): i32 {
    var total = 0;
    for (x in xs) {
        total += *x;
    }
    return total;
}
fn main(): i32 {
    return sum_all(1, 2, 3, 4) - 10;
}
""",
            )
            self.build_and_run(ordinary_params, expected_rc=0)

        # ------------------------------------------------------------------
        # V06: All call kinds, side-effect order, single evaluation, fallible & async
        # ------------------------------------------------------------------
        def test_v06_all_call_kinds_eval_order_fallible_and_async(self):
            self.write_file(
                "v06_lib.agni",
                """module v06_lib;
pub fn imported_add(a: i32, b: i32 = 10): i32 => a + b;
""",
            )
            src = self.write_file(
                "v06_main.agni",
                """module v06_main;
import v06_lib;

enum CalcErr { bad }
struct Counter { val: i32; }
fn Counter::make(v: i32 = 7): Counter => Counter { val: v };
fn Counter.shared_add(n: i32 = 3): i32 => self.val + n;
mut fn Counter.excl_add(n: i32 = 4) { self.val += n; }
move fn Counter.into_sum(n: i32 = 5): i32 => self.val + n;

fn free_add(a: i32, b: i32 = 2): i32 => a + b;
fn fallible_add(a: i32, b: i32 = 6): i32 fails CalcErr {
    if (a < 0) { return err(.bad); }
    return ok(a + b);
}
async fn async_add(a: i32, b: i32 = 8): i32 => a + b;

fn tick(log: &mut i32, digit: i32): i32 {
    *log = *log * 10 + digit;
    return digit;
}
fn ordered(a: i32, b: i32 = 9, c: i32 = 1): i32 => a * 100 + b * 10 + c;

async fn main(): i32 {
    if (free_add(5) != 7) { return 1; }
    if (v06_lib::imported_add(5) != 15) { return 2; }
    var c: Counter = .make();
    if (c.val != 7) { return 3; }
    if (c.shared_add() != 10) { return 4; }
    c.excl_add();
    if (c.val != 11) { return 5; }
    if (Counter::shared_add(&c) != 14) { return 6; }
    let moved = (move c).into_sum();
    if (moved != 16) { return 7; }

    var log = 0;
    let r = ordered(tick(&mut log, 2), tick(&mut log, 3));
    if (r != 231 || log != 23) { return 8; }

    match fallible_add(4) {
        ok(v) => { if (v != 10) { return 9; } },
        err(_) => { return 10; },
    }
    if (await async_add(4) != 12) { return 11; }
    return 0;
}
""",
            )
            self.build_and_run(src, extra=("--module-root", self.tmp), expected_rc=0)

        # ------------------------------------------------------------------
        # V07: Interface / conformance defaults rejected even when all args supplied;
        #      separate helper and unrelated method allowed; incremental add/remove
        # ------------------------------------------------------------------
        def test_v07_interface_conformance_rejects_and_helpers_allowed(self):
            cases = (
                (
                    "iface_req_no_body",
                    """interface Drawable { fn draw(scale: f32 = 1.0); }
fn main(): i32 => 0;""",
                    "E0003",
                    "interface requirements cannot declare parameter defaults",
                ),
                (
                    "iface_req_with_body",
                    """interface Drawable { fn draw(scale: f32 = 1.0) {} }
fn main(): i32 => 0;""",
                    "E0003",
                    "interface requirements cannot declare parameter defaults",
                ),
                (
                    "concrete_impl",
                    """interface Drawable { fn draw(scale: f32); }
struct Sprite: Drawable { id: i32; }
fn Sprite.draw(scale: f32 = 1.0) {}
fn main(): i32 {
    let s = Sprite { id: 1 };
    s.draw(2.0);
    return 0;
}""",
                    "E0413",
                    "parameter default on 'scale'",
                ),
                (
                    "assoc_impl",
                    """interface Maker { fn Self::make(n: i32): Self; }
struct Item: Maker { n: i32; }
fn Item::make(n: i32 = 1): Item => Item { n };
fn main(): i32 {
    let _ = Item::make(2);
    return 0;
}""",
                    "E0413",
                    "parameter default on 'n'",
                ),
                (
                    "inherited_req",
                    """interface Base { fn ping(n: i32); }
interface Child: Base {}
struct Node: Child { id: i32; }
fn Node.ping(n: i32 = 1) {}
fn main(): i32 {
    let n = Node { id: 1 };
    n.ping(2);
    return 0;
}""",
                    "E0413",
                    "parameter default on 'n'",
                ),
                (
                    "override_default",
                    """interface Base { fn ping(n: i32) {} }
struct Node: Base { id: i32; }
fn Node.ping(n: i32 = 1) {}
fn main(): i32 {
    let n = Node { id: 1 };
    n.ping(2);
    return 0;
}""",
                    "E0413",
                    "parameter default on 'n'",
                ),
                (
                    "qualified_conformance",
                    """interface A { fn get(x: i32); }
interface B { fn get(x: i32); }
struct S: A, B { v: i32; }
fn S::A.get(x: i32 = 1) {}
fn S::B.get(x: i32) {}
fn main(): i32 {
    return 0;
}""",
                    "E0413",
                    "parameter default on 'x'",
                ),
                (
                    "conditional_conformance",
                    """interface Show { fn show(n: i32); }
struct Wrap<T> { v: T; }
Wrap<T: Show> impl Show;
fn Wrap<T: Show>.show(n: i32 = 1) {}
fn main(): i32 => 0;""",
                    "E0413",
                    "parameter default on 'n'",
                ),
            )
            for label, body, code, msg in cases:
                src = self.write_file(f"v07_{label}.agni", f"module v07_{label};\n{body}\n")
                self.check_fail(src, code=code, contains=msg)

            # Separate helper + unrelated same-named method allowed
            allowed = self.write_file(
                "v07_allowed.agni",
                """module v07_allowed;
interface Drawable { fn draw(scale: f32); }
struct Sprite: Drawable { id: i32; }
fn Sprite.draw(scale: f32) {}
fn Sprite.render(scale: f32 = 1.0): f32 => scale;

struct Other { id: i32; }
fn Other.draw(scale: f32 = 2.0): f32 => scale;

fn main(): i32 {
    let s = Sprite { id: 1 };
    s.draw(1.0);
    if (s.render() != 1.0) { return 1; }
    let o = Other { id: 2 };
    if (o.draw() != 2.0) { return 2; }
    return 0;
}
""",
            )
            self.build_and_run(allowed, expected_rc=0)

            # Incremental conformance add/remove
            inc = self.write_file(
                "v07_inc.agni",
                """module v07_inc;
interface Drawable { fn draw(scale: f32); }
struct Sprite { id: i32; }
fn Sprite.draw(scale: f32 = 1.0) {}
fn main(): i32 {
    let s = Sprite { id: 1 };
    s.draw();
    return 0;
}
""",
            )
            self.check_ok(inc)
            inc.write_text(
                """module v07_inc;
interface Drawable { fn draw(scale: f32); }
struct Sprite: Drawable { id: i32; }
fn Sprite.draw(scale: f32 = 1.0) {}
fn main(): i32 {
    let s = Sprite { id: 1 };
    s.draw(1.0);
    return 0;
}
""",
                encoding="utf-8",
            )
            self.check_fail(inc, code="E0413", contains="parameter default on 'scale'")
            inc.write_text(
                """module v07_inc;
interface Drawable { fn draw(scale: f32); }
struct Sprite { id: i32; }
fn Sprite.draw(scale: f32 = 1.0) {}
fn main(): i32 {
    let s = Sprite { id: 1 };
    s.draw();
    return 0;
}
""",
                encoding="utf-8",
            )
            self.check_ok(inc)

        # ------------------------------------------------------------------
        # V08: Function pointer type keeps full arity; shorter ptr/call fails
        # ------------------------------------------------------------------
        def test_v08_function_pointer_full_arity(self):
            ok_src = self.write_file(
                "v08_ok.agni",
                """module v08_ok;
fn in_range(value: i32, low: i32 = 0, high: i32 = 100): bool => value >= low && value <= high;
fn main(): i32 {
    let check: fn(i32, i32, i32): bool = in_range;
    if (!check(75, 0, 100)) { return 1; }
    if (check(75, 80, 100)) { return 2; }
    return 0;
}
""",
            )
            self.build_and_run(ok_src, expected_rc=0)

            short_ptr = self.write_file(
                "v08_short_ptr.agni",
                """module v08_short_ptr;
fn in_range(value: i32, low: i32 = 0, high: i32 = 100): bool => value >= low && value <= high;
fn main(): i32 {
    let check: fn(i32): bool = in_range;
    return 0;
}
""",
            )
            self.check_fail(short_ptr, code="E0102", contains_all=("fn(", "i32"))

            short_call = self.write_file(
                "v08_short_call.agni",
                """module v08_short_call;
fn in_range(value: i32, low: i32 = 0, high: i32 = 100): bool => value >= low && value <= high;
fn main(): i32 {
    let check: fn(i32, i32, i32): bool = in_range;
    if (check(75)) { return 1; }
    return 0;
}
""",
            )
            self.check_fail(short_call, code="E0102", contains="3")

        # ------------------------------------------------------------------
        # V09: Generic functions + defaults, prefix, expected result, phantom,
        #      unconstrained `value: T = 0` rejected
        # ------------------------------------------------------------------
        def test_v09_generic_defaults(self):
            ok_src = self.write_file(
                "v09_ok.agni",
                """module v09_ok;
fn keep<T>(value: T, enabled: bool = true): T => value;
fn pair_tag<A, B>(a: A, b: B, flag: bool = true): i32 => if (flag) { 1 } else { 0 };
struct Marker<T> { tag: i32; }
fn make_marker<T>(tag: i32 = 5): Marker<T> => Marker<T> { tag };

fn main(): i32 {
    let x = keep(42);
    let y = keep<u32>(9);
    let z: u64 = keep(7);
    let p = pair_tag<i32>(1, 2);
    let m: Marker<u32> = make_marker();
    if (x != 42 || y != 9 || z != 7 || p != 1 || m.tag != 5) { return 1; }
    return 0;
}
""",
            )
            self.build_and_run(ok_src, expected_rc=0)

            phantom_fail = self.write_file(
                "v09_phantom_fail.agni",
                """module v09_phantom_fail;
struct Marker<T> { tag: i32; }
fn make_marker<T>(tag: i32 = 5): Marker<T> => Marker<T> { tag };
fn main(): i32 {
    let m = make_marker();
    return m.tag;
}
""",
            )
            self.check_fail(phantom_fail, code="E0102", contains_all=("cannot infer", "T"))

            uncon_t = self.write_file(
                "v09_uncon_t.agni",
                """module v09_uncon_t;
fn bad<T>(value: T = 0): T => value;
fn main(): i32 => 0;
""",
            )
            self.check_fail(uncon_t, code="E0102", contains="parameter default")

        # ------------------------------------------------------------------
        # V10: Multi-module producer/consumer incremental rebuild + remove default
        # ------------------------------------------------------------------
        def test_v10_cross_module_incremental_default_update(self):
            producer = self.write_file(
                "v10_prod.agni",
                """module v10_prod;
const MAX_SCORE: i32 = 100;
pub fn in_range(value: i32, low: i32 = 0, high: i32 = MAX_SCORE): bool {
    return value >= low && value <= high;
}
""",
            )
            consumer = self.write_file(
                "v10_cons.agni",
                """module v10_cons;
import v10_prod;
fn main(): i32 {
    let d = v10_prod::in_range(95);
    let e = v10_prod::in_range(95, 0, 100);
    if (!e) { return 10; }
    if (d) { return 1; }
    return 2;
}
""",
            )
            # With MAX_SCORE = 100: both d and e are true -> exit 1
            self.build_and_run(consumer, extra=("--module-root", self.tmp), expected_rc=1, suffix="_100")

            # Update MAX_SCORE -> 90: d flips false, e stays true -> exit 2
            producer.write_text(
                """module v10_prod;
const MAX_SCORE: i32 = 90;
pub fn in_range(value: i32, low: i32 = 0, high: i32 = MAX_SCORE): bool {
    return value >= low && value <= high;
}
""",
                encoding="utf-8",
            )
            self.build_and_run(consumer, extra=("--module-root", self.tmp), expected_rc=2, suffix="_90")

            # Remove defaults -> short call in consumer must fail
            producer.write_text(
                """module v10_prod;
pub fn in_range(value: i32, low: i32, high: i32): bool {
    return value >= low && value <= high;
}
""",
                encoding="utf-8",
            )
            self.check_fail(consumer, extra=("--module-root", self.tmp), code="E0102", contains="3")

        # ------------------------------------------------------------------
        # V11: Debug & --release comparison (identical behavior, single spec)
        # ------------------------------------------------------------------
        def test_v11_debug_and_release_parity(self):
            src = self.write_file(
                "v11_parity.agni",
                """module v11_parity;
const MAX_SCORE: i32 = 100;
fn in_range(value: i32, low: i32 = 0, high: i32 = MAX_SCORE): bool {
    return value >= low && value <= high;
}
fn keep<T>(value: T, enabled: bool = true): T => value;

fn main(): i32 {
    if (in_range(75) != in_range(75, 0, 100)) { return 1; }
    if (in_range(120) != in_range(120, 0, 100)) { return 2; }
    if (in_range(25, 50) != in_range(25, 50, 100)) { return 3; }
    if (keep(33) != keep(33, true)) { return 4; }
    return 0;
}
""",
            )
            self.build_and_run(src, expected_rc=0, suffix="_debug")
            self.build_and_run(src, extra=("--release",), expected_rc=0, suffix="_release")

    return [("OoStageF1Tests", OoStageF1Tests)]


def _section_oo_lsp_and_end_to_end() -> list[tuple[str, type[unittest.TestCase]]]:
    """Stage G tooling, cache, equivalence, scaling, and recovery tests (M02-M06, V12, S01-S09)."""
    import json
    import os
    from pathlib import Path
    import queue
    import re
    import shutil
    import subprocess
    import sys
    import tempfile
    import threading
    import time
    import unittest
    from urllib.parse import quote, unquote, urlparse

    AGNI_EXE = get_compiler()
    WORK_ROOT = get_work_dir()
    WORK_ROOT.mkdir(parents=True, exist_ok=True)
    REPO_ROOT = _AGNI_REPO_ROOT
    FIXTURES_DIR = REPO_ROOT / "tests" / "fixtures" / "oo_baseline"
    EXAMPLES_DIR = REPO_ROOT / "examples"
    DEFAULT_BASELINE_EXE = Path(
        r"C:\Users\willr\.gemini\antigravity\brain\6dd0d95e-2dad-4b1c-9aa5-f2f582fa65c6\scratch\baseline-bin\agni-baseline.exe"
    )
    BASELINE_EXE = Path(os.environ.get("AGNI_BASELINE_EXE", str(DEFAULT_BASELINE_EXE))).resolve()

    TIMEOUT = 30
    ENV_BASE = {
        "AGNI_DAEMON": "off",
        "AGNI_COLOR": "never",
        "AGNI_DIAGNOSTIC_STYLE": "plain",
        "AGNI_STD_CACHE": "off",
    }

    # ---------------------------------------------------------------------------
    # Verbatim Edition 3 corpus snippets (§1.2, §4.6, §5.10)
    # ---------------------------------------------------------------------------
    LIVING_S12_SRC = """// §1.2 examples::living
module examples::living;

interface Damageable {
    mut fn take_damage(amount: i32);
    fn remaining(): i32;
}
interface Healable {
    mut fn heal(amount: i32);
}
interface Living: Damageable, Healable {
    fn Self::spawn(): Self;
    fn is_alive(): bool => self.remaining() > 0;
}

struct Health: Living {
    current: i32;
    maximum: i32;
}
fn Health::create(maximum: i32): Health {
    return Health { current: maximum, maximum };
}
fn Health::spawn(): Health {
    return .create(100);
}
mut fn Health.take_damage(amount: i32) {
    if (amount >= self.current) {
        self.current = 0;
    } else {
        self.current -= amount;
    }
}
fn Health.remaining(): i32 => self.current;
mut fn Health.heal(amount: i32) {
    let next = self.current + amount;
    if (next > self.maximum) {
        self.current = self.maximum;
    } else {
        self.current = next;
    }
}

struct Player: Living(health) {
    health: Health;
}
fn Player::spawn(): Player {
    return Player { health: .create(100) };
}

fn strike<T: Damageable>(target: &mut T, amount: i32) {
    target.take_damage(amount);
}
fn mend(target: &mut Healable, amount: i32) {
    target.heal(amount);
}

fn main(): i32 {
    var player = Player::spawn();
    if (!player.is_alive() || player.remaining() != 100) { return 1; }
    strike<Player>(&mut player, 35);
    if (player.remaining() != 65) { return 2; }
    mend(&mut player, 20);
    if (player.remaining() != 85) { return 3; }
    strike<Player>(&mut player, 200);
    if (player.is_alive() || player.remaining() != 0) { return 4; }
    return 0;
}
"""

    WRAPPERS_S46_SRC = """// §4.6 examples::wrappers
module examples::wrappers;

interface Damageable {
    mut fn take_damage(amount: i32);
    fn remaining(): i32;
}
interface Healable {
    mut fn heal(amount: i32);
}
interface Living: Damageable, Healable {
    fn Self::spawn(): Self;
    fn is_alive(): bool => self.remaining() > 0;
}

struct Health: Living {
    current: i32;
    maximum: i32;
}
fn Health::create(maximum: i32): Health {
    return Health { current: maximum, maximum };
}
fn Health::spawn(): Health {
    return .create(100);
}
mut fn Health.take_damage(amount: i32) {
    if (amount >= self.current) {
        self.current = 0;
    } else {
        self.current -= amount;
    }
}
fn Health.remaining(): i32 => self.current;
mut fn Health.heal(amount: i32) {
    let next = self.current + amount;
    if (next > self.maximum) {
        self.current = self.maximum;
    } else {
        self.current = next;
    }
}

struct Door: Damageable(health) {
    health: Health;
}
struct SealedDoor: Damageable(health) {
    health: Health;
    sealed: bool;
}
mut fn SealedDoor.take_damage(amount: i32) {
    if (!self.sealed) {
        self.health.take_damage(amount);
    }
}
struct Werewolf: Living(health) {
    health: Health;
}
fn Werewolf::spawn(): Werewolf {
    return Werewolf { health: .create(100) };
}

fn strike<T: Damageable>(target: &mut T, amount: i32) {
    target.take_damage(amount);
}
fn mend(target: &mut Healable, amount: i32) {
    target.heal(amount);
}

fn main(): i32 {
    var door = Door { health: .create(80) };
    var sealed = SealedDoor { health: .create(80), sealed: true };
    var wolf = Werewolf::spawn();

    strike<Door>(&mut door, 25);
    if (door.remaining() != 55) { return 1; }

    strike<SealedDoor>(&mut sealed, 40);
    if (sealed.remaining() != 80) { return 2; }
    sealed.sealed = false;
    strike<SealedDoor>(&mut sealed, 40);
    if (sealed.remaining() != 40) { return 3; }

    strike<Werewolf>(&mut wolf, 60);
    if (wolf.remaining() != 40) { return 4; }
    mend(&mut wolf, 15);
    if (wolf.remaining() != 55 || !wolf.is_alive()) { return 5; }
    return 0;
}
"""

    IN_RANGE_S510_SRC = """// §5.10 parameter defaults
module examples::defaults;

const MAX_SCORE: i32 = 100;

/// Checks whether `value` lies within `[low, high]`.
fn in_range(value: i32, low: i32 = 0, high: i32 = MAX_SCORE): bool {
    return value >= low && value <= high;
}

fn main(): i32 {
    if (!in_range(75)) { return 1; }
    if (!in_range(50, 10)) { return 2; }
    if (in_range(120, 0, 100)) { return 3; }
    return 0;
}
"""


    # ---------------------------------------------------------------------------
    # Process & LSP helpers (JSON-RPC framing matching tests/test_lsp.py)
    # ---------------------------------------------------------------------------
    def run_cmd(exe, *args, cwd=None, env=None, expected=0, input_data=None, timeout=TIMEOUT):
        merged = {k: v for k, v in os.environ.items() if k not in {"AGNI_BUILD_DIR", "AGNI_CACHE_DIR"}}
        merged.update(ENV_BASE)
        if env:
            merged.update(env)
        text_mode = not isinstance(input_data, (bytes, bytearray))
        proc = subprocess.run(
            [str(exe), *(str(a) for a in args)],
            input=input_data,
            cwd=str(cwd) if cwd else None,
            env=merged,
            capture_output=True,
            text=text_mode,
            timeout=timeout,
        )
        if expected is not None and proc.returncode != expected:
            out = proc.stdout if text_mode else proc.stdout.decode(errors="replace")
            err = proc.stderr if text_mode else proc.stderr.decode(errors="replace")
            raise AssertionError(
                f"{Path(exe).name} {' '.join(str(a) for a in args)} exited {proc.returncode} "
                f"(expected {expected}):\nSTDOUT:\n{out}\nSTDERR:\n{err}"
            )
        return proc


    def uri(path):
        text = Path(path).resolve().as_posix()
        return "file://" + ("" if text.startswith("/") else "/") + quote(text, safe="/:")


    def uri_key(value):
        path = unquote(urlparse(value).path)
        if os.name == "nt" and len(path) > 2 and path[0] == "/" and path[2] == ":":
            path = path[1:]
        return os.path.normcase(os.path.normpath(path))


    def frame(message):
        body = json.dumps(message).encode("utf-8") if not isinstance(message, bytes) else message
        return (b"Content-Length: %d\r\n\r\n" % len(body)) + body


    def position(text, offset, utf8=False):
        before = text[:offset]
        line = before.count("\n")
        start = before.rfind("\n") + 1
        prefix = before[start:]
        units = len(prefix.encode("utf-8")) if utf8 else len(prefix.encode("utf-16-le")) // 2
        return {"line": line, "character": units}


    def offset_of(text, pos, utf8=False):
        lines = text.splitlines(keepends=True)
        line_idx = pos["line"]
        char_units = pos["character"]
        base = sum(len(lines[i]) for i in range(min(line_idx, len(lines))))
        line_text = lines[line_idx] if line_idx < len(lines) else ""
        if utf8:
            raw = line_text.encode("utf-8")[:char_units]
            return base + len(raw.decode("utf-8", errors="ignore"))
        consumed = 0
        for idx, ch in enumerate(line_text):
            if consumed >= char_units:
                return base + idx
            consumed += len(ch.encode("utf-16-le")) // 2
        return base + len(line_text)


    def pos_at(text, needle, occurrence=0, delta=0):
        start = 0
        found = -1
        for _ in range(occurrence + 1):
            found = text.find(needle, start)
            if found < 0:
                raise AssertionError(f"needle {needle!r} occurrence {occurrence} not found in:\n{text}")
            start = found + 1
        return position(text, found + delta)


    def apply_edits_to_text(text, edits, utf8=False):
        spans = []
        for edit in edits:
            r = edit["range"]
            s = offset_of(text, r["start"], utf8=utf8)
            e = offset_of(text, r["end"], utf8=utf8)
            spans.append((s, e, edit["newText"]))
        spans.sort(key=lambda item: (item[0], item[1]), reverse=True)
        out = text
        for s, e, new_text in spans:
            out = out[:s] + new_text + out[e:]
        return out


    def apply_workspace_edit(workspace_edit, docs_by_path, utf8=False):
        assert workspace_edit is not None, "expected non-null WorkspaceEdit"
        by_key = {uri_key(uri(p)): Path(p) for p in docs_by_path}
        updated = {Path(p): txt for p, txt in docs_by_path.items()}
        edits_by_path = {}
        if "documentChanges" in workspace_edit and workspace_edit["documentChanges"]:
            for change in workspace_edit["documentChanges"]:
                if "textDocument" not in change:
                    continue
                target = by_key.get(uri_key(change["textDocument"]["uri"]))
                if target is not None:
                    edits_by_path.setdefault(target, []).extend(change.get("edits", []))
        elif "changes" in workspace_edit and workspace_edit["changes"]:
            for doc_uri, edits in workspace_edit["changes"].items():
                target = by_key.get(uri_key(doc_uri))
                if target is not None:
                    edits_by_path.setdefault(target, []).extend(edits)
        for target, edits in edits_by_path.items():
            updated[target] = apply_edits_to_text(updated[target], edits, utf8=utf8)
        return updated


    def hover_text(result):
        if not result:
            return ""
        contents = result.get("contents", "")
        if isinstance(contents, str):
            return contents
        if isinstance(contents, dict):
            return contents.get("value", "")
        if isinstance(contents, list):
            parts = []
            for item in contents:
                parts.append(item if isinstance(item, str) else item.get("value", ""))
            return "\n".join(parts)
        return str(contents)


    def completion_labels(result):
        if result is None:
            return []
        items = result.get("items", []) if isinstance(result, dict) else result
        return [item.get("label", "") for item in items]


    def def_locations(result):
        if not result:
            return []
        if isinstance(result, dict):
            return [result]
        return list(result)


    def errors(diag_params):
        return [d for d in diag_params.get("diagnostics", []) if d.get("severity") == 1]


    def merged_dict(base, extra):
        out = dict(base)
        for key, value in extra.items():
            out[key] = merged_dict(out[key], value) if isinstance(value, dict) and isinstance(out.get(key), dict) else value
        return out


    class LspClient:
        def __init__(self, cwd, env=None, *, tool=None):
            self.log_path = Path(cwd) / "server-stderr.txt"
            self.log = open(self.log_path, "ab")
            proc_env = {k: v for k, v in os.environ.items() if k not in {"AGNI_BUILD_DIR", "AGNI_CACHE_DIR"}}
            proc_env.update(ENV_BASE)
            if env:
                proc_env.update(env)
            self.process = subprocess.Popen(
                [str(tool or AGNI_EXE), "lsp", "--stdio"],
                stdin=subprocess.PIPE,
                stdout=subprocess.PIPE,
                stderr=self.log,
                cwd=str(cwd),
                env=proc_env,
            )
            self.inbox = queue.Queue()
            self.seen = []
            self.next_id = 0
            threading.Thread(target=self._read, daemon=True).start()

        def _read(self):
            stream = self.process.stdout
            try:
                while True:
                    length = None
                    while True:
                        line = stream.readline()
                        if not line:
                            self.inbox.put(None)
                            return
                        if line == b"\r\n":
                            break
                        name, _, value = line.decode("ascii", errors="replace").partition(":")
                        if name.lower() == "content-length":
                            length = int(value.strip())
                    if length is None:
                        continue
                    body = stream.read(length)
                    if not body:
                        self.inbox.put(None)
                        return
                    self.inbox.put(json.loads(body))
            except Exception:
                self.inbox.put(None)

        def send(self, *messages):
            self.process.stdin.write(b"".join(frame(m) for m in messages))
            self.process.stdin.flush()

        def notify(self, method, params):
            self.send({"jsonrpc": "2.0", "method": method, "params": params})

        def request_message(self, method, params):
            self.next_id += 1
            return self.next_id, {"jsonrpc": "2.0", "id": self.next_id, "method": method, "params": params}

        def wait(self, predicate, timeout=TIMEOUT):
            for msg in list(self.seen):
                if predicate(msg):
                    self.seen.remove(msg)
                    return msg
            deadline = time.monotonic() + timeout
            while True:
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise AssertionError("timed out waiting for LSP message")
                try:
                    msg = self.inbox.get(timeout=remaining)
                except queue.Empty as exc:
                    raise AssertionError("timed out waiting for LSP message") from exc
                if msg is None:
                    raise AssertionError("LSP server closed output unexpectedly")
                if predicate(msg):
                    return msg
                self.seen.append(msg)

        def response(self, req_id, timeout=TIMEOUT):
            return self.wait(lambda m: m.get("id") == req_id and "method" not in m, timeout=timeout)

        def request(self, method, params, timeout=TIMEOUT):
            req_id, msg = self.request_message(method, params)
            self.send(msg)
            return self.response(req_id, timeout=timeout)

        def result(self, method, params, timeout=TIMEOUT):
            resp = self.request(method, params, timeout=timeout)
            assert "error" not in resp, resp
            return resp["result"]

        def initialize(self, folders=None, options=None, extra=None, document_changes=True):
            caps = {}
            if document_changes:
                caps["workspace"] = {"workspaceEdit": {"documentChanges": True}}
            extra = dict(extra or {})
            params = {
                "processId": None,
                "rootUri": uri(folders[0]) if folders else None,
                "capabilities": merged_dict(caps, extra.pop("capabilities", {})),
                **extra,
            }
            if folders is not None:
                params["workspaceFolders"] = [{"uri": uri(f), "name": Path(f).name} for f in folders]
            if options is not None:
                params["initializationOptions"] = options
            res = self.result("initialize", params)
            self.capabilities = res["capabilities"]
            self.notify("initialized", {})
            return res

        def open(self, path, text, version=1):
            self.notify(
                "textDocument/didOpen",
                {"textDocument": {"uri": uri(path), "languageId": "agni", "version": version, "text": text}},
            )

        def change(self, path, text, version):
            self.notify(
                "textDocument/didChange",
                {
                    "textDocument": {"uri": uri(path), "version": version},
                    "contentChanges": [{"text": text}],
                },
            )

        def diagnostics(self, path, version=None, timeout=TIMEOUT):
            key = uri_key(uri(path))

            def match(m):
                if m.get("method") != "textDocument/publishDiagnostics":
                    return False
                p = m["params"]
                return uri_key(p["uri"]) == key and (version is None or p.get("version") == version)

            return self.wait(match, timeout=timeout)["params"]

        def alive(self):
            req_id, msg = self.request_message("agni/ping", {})
            self.send(msg)
            resp = self.response(req_id)
            assert resp.get("error", {}).get("code") == -32601, resp

        def stop(self):
            if self.process.poll() is None:
                try:
                    self.request("shutdown", None, timeout=10)
                    self.notify("exit", None)
                except (OSError, AssertionError):
                    pass
            try:
                return self.process.wait(timeout=10)
            finally:
                self.close()

        def close(self):
            if self.process.poll() is None:
                self.process.kill()
                self.process.wait()
            for stream in (self.process.stdin, self.process.stdout):
                try:
                    stream.close()
                except OSError:
                    pass
            self.log.close()


    # ---------------------------------------------------------------------------
    # Test suite
    # ---------------------------------------------------------------------------
    class OoStageGTests(unittest.TestCase):
        def setUp(self):
            self.tmp = Path(tempfile.mkdtemp(prefix="agni-oo-g-", dir=str(WORK_ROOT))).resolve()
            self.cache = self.tmp / "cache"
            self.clients = []

        def tearDown(self):
            for client in self.clients:
                if client.process.poll() is None:
                    client.close()
            shutil.rmtree(self.tmp, ignore_errors=True)

        def start_lsp(self, cwd, folders=None):
            client = LspClient(cwd)
            self.clients.append(client)
            client.initialize(folders=folders if folders is not None else [cwd])
            return client

        def write_file(self, rel, text, root=None):
            base = Path(root) if root is not None else self.tmp
            p = base / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_text(text, encoding="utf-8")
            return p

        def write_project(self, name, files, language="2026", extra_toml=""):
            proj = self.tmp / name
            proj.mkdir(parents=True, exist_ok=True)
            lang_line = f'language = "{language}"\n' if language is not None else ""
            (proj / "agni.toml").write_text(
                f'[package]\nname = "{name}"\nversion = "0.1.0"\nentry = "src/main.agni"\n{lang_line}{extra_toml}',
                encoding="utf-8",
            )
            written = {}
            for rel, content in files.items():
                written[rel] = self.write_file(rel, content, root=proj)
            return proj, written

        def fmt_stdin(self, source, logical_path=None, language="2026", expected=0):
            data = source.encode("utf-8") if isinstance(source, str) else source
            logical = logical_path or (self.tmp / "main.agni")
            args = ["fmt"]
            if language is not None:
                args.append(f"--language={language}")
            args += ["--stdin", "--stdin-filepath", logical]
            proc = run_cmd(AGNI_EXE, *args, cwd=self.tmp, input_data=data, expected=expected)
            return proc.stdout

        def fmt_stable(self, source, logical_path=None, language="2026"):
            first = self.fmt_stdin(source, logical_path=logical_path, language=language)
            second = self.fmt_stdin(first, logical_path=logical_path, language=language)
            self.assertEqual(second, first, "formatter was not idempotent on 2nd pass")
            return first.decode("utf-8")

        def doc_json(self, src, out_name="doc.json", language="2026"):
            out_path = self.tmp / out_name
            args = ["doc", src, "--format", "json"]
            if language is not None:
                args.append(f"--language={language}")
            args += ["--out", out_path]
            run_cmd(AGNI_EXE, *args, cwd=self.tmp, expected=0)
            return json.loads(out_path.read_text(encoding="utf-8"))

        def exe_name(self, stem):
            return stem + (".exe" if os.name == "nt" else "")

        def build_and_run_file(self, src, *, exe=AGNI_EXE, cache=None, language="2026", expected_rc=0, suffix=""):
            out_exe = self.tmp / self.exe_name(src.stem + suffix)
            args = ["build", src]
            if language is not None:
                args.append(f"--language={language}")
            if cache is not None:
                args += ["--cache-root", cache]
            args += ["-o", out_exe]
            build_proc = run_cmd(exe, *args, expected=0)
            run_proc = run_cmd(out_exe, cwd=self.tmp, expected=expected_rc)
            return build_proc, run_proc

        def build_project(self, proj, build_dir, extra=(), expected=0):
            env = {"AGNI_BUILD_DIR": str(build_dir)}
            return run_cmd(
                AGNI_EXE,
                "build",
                "--manifest-path",
                proj / "agni.toml",
                "--offline",
                *extra,
                cwd=proj,
                env=env,
                expected=expected,
            )

        def find_project_exe(self, build_dir, pkg_name):
            candidates = [
                build_dir / "dev" / self.exe_name(pkg_name),
                build_dir / "dev" / "bin" / self.exe_name(pkg_name),
            ]
            for cand in candidates:
                if cand.exists():
                    return cand
            matches = list(build_dir.rglob(self.exe_name(pkg_name)))
            self.assertTrue(matches, f"built executable {pkg_name} not found under {build_dir}")
            return matches[0]

        # ------------------------------------------------------------------
        # M02: Formatter canonical output + idempotence
        # ------------------------------------------------------------------
        def test_m02_formatter_living_wrappers_in_range_views_long_contracts(self):
            # §1.2 examples::living
            living_fmt = self.fmt_stable(LIVING_S12_SRC, self.tmp / "living.agni")
            self.assertIn("// §1.2 examples::living", living_fmt)
            self.assertIn("interface Living: Damageable, Healable", living_fmt)
            self.assertIn("struct Player: Living(health)", living_fmt)
            self.assertIn("fn Health::create(maximum: i32): Health", living_fmt)
            self.assertIn("return Health { current: maximum, maximum };", living_fmt)
            self.assertIn("return .create(100);", living_fmt)
            self.assertIn("mut fn Health.take_damage(amount: i32)", living_fmt)
            self.assertIn("fn Health.remaining(): i32 => self.current;", living_fmt)

            # §4.6 examples::wrappers
            wrappers_fmt = self.fmt_stable(WRAPPERS_S46_SRC, self.tmp / "wrappers.agni")
            self.assertIn("// §4.6 examples::wrappers", wrappers_fmt)
            self.assertIn("struct Door: Damageable(health)", wrappers_fmt)
            self.assertIn("struct SealedDoor: Damageable(health)", wrappers_fmt)
            self.assertIn("struct Werewolf: Living(health)", wrappers_fmt)
            self.assertIn("Door { health: .create(80) }", wrappers_fmt)

            # §5.10 in_range
            in_range_fmt = self.fmt_stable(IN_RANGE_S510_SRC, self.tmp / "defaults.agni")
            self.assertIn("fn in_range(value: i32, low: i32 = 0, high: i32 = MAX_SCORE): bool", in_range_fmt)
            self.assertIn("in_range(75)", in_range_fmt)
            self.assertIn("in_range(50, 10)", in_range_fmt)

            # Field-scoped view + comments preserved
            view_src = (
                "module m;\n"
                "// step comment\n"
                "struct World { events: i32; velocities: i32; }\n"
                "fn  World.step(self: &mut World.{events, &velocities}) { self.events += self.velocities; }\n"
            )
            view_fmt = self.fmt_stable(view_src, self.tmp / "view.agni")
            self.assertIn("// step comment", view_fmt)
            self.assertIn("fn World.step(self: &mut World.{events, &velocities})", view_fmt)

            # Long contract list
            long_contracts_src = (
                "module long_contracts;\n"
                "interface Alpha { fn a(); }\n"
                "interface Beta { fn b(); }\n"
                "interface Gamma { fn c(); }\n"
                "interface Delta { fn d(); }\n"
                "interface Epsilon { fn e(); }\n"
                "interface Zeta { fn f(); }\n"
                "// keep combined comment\n"
                "interface CombinedSuperContract: Alpha, Beta, Gamma, Delta, Epsilon, Zeta { fn run_all(); }\n"
                "struct Actor: Alpha, Beta, Gamma, Delta, Epsilon, Zeta { id: i32; }\n"
            )
            long_fmt = self.fmt_stable(long_contracts_src, self.tmp / "long_contracts.agni")
            self.assertIn("// keep combined comment", long_fmt)
            for iface in ("Alpha", "Beta", "Gamma", "Delta", "Epsilon", "Zeta"):
                self.assertIn(iface, long_fmt)
            self.assertIn("CombinedSuperContract:", long_fmt)

        # ------------------------------------------------------------------
        # M02: LSP hover, completion, signature help, go-to-definition
        # ------------------------------------------------------------------
        def test_m02_lsp_hover_completion_signature_and_definition(self):
            main_src = """module main;

const MAX_SCORE: i32 = 100;

enum Direction {
    North,
    South,
}

interface Damageable {
    mut fn take_damage(amount: i32);
    fn remaining(): i32;
}
interface Healable {
    mut fn heal(amount: i32);
}
interface Living: Damageable, Healable {
    fn Self::spawn(): Self;
    fn is_alive(): bool => self.remaining() > 0;
}

struct Health: Living {
    current: i32;
    maximum: i32;
}
fn Health::create(maximum: i32): Health {
    return Health { current: maximum, maximum };
}
fn Health::spawn(): Health {
    return .create(100);
}
mut fn Health.take_damage(amount: i32) {
    self.current -= amount;
}
fn Health.remaining(): i32 => self.current;
mut fn Health.heal(amount: i32) {
    self.current += amount;
}
move fn Health.consume(): i32 => self.current;

struct Player: Living(health) {
    health: Health;
}
fn Player::spawn(): Player {
    return Player { health: .create(100) };
}

fn in_range(value: i32, low: i32 = 0, high: i32 = MAX_SCORE): bool {
    return value >= low && value <= high;
}

fn make_health(): Health {
    return .create(50);
}

fn make_dir(): Direction {
    return .North;
}

fn main(): i32 {
    var player = Player::spawn();
    player.take_damage(10);
    let check: fn(i32, i32, i32): bool = in_range;
    let a = in_range(75, 0);
    let b = check(75, 0, 100);
    if (a && b && player.is_alive()) {
        return 0;
    }
    return 1;
}
"""
            proj, files = self.write_project("m02_lsp", {"src/main.agni": main_src}, language="2026")
            main_path = files["src/main.agni"]
            client = self.start_lsp(proj)
            client.open(main_path, main_src, version=1)
            diags = client.diagnostics(main_path, version=1)
            self.assertEqual(errors(diags), [], diags)

            # Hover on fn, mut fn, move fn, fn Type::name, defaulted fn, and delegated call
            for needle, expected_bits in [
                ("remaining(): i32 => self.current", ("fn", "remaining")),
                ("take_damage(amount: i32)", ("mut fn", "take_damage")),
                ("consume(): i32", ("move fn", "consume")),
                ("Player::spawn", ("spawn", "Player")),
                ("in_range(value: i32", ("in_range", "MAX_SCORE")),
                ("player.take_damage", ("take_damage",)),
            ]:
                delta = needle.find("take_damage") if needle.startswith("player.") else 0
                if needle.startswith("Player::"):
                    delta = len("Player::")
                h = client.result(
                    "textDocument/hover",
                    {"textDocument": {"uri": uri(main_path)}, "position": pos_at(main_src, needle, delta=delta)},
                )
                txt = hover_text(h)
                self.assertTrue(txt.strip(), f"empty hover for {needle!r}")
                for bit in expected_bits:
                    self.assertIn(bit, txt, f"hover for {needle!r} missing {bit!r}:\n{txt}")

            # Signature help: direct call (defaults + active param) vs indirect fn pointer (full arity)
            sig_direct = client.result(
                "textDocument/signatureHelp",
                {"textDocument": {"uri": uri(main_path)}, "position": pos_at(main_src, "in_range(75, 0)", delta=len("in_range(75, "))},
            )
            self.assertIsNotNone(sig_direct)
            self.assertTrue(sig_direct.get("signatures"))
            d_sig = sig_direct["signatures"][0]
            self.assertEqual(sig_direct.get("activeParameter"), 1)
            self.assertIn("= 0", d_sig["label"])
            self.assertIn("MAX_SCORE", d_sig["label"])

            sig_indirect = client.result(
                "textDocument/signatureHelp",
                {"textDocument": {"uri": uri(main_path)}, "position": pos_at(main_src, "check(75, 0, 100)", delta=len("check(75, "))},
            )
            self.assertIsNotNone(sig_indirect)
            self.assertTrue(sig_indirect.get("signatures"))
            i_sig = sig_indirect["signatures"][0]
            self.assertEqual(sig_indirect.get("activeParameter"), 1)
            self.assertEqual(len(i_sig.get("parameters", [])), 3)
            self.assertNotIn("MAX_SCORE", i_sig["label"])

            # Go-to-definition on delegated call player.take_damage
            locs = def_locations(
                client.result(
                    "textDocument/definition",
                    {
                        "textDocument": {"uri": uri(main_path)},
                        "position": pos_at(main_src, "player.take_damage", delta=len("player.")),
                    },
                )
            )
            self.assertTrue(locs, "expected definition location for delegated call player.take_damage")
            target_uri = locs[0].get("targetUri") or locs[0].get("uri")
            self.assertEqual(uri_key(target_uri), uri_key(uri(main_path)))
            target_range = locs[0].get("targetRange") or locs[0].get("range")
            self.assertIsNotNone(target_range)
            expected_def_lines = {
                pos_at(main_src, needle)["line"]
                for needle in (
                    "mut fn take_damage(amount: i32);",
                    "mut fn Health.take_damage(amount: i32)",
                    "struct Player: Living(health)",
                )
            }
            actual_def_line = target_range["start"]["line"]
            self.assertIn(
                actual_def_line,
                expected_def_lines,
                f"delegated go-to-definition landed on unexpected line {actual_def_line}; expected one of {sorted(expected_def_lines)}",
            )

            # Completion checks using incremental document edits
            def complete_after(snippet, version):
                mutated = main_src.replace("player.take_damage(10);", snippet, 1)
                client.change(main_path, mutated, version=version)
                client.diagnostics(main_path, version=version)
                idx = mutated.index(snippet) + len(snippet)
                res = client.result(
                    "textDocument/completion",
                    {"textDocument": {"uri": uri(main_path)}, "position": position(mutated, idx)},
                )
                return completion_labels(res)

            dot_labels = complete_after("player.", 2)
            for member in ("take_damage", "remaining", "heal", "is_alive"):
                self.assertIn(member, dot_labels, f"player. completion missing {member}: {dot_labels}")
            self.assertNotIn("self", dot_labels, f"synthetic self leaked into player. completion: {dot_labels}")

            type_labels = complete_after("let _s = Player::", 3)
            self.assertIn("spawn", type_labels, f"Player:: completion missing spawn: {type_labels}")

            enum_labels = complete_after("let _d = Direction::", 4)
            self.assertIn("North", enum_labels, f"Direction:: completion missing North: {enum_labels}")
            self.assertIn("South", enum_labels, f"Direction:: completion missing South: {enum_labels}")

            # Leading `.` contextual completion (expected-type factory & variant)
            ctx_factory_src = main_src.replace("return .create(50);", "return .", 1)
            client.change(main_path, ctx_factory_src, version=5)
            client.diagnostics(main_path, version=5)
            factory_labels = completion_labels(
                client.result(
                    "textDocument/completion",
                    {
                        "textDocument": {"uri": uri(main_path)},
                        "position": pos_at(ctx_factory_src, "fn make_health(): Health {\n    return .", delta=len("fn make_health(): Health {\n    return .")),
                    },
                )
            )
            self.assertIn("create", factory_labels, f"contextual . completion for Health missing create: {factory_labels}")

            ctx_enum_src = main_src.replace("return .North;", "return .", 1)
            client.change(main_path, ctx_enum_src, version=6)
            client.diagnostics(main_path, version=6)
            ctx_enum_labels = completion_labels(
                client.result(
                    "textDocument/completion",
                    {
                        "textDocument": {"uri": uri(main_path)},
                        "position": pos_at(ctx_enum_src, "fn make_dir(): Direction {\n    return .", delta=len("fn make_dir(): Direction {\n    return .")),
                    },
                )
            )
            self.assertIn("North", ctx_enum_labels, f"contextual . completion for Direction missing North: {ctx_enum_labels}")
            client.alive()
            self.assertEqual(client.stop(), 0)

        # ------------------------------------------------------------------
        # M02: LSP rename (delegated field + shorthand local + shorthand field)
        # ------------------------------------------------------------------
        def test_m02_lsp_rename_delegated_field_and_shorthand(self):
            src = """module main;

interface Pingable {
    fn ping(): i32;
}
struct Inner: Pingable {
    val: i32;
}
fn Inner.ping(): i32 => self.val;

struct Player: Pingable(health) {
    health: Inner;
}

struct Point {
    x: i32;
    y: i32;
}

fn make_point(x: i32, y: i32): Point {
    return Point { x, y };
}

fn main(): i32 {
    let p = Player { health: Inner { val: 1 } };
    let pt = make_point(p.ping(), 2);
    return pt.x + pt.y - 3;
}
"""
            proj, files = self.write_project("m02_rename", {"src/main.agni": src}, language="2026")
            main_path = files["src/main.agni"]
            client = self.start_lsp(proj)
            client.open(main_path, src, version=1)
            self.assertEqual(errors(client.diagnostics(main_path, version=1)), [])

            # 1. Rename delegated field health -> hp
            edit_health = client.result(
                "textDocument/rename",
                {
                    "textDocument": {"uri": uri(main_path)},
                    "position": pos_at(src, "health: Inner;"),
                    "newName": "hp",
                },
            )
            after_health = apply_workspace_edit(edit_health, {main_path: src})[main_path]
            self.assertIn("struct Player: Pingable(hp)", after_health)
            self.assertIn("hp: Inner;", after_health)
            self.assertIn("Player { hp: Inner { val: 1 } }", after_health)

            # 2. Rename shorthand local x -> horizontal (expands `{ x, y }` -> `{ x: horizontal, y }`)
            edit_local = client.result(
                "textDocument/rename",
                {
                    "textDocument": {"uri": uri(main_path)},
                    "position": pos_at(src, "fn make_point(x: i32", delta=len("fn make_point(")),
                    "newName": "horizontal",
                },
            )
            after_local = apply_workspace_edit(edit_local, {main_path: src})[main_path]
            self.assertIn("fn make_point(horizontal: i32", after_local)
            self.assertIn("Point { x: horizontal, y }", after_local)

            # 3. Rename shorthand field x -> left (expands `{ x, y }` -> `{ left: x, y }`)
            edit_field = client.result(
                "textDocument/rename",
                {
                    "textDocument": {"uri": uri(main_path)},
                    "position": pos_at(src, "x: i32;\n    y: i32;"),
                    "newName": "left",
                },
            )
            after_field = apply_workspace_edit(edit_field, {main_path: src})[main_path]
            self.assertIn("left: i32;", after_field)
            self.assertIn("Point { left: x, y }", after_field)
            self.assertIn("return pt.left + pt.y - 3;", after_field)
            client.alive()
            self.assertEqual(client.stop(), 0)

        # ------------------------------------------------------------------
        # B04: Formatter idempotence + LSP hover, completion, and rename
        # ------------------------------------------------------------------
        def test_b04_shorthand_closure_formatter_and_lsp(self):
            fmt_src = (
                "module b04_fmt;\n\n"
                "fn demo() {\n"
                "    let a = filter(items, x => x.active);\n"
                "    let b = sort_by(items, (a, b) => a.key < b.key);\n"
                "    let c = run(() => refresh());\n"
                "    each(items, x => { process(x); });\n"
                "    let d = curry(x => y => x + y);\n"
                "}\n"
            )
            formatted = self.fmt_stable(fmt_src, self.tmp / "b04_fmt.agni", language="2026")
            self.assertIn("x => x.active", formatted)
            self.assertIn("(a, b) => a.key < b.key", formatted)
            self.assertIn("() => refresh()", formatted)
            self.assertIn("x => {", formatted)
            self.assertIn("process(x);", formatted)
            self.assertIn("x => y => x + y", formatted)

            lsp_src = """module main;

struct Item {
    x: i32;
    active: bool;
}
fn Item.score(): i32 => self.x;

fn check_item<F: Fn(Item): bool>(it: Item, cb: F): bool => cb(it);

fn main(): i32 {
    let x = 99;
    let it = Item { x: 1, active: true };
    let ok = check_item(it, x => x.active && x.x == 1);
    return if (ok) { x - 99 } else { 1 };
}
"""
            proj, files = self.write_project("b04_lsp", {"src/main.agni": lsp_src}, language="2026")
            main_path = files["src/main.agni"]
            client = self.start_lsp(proj)
            client.open(main_path, lsp_src, version=1)
            self.assertEqual(errors(client.diagnostics(main_path, version=1)), [])

            # Hover on shorthand closure parameter `x` shows inferred type `Item`
            hover_res = client.result(
                "textDocument/hover",
                {
                    "textDocument": {"uri": uri(main_path)},
                    "position": pos_at(lsp_src, "x => x.active"),
                },
            )
            txt = hover_text(hover_res)
            self.assertIn("Item", txt, f"expected inferred type Item in hover for shorthand param x:\n{txt}")

            # Rename shorthand param `x` -> `item` (updates decl & body uses only, preserving `.x` and outer local `x`)
            rename_edit = client.result(
                "textDocument/rename",
                {
                    "textDocument": {"uri": uri(main_path)},
                    "position": pos_at(lsp_src, "x => x.active"),
                    "newName": "item",
                },
            )
            after_rename = apply_workspace_edit(rename_edit, {main_path: lsp_src})[main_path]
            self.assertIn("item => item.active && item.x == 1", after_rename)
            self.assertIn("let x = 99;", after_rename)
            self.assertIn("return if (ok) { x - 99 } else { 1 };", after_rename)
            self.assertIn("x: i32;", after_rename)
            self.assertIn("fn Item.score(): i32 => self.x;", after_rename)
            self.assertIn("Item { x: 1, active: true }", after_rename)

            # Member completion on `x.` inside `x => x.`
            comp_src = lsp_src.replace(
                "check_item(it, x => x.active && x.x == 1);",
                "check_item(it, x => x.);",
                1,
            )
            client.change(main_path, comp_src, version=2)
            client.diagnostics(main_path, version=2)
            comp_res = client.result(
                "textDocument/completion",
                {
                    "textDocument": {"uri": uri(main_path)},
                    "position": pos_at(comp_src, "x => x.", delta=len("x => x.")),
                },
            )
            labels = completion_labels(comp_res)
            for member in ("active", "x", "score"):
                self.assertIn(member, labels, f"x. completion inside shorthand closure missing {member}: {labels}")
            client.alive()
            self.assertEqual(client.stop(), 0)

        # ------------------------------------------------------------------
        # M03: Incremental invalidation across producer changes
        # ------------------------------------------------------------------
        def test_m03_incremental_invalidation_parent_delegation_default_receiver(self):
            producer_base = """module producer;

pub interface Base {
    fn value(): i32;
}
pub interface Derived: Base {
    fn bonus(): i32 => self.value() + 10;
}
pub struct Core: Derived {
    n: i32;
}
pub fn Core::new(n: i32): Core {
    return Core { n };
}
pub fn Core.value(): i32 => self.n;

pub struct Wrapper: Derived(core) {
    core: Core;
}
pub fn Wrapper::new(n: i32): Wrapper {
    return Wrapper { core: .new(n) };
}
"""
            main_src = """module main;
import producer;

fn main(): i32 {
    let w = producer::Wrapper::new(5);
    return w.bonus();
}
"""
            proj, files = self.write_project(
                "m03_inc",
                {"src/producer.agni": producer_base, "src/main.agni": main_src},
                language="2026",
            )
            inc_build = self.tmp / "m03_inc_build"
            self.build_project(proj, inc_build, expected=0)
            rc0 = run_cmd(self.find_project_exe(inc_build, "m03_inc"), expected=None).returncode
            self.assertEqual(rc0, 15)

            def compare_inc_vs_clean(label, new_producer, expect_rc, run_rc=None):
                files["src/producer.agni"].write_text(new_producer, encoding="utf-8")
                clean_build = self.tmp / f"m03_clean_{label}"
                inc_proc = self.build_project(proj, inc_build, expected=expect_rc)
                clean_proc = self.build_project(proj, clean_build, expected=expect_rc)
                self.assertEqual(inc_proc.returncode, clean_proc.returncode, label)
                if expect_rc == 0 and run_rc is not None:
                    inc_run = run_cmd(self.find_project_exe(inc_build, "m03_inc"), expected=run_rc)
                    clean_run = run_cmd(self.find_project_exe(clean_build, "m03_inc"), expected=run_rc)
                    self.assertEqual(inc_run.stdout, clean_run.stdout, label)

            # 1. Default body edit in interface -> reflected in incremental and clean builds
            compare_inc_vs_clean(
                "default_body",
                producer_base.replace("self.value() + 10", "self.value() + 25"),
                expect_rc=0,
                run_rc=30,
            )
            # 2. Parent interface edit (adds unimplemented required method) -> both fail
            compare_inc_vs_clean(
                "parent_iface",
                producer_base.replace("fn value(): i32;", "fn value(): i32;\n    fn extra(): i32;"),
                expect_rc=1,
            )
            # 3. Delegation target field edit (missing field) -> both fail
            compare_inc_vs_clean(
                "delegation_field",
                producer_base.replace("struct Wrapper: Derived(core)", "struct Wrapper: Derived(missing_field)"),
                expect_rc=1,
            )
            # 4. Receiver mode change (fn -> mut fn called on immutable let) -> both fail
            compare_inc_vs_clean(
                "receiver_mode",
                producer_base.replace("fn bonus(): i32", "mut fn bonus(): i32"),
                expect_rc=1,
            )

        # ------------------------------------------------------------------
        # M04: Unrelated edit + no-op rebuild control
        # ------------------------------------------------------------------
        def test_m04_unrelated_edit_and_noop_rebuild(self):
            producer_src = """module producer;
pub struct Counter { n: i32; }
pub fn Counter::make(n: i32): Counter { return Counter { n }; }
pub fn Counter.get(): i32 => self.n;
"""
            unrelated_src = """module unrelated;
pub fn helper(): i32 => 7;
"""
            main_src = """module main;
import producer;
import unrelated;
fn main(): i32 {
    let c = producer::Counter::make(12);
    return c.get() + unrelated::helper();
}
"""
            proj, files = self.write_project(
                "m04_ctrl",
                {
                    "src/producer.agni": producer_src,
                    "src/unrelated.agni": unrelated_src,
                    "src/main.agni": main_src,
                },
                language="2026",
            )
            bdir = self.tmp / "m04_build"
            self.build_project(proj, bdir, expected=0)
            run_cmd(self.find_project_exe(bdir, "m04_ctrl"), expected=19)

            # Edit unrelated method body and add unrelated import
            files["src/unrelated.agni"].write_text(
                "module unrelated;\nimport producer;\npub fn helper(): i32 => 9;\npub fn unused(): i32 => producer::Counter::make(1).get();\n",
                encoding="utf-8",
            )
            self.build_project(proj, bdir, expected=0)
            run_cmd(self.find_project_exe(bdir, "m04_ctrl"), expected=21)

            # No-op rebuild must hit cache without relinking/rewriting artifact
            exe_path = self.find_project_exe(bdir, "m04_ctrl")
            mtime_before = exe_path.stat().st_mtime_ns
            noop = self.build_project(proj, bdir, extra=["-v"], expected=0)
            self.assertIn("[agni] cache hit (no-op):", noop.stderr, noop.stderr)
            self.assertEqual(exe_path.stat().st_mtime_ns, mtime_before, "no-op rebuild unexpectedly rewrote executable")
            run_cmd(exe_path, expected=21)

        # ------------------------------------------------------------------
        # M05: Stale grammar cache isolation & incomplete source recovery
        # ------------------------------------------------------------------
        def test_m05_stale_grammar_cache_isolation(self):
            shared_cache = self.tmp / "shared_mode_cache"
            beta_file = self.write_file(
                "mode_beta.agni",
                """module mode_beta;
interface Ping { fn ping(): i32; }
struct S: Ping { v: i32; }
fn S.ping(): i32 => self.v;
fn main(): i32 { return S { v: 0 }.ping(); }
""",
            )
            # 1. Populate cache in legacy mode (must reject Beta2026 syntax)
            run_cmd(AGNI_EXE, "check", beta_file, "--language=legacy", "--cache-root", shared_cache, expected=1)
            # 2. Same file, same cache-root in 2026 mode MUST succeed (must NOT reuse legacy AST/verdict)
            run_cmd(AGNI_EXE, "check", beta_file, "--language=2026", "--cache-root", shared_cache, expected=0)
            self.build_and_run_file(beta_file, cache=shared_cache, language="2026", expected_rc=0, suffix="_2026")
            # 3. Legacy mode again sharing same cache-root MUST STILL reject
            run_cmd(AGNI_EXE, "check", beta_file, "--language=legacy", "--cache-root", shared_cache, expected=1)

        def test_m05_incomplete_source_recovery_cli_and_lsp(self):
            cases = {
                "path_colon": "module m;\nstruct Player { x: i32; }\nfn main(): i32 { let a = Player::\nreturn 0; }\n",
                "member_dot": "module m;\nstruct Player { x: i32; }\nfn main(): i32 { let player = Player { x: 1 }; player.\nreturn 0; }\n",
                "generic_open": "module m;\nfn read<T, U>(): i32 => 0;\nfn main(): i32 { return read<User,\n}\n",
                "struct_colon": "module m;\nstruct S: \nfn main(): i32 => 0;\n",
                "incomplete_default": "module m;\nfn f(a: i32 = )\nfn main(): i32 => 0;\n",
            }
            proj, _ = self.write_project("m05_rec", {"src/main.agni": "module main;\nfn main(): i32 => 0;\n"}, language="2026")
            client = self.start_lsp(proj)
            main_path = proj / "src" / "main.agni"
            client.open(main_path, "module main;\nfn main(): i32 => 0;\n", version=1)
            client.diagnostics(main_path, version=1)

            version = 2
            for name, snippet in cases.items():
                # CLI check recovers cleanly with non-zero exit (no crash/signal)
                src = self.write_file(f"rec_{name}.agni", snippet)
                cli_proc = run_cmd(
                    AGNI_EXE, "check", src, "--language=2026", "--cache-root", self.cache, expected=None, timeout=15
                )
                self.assertEqual(cli_proc.returncode, 1, f"{name}: expected rc=1, got {cli_proc.returncode}: {cli_proc.stderr}")

                # LSP publishes diagnostics and stays alive
                client.change(main_path, snippet, version=version)
                diags = client.diagnostics(main_path, version=version, timeout=15)
                self.assertTrue(errors(diags), f"{name}: expected LSP error diagnostic, got {diags}")
                client.alive()
                version += 1

            self.assertEqual(client.stop(), 0)

        # ------------------------------------------------------------------
        # M06: Migration rehearsal on baseline fixtures + representative examples
        # ------------------------------------------------------------------
        def test_m06_migration_rehearsal_baseline_and_examples(self):
            fixtures = sorted(FIXTURES_DIR.glob("*.agni"))
            self.assertGreaterEqual(len(fixtures), 3)
            for fixture in fixtures:
                with self.subTest(fixture=fixture.name):
                    proj, files = self.write_project(
                        f"m06_{fixture.stem}",
                        {"src/main.agni": fixture.read_text(encoding="utf-8")},
                        language="legacy",
                    )
                    target = files["src/main.agni"]
                    original = target.read_text(encoding="utf-8")

                    dry = run_cmd(
                        AGNI_EXE,
                        "fix",
                        "--migrate=oo-syntax",
                        "--dry-run",
                        "--manifest-path",
                        proj / "agni.toml",
                        "--offline",
                        "--format",
                        "json",
                        expected=0,
                    )
                    dry_json = json.loads(dry.stdout)
                    self.assertTrue(dry_json["dry_run"])
                    self.assertEqual(target.read_text(encoding="utf-8"), original)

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
                    self.assertFalse(applied_json["dry_run"])
                    self.assertTrue(applied_json["verified_empty_second_diff"])

                    # 2nd pass idempotence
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

                    self.build_and_run_file(target, cache=self.cache, language="2026", expected_rc=0, suffix=f"_{fixture.stem}")

            # Representative multi-file rehearsal with already-migrated Beta2026 examples
            arith_text = (EXAMPLES_DIR / "basics" / "types_casts.agni").read_text(encoding="utf-8")
            enums_text = (EXAMPLES_DIR / "data" / "enums_match.agni").read_text(encoding="utf-8")
            multi_proj, multi_files = self.write_project(
                "m06_examples",
                {
                    "src/main.agni": arith_text,
                    "src/borrowed_enums.agni": enums_text,
                },
                language="2026",
            )
            dry_multi = run_cmd(
                AGNI_EXE, "fix", "--migrate=oo-syntax", "--dry-run",
                "--manifest-path", multi_proj / "agni.toml", "--offline", "--format", "json", expected=0,
            )
            self.assertTrue(json.loads(dry_multi.stdout)["dry_run"])
            self.assertEqual(json.loads(dry_multi.stdout)["applied_fixes"], 0)

            apply_multi = run_cmd(
                AGNI_EXE, "fix", "--migrate=oo-syntax", "--apply",
                "--manifest-path", multi_proj / "agni.toml", "--offline", "--format", "json", expected=0,
            )
            self.assertTrue(json.loads(apply_multi.stdout)["verified_empty_second_diff"])
            self.assertEqual(json.loads(apply_multi.stdout)["applied_fixes"], 0)

            second_multi = run_cmd(
                AGNI_EXE, "fix", "--migrate=oo-syntax", "--language=2026",
                "--manifest-path", multi_proj / "agni.toml", "--offline", "--format", "json", expected=0,
            )
            self.assertEqual(json.loads(second_multi.stdout)["applied_fixes"], 0)

            self.build_and_run_file(multi_files["src/main.agni"], cache=self.cache, language="2026", expected_rc=0, suffix="_arith")
            self.build_and_run_file(multi_files["src/borrowed_enums.agni"], cache=self.cache, language="2026", expected_rc=0, suffix="_enums")

        # ------------------------------------------------------------------
        # V12: Parameter default tooling (fmt, rename, doc JSON, LSP sig, recovery)
        # ------------------------------------------------------------------
        def test_v12_parameter_default_tooling(self):
            # 1. Double-format preserves default expression and omitted call site
            formatted = self.fmt_stable(IN_RANGE_S510_SRC, self.tmp / "v12_defaults.agni")
            self.assertIn("high: i32 = MAX_SCORE", formatted)
            self.assertIn("in_range(75)", formatted)

            # 2. agni doc --format json --language=2026 exposes default/required metadata
            doc_file = self.write_file("v12_doc.agni", IN_RANGE_S510_SRC)
            doc_data = self.doc_json(doc_file, out_name="v12_doc.json", language="2026")
            items = [it for mod in doc_data.get("modules", []) for it in mod.get("items", [])]
            in_range_items = [it for it in items if it.get("name") == "in_range"]
            self.assertTrue(in_range_items, f"in_range missing from doc JSON: {doc_data}")
            item = in_range_items[0]
            self.assertIn("low: i32 = 0", item.get("signature", ""))
            self.assertIn("high: i32 = MAX_SCORE", item.get("signature", ""))
            params = item.get("parameters") or item.get("params")
            self.assertTrue(params and len(params) == 3, f"doc JSON missing structured parameter default/required metadata: {item}")
            p_by_name = {p.get("name"): p for p in params}
            self.assertTrue(p_by_name["value"].get("required", True))
            self.assertFalse(p_by_name["low"].get("required", True))
            self.assertEqual(p_by_name["low"].get("default"), "0")
            self.assertFalse(p_by_name["high"].get("required", True))
            self.assertEqual(p_by_name["high"].get("default"), "MAX_SCORE")

            # 3. LSP signature help agrees + rename MAX_SCORE -> LIMIT updates default
            lsp_src = IN_RANGE_S510_SRC.replace("in_range(50, 10)", "in_range(50, )")
            proj, files = self.write_project("v12_lsp", {"src/main.agni": lsp_src}, language="2026")
            main_path = files["src/main.agni"]
            client = self.start_lsp(proj)
            client.open(main_path, lsp_src, version=1)
            client.diagnostics(main_path, version=1)

            sig = client.result(
                "textDocument/signatureHelp",
                {"textDocument": {"uri": uri(main_path)}, "position": pos_at(lsp_src, "in_range(50, )", delta=len("in_range(50, "))},
            )
            self.assertIsNotNone(sig)
            self.assertEqual(sig.get("activeParameter"), 1)
            sig_label = sig["signatures"][0]["label"]
            self.assertIn("0", sig_label)
            self.assertIn("MAX_SCORE", sig_label)

            client.change(main_path, IN_RANGE_S510_SRC, version=2)
            self.assertEqual(errors(client.diagnostics(main_path, version=2)), [])

            rename_edit = client.result(
                "textDocument/rename",
                {
                    "textDocument": {"uri": uri(main_path)},
                    "position": pos_at(IN_RANGE_S510_SRC, "const MAX_SCORE", delta=len("const ")),
                    "newName": "LIMIT",
                },
            )
            renamed = apply_workspace_edit(rename_edit, {main_path: IN_RANGE_S510_SRC})[main_path]
            self.assertIn("const LIMIT: i32 = 100;", renamed)
            self.assertIn("high: i32 = LIMIT", renamed)

            # 4. Incomplete default recovers cleanly in LSP and CLI
            bad_default = "module main;\nfn f(a: i32 = ) {}\nfn main(): i32 => 0;\n"
            client.change(main_path, bad_default, version=3)
            self.assertTrue(errors(client.diagnostics(main_path, version=3)))
            client.alive()
            self.assertEqual(client.stop(), 0)

            bad_file = self.write_file("v12_bad_default.agni", bad_default)
            run_cmd(AGNI_EXE, "check", bad_file, "--language=2026", "--cache-root", self.cache, expected=1)

        # ------------------------------------------------------------------
        # S01: Full build vs incremental recheck vs LSP diagnostics agreement
        # ------------------------------------------------------------------
        def test_s01_build_incremental_lsp_agreement(self):
            good_src = LIVING_S12_SRC
            bad_src = LIVING_S12_SRC.replace("return 0;", 'return "wrong";', 1)
            proj, files = self.write_project("s01_agree", {"src/main.agni": good_src}, language="2026")
            main_path = files["src/main.agni"]
            bdir = self.tmp / "s01_build"

            self.build_project(proj, bdir, expected=0)
            recheck_ok = run_cmd(
                AGNI_EXE, "check", main_path, "--language=2026", "--cache-root", self.cache, "--format", "json", expected=0
            )
            self.assertEqual(json.loads(recheck_ok.stdout)["diagnostics"], [])

            client = self.start_lsp(proj)
            client.open(main_path, good_src, version=1)
            self.assertEqual(errors(client.diagnostics(main_path, version=1)), [])

            # Introduce error and compare full build, incremental check, and LSP
            files["src/main.agni"].write_text(bad_src, encoding="utf-8")
            self.build_project(proj, bdir, expected=1)
            recheck_bad = run_cmd(
                AGNI_EXE, "check", main_path, "--language=2026", "--cache-root", self.cache, "--format", "json", expected=1
            )
            cli_codes = {d["code"] for d in json.loads(recheck_bad.stdout)["diagnostics"] if d.get("severity") == "error"}
            self.assertTrue(cli_codes, recheck_bad.stdout)

            client.change(main_path, bad_src, version=2)
            lsp_diags = errors(client.diagnostics(main_path, version=2))
            lsp_codes = {d.get("code") for d in lsp_diags if d.get("code")}
            self.assertTrue(lsp_diags)
            self.assertTrue(lsp_codes, f"LSP diagnostics missing error codes: {lsp_diags}")
            self.assertEqual(lsp_codes, cli_codes)
            self.assertEqual(client.stop(), 0)

        # ------------------------------------------------------------------
        # S02: Failed inference probe must not leak bindings or diagnostics
        # ------------------------------------------------------------------
        def test_s02_failed_inference_probe_no_leak(self):
            src = """module main;

struct A { x: i32; }
fn A::make(v: i32): A => A { x: v };

fn broken(): i32 {
    let bad = .nonexistent(1);
    return 0;
}

fn valid_sibling(): i32 {
    let a: A = .make(42);
    let x = a.x;
    let b = A { x };
    return b.x;
}

fn main(): i32 => valid_sibling() - 42;
"""
            proj, files = self.write_project("s02_leak", {"src/main.agni": src}, language="2026")
            main_path = files["src/main.agni"]

            cli = run_cmd(
                AGNI_EXE, "check", main_path, "--language=2026", "--cache-root", self.cache, "--format", "json", expected=1
            )
            cli_diags = json.loads(cli.stdout)["diagnostics"]
            self.assertTrue(cli_diags)
            for d in cli_diags:
                line = d.get("primary_span", {}).get("start_line")
                self.assertIsInstance(line, int, f"diagnostic missing primary_span.start_line: {d}")
                self.assertGreater(line, 0, f"diagnostic has non-positive start_line: {d}")
                self.assertLessEqual(line, 10, f"diagnostic leaked into valid_sibling/main: {d}")

            client = self.start_lsp(proj)
            client.open(main_path, src, version=1)
            lsp_diags = errors(client.diagnostics(main_path, version=1))
            self.assertTrue(lsp_diags)
            for d in lsp_diags:
                start_line = d["range"]["start"]["line"]
                self.assertLess(start_line, 10, f"LSP diagnostic leaked into valid_sibling/main: {d}")

            # Hover on valid sibling remains accurate after failed probe in broken()
            h = client.result(
                "textDocument/hover",
                {"textDocument": {"uri": uri(main_path)}, "position": pos_at(src, "let x = a.x;", delta=4)},
            )
            self.assertIn("i32", hover_text(h))
            self.assertEqual(client.stop(), 0)

        # ------------------------------------------------------------------
        # S03: Scaling bounds (depth-8 generics, 12-interface diamond, invalid)
        # ------------------------------------------------------------------
        def test_s03_scaling_deep_generics_wide_diamond_and_invalid(self):
            # 1. Depth-8 nested generic calls
            expr = "42"
            for _ in range(8):
                expr = f"wrap({expr})"
            deep_src = (
                "module s03_deep;\n"
                "struct Box<T> { val: T; }\n"
                "fn wrap<T>(v: T): Box<T> => Box { val: move v };\n"
                "fn main(): i32 {\n"
                f"    let nested = {expr};\n"
                "    return nested.val.val.val.val.val.val.val.val - 42;\n"
                "}\n"
            )
            deep_file = self.write_file("s03_deep.agni", deep_src)
            t0 = time.monotonic()
            self.build_and_run_file(deep_file, cache=self.cache, language="2026", expected_rc=0)
            self.assertLess(time.monotonic() - t0, 5.0, "depth-8 generic compile/run exceeded 5s budget")

            # 2. Wide diamond interface graph (12 interfaces: Root + M1..M10 + Sink)
            m_ifaces = "\n".join(f"interface M{i}: Root {{ fn m{i}(): i32 => self.root() + {i}; }}" for i in range(1, 11))
            sink_parents = ", ".join(f"M{i}" for i in range(1, 11))
            diamond_src = (
                "module s03_diamond;\n"
                "interface Root { fn root(): i32; }\n"
                f"{m_ifaces}\n"
                f"interface Sink: {sink_parents} {{ fn total(): i32; }}\n"
                "struct Node: Sink { v: i32; }\n"
                "fn Node.root(): i32 => self.v;\n"
                "fn Node.total(): i32 => self.m1() + self.m10();\n"
                "fn main(): i32 { let n = Node { v: 1 }; return n.total() - 13; }\n"
            )
            diamond_file = self.write_file("s03_diamond.agni", diamond_src)
            t1 = time.monotonic()
            self.build_and_run_file(diamond_file, cache=self.cache, language="2026", expected_rc=0)
            self.assertLess(time.monotonic() - t1, 5.0, "12-interface diamond compile/run exceeded 5s budget")

            # 3. Deliberately invalid deep generic + diamond mismatch
            bad_src = diamond_src.replace(
                "module s03_diamond;\n",
                "module s03_diamond;\nstruct Box<T> { val: T; }\nfn wrap<T>(v: T): Box<T> => Box { val: move v };\n",
                1,
            ).replace(
                "return n.total() - 13;",
                "return wrap(wrap(wrap(wrap(wrap(wrap(wrap(wrap(move n))))))));",
                1,
            )
            bad_file = self.write_file("s03_invalid.agni", bad_src)
            t2 = time.monotonic()
            run_cmd(AGNI_EXE, "check", bad_file, "--language=2026", "--cache-root", self.cache, expected=1, timeout=10)
            self.assertLess(time.monotonic() - t2, 5.0, "invalid deep+diamond check exceeded 5s budget")

        # ------------------------------------------------------------------
        # S04: CLI JSON diagnostics vs LSP diagnostics/hover/signature agreement
        # ------------------------------------------------------------------
        def test_s04_cli_json_vs_lsp_agreement(self):
            src = """module main;
interface Counter {
    mut fn bump(delta: i32);
    fn read(): i32;
}
struct Core: Counter {
    count: i32;
}
mut fn Core.bump(delta: i32) {
    self.count += delta;
}
fn Core.read(): i32 => self.count;
struct Boxed: Counter(core) {
    core: Core;
}
fn make_boxed(count: i32 = 10): Boxed {
    let core = Core { count };
    return Boxed { core };
}
fn main(): i32 {
    var b = make_boxed();
    b.bump(1);
    return b.read() - 11;
}
"""
            proj, files = self.write_project("s04_agree", {"src/main.agni": src}, language="2026")
            main_path = files["src/main.agni"]

            cli_ok = run_cmd(
                AGNI_EXE, "check", main_path, "--language=2026", "--cache-root", self.cache, "--format", "json", expected=0
            )
            self.assertEqual(json.loads(cli_ok.stdout)["diagnostics"], [])

            client = self.start_lsp(proj)
            client.open(main_path, src, version=1)
            self.assertEqual(errors(client.diagnostics(main_path, version=1)), [])

            # Hover on delegated call and shorthand local
            h_bump = hover_text(
                client.result(
                    "textDocument/hover",
                    {"textDocument": {"uri": uri(main_path)}, "position": pos_at(src, "b.bump(1)", delta=2)},
                )
            )
            self.assertIn("bump", h_bump)
            h_shorthand = hover_text(
                client.result(
                    "textDocument/hover",
                    {"textDocument": {"uri": uri(main_path)}, "position": pos_at(src, "Boxed { core }", delta=len("Boxed { "))},
                )
            )
            self.assertIn("Core", h_shorthand)

            sig_bump = client.result(
                "textDocument/signatureHelp",
                {"textDocument": {"uri": uri(main_path)}, "position": pos_at(src, "b.bump(1)", delta=len("b.bump("))},
            )
            self.assertIsNotNone(sig_bump)
            self.assertIn("delta", sig_bump["signatures"][0]["label"])

            # Introduce bad call on shorthand/delegation and compare CLI JSON vs LSP
            bad = src.replace("b.bump(1);", "b.bump(1, 2);")
            files["src/main.agni"].write_text(bad, encoding="utf-8")
            cli_bad = run_cmd(
                AGNI_EXE, "check", main_path, "--language=2026", "--cache-root", self.cache, "--format", "json", expected=1
            )
            cli_codes = {d["code"] for d in json.loads(cli_bad.stdout)["diagnostics"] if d.get("severity") == "error"}
            client.change(main_path, bad, version=2)
            lsp_diags = errors(client.diagnostics(main_path, version=2))
            self.assertTrue(cli_codes and lsp_diags)
            lsp_codes = {d.get("code") for d in lsp_diags if d.get("code")}
            self.assertTrue(lsp_codes, f"LSP diagnostics missing error codes: {lsp_diags}")
            self.assertEqual(lsp_codes, cli_codes)
            self.assertEqual(client.stop(), 0)

        # ------------------------------------------------------------------
        # S05: Cold vs incremental after import/parent/assoc-type/default + control
        # ------------------------------------------------------------------
        def test_s05_cold_vs_incremental_multi_change(self):
            api_base = """module api;
pub interface Root {
    fn tag(): i32;
}
pub interface Provider: Root {
    type Output;
    fn make(v: i32): Self::Output;
}
pub struct Impl: Provider {
    pub base: i32;
}
type Impl::Output = i32;
pub fn Impl.tag(): i32 => self.base;
pub fn Impl.make(v: i32): i32 => self.base + v;
pub fn Impl.make_default(v: i32 = 3): i32 => self.make(v);
"""
            ctrl_base = "module ctrl;\npub fn pad(): i32 => 1;\n"
            main_base = """module main;
import api;
import ctrl;
fn main(): i32 {
    let x = api::Impl { base: 10 };
    return x.make_default() + x.tag() + ctrl::pad();
}
"""
            proj, files = self.write_project(
                "s05_matrix",
                {
                    "src/api.agni": api_base,
                    "src/ctrl.agni": ctrl_base,
                    "src/main.agni": main_base,
                },
                language="2026",
            )
            inc_dir = self.tmp / "s05_inc"
            self.build_project(proj, inc_dir, expected=0)
            run_cmd(self.find_project_exe(inc_dir, "s05_matrix"), expected=24)

            def check_step(name, api_txt=api_base, ctrl_txt=ctrl_base, main_txt=main_base, expect_build=0, expect_rc=None):
                files["src/api.agni"].write_text(api_txt, encoding="utf-8")
                files["src/ctrl.agni"].write_text(ctrl_txt, encoding="utf-8")
                files["src/main.agni"].write_text(main_txt, encoding="utf-8")
                cold_dir = self.tmp / f"s05_cold_{name}"
                self.build_project(proj, inc_dir, expected=expect_build)
                self.build_project(proj, cold_dir, expected=expect_build)
                if expect_build == 0 and expect_rc is not None:
                    run_cmd(self.find_project_exe(inc_dir, "s05_matrix"), expected=expect_rc)
                    run_cmd(self.find_project_exe(cold_dir, "s05_matrix"), expected=expect_rc)

            check_step("default_val", api_txt=api_base.replace("v: i32 = 3", "v: i32 = 7"), expect_rc=28)
            check_step("control_edit", ctrl_txt="module ctrl;\npub fn pad(): i32 => 5;\n", expect_rc=28)
            check_step("import_removed", main_txt=main_base.replace("import api;\n", ""), expect_build=1)
            check_step("parent_change", api_txt=api_base.replace("fn tag(): i32;", "fn tag(): bool;"), expect_build=1)
            check_step("assoc_type_change", api_txt=api_base.replace("type Impl::Output = i32;", "type Impl::Output = bool;"), expect_build=1)

        # ------------------------------------------------------------------
        # S06: Pinned old compiler vs migrated candidate runtime equivalence
        # ------------------------------------------------------------------
        def test_s06_baseline_vs_migrated_runtime_equivalence(self):
            if not BASELINE_EXE.exists():
                self.skipTest(f"baseline compiler not found: {BASELINE_EXE}")

            runtime_legacy = """// Runtime stdout + exit code equivalence fixture
module runtime_legacy;
import std::io;
import std::string::String;

interface Meter {
    fn score(self: &Self): i32;
}
struct Gauge impl Meter {
    base: i32;
}
fn Gauge.make(base: i32): Gauge {
    return Gauge { base: base };
}
fn Gauge.score(self: &Self): i32 {
    return self.base * 2;
}

fn main(): i32 {
    let g = Gauge.make(11);
    var s = String.from("stage-g-");
    s.push_str("equiv-ok");
    discard std::io::println(s.view());
    return g.score() + (s.len() as i32);
}
"""
            cases = [(f.stem, f.read_text(encoding="utf-8")) for f in sorted(FIXTURES_DIR.glob("*.agni"))]
            cases.append(("runtime_legacy", runtime_legacy))

            # Stage baseline binary alongside legacy share/agni/stdlib so ShippedStdRoot()
            # locates a stdlib matching the pre-cutover baseline compiler.
            base_prefix = self.tmp / "s06_baseline_prefix"
            base_bin = base_prefix / "bin" / BASELINE_EXE.name
            base_bin.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(BASELINE_EXE, base_bin)
            baseline_std = base_prefix / "share" / "agni"
            baseline_std.mkdir(parents=True, exist_ok=True)
            git_std = subprocess.run(
                ["git", "-C", str(REPO_ROOT), "archive", "--format=tar", "a918bbe0e", "stdlib"],
                capture_output=True,
            )
            if git_std.returncode == 0 and git_std.stdout:
                import io
                import tarfile
                with tarfile.open(fileobj=io.BytesIO(git_std.stdout), mode="r:") as tf:
                    tf.extractall(baseline_std)
            else:
                shutil.copytree(REPO_ROOT / "stdlib", baseline_std / "stdlib")

            for name, legacy_src in cases:
                with self.subTest(case=name):
                    base_file = self.write_file(f"s06_base_{name}.agni", legacy_src)
                    base_cache = self.tmp / f"s06_bcache_{name}"
                    base_exe = self.tmp / self.exe_name(f"s06_base_{name}")
                    run_cmd(base_bin, "build", base_file, "--cache-root", base_cache, "-o", base_exe, expected=0)
                    base_run = run_cmd(base_exe, cwd=self.tmp, expected=None)

                    proj, files = self.write_project(f"s06_mig_{name}", {"src/main.agni": legacy_src}, language="legacy")
                    run_cmd(
                        AGNI_EXE, "fix", "--migrate=oo-syntax", "--apply",
                        "--manifest-path", proj / "agni.toml", "--offline", "--format", "json", expected=0,
                    )
                    mig_cache = self.tmp / f"s06_mcache_{name}"
                    mig_exe = self.tmp / self.exe_name(f"s06_mig_{name}")
                    run_cmd(
                        AGNI_EXE, "build", files["src/main.agni"], "--language=2026",
                        "--cache-root", mig_cache, "-o", mig_exe, expected=0,
                    )
                    mig_run = run_cmd(mig_exe, cwd=self.tmp, expected=None)

                    self.assertEqual(mig_run.returncode, base_run.returncode, f"{name} exit code mismatch")
                    self.assertEqual(mig_run.stdout, base_run.stdout, f"{name} stdout mismatch")

        # ------------------------------------------------------------------
        # S07: Mode selection, invalid flag, new --language=2026, mixed deps
        # ------------------------------------------------------------------
        def test_s07_language_mode_selection_and_mixed_deps(self):
            # 1. Invalid --language=bogus rejected
            probe = self.write_file("s07_probe.agni", "module s07_probe;\nfn main(): i32 { return 0; }\n")
            bad_mode = run_cmd(AGNI_EXE, "check", probe, "--language=bogus", "--cache-root", self.cache, expected=None)
            self.assertNotEqual(bad_mode.returncode, 0)
            self.assertIn("--language", bad_mode.stderr)

            # 2. Missing mode defaults deterministically to Beta2026
            beta_only = self.write_file(
                "s07_beta_only.agni",
                "module s07_beta_only;\ninterface I { fn m(): i32; }\nstruct S: I { x: i32; }\nfn S.m(): i32 => self.x;\nfn main(): i32 => S { x: 0 }.m();\n",
            )
            run_cmd(AGNI_EXE, "check", beta_only, "--cache-root", self.cache, expected=0)
            run_cmd(AGNI_EXE, "check", beta_only, "--language=legacy", "--cache-root", self.cache, expected=1)
            run_cmd(AGNI_EXE, "check", beta_only, "--language=2026", "--cache-root", self.cache, expected=0)
            self.build_and_run_file(beta_only, cache=self.cache, language=None, expected_rc=0, suffix="_default")

            # 3. Legacy file requires explicit --language=legacy
            legacy_ok = self.write_file(
                "s07_legacy_ok.agni",
                "module s07_legacy_ok;\nstruct S { x: i32; }\nfn S.m(self: &Self): i32 { return self.x; }\nfn main(): i32 { return S { x: 0 }.m(); }\n",
            )
            run_cmd(AGNI_EXE, "check", legacy_ok, "--cache-root", self.cache, expected=1)
            run_cmd(AGNI_EXE, "check", legacy_ok, "--language=legacy", "--cache-root", self.cache, expected=0)

            # 4. agni new --language=2026
            new_proj = self.tmp / "s07_new_pkg"
            run_cmd(AGNI_EXE, "new", new_proj, "--language=2026", "--offline", expected=0)
            toml_text = (new_proj / "agni.toml").read_text(encoding="utf-8")
            self.assertRegex(toml_text, r'language\s*=\s*"2026"')
            self.build_project(new_proj, self.tmp / "s07_new_build", expected=0)

            # 5. Mixed dependency: Beta2026 user importing Beta2026 std::io
            mixed_beta = self.write_file(
                "s07_mixed_beta.agni",
                """module s07_mixed_beta;
import std::io;
import std::string::String;
fn main(): i32 {
    var s = String::from("mixed-beta-ok");
    discard std::io::println(s.view());
    return 0;
}
""",
            )
            _, proc_beta = self.build_and_run_file(mixed_beta, cache=self.cache, language=None, expected_rc=0)
            self.assertIn("mixed-beta-ok", proc_beta.stdout)

            # 6. Mixed dependency: explicit --language=legacy user importing Beta2026 std::io
            mixed_legacy = self.write_file(
                "s07_mixed_legacy.agni",
                """module s07_mixed_legacy;
import std::io;
import std::string::String;
fn main(): i32 {
    var s = String.from("mixed-legacy-ok");
    discard std::io::println(s.view());
    return 0;
}
""",
            )
            _, proc_legacy = self.build_and_run_file(mixed_legacy, cache=self.cache, language="legacy", expected_rc=0)
            self.assertIn("mixed-legacy-ok", proc_legacy.stdout)

        # ------------------------------------------------------------------
        # S08: Migration with inactive @target::os & @build::feature + fmt bootstrap
        # ------------------------------------------------------------------
        def test_s08_migration_inactive_targets_and_formatter_bootstrap(self):
            src = """module main;

struct Platform {
    code: i32;
}

@target::os("windows")
fn Platform.id(self: &Self): i32 {
    return 10;
}

@target::os("linux")
fn Platform.id(self: &Self): i32 {
    return 20;
}

@build::feature("extra")
fn Platform.extra(self: &Self): i32 {
    return self.code + 1;
}

fn Platform.make(code: i32): Platform {
    return Platform { code: code };
}

fn main(): i32 {
    let p = Platform.make(5);
    discard p.id();
    return 0;
}
"""
            proj, files = self.write_project(
                "s08_targets",
                {"src/main.agni": src},
                language=None,
                extra_toml='\n[features]\nextra = []\n',
            )
            target = files["src/main.agni"]

            dry = run_cmd(
                AGNI_EXE, "fix", "--migrate=oo-syntax", "--dry-run",
                "--manifest-path", proj / "agni.toml", "--offline", "--format", "json", expected=0,
            )
            dry_json = json.loads(dry.stdout)
            self.assertTrue(dry_json["dry_run"])

            applied = run_cmd(
                AGNI_EXE, "fix", "--migrate=oo-syntax", "--apply",
                "--manifest-path", proj / "agni.toml", "--offline", "--format", "json", expected=0,
            )
            applied_json = json.loads(applied.stdout)
            self.assertFalse(applied_json["dry_run"])
            self.assertTrue(applied_json["verified_empty_second_diff"])

            migrated = target.read_text(encoding="utf-8")
            # Both target branches and feature branch must remain syntactically intact and migrated
            self.assertIn('@target::os("windows")', migrated)
            self.assertIn('@target::os("linux")', migrated)
            self.assertIn('@build::feature("extra")', migrated)
            self.assertNotIn("self: &Self", migrated, f"inactive target/feature branch retained legacy receiver:\n{migrated}")

            # Idempotent 2nd pass
            second = run_cmd(
                AGNI_EXE, "fix", "--migrate=oo-syntax", "--language=2026",
                "--manifest-path", proj / "agni.toml", "--offline", "--format", "json", expected=0,
            )
            self.assertEqual(json.loads(second.stdout)["applied_fixes"], 0)

            # Formatter bootstrap check: double-format is byte-identical and checks cleanly under 2026
            bootstrapped = self.fmt_stable(migrated, target, language="2026")
            boot_file = self.write_file("s08_bootstrapped.agni", bootstrapped)
            run_cmd(AGNI_EXE, "check", boot_file, "--language=2026", "--cache-root", self.cache, expected=0)

        # ------------------------------------------------------------------
        # S09: Pinned Beta2026 corpus on two fresh clean caches
        # ------------------------------------------------------------------
        def test_s09_pinned_corpus_clean_cache_determinism(self):
            corpus = [
                ("s12_living", LIVING_S12_SRC),
                ("s46_wrappers", WRAPPERS_S46_SRC),
                ("s510_defaults", IN_RANGE_S510_SRC),
            ]
            for name, source in corpus:
                with self.subTest(program=name):
                    src = self.write_file(f"s09_{name}.agni", source)
                    cache_a = self.tmp / f"s09_{name}_cache_a"
                    cache_b = self.tmp / f"s09_{name}_cache_b"
                    build_a, run_a = self.build_and_run_file(src, cache=cache_a, language="2026", expected_rc=0, suffix="_a")
                    build_b, run_b = self.build_and_run_file(src, cache=cache_b, language="2026", expected_rc=0, suffix="_b")
                    self.assertEqual(build_a.returncode, build_b.returncode)
                    self.assertEqual(build_a.stderr, build_b.stderr)
                    self.assertNotIn("warning", build_a.stderr.lower(), f"unexpected warning in {name}:\n{build_a.stderr}")
                    self.assertEqual(run_a.returncode, run_b.returncode)
                    self.assertEqual(run_a.stdout, run_b.stdout)
                    self.assertEqual(run_a.stderr, run_b.stderr)

    return [("OoStageGTests", OoStageGTests)]


def _section_edition_migration() -> list[tuple[str, type[unittest.TestCase]]]:
    """Single-command behavior and rejection of retired project conventions."""
    import json
    import os
    import queue
    import re
    import shutil
    import subprocess
    import sys
    import tempfile
    import threading
    import unittest
    from pathlib import Path

    AGNI_EXE = get_compiler()
    WORK_ROOT = get_work_dir()
    WORK_ROOT.mkdir(parents=True, exist_ok=True)


    def run_cmd(exe, *args, cwd=None, env=None, expected=0):
        merged = {k: v for k, v in os.environ.items() if k not in {"AGNI_BUILD_DIR", "AGNI_CACHE_DIR"}}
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
                f"{exe.name} {' '.join(str(a) for a in args)} exited {proc.returncode} "
                f"(expected {expected}):\nSTDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}"
            )
        return proc


    class AgniMigrationTests(unittest.TestCase):
        def setUp(self):
            self.tmp = Path(tempfile.mkdtemp(prefix="agni-", dir=str(WORK_ROOT)))

        def tearDown(self):
            shutil.rmtree(self.tmp, ignore_errors=True)

        def test_diagnostic_styles_and_explain_follow_the_invoked_driver(self):
            app = self.tmp / "limits"
            run_cmd(AGNI_EXE, "new", app, "--offline")
            source = app / "src/main.agni"
            source.write_text("module main; fn main(){var x=1;let r=&x;x=2;discard r;}")
            env = {"AGNI_COLOR":"never",
                   "AGNI_DIAGNOSTIC_STYLE":"auto", "AGNI_DAEMON":"off"}
            rich = run_cmd(AGNI_EXE, "check", source, "--diagnostic-style=rich", env=env, expected=1)
            self.assertIn(f"`{AGNI_EXE.stem} explain E0202`", rich.stderr)
            self.assertIn("[rule violation]", rich.stderr)
            self.assertEqual(rich.stderr.count("shared loan taken here"), 1)
            self.assertIn("Finish using the borrowed value", rich.stderr)
            self.assertIn("E0202", run_cmd(AGNI_EXE, "explain", "E0202", env=env).stdout)
            default = run_cmd(AGNI_EXE, "check", source, env=env, expected=1)
            short = run_cmd(AGNI_EXE, "check", source, "--diagnostic-style=short",
                            env={**env, "AGNI_DIAGNOSTIC_STYLE":"plain"}, expected=1)
            self.assertEqual(default.stderr, short.stderr)
            self.assertNotIn("[rule violation]", short.stderr)
            self.assertNotIn("help:", short.stderr)
            project = ["--manifest-path", app / "agni.toml", "--offline"]
            for command in ("check", "build"):
                plain = run_cmd(AGNI_EXE, command, *project, "--diagnostic-style=plain",
                                env=env, expected=1)
                self.assertIn("error E0202: [rule violation]", plain.stderr)
                self.assertEqual(plain.stderr.count("shared loan taken here"), 1)
                self.assertIn("help: Finish using the borrowed value", plain.stderr)
                self.assertNotIn("-->", plain.stderr)
                self.assertNotIn("\x1b", plain.stderr)
            report = run_cmd(AGNI_EXE, "check", *project, "--format", "json",
                             "--diagnostic-style=plain", env=env, expected=1)
            nested = json.loads(json.loads(report.stdout)["compiler_report_json"])
            self.assertEqual(nested["schema_version"], "1.1")
            self.assertNotIn("[rule violation]", nested["diagnostics"][0]["message"])
            self.assertEqual(nested["diagnostics"][0]["notes"], [])

        def test_plain_and_rich_proof_limits(self):
            source = self.tmp / "main.agni"
            for body, code, kind, origin, step in [
                ("fn f(c:bool){var x=1;var y=2;var r=&y;if(c){r=&x;}x=3;discard r;}",
                 "E0202", "analysis limit", "shared loan taken here", "End the loan on every incoming path"),
                ("ref struct View{v:&i32;} fn f(){let n=1;let v=View{v:&n};let arr:(&View)[1]=[&v];}",
                 "E0902", "analysis limit", "this initializer", "top-level local"),
                ("async gen fn f():i32{yield 1;return 0;}", "E0901", "unsupported feature", "async generator syntax", "std::iter::Iterator"),
            ]:
                source.write_text("module main; " + body + " fn main(){}")
                for style in ("plain", "rich"):
                    result = run_cmd(AGNI_EXE, "check", source, "--color=never", expected=1,
                                     env={"AGNI_DIAGNOSTIC_STYLE":style, "AGNI_DAEMON":"off"})
                    self.assertIn(code, result.stderr)
                    self.assertIn(f"[{kind}]", result.stderr)
                    self.assertNotIn("[rule violation]", result.stderr)
                    self.assertEqual(result.stderr.count(origin), 1)
                    self.assertIn(step, result.stderr)
                    self.assertEqual("-->" in result.stderr, style == "rich")
            source.write_text("module main; fn main(){let x:i32=true;}")
            unrelated = run_cmd(AGNI_EXE, "check", source, "--diagnostic-style=plain", expected=1)
            self.assertIn("E0102", unrelated.stderr)
            self.assertNotIn("[analysis limit]", unrelated.stderr)

        def test_imported_contract_and_style_isolation(self):
            folder = self.tmp / "p06"
            shutil.copytree(_AGNI_TESTS_DIR / "fixtures/diagnostics_a7/p06_receiver", folder)
            args = ["check", folder / "main.agni", "--module-root", folder,
                    "--cache-root", self.tmp / "cache", "--color=never"]
            env = {"AGNI_DAEMON_ID": self.tmp.name, "AGNI_DAEMON":"1", "AGNI_DIAGNOSTIC_STYLE":"auto"}
            try:
                for style in ("plain", "rich", "short", "plain"):
                    cmd = [*args, "--diagnostic-style=" + style]
                    text = run_cmd(AGNI_EXE, *cmd, env=env, expected=1).stderr
                    direct = run_cmd(AGNI_EXE, *cmd, env={**env, "AGNI_DAEMON":"off"}, expected=1)
                    self.assertEqual(text, direct.stderr)
                    self.assertEqual(text.count("shared loan taken here"), 1)
                    self.assertEqual("Finish using" in text, style != "short")
                    self.assertIn("array_list.agni:", text)
                    self.assertEqual("-->" in text, style == "rich")
                status = run_cmd(AGNI_EXE, "--daemon-status", "--format", "json", env=env)
                self.assertGreaterEqual(json.loads(status.stdout)["requests_served"], 4)
            finally:
                run_cmd(AGNI_EXE, "--daemon-stop", env=env, expected=None)

        def test_explain_examples_are_checked_as_printed(self):
            source = self.tmp / "main.agni"
            env = {"AGNI_DAEMON":"off"}
            for args, status in [((), 2), (("E9999",), 1), (("E0202", "--color=bad"), 2)]:
                proc = run_cmd(AGNI_EXE, "explain", *args, env=env, expected=status)
                self.assertIn(AGNI_EXE.stem + " explain", proc.stderr)
            for code, rule, context in [
                ("E0202", "borrow.exclusive-while-shared", "fn f(){var x=1;"),
                ("E0901", "async.async-generator", "import std::task; async fn work():i32{return 1;} async fn f(){"),
                ("E0902", "borrow.nested-binding", "ref struct View{v:&i32;} fn f(){let n=1;let v=View{v:&n};"),
            ]:
                out = run_cmd(AGNI_EXE, "explain", code, "--color=never", env=env).stdout
                rejected, accepted = out.split("rejects `",1)[1].split("` and accepts `",1)
                for statement, status in [(rejected, 1), (accepted.split("`",1)[0], 0)]:
                    source.write_text("module main; " + context + statement + "} fn main(){}")
                    run = run_cmd(AGNI_EXE, "check", source, "--format", "json",
                                  "--diagnostics-version", "1.2", env=env, expected=status)
                    diagnostics = json.loads(run.stdout)["diagnostics"]
                    self.assertEqual([(d["code"], d["rule"]) for d in diagnostics],
                                     [(code, rule)] if status else [])

        def test_agni_new_build_run_test_clean_uses_agni_layout_and_agni_extension(self):
            app = self.tmp / "hello"
            run_cmd(AGNI_EXE, "new", app, "--offline")
            self.assertTrue((app / "agni.toml").is_file())
            self.assertFalse((app / "crux.toml").exists())
            self.assertTrue((app / "agni.lock").is_file())
            self.assertTrue((app / "src" / "main.agni").is_file())
            self.assertEqual((app / ".gitignore").read_text(), "/.agni/\n")

            (app / "src" / "main.agni").write_text(
                "module main;\n\nfn main(): i32 { return 7; }\n"
                'test "agni unit" { assert(2 + 2 == 4); }\n',
                encoding="utf-8",
            )
            build_proc = run_cmd(AGNI_EXE, "build", "--manifest-path", app / "agni.toml", "--offline", "--format", "json")
            report = json.loads(build_proc.stdout)
            self.assertEqual(report["status"], "success")
            exe_name = "hello" + (".exe" if os.name == "nt" else "")
            self.assertTrue((app / ".agni" / "build" / "dev" / exe_name).is_file())
            self.assertTrue((app / ".agni" / "compiler").exists())
            self.assertFalse((app / ".crux").exists())

            test_proc = run_cmd(AGNI_EXE, "test", "--manifest-path", app / "agni.toml", "--offline", "--format", "json")
            test_report = json.loads(test_proc.stdout)
            self.assertEqual(test_report["test_summary"], {"passed": 1, "failed": 0, "skipped": 0, "filtered": 0})

            run_cmd(AGNI_EXE, "clean", "--manifest-path", app / "agni.toml")
            self.assertFalse((app / ".agni").exists())

        def test_retired_manifest_never_builds_or_migrates(self):
            app = self.tmp / "old"
            app.mkdir()
            manifest = app / "crux.toml"
            source = app / "main.cx"
            manifest.write_text('[package]\nname="old"\nversion="1.0.0"\nentry="main.cx"\n')
            source.write_text("module main; fn main() {}")
            before = {p: p.read_bytes() for p in app.iterdir()}
            for arguments in [("check", "--offline"), ("check", "--manifest-path", manifest, "--offline"),
                              ("migrate", "--apply")]:
                result = run_cmd(AGNI_EXE, *arguments, cwd=app, expected=None)
                self.assertNotEqual(result.returncode, 0, arguments)
                self.assertTrue(result.stderr.strip(), arguments)
                self.assertEqual(before, {p: p.read_bytes() for p in app.iterdir()})

        def test_retired_build_and_compiler_variables_are_ignored(self):
            app = self.tmp / "example"
            old = self.tmp / "old"
            new = self.tmp / "new"
            run_cmd(AGNI_EXE, "new", app, "--offline")
            env = {"CRUX_BUILD_DIR": str(old), "AGNI_COMPILER": "missing", "CRUX_COMPILER": "missing",
                   "AGNI_DAEMON": "off"}
            run_cmd(AGNI_EXE, "build", "--offline", cwd=app, env=env)
            self.assertTrue((app / ".agni/build/dev").is_dir())
            self.assertFalse(old.exists())
            run_cmd(AGNI_EXE, "build", "--offline", cwd=app, env={**env, "AGNI_BUILD_DIR":str(new)})
            self.assertTrue((new / "dev").is_dir())
            self.assertFalse(old.exists())

        def assert_no_unexplained_crux(self, text, *, label="", allow=()):
            cleaned = text
            for pattern in allow:
                cleaned = re.sub(pattern, "", cleaned)
            matches = re.findall(r"\b[a-z0-9_]*crux[a-z0-9_]*\b", cleaned, flags=re.IGNORECASE)
            self.assertEqual(matches, [], f"Unexplained Crux spelling in {label}: {matches}\nTEXT:\n{text}")

        def test_canonical_cli_and_compiler_user_visible_output_has_no_crux(self):
            env = {"AGNI_DAEMON": "off", "AGNI_COLOR": "never", "AGNI_DIAGNOSTIC_STYLE": "plain"}
            help_out = run_cmd(AGNI_EXE, "--help", env=env)
            self.assertEqual(help_out.stderr, "")
            self.assert_no_unexplained_crux(help_out.stdout, label=f"agni --help")
            ver_out = run_cmd(AGNI_EXE, "--version", env=env)
            self.assertEqual(ver_out.stderr, "")
            self.assertTrue(ver_out.stdout.startswith("agni "), ver_out.stdout)
            self.assert_no_unexplained_crux(ver_out.stdout, label=f"agni --version")
            caps_out = run_cmd(AGNI_EXE, "capabilities", "--format", "json", env=env)
            caps = json.loads(caps_out.stdout)
            self.assertEqual(caps["component"], "agni")
            self.assertIn("fmt", caps["commands"])
            self.assert_no_unexplained_crux(caps_out.stdout, label=f"agni capabilities")

            fmt_help = run_cmd(AGNI_EXE, "fmt", "--help", env=env)
            self.assertIn("agni fmt [FILE|DIR|@LIST]...", fmt_help.stdout)
            self.assert_no_unexplained_crux(fmt_help.stdout, label="agni fmt --help")

            sym_usage = run_cmd(AGNI_EXE, "symbolize", env=env, expected=2)
            self.assertIn("usage: agni symbolize", sym_usage.stderr)
            self.assert_no_unexplained_crux(sym_usage.stderr, label="agni symbolize usage")

            bindc_help = run_cmd(AGNI_EXE, "bind-c", "--help", env=env)
            self.assertIn("usage: agni bind-c", bindc_help.stdout)
            self.assert_no_unexplained_crux(bindc_help.stdout, label="agni bind-c --help")

            # Compiler CLI errors, verbose output, and language diagnostics
            missing_in = run_cmd(AGNI_EXE, "check", cwd=self.tmp, env=env, expected=1)
            self.assertIn("no agni.toml", missing_in.stderr)
            self.assert_no_unexplained_crux(missing_in.stderr, label="agni missing input")

            bad_opt = run_cmd(AGNI_EXE, "check", "entry.agni", "--out", "x.json", env=env, expected=1)
            self.assertIn("agni doc FILE", bad_opt.stderr)
            self.assert_no_unexplained_crux(bad_opt.stderr, label="agni --out")

            app = self.tmp / "canon_app"
            run_cmd(AGNI_EXE, "new", app, "--offline", env=env)
            (app / "src" / "main.agni").write_text("module main;\nfn main(): i32 { return 0; }\n", encoding="utf-8")
            built = run_cmd(AGNI_EXE, "build", "--manifest-path", app / "agni.toml", "--offline", "-v", env=env)
            self.assertIn("[agni] target=", built.stderr)
            self.assertIn("[agni] running:", built.stderr)
            self.assertIn("[agni] link:", built.stderr)
            self.assert_no_unexplained_crux(built.stdout + built.stderr, label="agni build -v",
                                            allow=[r"\b" + re.escape(str(self.tmp)).replace("\\\\", r"[/\\]") + r"\S*"])
            noop = run_cmd(AGNI_EXE, "build", "--manifest-path", app / "agni.toml", "--offline", "-v", env=env)
            self.assertIn("[agni] cache hit (no-op):", noop.stderr)

            json_check = run_cmd(AGNI_EXE, "check", "--manifest-path", app / "agni.toml", "--offline", "--format", "json", env=env)
            rep = json.loads(json_check.stdout)
            self.assertEqual(rep["component"], "agni")
            self.assert_no_unexplained_crux(json_check.stdout, label="agni check json")

            bad_fuzz = run_cmd(AGNI_EXE, "build", "--manifest-path", app / "agni.toml", "--sanitize=fuzzer", expected=1, env=env)
            self.assertIn("`agni fuzz MODULE::FN`", bad_fuzz.stderr)
            self.assert_no_unexplained_crux(bad_fuzz.stderr, label="agni bad fuzz")

            # Diagnostic messages from parser, checker, source, layout
            bad_src = self.tmp / "diag.agni"
            for text in [
                "module m; fn f(): i32 { 1 } fn main() {}",
                "module m; fn f(v: &Vec<i32>) {} fn main() {}",
                "module m; fn f(x: &'a i32): i32 { return *x; } fn main() {}",
                'module m; @layout::gpu("scalar") c struct G { b: bool; } fn main() {}',
            ]:
                bad_src.write_text(text, encoding="utf-8")
                diag = run_cmd(AGNI_EXE, "check", bad_src, "--diagnostic-style=plain", env=env, expected=1)
                self.assertIn("Agni", diag.stderr)
                self.assert_no_unexplained_crux(diag.stderr, label="diagnostic: " + text)

            # Diagnostics JSON schemas use urn:agni:diagnostics:*
            root = _AGNI_REPO_ROOT
            for schema_name, expected_id in [
                ("diagnostics.schema.json", "urn:agni:diagnostics:1.0"),
                ("diagnostics-1.2.schema.json", "urn:agni:diagnostics:1.2"),
            ]:
                schema_text = (root / "docs" / schema_name).read_text(encoding="utf-8")
                schema_obj = json.loads(schema_text)
                self.assertEqual(schema_obj["$id"], expected_id)
                self.assertTrue(schema_obj["title"].startswith("Agni"), schema_obj["title"])
                self.assert_no_unexplained_crux(schema_obj["$id"] + " " + schema_obj["title"], label=schema_name)

        def test_standalone_cache_dir_and_env_aliases(self):
            standalone = self.tmp / "standalone"
            standalone.mkdir()
            src = standalone / "hello.agni"
            src.write_text("module hello;\nfn main(): i32 { return 5; }\n", encoding="utf-8")
            env = {"AGNI_DAEMON": "off", "AGNI_STD_CACHE": "off"}

            # Canonical agni uses .agni/compiler, .agni/build, and .hello*.agni-lock
            run_cmd(AGNI_EXE, "build", src, env=env, cwd=standalone)
            exe_name = "hello" + (".exe" if os.name == "nt" else "")
            self.assertTrue((standalone / ".agni" / "build" / exe_name).is_file())
            self.assertTrue(list((standalone / ".agni" / "compiler" / "cache").glob("*/metadata.json")))
            self.assertTrue((standalone / ".agni" / "build" / f".{exe_name}.agni-lock").is_file())
            self.assertFalse((standalone / ".crux").exists())

            # The formatter ignores the retired configuration file in both output modes.
            fmt_dir = self.tmp / "fmt_cfg"
            fmt_dir.mkdir()
            fmt_src = fmt_dir / "a.agni"
            unformatted = "module a;\nfn main() {\nlet x = 1;\n}\n"
            fmt_src.write_text(unformatted, encoding="utf-8")
            (fmt_dir / "crux-fmt.toml").write_text("indent_width = 2\n", encoding="utf-8")
            r_legacy = json.loads(run_cmd(AGNI_EXE, "fmt", fmt_src, "--check", "--format", "json", env=env, expected=1).stdout)
            self.assertEqual(r_legacy["component"], "agni")
            self.assertFalse(r_legacy["files"][0].get("config"))
            run_cmd(AGNI_EXE, "fmt", fmt_src, env=env)
            self.assertIn("\n    let x = 1;\n", fmt_src.read_text(encoding="utf-8"))

            (fmt_dir / "agni-fmt.toml").write_text("indent_width = 2\n", encoding="utf-8")
            r_canon = json.loads(run_cmd(AGNI_EXE, "fmt", fmt_src, "--check", "--format", "json", env=env, expected=1).stdout)
            self.assertEqual(Path(r_canon["files"][0]["config"]).name, "agni-fmt.toml")
            fmt_src.write_text(unformatted, encoding="utf-8")
            run_cmd(AGNI_EXE, "fmt", fmt_src, env=env)
            self.assertIn("\n  let x = 1;\n", fmt_src.read_text(encoding="utf-8"))

            # Check the public identity in generated headers.
            hdr_src = standalone / "export_lib.agni"
            hdr_src.write_text("module export_lib;\nexport C fn add_one(x: i32): i32 { return x + 1; }\n", encoding="utf-8")
            hdr_canon = standalone / "export_canon.h"
            run_cmd(AGNI_EXE, "build", hdr_src, "--lib", "static", "--emit-header", hdr_canon,
                    "-o", standalone / ("export_canon" + (".lib" if os.name == "nt" else ".a")), env=env)
            hdr_canon_text = hdr_canon.read_text(encoding="utf-8")
            self.assertTrue(hdr_canon_text.startswith("// Generated by agni --emit-header; do not edit.\n"), hdr_canon_text)
            self.assertIn("(agni --emit-header).", hdr_canon_text)
            # AGNI_CACHE_DIR precedence over CRUX_CACHE_DIR
            app = self.tmp / "cache_env_app"
            run_cmd(AGNI_EXE, "new", app, "--offline", env=env)
            crux_cache = self.tmp / "cache-crux"
            crux_ignored = self.tmp / "cache-crux-ignored"
            agni_cache = self.tmp / "cache-agni"
            run_cmd(AGNI_EXE, "build", "--manifest-path", app / "agni.toml", "--offline",
                    env={**env, "CRUX_CACHE_DIR": str(crux_cache)})
            self.assertFalse(crux_cache.exists())
            run_cmd(AGNI_EXE, "build", "--manifest-path", app / "agni.toml", "--offline",
                    env={**env, "CRUX_CACHE_DIR": str(crux_ignored), "AGNI_CACHE_DIR": str(agni_cache)})
            self.assertTrue((agni_cache / "cache").is_dir())
            self.assertFalse(crux_ignored.exists())

            vi_err = run_cmd(AGNI_EXE, "build", src, "-o", standalone / "vi.exe",
                             env={**env, "AGNI_VERIFY_INCREMENTAL": "1", "AGNI_NO_INCREMENTAL": "1"},
                             expected=1)
            self.assertIn("agni: error: --verify-incremental with AGNI_NO_INCREMENTAL", vi_err.stderr)
            self.assert_no_unexplained_crux(vi_err.stderr, label="AGNI_VERIFY_INCREMENTAL error")

            # AGNI_GIT missing path and AGNI_HOME
            git_app = self.tmp / "git_env_app"
            run_cmd(AGNI_EXE, "new", git_app, "--offline", env=env)
            (git_app / "agni.toml").write_text(
                (git_app / "agni.toml").read_text(encoding="utf-8") +
                '\n[dependencies]\ndep = { git = "https://example.invalid/repo.git", rev = "' + ("a" * 40) + '" }\n',
                encoding="utf-8",
            )
            missing_git_home = self.tmp / "git-home"
            bad_git = run_cmd(
                AGNI_EXE, "fetch", "--manifest-path", git_app / "agni.toml",
                env={**env, "PATH": "", "AGNI_GIT": "relative/git", "AGNI_HOME": str(missing_git_home)},
                expected=1,
            )
            self.assertIn("AGNI_GIT", bad_git.stderr)
            self.assert_no_unexplained_crux(bad_git.stderr, label="AGNI_GIT error")

        def test_daemon_and_lsp_canonical(self):
            # Daemon CLI under agni
            daemon_env = {"AGNI_DAEMON_ID": f"{self.tmp.name}-canon", "AGNI_DAEMON": "1"}
            try:
                bad_opt = run_cmd(AGNI_EXE, "daemon", "start", "--idle-timeout=bad", env=daemon_env, expected=1)
                self.assertIn("agni: error:", bad_opt.stderr)
                self.assert_no_unexplained_crux(bad_opt.stderr, label="agni daemon bad option")
                started = run_cmd(AGNI_EXE, "daemon", "start", env=daemon_env)
                self.assert_no_unexplained_crux(started.stdout + started.stderr, label="agni daemon start")
                status = run_cmd(AGNI_EXE, "daemon", "status", "--format", "json", env=daemon_env)
                status_obj = json.loads(status.stdout)
                self.assertEqual(status_obj["status"], "running")
                self.assert_no_unexplained_crux(status.stdout, label="agni daemon status json")
            finally:
                run_cmd(AGNI_EXE, "daemon", "stop", env=daemon_env, expected=None)

            # LSP under agni: serverInfo, agni/stats, agni/dumpAnalysis, agni.* settings
            ws = self.tmp / "lsp_ws"
            ws.mkdir()
            main_agni = ws / "main.agni"
            main_agni.write_text("module main;\nfn main(): i32 { return 0; }\n", encoding="utf-8")

            def run_lsp(tool, init_options, stats_method, dump_method, target_settings):
                proc = subprocess.Popen(
                    [str(tool), "lsp", "--stdio"],
                    stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, cwd=ws,
                )
                inbox = queue.Queue()
                def reader():
                    try:
                        while True:
                            length = None
                            while True:
                                line = proc.stdout.readline()
                                if not line:
                                    inbox.put(None); return
                                if line == b"\r\n":
                                    break
                                k, _, v = line.decode().partition(":")
                                if k.lower() == "content-length":
                                    length = int(v)
                            inbox.put(json.loads(proc.stdout.read(length)))
                    except Exception:
                        inbox.put(None)
                threading.Thread(target=reader, daemon=True).start()

                def send(obj):
                    body = json.dumps(obj).encode()
                    proc.stdin.write(f"Content-Length: {len(body)}\r\n\r\n".encode() + body)
                    proc.stdin.flush()

                def wait_for(pred):
                    seen = []
                    while True:
                        msg = inbox.get(timeout=30)
                        self.assertIsNotNone(msg, "LSP closed unexpectedly")
                        if pred(msg):
                            for item in seen:
                                inbox.put(item)
                            return msg
                        seen.append(msg)

                try:
                    send({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {
                        "processId": None, "rootUri": None, "capabilities": {},
                        "initializationOptions": init_options,
                    }})
                    init_resp = wait_for(lambda m: m.get("id") == 1)
                    send({"jsonrpc": "2.0", "method": "initialized", "params": {}})
                    send({"jsonrpc": "2.0", "method": "textDocument/didOpen", "params": {
                        "textDocument": {"uri": main_agni.as_uri(), "languageId": "agni", "version": 1,
                                         "text": "module main;\nfn main(): i32 { let x: i32 = true; return 0; }\n"}
                    }})
                    diags = wait_for(lambda m: m.get("method") == "textDocument/publishDiagnostics")
                    send({"jsonrpc": "2.0", "id": 2, "method": stats_method, "params": {}})
                    stats_resp = wait_for(lambda m: m.get("id") == 2)
                    send({"jsonrpc": "2.0", "id": 3, "method": dump_method,
                          "params": {"textDocument": {"uri": main_agni.as_uri()}, "full": True}})
                    dump_resp = wait_for(lambda m: m.get("id") == 3)
                    send({"jsonrpc": "2.0", "method": "workspace/didChangeConfiguration",
                          "params": {"settings": target_settings}})
                    bad_target = wait_for(lambda m: m.get("method") == "window/showMessage")
                    send({"jsonrpc": "2.0", "id": 4, "method": "shutdown", "params": None})
                    wait_for(lambda m: m.get("id") == 4)
                    send({"jsonrpc": "2.0", "method": "exit", "params": None})
                    proc.wait(timeout=15)
                    stderr_text = proc.stderr.read().decode(errors="replace")
                    return init_resp["result"], diags["params"], stats_resp, dump_resp, bad_target["params"], stderr_text
                finally:
                    if proc.poll() is None:
                        proc.kill()
                        proc.wait()
                    for stream in (proc.stdin, proc.stdout, proc.stderr):
                        if stream is not None:
                            stream.close()

            init_c, diags_c, stats_c, dump_c, msg_c, err_c = run_lsp(
                AGNI_EXE, {"agni": {"testing": True}}, "agni/stats", "agni/dumpAnalysis",
                {"agni.target": "bogus-target"},
            )
            self.assertEqual(init_c["serverInfo"]["name"], "agni-lsp")
            self.assertEqual(diags_c["diagnostics"][0]["source"], "agni")
            self.assertIn("result", stats_c)
            self.assertIn("result", dump_c)
            self.assertIn("unknown Agni target profile 'bogus-target'", msg_c["message"])
            self.assert_no_unexplained_crux(json.dumps([init_c, diags_c, stats_c, msg_c]) + err_c, label="agni lsp")

            # Bad LSP option error
            bad_lsp = run_cmd(AGNI_EXE, "lsp", "--bogus", expected=1)
            self.assertIn("agni lsp: unsupported option", bad_lsp.stderr)
            self.assert_no_unexplained_crux(bad_lsp.stderr, label="agni lsp --bogus")

    return [("AgniMigrationTests", AgniMigrationTests)]


def _section_migrate_fixit() -> list[tuple[str, type[unittest.TestCase]]]:
    """Tests for L11.2 (`agni fix --migrate <id|all>`) fix-it migration engine."""

    import hashlib
    import json
    import os
    from pathlib import Path
    import re
    import subprocess
    import sys
    import tempfile
    import unittest

    TESTS = _AGNI_TESTS_DIR
    sys.path.insert(0, str(TESTS))  # CTest runs with isolated Python (-I).
    from schema_check import validate

    ROOT = TESTS.parent
    SCHEMA_1_2 = json.loads((ROOT / "docs/diagnostics-1.2.schema.json").read_text(encoding="utf-8"))

    AGNI_EXE = get_compiler()
    WORK_ROOT = get_work_dir()


    def sha256_hex(data: bytes) -> str:
        return hashlib.sha256(data).hexdigest()


    def run_cmd(exe, *args, cwd=None, env=None, expected=0):
        merged_env = dict(os.environ)
        merged_env.setdefault("AGNI_DAEMON", "off")
        merged_env.setdefault("AGNI_COLOR", "never")
        if env:
            merged_env.update(env)
        proc = subprocess.run(
            [str(exe), *(str(a) for a in args)],
            cwd=str(cwd) if cwd else None,
            env=merged_env,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=120,
        )
        if expected is not None:
            if proc.returncode != expected:
                raise AssertionError(
                    f"{exe.name} {' '.join(str(a) for a in args)} exited {proc.returncode} (expected {expected})\n"
                    f"STDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}"
                )
        return proc


    def slug_heading(heading: str) -> str:
        s = heading.strip().lower()
        s = re.sub(r"[^a-z0-9\- ]+", "", s)
        return s.replace(" ", "-")


    def migration_doc_anchors() -> set[str]:
        text = (ROOT / "docs/migration/language.md").read_text(encoding="utf-8")
        anchors = set()
        for line in text.splitlines():
            m = re.match(r"^#{1,6}\s+(.+?)\s*$", line)
            if m:
                anchors.add(slug_heading(m.group(1)))
        return anchors


    def envelope_1_2(status="error", diagnostics=()):
        return {
            "schema_version": "1.2",
            "language_version": "0.1",
            "compiler_version": "0.4.1-prototype",
            "command": "check",
            "status": status,
            "target": "windows-x64",
            "checks": {"syntax": "passed", "types": "failed", "ownership": "not_run"},
            "diagnostics": list(diagnostics),
        }


    def make_span(file_path: Path, text: bytes, needle: bytes):
        start = text.index(needle)
        end = start + len(needle)
        prefix = text[:start]
        line = 1 + prefix.count(b"\n")
        col = 1 + len(prefix.rsplit(b"\n", 1)[-1])
        end_prefix = text[:end]
        end_line = 1 + end_prefix.count(b"\n")
        end_col = 1 + len(end_prefix.rsplit(b"\n", 1)[-1])
        return {
            "file": str(file_path),
            "start_byte": start,
            "end_byte": end,
            "start_line": line,
            "start_column": col,
            "end_line": end_line,
            "end_column": end_col,
        }


    class MigrateFixitTests(unittest.TestCase):
        def setUp(self):
            if WORK_ROOT is not None:
                WORK_ROOT.mkdir(parents=True, exist_ok=True)
            self._tmp = tempfile.TemporaryDirectory(
                prefix="migrate-fixit-", dir=str(WORK_ROOT) if WORK_ROOT else None
            )
            self.addCleanup(self._tmp.cleanup)
            self.tmp = Path(self._tmp.name)

        def new_app(self, name="app"):
            app = self.tmp / name
            run_cmd(AGNI_EXE, "new", app, "--offline")
            return app

        def test_cli_validation_and_regular_fix_backward_compat(self):
            app = self.new_app("cli_val")
            manifest = app / "agni.toml"

            bad_id = run_cmd(AGNI_EXE, "fix", "--migrate", "L999", "--manifest-path", manifest, "--offline", expected=1)
            self.assertIn("PKG0001", bad_id.stderr)
            self.assertIn("L7.12", bad_id.stderr)
            self.assertIn("all", bad_id.stderr)

            both_flags = run_cmd(
                AGNI_EXE, "fix", "--migrate", "all", "--dry-run", "--apply", "--manifest-path", manifest, "--offline", expected=1
            )
            self.assertIn("PKG0001", both_flags.stderr)

            wrong_cmd = run_cmd(AGNI_EXE, "check", "--migrate", "all", "--manifest-path", manifest, "--offline", expected=1)
            self.assertIn("PKG0001", wrong_cmd.stderr)

            orphan_diag = run_cmd(
                AGNI_EXE, "fix", "--diagnostics-json", self.tmp / "none.json", "--manifest-path", manifest, "--offline", expected=1
            )
            self.assertIn("PKG0001", orphan_diag.stderr)

            # Without --migrate, regular `agni fix` keeps PKG0010 error bailout on compile errors.
            main_cx = app / "src" / "main.agni"
            original = b"module main;\nstruct Box { x: i32; }\nfn take(b: own Box) {}\nfn main() { let b = new Box { x: 1 }; take(b); }\n"
            main_cx.write_bytes(original)
            plain_fix = run_cmd(AGNI_EXE, "fix", "--manifest-path", manifest, "--offline", "--format", "json", expected=1)
            self.assertIn("PKG0010", plain_fix.stdout)
            self.assertEqual(main_cx.read_bytes(), original)

        def test_dry_run_default_apply_parity_and_idempotence(self):
            app = self.new_app("dry_apply")
            manifest = app / "agni.toml"
            helper_cx = app / "src" / "helper.agni"
            extra_cx = app / "src" / "extra.agni"
            main_cx = app / "src" / "main.agni"

            helper_cx.write_text("module helper;\npub fn id(x: i32): i32 { return x; }\n", encoding="utf-8")
            extra_text = "module extra;\nimport helper;\npub fn zero(): i32 { return 0; }\n"
            extra_cx.write_text(extra_text, encoding="utf-8")
            main_text = "module main;\nimport helper;\nimport extra;\nfn main(): i32 { return extra::zero(); }\n"
            main_cx.write_text(main_text, encoding="utf-8")

            before_main = main_cx.read_bytes()
            before_extra = extra_cx.read_bytes()
            before_helper = helper_cx.read_bytes()

            # Default dry-run prints unified diff and leaves all files unmodified.
            preview = run_cmd(AGNI_EXE, "fix", "--migrate", "all", "--manifest-path", manifest, "--offline")
            self.assertIn("--- a/src/main.agni", preview.stdout)
            self.assertIn("+++ b/src/main.agni", preview.stdout)
            self.assertIn("-import helper;", preview.stdout)
            self.assertIn("--- a/src/extra.agni", preview.stdout)
            self.assertEqual(main_cx.read_bytes(), before_main)
            self.assertEqual(extra_cx.read_bytes(), before_extra)
            self.assertEqual(helper_cx.read_bytes(), before_helper)

            preview_json = json.loads(
                run_cmd(AGNI_EXE, "fix", "--migrate", "all", "--manifest-path", manifest, "--offline", "--format", "json").stdout
            )
            self.assertTrue(preview_json["dry_run"])
            self.assertEqual(preview_json["migrate_id"], "all")
            self.assertEqual(preview_json["applied_files"], 2)
            self.assertEqual(preview_json["applied_fixes"], 2)
            self.assertEqual(preview_json["diff"], preview.stdout)
            self.assertEqual(main_cx.read_bytes(), before_main)
            self.assertEqual(extra_cx.read_bytes(), before_extra)

            # Apply with --apply, verify exact expected buffers and post-apply empty second diff.
            applied = json.loads(
                run_cmd(AGNI_EXE, "fix", "--migrate", "all", "--apply", "--manifest-path", manifest, "--offline", "--format", "json").stdout
            )
            self.assertFalse(applied["dry_run"])
            self.assertTrue(applied["verified_empty_second_diff"])
            self.assertEqual(applied["applied_files"], 2)
            self.assertEqual(applied["diff"], preview.stdout)
            self.assertEqual(main_cx.read_text(encoding="utf-8"), "module main;\nimport extra;\nfn main(): i32 { return extra::zero(); }\n")
            self.assertEqual(extra_cx.read_text(encoding="utf-8"), "module extra;\npub fn zero(): i32 { return 0; }\n")

            # Second dry-run must produce an empty diff and zero edits.
            second = json.loads(
                run_cmd(AGNI_EXE, "fix", "--migrate", "all", "--manifest-path", manifest, "--offline", "--format", "json").stdout
            )
            self.assertEqual(second["diff"], "")
            self.assertEqual(second["applied_files"], 0)
            self.assertEqual(second["applied_fixes"], 0)

        def test_stale_and_overlapping_rejection_zero_partial_writes(self):
            app = self.new_app("reject_atomic")
            manifest = app / "agni.toml"
            main_cx = app / "src" / "main.agni"
            sibling_cx = app / "src" / "sibling.agni"

            main_bytes = b"module main;\npub(std) fn alpha(): i32 { return 1; }\ninline fn beta(): i32 { return 2; }\nfn main() {}\n"
            sibling_bytes = b"module sibling;\npub(std) fn helper(): i32 { return 3; }\n"
            main_cx.write_bytes(main_bytes)
            sibling_cx.write_bytes(sibling_bytes)

            # 1. Stale SHA-256 on one file aborts all-or-nothing without touching valid sibling file.
            main_span = make_span(main_cx, main_bytes, b"pub(std)")
            sib_span = make_span(sibling_cx, sibling_bytes, b"pub(std)")
            stale_env = envelope_1_2(
                "error",
                [
                    {
                        "code": "E0003",
                        "severity": "error",
                        "message": "visibility `pub(std)` replaced by `pub(pkg)`",
                        "primary_span": main_span,
                        "related": [],
                        "notes": [],
                        "migration_id": "L7.12",
                        "fixes": [
                            {
                                "title": "replace `pub(std)` with `pub(pkg)`",
                                "applicability": "machine_applicable",
                                "edits": [
                                    {
                                        "file": str(main_cx),
                                        "original_sha256": sha256_hex(main_bytes),
                                        "start_byte": main_span["start_byte"],
                                        "end_byte": main_span["end_byte"],
                                        "replacement": "pub(pkg)",
                                    }
                                ],
                            }
                        ],
                    },
                    {
                        "code": "E0003",
                        "severity": "error",
                        "message": "visibility `pub(std)` replaced by `pub(pkg)`",
                        "primary_span": sib_span,
                        "related": [],
                        "notes": [],
                        "migration_id": "L7.12",
                        "fixes": [
                            {
                                "title": "replace `pub(std)` with `pub(pkg)`",
                                "applicability": "machine_applicable",
                                "edits": [
                                    {
                                        "file": str(sibling_cx),
                                        "original_sha256": sha256_hex(sibling_bytes),
                                        "start_byte": sib_span["start_byte"],
                                        "end_byte": sib_span["end_byte"],
                                        "replacement": "pub(pkg)",
                                    }
                                ],
                            }
                        ],
                    },
                ],
            )
            validate(stale_env, SCHEMA_1_2)
            stale_json = self.tmp / "stale.json"
            stale_json.write_text(json.dumps(stale_env), encoding="utf-8")

            # Mutate sibling.agni after diagnostics capture -> stale mismatch on sibling.agni must abort ALL edits.
            mutated_sibling = sibling_bytes + b"// touched\n"
            sibling_cx.write_bytes(mutated_sibling)
            stale_proc = run_cmd(
                AGNI_EXE, "fix", "--migrate", "L7.12", "--apply", "--diagnostics-json", stale_json,
                "--manifest-path", manifest, "--offline", "--format", "json", expected=1,
            )
            self.assertIn("PKG0011", stale_proc.stdout)
            self.assertIn("stale", stale_proc.stdout.lower())
            self.assertEqual(main_cx.read_bytes(), main_bytes)
            self.assertEqual(sibling_cx.read_bytes(), mutated_sibling)

            # Reset sibling.agni cleanly before overlap tests.
            sibling_cx.write_bytes(sibling_bytes)

            # 2. Overlapping edits across two fixes AND valid edit on sibling -> conflict diagnostic + zero writes.
            overlap_a = make_span(main_cx, main_bytes, b"pub(std) fn alpha")
            overlap_b = make_span(main_cx, main_bytes, b"std) fn")
            overlap_two_fixes = envelope_1_2(
                "error",
                [
                    {
                        "code": "E0003",
                        "severity": "error",
                        "message": "first fix",
                        "primary_span": overlap_a,
                        "related": [],
                        "notes": [],
                        "kind": "proven",
                        "rule": "visibility.pub-std",
                        "attempted": {"operation": "parse"},
                        "origin": [],
                        "migration_id": "L7.12",
                        "fixes": [
                            {
                                "title": "edit A",
                                "applicability": "machine_applicable",
                                "edits": [
                                    {
                                        "file": str(main_cx),
                                        "original_sha256": sha256_hex(main_bytes),
                                        "start_byte": overlap_a["start_byte"],
                                        "end_byte": overlap_a["end_byte"],
                                        "replacement": "pub(pkg) fn alpha",
                                    }
                                ],
                            }
                        ],
                    },
                    {
                        "code": "E0003",
                        "severity": "error",
                        "message": "second overlapping fix",
                        "primary_span": overlap_b,
                        "related": [],
                        "notes": [],
                        "kind": "proven",
                        "rule": "visibility.public-keyword",
                        "attempted": {"operation": "parse"},
                        "origin": [],
                        "migration_id": "L7.12",
                        "fixes": [
                            {
                                "title": "edit B",
                                "applicability": "machine_applicable",
                                "edits": [
                                    {
                                        "file": str(main_cx),
                                        "original_sha256": sha256_hex(main_bytes),
                                        "start_byte": overlap_b["start_byte"],
                                        "end_byte": overlap_b["end_byte"],
                                        "replacement": "pkg) fn",
                                    }
                                ],
                            }
                        ],
                    },
                    stale_env["diagnostics"][1],
                ],
            )
            validate(overlap_two_fixes, SCHEMA_1_2)
            overlap_json = self.tmp / "overlap.json"
            overlap_json.write_text(json.dumps(overlap_two_fixes), encoding="utf-8")
            conflict = run_cmd(
                AGNI_EXE, "fix", "--migrate", "L7.12", "--apply", "--diagnostics-json", overlap_json,
                "--manifest-path", manifest, "--offline", "--format", "json", expected=1,
            )
            self.assertIn("PKG0011", conflict.stdout)
            self.assertIn("visibility.pub-std", conflict.stdout)
            self.assertIn("visibility.public-keyword", conflict.stdout)
            self.assertEqual(main_cx.read_bytes(), main_bytes)
            self.assertEqual(sibling_cx.read_bytes(), sibling_bytes)

            # 3. Overlapping edits within a single multi-edit fix -> conflict + zero partial writes.
            overlap_multi = envelope_1_2(
                "error",
                [
                    {
                        "code": "E0003",
                        "severity": "error",
                        "message": "multi-edit conflict",
                        "primary_span": overlap_a,
                        "related": [],
                        "notes": [],
                        "migration_id": "L7.12",
                        "fixes": [
                            {
                                "title": "overlapping edits in one fix",
                                "applicability": "machine_applicable",
                                "edits": [
                                    {
                                        "file": str(sibling_cx),
                                        "original_sha256": sha256_hex(sibling_bytes),
                                        "start_byte": sib_span["start_byte"],
                                        "end_byte": sib_span["end_byte"],
                                        "replacement": "pub(pkg)",
                                    },
                                    {
                                        "file": str(main_cx),
                                        "original_sha256": sha256_hex(main_bytes),
                                        "start_byte": overlap_a["start_byte"],
                                        "end_byte": overlap_a["end_byte"],
                                        "replacement": "X",
                                    },
                                    {
                                        "file": str(main_cx),
                                        "original_sha256": sha256_hex(main_bytes),
                                        "start_byte": overlap_b["start_byte"],
                                        "end_byte": overlap_b["end_byte"],
                                        "replacement": "Y",
                                    },
                                ],
                            }
                        ],
                    }
                ],
            )
            validate(overlap_multi, SCHEMA_1_2)
            overlap_multi_json = self.tmp / "overlap_multi.json"
            overlap_multi_json.write_text(json.dumps(overlap_multi), encoding="utf-8")
            conflict_multi = run_cmd(
                AGNI_EXE, "fix", "--migrate", "L7.12", "--apply", "--diagnostics-json", overlap_multi_json,
                "--manifest-path", manifest, "--offline", "--format", "json", expected=1,
            )
            self.assertIn("PKG0011", conflict_multi.stdout)
            self.assertEqual(main_cx.read_bytes(), main_bytes)
            self.assertEqual(sibling_cx.read_bytes(), sibling_bytes)

            # 4. Exact preview == applied parity for L7.12 mechanical rewrite using --no-dry-run alias.
            inline_span = make_span(main_cx, main_bytes, b"inline")
            valid_l712 = envelope_1_2(
                "error",
                [
                    {
                        "code": "E0003",
                        "severity": "error",
                        "message": "replace `pub(std)` with `pub(pkg)`",
                        "primary_span": main_span,
                        "related": [],
                        "notes": [],
                        "migration_id": "L7.12",
                        "fixes": [
                            {
                                "title": "replace `pub(std)` with `pub(pkg)`",
                                "applicability": "machine_applicable",
                                "edits": [
                                    {
                                        "file": str(main_cx),
                                        "original_sha256": sha256_hex(main_bytes),
                                        "start_byte": main_span["start_byte"],
                                        "end_byte": main_span["end_byte"],
                                        "replacement": "pub(pkg)",
                                    }
                                ],
                            }
                        ],
                    },
                    {
                        "code": "E0003",
                        "severity": "error",
                        "message": "replace `inline` with `@codegen::inline`",
                        "primary_span": inline_span,
                        "related": [],
                        "notes": [],
                        "migration_id": "L7.12",
                        "fixes": [
                            {
                                "title": "replace `inline` with `@codegen::inline`",
                                "applicability": "machine_applicable",
                                "edits": [
                                    {
                                        "file": str(main_cx),
                                        "original_sha256": sha256_hex(main_bytes),
                                        "start_byte": inline_span["start_byte"],
                                        "end_byte": inline_span["end_byte"],
                                        "replacement": "@codegen::inline",
                                    }
                                ],
                            }
                        ],
                    },
                ],
            )
            validate(valid_l712, SCHEMA_1_2)
            valid_json = self.tmp / "valid_l712.json"
            valid_json.write_text(json.dumps(valid_l712), encoding="utf-8")
            diff_preview = run_cmd(
                AGNI_EXE, "fix", "--migrate", "L7.12", "--diagnostics-json", valid_json,
                "--manifest-path", manifest, "--offline",
            )
            self.assertIn("-pub(std) fn alpha", diff_preview.stdout)
            self.assertIn("+pub(pkg) fn alpha", diff_preview.stdout)
            self.assertIn("-inline fn beta", diff_preview.stdout)
            self.assertIn("+@codegen::inline fn beta", diff_preview.stdout)
            self.assertEqual(main_cx.read_bytes(), main_bytes)

            run_cmd(
                AGNI_EXE, "fix", "--migrate", "L7.12", "--no-dry-run", "--diagnostics-json", valid_json,
                "--manifest-path", manifest, "--offline",
            )
            self.assertEqual(
                main_cx.read_bytes(),
                b"module main;\npub(pkg) fn alpha(): i32 { return 1; }\n@codegen::inline fn beta(): i32 { return 2; }\nfn main() {}\n",
            )

        def test_judgment_deferral_live_compiler_and_mixed_apply(self):
            anchors = migration_doc_anchors()

            # 4a. Live compiler diagnostics (requires_review E0205 -> L-DX.2, and LC2 E0116) emit migration_id
            # in --diagnostics-version 1.2 and defer cleanly under `agni fix --migrate`.
            app = self.new_app("defer_live")
            manifest = app / "agni.toml"
            main_cx = app / "src" / "main.agni"
            e0205_src = (
                "module main;\n"
                "struct Box { x: i32; }\n"
                "fn take(b: own Box) {}\n"
                "fn main() { let b = new Box { x: 1 }; take(b); }\n"
            )
            main_cx.write_text(e0205_src, encoding="utf-8")

            raw_12 = json.loads(
                run_cmd(AGNI_EXE, "check", main_cx, "--format", "json", "--diagnostics-version", "1.2", expected=1).stdout
            )
            validate(raw_12, SCHEMA_1_2)
            self.assertEqual(raw_12["diagnostics"][0]["code"], "E0205")
            self.assertEqual(raw_12["diagnostics"][0]["migration_id"], "L-DX.2")

            live_all = run_cmd(AGNI_EXE, "fix", "--migrate", "all", "--manifest-path", manifest, "--offline")
            self.assertIn("E0205/move.consuming-argument", live_all.stderr)
            self.assertIn("docs/migration/language.md#l-dx2--optional-moves-at-return", live_all.stderr)
            self.assertIn("l-dx2--optional-moves-at-return", anchors)
            self.assertEqual(main_cx.read_text(encoding="utf-8"), e0205_src)

            # Filtering by non-matching migration ID produces empty deferred list; matching L-DX.2 retains it.
            only_lc2 = json.loads(
                run_cmd(AGNI_EXE, "fix", "--migrate", "LC2", "--manifest-path", manifest, "--offline", "--format", "json").stdout
            )
            self.assertEqual(only_lc2["deferred"], [])
            only_ldx2 = json.loads(
                run_cmd(AGNI_EXE, "fix", "--migrate", "L-DX.2", "--manifest-path", manifest, "--offline", "--format", "json").stdout
            )
            self.assertEqual(len(only_ldx2["deferred"]), 1)
            self.assertEqual(only_ldx2["deferred"][0]["migration_id"], "L-DX.2")

            # 4b. Mixed mechanical fix + judgment-call diagnostic in one run:
            # mechanical fix applies cleanly while judgment item stays untouched and directs to language.md.
            helper_cx = app / "src" / "helper.agni"
            helper_bytes = b"module helper;\npub(std) fn ping(): i32 { return 1; }\n"
            helper_cx.write_bytes(helper_bytes)

            helper_span = make_span(helper_cx, helper_bytes, b"pub(std)")
            main_bytes = main_cx.read_bytes()
            main_span = make_span(main_cx, main_bytes, b"take(b)")

            mixed = envelope_1_2(
                "error",
                [
                    {
                        "code": "E0003",
                        "severity": "error",
                        "message": "visibility `pub(std)` replaced by `pub(pkg)`",
                        "primary_span": helper_span,
                        "related": [],
                        "notes": [],
                        "migration_id": "L7.12",
                        "fixes": [
                            {
                                "title": "replace `pub(std)` with `pub(pkg)`",
                                "applicability": "machine_applicable",
                                "edits": [
                                    {
                                        "file": str(helper_cx),
                                        "original_sha256": sha256_hex(helper_bytes),
                                        "start_byte": helper_span["start_byte"],
                                        "end_byte": helper_span["end_byte"],
                                        "replacement": "pub(pkg)",
                                    }
                                ],
                            }
                        ],
                    },
                    {
                        "code": "E0863",
                        "severity": "error",
                        "message": "recursive generic instance violates capability",
                        "primary_span": main_span,
                        "related": [],
                        "notes": [],
                        "migration_id": "LC1",
                        "fixes": [],
                    },
                ],
            )
            validate(mixed, SCHEMA_1_2)
            mixed_json = self.tmp / "mixed.json"
            mixed_json.write_text(json.dumps(mixed), encoding="utf-8")
            res = json.loads(
                run_cmd(
                    AGNI_EXE, "fix", "--migrate", "all", "--apply", "--diagnostics-json", mixed_json,
                    "--manifest-path", manifest, "--offline", "--format", "json",
                ).stdout
            )
            self.assertEqual(res["applied_files"], 1)
            self.assertEqual(helper_cx.read_bytes(), b"module helper;\npub(pkg) fn ping(): i32 { return 1; }\n")
            self.assertEqual(main_cx.read_bytes(), main_bytes)
            self.assertEqual(len(res["deferred"]), 1)
            self.assertEqual(res["deferred"][0]["migration_id"], "LC1")
            self.assertEqual(
                res["deferred"][0]["guide"],
                "docs/migration/language.md#lc1--settle-recursive-generic-instances-before-publishing-capabilities",
            )
            self.assertIn("lc1--settle-recursive-generic-instances-before-publishing-capabilities", anchors)

        def test_symlink_target_containment_rejected(self):
            app = self.new_app("symlink_reject")
            manifest = app / "agni.toml"
            outside = self.tmp / "outside.agni"
            outside_bytes = b"module outside;\npub(std) fn leak(): i32 { return 9; }\n"
            outside.write_bytes(outside_bytes)
            link_cx = app / "src" / "evil.agni"
            try:
                link_cx.symlink_to(outside)
            except OSError:
                self.skipTest("host OS denied creating symlink")

            span = make_span(link_cx, outside_bytes, b"pub(std)")
            env = envelope_1_2(
                "error",
                [
                    {
                        "code": "E0003",
                        "severity": "error",
                        "message": "escape check",
                        "primary_span": span,
                        "related": [],
                        "notes": [],
                        "migration_id": "L7.12",
                        "fixes": [
                            {
                                "title": "replace `pub(std)` with `pub(pkg)`",
                                "applicability": "machine_applicable",
                                "edits": [
                                    {
                                        "file": str(link_cx),
                                        "original_sha256": sha256_hex(outside_bytes),
                                        "start_byte": span["start_byte"],
                                        "end_byte": span["end_byte"],
                                        "replacement": "pub(pkg)",
                                    }
                                ],
                            }
                        ],
                    }
                ],
            )
            link_json = self.tmp / "symlink.json"
            link_json.write_text(json.dumps(env), encoding="utf-8")
            proc = run_cmd(
                AGNI_EXE, "fix", "--migrate", "L7.12", "--apply", "--diagnostics-json", link_json,
                "--manifest-path", manifest, "--offline", "--format", "json", expected=1,
            )
            self.assertIn("PKG0002", proc.stdout)
            self.assertIn("symbolic link or junction", proc.stdout)
            self.assertEqual(outside.read_bytes(), outside_bytes)

        def test_multi_hunk_diff_mixed_boundary_and_missing_applicability(self):
            app = self.new_app("hunks_and_guards")
            manifest = app / "agni.toml"
            main_cx = app / "src" / "main.agni"
            outside_cx = self.tmp / "outside_sibling.agni"
            outside_bytes = b"module out;\npub(std) fn ext(): i32 { return 7; }\n"
            outside_cx.write_bytes(outside_bytes)

            lines = [
                b"module main;",
                b"pub(std) fn first(): i32 { return 1; }",
                b"fn pad1(): i32 { return 1; }",
                b"fn pad2(): i32 { return 2; }",
                b"fn pad3(): i32 { return 3; }",
                b"fn pad4(): i32 { return 4; }",
                b"fn pad5(): i32 { return 5; }",
                b"fn pad6(): i32 { return 6; }",
                b"fn pad7(): i32 { return 7; }",
                b"fn pad8(): i32 { return 8; }",
                b"pub(std) fn second(): i32 { return 2; }",
                b"fn main() {}",
                b"",
            ]
            main_bytes = b"\n".join(lines)
            main_cx.write_bytes(main_bytes)

            first_start = main_bytes.index(b"pub(std) fn first")
            second_start = main_bytes.index(b"pub(std) fn second")
            sha = sha256_hex(main_bytes)

            # 1. Multi-hunk unified diff (>6 unchanged lines between edits): two non-overlapping hunks.
            multi_hunk_env = envelope_1_2(
                "error",
                [
                    {
                        "code": "E0003",
                        "severity": "error",
                        "message": "replace `pub(std)` with `pub(pkg)`",
                        "primary_span": {
                            "file": str(main_cx),
                            "start_byte": first_start,
                            "end_byte": first_start + 8,
                            "start_line": 2,
                            "start_column": 1,
                            "end_line": 2,
                            "end_column": 9,
                        },
                        "related": [],
                        "notes": [],
                        "migration_id": "L7.12",
                        "fixes": [
                            {
                                "title": "replace first `pub(std)`",
                                "applicability": "machine_applicable",
                                "edits": [
                                    {
                                        "file": str(main_cx),
                                        "original_sha256": sha,
                                        "start_byte": first_start,
                                        "end_byte": first_start + 8,
                                        "replacement": "pub(pkg)",
                                    }
                                ],
                            }
                        ],
                    },
                    {
                        "code": "E0003",
                        "severity": "error",
                        "message": "replace `pub(std)` with `pub(pkg)`",
                        "primary_span": {
                            "file": str(main_cx),
                            "start_byte": second_start,
                            "end_byte": second_start + 8,
                            "start_line": 11,
                            "start_column": 1,
                            "end_line": 11,
                            "end_column": 9,
                        },
                        "related": [],
                        "notes": [],
                        "migration_id": "L7.12",
                        "fixes": [
                            {
                                "title": "replace second `pub(std)`",
                                "applicability": "machine_applicable",
                                "edits": [
                                    {
                                        "file": str(main_cx),
                                        "original_sha256": sha,
                                        "start_byte": second_start,
                                        "end_byte": second_start + 8,
                                        "replacement": "pub(pkg)",
                                    }
                                ],
                            }
                        ],
                    },
                ],
            )
            validate(multi_hunk_env, SCHEMA_1_2)
            hunk_json = self.tmp / "multi_hunk.json"
            hunk_json.write_text(json.dumps(multi_hunk_env), encoding="utf-8")
            diff_res = run_cmd(
                AGNI_EXE, "fix", "--migrate", "L7.12", "--diagnostics-json", hunk_json,
                "--manifest-path", manifest, "--offline",
            )
            hunk_headers = re.findall(r"^@@ -(\d+),(\d+) \+(\d+),(\d+) @@$", diff_res.stdout, re.M)
            self.assertEqual(len(hunk_headers), 2, diff_res.stdout)
            h1_start, h1_len, _, _ = (int(x) for x in hunk_headers[0])
            h2_start, h2_len, _, _ = (int(x) for x in hunk_headers[1])
            self.assertLess(h1_start + h1_len, h2_start, diff_res.stdout)
            # Exact 3-line trailing/leading context: pad3 at line 5, pad6 at line 8; pad4/pad5 omitted between hunks.
            self.assertEqual(diff_res.stdout.count("fn pad3():"), 1, diff_res.stdout)
            self.assertEqual(diff_res.stdout.count("fn pad4():"), 0, diff_res.stdout)
            self.assertEqual(diff_res.stdout.count("fn pad5():"), 0, diff_res.stdout)
            self.assertEqual(diff_res.stdout.count("fn pad6():"), 1, diff_res.stdout)
            self.assertEqual(main_cx.read_bytes(), main_bytes)

            # 2. Mixed workspace + outside-workspace multi-edit fix must reject with PKG0011 and zero writes.
            out_span = make_span(outside_cx, outside_bytes, b"pub(std)")
            mixed_boundary = envelope_1_2(
                "error",
                [
                    {
                        "code": "E0003",
                        "severity": "error",
                        "message": "cross-boundary fix",
                        "primary_span": multi_hunk_env["diagnostics"][0]["primary_span"],
                        "related": [],
                        "notes": [],
                        "migration_id": "L7.12",
                        "fixes": [
                            {
                                "title": "cross-boundary edit",
                                "applicability": "machine_applicable",
                                "edits": [
                                    {
                                        "file": str(main_cx),
                                        "original_sha256": sha,
                                        "start_byte": first_start,
                                        "end_byte": first_start + 8,
                                        "replacement": "pub(pkg)",
                                    },
                                    {
                                        "file": str(outside_cx),
                                        "original_sha256": sha256_hex(outside_bytes),
                                        "start_byte": out_span["start_byte"],
                                        "end_byte": out_span["end_byte"],
                                        "replacement": "pub(pkg)",
                                    },
                                ],
                            }
                        ],
                    }
                ],
            )
            mixed_boundary_json = self.tmp / "mixed_boundary.json"
            mixed_boundary_json.write_text(json.dumps(mixed_boundary), encoding="utf-8")
            boundary_proc = run_cmd(
                AGNI_EXE, "fix", "--migrate", "L7.12", "--apply", "--diagnostics-json", mixed_boundary_json,
                "--manifest-path", manifest, "--offline", "--format", "json", expected=1,
            )
            self.assertIn("PKG0011", boundary_proc.stdout)
            self.assertIn("outside workspace boundary", boundary_proc.stdout)
            self.assertEqual(main_cx.read_bytes(), main_bytes)
            self.assertEqual(outside_cx.read_bytes(), outside_bytes)

            # 3. Missing applicability in a fix must NOT be treated as machine_applicable (rejects PKG0011, zero writes).
            missing_app = envelope_1_2(
                "error",
                [
                    {
                        "code": "E0003",
                        "severity": "error",
                        "message": "missing applicability",
                        "primary_span": multi_hunk_env["diagnostics"][0]["primary_span"],
                        "related": [],
                        "notes": [],
                        "migration_id": "L7.12",
                        "fixes": [
                            {
                                "title": "untyped applicability",
                                "edits": [
                                    {
                                        "file": str(main_cx),
                                        "original_sha256": sha,
                                        "start_byte": first_start,
                                        "end_byte": first_start + 8,
                                        "replacement": "pub(pkg)",
                                    }
                                ],
                            }
                        ],
                    }
                ],
            )
            missing_app_json = self.tmp / "missing_app.json"
            missing_app_json.write_text(json.dumps(missing_app), encoding="utf-8")
            app_proc = run_cmd(
                AGNI_EXE, "fix", "--migrate", "L7.12", "--apply", "--diagnostics-json", missing_app_json,
                "--manifest-path", manifest, "--offline", "--format", "json", expected=1,
            )
            self.assertIn("PKG0011", app_proc.stdout)
            self.assertEqual(main_cx.read_bytes(), main_bytes)

        def test_migration_catalog_anchors_match_docs(self):
            rules_text = (ROOT / "src/DiagnosticRules.hpp").read_text(encoding="utf-8")
            cat_match = re.search(
                r"k_MigrationCatalog\{\{(.*?)\}\};", rules_text, re.DOTALL
            )
            self.assertIsNotNone(cat_match)
            entries = re.findall(
                r'\{\s*"([^"]+)"\s*,\s*"([^"]+)"\s*,\s*"([^"]+)"\s*,\s*"([^"]+)"\s*\}',
                cat_match.group(1),
            )
            self.assertGreaterEqual(len(entries), 18)
            doc_anchors = migration_doc_anchors()
            for series, number, anchor, _title in entries:
                self.assertIn(
                    anchor,
                    doc_anchors,
                    f"migration_catalog {series}{number} anchor {anchor!r} missing in docs/migration/language.md",
                )

        def test_live_lint_rule_and_migration_id_mappings(self):

            app = self.new_app("rule_mappings")
            manifest = app / "agni.toml"
            main_cx = app / "src" / "main.agni"
            main_cx.write_text(
                "module main;\n"
                "pub struct Point { pub x: i32; pub y: i32; }\n"
                "struct RedundantShare { v: i32; }\n"
                "/// SAFETY(layout): immutable plain value.\n"
                "RedundantShare impl unsafe Share;\n"
                "fn id(p: &i32): &i32 from p { return p; }\n"
                "fn pair_adaptor<ref F: FnMut(i32): i32, T>(f: F, v: T): (F, T) { return (move f, move v); }\n"
                "fn main(): i32 {\n"
                "    let pt = Point { x: 1, y: 2 };\n"
                "    let r = id(&pt.x);\n"
                "    let rs = RedundantShare { v: *r };\n"
                "    let p = pair_adaptor(fn(x: i32): i32 => x + 1, 0);\n"
                "    return rs.v - 1 + p.1;\n"
                "}\n",
                encoding="utf-8",
            )
            chk = run_cmd(
                AGNI_EXE,
                "check",
                main_cx,
                "--lint",
                "--format",
                "json",
                "--diagnostics-version",
                "1.2",
                env={"AGNI_PREVIEW_CAPABILITY_PROMISES": "1"},
            )
            validate(json.loads(chk.stdout), SCHEMA_1_2)
            diags = json.loads(chk.stdout)["diagnostics"]
            by_code = {d["code"]: d for d in diags}
            self.assertIn("W0930", by_code, diags)
            self.assertEqual(by_code["W0930"].get("rule"), "capability.redundant-unsafe", by_code["W0930"])
            self.assertEqual(by_code["W0930"].get("migration_id"), "LC3", by_code["W0930"])
            self.assertIn("W0931", by_code, diags)
            self.assertEqual(by_code["W0931"].get("rule"), "capability.pub-promise", by_code["W0931"])
            self.assertEqual(by_code["W0931"].get("migration_id"), "LC6", by_code["W0931"])
            self.assertIn("W0933", by_code, diags)
            self.assertEqual(by_code["W0933"].get("rule"), "borrow.redundant-from", by_code["W0933"])
            self.assertEqual(by_code["W0933"].get("migration_id"), "L-OWN.7", by_code["W0933"])
            self.assertNotIn("W0935", by_code, diags)

            # Post-L-OWN.7 migration IDs are accepted without PKG0001.
            for mid in ("L7.10", "L7.2", "L10.4", "L10.9", "LC5", "L5.5"):
                ok_mig = run_cmd(
                    AGNI_EXE, "fix", "--migrate", mid, "--manifest-path", manifest, "--offline", "--format", "json"
                )
                self.assertIn("deferred", json.loads(ok_mig.stdout))

        def test_diff_preserves_cr_and_language_override_and_legacy_dep_verify(self):
            # CR-071: CRLF -> LF line-ending-only edit must appear in unified diff JSON.
            app = self.new_app("cr_diff_app")
            manifest = app / "agni.toml"
            main_cx = app / "src" / "main.agni"
            crlf_bytes = b"module main;\r\nfn main(): i32 { return 0; }\r\n"
            main_cx.write_bytes(crlf_bytes)
            crlf_sha = sha256_hex(crlf_bytes)
            diag_env = envelope_1_2(
                "error",
                [
                    {
                        "code": "E0003",
                        "severity": "error",
                        "message": "line ending edit",
                        "primary_span": {
                            "file": str(main_cx),
                            "start_byte": 0,
                            "end_byte": len(crlf_bytes),
                            "start_line": 1,
                            "start_column": 1,
                            "end_line": 2,
                            "end_column": 31,
                        },
                        "related": [],
                        "notes": [],
                        "migration_id": "L7.12",
                        "fixes": [
                            {
                                "title": "convert first line ending to LF",
                                "applicability": "machine_applicable",
                                "edits": [
                                    {
                                        "file": str(main_cx),
                                        "original_sha256": crlf_sha,
                                        "start_byte": 12,
                                        "end_byte": 14,
                                        "replacement": "\n",
                                    }
                                ],
                            }
                        ],
                    }
                ],
            )
            diag_json = self.tmp / "cr_diag.json"
            diag_json.write_text(json.dumps(diag_env), encoding="utf-8")
            preview = run_cmd(
                AGNI_EXE, "fix", "--migrate", "L7.12", "--diagnostics-json", diag_json,
                "--manifest-path", manifest, "--offline", "--format", "json",
            )
            diff_text = json.loads(preview.stdout)["diff"]
            self.assertIn("-module main;\r\n", diff_text, repr(diff_text))
            self.assertIn("+module main;\n", diff_text, repr(diff_text))

            # CR-071: missing final newline marker is preserved when adding trailing LF.
            no_nl_bytes = b"module main;\nfn main(): i32 { return 0; }"
            main_cx.write_bytes(no_nl_bytes)
            no_nl_sha = sha256_hex(no_nl_bytes)
            diag_env["diagnostics"][0]["fixes"][0]["edits"][0] = {
                "file": str(main_cx),
                "original_sha256": no_nl_sha,
                "start_byte": len(no_nl_bytes),
                "end_byte": len(no_nl_bytes),
                "replacement": "\n",
            }
            diag_json.write_text(json.dumps(diag_env), encoding="utf-8")
            no_nl_preview = run_cmd(
                AGNI_EXE, "fix", "--migrate", "L7.12", "--diagnostics-json", diag_json,
                "--manifest-path", manifest, "--offline", "--format", "json",
            )
            no_nl_diff = json.loads(no_nl_preview.stdout)["diff"]
            self.assertIn("\\ No newline at end of file", no_nl_diff, repr(no_nl_diff))

            # CR-074: `agni fix --language=2026` matches an explicit `language = "2026"` manifest.
            lang_app = self.new_app("fix_lang_override")
            lang_manifest = lang_app / "agni.toml"
            lang_manifest.write_text(
                '[package]\nname = "fix_lang_override"\nversion = "0.1.0"\nentry = "src/main.agni"\nlanguage = "legacy"\n',
                encoding="utf-8",
            )
            run_cmd(AGNI_EXE, "fetch", "--manifest-path", lang_manifest, "--offline")
            lang_main = lang_app / "src" / "main.agni"
            lang_main.write_text(
                "module main;\n"
                "struct Counter {\n"
                "    n: i32;\n"
                "}\n"
                "fn Counter.get(self: &Self): i32 { return self.n; }\n"
                "fn main(): i32 { let c = Counter { n: 0 }; return c.get(); }\n",
                encoding="utf-8",
            )
            legacy_fix = run_cmd(
                AGNI_EXE, "fix", "--dry-run",
                "--manifest-path", lang_manifest, "--offline", "--format", "json",
            )
            self.assertEqual(json.loads(legacy_fix.stdout)["status"], "success", legacy_fix.stdout)
            override_fix = run_cmd(
                AGNI_EXE, "fix", "--dry-run", "--language=2026",
                "--manifest-path", lang_manifest, "--offline", "--format", "json", expected=1,
            )
            lang_manifest.write_text(
                '[package]\nname = "fix_lang_override"\nversion = "0.1.0"\nentry = "src/main.agni"\nlanguage = "2026"\n',
                encoding="utf-8",
            )
            run_cmd(AGNI_EXE, "fetch", "--manifest-path", lang_manifest, "--offline")
            explicit_fix = run_cmd(
                AGNI_EXE, "fix", "--dry-run",
                "--manifest-path", lang_manifest, "--offline", "--format", "json", expected=1,
            )
            self.assertEqual(
                json.loads(override_fix.stdout)["status"],
                json.loads(explicit_fix.stdout)["status"],
            )

            # CR-073: `agni fix --migrate oo-syntax --apply` keeps legacy dependencies in legacy mode during verify.
            dep = self.new_app("legacy_dep")
            (dep / "agni.toml").write_text(
                '[package]\nname = "legacy_dep"\nversion = "0.1.0"\nentry = "src/lib.agni"\nlanguage = "legacy"\n',
                encoding="utf-8",
            )
            (dep / "src" / "lib.agni").write_text(
                "module lib;\n"
                "pub struct LegacyBox {\n"
                "    v: i32;\n"
                "}\n"
                "pub fn LegacyBox.get(self: &Self): i32 { return self.v; }\n"
                "pub fn make(v: i32): LegacyBox { return LegacyBox { v: v }; }\n",
                encoding="utf-8",
            )
            root_app = self.new_app("root_with_legacy_dep")
            (root_app / "agni.toml").write_text(
                '[package]\nname = "root_with_legacy_dep"\nversion = "0.1.0"\nentry = "src/main.agni"\nlanguage = "legacy"\n'
                '[dependencies]\nlegacy_dep = { path = "../legacy_dep" }\n',
                encoding="utf-8",
            )
            run_cmd(AGNI_EXE, "fetch", "--manifest-path", root_app / "agni.toml", "--offline")
            (root_app / "src" / "main.agni").write_text(
                "module main;\n"
                "import legacy_dep;\n"
                "struct LocalBox {\n"
                "    x: i32;\n"
                "}\n"
                "fn LocalBox.val(self: &Self): i32 { return self.x; }\n"
                "fn main(): i32 {\n"
                "    let a = legacy_dep::make(0);\n"
                "    let b = LocalBox { x: a.get() };\n"
                "    return b.val();\n"
                "}\n",
                encoding="utf-8",
            )
            mig_res = run_cmd(
                AGNI_EXE, "fix", "--migrate", "oo-syntax", "--apply",
                "--manifest-path", root_app / "agni.toml", "--offline", "--format", "json",
            )
            mig_json = json.loads(mig_res.stdout)
            self.assertEqual(mig_json["status"], "success", mig_json)
            self.assertTrue(mig_json["verified_empty_second_diff"], mig_json)
            self.assertIn("fn LocalBox.val(): i32", (root_app / "src" / "main.agni").read_text(encoding="utf-8"))
            self.assertIn("pub fn LegacyBox.get(self: &Self): i32", (dep / "src" / "lib.agni").read_text(encoding="utf-8"))

    return [("MigrateFixitTests", MigrateFixitTests)]


for _factory in (
    _section_oo_methods_and_mut,
    _section_oo_interfaces,
    _section_oo_inheritance_and_dispatch,
    _section_oo_generics_and_bounds,
    _section_oo_diagnostics_and_stdlib,
    _section_oo_closures_and_calls,
    _section_oo_lsp_and_end_to_end,
    _section_edition_migration,
    _section_migrate_fixit,
):
    for _pub_name, _cls in _factory():
        _cls.__name__ = _pub_name
        _cls.__qualname__ = _pub_name
        globals()[_pub_name] = _cls


def _run_main() -> None:
    args = list(_REMAINING_ARGV)
    if os.environ.get("AGNI_TEST_SHARD") and not args:
        mod = sys.modules[__name__]
        suite = unittest.defaultTestLoader.loadTestsFromModule(mod)
        all_names: list[str] = []
        for group in suite:
            for case in group:
                all_names.append(f"{case.__class__.__name__}.{case._testMethodName}")
        all_names.sort()
        selected = ctest_shard.pick(all_names)
        if not selected:
            return
        args = selected
    unittest.main(argv=[sys.argv[0], *args])


if __name__ == "__main__":
    _run_main()
