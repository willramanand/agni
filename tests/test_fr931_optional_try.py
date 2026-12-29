import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
AGNI = Path(os.environ.get("AGNI_BIN", ROOT / "build-release" / ("agni.exe" if sys.platform == "win32" else "agni")))


def run_agni(args: list[str], cwd: Path | None = None, input_text: str | None = None, env: dict[str, str] | None = None) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [str(AGNI), *args],
        cwd=cwd,
        input=input_text,
        env=env,
        capture_output=True,
        text=True,
        check=False,
    )


class Fr931OptionalTryTests(unittest.TestCase):
    def build_and_run(self, source: str, opt_level: int | None = None) -> int:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            src = root / "prog.agni"
            exe = root / ("prog.exe" if os.name == "nt" else "prog")
            src.write_text(source, encoding="utf-8")
            cmd = ["build", str(src), "-o", str(exe)]
            if opt_level is not None:
                cmd.extend(["--release", f"--opt-level={opt_level}"])
            r = run_agni(cmd, cwd=root)
            self.assertEqual(r.returncode, 0, f"build failed (opt={opt_level}):\n{r.stderr}\n{r.stdout}")
            rr = subprocess.run([str(exe)], cwd=root, capture_output=True, text=True, check=False)
            return rr.returncode

    def check_json(self, source: str) -> tuple[int, dict]:
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "prog.agni"
            src.write_text(source, encoding="utf-8")
            r = run_agni(["check", str(src), "--format", "json"])
            return r.returncode, json.loads(r.stdout)

    def test_p01_spec_acceptance_and_present_zero_false(self) -> None:
        src = """
module examples::optional_try;

fn add(a: i32, b: i32): i32 {
    return a + b;
}

fn combine(a: i32?, b: i32?): i32? {
    return add(try a, try b);
}

fn is_positive(input: i32?): bool? {
    let n = try input;
    return n > 0;
}

fn keep_zero(v: i32?): i32? {
    let x = try v;
    return x;
}

fn keep_false(v: bool?): bool? {
    let b = try v;
    return b;
}

fn main(): i32 {
    assert((combine(20, 22) ?? -1) == 42);
    assert(combine(null, 22) == null);
    assert(combine(20, null) == null);
    assert(combine(null, null) == null);
    assert((is_positive(42) ?? false) == true);
    assert((is_positive(-1) ?? true) == false);
    assert(is_positive(null) == null);
    let typed_null: i32? = null;
    assert(keep_zero(typed_null) == null);
    assert(keep_zero(0) != null);
    assert((keep_zero(0) ?? 99) == 0);
    assert(keep_false(false) != null);
    assert((keep_false(false) ?? true) == false);

    let a = combine(20, 22) ?? 0;
    let b = combine(null, 22) ?? 0;
    let c = combine(20, null) ?? 0;
    let d = is_positive(42) ?? false;
    if (!d) { return 1; }
    return a + b + c;
}
"""
        self.assertEqual(self.build_and_run(src), 42)
        self.assertEqual(self.build_and_run(src, opt_level=2), 42)

    def test_p02_family_matrix_rejections(self) -> None:
        cases = [
            ("opt_in_plain", "fn f(a: i32?): i32 { return try a; }", "E0302"),
            ("opt_in_void", "fn f(a: i32?) { let x = try a; discard x; }", "E0302"),
            ("opt_in_result", "enum E { bad } fn f(a: i32?): i32 fails E { return ok(try a); }", "E0302"),
            ("opt_in_opt_result", "enum E { bad } fn f(a: i32?): i32? fails E { return ok(try a); }", "E0302"),
            ("result_in_opt", "enum E { bad } fn g(): i32 fails E { return err(.bad); } fn f(): i32? { return try g(); }", "E0302"),
            ("plain_in_opt", "fn f(a: i32): i32? { return try a; }", "E0302"),
            ("ref_to_opt_storage", "fn f(a: &(i32?)): i32? { return try a; }", "E0302"),
            ("mut_ref_to_opt_storage", "fn f(a: &mut (i32?)): i32? { return try a; }", "E0302"),
            ("bare_null", "fn f(): i32? { return try null; }", "E0302"),
            ("try_new_in_opt", "struct S { x: i32; } fn f(): (own S)? { return try new S { x: 1 }; }", "E0302"),
            ("try_in_defer", "fn f(a: i32?): i32? { defer { discard try a; } return 1; }", "E0303"),
        ]
        for name, body, want_code in cases:
            with self.subTest(case=name):
                src = f"module p02_{name};\n{body}\nfn main() {{}}\n"
                rc, data = self.check_json(src)
                self.assertEqual(rc, 1, f"{name}: expected reject, got {data}")
                codes = [d["code"] for d in data.get("diagnostics", [])]
                self.assertIn(want_code, codes, f"{name}: expected {want_code}, got {data}")

    def test_p04_p05_p08_order_guard_cleanup_and_defers(self) -> None:
        src = """
module p04_p08_trace;
import std::atomic::Atomic;

static TRACE: Atomic<i64> = Atomic<i64>::new(0);

fn record(digit: i64) {
    let cur = TRACE.load();
    TRACE.store(cur * 10 + digit);
}

struct Guard {
    id: i64;
}

drop fn Guard(self: &mut Guard) {
    record(self.id);
}

fn make_guard(): Guard {
    record(1);
    return Guard { id: 9 };
}

fn lookup(present: bool): i32? {
    record(2);
    return if (present) { 10 } else { null };
}

fn later(): i32 {
    record(3);
    return 5;
}

fn use_vals(g: Guard, a: i32, b: i32): i32 {
    record(4);
    discard move g;
    return a + b;
}

fn run_case(present: bool): i32? {
    defer { record(7); }
    defer { record(8); }
    let out = use_vals(make_guard(), try lookup(present), later());
    return out;
}

struct Owned {
    val: i32;
}

drop fn Owned(self: &mut Owned) {
    record(6);
}

fn unwrap_moved(slot: Owned?): i32? {
    let o = try (move slot);
    return o.val;
}

fn main(): i32 {
    // Absent case: make_guard(1), lookup(2), guard drop(9), defer2(8), defer1(7). NO later(3) or use(4)!
    TRACE.store(0);
    assert(run_case(false) == null);
    assert(TRACE.load() == 12987);

    // Present case: make_guard(1), lookup(2), later(3), use_vals(4), guard drop(9), defer2(8), defer1(7)!
    TRACE.store(0);
    assert((run_case(true) ?? -1) == 15);
    assert(TRACE.load() == 1234987);

    // Noncopyable optional place moved explicitly (drops once on present, zero times on null):
    TRACE.store(0);
    assert((unwrap_moved(Owned { val: 7 }) ?? 0) == 7);
    assert(TRACE.load() == 6);
    TRACE.store(0);
    assert(unwrap_moved(null) == null);
    assert(TRACE.load() == 0);
    return 0;
}
"""
        self.assertEqual(self.build_and_run(src), 0)
        self.assertEqual(self.build_and_run(src, opt_level=2), 0)

    def test_p05_p06_p07_ownership_loans_and_linear_rejection(self) -> None:
        # 1. Missing explicit move on noncopyable optional local -> E0205
        src_move = """
module p05_nomove;
struct Owned { x: i32; }
drop fn Owned(self: &mut Owned) {}
fn f(slot: Owned?): i32? {
    let o = try slot;
    return o.x;
}
fn main() {}
"""
        rc, data = self.check_json(src_move)
        self.assertEqual(rc, 1, data)
        self.assertIn("E0205", [d["code"] for d in data["diagnostics"]], data)

        # 2. Live linear value MUST be rejected with E0208 when optional try may be absent!
        src_linear = """
module p07_linear;
linear struct Token { id: i32; }
fn consume(t: Token) { let _x = t.id; discard _x; }
fn f(opt: i32?): i32? {
    let tok = Token { id: 1 };
    let v = try opt;
    consume(move tok);
    return v;
}
fn main() {}
"""
        rc, data = self.check_json(src_linear)
        self.assertEqual(rc, 1, data)
        self.assertIn("E0208", [d["code"] for d in data["diagnostics"]], data)

        # 3. Unhandled Result in local before optional try -> E0301
        src_res = """
module p07_result;
enum E { fail }
fn fallible(): i32 fails E { return ok(1); }
fn f(opt: i32?): i32? {
    let r = fallible();
    let v = try opt;
    match r { ok(_) => {}, err(_) => {}, }
    return v;
}
fn main() {}
"""
        rc, data = self.check_json(src_res)
        self.assertEqual(rc, 1, data)
        self.assertIn("E0301", [d["code"] for d in data["diagnostics"]], data)

        # 4. Escaping borrow through optional ref -> E0204
        src_escape = """
module p06_escape;
fn make_ref(flag: bool, x: &i32): &i32? {
    return if (flag) { x } else { null };
}
fn f(flag: bool): &i32? {
    let local = 5;
    let r = try make_ref(flag, &local);
    return r;
}
fn main() {}
"""
        rc, data = self.check_json(src_escape)
        self.assertEqual(rc, 1, data)
        self.assertIn("E0204", [d["code"] for d in data["diagnostics"]], data)

    def test_p09_p10_cross_layout_niche_tagged_and_async(self) -> None:
        src = """
module p09_p10;
import std::task;

struct Big {
    a: i64;
    b: i64;
    c: i64;
    d: i64;
}

// Tagged (i32?) -> Niche (&i32?)
fn tagged_to_niche(idx: i32?, target: &i32): &i32? from target {
    let n = try idx;
    if (n > 0) {
        return target;
    }
    return null;
}

// Niche (&i32?) -> Tagged (Big?)
fn niche_to_tagged(p: &i32?): Big? {
    let r = try p;
    let v = (*r) as i64;
    return Big { a: v, b: v + 1, c: v + 2, d: v + 3 };
}

// Generic inference with expected payload
fn passthrough<T: Copy>(x: T?): T? {
    return x;
}

fn inferred(x: i32?): i32? {
    let v: i32 = try passthrough(x);
    return v + 1;
}

// Async try await
async fn fetch(present: bool): i32? {
    return if (present) { 21 } else { null };
}

async fn double_fetch(present: bool): i32? {
    let a = try await fetch(present);
    let b = try await fetch(true);
    return a + b;
}

fn main(): i32 {
    let x = 10;
    assert(tagged_to_niche(null, &x) == null);
    let nr = tagged_to_niche(1, &x);
    assert(nr != null);
    let big_none = niche_to_tagged(null);
    assert(big_none == null);
    let big_some = niche_to_tagged(&x);
    assert(big_some != null);
    if let b = big_some {
        assert(b.a == 10 && b.d == 13);
    }
    assert((inferred(5) ?? 0) == 6);
    assert(inferred(null) == null);

    assert(task::block_on(double_fetch(false)) == null);
    assert((task::block_on(double_fetch(true)) ?? 0) == 42);
    return 0;
}
"""
        self.assertEqual(self.build_and_run(src), 0)
        self.assertEqual(self.build_and_run(src, opt_level=2), 0)

    def test_joint_fr930_fr931_consumer_fixture(self) -> None:
        src = """
module examples::grouped_lookup;
import std::string::StringView;

fn classify(kind: StringView, width: i32?): i32? {
    return match kind {
        "VEC4" | "MAT2" => 4 * (try width),
        "SCALAR" => 1,
        _ => 0,
    };
}

fn main(): i32 {
    assert((classify("VEC4", 3) ?? -1) == 12);
    assert((classify("MAT2", 3) ?? -1) == 12);
    assert((classify("VEC4", 0) ?? -1) == 0);
    assert(classify("VEC4", 0) != null);
    assert(classify("VEC4", null) == null);
    assert(classify("MAT2", null) == null);
    assert((classify("SCALAR", null) ?? -1) == 1);
    assert((classify("OTHER", null) ?? -1) == 0);
    return 0;
}
"""
        self.assertEqual(self.build_and_run(src), 0)
        self.assertEqual(self.build_and_run(src, opt_level=2), 0)


if __name__ == "__main__":
    unittest.main()
