"""L10.10 Part 2 tests: lending Fn/FnMut, async fn interfaces, async closures, boxed recursion, async fn main."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


def _default_compiler() -> Path:
    exe = "agnic.exe" if os.name == "nt" else "agnic"
    for build_dir in ("build-release", "build", "build-debug"):
        candidate = ROOT / build_dir / exe
        if candidate.is_file():
            return candidate.resolve()
    return (ROOT / "build-release" / exe).resolve()


COMPILER = _default_compiler()


class L1010AsyncErgonomicsTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="l10_10_erg-")
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)
        self.env = dict(
            os.environ,
            AGNI_DAEMON="off",
            AGNI_STD_CACHE=str(self.root / "std-cache"),
        )
        self.env.pop("CRUX_DAEMON", None)

    def invoke(self, *args):
        return subprocess.run(
            [str(COMPILER), *args],
            cwd=self.root,
            env=self.env,
            capture_output=True,
            text=True,
            timeout=120,
        )

    def check_json(self, name: str, source: str):
        src = self.root / f"{name}.agni"
        src.write_text(source, encoding="utf-8")
        res = self.invoke(
            "check",
            "-j",
            "1",
            str(src),
            "--format",
            "json",
            "--diagnostics-version",
            "1.2",
            "--cache-root",
            str(self.root / "cache"),
        )
        return res.returncode, json.loads(res.stdout), res.stderr

    def check_reject(self, name: str, source: str, expected_code: str, expected_sub: str | None = None):
        rc, report, _ = self.check_json(name, source)
        self.assertNotEqual(rc, 0, (name, report))
        errors = [d for d in report["diagnostics"] if d["severity"] == "error"]
        codes = [d["code"] for d in errors]
        self.assertIn(expected_code, codes, (name, report))
        if expected_sub is not None:
            def has_text(d):
                texts = [d["message"]] + [r["message"] for r in d.get("related", [])]
                return any(expected_sub.lower() in t.lower() for t in texts)
            self.assertTrue(
                any(has_text(d) for d in errors if d["code"] == expected_code),
                (name, expected_sub, errors),
            )
        return report

    def build_and_run(self, name: str, source: str, expected_exit: int = 0):
        src = self.root / f"{name}.agni"
        exe = self.root / (f"{name}.exe" if os.name == "nt" else name)
        src.write_text(source, encoding="utf-8")
        res = self.invoke("build", str(src), "-o", str(exe), "--cache-root", str(self.root / "cache"))
        self.assertEqual(res.returncode, 0, (name, res.stdout, res.stderr))
        run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
        self.assertEqual(run.returncode, expected_exit, (name, run.returncode, run.stdout, run.stderr))
        return run

    def test_lending_fn_and_fnmut_concrete_and_generic(self):
        # 1. Concrete and generic lending FnMut sequential reuse works end-to-end.
        self.build_and_run(
            "lending_fnmut_ok",
            """module main;
import std::task;

fn bump_twice<F: FnMut(): &mut i32 from self>(var f: F): i32 {
    let p1 = f();
    *p1 += 10;
    let p2 = f();
    *p2 += 20;
    return *f();
}

async fn run_lending<ref O: task::Operation, F: FnMut(): O from self>(var f: F): (O.Output, O.Output) {
    let a = await f();
    let b = await f();
    return (move a, move b);
}

fn main(): i32 {
    var total: i32 = 1;
    var c = fn(): &mut i32 from self { return &mut total; };
    let r = c();
    *r += 4;
    let seq = bump_twice(move c);
    if (seq != 35 || total != 35) { return 1; }

    var async_acc: i32 = 10;
    var ac = async fn(): i32 {
        async_acc += 5;
        return async_acc;
    };
    let ar = task::block_on(run_lending(move ac));
    if (ar.0 + ar.1 != 35 || async_acc != 20) { return 2; }
    return 0;
}
""",
            expected_exit=0,
        )

        # 2. Overlapping mutable calls on a concrete or generic lending FnMut reject with E0202.
        self.check_reject(
            "lending_concrete_overlap",
            """module main;
fn main(): void {
    var x: i32 = 1;
    var f = fn(): &mut i32 from self { return &mut x; };
    let a = f();
    let b = f();
    *a = 2;
    *b = 3;
}
""",
            "E0202",
        )
        self.check_reject(
            "lending_generic_overlap",
            """module main;
fn use<F: FnMut(): &mut i32 from self>(var f: F): void {
    let a = f();
    let b = f();
    *a = 2;
    *b = 3;
}
fn main(): void {}
""",
            "E0202",
        )
        self.check_reject(
            "lending_async_generic_overlap",
            """module main;
import std::task;
async fn use<ref O: task::Operation, F: FnMut(): O from self>(var f: F): (O.Output, O.Output) {
    let op1 = f();
    let op2 = f();
    return (await op1, await op2);
}
fn main(): void {}
""",
            "E0202",
        )

        # 3. Non-lending Fn/FnMut refuses $env-borrowing closures; `from self` requires borrowed return.
        self.check_reject(
            "non_lending_refuses_from_self_closure",
            """module main;
fn apply<F: Fn(): &i32>(f: F): i32 { discard f; return 0; }
fn main(): void {
    let n: i32 = 7;
    discard apply(fn(): &i32 from self => &n);
}
""",
            "E0414",
            "from self",
        )
        self.check_reject(
            "non_lending_refuses_capture",
            """module main;
fn apply<F: Fn(): &i32>(f: F): i32 { discard f; return 0; }
fn main(): void {
    let n: i32 = 7;
    discard apply(fn() => &n);
}
""",
            "E0204",
        )
        self.check_reject(
            "lending_owned_return_reject",
            """module main;
fn bad<F: Fn(): i32 from self>(f: F): i32 => f();
fn main(): void {}
""",
            "E0204",
        )
        self.check_reject(
            "lending_fnonce_generic_reject",
            """module main;
fn bad<F: FnOnce(): &i32 from self>(f: F): i32 { discard f; return 0; }
fn main(): void {}
""",
            "E0204",
            "FnOnce",
        )
        self.check_reject(
            "lending_fnonce_sugar_reject",
            """module main;
fn bad(f: FnOnce(): &i32 from self): i32 { discard f; return 0; }
fn main(): void {}
""",
            "E0204",
            "FnOnce",
        )

    def test_async_fn_in_interfaces(self):
        # 1. Static H.m.Op dispatch, default async fn bodies, generic struct impl, borrowed arg, ErasedOp.
        self.build_and_run(
            "async_iface_ok",
            """module main;
import std::task;
import std::task::erased;

pub interface Stepper {
    async fn step(self: &mut Self, delta: i32): i32;
    async fn double_step(self: &mut Self, delta: i32): i32 {
        let a = await self.step(delta);
        let b = await self.step(delta);
        return a + b;
    }
}

pub interface Reader {
    async fn read_add(self: &Self, v: &i32): i32;
}

pub struct Counter impl Stepper, Reader {
    pub value: i32;
}

pub async fn Counter.step(self: &mut Self, delta: i32): i32 {
    self.value += delta;
    return self.value;
}

pub async fn Counter.read_add(self: &Self, v: &i32): i32 {
    return self.value + *v;
}

pub struct BoxedVal<T> impl Stepper {
    pub base: i32;
    pub tag: T;
}

pub async fn BoxedVal.step(self: &mut Self, delta: i32): i32 {
    self.base += delta;
    return self.base;
}

async fn run_twice<H: Stepper>(h: &mut H, d: i32): i32 {
    return await h.double_step(d);
}

async fn run_erased<H: Reader>(h: &H, v: &i32): i32 {
    return await erased::boxed(h.read_add(v));
}

fn main(): i32 {
    var c = Counter { value: 10 };
    let s1 = task::block_on(run_twice(&mut c, 3));
    if (s1 != 29 || c.value != 16) { return 1; }

    var b = BoxedVal<i32> { base: 5, tag: 99 };
    let s2 = task::block_on(run_twice(&mut b, 4));
    if (s2 != 22 || b.base != 13) { return 2; }

    let x: i32 = 4;
    let r = task::block_on(run_erased(&c, &x));
    if (r != 20) { return 3; }
    return 0;
}
""",
            expected_exit=0,
        )

        # 2. Borrow tracking across H.m.Op prevents mutating borrowed argument (direct ref and
        # unresolved ref struct) before await finishes.
        self.check_reject(
            "async_iface_borrow_overlap",
            """module main;
import std::task;
interface Reader {
    async fn read_val(self: &Self, v: &i32): i32;
}
async fn bad<H: Reader>(h: &H): i32 {
    var x: i32 = 1;
    let op = h.read_val(&x);
    x = 2;
    return await op;
}
fn main(): void {}
""",
            "E0202",
        )
        self.check_reject(
            "async_iface_ref_struct_borrow_overlap",
            """module main;
import std::task;
interface UseHandle {
    async fn peek(self: &Self, h: Handle): i32;
}
ref struct Handle {
    r: &i32;
}
async fn bad<H: UseHandle>(svc: &H): i32 {
    var x: i32 = 1;
    let op = svc.peek(Handle { r: &x });
    x = 2;
    return await op;
}
fn main(): void {}
""",
            "E0202",
        )

        # 3. Object-safety refusal on &I when calling an async fn requirement -> E0421; sync/async mismatch -> E0413.
        self.check_reject(
            "async_iface_dyn_refusal",
            """module main;
import std::task;
interface Svc {
    async fn ping(self: &Self): i32;
}
async fn call_dyn(s: &Svc): i32 { return await s.ping(); }
fn main(): void {}
""",
            "E0421",
            "async fn",
        )
        self.check_reject(
            "async_iface_sync_mismatch",
            """module main;
import std::task;
interface Svc {
    async fn ping(self: &Self): i32;
}
struct Impl impl Svc {}
fn Impl.ping(self: &Self): i32 { return 1; }
fn main(): void {}
""",
            "E0413",
        )

    def test_async_closures(self):
        self.build_and_run(
            "async_closures_ok",
            """module main;
import std::task;

async fn inc(x: i32): i32 => x + 1;

fn main(): i32 {
    let block = async fn(x: i32): i32 {
        let a = await inc(x);
        return a + 10;
    };
    let arrow = async fn(x: i32) => await inc(x) * 2;
    if (task::block_on(block(5)) != 16) { return 1; }
    if (task::block_on(arrow(5)) != 12) { return 2; }

    var acc: i32 = 3;
    var mut_cap = async fn(): i32 {
        acc += 2;
        return acc;
    };
    let c1 = task::block_on(mut_cap());
    let c2 = task::block_on(mut_cap());
    if (c1 != 5 || c2 != 7 || acc != 7) { return 3; }

    let base: i32 = 40;
    let moved = async fn [move base](d: i32): i32 => base + d;
    let boxed_cl = new async fn [move base](d: i32): i32 => base - d;
    if (task::block_on(moved(2)) != 42) { return 4; }
    if (task::block_on(boxed_cl(2)) != 38) { return 5; }

    let k: i32 = 11;
    let ref_take = async fn(p: &i32): i32 => *p + 3;
    if (task::block_on(ref_take(&k)) != 14) { return 6; }
    return 0;
}
""",
            expected_exit=0,
        )

        # Overlapping calls on FnMut async closure rejected with E0202.
        self.check_reject(
            "async_closure_overlap",
            """module main;
import std::task;
async fn main(): i32 {
    var acc: i32 = 0;
    var f = async fn(): i32 { acc += 1; return acc; };
    let op1 = f();
    let op2 = f();
    return await op1 + await op2;
}
""",
            "E0202",
        )

        # async gen closures stay E0901.
        self.check_reject(
            "async_gen_closure_reject",
            """module main;
fn main(): void {
    let s = async gen fn(): i32 { yield 1; return; };
    discard s;
}
""",
            "E0901",
        )

    def test_erased_boxed_recursion_and_unboxed_recursion_e0901(self):
        self.build_and_run(
            "async_boxed_recursion",
            """module main;
import std::task::erased;

async fn sum_down(n: i32): i32 {
    if (n <= 0) {
        return 0;
    }
    return n + await erased::boxed(sum_down(n - 1));
}

async fn main(): i32 {
    let got = await sum_down(6);
    if (got != 21) { return 1; }
    return 0;
}
""",
            expected_exit=0,
        )

        self.check_reject(
            "async_unboxed_recursion_e0901",
            """module main;
import std::task;
async fn rec(n: i32): i32 {
    if (n <= 0) { return 0; }
    return n + await rec(n - 1);
}
fn main(): void {}
""",
            "E0901",
            "task::Operation",
        )

    def test_async_fn_main_variants(self):
        # void without explicit `import std::task;`
        self.build_and_run(
            "async_main_void",
            """module main;
async fn helper(): i32 => 7;
async fn main(): void {
    let v = await helper();
    discard v;
}
""",
            expected_exit=0,
        )

        # i32 return exit code
        self.build_and_run(
            "async_main_i32",
            """module main;
async fn helper(): i32 => 42;
async fn main(): i32 {
    return await helper();
}
""",
            expected_exit=42,
        )

        # u8 return exit code
        self.build_and_run(
            "async_main_u8",
            """module main;
async fn main(): u8 {
    return 7;
}
""",
            expected_exit=7,
        )

        # failing async main ok and err (with owned error implementing fmt::Describe)
        self.build_and_run(
            "async_main_fails_ok",
            """module main;
import std::fmt;
import std::string::StringView;
pub enum AppErr impl fmt::Describe { Boom }
pub fn AppErr.description(self: &Self): StringView => "async-boom";
async fn main(): i32 fails AppErr {
    return ok(9);
}
""",
            expected_exit=9,
        )
        run_err = self.build_and_run(
            "async_main_fails_err",
            """module main;
import std::fmt;
import std::string::StringView;
pub enum AppErr impl fmt::Describe { Boom }
pub fn AppErr.description(self: &Self): StringView => "async-boom";
async fn main(): void fails AppErr {
    return err(AppErr.Boom);
}
""",
            expected_exit=1,
        )
        self.assertIn("error: async-boom", run_err.stderr)

        # async gen fn main -> E0901
        self.check_reject(
            "async_gen_main_reject",
            """module main;
async gen fn main(): i32 { yield 1; return; }
""",
            "E0901",
        )


if __name__ == "__main__":
    if len(sys.argv) > 1:
        COMPILER = Path(sys.argv.pop(1)).resolve()
    unittest.main()
