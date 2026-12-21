"""Stage D executable and compile-fail tests (Edition 3 §3.2, C04-C08)."""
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
            contains_all=("expanding generic interface inheritance cycle", "A<", "Wrap<", " -> "),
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


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0], *sys.argv[3:]], verbosity=2)
