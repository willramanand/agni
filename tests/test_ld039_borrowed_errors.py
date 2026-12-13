"""LD-039 tests: borrowed error deferral evidence & negative escape suite across try, wraps, temporaries, and async."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


def _default_compiler() -> Path:
    exe = "clynxc.exe" if os.name == "nt" else "clynxc"
    for build_dir in ("build-release", "build", "build-debug"):
        candidate = ROOT / build_dir / exe
        if candidate.is_file():
            return candidate.resolve()
    return (ROOT / "build-release" / exe).resolve()


COMPILER = _default_compiler()


COMMON_HEADER = """module main;
import std::string;
import std::string::String;
import std::string::StringView;
import std::task;
import std::task::Cx;
import std::task::Operation;
import std::task::Poll;

ref struct RefErr {
    msg: StringView;
}

ref enum RefEnumErr {
    bad { msg: StringView },
}

enum OwnedErr {
    failed,
}

struct PendingOnce impl Operation {
    done: bool;
}
type PendingOnce.Output = i32;

fn PendingOnce.poll(self: &mut Self, cx: &mut Cx): Poll<i32> {
    if (!self.done) {
        self.done = true;
        cx.waker().wake();
        return Poll<i32>.pending;
    }
    return Poll<i32>.ready { value: 1 };
}
"""


class Ld039BorrowedErrorsTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="ld039-")
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)
        self.env = dict(
            os.environ,
            CLYNX_DAEMON="off",
            CLYNX_STD_CACHE=str(self.root / "std-cache"),
            CRUX_INTERNAL_SINK_CHECK="",
            CRUX_INTERNAL_BORROW_SMALL="",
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

    def check_reject(self, name: str, source: str, expected_codes):
        src = self.root / f"{name}.cx"
        src.write_text(source, encoding="utf-8")
        res = self.invoke(
            "check", "-j", "1", str(src), "--format", "json", "--cache-root", str(self.root / "cache")
        )
        self.assertNotEqual(res.returncode, 0, (name, res.stdout, res.stderr))
        report = json.loads(res.stdout)
        codes = [d["code"] for d in report["diagnostics"] if d["severity"] == "error"]
        self.assertTrue(any(c in expected_codes for c in codes), (name, expected_codes, report))
        return codes, report

    def build_and_run(self, name: str, source: str, expected_exit: int = 0):
        src = self.root / f"{name}.cx"
        exe = self.root / (f"{name}.exe" if os.name == "nt" else name)
        src.write_text(source, encoding="utf-8")
        res = self.invoke("build", str(src), "-o", str(exe), "--cache-root", str(self.root / "cache"))
        self.assertEqual(res.returncode, 0, (name, res.stdout, res.stderr))
        run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
        self.assertEqual(run.returncode, expected_exit, (name, run.stdout, run.stderr))
        return run

    def test_a_try_propagation_escapes_rejected(self):
        # 1. Borrowed error from a local String returned directly without static/parameter origin -> E0204.
        self.check_reject(
            "try_local_err",
            COMMON_HEADER
            + """
fn leaf_local(): i32 fails RefErr {
    let s = String.from("boom");
    return err(RefErr { msg: s.view() });
}
fn main(): i32 {
    discard leaf_local();
    return 0;
}
""",
            ("E0204",),
        )

        # 2. Propagating borrowed error via `try` out of a function whose source is a local owner -> E0204.
        self.check_reject(
            "try_propagate_local_source",
            COMMON_HEADER
            + """
fn borrow_fail(s: &String): i32 fails RefErr from s {
    return err(RefErr { msg: s.view() });
}
fn caller(): i32 fails RefErr {
    let local = String.from("err");
    let v = try borrow_fail(&local);
    return ok(v);
}
fn main(): i32 {
    discard caller();
    return 0;
}
""",
            ("E0204",),
        )

        # 3. With two borrowed inputs, missing `from` fails (E0212 / E0204) and wrong `from` origin fails E0204.
        self.check_reject(
            "try_wrong_from",
            COMMON_HEADER
            + """
fn borrow_fail(s: &String): i32 fails RefErr from s {
    return err(RefErr { msg: s.view() });
}
fn caller(a: &String, b: &String): i32 fails RefErr from a {
    let v = try borrow_fail(b);
    return ok(v);
}
fn main(): i32 { return 0; }
""",
            ("E0204",),
        )
        self.check_reject(
            "try_ambiguous_from",
            COMMON_HEADER
            + """
fn borrow_fail(s: &String): i32 fails RefErr from s {
    return err(RefErr { msg: s.view() });
}
fn caller(a: &String, b: &String): i32 fails RefErr {
    let v = try borrow_fail(a);
    return ok(v);
}
fn main(): i32 { return 0; }
""",
            ("E0212", "E0204"),
        )

        # 4. Holding a borrowed Result while mutating its source -> E0202.
        self.check_reject(
            "result_conflict_mut",
            COMMON_HEADER
            + """
fn borrow_fail(s: &String): i32 fails RefErr from s {
    return err(RefErr { msg: s.view() });
}
fn main(): i32 {
    var s = String.from("abc");
    let r = borrow_fail(&s);
    s.push_str("def");
    match r {
        ok(v) => { return v; }
        err(e) => { return e.msg.byte_len() as i32; }
    }
}
""",
            ("E0202",),
        )

    def test_b_wraps_borrowed_error_escapes_rejected(self):
        # 1. Plain enum wrapping a `ref struct` error payload -> E0207.
        self.check_reject(
            "plain_wraps_ref_struct",
            COMMON_HEADER
            + """
enum Outer {
    inner wraps RefErr,
}
fn main(): i32 { return 0; }
""",
            ("E0207",),
        )

        # 2. Plain enum wrapping a `ref enum` error payload -> E0207.
        self.check_reject(
            "plain_wraps_ref_enum",
            COMMON_HEADER
            + """
enum Outer {
    inner wraps RefEnumErr,
}
fn main(): i32 { return 0; }
""",
            ("E0207",),
        )

        # 3. Plain enum wrapping a borrowed reference error -> E0305 / E0207.
        self.check_reject(
            "plain_wraps_ref",
            COMMON_HEADER
            + """
enum Outer {
    inner wraps &OwnedErr,
}
fn main(): i32 { return 0; }
""",
            ("E0305", "E0207"),
        )

        # 4 & 5. `ref enum` wrapping `RefErr` cannot escape local owner via `try` or implicit `return` -> E0204.
        self.check_reject(
            "ref_enum_wraps_try_escape",
            COMMON_HEADER
            + """
ref enum RefOuter {
    inner wraps RefErr,
}
fn inner_fail(s: &String): i32 fails RefErr from s {
    return err(RefErr { msg: s.view() });
}
fn wrap_local(): i32 fails RefOuter {
    let s = String.from("local");
    let x = try inner_fail(&s);
    return ok(x);
}
fn main(): i32 {
    discard wrap_local();
    return 0;
}
""",
            ("E0204",),
        )
        self.check_reject(
            "ref_enum_wraps_return_escape",
            COMMON_HEADER
            + """
ref enum RefOuter {
    inner wraps RefErr,
}
fn inner_fail(s: &String): i32 fails RefErr from s {
    return err(RefErr { msg: s.view() });
}
fn wrap_return_local(): i32 fails RefOuter {
    let s = String.from("local");
    return inner_fail(&s);
}
fn main(): i32 {
    discard wrap_return_local();
    return 0;
}
""",
            ("E0204",),
        )

    def test_c_temporary_owner_borrowed_errors_rejected(self):
        # 1. Returning a borrowed error built from a temporary `String.from(...)` -> E0204.
        self.check_reject(
            "temp_owner_return_err",
            COMMON_HEADER
            + """
fn make_tmp(): i32 fails RefErr {
    return err(RefErr { msg: String.from("temp").view() });
}
fn main(): i32 {
    discard make_tmp();
    return 0;
}
""",
            ("E0204",),
        )

        # 2. Binding a Result whose error borrows from a temporary `String` in the initializer -> E0902 / E0204.
        self.check_reject(
            "temp_owner_let_result",
            COMMON_HEADER
            + """
fn borrow_fail(s: &String): i32 fails RefErr from s {
    return err(RefErr { msg: s.view() });
}
fn main(): i32 {
    let r = borrow_fail(&String.from("ephemeral"));
    match r {
        ok(v) => { return v; }
        err(e) => { return e.msg.byte_len() as i32; }
    }
}
""",
            ("E0902", "E0204"),
        )

        # 3. `try` propagating a borrowed error from a temporary owner out of caller -> E0204.
        self.check_reject(
            "temp_owner_try_escape",
            COMMON_HEADER
            + """
fn borrow_sv(v: StringView): i32 fails RefErr from v {
    return err(RefErr { msg: v });
}
fn outer(cond: bool): i32 fails RefErr {
    if (cond) {
        let x = try borrow_sv(String.from("temp").view());
        return ok(x);
    }
    return ok(0);
}
fn main(): i32 {
    discard outer(true);
    return 0;
}
""",
            ("E0204",),
        )

    def test_d_async_suspension_borrowed_errors_rejected(self):
        # 1. `async fn` returning a borrowed error (`RefErr`) is explicitly refused (`E0901`).
        self.check_reject(
            "async_return_borrowed_err",
            COMMON_HEADER
            + """
fn borrow_fail(s: &String): i32 fails RefErr from s {
    return err(RefErr { msg: s.view() });
}
@task::local
async fn bad(): i32 fails RefErr {
    let s = String.from("frame");
    let r = borrow_fail(&s);
    discard await PendingOnce { done: false };
    match r {
        ok(v) => { return ok(v); }
        err(e) => { return err(e); }
    }
}
fn main(): i32 { return 0; }
""",
            ("E0901",),
        )

        # 2. `@task::local async fn` returning owned `i32` while holding frame-local `Result<i32, RefErr>` across `await` -> E0209.
        self.check_reject(
            "async_frame_borrowed_result_across_await",
            COMMON_HEADER
            + """
fn borrow_fail(s: &String): i32 fails RefErr from s {
    return err(RefErr { msg: s.view() });
}
@task::local
async fn bad(): i32 {
    let s = String.from("frame");
    let r = borrow_fail(&s);
    discard await PendingOnce { done: false };
    match r {
        ok(v) => { return v; }
        err(e) => { return e.msg.byte_len() as i32; }
    }
}
fn main(): i32 { return 0; }
""",
            ("E0209",),
        )

        # 3. Default Send/Share `async fn` holding `!Transfer`/`!Share` borrowed error (`&Cell<i32>`) across `await` -> E0865 / E0209.
        self.check_reject(
            "async_borrowed_cell_err_across_await",
            COMMON_HEADER.replace("import std::task;", "import std::cell::Cell;\nimport std::task;")
            + """
ref struct CellErr {
    cell: &Cell<i32>;
}
fn check_cell(c: &Cell<i32>): i32 fails CellErr from c {
    return err(CellErr { cell: c });
}
async fn bad(): i32 {
    let c = Cell<i32>.new(1);
    let r = check_cell(&c);
    discard await PendingOnce { done: false };
    match r {
        ok(x) => { return x; }
        err(e) => { return e.cell.get(); }
    }
}
fn main(): i32 { return 0; }
""",
            ("E0865", "E0209"),
        )

        # 4. `@task::local async fn` holding a borrowed `CellErr` across `await` (borrows frame slot `c`) -> E0209.
        self.check_reject(
            "async_local_cell_err_frame_loan",
            COMMON_HEADER.replace("import std::task;", "import std::cell::Cell;\nimport std::task;")
            + """
ref struct CellErr {
    cell: &Cell<i32>;
}
fn check_cell(c: &Cell<i32>): i32 fails CellErr from c {
    return err(CellErr { cell: c });
}
@task::local
async fn bad(): i32 {
    let c = Cell<i32>.new(1);
    let r = check_cell(&c);
    discard await PendingOnce { done: false };
    match r {
        ok(x) => { return x; }
        err(e) => { return e.cell.get(); }
    }
}
fn main(): i32 { return 0; }
""",
            ("E0209",),
        )

        # 5. Child operation holding frame-local `Result<i32, RefErr>` awaited across suspension -> E0209 / E0204.
        self.check_reject(
            "async_child_op_local_borrowed_error",
            COMMON_HEADER
            + """
ref struct ChildErrOp impl Operation {
    res: Result<i32, RefErr>;
}
type ChildErrOp.Output = i32;
fn ChildErrOp.poll(self: &mut Self, _cx: &mut Cx): Poll<i32> {
    match self.res {
        ok(v) => { return Poll<i32>.ready { value: v }; }
        err(e) => { return Poll<i32>.ready { value: e.msg.byte_len() as i32 }; }
    }
}
fn borrow_fail(s: &String): i32 fails RefErr from s {
    return err(RefErr { msg: s.view() });
}
@task::local
async fn bad(): i32 {
    let s = String.from("frame");
    return await ChildErrOp { res: borrow_fail(&s) };
}
fn main(): i32 { return 0; }
""",
            ("E0209", "E0204"),
        )

    def test_positive_control_owned_error_wrapping_and_scoped_ref_error(self):
        # Owned error wrapping (`wraps`) + strictly local borrowed error (handled in scope, never escaping).
        self.build_and_run(
            "positive_controls",
            COMMON_HEADER
            + """
enum InnerOwned {
    io_bad,
}
enum OuterOwned {
    inner wraps InnerOwned,
}
fn fail_owned(): i32 fails InnerOwned {
    return err(.io_bad);
}
fn wrap_owned(): i32 fails OuterOwned {
    let v = try fail_owned();
    return ok(v);
}
fn check_input(s: &String): i32 fails RefErr from s {
    if (s.len() == 0) {
        return err(RefErr { msg: s.view() });
    }
    return ok(s.len() as i32);
}
async fn async_owned(): i32 fails OuterOwned {
    discard await PendingOnce { done: false };
    let v = try wrap_owned();
    return ok(v);
}
fn main(): i32 {
    let s = String.from("ok");
    let n = match check_input(&s) {
        ok(v) => v,
        err(_e) => 0,
    };
    if (n != 2) {
        return 1;
    }
    match task::block_on(async_owned()) {
        ok(_v) => { return 2; }
        err(e) => {
            match e {
                .inner { cause } => {
                    match cause {
                        .io_bad => { return 0; }
                    }
                }
            }
        }
    }
}
""",
            expected_exit=0,
        )


if __name__ == "__main__":
    if len(sys.argv) > 1 and Path(sys.argv[1]).is_file():
        COMPILER = Path(sys.argv.pop(1)).resolve(strict=True)
    unittest.main(verbosity=2)
