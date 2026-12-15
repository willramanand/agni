import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
COMPILER = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else ROOT / "build-release" / "agnic.exe"


class Phase4CallablesCleanupTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="l78_l711_ldx4_")
        self.root = Path(self.tmp.name)

    def tearDown(self):
        self.tmp.cleanup()

    def invoke(self, *args):
        return subprocess.run(
            [str(COMPILER), *args],
            cwd=str(self.root),
            capture_output=True,
            text=True,
            encoding="utf-8",
            timeout=120,
        )

    def build_and_run(self, name: str, source: str, extra_args=()):
        src = self.root / f"{name}.agni"
        exe = self.root / f"{name}.exe"
        src.write_text(source, encoding="utf-8")
        cache = self.root / f"cache_{name}"
        res = self.invoke("build", str(src), "-o", str(exe), "--cache-root", str(cache), *extra_args)
        self.assertEqual(res.returncode, 0, (name, res.stdout, res.stderr))
        run = subprocess.run([str(exe)], cwd=str(self.root), capture_output=True, text=True, timeout=60)
        self.assertEqual(run.returncode, 0, (name, run.stdout, run.stderr))
        return res, cache

    def check_reject(self, name: str, source: str, expected_codes):
        src = self.root / f"{name}.agni"
        src.write_text(source, encoding="utf-8")
        res = self.invoke("check", "-j", "1", str(src), "--format", "json", "--cache-root", str(self.root / "cache"))
        self.assertNotEqual(res.returncode, 0, (name, res.stdout, res.stderr))
        report = json.loads(res.stdout)
        codes = [d["code"] for d in report["diagnostics"] if d["severity"] == "error"]
        self.assertTrue(any(c in expected_codes for c in codes), (name, expected_codes, report))
        return codes, report

    def test_l7_8_move_capture_inference(self):
        # M1: body moves (own value, own FnOnce, generic F: FnOnce) + M2: unmutated Copy in `new fn`.
        source = """module main;
import std::string::String;

struct InnerCopy {
    x: i32;
}

fn InnerCopy.get(self: &Self): i32 => self.x;

struct OuterCopy {
    inner: InnerCopy;
}

struct Payload {
    tag: i32;
}

fn take_payload(p: Payload): i32 => p.tag;

fn run_once<F: FnOnce(): i32>(f: F): i32 => f();

fn call_generic_once<F: FnOnce(): i32>(f: F): i32 {
    let g = fn(): i32 => f();
    return g();
}

fn main(): i32 {
    let p = Payload { tag: 11 };
    let c1 = fn() => take_payload(move p);
    assert(c1() == 11, "M1 move value without capture list");

    let s = String.from("abc");
    let once_owner: own FnOnce(): i32 = new fn(): i32 {
        let taken = move s;
        return taken.len() as i32;
    };
    assert(once_owner() == 3, "M1 inside new fn");

    let inner = Payload { tag: 22 };
    let o: own FnOnce(): i32 = new fn(): i32 => take_payload(move inner);
    let h = fn(): i32 => o();
    assert(h() == 22, "M1 calling captured own FnOnce");

    assert(call_generic_once(fn() => 33) == 33, "M1 calling captured F: FnOnce");

    let k: i32 = 10;
    let m: i32 = 4;
    let cb: own Fn(i32): i32 = new fn(x) => (x + k) * m;
    assert(cb(5) == 60, "M2 inferred copy capture in new fn");
    assert(k == 10 && m == 4, "outer copies remain usable");

    let nested = OuterCopy { inner: InnerCopy { x: 7 } };
    let nested_cb: own Fn(): i32 = new fn(): i32 => nested.inner.get();
    assert(nested_cb() == 7, "M2 immutable nested read in new fn");
    discard run_once(fn() => 1);
    return 0;
}
"""
        self.build_and_run("l7_8_valid", source)

        # E0201 note when outer variable is used after M1 inferred move capture.
        _, report = self.check_reject(
            "l7_8_e0201_after_move_capture",
            """module main;
import std::string::String;
fn sink(s: String) {}
fn main() {
    let s = String.from("hi");
    let f = fn() => sink(move s);
    sink(move s);
    discard f();
}
""",
            {"E0201"},
        )
        related_msgs = [r["message"] for d in report["diagnostics"] for r in d.get("related", [])]
        self.assertTrue(any("inferred move capture" in m for m in related_msgs), report)

        # Mutation of inferred copy in owning closure rejected (explicit `[move x]` works).
        self.check_reject(
            "l7_8_reject_mutating_inferred_copy",
            """module main;
fn main() {
    var count: i32 = 0;
    let f: own FnMut(): i32 = new fn() {
        count += 1;
        return count;
    };
    discard f;
}
""",
            {"E0207"},
        )

    def test_l7_11_consume_self(self):
        # Commit skips outer drop fn while dropping owned field once; error path runs outer drop fn (rollback).
        source = """module main;

struct Counts {
    outer_drops: i32;
    inner_drops: i32;
}

struct Inner {
    counts: Counts*;
}

drop fn Inner(self: &mut Inner) {
    unsafe {
        (*self.counts).inner_drops += 1;
    }
}

enum TxErr {
    aborted,
}

linear struct Txn {
    val: i32;
    counts: Counts*;
    buf: Inner;
}

drop fn Txn(self: &mut Txn) {
    unsafe {
        (*self.counts).outer_drops += 1;
    }
}

fn Txn.commit(self: Txn, fail: bool): i32 fails TxErr {
    if (fail) {
        return err(.aborted);
    }
    let out = self.val;
    consume self;
    return ok(out);
}

fn main(): i32 {
    var counts = Counts { outer_drops: 0, inner_drops: 0 };
    let p: Counts* = &raw mut counts;
    let t_ok = Txn { val: 42, counts: p, buf: Inner { counts: p } };
    let v = match (move t_ok).commit(false) {
        ok(x) => x,
        err(_) => -1,
    };
    assert(v == 42, "commit returned value");
    assert(counts.outer_drops == 0, "consume self skipped outer drop fn");
    assert(counts.inner_drops == 1, "owned field dropped once after consume self");

    let t_err = Txn { val: 9, counts: p, buf: Inner { counts: p } };
    let failed = match (move t_err).commit(true) {
        ok(_) => false,
        err(_) => true,
    };
    assert(failed, "rollback returned err");
    assert(counts.outer_drops == 1, "rollback ran outer drop fn");
    assert(counts.inner_drops == 2, "rollback dropped owned field once");
    return 0;
}
"""
        self.build_and_run("l7_11_valid", source)

        # Reject: borrowed receiver.
        self.check_reject(
            "l7_11_borrowed_receiver",
            """module main;
struct Tx { x: i32; }
fn Tx.finish(self: &mut Self) { consume self; }
fn main() {}
""",
            {"E0102"},
        )

        # Reject: consume self; in async fn (coroutine frame receiver).
        self.check_reject(
            "l7_11_async_fn_reject",
            """module main;
struct Tx { x: i32; }
drop fn Tx(self: &mut Tx) {}
async fn Tx.finish(self: Tx) {
    consume self;
}
fn main() {}
""",
            {"E0901"},
        )

        # Reject: later use of consumed self.
        self.check_reject(
            "l7_11_use_after_consume",
            """module main;
struct Tx { x: i32; }
drop fn Tx(self: &mut Tx) {}
fn Tx.finish(self: Tx): i32 {
    consume self;
    return self.x;
}
fn main() {}
""",
            {"E0201"},
        )

        # Reject: live loan on self at consume self;.
        self.check_reject(
            "l7_11_live_loan",
            """module main;
struct Tx { x: i32; }
drop fn Tx(self: &mut Tx) {}
fn read_i(p: &i32): i32 => *p;
fn Tx.finish(self: Tx): i32 {
    let r = &self.x;
    consume self;
    return read_i(r);
}
fn main() {}
""",
            {"E0202"},
        )

        # Reject: unconsumed linear field remaining.
        self.check_reject(
            "l7_11_unconsumed_linear_field",
            """module main;
linear struct Token { id: i32; }
struct Holder { tok: Token; }
fn Holder.finish(self: Holder) {
    consume self;
}
fn main() {}
""",
            {"E0208"},
        )

        # Reject: consume self; outside defining module.
        lib = self.root / "txmod.agni"
        lib.write_text(
            """module txmod;
pub linear struct ForeignTx { id: i32; }
drop fn ForeignTx(self: &mut ForeignTx) {}
""",
            encoding="utf-8",
        )
        self.check_reject(
            "l7_11_foreign_module",
            """module main;
import txmod::ForeignTx;
fn ForeignTx.finish(self: ForeignTx) {
    consume self;
}
fn main() {}
""",
            {"E0111", "E0208", "E0206"},
        )

    def test_ldx4_capture_free_own_fn_zero_alloc(self):
        source = """module main;
import std::collection::ArrayList;

fn add_five(x: i32): i32 => x + 5;

fn get_dynamic_ptr(): fn(i32): i32 {
    return add_five;
}

fn main(): i32 {
    var list = ArrayList<own FnMut(i32): i32>.new();
    let f_item: own Fn(i32): i32 = add_five;
    assert(f_item(10) == 15, "fn item to own Fn");

    let f_lit: own FnOnce(i32): i32 = fn(x) => x * 2;
    assert(f_lit(6) == 12, "capture-free closure literal to own FnOnce");

    list.push(add_five);
    list.push(fn(x) { return x + 1; });
    list.push(new fn [](x) => x + 2);
    list.push(get_dynamic_ptr());

    var sum: i32 = 0;
    for (cb in &mut list) {
        sum += cb(10);
    }
    // 15 + 11 + 12 + 15 = 53
    assert(sum == 53, "capture-free own FnMut callbacks");
    return 0;
}
"""
        # Build & run cleanly, AND verify emitted IR has ZERO crux_allocate for capture-free coercion
        # and uses null env pointer (`insertvalue ... ptr null, 0`).
        ir_src = self.root / "ldx4_ir_only.agni"
        ir_src.write_text(
            """module main;
fn inc(x: i32): i32 => x + 1;
pub fn make_item(): own Fn(i32): i32 => inc;
pub fn make_lit(): own FnMut(i32): i32 => fn(x) => x + 2;
pub fn make_new(): own FnOnce(i32): i32 => new fn [](x) => x + 3;
fn main(): i32 {
    let a = make_item();
    var b = make_lit();
    let c = make_new();
    return a(1) + b(2) + c(3) - 12;
}
""",
            encoding="utf-8",
        )
        ir_cache = self.root / "cache_ir"
        ir_exe = self.root / "ldx4_ir_only.exe"
        res_ir = self.invoke(
            "build", str(ir_src), "-o", str(ir_exe), "--emit-llvm", "--cache-root", str(ir_cache)
        )
        self.assertEqual(res_ir.returncode, 0, (res_ir.stdout, res_ir.stderr))
        run_ir = subprocess.run([str(ir_exe)], cwd=str(self.root), capture_output=True, text=True, timeout=60)
        self.assertEqual(run_ir.returncode, 0, (run_ir.stdout, run_ir.stderr))

        ir = "".join(p.read_text(encoding="utf-8") for p in ir_cache.rglob("*.ll"))
        self.assertIn("crux_fnstatic$", ir)
        self.assertNotRegex(ir, r"call .*@crux_allocate\(")
        self.assertRegex(ir, r"insertvalue \{ ptr, ptr \} poison, ptr null, 0")

        self.build_and_run("ldx4_all", source)


if __name__ == "__main__":
    if len(sys.argv) > 1:
        COMPILER = Path(sys.argv.pop(1)).resolve()
    unittest.main()
