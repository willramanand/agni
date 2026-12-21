"""L7.9 Part 1 tests: `std::ffi::callback` (`Callback`, `CallbackBox`, `VoidCallback`, `StatusCallback`)."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
STD_ROOT = ROOT / "stdlib"


def _resolve_compiler() -> Path:
    if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
        candidate = Path(sys.argv.pop(1)).resolve(strict=True)
        if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
            sys.argv.pop(1)
        return candidate
    for build_dir in ("build-release", "build", "build-debug"):
        exe = "agni.exe" if os.name == "nt" else "agni"
        candidate = ROOT / build_dir / exe
        if candidate.is_file():
            return candidate.resolve()
    raise RuntimeError("agni executable not found")


COMPILER = _resolve_compiler()


class L79FfiCallbackTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="l7_9-")
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)
        self.env = dict(
            os.environ,
            AGNI_DAEMON="off",
            AGNI_STD_CACHE=str(self.root / "std-cache"),
            AGNI_INTERNAL_SINK_CHECK="",
            AGNI_INTERNAL_BORROW_SMALL="",
        )
        self.env.pop("AGNI_DAEMON", None)

    def invoke(self, *args):
        return subprocess.run(
            [str(COMPILER), *args],
            cwd=self.root,
            env=self.env,
            capture_output=True,
            text=True,
            timeout=180,
        )

    def build_and_run(self, name: str, source: str, expected_exit: int = 0):
        src = self.root / f"{name}.agni"
        src.write_text(source, encoding="utf-8")
        for mode in ("debug", "release"):
            exe = self.root / (f"{name}_{mode}.exe" if os.name == "nt" else f"{name}_{mode}")
            flags = [
                "build",
                str(src),
                "--std-root",
                str(STD_ROOT),
                "-o",
                str(exe),
                "--cache-root",
                str(self.root / f"cache-{mode}"),
            ]
            if mode == "release":
                flags.append("--release")
            res = self.invoke(*flags)
            self.assertEqual(res.returncode, 0, (name, mode, res.stdout, res.stderr))
            run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
            self.assertEqual(run.returncode, expected_exit, (name, mode, run.stdout, run.stderr))

    def check_reject(self, name: str, source: str, code: str):
        src = self.root / f"{name}.agni"
        src.write_text(source, encoding="utf-8")
        res = self.invoke(
            "check",
            str(src),
            "--std-root",
            str(STD_ROOT),
            "--format",
            "json",
            "--diagnostics-version",
            "1.2",
        )
        self.assertNotEqual(res.returncode, 0, (name, res.stdout, res.stderr))
        report = json.loads(res.stdout)
        codes = {d["code"] for d in report["diagnostics"] if d["severity"] == "error"}
        self.assertIn(code, codes, (name, report))

    def test_callback_pair_user_data_and_callback_box(self):
        src = """module main;
import std::atomic::Atomic;
import std::ffi::Callback;
import std::ffi::CallbackBox;
import std::ffi::UserData;
import std::ffi::ctx_raw;
import std::sync::AtomicShared;
import std::thread;

struct BoxState {
    sum: i32;
    drops: AtomicShared<Atomic<i32>>;
}

drop fn BoxState(self: &mut BoxState) {
    discard self.drops.get().fetch_add_wrapping(1);
}

export C fn c_acc_local(raw: void*, delta: c_int): c_int {
    unsafe {
        let p = CallbackBox<BoxState>::as_ptr(raw);
        (*p).sum += delta;
        return (*p).sum;
    }
}

export C fn c_acc_shared(raw: void*, delta: c_int): c_int {
    unsafe {
        let a = UserData<Atomic<i32>>::borrow_raw(raw);
        let prev = a.fetch_add_wrapping(delta);
        return prev + delta;
    }
}

fn c_driver(f: extern C fn(void*, c_int): c_int, raw: void*, arg: c_int): c_int {
    unsafe {
        return f(raw, arg);
    }
}

fn main(): i32 {
    let drops = AtomicShared<Atomic<i32>>::new(Atomic<i32>::new(0));
    {
        let cb = Callback<extern C fn(void*, c_int): c_int, CallbackBox<BoxState>>::new(
            c_acc_local,
            CallbackBox<BoxState>::new(BoxState { sum: 10, drops: drops.clone() }),
        );
        // Move before C invocation: heap pointer stays stable.
        let moved = move cb;
        let r1 = c_driver(moved.fn_ptr(), ctx_raw(&moved), 5);
        let r2 = c_driver(moved.fn_ptr(), moved.ctx_ref().as_raw(), 7);
        if (r1 != 15 || r2 != 22) { return 1; }
        unsafe {
            let view = CallbackBox<BoxState>::borrow_raw(ctx_raw(&moved));
            if (view.sum != 22) { return 2; }
        }
        let ctx_only = (move moved).into_ctx();
        if (drops.get().load_explicit(.acquire) != 0) { return 3; }
        discard move ctx_only;
    }
    if (drops.get().load_explicit(.acquire) != 1) { return 4; }

    // Transfer + Share UserData callback dispatched from a spawned OS thread.
    let shared_cb = Callback<extern C fn(void*, c_int): c_int, UserData<Atomic<i32>>>::new(
        c_acc_shared,
        UserData<Atomic<i32>>::new(Atomic<i32>::new(100)),
    );
    let h = thread::start(fn [move shared_cb](): i32 {
        let a = c_driver(shared_cb.fn_ptr(), ctx_raw(&shared_cb), 23);
        let b = c_driver(shared_cb.fn_ptr(), ctx_raw(&shared_cb), 19);
        if (a != 123 || b != 142) { return 5; }
        return 0;
    });
    if ((move h).join() != 0) { return 6; }
    return 0;
}
"""
        self.build_and_run("callback_pair", src, expected_exit=0)

    def test_trampolines_void_and_status_callbacks(self):
        src = """module main;
import std::atomic::Atomic;
import std::cell::Cell;
import std::ffi::LocalStatusCallback;
import std::ffi::LocalVoidCallback;
import std::ffi::StatusCallback;
import std::ffi::VoidCallback;
import std::memory::core::InteriorMut;
import std::shared::Shared;
import std::sync::AtomicShared;
import std::thread;

struct DropToken {
    drops: AtomicShared<Atomic<i32>>;
}

drop fn DropToken(self: &mut DropToken) {
    discard self.drops.get().fetch_add_wrapping(1);
}

fn c_invoke_void(f: extern C fn(void*), ctx: void*) {
    unsafe { f(ctx); }
}

fn c_invoke_status(f: extern C fn(void*, c_int): c_int, ctx: void*, arg: c_int): c_int {
    unsafe { return f(ctx, arg); }
}

fn main(): i32 {
    // 1. Zero-sized capture-free VoidCallback
    let zst = VoidCallback::new(fn() {});
    c_invoke_void(zst.fn_ptr(), zst.ctx_ptr());

    // 2. Thread-safe VoidCallback + StatusCallback across thread::start + single drop
    let hits = AtomicShared<Atomic<i32>>::new(Atomic<i32>::new(0));
    let drops1 = AtomicShared<Atomic<i32>>::new(Atomic<i32>::new(0));
    {
        let tok = DropToken { drops: drops1.clone() };
        let hits_cb = hits.clone();
        let vcb = VoidCallback::new(fn [move hits_cb, move tok]() {
            discard &tok;
            discard hits_cb.get().fetch_add_wrapping(10);
        });
        let moved_vcb = move vcb;
        let h = thread::start(fn [move moved_vcb](): i32 {
            c_invoke_void(moved_vcb.fn_ptr(), moved_vcb.ctx_ptr());
            return 0;
        });
        if ((move h).join() != 0) { return 1; }
    }
    if (hits.get().load_explicit(.acquire) != 10) { return 2; }
    if (drops1.get().load_explicit(.acquire) != 1) { return 3; }

    let scb = StatusCallback::new(fn(x: c_int): c_int => x * 3 + 1);
    let hs = thread::start(fn [move scb](): i32 {
        return c_invoke_status(scb.fn_ptr(), scb.ctx_ptr(), 14);
    });
    if ((move hs).join() != 43) { return 4; }

    // 3. LocalVoidCallback & LocalStatusCallback (!Transfer Cell/Shared captures + FnMut + single drop)
    let drops2 = AtomicShared<Atomic<i32>>::new(Atomic<i32>::new(0));
    let mut_out = Shared::new(InteriorMut::new(0));
    {
        let local_cell = Cell<i32>::new(1);
        let tok2 = DropToken { drops: drops2.clone() };
        let mut_out_cb = mut_out.clone();
        let lv = LocalVoidCallback::new(new fn [move local_cell, move mut_out_cb, move tok2]() {
            discard &tok2;
            let next = local_cell.get() + 4;
            local_cell.set(next);
            unsafe {
                let p = mut_out_cb.get().get_ptr();
                *p = next;
            }
        });
        c_invoke_void(lv.fn_ptr(), lv.ctx_ptr());
        c_invoke_void(lv.fn_ptr(), lv.ctx_ptr());
        unsafe {
            let p = mut_out.get().get_ptr();
            if (*p != 9) { return 5; }
        }

        let cell_sum = Cell<c_int>::new(100);
        let ls = LocalStatusCallback::new(new fn [move cell_sum](d: c_int): c_int {
            let next = cell_sum.get() + d;
            cell_sum.set(next);
            return next;
        });
        if (c_invoke_status(ls.fn_ptr(), ls.ctx_ptr(), 5) != 105) { return 6; }
        if (c_invoke_status(ls.fn_ptr(), ls.ctx_ptr(), 20) != 125) { return 7; }
    }
    if (drops2.get().load_explicit(.acquire) != 1) { return 8; }
    return 0;
}
"""
        self.build_and_run("callback_trampolines", src, expected_exit=0)

    def test_panic_abort_and_safety_rejections(self):
        # Null C context passed to trampoline aborts process cleanly with status 3 (panic exit).
        null_abort_src = """module main;
import std::ffi::VoidCallback;
import std::memory::core as mem;

fn main(): i32 {
    let cb = VoidCallback::new(fn() {});
    let f = cb.fn_ptr();
    unsafe {
        let np = mem::transmute<void*>(0 as usize);
        f(np);
    }
    return 0;
}
"""
        self.build_and_run("null_ctx_abort", null_abort_src, expected_exit=3)

        # Reentrant LocalVoidCallback & LocalStatusCallback abort cleanly via panic exit 3 (prevent &mut aliasing UB).
        reentrant_void_src = """module main;
import std::ffi::LocalVoidCallback;
import std::memory::core::InteriorMut;
import std::shared::Shared;

struct CbTarget {
    fp: extern C fn(void*);
    ctx: void*;
    has: bool;
}

fn main(): i32 {
    let dummy = LocalVoidCallback::new(new fn() {});
    let target = Shared::new(InteriorMut::new(CbTarget { fp: dummy.fn_ptr(), ctx: dummy.ctx_ptr(), has: false }));
    let t_cb = target.clone();
    let lv = LocalVoidCallback::new(new fn [move t_cb]() {
        var fp_opt: (extern C fn(void*))? = null;
        var ctx_opt: void*? = null;
        unsafe {
            let p = t_cb.get().get_ptr();
            if ((*p).has) {
                fp_opt = (*p).fp;
                ctx_opt = (*p).ctx;
            }
        }
        if let f = fp_opt {
            if let c = ctx_opt {
                unsafe { f(c); }
            }
        }
    });
    unsafe {
        let p = target.get().get_ptr();
        (*p).fp = lv.fn_ptr();
        (*p).ctx = lv.ctx_ptr();
        (*p).has = true;
    }
    unsafe { (lv.fn_ptr())(lv.ctx_ptr()); }
    return 0;
}
"""
        self.build_and_run("reentrant_local_void_abort", reentrant_void_src, expected_exit=3)

        reentrant_status_src = """module main;
import std::ffi::LocalStatusCallback;
import std::memory::core::InteriorMut;
import std::shared::Shared;

struct StTarget {
    fp: extern C fn(void*, c_int): c_int;
    ctx: void*;
    has: bool;
}

fn main(): i32 {
    let dummy = LocalStatusCallback::new(new fn(x: c_int): c_int => x);
    let target = Shared::new(InteriorMut::new(StTarget { fp: dummy.fn_ptr(), ctx: dummy.ctx_ptr(), has: false }));
    let t_cb = target.clone();
    let ls = LocalStatusCallback::new(new fn [move t_cb](x: c_int): c_int {
        var fp_opt: (extern C fn(void*, c_int): c_int)? = null;
        var ctx_opt: void*? = null;
        unsafe {
            let p = t_cb.get().get_ptr();
            if ((*p).has) {
                fp_opt = (*p).fp;
                ctx_opt = (*p).ctx;
            }
        }
        if let f = fp_opt {
            if let c = ctx_opt {
                unsafe { return f(c, x); }
            }
        }
        return x;
    });
    unsafe {
        let p = target.get().get_ptr();
        (*p).fp = ls.fn_ptr();
        (*p).ctx = ls.ctx_ptr();
        (*p).has = true;
    }
    unsafe { discard (ls.fn_ptr())(ls.ctx_ptr(), 1); }
    return 0;
}
"""
        self.build_and_run("reentrant_local_status_abort", reentrant_status_src, expected_exit=3)

        # Calling C function pointer without unsafe -> E0830
        self.check_reject(
            "call_needs_unsafe",
            """module main;
import std::ffi::VoidCallback;
fn main(): i32 {
    let cb = VoidCallback::new(fn() {});
    (cb.fn_ptr())(cb.ctx_ptr());
    return 0;
}
""",
            "E0830",
        )

        # Thread-pinned types (!Transfer) rejected across thread::start -> E0863
        for kind, decl in (
            ("callback_box", "let x = CallbackBox<i32>::new(1);"),
            ("local_void", "let x = LocalVoidCallback::new(fn() {});"),
            ("local_status", "let x = LocalStatusCallback::new(fn(a: c_int): c_int => a);"),
        ):
            self.check_reject(
                f"non_transfer_{kind}",
                f"""module main;
import std::ffi::CallbackBox;
import std::ffi::LocalStatusCallback;
import std::ffi::LocalVoidCallback;
import std::thread;

fn main(): i32 {{
    {decl}
    let h = thread::start(fn [move x](): i32 {{
        discard move x;
        return 0;
    }});
    return (move h).join();
}}
""",
                "E0863",
            )

        # Non-Share capture rejected by VoidCallback -> E0863
        self.check_reject(
            "non_share_void_cb",
            """module main;
import std::cell::Cell;
import std::ffi::VoidCallback;

fn main(): i32 {
    let c = Cell<i32>::new(1);
    let cb = VoidCallback::new(fn [move c]() { discard c.get(); });
    discard move cb;
    return 0;
}
""",
            "E0863",
        )

    def test_l7_9_part2_rejects_invalid_generic_export_c(self):
        # Uninstantiated generic export C fn -> E0609.
        self.check_reject(
            "generic_export_c_uninstantiated",
            "module main;\nexport C fn id_c<T>(x: T): T { return x; }\nfn main(): i32 { return 0; }\n",
            "E0609",
        )
        # Generic export C fn instantiated with non-C type (String) -> E0609.
        self.check_reject(
            "generic_export_c_non_c_type",
            (
                "module main;\n"
                "import std::string::String;\n"
                "export C fn id_c<T>(x: T): T { return x; }\n"
                "fn main(): i32 { let cf = id_c<String>; discard cf; return 0; }\n"
            ),
            "E0609",
        )
        # @link::name on generic export C fn -> E0603.
        self.check_reject(
            "generic_export_c_link_name",
            (
                "module main;\n"
                '@link::name("c_id")\n'
                "export C fn id_c<T>(x: T): T { return x; }\n"
                "fn main(): i32 { unsafe { return id_c<c_int>(0) as i32; } }\n"
            ),
            "E0603",
        )
        # Header-exported generic export C fn (--lib shared --emit-header) -> E0614.
        src = self.root / "lib_generic_c.agni"
        src.write_text(
            (
                "module lib_generic_c;\n"
                "export C fn id_c<T>(x: T): T { return x; }\n"
                "export C fn wrap(): c_int { unsafe { return id_c<c_int>(1); } }\n"
            ),
            encoding="utf-8",
        )
        res = self.invoke(
            "build",
            "--lib",
            "shared",
            "--emit-header",
            str(self.root / "lib_generic_c.h"),
            str(src),
            "-o",
            str(self.root / ("lib_generic_c" + (".dll" if os.name == "nt" else ".so"))),
            "--std-root",
            str(STD_ROOT),
            "--cache-root",
            str(self.root / "lib_generic_c_cache"),
            "--format",
            "json",
        )
        self.assertNotEqual(res.returncode, 0, (res.stdout, res.stderr))
        diags = json.loads(res.stdout)["diagnostics"]
        self.assertTrue(any(d["code"] == "E0614" for d in diags), diags)

    def test_l7_9_part2_generic_fn_values_and_generic_export_c(self):
        src = """module main;
fn id<T>(x: T): T { return x; }
export C fn id_c<T>(x: T): T { return x; }

fn apply_ptr(f: fn(i32): i32, x: i32): i32 { return f(x); }
fn apply_own(f: own Fn(i32): i32, x: i32): i32 { return f(x); }
fn make_own<T>(): own Fn(T): T { return id<T>; }

fn main(): i32 {
    let f: fn(i32): i32 = id<i32>;
    let cf: extern C fn(c_int): c_int = id_c<c_int>;
    let mo = make_own<i32>();
    var a = f(10);
    a += apply_ptr(id, 5);
    a += apply_own(id, 3);
    a += mo(2);
    unsafe { a += cf(22) as i32; }
    return if (a == 42) { 0 } else { 1 };
}
"""
        self.build_and_run("l7_9_part2_generic_fn", src, expected_exit=0)


if __name__ == "__main__":
    unittest.main()
