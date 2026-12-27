"""Regression tests for Kiln Batch 6 Change Set B (Topic 02: 02A-02E, Topic 14: 14A-14D)."""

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
    exe = f"agni{EXE}"
    for build_dir in ("build-release", "build", "build-debug"):
        candidate = ROOT / build_dir / exe
        if candidate.is_file():
            return candidate.resolve()
    return (ROOT / "build-release" / exe).resolve()


if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
    COMPILER = Path(sys.argv.pop(1)).resolve()
else:
    COMPILER = _default_compiler()


class KilnBatch6EqTests(unittest.TestCase):
    def setUp(self) -> None:
        td = tempfile.TemporaryDirectory(prefix="kiln-batch6-eq-")
        self.addCleanup(td.cleanup)
        self.tmp = Path(td.name)
        self.env = dict(
            os.environ,
            AGNI_DAEMON="off",
            AGNI_STD_CACHE=str(self.tmp / "std-cache"),
            AGNI_COLOR="never",
        )

    def _write(self, rel: str, code: str) -> Path:
        path = self.tmp / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(code, encoding="utf-8")
        return path

    def _run(self, args: list[str], cwd: Path | None = None) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [str(COMPILER), *args],
            cwd=cwd or self.tmp,
            env=self.env,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=120,
        )

    def _check_json(self, src: Path, *extra: str) -> tuple[subprocess.CompletedProcess[str], dict]:
        res = self._run(["check", str(src), "--format", "json", *extra])
        data = json.loads(res.stdout) if res.stdout.strip().startswith("{") else {}
        return res, data

    def _build_and_run(self, src: Path, expect_exit: int = 0) -> subprocess.CompletedProcess[str]:
        exe = self.tmp / f"{src.stem}{EXE}"
        build = self._run(["build", str(src), "-o", str(exe), "--cache-root", str(self.tmp / "cache")])
        self.assertEqual(build.returncode, 0, msg=f"build failed:\n{build.stdout}\n{build.stderr}")
        run = subprocess.run(
            [str(exe)],
            cwd=self.tmp,
            env=self.env,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=60,
        )
        self.assertEqual(run.returncode, expect_exit, msg=f"run exit={run.returncode}:\n{run.stdout}\n{run.stderr}")
        return run

    # --- 02A: Optional Eq truth table and Option.contains ---

    def test_02a_optional_eq_truth_table_and_contains(self) -> None:
        src = self._write(
            "t02a_truth_table.agni",
            """module main;
import std::option;

struct NoEq {
    x: u32;
}

fn main(): i32 {
    let missing: u32? = null;
    let other_missing: u32? = null;
    let zero: u32? = 0;
    let zero2: u32? = 0;
    let one: u32? = 1;

    // 4-row truth table for == and !=
    if (!(missing == other_missing)) { return 1; }
    if (missing != other_missing) { return 2; }
    if (missing == one) { return 3; }
    if (!(missing != one)) { return 4; }
    if (one == missing) { return 5; }
    if (!(one != missing)) { return 6; }
    if (!(zero == zero2)) { return 7; }
    if (zero != zero2) { return 8; }
    if (zero == one) { return 9; }
    if (!(zero != one)) { return 10; }

    // 0 vs null
    if (zero == missing) { return 11; }
    if (!(zero != missing)) { return 12; }
    if (missing == zero) { return 13; }
    if (!(missing != zero)) { return 14; }
    if (zero == null) { return 15; }
    if (!(zero != null)) { return 16; }
    if (!(missing == null)) { return 17; }
    if (missing != null) { return 18; }

    // Non-comparable struct still allows == null and null != a
    let a: NoEq? = NoEq { x: 7 };
    let b: NoEq? = null;
    if (a == null) { return 19; }
    if (!(null != a)) { return 20; }
    if (null == a) { return 21; }
    if (!(a != null)) { return 22; }
    if (!(b == null)) { return 23; }
    if (null != b) { return 24; }
    if (!(null == b)) { return 25; }
    if (b != null) { return 26; }

    // Option.contains(&val)
    let v0: u32 = 0;
    let v1: u32 = 1;
    if (!zero.contains(&v0)) { return 27; }
    if (zero.contains(&v1)) { return 28; }
    if (missing.contains(&v0)) { return 29; }
    if (missing.contains(&v1)) { return 30; }
    if (!one.contains(&v1)) { return 31; }
    if (one.contains(&v0)) { return 32; }

    return 0;
}
""",
        )
        self._build_and_run(src)

    # --- 02B: Call counts, owning payloads (borrowed), evaluation order ---

    def test_02b_optional_eq_call_counts_owning_and_eval_order(self) -> None:
        src = self._write(
            "t02b_counts_owning_order.agni",
            """module main;
import std::cell::Cell;
import std::collection::ArrayList;
import std::ops;
import std::option;
import std::string::String;

thread_local static CALLS: Cell<u32> = Cell::new(0);
thread_local static LOG: Cell<u32> = Cell::new(0);

struct Counted: ops::Eq {
    v: u32;
}

fn Counted.eq(other: &Self): bool {
    CALLS.set(CALLS.get() + 1);
    return self.v == other.v;
}

fn make_opt<T>(val: T, present: bool, tag: u32): T? {
    LOG.set(LOG.get() * 10 + tag);
    if (present) {
        return val;
    }
    return null;
}

fn main(): i32 {
    let none_a: Counted? = null;
    let none_b: Counted? = null;
    let c1: Counted? = Counted { v: 1 };
    let c1b: Counted? = Counted { v: 1 };
    let c2: Counted? = Counted { v: 2 };

    // Call counts: 0 / 0 / 0 / 1 across the 4 truth-table rows
    CALLS.set(0);
    if (!(none_a == none_b)) { return 1; }
    if (CALLS.get() != 0) { return 2; }

    CALLS.set(0);
    if (none_a == c1) { return 3; }
    if (CALLS.get() != 0) { return 4; }

    CALLS.set(0);
    if (c1 == none_a) { return 5; }
    if (CALLS.get() != 0) { return 6; }

    CALLS.set(0);
    if (!(c1 == c1b)) { return 7; }
    if (CALLS.get() != 1) { return 8; }

    CALLS.set(0);
    if (c1 == c2) { return 9; }
    if (CALLS.get() != 1) { return 10; }

    CALLS.set(0);
    if (!(c1 != c2)) { return 11; }
    if (CALLS.get() != 1) { return 12; }

    // Owning (non-Copy) payload: String?
    let s1: String? = String::from("alpha");
    let s2: String? = String::from("alpha");
    let s3: String? = String::from("beta");
    let smiss: String? = null;
    let needle = String::from("alpha");

    if (!(s1 == s2)) { return 13; }
    if (s1 != s2) { return 14; }
    if (s1 == s3) { return 15; }
    if (!(s1 != s3)) { return 16; }
    if (s1 == smiss) { return 17; }
    if (!(smiss == smiss)) { return 18; }
    if (!s1.contains(&needle)) { return 19; }
    if (s3.contains(&needle)) { return 20; }
    if (smiss.contains(&needle)) { return 21; }

    // Still usable afterwards (borrowed, not moved)
    if let v = &s1 {
        if (v.len() != 5) { return 22; }
    } else {
        return 23;
    }
    if let v = &s2 {
        if (v.view() != "alpha") { return 24; }
    } else {
        return 25;
    }
    if let v = &s3 {
        if (v.view() != "beta") { return 26; }
    } else {
        return 27;
    }
    if (needle.len() != 5) { return 28; }

    // Owning (non-Copy) payload: ArrayList<u32>?
    var a1 = ArrayList<u32>::new();
    a1.push(10);
    a1.push(20);
    var a2 = ArrayList<u32>::new();
    a2.push(10);
    a2.push(20);
    var a3 = ArrayList<u32>::new();
    a3.push(10);
    var target = ArrayList<u32>::new();
    target.push(10);
    target.push(20);

    let oa1: ArrayList<u32>? = move a1;
    let oa2: ArrayList<u32>? = move a2;
    let oa3: ArrayList<u32>? = move a3;
    let om: ArrayList<u32>? = null;
    if (!(oa1 == oa2)) { return 29; }
    if (oa1 == oa3) { return 30; }
    if (!(oa1 != oa3)) { return 31; }
    if (oa1 == om) { return 32; }
    if (!oa1.contains(&target)) { return 33; }
    if (oa3.contains(&target)) { return 34; }
    if let lv = &oa1 {
        if (lv.len() != 2) { return 35; }
    } else {
        return 36;
    }

    // Eval order: left before right, BOTH execute even when left returns null
    let u1: u32 = 5;
    let u2: u32 = 5;
    LOG.set(0);
    if (make_opt(u1, false, 1) == make_opt(u2, true, 2)) { return 37; }
    if (LOG.get() != 12) { return 38; }

    LOG.set(0);
    if (make_opt(u1, false, 3) != make_opt(u2, false, 4)) { return 39; }
    if (LOG.get() != 34) { return 40; }

    let cv1 = Counted { v: 9 };
    let cv2 = Counted { v: 9 };
    LOG.set(0);
    CALLS.set(0);
    if (make_opt(cv1, false, 5) == make_opt(cv2, true, 6)) { return 41; }
    if (LOG.get() != 56) { return 42; }
    if (CALLS.get() != 0) { return 43; }

    LOG.set(0);
    CALLS.set(0);
    if (!(make_opt(cv1, true, 7) == make_opt(cv2, true, 8))) { return 44; }
    if (LOG.get() != 78) { return 45; }
    if (CALLS.get() != 1) { return 46; }

    return 0;
}
""",
        )
        self._build_and_run(src)

    # --- 02C: Derived, generic, direct .eq, cross-module, and negative ---

    def test_02c_optional_eq_derived_generic_direct_and_invalidation(self) -> None:
        self._write(
            "impact_mod.agni",
            """module impact_mod;
import std::ops;

pub struct Id: ops::Eq, Copy {
    pub v: u32;
}

pub struct Impact: ops::Eq {
    pub id: Id?;
}
""",
        )
        pos = self._write(
            "t02c_pos.agni",
            """module main;
import impact_mod::{Id, Impact};
import std::ops;

fn same<T: ops::Eq>(a: &T, b: &T): bool {
    return *a == *b;
}

fn main(): i32 {
    let a = Impact { id: Id { v: 42 } };
    let b = Impact { id: Id { v: 42 } };
    let c = Impact { id: Id { v: 99 } };
    let n1 = Impact { id: null };
    let n2 = Impact { id: null };

    if (!(a == b)) { return 1; }
    if (a != b) { return 2; }
    if (a == c) { return 3; }
    if (!(a != c)) { return 4; }
    if (a == n1) { return 5; }
    if (!(n1 == n2)) { return 6; }

    // Direct .eq(&b)
    if (!a.eq(&b)) { return 7; }
    if (a.eq(&c)) { return 8; }
    if (a.eq(&n1)) { return 9; }
    if (!n1.eq(&n2)) { return 10; }

    // Generic bound T: ops::Eq
    if (!same(&a, &b)) { return 11; }
    if (same(&a, &c)) { return 12; }
    if (same(&a, &n1)) { return 13; }
    if (!same(&n1, &n2)) { return 14; }

    return 0;
}
""",
        )
        self._build_and_run(pos)

        bad = self._write(
            "t02c_bad_derive.agni",
            """module main;
import std::ops;

struct NoEq {
    pub x: u32;
}

struct BadImpact: ops::Eq {
    pub id: NoEq?;
}

fn main(): i32 {
    let a = BadImpact { id: null };
    let b = BadImpact { id: null };
    return if (a == b) { 0 } else { 1 };
}
""",
        )
        res, _ = self._check_json(bad)
        self.assertNotEqual(res.returncode, 0, msg="deriving ops::Eq with NoEq? field must be rejected")

    # --- 02D: Mixed opt/raw, unconstrained generic, borrowed StringView?, NaN ---

    def test_02d_optional_eq_mixed_nan_borrowed_unconstrained(self) -> None:
        for name, expr in [
            ("opt_eq_raw", "opt == raw"),
            ("raw_eq_opt", "raw == opt"),
        ]:
            with self.subTest(case=name):
                src = self._write(
                    f"t02d_{name}.agni",
                    f"""module main;
fn main(): i32 {{
    let opt: u32? = 1;
    let raw: u32 = 1;
    return if ({expr}) {{ 0 }} else {{ 1 }};
}}
""",
                )
                res, data = self._check_json(src)
                self.assertNotEqual(res.returncode, 0, msg=f"{name} must be rejected")
                e0102 = [d for d in data.get("diagnostics", []) if d.get("code") == "E0102"]
                self.assertTrue(e0102, msg=f"{name} expected E0102, got: {data}")
                combined = (res.stdout + res.stderr).lower()
                self.assertTrue(
                    "contains" in combined or "if let" in combined,
                    msg=f"{name} expected contains/if let guidance, got:\n{res.stdout}\n{res.stderr}",
                )
                self.assertNotIn("?? 0", combined, msg=f"{name} must not suggest ?? 0:\n{res.stdout}\n{res.stderr}")

        unconstrained = self._write(
            "t02d_unconstrained.agni",
            """module main;
fn f<T>(a: T?, b: T?): bool {
    return a == b;
}
fn main(): i32 {
    let x: u32? = 1;
    let y: u32? = 1;
    return if (f(x, y)) { 0 } else { 1 };
}
""",
        )
        res_u, _ = self._check_json(unconstrained)
        self.assertNotEqual(res_u.returncode, 0, msg="unconstrained generic T? == T? must be rejected")

        pos = self._write(
            "t02d_borrowed_and_nan.agni",
            """module main;
import std::ops;
import std::string::StringView;

fn main(): i32 {
    // Borrowed payload StringView?
    let sv1: StringView? = "hello";
    let sv2: StringView? = "hello";
    let sv3: StringView? = "world";
    let sv_none: StringView? = null;
    if (!(sv1 == sv2)) { return 1; }
    if (sv1 != sv2) { return 2; }
    if (sv1 == sv3) { return 3; }
    if (!(sv1 != sv3)) { return 4; }
    if (sv1 == sv_none) { return 5; }
    if (!(sv_none == sv_none)) { return 6; }

    // f64? NaN semantics
    let zero: f64 = 0.0;
    let nan: f64 = zero / zero;
    let nan_opt: f64? = nan;
    let null_opt: f64? = null;
    if (nan_opt == nan_opt) { return 7; }
    if (!(nan_opt != nan_opt)) { return 8; }
    if (!(null_opt == null_opt)) { return 9; }
    if (null_opt != null_opt) { return 10; }
    if (nan_opt == null_opt) { return 11; }
    if (!(nan_opt != null_opt)) { return 12; }

    return 0;
}
""",
        )
        self._build_and_run(pos)

    # --- 02E: Optional Eq works identically with and without `import std::option;` ---

    def test_02e_optional_eq_without_and_with_std_option_import(self) -> None:
        for label, imp in [("without_import", ""), ("with_import", "import std::option;\n")]:
            with self.subTest(case=label):
                src = self._write(
                    f"t02e_{label}.agni",
                    f"""module main;
import std::ops;
{imp}
fn main(): i32 {{
    let a: u32? = 7;
    let b: u32? = 7;
    let c: u32? = 8;
    let n: u32? = null;
    if (!(a == b)) {{ return 1; }}
    if (a != b) {{ return 2; }}
    if (a == c) {{ return 3; }}
    if (!(a != c)) {{ return 4; }}
    if (a == n) {{ return 5; }}
    if (!(n == n)) {{ return 6; }}
    return 0;
}}
""",
                )
                self._build_and_run(src)

    # --- 14A: Legacy Slice.eq method compatibility ---

    def test_14a_slice_legacy_eq_method_compatibility(self) -> None:
        src = self._write(
            "t14a_legacy_slice_eq.agni",
            """module main;
import std::ops;
import std::slice;
import std::string::StringView;

struct Item: ops::Eq {
    id: u32;
}

fn slice_eq_helper<ref T: ops::Eq>(a: Slice<T>, b: Slice<T>): bool {
    return a.eq(b);
}

fn main(): i32 {
    let arr1: u32[3] = [1, 2, 3];
    let arr2: u32[3] = [1, 2, 3];
    let arr3: u32[3] = [1, 2, 4];
    let s1: Slice<u32> = &arr1;
    let s2: Slice<u32> = &arr2;
    let s3: Slice<u32> = &arr3;

    // Slice<u32>.eq
    if (!s1.eq(s2)) { return 1; }
    if (s1.eq(s3)) { return 2; }
    if (s1.eq(s1[0..2])) { return 3; }

    // Fixed-array auto-view arr.eq(s)
    if (!arr1.eq(s2)) { return 4; }
    if (arr1.eq(s3)) { return 5; }

    // Slice<StringView>.eq
    let names1: StringView[2] = ["alpha", "beta"];
    let names2: StringView[2] = ["alpha", "beta"];
    let names3: StringView[2] = ["alpha", "gamma"];
    let ns1: Slice<StringView> = &names1;
    let ns2: Slice<StringView> = &names2;
    let ns3: Slice<StringView> = &names3;
    if (!ns1.eq(ns2)) { return 6; }
    if (ns1.eq(ns3)) { return 7; }

    // Custom ops::Eq struct slice
    let items1: Item[2] = [Item { id: 1 }, Item { id: 2 }];
    let items2: Item[2] = [Item { id: 1 }, Item { id: 2 }];
    let items3: Item[2] = [Item { id: 1 }, Item { id: 9 }];
    let is1: Slice<Item> = &items1;
    let is2: Slice<Item> = &items2;
    let is3: Slice<Item> = &items3;
    if (!is1.eq(is2)) { return 8; }
    if (is1.eq(is3)) { return 9; }

    // Generic helper
    if (!slice_eq_helper(s1, s2)) { return 10; }
    if (slice_eq_helper(s1, s3)) { return 11; }
    if (!slice_eq_helper(is1, is2)) { return 12; }
    if (slice_eq_helper(ns1, ns3)) { return 13; }

    return 0;
}
""",
        )
        self._build_and_run(src)

    # --- 14B: Slice == / != operator, empty slices, generic, derived ref struct ---

    def test_14b_slice_eq_operator_generic_and_derived(self) -> None:
        src = self._write(
            "t14b_slice_op_generic_derived.agni",
            """module main;
import std::ops;
import std::slice;

ref struct SpanHolder: ops::Eq {
    items: Slice<u32>;
}

fn same_op<ref T: ops::Eq>(a: &T, b: &T): bool {
    return *a == *b;
}

fn same_eq<ref T: ops::Eq>(a: &T, b: &T): bool {
    return a.eq(b);
}

fn main(): i32 {
    let a: u32[3] = [10, 20, 30];
    let b: u32[3] = [10, 20, 30];
    let c: u32[3] = [10, 20, 31];
    let s1: Slice<u32> = &a;
    let s2: Slice<u32> = &b;
    let s3: Slice<u32> = &c;

    if (!(s1 == s2)) { return 1; }
    if (s1 != s2) { return 2; }
    if (s1 == s3) { return 3; }
    if (!(s1 != s3)) { return 4; }

    // Empty slices
    let empty_arr: u32[0] = [];
    let empty_slice: Slice<u32> = &empty_arr;
    let empty_s2: Slice<u32> = slice::empty();
    if (!(empty_slice == empty_s2)) { return 5; }
    if (!(slice::empty<u32>() == empty_slice)) { return 5; }
    if (empty_slice != empty_s2) { return 6; }
    let empty_s: Slice<u32> = slice::empty();
    if (!(empty_s == empty_slice)) { return 7; }
    if (empty_s == s1) { return 8; }

    // Generic <ref T: ops::Eq> with both == and .eq
    if (!same_op(&s1, &s2)) { return 9; }
    if (same_op(&s1, &s3)) { return 10; }
    if (!same_eq(&s1, &s2)) { return 11; }
    if (same_eq(&s1, &s3)) { return 12; }

    // ref struct deriving ops::Eq with Slice<u32> field
    let h1 = SpanHolder { items: s1 };
    let h2 = SpanHolder { items: s2 };
    let h3 = SpanHolder { items: s3 };
    if (!(h1 == h2)) { return 13; }
    if (h1 != h2) { return 14; }
    if (h1 == h3) { return 15; }
    if (!(h1 != h3)) { return 16; }
    if (!h1.eq(&h2)) { return 17; }
    if (h1.eq(&h3)) { return 18; }

    return 0;
}
""",
        )
        self._build_and_run(src)

    # --- 14C: Short-circuit order, element comparison counts, and NaN ---

    def test_14c_slice_eq_order_counts_and_nan(self) -> None:
        src = self._write(
            "t14c_counts_and_nan.agni",
            """module main;
import std::cell::Cell;
import std::ops;
import std::slice;

thread_local static CALLS: Cell<u32> = Cell::new(0);

struct Counted: ops::Eq {
    v: u32;
}

fn Counted.eq(other: &Self): bool {
    CALLS.set(CALLS.get() + 1);
    return self.v == other.v;
}

fn main(): i32 {
    let a2: Counted[2] = [Counted { v: 1 }, Counted { v: 2 }];
    let a3: Counted[3] = [Counted { v: 1 }, Counted { v: 2 }, Counted { v: 3 }];
    let b3_first: Counted[3] = [Counted { v: 9 }, Counted { v: 2 }, Counted { v: 3 }];
    let b3_last: Counted[3] = [Counted { v: 1 }, Counted { v: 2 }, Counted { v: 9 }];
    let b3_same: Counted[3] = [Counted { v: 1 }, Counted { v: 2 }, Counted { v: 3 }];

    let s2: Slice<Counted> = &a2;
    let s3: Slice<Counted> = &a3;
    let sf: Slice<Counted> = &b3_first;
    let sl: Slice<Counted> = &b3_last;
    let ss: Slice<Counted> = &b3_same;

    // Length mismatch -> 0 element comparisons
    CALLS.set(0);
    if (s2 == s3) { return 1; }
    if (CALLS.get() != 0) { return 2; }

    // First-element mismatch -> 1 element comparison
    CALLS.set(0);
    if (s3 == sf) { return 3; }
    if (CALLS.get() != 1) { return 4; }

    // Last-element mismatch -> N element comparisons (3)
    CALLS.set(0);
    if (s3 == sl) { return 5; }
    if (CALLS.get() != 3) { return 6; }

    // Equal -> N element comparisons (3)
    CALLS.set(0);
    if (!(s3 == ss)) { return 7; }
    if (CALLS.get() != 3) { return 8; }

    // Same-storage slice containing NaN
    let z: f64 = 0.0;
    let nan: f64 = z / z;
    let fs: f64[2] = [1.0, nan];
    let fslice: Slice<f64> = &fs;
    if (fslice == fslice) { return 9; }
    if (!(fslice != fslice)) { return 10; }

    return 0;
}
""",
        )
        self._build_and_run(src)

    # --- 14D: Slice equality negatives ---

    def test_14d_slice_eq_negatives(self) -> None:
        cases = [
            (
                "mismatched_elem_types",
                """module main;
import std::slice;
fn main(): i32 {
    let a: u32[2] = [1, 2];
    let b: i32[2] = [1, 2];
    let sa: Slice<u32> = &a;
    let sb: Slice<i32> = &b;
    return if (sa == sb) { 0 } else { 1 };
}
""",
            ),
            (
                "non_eq_elem",
                """module main;
import std::slice;
struct NoEq { x: u32; }
fn main(): i32 {
    let a: NoEq[1] = [NoEq { x: 1 }];
    let b: NoEq[1] = [NoEq { x: 1 }];
    let sa: Slice<NoEq> = &a;
    let sb: Slice<NoEq> = &b;
    return if (sa == sb) { 0 } else { 1 };
}
""",
            ),
            (
                "slice_mut_eq",
                """module main;
import std::slice;
fn main(): i32 {
    var a: u32[2] = [1, 2];
    var b: u32[2] = [1, 2];
    let sa: SliceMut<u32> = &mut a;
    let sb: SliceMut<u32> = &mut b;
    return if (sa == sb) { 0 } else { 1 };
}
""",
            ),
        ]
        for name, code in cases:
            with self.subTest(case=name):
                src = self._write(f"t14d_{name}.agni", code)
                res, _ = self._check_json(src)
                self.assertNotEqual(res.returncode, 0, msg=f"{name} must be rejected")


if __name__ == "__main__":
    unittest.main()
