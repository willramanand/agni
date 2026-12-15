import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
COMPILER = (
    Path(sys.argv[1]).resolve()
    if len(sys.argv) > 1
    else ROOT / "build-release" / "agnic.exe"
)


class L74L77FnOnceAndLazyDeferTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="l74_l77_")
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

    def build_and_run(self, name: str, source: str, expected_exit: int = 0):
        src = self.root / f"{name}.agni"
        exe = self.root / f"{name}.exe"
        src.write_text(source, encoding="utf-8")
        cache = self.root / f"cache_{name}"
        res = self.invoke("build", str(src), "-o", str(exe), "--cache-root", str(cache))
        self.assertEqual(res.returncode, 0, (name, res.stdout, res.stderr))
        run = subprocess.run(
            [str(exe)], cwd=str(self.root), capture_output=True, text=True, timeout=60
        )
        self.assertEqual(run.returncode, expected_exit, (name, run.stdout, run.stderr))
        return run

    def check_reject(self, name: str, source: str, expected_codes):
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
            str(self.root / f"cache_{name}"),
        )
        self.assertNotEqual(res.returncode, 0, (name, res.stdout, res.stderr))
        payload = json.loads(res.stdout)
        codes = {d.get("code") for d in payload.get("diagnostics", [])}
        self.assertTrue(any(c in codes for c in expected_codes), (name, expected_codes, codes, res.stdout))

    # --- L7.4: &mut FnOnce(A): R [+ Transfer] ---

    def test_ref_fnonce_called_once_and_never_called_drop_counts(self):
        source = """module ref_fnonce_drops;

struct Guard {
    drops: i32*;
    val: i32;
}

drop fn Guard(self: &mut Guard) {
    unsafe {
        *self.drops += 1;
    }
}

fn consume_guard(g: Guard): i32 {
    return g.val;
}

fn call_once(cb: &mut FnOnce(): i32): i32 {
    return cb();
}

fn ignore_once(cb: &mut FnOnce(): i32): i32 {
    discard move cb;
    return 100;
}

fn forward_once(cb: &mut FnOnce(): i32): i32 {
    return call_once(cb);
}

fn make_and_call(drops: i32*): i32 {
    let g = Guard { drops: drops, val: 10 };
    var f = fn [move g](): i32 {
        return consume_guard(move g);
    };
    return call_once(&mut f);
}

fn make_and_ignore(drops: i32*): i32 {
    let g = Guard { drops: drops, val: 20 };
    var f = fn [move g](): i32 {
        return consume_guard(move g);
    };
    return ignore_once(&mut f);
}

fn make_fnmut_and_call(drops: i32*): i32 {
    let g = Guard { drops: drops, val: 30 };
    var f = fn [move g](): i32 {
        return g.val;
    };
    return forward_once(&mut f);
}

fn make_owned_and_call(drops: i32*): i32 {
    let g = Guard { drops: drops, val: 40 };
    var o: own FnOnce(): i32 = new fn [move g](): i32 {
        return consume_guard(move g);
    };
    return call_once(&mut o);
}

fn make_owned_and_ignore(drops: i32*): i32 {
    let g = Guard { drops: drops, val: 50 };
    var o: own FnMut(): i32 = new fn [move g](): i32 {
        return g.val;
    };
    return ignore_once(&mut o);
}

fn main(): i32 {
    var drops1 = 0;
    var drops2 = 0;
    var drops3 = 0;
    var drops4 = 0;
    var drops5 = 0;

    if (make_and_call(&raw mut drops1) != 10 || drops1 != 1) { return 1; }
    if (make_and_ignore(&raw mut drops2) != 100 || drops2 != 1) { return 2; }
    if (make_fnmut_and_call(&raw mut drops3) != 30 || drops3 != 1) { return 3; }
    if (make_owned_and_call(&raw mut drops4) != 40 || drops4 != 1) { return 4; }
    if (make_owned_and_ignore(&raw mut drops5) != 100 || drops5 != 1) { return 5; }

    return 42;
}
"""
        self.build_and_run("ref_fnonce_drops", source, expected_exit=42)

    def test_ref_fnonce_transfer_scoped_thread(self):
        source = """module ref_fnonce_transfer;
import std::thread;

fn run_on_thread(cb: &mut FnOnce(): i32 + Transfer): i32 {
    return thread::scope(fn [move cb](s: &thread::Scope): i32 {
        let h = s.start(fn [move cb](): i32 {
            return cb();
        });
        return (move h).join();
    });
}

fn accept_plain(cb: &mut FnOnce(): i32): i32 {
    return cb();
}

fn upcast(cb: &mut FnOnce(): i32 + Transfer): i32 {
    return accept_plain(cb);
}

fn main(): i32 {
    var base = 20;
    var f = fn(): i32 { return base + 1; };
    let a = run_on_thread(&mut f);
    var g = fn(): i32 { return base + 1; };
    let b = upcast(&mut g);
    if (a + b != 42) { return 1; }
    return 42;
}
"""
        self.build_and_run("ref_fnonce_transfer", source, expected_exit=42)

    def test_ref_fnonce_rejections(self):
        self.check_reject(
            "call_twice",
            "module t; fn run(cb: &mut FnOnce(): i32): i32 { return cb() + cb(); } fn main() {}\n",
            ["E0201", "E0203"],
        )
        self.check_reject(
            "conditional_then_call",
            "module t; fn run(cond: bool, cb: &mut FnOnce(): i32): i32 { if (cond) { discard cb(); } return cb(); } fn main() {}\n",
            ["E0201", "E0203"],
        )
        self.check_reject(
            "loop_call",
            "module t; fn run(cb: &mut FnOnce()) { for (var i = 0; i < 2; i += 1) { cb(); } } fn main() {}\n",
            ["E0201", "E0203"],
        )
        self.check_reject(
            "caller_reuse_after_coerce",
            "module t; fn run(cb: &mut FnOnce(): i32): i32 { return cb(); } fn main() { var x = 1; var f = fn(): i32 => x; discard run(&mut f); discard run(&mut f); }\n",
            ["E0201", "E0203"],
        )
        self.check_reject(
            "borrow_conflict_while_ref_fnonce_alive",
            "module t; fn main() { var x = 1; var f = fn(): i32 => x; let cb: &mut FnOnce(): i32 = &mut f; x = 2; discard cb(); }\n",
            ["E0202"],
        )
        self.check_reject(
            "copy_ref_fnonce",
            "module t; fn run(cb: &mut FnOnce(): i32): i32 { let copy_cb = cb; discard copy_cb; return cb(); } fn main() {}\n",
            ["E0205"],
        )
        self.check_reject(
            "shared_fnonce",
            "module t; fn bad(cb: &FnOnce(): i32) {}\n",
            ["E0901"],
        )
        self.check_reject(
            "non_transfer_in_scope",
            "module t; import std::thread;\n"
            "fn bad(cb: &mut FnOnce(): i32): i32 {\n"
            "  return thread::scope(fn [move cb](s: &thread::Scope): i32 {\n"
            "    return (move s.start(fn [move cb](): i32 => cb())).join();\n"
            "  });\n"
            "}\nfn main() {}\n",
            ["E0863"],
        )
        self.check_reject(
            "non_transfer_capture_to_transfer_fnonce",
            "module t;\n"
            "fn take(cb: &mut FnOnce(): i32 + Transfer): i32 { return cb(); }\n"
            "fn main() { var x = 7; let p: i32* = &raw mut x; var f = fn(): i32 { unsafe { return *p; } }; discard take(&mut f); }\n",
            ["E0423"],
        )
        self.check_reject(
            "bare_noncapturing_closure_to_ref_fnonce",
            "module t;\n"
            "import std::context::Context;\n"
            "fn take(cb: &mut FnOnce(&Context): i32 + Transfer): i32 { let c = Context.none(); return cb(&c); }\n"
            "fn main(): i32 { return take(fn(ctx: &Context): i32 { discard ctx; return 0; }); }\n",
            ["E0102"],
        )
        self.check_reject(
            "bare_borrowing_closure_to_ref_fnonce",
            "module t;\n"
            "import std::context::Context;\n"
            "fn take(cb: &mut FnOnce(&Context): i32 + Transfer): i32 { let c = Context.none(); return cb(&c); }\n"
            "fn main(): i32 { var x = 7; return take(fn(ctx: &Context): i32 { discard ctx; return x; }); }\n",
            ["E0102"],
        )
        self.check_reject(
            "bare_moving_closure_to_ref_fnonce",
            "module t;\n"
            "import std::context::Context;\n"
            "fn take(cb: &mut FnOnce(&Context): i32 + Transfer): i32 { let c = Context.none(); return cb(&c); }\n"
            "fn main(): i32 { var x = 7; return take(fn [move x](ctx: &Context): i32 { discard ctx; return x; }); }\n",
            ["E0102"],
        )

    # --- L7.7: Lazy defer ---

    def test_lazy_defer_buffer_blocks_exits_and_order(self):
        source = """module lazy_defer_ops;

struct Buf {
    val: i32;
    flushed: i32;
    log: i32*;
}

fn Buf.push(self: &mut Buf, n: i32) {
    self.val += n;
}

fn Buf.flush(self: &mut Buf) {
    self.flushed = self.val;
    unsafe {
        *self.log = *self.log * 10 + 1;
    }
}

ref struct Holder {
    buf: &Buf;
    log: i32*;
}

drop fn Holder(self: &mut Holder) {
    unsafe {
        *self.log = *self.log * 10 + 2;
    }
}

enum E { bad, }
fn may_fail(fail_it: bool): i32 fails E {
    if (fail_it) { return err(.bad); }
    return ok(5);
}

fn work_with_exits(mode: i32, log: i32*): i32 fails E {
    var b = Buf { val: 10, flushed: 0, log: log };
    defer {
        b.flush();
        discard may_fail(false);
    }
    if (mode == 1) {
        b.push(32);
        return ok(b.val); // 42; defer runs after return value read
    }
    if (mode == 2) {
        discard try may_fail(true); // error exit runs defer too
    }
    for (var i = 0; i < 3; i += 1) {
        var step = 0;
        defer {
            unsafe { *log = *log * 10 + 3; }
        }
        if (i == 0) {
            continue;
        }
        if (i == 1) {
            break;
        }
        step = 1;
        discard step;
    }
    b.push(5);
    return ok(b.val);
}

fn main(): i32 {
    // 1. X6 pattern: defer b.flush(); b.push(4); and Holder borrowing b declared after defer drops BEFORE defer mutates b!
    var log1 = 0;
    var flushed_seen = 0;
    {
        var b = Buf { val: 38, flushed: 0, log: &raw mut log1 };
        defer {
            b.flush();
            flushed_seen = b.flushed;
        }
        b.push(4);
        let h = Holder { buf: &b, log: &raw mut log1 };
    }
    if (flushed_seen != 42 || log1 != 21) { return 1; }

    // 2. Early return, failing try, break/continue defers + handled Result inside defer
    var log2 = 0;
    let r1 = match work_with_exits(1, &raw mut log2) { ok(v) => v, err(_) => -1, };
    if (r1 != 42 || log2 != 1) { return 2; }

    var log3 = 0;
    let r2 = match work_with_exits(2, &raw mut log3) { ok(v) => v, err(_) => 99, };
    if (r2 != 99 || log3 != 1) { return 3; }

    var log4 = 0;
    let r3 = match work_with_exits(0, &raw mut log4) { ok(v) => v, err(_) => -1, };
    if (r3 != 15 || log4 != 331) { return 4; }

    // 3. Inner loop break/continue & nested closure return allowed inside defer
    var acc = 0;
    {
        defer {
            var i = 0;
            while (i < 5) {
                i += 1;
                if (i == 2) { continue; }
                if (i == 4) { break; }
                let f = fn(k: i32): i32 { return k * 10; };
                acc += f(i);
            }
        }
        acc += 2;
    }
    if (acc != 42) { return 5; }

    // 4. Non-block defer wraps its own scope (drops/nested defers don't leak into outer scope)
    var log_nb = 0;
    {
        var b = Buf { val: 7, flushed: 0, log: &raw mut log_nb };
        defer unsafe { log_nb = log_nb * 10 + 9; }
        defer if (true) {
            let h = Holder { buf: &b, log: &raw mut log_nb };
            defer unsafe { log_nb = log_nb * 10 + 4; }
        }
        defer var d = Holder { buf: &b, log: &raw mut log_nb };
        b.push(1);
    }
    if (log_nb != 2429) { return 6; }

    return 42;
}
"""
        self.build_and_run("lazy_defer_ops", source, expected_exit=42)

    def test_lazy_defer_rejections(self):
        self.check_reject(
            "defer_return",
            "module t; fn f(): i32 { defer { return 1; } return 0; } fn main() {}\n",
            ["E0106"],
        )
        self.check_reject(
            "defer_return_stmt",
            "module t; fn f() { defer return; } fn main() {}\n",
            ["E0106"],
        )
        self.check_reject(
            "defer_break",
            "module t; fn main() { while (true) { defer break; } }\n",
            ["E0106"],
        )
        self.check_reject(
            "defer_continue",
            "module t; fn main() { while (true) { defer continue; } }\n",
            ["E0106"],
        )
        self.check_reject(
            "defer_labeled_break",
            "module t; fn main() { outer: while (true) { defer { while (true) { break outer; } } break; } }\n",
            ["E0106"],
        )
        self.check_reject(
            "defer_try",
            "module t; enum E { bad, } fn g(): i32 fails E { return ok(1); } fn f() fails E { defer { discard try g(); } return ok(); } fn main() {}\n",
            ["E0303"],
        )
        self.check_reject(
            "defer_unhandled_result",
            "module t; enum E { bad, } fn g(): i32 fails E { return ok(1); } fn main() { defer g(); }\n",
            ["E0301"],
        )
        self.check_reject(
            "defer_await",
            "module t; async fn g(): i32 { return 1; } async fn f() { defer { discard await g(); } } fn main() {}\n",
            ["E0901"],
        )
        self.check_reject(
            "defer_exit_moved_value",
            "module t; struct Item { v: i32; } fn see(x: &Item) {} fn main() { var a = new Item { v: 1 }; defer see(&a); let b = move a; discard move b; }\n",
            ["E0201", "E0203"],
        )
        self.check_reject(
            "defer_try_failure_edge_moved_value",
            "module t; struct Item { v: i32; } enum E { bad, }\n"
            "fn see(x: &Item) {}\n"
            "fn take_and_fail(item: own Item): i32 fails E { discard move item; return err(.bad); }\n"
            "fn f(): i32 fails E {\n"
            "  var x = new Item { v: 1 };\n"
            "  defer see(&x);\n"
            "  let y = try take_and_fail(move x);\n"
            "  x = new Item { v: 2 };\n"
            "  return ok(y + x.v);\n"
            "}\nfn main() {}\n",
            ["E0201", "E0203"],
        )
        self.check_reject(
            "defer_try_if_cond_failure_edge_moved_value",
            "module t; struct Item { v: i32; } enum E { bad, }\n"
            "fn see(x: &Item) {}\n"
            "fn take_cond(item: own Item): bool fails E { discard move item; return err(.bad); }\n"
            "fn f(): i32 fails E {\n"
            "  var x = new Item { v: 1 };\n"
            "  defer see(&x);\n"
            "  if (try take_cond(move x)) { x = new Item { v: 2 }; } else { x = new Item { v: 3 }; }\n"
            "  return ok(x.v);\n"
            "}\nfn main() {}\n",
            ["E0201", "E0203"],
        )


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0]])
