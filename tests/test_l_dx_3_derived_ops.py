"""L-DX.3 tests: opt-in derived Eq, Hash, and Order via `const for` default bodies."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
EXE = ".exe" if os.name == "nt" else ""


def _default_compiler() -> Path:
    if len(sys.argv) > 1 and sys.argv[1] and not sys.argv[1].startswith("-"):
        return Path(sys.argv.pop(1)).resolve()
    for build_dir in ("build-release", "build", "build-debug"):
        cand = ROOT / build_dir / f"agni{EXE}"
        if cand.is_file():
            return cand.resolve()
    return (ROOT / "build-release" / f"agni{EXE}").resolve()


COMPILER = _default_compiler()


class LDx3DerivedOpsTests(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory(prefix="l-dx-3-")
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.std_cache = self.root / "std-cache"
        self.env = dict(
            os.environ,
            AGNI_DAEMON="off",
            AGNI_STD_CACHE=str(self.std_cache),
        )

    def invoke(self, *args, std_cache: Path | None = None) -> subprocess.CompletedProcess[str]:
        env = dict(self.env)
        if std_cache is not None:
            env["AGNI_STD_CACHE"] = str(std_cache)
        return subprocess.run(
            [str(COMPILER), *args],
            cwd=self.root,
            env=env,
            capture_output=True,
            text=True,
            encoding="utf-8",
            timeout=120,
        )

    def build_and_run(
        self,
        name: str,
        source: str,
        *,
        opt: str = "--opt-level=0",
        cache_dir: Path | None = None,
        std_cache: Path | None = None,
    ) -> dict:
        src = self.root / f"{name}.agni"
        exe = self.root / f"{name}_{opt.replace('=', '').replace('-', '')}{EXE}"
        src.write_text(source, encoding="utf-8")
        cmd = ["build", str(src), opt, "-o", str(exe), "--format", "json"]
        if cache_dir is not None:
            cmd.extend(["--cache-root", str(cache_dir)])
        res = self.invoke(*cmd, std_cache=std_cache)
        self.assertEqual(res.returncode, 0, (name, opt, res.stdout, res.stderr))
        run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, timeout=30)
        self.assertEqual(run.returncode, 0, (name, opt, run.returncode, run.stdout, run.stderr))
        return json.loads(res.stdout)

    def reject(self, name: str, source: str, code: str, expected_substr: str = "") -> dict:
        src = self.root / f"{name}.agni"
        src.write_text(source, encoding="utf-8")
        res = self.invoke(
            "check",
            "-j",
            "1",
            str(src),
            "--format",
            "json",
            "--cache-root",
            str(self.root / f"{name}_cache"),
        )
        self.assertNotEqual(res.returncode, 0, (name, res.stdout, res.stderr))
        report = json.loads(res.stdout)
        diags = [d for d in report["diagnostics"] if d["severity"] == "error"]
        matching = [d for d in diags if d["code"] == code]
        self.assertTrue(matching, (name, code, diags))
        if expected_substr:
            self.assertTrue(
                any(expected_substr in d["message"] for d in matching),
                (name, expected_substr, matching),
            )
        return report

    def test_probe_enum_eq_passes_and_runs(self) -> None:
        probe = ROOT / "tests" / "ergonomics" / "scenarios" / "s20_cancellation" / "probe_enum_eq.agni"
        res = self.invoke("check", str(probe), "--format", "json")
        self.assertEqual(res.returncode, 0, (res.stdout, res.stderr))

    def test_struct_derived_eq_hash_order_o0_and_o2_with_clean_vs_hydrated_std(self) -> None:
        program = """
module main;

import std::collection::Map;
import std::hash;
import std::hash::Hash;
import std::ops;
import std::string::String;

struct Empty impl ops::Eq, Hash, ops::Order {}

struct Inner impl ops::Eq, Hash, ops::Order {
    pub tag: u16;
    secret: i32;
}

struct Outer impl ops::Eq, Hash, ops::Order {
    inner: Inner;
    name: String;
    pub weight: i32;
}

c struct CPair impl ops::Eq, Hash, ops::Order {
    pub x: u32;
    pub y: u32;
}

fn check_generic<T: ops::Eq + ops::Order + Hash>(a: &T, b: &T): bool {
    return *a < *b && *a != *b && hash::hash_one(11, 22, a) != hash::hash_one(11, 22, b);
}

fn main(): i32 {
    let e1 = Empty {};
    let e2 = Empty {};
    if (!(e1 == e2) || e1 != e2 || e1 < e2 || e1 > e2 || !e1.compare(&e2).is_eq()) {
        return 1;
    }
    if (hash::hash_one(3, 5, &e1) != hash::hash_one(3, 5, &e2)) {
        return 2;
    }

    // Private fields MUST participate in Eq, Order, and Hash!
    let p_lo = Inner { tag: 10, secret: -5 };
    let p_lo_dup = Inner { tag: 10, secret: -5 };
    let p_hi = Inner { tag: 10, secret: 9 };
    if (p_lo != p_lo_dup || p_lo == p_hi) {
        return 3;
    }
    if (!(p_lo < p_hi) || !(p_hi > p_lo) || p_lo >= p_hi) {
        return 4;
    }
    if (hash::hash_one(7, 9, &p_lo) != hash::hash_one(7, 9, &p_lo_dup) ||
        hash::hash_one(7, 9, &p_lo) == hash::hash_one(7, 9, &p_hi)) {
        return 5;
    }

    let a = Outer { inner: Inner { tag: 1, secret: 2 }, name: String.from("alpha"), weight: 10 };
    let b = Outer { inner: Inner { tag: 1, secret: 2 }, name: String.from("alpha"), weight: 10 };
    let c = Outer { inner: Inner { tag: 1, secret: 2 }, name: String.from("beta"), weight: 1 };
    if (a != b || a == c || !(a < c)) {
        return 6;
    }
    if (hash::hash_one(1, 2, &a) != hash::hash_one(1, 2, &b)) {
        return 7;
    }

    let cp1 = CPair { x: 4, y: 1 };
    let cp2 = CPair { x: 4, y: 2 };
    if (!check_generic(&cp1, &cp2)) {
        return 8;
    }

    var map = Map<Inner, i32>.new();
    discard map.insert(Inner { tag: 2, secret: 100 }, 42);
    discard map.insert(Inner { tag: 2, secret: 200 }, 84);
    if let got = map.get(&Inner { tag: 2, secret: 200 }) {
        if (*got != 84) {
            return 9;
        }
    } else {
        return 10;
    }
    return 0;
}
"""
        clean_std = self.root / "std-clean"
        warm_cache = self.root / "warm-proj"
        for opt in ("--opt-level=0", "--opt-level=2"):
            self.build_and_run(f"structs_clean", program, opt=opt, std_cache=clean_std)
        # Second build reusing populated std_cache checks hydrated std.agnimod parity.
        self.build_and_run(
            "structs_hydrated",
            program,
            opt="--opt-level=0",
            cache_dir=warm_cache,
            std_cache=clean_std,
        )

    def test_enum_fieldless_payload_and_linear_derived_ops(self) -> None:
        program = """
module main;

import std::collection::Map;
import std::hash;
import std::hash::Hash;
import std::ops;
import std::string::String;

enum Color impl ops::Eq, Hash, ops::Order {
    red,
    green,
    blue,
}

enum Event impl ops::Eq, Hash, ops::Order {
    none,
    tick { seq: u32 },
    msg { channel: u8, label: String },
}

enum CustomEq impl ops::Eq, Hash, ops::Order {
    a { code: i32, ignored: i32 },
    b { code: i32, ignored: i32 },
}

fn CustomEq.eq(self: &Self, other: &Self): bool {
    match (*self) {
        .a { code: x, ignored: _ } => {
            match (*other) {
                .a { code: y, ignored: _ } => { return x == y; },
                _ => { return false; },
            }
        },
        .b { code: x, ignored: _ } => {
            match (*other) {
                .b { code: y, ignored: _ } => { return x == y; },
                _ => { return false; },
            }
        },
    }
}

fn main(): i32 {
    if (Color.red != Color.red || Color.red == Color.green) {
        return 1;
    }
    if (!(Color.red < Color.green) || !(Color.green < Color.blue) || Color.blue <= Color.red) {
        return 2;
    }
    if (hash::hash_one(1, 2, &Color.red) != hash::hash_one(1, 2, &Color.red) ||
        hash::hash_one(1, 2, &Color.red) == hash::hash_one(1, 2, &Color.blue)) {
        return 3;
    }

    let e0 = Event.none;
    let e1 = Event.tick { seq: 0 };
    let e2 = Event.tick { seq: 5 };
    let e3 = Event.msg { channel: 1, label: String.from("hi") };
    let e4 = Event.msg { channel: 1, label: String.from("hi") };
    let e5 = Event.msg { channel: 2, label: String.from("aa") };

    if (e0 == e1 || e1 == e2 || e3 != e4 || e4 == e5) {
        return 4;
    }
    // Tag order: none < tick < msg; payload order within same variant
    if (!(e0 < e1) || !(e1 < e2) || !(e2 < e3) || !(e4 < e5)) {
        return 5;
    }
    // Distinguishing 0-field none vs tick{0} in Hash
    if (hash::hash_one(5, 9, &e0) == hash::hash_one(5, 9, &e1) ||
        hash::hash_one(5, 9, &e3) != hash::hash_one(5, 9, &e4) ||
        hash::hash_one(5, 9, &e4) == hash::hash_one(5, 9, &e5)) {
        return 6;
    }

    var map = Map<Event, i32>.new();
    discard map.insert(Event.msg { channel: 7, label: String.from("k") }, 123);
    if let v = map.get(&Event.msg { channel: 7, label: String.from("k") }) {
        if (*v != 123) {
            return 7;
        }
    } else {
        return 8;
    }

    // Custom Eq overrides default while Order & Hash keep default bodies.
    let ca = CustomEq.a { code: 5, ignored: 1 };
    let cb = CustomEq.a { code: 5, ignored: 99 };
    if (ca != cb || !(ca < cb)) {
        return 9;
    }
    return 0;
}
"""
        for opt in ("--opt-level=0", "--opt-level=2"):
            self.build_and_run("enums", program, opt=opt)

    def test_generics_flags_and_backed_enums(self) -> None:
        program = """
module main;

import std::collection::Map;
import std::flags::Flags;
import std::hash;
import std::hash::Hash;
import std::ops;

enum Perm { read, write, exec }

struct PipelineKey impl ops::Eq {
    perms: Flags<Perm>;
    stage: u32;
}

enum OpCode: u16 impl ops::Eq, Hash, ops::Order {
    ping = 10,
    pong = 20,
    close = 30,
}

struct Pair<T: ops::Eq> impl ops::Eq {
    pub first: T;
    pub second: T;
}

Pair<T: ops::Eq + ops::Order> impl ops::Order;
Pair<T: ops::Eq + Hash> impl Hash;

enum Maybe<T: ops::Eq> impl ops::Eq {
    nothing,
    just { value: T },
}

Maybe<T: ops::Eq + Hash> impl Hash;
Maybe<T: ops::Eq + ops::Order> impl ops::Order;

struct Dual impl ops::Eq<Other> {
    x: i32;
}

struct Other {
    y: i32;
}

fn Dual.ops::Eq<Other>.eq(self: &Self, other: &Other): bool {
    return self.x == other.y;
}

fn main(): i32 {
    let f1: Flags<Perm> = .read | .write;
    let f2: Flags<Perm> = .read | .write;
    let f3: Flags<Perm> = .read | .exec;

    let k1 = PipelineKey { perms: f1, stage: 1 };
    let k2 = PipelineKey { perms: f2, stage: 1 };
    let k3 = PipelineKey { perms: f3, stage: 1 };
    if (k1 != k2 || k1 == k3) {
        return 3;
    }

    if (OpCode.ping == OpCode.pong || !(OpCode.ping < OpCode.pong) || !(OpCode.pong < OpCode.close)) {
        return 4;
    }
    var cmap = Map<OpCode, i32>.new();
    discard cmap.insert(OpCode.pong, 77);
    if let ov = cmap.get(&OpCode.pong) {
        if (*ov != 77) {
            return 5;
        }
    } else {
        return 6;
    }

    let p1 = Pair<i32> { first: 1, second: 2 };
    let p2 = Pair<i32> { first: 1, second: 3 };
    if (p1 == p2 || !(p1 < p2) || hash::hash_one(2, 3, &p1) == hash::hash_one(2, 3, &p2)) {
        return 7;
    }

    let m1 = Maybe<i32>.just { value: 9 };
    let m2 = Maybe<i32>.just { value: 12 };
    if (Maybe<i32>.nothing == m1 || !(Maybe<i32>.nothing < m1) || !(m1 < m2)) {
        return 8;
    }

    let d = Dual { x: 1 };
    let o = Other { y: 1 };
    let o2 = Other { y: 2 };
    if (!(d == o) || d == o2) {
        return 9;
    }
    return 0;
}
"""
        self.build_and_run("generics_flags_backed", program, opt="--opt-level=0")

    def test_negative_diagnostics_for_missing_field_bounds_and_non_self_eq(self) -> None:
        # 1. Private field lacking Eq
        self.reject(
            "bad_struct_eq",
            """
module main;
import std::ops;
struct NoEq { v: i32; }
struct Bad impl ops::Eq {
    inner: NoEq;
}
fn main() {}
""",
            "E0806",
            "field 'inner'",
        )

        # 2. Field lacking Hash
        self.reject(
            "bad_struct_hash",
            """
module main;
import std::hash::Hash;
struct NoHash { v: i32; }
struct Bad impl Hash {
    key: NoHash;
}
fn main() {}
""",
            "E0806",
            "field 'key'",
        )

        # 3. Float / bool field lacking Order
        self.reject(
            "bad_struct_order",
            """
module main;
import std::ops;
struct Bad impl ops::Eq, ops::Order {
    score: f64;
}
fn main() {}
""",
            "E0806",
            "field 'score'",
        )

        # 4. Enum variant payload lacking Eq
        self.reject(
            "bad_enum_eq",
            """
module main;
import std::ops;
struct NoEq { v: i32; }
enum Bad impl ops::Eq {
    ok_var,
    bad_var { payload: NoEq },
}
fn main() {}
""",
            "E0806",
            "variant 'bad_var' field 'payload'",
        )

        # 5. Enum variant payload lacking Order
        self.reject(
            "bad_enum_order",
            """
module main;
import std::ops;
enum Bad impl ops::Eq, ops::Order {
    first,
    second { flag: bool },
}
fn main() {}
""",
            "E0806",
            "variant 'second' field 'flag'",
        )

        # 6. Eq<Other> inheriting default body without explicit `.eq`
        self.reject(
            "bad_rhs_not_self",
            """
module main;
import std::ops;
struct Other { y: i32; }
struct Bad impl ops::Eq<Other> {
    x: i32;
}
fn main() {}
""",
            "E0413",
            "Rhs == Self",
        )

        # 7. Un-annotated enum still rejects `==`
        self.reject(
            "opt_in_only_enum",
            """
module main;
enum PlainEnum { a, b }
fn main(): bool { return PlainEnum.a == PlainEnum.b; }
""",
            "E0102",
            "ops::Eq",
        )

        # 8. c union cannot inherit derived Eq
        self.reject(
            "bad_c_union_eq",
            """
module main;
import std::ops;
c union BadUnion impl ops::Eq {
    a: i32;
    b: f32;
}
fn main() {}
""",
            "E0102",
        )

        # 9. Generic Wrap<NoEq> rejected by `check` through spec_slot + edge traversal
        self.reject(
            "bad_generic_wrap_no_eq",
            """
module main;
import std::ops;
struct NoEq { x: i32; }
struct Wrap<T> impl ops::Eq { val: T; }
fn main(): bool {
    let a = Wrap{val: NoEq{x: 1}};
    let b = Wrap{val: NoEq{x: 1}};
    return a == b;
}
""",
            "E0806",
            "NoEq",
        )

        # 10. Non-call `Rhs` vs `Self` binding rejected when inheriting default body
        self.reject(
            "bad_non_call_rhs_not_self",
            """
module main;
import std::meta;
import std::ops;
interface Mix<Rhs = Self> {
    fn mix(self: &Self, other: &Rhs): bool {
        let p: &Self = other;
        const for <linear ref F: ops::Eq> (f in meta::fields<Self>()) {
            discard (f.get(self) == f.get(p));
        }
        const for (v in meta::variants<Self>()) {
            if (v.is(self)) {
                return true;
            }
        }
        return true;
    }
}
struct Other { y: i32; }
struct Bad impl Mix<Other> {
    x: i32;
}
fn main() {}
""",
            "E0413",
            "Rhs == Self",
        )

    def test_generic_wrap_and_same_named_interface_specs(self) -> None:
        (self.root / "mod_a.agni").write_text(
            """
module mod_a;
import std::meta;
import std::ops;

pub interface Codec {
    fn tag_sum(self: &Self): i32 {
        const for <linear ref F: ops::Eq> (f in meta::fields<Self>()) {
            if (f.get(self) != f.get(self)) {
                return 1;
            }
        }
        const for (v in meta::variants<Self>()) {
            if (v.is(self)) {
                return 110;
            }
        }
        return 12;
    }
}
""",
            encoding="utf-8",
        )
        (self.root / "mod_b.agni").write_text(
            """
module mod_b;
import std::meta;
import std::ops;

pub interface Codec {
    fn tag_sum_b(self: &Self): i32 {
        const for <linear ref F: ops::Eq> (f in meta::fields<Self>()) {
            if (f.get(self) != f.get(self)) {
                return 2;
            }
        }
        const for (v in meta::variants<Self>()) {
            if (v.is(self)) {
                return 220;
            }
        }
        return 24;
    }
}
""",
            encoding="utf-8",
        )
        self.build_and_run(
            "generic_and_same_iface",
            """
module main;
import std::ops;
import mod_a;
import mod_b;

struct Wrap<T> impl ops::Eq {
    val: T;
}

struct Both impl mod_a::Codec, mod_b::Codec {
    x: i32;
    y: i32;
}

enum Kind impl mod_a::Codec, mod_b::Codec {
    alpha,
    beta { x: i32 },
}

fn main(): i32 {
    let w1 = Wrap { val: 7 };
    let w2 = Wrap { val: 7 };
    let w3 = Wrap { val: 8 };
    if (!(w1 == w2) || w1 == w3) {
        return 1;
    }
    let b = Both { x: 1, y: 2 };
    if (b.tag_sum() != 12 || b.tag_sum_b() != 24) {
        return 2;
    }
    let k = Kind.beta { x: 3 };
    if (k.tag_sum() != 110 || k.tag_sum_b() != 220) {
        return 3;
    }
    return 0;
}
""",
        )


if __name__ == "__main__":
    unittest.main()
