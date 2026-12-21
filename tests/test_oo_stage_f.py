"""Stage F executable and compile-fail tests (Edition 3 §§1.2, 4.6, 5.4, I01-I07, P04-P05, G01-G11, B01-B05)."""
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


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0], *sys.argv[3:]], verbosity=2)
