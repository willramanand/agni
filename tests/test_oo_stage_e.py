"""Stage E executable and compile-fail tests (Edition 3 §1.2, §4.4, §4.6, §4.7, acceptance D-01 through D-10)."""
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


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0], *sys.argv[3:]], verbosity=2)
