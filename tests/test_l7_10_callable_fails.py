"""L7.10 Part 2 tests: `fails E` in callable types and std ArrayList `retain`/`sort_by`."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
STD_ROOT = ROOT / "stdlib"
EXE = ".exe" if os.name == "nt" else ""


def _resolve_compiler() -> Path:
    if len(sys.argv) > 1 and sys.argv[1] and not sys.argv[1].startswith("-"):
        return Path(sys.argv.pop(1)).resolve(strict=True)
    for build_dir in ("build-release", "build", "build-debug"):
        cand = ROOT / build_dir / f"agni{EXE}"
        if cand.is_file():
            return cand.resolve()
    raise RuntimeError("agni executable not found")


COMPILER = _resolve_compiler()


class L710CallableFailsTests(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory(prefix="l7-10-fails-")
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.env = dict(
            os.environ,
            AGNI_DAEMON="off",
            AGNI_STD_CACHE=str(self.root / "std-cache"),
        )

    def invoke(self, *args: str) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [str(COMPILER), *args],
            cwd=self.root,
            env=self.env,
            capture_output=True,
            text=True,
            encoding="utf-8",
            timeout=120,
        )

    def build_and_run(self, name: str, source: str, opt: str = "--opt-level=0") -> None:
        src = self.root / f"{name}.agni"
        exe = self.root / f"{name}_{opt.replace('=', '').replace('-', '')}{EXE}"
        src.write_text(source, encoding="utf-8")
        res = self.invoke(
            "build",
            str(src),
            opt,
            "-o",
            str(exe),
            "--std-root",
            str(STD_ROOT),
            "--cache-root",
            str(self.root / f"{name}_cache"),
            "--format",
            "json",
        )
        self.assertEqual(res.returncode, 0, (name, opt, res.stdout, res.stderr))
        run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, timeout=30)
        self.assertEqual(run.returncode, 0, (name, opt, run.returncode, run.stdout, run.stderr))

    def check_reject(self, name: str, source: str, code: str) -> None:
        src = self.root / f"{name}.agni"
        src.write_text(source, encoding="utf-8")
        res = self.invoke(
            "check",
            "-j",
            "1",
            str(src),
            "--std-root",
            str(STD_ROOT),
            "--cache-root",
            str(self.root / f"{name}_cache"),
            "--format",
            "json",
        )
        self.assertNotEqual(res.returncode, 0, (name, res.stdout, res.stderr))
        diags = [d for d in json.loads(res.stdout)["diagnostics"] if d["severity"] == "error"]
        self.assertTrue(any(d["code"] == code for d in diags), (name, code, diags))

    def test_callable_fails_fn_ptr_bounds_and_erased_o0_and_o2(self) -> None:
        program = """module main;
import std::fmt;
import std::string::StringView;

enum OpErr: fmt::Describe {
    negative,
    overflow,
}

fn OpErr.description(): StringView {
    return match *self {
        .negative => "negative",
        .overflow => "overflow",
    };
}

struct Token { val: i32; }

fn non_neg_id(x: i32): i32 fails OpErr {
    if (x < 0) {
        return err(OpErr::negative);
    }
    return ok(x);
}

fn checked_gen<T, E>(x: T, fail_if_err: bool, e: E): T fails E {
    if (fail_if_err) {
        return err(move e);
    }
    return ok(move x);
}

fn apply_ptr(f: fn(i32): i32 fails OpErr, x: i32): i32 fails OpErr {
    return ok(try f(x));
}

fn apply_fn<F: Fn(i32): i32 fails OpErr>(f: F, x: i32): i32 fails OpErr {
    return ok(try f(x));
}

fn apply_fnmut<F: FnMut(i32): i32 fails OpErr>(var f: F, x: i32): i32 fails OpErr {
    let a = try f(x);
    let b = try f(x + 1);
    return ok(a + b);
}

fn apply_fnonce<F: FnOnce(i32): i32 fails OpErr>(f: F, x: i32): i32 fails OpErr {
    return ok(try f(x));
}

fn apply_ref_fn(f: &Fn(i32): i32 fails OpErr, x: i32): i32 fails OpErr {
    return ok(try f(x));
}

fn apply_own_fnmut(var f: own FnMut(i32): i32 fails OpErr, x: i32): i32 fails OpErr {
    return ok(try f(x));
}

fn apply_own_fnonce(f: own FnOnce(i32): i32 fails OpErr, x: i32): i32 fails OpErr {
    return ok(try f(x));
}

fn apply_infallible(f: fn(i32): i32, x: i32): i32 {
    return f(x);
}

fn id_plain(x: i32): i32 {
    return x + 1;
}

fn main(): i32 fails OpErr {
    // 1. Infallible callable matches infallible.
    if (apply_infallible(id_plain, 9) != 10) { return err(OpErr::overflow); }

    // 2. fn(...): T fails E pointer (direct + generic fn inference).
    let gp: fn(i32): i32 fails OpErr = non_neg_id;
    if (try apply_ptr(gp, 7) != 7) { return err(OpErr::overflow); }
    let g_inst = checked_gen<i32, OpErr>;
    match g_inst(5, true, OpErr::negative) {
        ok(_) => { return err(OpErr::overflow); },
        err(e) => {
            match e {
                .negative => {},
                .overflow => { return err(OpErr::overflow); },
            }
        },
    }

    // 3. Generic Fn / FnMut / FnOnce bounds with inferred closure return.
    if (try apply_fn(fn(x) { return non_neg_id(x); }, 4) != 4) {
        return err(OpErr::overflow);
    }
    var acc = 10;
    let sum = try apply_fnmut(fn(x: i32): i32 fails OpErr {
        if (x < 0) { return err(OpErr::negative); }
        acc += x;
        return ok(acc);
    }, 1);
    if (sum != 24 || acc != 13) { return err(OpErr::overflow); }

    let tok = Token { val: 8 };
    let once_res = try apply_fnonce(fn [move tok](x: i32): i32 fails OpErr {
        if (x < 0) { return err(OpErr::negative); }
        return ok(tok.val + x);
    }, 2);
    if (once_res != 10) { return err(OpErr::overflow); }

    // 4. Erased &Fn / own FnMut / own FnOnce with fails E.
    let c_ref = fn(x: i32): i32 fails OpErr { return non_neg_id(x); };
    if (try apply_ref_fn(&c_ref, 6) != 6) { return err(OpErr::overflow); }

    var mut_box = 1;
    let mut_res = try apply_own_fnmut(new fn [move mut_box](x: i32): i32 fails OpErr {
        if (x > 100) { return err(OpErr::overflow); }
        mut_box += x;
        return ok(mut_box);
    }, 9);
    if (mut_res != 10) { return err(OpErr::overflow); }

    let tok2 = Token { val: 30 };
    if (try apply_own_fnonce(new fn [move tok2](x: i32): i32 fails OpErr {
        return ok(tok2.val + x);
    }, 12) != 42) {
        return err(OpErr::overflow);
    }
    return ok(0);
}
"""
        self.build_and_run("callable_fails_o0", program, "--opt-level=0")
        self.build_and_run("callable_fails_o2", program, "--opt-level=2")

    def test_array_list_retain_try_retain_and_sort_by(self) -> None:
        program = """module main;
import std::atomic::Atomic;
import std::collection::ArrayList;
import std::ops::Ordering;

struct Tracked {
    id: i32;
}

static DROPS: Atomic<i32> = Atomic<i32>::new(0);

drop fn Tracked(self: &mut Tracked) {
    DROPS.store(DROPS.load() + 1);
}

fn main(): i32 {
    DROPS.store(0);
    {
        var xs = ArrayList<Tracked>::new();
        xs.push(Tracked { id: 5 });
        xs.push(Tracked { id: 1 });
        xs.push(Tracked { id: 4 });
        xs.push(Tracked { id: 2 });
        xs.push(Tracked { id: 3 });

        // Stateful FnMut predicate on retain.
        var visited = 0;
        xs.retain(fn(t: &Tracked): bool {
            visited += 1;
            return t.id >= 2;
        });
        if (visited != 5 || xs.len() != 4 || DROPS.load() != 1) {
            return 1;
        }

        // Fallible try_retain compacts unvisited tail safely on error without leaks or double-drops.
        let r = xs.try_retain(fn(t: &Tracked): bool fails i32 {
            if (t.id == 4) {
                return err(77);
            }
            return ok(t.id != 5);
        });
        match r {
            ok() => { return 2; },
            err(code) => {
                if (code != 77) { return 3; }
            },
        }
        // `5` was dropped (+1 -> 2 drops); `[4, 2, 3]` remain.
        if (xs.len() != 3 || DROPS.load() != 2) {
            return 4;
        }
        if (xs.index(0).id != 4 || xs.index(1).id != 2 || xs.index(2).id != 3) {
            return 5;
        }

        // ArrayList.sort_by orders remaining elements in-place.
        xs.sort_by(fn(a: &Tracked, b: &Tracked): Ordering {
            return a.id.compare(&b.id);
        });
        if (xs.index(0).id != 2 || xs.index(1).id != 3 || xs.index(2).id != 4) {
            return 6;
        }
        if (DROPS.load() != 2) {
            return 7;
        }
    }
    // All 3 remaining elements dropped once when `xs` leaves scope (total 5 drops).
    if (DROPS.load() != 5) {
        return 8;
    }

    // Mutating retain_mut + dedup_by_key with stateful FnMut.
    var nums = ArrayList<i32>::new();
    nums.push(1);
    nums.push(2);
    nums.push(2);
    nums.push(3);
    nums.retain_mut(fn(x: &mut i32): bool {
        *x = *x * 10;
        return *x != 10;
    });
    if (nums.len() != 3 || *nums.index(0) != 20) {
        return 9;
    }
    var seen_keys = 0;
    nums.dedup_by_key(fn(x: &mut i32): i32 {
        seen_keys += 1;
        return *x;
    });
    if (seen_keys != 3 || nums.len() != 2 || *nums.index(0) != 20 || *nums.index(1) != 30) {
        return 10;
    }
    return 0;
}
"""
        self.build_and_run("array_list_l7_10_o0", program, "--opt-level=0")
        self.build_and_run("array_list_l7_10_o2", program, "--opt-level=2")

    def test_negative_callable_fails_mismatches_and_unhandled(self) -> None:
        # 1. Unhandled result from calling fallible fn pointer -> E0301
        self.check_reject(
            "unhandled_fn_ptr_fails",
            """module main;
fn fall(x: i32): i32 fails u32 { return ok(x); }
fn main(): i32 {
    let f: fn(i32): i32 fails u32 = fall;
    f(1);
    return 0;
}
""",
            "E0301",
        )

        # 2. Unhandled result from calling fallible FnOnce bound -> E0301
        self.check_reject(
            "unhandled_fnonce_fails",
            """module main;
fn apply<F: FnOnce(i32): i32 fails u32>(f: F): i32 {
    f(1);
    return 0;
}
fn main(): i32 { return 0; }
""",
            "E0301",
        )

        # 3. Mismatched error types on fn pointer -> E0102
        self.check_reject(
            "mismatch_fn_ptr_err",
            """module main;
fn fall(x: i32): i32 fails i32 { return ok(x); }
fn main(): i32 {
    let f: fn(i32): i32 fails u32 = fall;
    discard f;
    return 0;
}
""",
            "E0102",
        )

        # 4. Mismatched error types on generic Fn bound -> E0414
        self.check_reject(
            "mismatch_fn_bound_err",
            """module main;
fn apply<F: Fn(i32): i32 fails u32>(f: F, x: i32): i32 fails u32 { return ok(try f(x)); }
fn main(): i32 fails u32 {
    return ok(try apply(fn(x: i32): i32 fails i32 { return ok(x); }, 1));
}
""",
            "E0414",
        )

        # 5. Mismatched error types on erased own Fn -> E0423
        self.check_reject(
            "mismatch_own_fn_err",
            """module main;
fn apply(f: own Fn(i32): i32 fails u32, x: i32): i32 fails u32 { return ok(try f(x)); }
fn main(): i32 fails u32 {
    return ok(try apply(new fn(x: i32): i32 fails i32 { return ok(x); }, 1));
}
""",
            "E0423",
        )

        # 6. Infallible callable cannot silently satisfy fallible fn pointer -> E0102
        self.check_reject(
            "infallible_vs_fallible_ptr",
            """module main;
fn ok_fn(x: i32): i32 { return x; }
fn main(): i32 {
    let f: fn(i32): i32 fails u32 = ok_fn;
    discard f;
    return 0;
}
""",
            "E0102",
        )


if __name__ == "__main__":
    unittest.main()
