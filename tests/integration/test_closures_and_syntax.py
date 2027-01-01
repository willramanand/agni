"""Closures, callables, deref, derived ops, params, deferred static assert, and language ergonomics integration suite."""

from __future__ import annotations

import os
from pathlib import Path
import sys
import tempfile
import unittest

_AGNI_REPO_ROOT = Path(__file__).resolve().parents[2]
_AGNI_TESTS_DIR = _AGNI_REPO_ROOT / "tests"
_AGNI_SCRIPTS_DIR = _AGNI_REPO_ROOT / "scripts"
REPO_ROOT = _AGNI_REPO_ROOT
TESTS_DIR = _AGNI_TESTS_DIR
SCRIPTS_DIR = _AGNI_SCRIPTS_DIR
for _p in (str(_AGNI_TESTS_DIR), str(_AGNI_SCRIPTS_DIR)):
    if _p not in sys.path:
        sys.path.insert(0, _p)

import ctest_shard  # noqa: E402
from support.agni_harness import find_compiler  # noqa: E402

_COMPILER_OVERRIDE: Path | None = None
_WORK_ROOT: Path | None = None
_TEMP_WORK: tempfile.TemporaryDirectory | None = None


def _init_cli_args() -> list[str]:
    global _COMPILER_OVERRIDE, _WORK_ROOT
    args = list(sys.argv[1:])
    if args and not args[0].startswith("-") and Path(args[0]).is_file():
        _COMPILER_OVERRIDE = Path(args.pop(0)).resolve()
    if args and not args[0].startswith("-") and ("/" in args[0] or "\\" in args[0] or ("." not in args[0] and not args[0][:1].isupper())):
        _WORK_ROOT = Path(args.pop(0)).resolve()
        _WORK_ROOT.mkdir(parents=True, exist_ok=True)
    return args


def get_compiler() -> Path:
    return find_compiler(_COMPILER_OVERRIDE)


def get_work_dir() -> Path:
    global _WORK_ROOT, _TEMP_WORK
    if _WORK_ROOT is not None:
        _WORK_ROOT.mkdir(parents=True, exist_ok=True)
        return _WORK_ROOT
    _TEMP_WORK = tempfile.TemporaryDirectory(prefix="agni-integration-")
    _WORK_ROOT = Path(_TEMP_WORK.name).resolve()
    return _WORK_ROOT


_REMAINING_ARGV = _init_cli_args()
AGNI = COMPILER = TOOL = AGNI_BIN = AGNI_EXE = get_compiler()
WORK = WORK_DIR = WORK_ROOT = OUT = get_work_dir()

def _section_deref() -> list[tuple[str, type[unittest.TestCase]]]:
    """L7.2 tests: Deref/DerefMut receiver method + field access, shadow lint, ambiguity, LSP hover."""

    import json
    import os
    from pathlib import Path
    import queue
    import subprocess
    import sys
    import tempfile
    import threading
    import unittest
    from urllib.parse import quote


    ROOT = _AGNI_REPO_ROOT
    STD_ROOT = ROOT / "stdlib"


    TOOL = (Path(str(get_compiler())).resolve()
            if len(sys.argv) > 1 and not sys.argv[1].startswith("-")
            else ROOT / "build-release" / ("agni.exe" if os.name == "nt" else "agni"))


    def _file_uri(path: Path) -> str:
        text = path.resolve().as_posix()
        return "file://" + ("" if text.startswith("/") else "/") + quote(text, safe="/:")


    class _LspClient:
        def __init__(self, cwd: Path, env: dict):
            self.proc = subprocess.Popen(
                [str(TOOL), "lsp", "--stdio"],
                stdin=subprocess.PIPE,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                cwd=cwd,
                env=env,
            )
            self.inbox = queue.Queue()
            self.next_id = 0
            threading.Thread(target=self._read_loop, daemon=True).start()

        def _read_loop(self):
            stream = self.proc.stdout
            try:
                while True:
                    length = None
                    while True:
                        line = stream.readline()
                        if not line:
                            self.inbox.put(None)
                            return
                        if line == b"\r\n":
                            break
                        name, _, val = line.decode().partition(":")
                        if name.lower() == "content-length":
                            length = int(val)
                    body = stream.read(length)
                    self.inbox.put(json.loads(body))
            except Exception:
                self.inbox.put(None)

        def send(self, msg: dict):
            body = json.dumps(msg).encode("utf-8")
            frame = f"Content-Length: {len(body)}\r\n\r\n".encode("ascii") + body
            self.proc.stdin.write(frame)
            self.proc.stdin.flush()

        def request(self, method: str, params: dict) -> dict:
            self.next_id += 1
            rid = self.next_id
            self.send({"jsonrpc": "2.0", "id": rid, "method": method, "params": params})
            while True:
                msg = self.inbox.get(timeout=30)
                if msg is None:
                    raise AssertionError(f"LSP exited waiting for {method}")
                if msg.get("id") == rid:
                    return msg

        def notify(self, method: str, params: dict):
            self.send({"jsonrpc": "2.0", "method": method, "params": params})

        def close(self):
            try:
                self.request("shutdown", {})
                self.notify("exit", {})
            except Exception:
                pass
            self.proc.wait(timeout=10)


    class L72DerefTests(unittest.TestCase):
        def setUp(self):
            work = tempfile.TemporaryDirectory(prefix="l72-")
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
                [str(TOOL), *args],
                cwd=self.root,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=120,
            )

        def run_ok(self, name: str, source: str):
            src = self.root / f"{name}.agni"
            src.write_text(source, encoding="utf-8")
            res = self.invoke("run", str(src), "--std-root", str(STD_ROOT))
            self.assertEqual(res.returncode, 0, (name, res.returncode, res.stdout, res.stderr))

        def check_report(self, name: str, source: str, extra_args=()):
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
                *extra_args,
            )
            return res.returncode, json.loads(res.stdout), res.stderr

        def check_reject(self, name: str, source: str, code: str):
            rc, report, stderr = self.check_report(name, source)
            self.assertNotEqual(rc, 0, (name, report, stderr))
            codes = {d["code"] for d in report["diagnostics"] if d["severity"] == "error"}
            self.assertIn(code, codes, (name, report))
            return report

        def test_deref_deref_mut_receiver_and_field_chains(self):
            self.run_ok(
                "deref_methods_and_fields",
                """module test;
import std::ops;
import std::string;

struct Inner {
    pub count: i32;
    pub cb: fn(i32): i32;
}

fn Inner.get(): i32 {
    return self.count;
}

mut fn Inner.inc(delta: i32) {
    self.count += delta;
}

struct BoxWrap<T>: ops::Deref, ops::DerefMut {
    val: T;
}
type BoxWrap::Target = T;

fn BoxWrap.deref(): &T from self {
    return &self.val;
}

mut fn BoxWrap.deref_mut(): &mut T from self {
    return &mut self.val;
}

struct Outer<T>: ops::Deref, ops::DerefMut {
    mid: T;
}
type Outer::Target = T;

fn Outer.deref(): &T from self {
    return &self.mid;
}

mut fn Outer.deref_mut(): &mut T from self {
    return &mut self.mid;
}

fn mul2(x: i32): i32 { return x * 2; }

fn main(): i32 {
    var b = BoxWrap<Inner> { val: Inner { count: 10, cb: mul2 } };
    // Shared field reads work concurrently via Deref (not DerefMut)
    let r1 = &b.count;
    let r2 = &b.count;
    if (*r1 + *r2 != 20) { return 1; }

    // Mutating field write and &mut method call upgrade to DerefMut
    b.count += 5;
    b.inc(3);
    if (b.get() != 18) { return 2; }
    if (b.cb(4) != 8) { return 3; }

    // Multi-step chained deref (Outer -> BoxWrap -> Inner)
    var chain = Outer<BoxWrap<Inner>> { mid: BoxWrap<Inner> { val: Inner { count: 1, cb: mul2 } } };
    chain.inc(9);
    chain.count += 2;
    if (chain.get() != 12) { return 4; }

    // std::ops::Reverse<T> via Deref/DerefMut lang items
    var rev = ops::Reverse<Inner> { value: Inner { count: 3, cb: mul2 } };
    rev.inc(4);
    if (rev.count != 7) { return 5; }

    // Sealed builtin Target methods (StringView / array len through Deref)
    let arr_box = BoxWrap<i32[3]> { val: [1, 2, 3] };
    if (arr_box.len() != 3) { return 6; }

    let str_box = BoxWrap<string::String> { val: string::String::from("abc") };
    if (str_box.view().bytes().len() != 3) { return 7; }

    return 0;
}
""",
            )

        def test_own_member_wins_and_emits_shadow_lint(self):
            src = """module test;
import std::ops;

struct Inner {
    pub value: i32;
}
fn Inner.tag(): i32 { return 10; }
fn Inner.only_inner(): i32 { return 7; }

struct Outer: ops::Deref, ops::DerefMut {
    inner: Inner;
    pub value: i32;
}
type Outer::Target = Inner;

fn Outer.deref(): &Inner from self { return &self.inner; }
mut fn Outer.deref_mut(): &mut Inner from self { return &mut self.inner; }
fn Outer.tag(): i32 { return 99; }

fn main(): i32 {
    let o = Outer { inner: Inner { value: 1 }, value: 50 };
    if (o.value != 50) { return 1; }
    if (o.tag() != 99) { return 2; }
    if (o.only_inner() != 7) { return 3; }
    return 0;
}
"""
            self.run_ok("own_wins", src)
            rc, report, stderr = self.check_report("shadow_lint", src, extra_args=("--lint",))
            self.assertEqual(rc, 0, (report, stderr))
            warnings = [d for d in report["diagnostics"] if d["severity"] == "warning" and d["code"] == "W0936"]
            self.assertGreaterEqual(len(warnings), 2, report)
            rules = {w.get("rule") for w in warnings}
            self.assertIn("shadow.deref-member", rules, warnings)
            places = {w.get("attempted", {}).get("place") for w in warnings}
            self.assertIn("Outer.value", places, warnings)
            self.assertIn("Outer.tag", places, warnings)

        def test_deref_boundaries_readonly_ambiguity_no_coercion_and_mutex(self):
            # Read-only Deref rejects mutable write and &mut method
            ro_head = """module test;
import std::ops;
struct Inner { pub count: i32; }
mut mut fn Inner.inc() { self.count += 1; }
struct Ro<T>: ops::Deref { val: T; }
type Ro::Target = T;
fn Ro.deref(): &T from self { return &self.val; }
"""
            self.check_reject(
                "ro_field_write",
                ro_head + "fn main(): i32 { var r = Ro<Inner> { val: Inner { count: 1 } }; r.count = 2; return 0; }\n",
                "E0104",
            )
            self.check_reject(
                "ro_mut_method",
                ro_head + "fn main(): i32 { var r = Ro<Inner> { val: Inner { count: 1 } }; r.inc(); return 0; }\n",
                "E0104",
            )
            # Immutable binding of DerefMut rejects mutation
            self.check_reject(
                "let_deref_mut_rejects_write",
                """module test;
import std::ops;
struct Inner { pub count: i32; }
struct Rw<T>: ops::Deref, ops::DerefMut { val: T; }
type Rw::Target = T;
fn Rw.deref(): &T from self { return &self.val; }
mut fn Rw.deref_mut(): &mut T from self { return &mut self.val; }
fn main(): i32 { let r = Rw<Inner> { val: Inner { count: 1 } }; r.count = 2; return 0; }
""",
                "E0104",
            )
            # No implicit deref coercion on ordinary arguments / references
            self.check_reject(
                "no_implicit_deref_coercion",
                ro_head + "fn takes(r: &Inner): i32 { return r.count; }\nfn main(): i32 { let r = Ro<Inner> { val: Inner { count: 1 } }; return takes(&r); }\n",
                "E0102",
            )
            # Mutex<T> never auto-locks / auto-derefs
            self.check_reject(
                "mutex_never_auto_derefs",
                """module test;
import std::sync::mutex::Mutex;
struct Counter { pub count: i32; }
fn main(): i32 {
    let m = Mutex<Counter>::new(Counter { count: 0 });
    discard m.count;
    return 0;
}
""",
                "E0100",
            )
            # Ambiguous candidates through Deref reject cleanly
            self.check_reject(
                "ambiguous_target_interfaces",
                """module test;
import std::ops;
interface A { fn ping(): i32; }
interface B { fn ping(): i32; }
struct Target: A, B { x: i32; }
fn Target::A.ping(): i32 { return 1; }
fn Target::B.ping(): i32 { return 2; }
struct Wrap: ops::Deref { t: Target; }
type Wrap::Target = Target;
fn Wrap.deref(): &Target from self { return &self.t; }
fn main(): i32 { let w = Wrap { t: Target { x: 0 } }; return w.ping(); }
""",
                "E0416",
            )
            # Cyclic Deref hits bounded step limit
            self.check_reject(
                "cyclic_deref_bounded",
                """module test;
import std::ops;
struct Cycle: ops::Deref { v: i32; }
type Cycle::Target = Cycle;
fn Cycle.deref(): &Cycle from self { return self; }
fn main(): i32 { let c = Cycle { v: 1 }; return c.missing_field; }
""",
                "E0102",
            )

        def test_lsp_hover_shows_deref_steps(self):
            src = self.root / "hover_deref.agni"
            text = """module main;
import std::ops;

struct Inner {
    pub count: i32;
}
fn Inner.get(): i32 { return self.count; }
mut fn Inner.inc() { self.count += 1; }

struct BoxWrap<T>: ops::Deref, ops::DerefMut {
    val: T;
}
type BoxWrap::Target = T;
fn BoxWrap.deref(): &T from self { return &self.val; }
mut fn BoxWrap.deref_mut(): &mut T from self { return &mut self.val; }

fn main(): i32 {
    var b = BoxWrap<Inner> { val: Inner { count: 1 } };
    b.count = 2;
    b.inc();
    return b.get();
}
"""
            src.write_text(text, encoding="utf-8")
            lines = text.splitlines()

            def pos_of(needle: str):
                for lno, line in enumerate(lines):
                    col = line.find(needle)
                    if col >= 0:
                        return {"line": lno, "character": col + 1}
                raise AssertionError(f"missing {needle}")

            client = _LspClient(self.root, self.env)
            try:
                init = client.request(
                    "initialize",
                    {
                        "processId": None,
                        "rootUri": _file_uri(self.root),
                        "capabilities": {},
                        "initializationOptions": {"stdRoot": str(STD_ROOT)},
                    },
                )
                self.assertIn("result", init, init)
                client.notify("initialized", {})
                file_uri = _file_uri(src)
                client.notify(
                    "textDocument/didOpen",
                    {"textDocument": {"uri": file_uri, "languageId": "cairn", "version": 1, "text": text}},
                )

                field_hover = client.request(
                    "textDocument/hover",
                    {"textDocument": {"uri": file_uri}, "position": pos_of("count = 2")},
                )
                field_val = field_hover["result"]["contents"]["value"]
                self.assertIn("Via deref:", field_val, field_val)
                self.assertIn("deref_mut", field_val, field_val)

                inc_hover = client.request(
                    "textDocument/hover",
                    {"textDocument": {"uri": file_uri}, "position": pos_of("inc();")},
                )
                inc_val = inc_hover["result"]["contents"]["value"]
                self.assertIn("Via deref:", inc_val, inc_val)
                self.assertIn("deref_mut", inc_val, inc_val)

                get_hover = client.request(
                    "textDocument/hover",
                    {"textDocument": {"uri": file_uri}, "position": pos_of("get();")},
                )
                get_val = get_hover["result"]["contents"]["value"]
                self.assertIn("Via deref:", get_val, get_val)
                self.assertIn("Deref::deref", get_val, get_val)
            finally:
                client.close()

        def test_mismatched_deref_mut_target_rejected(self):
            res = self.check_reject(
                "mismatched_deref_mut_target",
                """module test;
import std::ops;

struct Small {
    pub x: i32;
}

struct Big {
    pub x: i32;
    pub pad: i64;
}

struct Bad: ops::Deref, ops::DerefMut {
    a: Small;
    b: Big;
}
type Bad::ops::Deref::Target = Small;
type Bad::ops::DerefMut::Target = Big;

fn Bad.deref(): &Small from self {
    return &self.a;
}

mut fn Bad.deref_mut(): &mut Big from self {
    return &mut self.b;
}

fn main(): i32 {
    var bad = Bad { a: Small { x: 1 }, b: Big { x: 2, pad: 3 } };
    bad.x = 4;
    return 0;
}
""",
                "E0102",
            )
            self.assertTrue(any("DerefMut Target" in d["message"] for d in res["diagnostics"]), res)

    return [("DerefTests", L72DerefTests)]


def _section_closure_typing() -> list[tuple[str, type[unittest.TestCase]]]:
    """L7.3 tests: contextual closure typing, generic U inference, LD-032 strictness, B3, and bare FnMut sugar."""

    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest


    ROOT = _AGNI_REPO_ROOT


    def _default_compiler() -> Path:
        exe = "agni.exe" if os.name == "nt" else "agni"
        for build_dir in ("build-release", "build", "build-debug"):
            candidate = ROOT / build_dir / exe
            if candidate.is_file():
                return candidate.resolve()
        return (ROOT / "build-release" / exe).resolve()


    COMPILER = get_compiler()


    class L73ClosureTypingTests(unittest.TestCase):
        def setUp(self):
            work = tempfile.TemporaryDirectory(prefix="l73-")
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
                timeout=120,
            )

        def build_and_run(self, name: str, source: str, expected_exit: int = 0):
            src = self.root / f"{name}.agni"
            exe = self.root / (f"{name}.exe" if os.name == "nt" else name)
            src.write_text(source, encoding="utf-8")
            res = self.invoke("build", str(src), "-o", str(exe), "--cache-root", str(self.root / "cache"))
            self.assertEqual(res.returncode, 0, (name, res.stdout, res.stderr))
            run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
            self.assertEqual(run.returncode, expected_exit, (name, run.stdout, run.stderr))
            return run

        def check_reject(self, name: str, source: str, expected_codes):
            src = self.root / f"{name}.agni"
            src.write_text(source, encoding="utf-8")
            res = self.invoke(
                "check", "-j", "1", str(src), "--format", "json", "--cache-root", str(self.root / "cache")
            )
            self.assertNotEqual(res.returncode, 0, (name, res.stdout, res.stderr))
            report = json.loads(res.stdout)
            codes = [d["code"] for d in report["diagnostics"] if d["severity"] == "error"]
            self.assertTrue(any(c in expected_codes for c in codes), (name, expected_codes, report))
            return codes, report

        def test_all_immediate_contexts(self):
            source = """module main;

struct Holder {
    mapper: fn(i32): i32;
}

fn apply_bound<F: Fn(i32): i32>(x: i32, f: F): i32 {
    return f(x);
}

fn apply_mut_bound<F: FnMut(i32): i32>(x: i32, var f: F): i32 {
    return f(x) + f(x);
}

fn apply_once_bound<F: FnOnce(i32): i32>(x: i32, f: F): i32 {
    return f(x);
}

fn apply_dyn_ref(x: i32, f: &Fn(i32): i32): i32 {
    return f(x);
}

fn apply_fn_ptr(x: i32, f: fn(i32): i32): i32 {
    return f(x);
}

fn apply_owned(x: i32, f: own FnOnce(i32): i32): i32 {
    return f(x);
}

fn make_returned(bias: i32): own FnOnce(i32): i32 {
    return new fn [move bias](x) => x + bias;
}

fn make_returned_ptr(): fn(i32): i32 {
    return fn(x) {
        return x * 3;
    };
}

fn generic_pass<T>(x: T, f: fn(T): T): T {
    return f(move x);
}

fn main(): i32 {
    let offset: i32 = 10;
    var acc: i32 = 1;

    // 1. Generic Fn / FnMut / FnOnce bounds (both => and block body, capturing & non-capturing).
    assert(apply_bound(5, fn(x) => x + offset) == 15, "Fn bound");
    assert(apply_mut_bound(4, fn(x) {
        acc += x;
        return acc;
    }) == 14, "FnMut bound block");
    let boxed_in = 7;
    assert(apply_once_bound(3, fn [move boxed_in](x) => x + boxed_in) == 10, "FnOnce bound");

    // 2. &Fn reference context.
    assert(apply_dyn_ref(6, &fn(x) => x + offset) == 16, "arg &Fn");

    // 3. own Fn / own FnOnce via new fn [move ...].
    let k: i32 = 20;
    let owned_cb: own Fn(i32): i32 = new fn [move k](x) => x + k;
    assert(owned_cb(2) == 22, "typed let own Fn");
    let k2: i32 = 12;
    assert(apply_owned(5, new fn [move k2](x) => x + k2) == 17, "inline own FnOnce");
    assert(apply_owned(5, make_returned(30)) == 35, "return own FnOnce");

    // 4. fn(...) pointer context (typed let, arg, struct field, return).
    let fp: fn(i32): i32 = fn(x) => x + 1;
    assert(fp(9) == 10, "typed let fn ptr");
    assert(apply_fn_ptr(8, fn(x) { return x + 2; }) == 10, "arg fn ptr block");
    let h = Holder { mapper: fn(x) => x * 2 };
    assert((h.mapper)(7) == 14, "struct field");
    let ret_fp = make_returned_ptr();
    assert(ret_fp(4) == 12, "return fn ptr");

    // 5. Generic enclosing fn parameter filled into untyped closure parameter.
    assert(generic_pass(21, fn(x) => x + 1) == 22, "generic_pass");
    return 0;
}
"""
            self.build_and_run("immediate_contexts", source, expected_exit=0)

        def test_generic_u_inferred_for_iter_map_and_result_map_err(self):
            source = """module main;
import std::iter;
import std::result;
import std::slice;

enum LowErr {
    io { code: i32 },
}

enum HighErr {
    wrapped { tag: i32, cause: LowErr },
}

fn step(fail: bool): i32 fails LowErr {
    if (fail) {
        return err(LowErr::io { code: 42 });
    }
    return ok(10);
}

fn map_wrap(fail: bool): i32 fails HighErr {
    let v = try step(fail).map_err(fn(e) => HighErr::wrapped { tag: 7, cause: e });
    return ok(v + 5);
}

fn main(): i32 {
    // Result.map_err: parameter `e` inferred as LowErr, return `E2` inferred as HighErr from `=>`.
    assert(map_wrap(false).unwrap_or(0) == 15, "map_err ok");
    match map_wrap(true) {
        ok(_) => { assert(false, "expected err"); },
        err(e) => {
            match e {
                .wrapped { tag, cause } => {
                    assert(tag == 7, "tag");
                    match cause {
                        .io { code } => { assert(code == 42, "code"); },
                    }
                },
            }
        },
    }

    // Iter.map: parameter `x` inferred as &i32 from SliceIter, `U` inferred as i64 from `=>`.
    let arr: i32[3] = [1, 2, 3];
    var sum: i64 = 0;
    var mapped = iter::from(arr[0..3].iter()).map(fn(x) => (*x as i64) * 10);
    while (true) {
        if let v = mapped.next() {
            sum += v;
        } else {
            break;
        }
    }
    assert(sum == 60, "iter map U=i64");
    return 0;
}
"""
            self.build_and_run("generic_u_map", source, expected_exit=0)

        def test_bare_fn_anonymous_bound_sugar(self):
            source = """module main;

fn apply_twice(x: i32, f: Fn(i32): i32): i32 {
    return f(f(x));
}

fn accum(n: i32, var f: FnMut(i32): i32): i32 {
    var i: i32 = 0;
    var total: i32 = 0;
    while (i < n) {
        total += f(i);
        i += 1;
    }
    return total;
}

fn consume_with<T>(x: T, f: FnOnce(T): i32): i32 {
    return f(move x);
}

struct Acc {
    base: i32;
}

fn Acc.run(var f: FnMut(i32): i32): i32 {
    return f(self.base);
}

fn main(): i32 {
    let bump: i32 = 3;
    assert(apply_twice(5, fn(x) => x + bump) == 11, "bare Fn sugar");

    var running: i32 = 0;
    let total = accum(4, fn(i) {
        running += i + 1;
        return running;
    });
    // i=0 -> 1, i=1 -> 3, i=2 -> 6, i=3 -> 10 => 20
    assert(total == 20, "bare FnMut sugar");

    let owned_v: i32 = 17;
    assert(consume_with<i32>(5, fn [move owned_v](x) => x + owned_v) == 22, "explicit T with bare FnOnce");

    let a = Acc { base: 9 };
    var mult: i32 = 2;
    assert(a.run(fn(v) {
        mult += 1;
        return v * mult;
    }) == 27, "method bare FnMut sugar");
    return 0;
}
"""
            self.build_and_run("bare_fn_sugar", source, expected_exit=0)

        def test_ld032_missing_context_never_consults_later_calls_and_b3(self):
            # 1. Missing immediate context rejects untyped params immediately (even when later calls exist).
            self.check_reject(
                "later_call_not_consulted",
                """module main;

fn main() {
    let f = fn(x) => x + 1;
    let y: i32 = f(10);
    discard y;
}
""",
                {"E0102"},
            )

            # 2. Missing context with capturing untyped param rejects at the literal.
            self.check_reject(
                "missing_context_capturing",
                """module main;

fn main() {
    let k: i32 = 1;
    let f = fn(x) => x + k;
    discard f(2);
}
""",
                {"E0102"},
            )

            # 3. Locally typed parameters without immediate context infer `=>` return type.
            self.build_and_run(
                "local_typed_infers_expr",
                """module main;

fn main(): i32 {
    let f = fn(x: i32) => x + 2;
    assert(f(40) == 42, "inferred i32 result");
    return 0;
}
""",
                expected_exit=0,
            )

            # 4. B3 regression: reject silent void fallback when `=>` expression returns non-void into `fn()`.
            self.check_reject(
                "b3_reject_silent_void_untyped",
                """module main;

fn main() {
    let f: fn(i32) = fn(x) => x + 1;
    f(1);
}
""",
                {"E0102"},
            )

            # 5. B3 regression: `=>` returning void into value-requiring generic `U` fails cleanly.
            self.check_reject(
                "b3_reject_void_generic_u",
                """module main;
import std::result;

enum Err { e }
fn noop(_: Err) {}
fn produce(): i32 fails Err { return err(.e); }

fn main() {
    discard produce().map_err(fn(e) => noop(e));
}
""",
                {"E0102"},
            )

        def test_review_round1_regressions(self):
            # 1. `fn(x): R {}` with omitted param and explicit `: R` checks body cleanly,
            # and nested closure inside bare `Fn` parameter inherits synthetic `$Fn*` generic.
            self.build_and_run(
                "block_explicit_ret_and_nested_bare_fn",
                """module main;

fn wrap_apply(x: i32, f: Fn(i32): i32): i32 {
    let forward = fn(y: i32): i32 => f(y);
    return forward(x) + f(x + 1);
}

fn call_block(x: i32, f: fn(i32): i32): i32 => f(x);

fn take_ref<F: Fn(&i32): &i32>(f: F, v: &i32): &i32 from v => f(v);

fn main(): i32 {
    let a = call_block(10, fn(x): i32 { return x * 2; });
    assert(a == 20, "fn(x): R block with filled param");
    let k: i32 = 5;
    assert(wrap_apply(3, fn(n) => n + k) == 17, "nested closure capturing bare Fn param");
    let v: i32 = 42;
    let r = take_ref(fn(p) { discard k; return p; }, &v);
    assert(*r == 42, "block closure omitting : R with borrow_source");
    return 0;
}
""",
                expected_exit=0,
            )

            # 2. Block closure `fn(x): i32 {}` omitting body return must be caught by body() check.
            self.check_reject(
                "block_omitted_param_body_checked",
                """module main;
fn call_block(x: i32, f: fn(i32): i32): i32 => f(x);
fn main() {
    discard call_block(1, fn(x): i32 {});
}
""",
                {"E0108"},
            )

            # 3. Block closure omitting `: R` into `&mut i32` result from `&i32` input validates borrow_source.
            self.check_reject(
                "block_omitted_ret_borrow_exclusive_reject",
                """module main;
fn take_mut<F: Fn(&i32): &mut i32>(f: F, x: &mut i32): &mut i32 from x => f(x);
fn main() {
    let k: i32 = 1;
    var v: i32 = 1;
    discard take_mut(fn(p) { discard k; return p; }, &mut v);
}
""",
                {"E0201", "E0203", "E0204"},
            )

        def test_cr037_closure_shared_container_mut_result_matches_fn(self):
            self.check_reject(
                "cr037_fn_shared_container_reject",
                """module main;
ref struct Hold { r: &mut i32; }
fn bad(h: &Hold): &mut i32 from h { return h.r; }
fn main() {}
""",
                {"E0204"},
            )
            self.check_reject(
                "cr037_closure_shared_container_reject",
                """module main;
ref struct Hold { r: &mut i32; }
fn main() {
    let f = fn(h: &Hold): &mut i32 => h.r;
    var v: i32 = 1;
    let h = Hold { r: &mut v };
    discard f(&h);
}
""",
                {"E0204"},
            )
            self.check_reject(
                "cr037_closure_shared_container_inferred_reject",
                """module main;
ref struct Hold { r: &mut i32; }
fn main() {
    var v: i32 = 1;
    let h = Hold { r: &mut v };
    let cap: i32 = 0;
    let f = fn(x: &Hold) => x.r;
    discard cap;
    discard f(&h);
}
""",
                {"E0204"},
            )
            self.build_and_run(
                "cr037_closure_exclusive_and_owned_accept",
                """module main;
ref struct Hold { r: &mut i32; }
fn main(): i32 {
    var v: i32 = 10;
    var h1 = Hold { r: &mut v };
    let cap: i32 = 0;
    let f_mut = fn(h: &mut Hold): &mut i32 {
        discard cap;
        return &mut *h.r;
    };
    let r1 = f_mut(&mut h1);
    *r1 += 5;
    if (v != 15) { return 1; }
    return 0;
}
""",
                expected_exit=0,
            )

    return [("ClosureTypingTests", L73ClosureTypingTests)]


def _section_fnonce_and_defer() -> list[tuple[str, type[unittest.TestCase]]]:
    import json
    import subprocess
    import sys
    import tempfile
    import unittest
    from pathlib import Path

    ROOT = _AGNI_REPO_ROOT
    COMPILER = (
        get_compiler()
        if len(sys.argv) > 1
        else ROOT / "build-release" / "agni.exe"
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
                "fn take(cb: &mut FnOnce(&Context): i32 + Transfer): i32 { let c = Context::none(); return cb(&c); }\n"
                "fn main(): i32 { return take(fn(ctx: &Context): i32 { discard ctx; return 0; }); }\n",
                ["E0102"],
            )
            self.check_reject(
                "bare_borrowing_closure_to_ref_fnonce",
                "module t;\n"
                "import std::context::Context;\n"
                "fn take(cb: &mut FnOnce(&Context): i32 + Transfer): i32 { let c = Context::none(); return cb(&c); }\n"
                "fn main(): i32 { var x = 7; return take(fn(ctx: &Context): i32 { discard ctx; return x; }); }\n",
                ["E0102"],
            )
            self.check_reject(
                "bare_moving_closure_to_ref_fnonce",
                "module t;\n"
                "import std::context::Context;\n"
                "fn take(cb: &mut FnOnce(&Context): i32 + Transfer): i32 { let c = Context::none(); return cb(&c); }\n"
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

mut fn Buf.push(n: i32) {
    self.val += n;
}

mut fn Buf.flush() {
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

    return [("L77FnOnceAndLazyDeferTests", L74L77FnOnceAndLazyDeferTests)]


def _section_result_adapters() -> list[tuple[str, type[unittest.TestCase]]]:
    """L7.5 tests: Result as a sealed std owner with cause-preserving, zero-allocation adapters."""

    import json
    import os
    from pathlib import Path
    import re
    import subprocess
    import sys
    import tempfile
    import unittest


    ROOT = _AGNI_REPO_ROOT


    def _default_compiler() -> Path:
        exe = "agni.exe" if os.name == "nt" else "agni"
        for build_dir in ("build-release", "build", "build-debug"):
            candidate = ROOT / build_dir / exe
            if candidate.is_file():
                return candidate.resolve()
        return (ROOT / "build-release" / exe).resolve()


    COMPILER = get_compiler()


    class L75ResultAdaptersTests(unittest.TestCase):
        def setUp(self):
            work = tempfile.TemporaryDirectory(prefix="l75-")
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
                timeout=120,
            )

        def build_and_run(self, name: str, source: str, expected_exit: int = 0, extra_args=()):
            src = self.root / f"{name}.agni"
            exe = self.root / (f"{name}.exe" if os.name == "nt" else name)
            src.write_text(source, encoding="utf-8")
            res = self.invoke(
                "build", str(src), "-o", str(exe), "--cache-root", str(self.root / "cache"), *extra_args
            )
            self.assertEqual(res.returncode, 0, (name, res.stdout, res.stderr))
            run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
            self.assertEqual(run.returncode, expected_exit, (name, run.stdout, run.stderr))
            return res, run

        def check_reject(self, name: str, source: str, expected_codes):
            src = self.root / f"{name}.agni"
            src.write_text(source, encoding="utf-8")
            res = self.invoke(
                "check", "-j", "1", str(src), "--format", "json", "--cache-root", str(self.root / "cache")
            )
            self.assertNotEqual(res.returncode, 0, (name, res.stdout, res.stderr))
            report = json.loads(res.stdout)
            codes = [d["code"] for d in report["diagnostics"] if d["severity"] == "error"]
            self.assertTrue(any(c in expected_codes for c in codes), (name, expected_codes, report))
            return codes, report

        def test_all_result_adapters_and_try_map_err_chains(self):
            source = """module main;
import std::result;

enum LowErr {
    io { code: i32 },
    eof,
}

enum MidErr {
    parse { line: i32, cause: LowErr },
    empty,
}

enum TopErr {
    wrapped wraps MidErr,
    mapped { tag: i32, cause: MidErr },
    fallback,
}

fn read_step(flag: i32): i32 fails LowErr {
    if (flag == 1) {
        return err(LowErr::io { code: 42 });
    }
    if (flag == 2) {
        return err(LowErr::eof);
    }
    return ok(flag + 10);
}

fn parse_step(flag: i32): i32 fails MidErr {
    let v = try read_step(flag).map_err(fn(e: LowErr) => MidErr::parse { line: 7, cause: e });
    return ok(v * 2);
}

fn wrapped_top(flag: i32): i32 fails TopErr {
    // Exact `wraps` semantics remain unchanged alongside `std::result`.
    let v = try parse_step(flag);
    return ok(v + 1);
}

fn mapped_top(flag: i32): i32 fails TopErr {
    let v = try parse_step(flag).map_err(fn(m: MidErr) => TopErr::mapped { tag: 99, cause: m });
    return ok(v + 3);
}

fn or_err_top(flag: i32): i32 fails TopErr {
    let v = try read_step(flag).or_err(TopErr::fallback);
    return ok(v + 5);
}

fn compute_with_capture(flag: i32, bias: i32): i32 {
    return read_step(flag).unwrap_or_else(fn(e: LowErr): i32 {
        match e {
            .io { code } => { return code + bias; }
            .eof => { return bias; }
        }
    });
}

fn main(): i32 {
    // 1. is_ok / is_err do not consume the Result.
    let r_ok = read_step(5);
    assert(r_ok.is_ok(), "expected ok");
    assert(!r_ok.is_err(), "expected not err");
    assert(r_ok.unwrap_or(0) == 15, "unwrap_or ok");

    let r_err = read_step(1);
    assert(!r_err.is_ok(), "expected not ok");
    assert(r_err.is_err(), "expected err");
    assert(r_err.unwrap_or(77) == 77, "unwrap_or err");

    // 2. ok() / err() convert to Option.
    if let v = read_step(3).ok() {
        assert(v == 13, "ok() some");
    } else {
        assert(false, "ok() expected some");
    }
    assert(read_step(1).ok() == null, "ok() on err should be null");
    assert(read_step(3).err() == null, "err() on ok should be null");
    if let e = read_step(1).err() {
        match e {
            .io { code } => { assert(code == 42, "err() code"); }
            .eof => { assert(false, "err() wrong variant"); }
        }
    } else {
        assert(false, "err() expected some");
    }

    // 3. unwrap_or_else passes error payload to closure.
    assert(compute_with_capture(5, 100) == 15, "unwrap_or_else ok");
    assert(compute_with_capture(1, 100) == 142, "unwrap_or_else io");
    assert(compute_with_capture(2, 100) == 100, "unwrap_or_else eof");

    // 4. try + map_err chains preserve causes across two layers.
    match mapped_top(1) {
        ok(_) => { assert(false, "expected err"); },
        err(e) => {
            match e {
                .mapped { tag, cause } => {
                    assert(tag == 99, "mapped tag");
                    match cause {
                        .parse { line, cause } => {
                            assert(line == 7, "parse line");
                            match cause {
                                .io { code } => { assert(code == 42, "inner io code"); }
                                .eof => { assert(false, "inner expected io"); }
                            }
                        }
                        .empty => { assert(false, "expected parse"); }
                    }
                }
                _ => { assert(false, "expected mapped"); }
            }
        },
    }
    assert(mapped_top(5).unwrap_or(-1) == 33, "mapped_top ok");

    // 5. wraps exact semantics unchanged.
    match wrapped_top(2) {
        ok(_) => { assert(false, "expected wrapped err"); },
        err(e) => {
            match e {
                .wrapped { cause } => {
                    match cause {
                        .parse { line, cause } => {
                            assert(line == 7, "wrapped line");
                            match cause {
                                .eof => {}
                                .io { code } => { discard code; assert(false, "expected eof"); }
                            }
                        }
                        .empty => { assert(false, "expected parse"); }
                    }
                }
                _ => { assert(false, "expected wrapped"); }
            }
        },
    }
    assert(wrapped_top(5).unwrap_or(-1) == 31, "wrapped_top ok");

    // 6. or_err replaces error with explicit fallback error without allocation.
    assert(or_err_top(5).unwrap_or(-1) == 20, "or_err ok");
    match or_err_top(1) {
        ok(_) => { assert(false, "expected fallback"); },
        err(e) => {
            match e {
                .fallback => {}
                _ => { assert(false, "expected fallback variant"); }
            }
        },
    }
    return 0;
}
"""
            self.build_and_run("adapters_ok", source, expected_exit=0)

        def test_zero_hidden_allocation_in_emitted_ir(self):
            source = """module main;
import std::result;

enum Inner {
    bad { code: i32 },
}

enum Outer {
    wrapped { cause: Inner },
    fixed,
}

fn step(fail: bool): i32 fails Inner {
    if (fail) {
        return err(Inner::bad { code: 9 });
    }
    return ok(11);
}

pub fn chain_map_err(fail: bool): i32 fails Outer {
    let v = try step(fail).map_err(fn(e: Inner) => Outer::wrapped { cause: e });
    return ok(v + 1);
}

pub fn chain_or_err(fail: bool): i32 fails Outer {
    let v = try step(fail).or_err(Outer::fixed);
    return ok(v + 2);
}

fn main(): i32 {
    let a = chain_map_err(false).unwrap_or(0);
    let b = chain_or_err(true).unwrap_or(5);
    assert(a == 12 && b == 5, "zero alloc chain values");
    return 0;
}
"""
            self.build_and_run("zero_alloc", source, expected_exit=0, extra_args=("--emit-llvm",))
            cache_dir = self.root / "cache"
            ll_files = list(cache_dir.rglob("*.ll"))
            self.assertTrue(ll_files, ("expected emitted LLVM IR in cache", list(cache_dir.rglob("*"))))
            ir_text = "\n".join(p.read_text(encoding="utf-8", errors="ignore") for p in ll_files)
            self.assertIn("Result.map_err", ir_text)
            self.assertIn("Result.or_err", ir_text)
            self.assertIn("Result.unwrap_or", ir_text)
            self.assertIsNone(
                re.search(r"call[^\n]*@agni_allocate", ir_text),
                "Result adapters must not call agni_allocate",
            )

        def test_result_owner_is_sealed_and_hints_std_result(self):
            # 1. Calling Result adapter without `import std::result;` gives import hint in E0102.
            _, report = self.check_reject(
                "missing_import",
                """module main;

enum E { fail }
fn produce(): i32 fails E { return ok(1); }

fn main(): i32 {
    return produce().unwrap_or(0);
}
""",
                {"E0102"},
            )
            rendered = json.dumps(report)
            self.assertIn("std::result", rendered)

            # 2. User modules cannot define inherent methods on sealed built-in `Result` (E0415).
            self.check_reject(
                "user_sealed_result_forbidden",
                """module main;

fn Result.custom(): bool {
    return true;
}

fn main() {}
""",
                {"E0415"},
            )

        def test_no_allocating_context_method(self):
            # LD-016: Result does not provide a generic allocating `.context("...")` method.
            self.check_reject(
                "no_context_method",
                """module main;
import std::result;

enum E { fail }
fn produce(): i32 fails E { return err(.fail); }

fn main() {
    discard produce().context("msg");
}
""",
                {"E0102"},
            )

    return [("ResultAdaptersTests", L75ResultAdaptersTests)]


def _section_cleanup_and_hovers() -> list[tuple[str, type[unittest.TestCase]]]:
    """L7.6 Cleanup Matrix Traces (Design s8, p10-p16) and LSP Ownership Hovers (D7.4)."""

    import json
    import os
    from pathlib import Path
    import queue
    import subprocess
    import tempfile
    import threading
    import unittest
    from urllib.parse import quote


    ROOT = _AGNI_REPO_ROOT
    DEFAULT_CLI = get_compiler()


    def uri(path: Path) -> str:
        text = path.resolve().as_posix()
        return "file://" + ("" if text.startswith("/") else "/") + quote(text, safe="/:")


    def lsp_position(text: str, needle: str, occurrence: int = 0, inside: int = 1):
        idx = -1
        for _ in range(occurrence + 1):
            idx = text.index(needle, idx + 1)
        target = idx + inside
        before = text[:target]
        line = before.count("\n")
        col = len(before.rsplit("\n", 1)[-1])
        return {"line": line, "character": col}


    class LspClient:
        def __init__(self, tool: Path, cwd: Path):
            self.proc = subprocess.Popen(
                [str(tool), "lsp", "--stdio"],
                stdin=subprocess.PIPE,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                cwd=cwd,
            )
            self.inbox: queue.Queue = queue.Queue()
            self.seen = []
            self.next_id = 0
            threading.Thread(target=self._read, daemon=True).start()
            self._init()

        def _read(self):
            stream = self.proc.stdout
            try:
                while True:
                    length = None
                    while True:
                        line = stream.readline()
                        if not line:
                            self.inbox.put(None)
                            return
                        if line == b"\r\n":
                            break
                        name, _, value = line.decode().partition(":")
                        if name.lower() == "content-length":
                            length = int(value)
                    body = stream.read(length)
                    self.inbox.put(json.loads(body))
            except Exception:
                self.inbox.put(None)

        def _send(self, msg):
            raw = json.dumps(msg).encode()
            self.proc.stdin.write(f"Content-Length: {len(raw)}\r\n\r\n".encode() + raw)
            self.proc.stdin.flush()

        def _request(self, method, params):
            self.next_id += 1
            rid = self.next_id
            self._send({"jsonrpc": "2.0", "id": rid, "method": method, "params": params})
            for msg in self.seen:
                if msg.get("id") == rid:
                    self.seen.remove(msg)
                    return msg
            while True:
                msg = self.inbox.get(timeout=30)
                if msg is None:
                    raise AssertionError("LSP server exited prematurely")
                if msg.get("id") == rid and "method" not in msg:
                    return msg
                self.seen.append(msg)

        def _init(self):
            res = self._request("initialize", {"processId": None, "rootUri": None, "capabilities": {}})
            assert "result" in res, res
            self._send({"jsonrpc": "2.0", "method": "initialized", "params": {}})

        def open(self, path: Path, text: str):
            self._send({
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {"textDocument": {"uri": uri(path), "languageId": "agni", "version": 1, "text": text}},
            })
            key = path.resolve().as_posix().lower()
            while True:
                msg = self.inbox.get(timeout=30)
                if msg is None:
                    raise AssertionError("LSP closed before diagnostics")
                if msg.get("method") == "textDocument/publishDiagnostics":
                    got = msg["params"]["uri"].lower()
                    if key.split("/")[-1] in got:
                        return msg["params"]["diagnostics"]
                else:
                    self.seen.append(msg)

        def hover(self, path: Path, text: str, needle: str, occurrence: int = 0, inside: int = 1) -> str:
            res = self._request(
                "textDocument/hover",
                {"textDocument": {"uri": uri(path)}, "position": lsp_position(text, needle, occurrence, inside)},
            )
            assert "error" not in res, res
            if not res["result"]:
                return ""
            return res["result"]["contents"]["value"]

        def stop(self) -> int:
            self._request("shutdown", {})
            self._send({"jsonrpc": "2.0", "method": "exit", "params": None})
            rc = self.proc.wait(timeout=15)
            self.proc.stdin.close()
            self.proc.stdout.close()
            self.proc.stderr.close()
            return rc


    PENDING_ONCE = (
        "struct PendingOnce: task::Operation { done: bool; }\n"
        "type PendingOnce::Output = i32;\n"
        "mut fn PendingOnce.poll(_cx: &mut task::Cx): task::Poll<i32> {\n"
        "    if (self.done) { return task::Poll<i32>::ready { value: 1 }; }\n"
        "    self.done = true;\n"
        "    return task::Poll<i32>::pending;\n"
        "}\n"
    )


    class L76CleanupAndHoversTests(unittest.TestCase):
        cli = Path(os.environ.get("AGNI_CLI") or DEFAULT_CLI).resolve()
        tmp = None

        @classmethod
        def setUpClass(cls):
            cls.tmp = tempfile.TemporaryDirectory(prefix="l7_6_")

        @classmethod
        def tearDownClass(cls):
            if cls.tmp:
                cls.tmp.cleanup()

        def run_agni(self, *args):
            env = dict(os.environ, AGNI_STD_CACHE="off", AGNI_DAEMON="off")
            return subprocess.run([str(self.cli), *args], capture_output=True, text=True, timeout=60, env=env)

        def write_case(self, name: str, source: str) -> Path:
            d = Path(self.tmp.name) / name
            d.mkdir(parents=True, exist_ok=True)
            p = d / "main.agni"
            p.write_text(source, encoding="utf-8")
            return p

        def build_and_run(self, name: str, source: str, expect_exit=0):
            src = self.write_case(name, source)
            exe = src.parent / ("prog.exe" if os.name == "nt" else "prog")
            build = self.run_agni("build", str(src), "-o", str(exe), "--format", "json")
            data = json.loads(build.stdout)
            self.assertEqual(build.returncode, 0, data)
            run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
            if expect_exit is not None:
                self.assertEqual(run.returncode, expect_exit, (run.stdout, run.stderr))
            return run

        def check_reject(self, name: str, source: str, expected_code: str):
            src = self.write_case(name, source)
            res = self.run_agni("check", str(src), "--format", "json")
            data = json.loads(res.stdout)
            self.assertNotEqual(res.returncode, 0, data)
            codes = [d["code"] for d in data["diagnostics"] if d["severity"] != "warning"]
            self.assertIn(expected_code, codes, data)

        def test_p10_reverse_drop_and_defer_across_exits(self):
            # Design §8 rows: owned with drop fn, moved-out value, lazy defer across
            # fallthrough, early return, try-error, break, and continue.
            src = (
                "module tests::l76_p10;\n"
                "import std::io::println;\n"
                "struct DropLog { id: i32; }\n"
                "drop fn DropLog(self: &mut DropLog) { discard println($\"drop {self.id}\"); }\n"
                "fn step(id: i32) { discard println($\"defer {id}\"); }\n"
                "fn pass(v: DropLog) { }\n"
                "fn try_exit(fail_now: bool): i32 fails i32 {\n"
                "    let a = DropLog { id: 1 };\n"
                "    defer step(1);\n"
                "    let b = DropLog { id: 2 };\n"
                "    if (fail_now) { return err(7); }\n"
                "    pass(move a);\n"
                "    return ok(0);\n"
                "}\n"
                "fn loop_exits(): i32 {\n"
                "    var i: i32 = 0;\n"
                "    while (i < 2) {\n"
                "        i += 1;\n"
                "        let l = DropLog { id: 10 + i };\n"
                "        defer step(10 + i);\n"
                "        if (i == 1) { continue; }\n"
                "        break;\n"
                "    }\n"
                "    return 0;\n"
                "}\n"
                "fn early(): i32 {\n"
                "    let x = DropLog { id: 20 };\n"
                "    defer step(20);\n"
                "    return 1;\n"
                "}\n"
                "fn main(): i32 {\n"
                "    match try_exit(true) { ok(_) => {}, err(_) => {}, }\n"
                "    match try_exit(false) { ok(_) => {}, err(_) => {}, }\n"
                "    discard loop_exits();\n"
                "    discard early();\n"
                "    return 0;\n"
                "}\n"
            )
            run = self.build_and_run("p10_exits", src, expect_exit=0)
            lines = [line.strip() for line in run.stdout.splitlines() if line.strip()]
            self.assertEqual(
                lines,
                [
                    # try_exit(true): reverse order b(2), defer 1, a(1)
                    "drop 2", "defer 1", "drop 1",
                    # try_exit(false): a moved into pass(move a) drops inside pass first, then defer 1? Wait b then defer 1
                    "drop 1", "drop 2", "defer 1",
                    # loop_exits i==1 continue -> defer 11, drop 11; i==2 break -> defer 12, drop 12
                    "defer 11", "drop 11", "defer 12", "drop 12",
                    # early return -> defer 20, drop 20
                    "defer 20", "drop 20",
                ],
            )

        def test_p10_p13_partial_move_and_partial_construction(self):
            # Design §8 rows: partially moved (remaining fields drop once) + partially constructed
            # (`try` in field init drops only initialized fields).
            src = (
                "module tests::l76_partial;\n"
                "import std::io::println;\n"
                "struct Item { tag: i32; }\n"
                "drop fn Item(self: &mut Item) { discard println($\"drop {self.tag}\"); }\n"
                "struct Pair { a: Item; b: Item; }\n"
                "fn take(x: Item) { discard println($\"take {x.tag}\"); }\n"
                "fn mk_item(tag: i32, fail_now: bool): Item fails i32 {\n"
                "    if (fail_now) { return err(1); }\n"
                "    return ok(Item { tag: tag });\n"
                "}\n"
                "fn partial_construct(): Pair fails i32 {\n"
                "    let p = Pair { a: try mk_item(30, false), b: try mk_item(31, true) };\n"
                "    return ok(move p);\n"
                "}\n"
                "fn partial_move() {\n"
                "    let p = Pair { a: Item { tag: 40 }, b: Item { tag: 41 } };\n"
                "    take(move p.a);\n"
                "}\n"
                "fn main(): i32 {\n"
                "    match partial_construct() { ok(_) => {}, err(_) => {}, }\n"
                "    partial_move();\n"
                "    return 0;\n"
                "}\n"
            )
            run = self.build_and_run("partial", src, expect_exit=0)
            lines = [line.strip() for line in run.stdout.splitlines() if line.strip()]
            self.assertEqual(lines, ["drop 30", "take 40", "drop 40", "drop 41"])

        def test_p11_p12_linear_consumption_and_rollback(self):
            # Design §8 rows: linear with & without destructor on fallthrough, return, try-error, break/continue.
            run_src = (
                "module tests::l76_linear_ok;\n"
                "import std::io::println;\n"
                "linear struct Txn { id: i32; }\n"
                "drop fn Txn(self: &mut Txn) { discard println($\"rollback {self.id}\"); }\n"
                "move fn Txn.commit() { discard println($\"commit {self.id}\"); }\n"
                "fn step(id: i32, fail_now: bool): i32 fails i32 {\n"
                "    let t = Txn { id: id };\n"
                "    if (fail_now) { return err(1); }\n"
                "    (move t).commit();\n"
                "    return ok(0);\n"
                "}\n"
                "fn main(): i32 {\n"
                "    match step(1, true) { ok(_) => {}, err(_) => {}, }\n"
                "    match step(2, false) { ok(_) => {}, err(_) => {}, }\n"
                "    return 0;\n"
                "}\n"
            )
            run = self.build_and_run("linear_ok", run_src, expect_exit=0)
            lines = [line.strip() for line in run.stdout.splitlines() if line.strip()]
            self.assertEqual(lines, ["rollback 1", "commit 2", "rollback 2"])
            head = "module tests::l76_linear_err;\nlinear struct Token { x: i32; }\n"
            self.check_reject("lin_fall", head + "fn main() { let t = Token { x: 1 }; }\n", "E0208")
            self.check_reject("lin_ret", head + "fn f(): i32 { let t = Token { x: 1 }; return 0; }\nfn main() {}\n", "E0208")
            self.check_reject("lin_brk", head + "fn main() { while (true) { let t = Token { x: 1 }; break; } }\n", "E0208")
            self.check_reject("lin_cont", head + "fn main() { var i = 0; while (i < 1) { i += 1; let t = Token { x: 1 }; continue; } }\n", "E0208")

        def test_p14_panic_skips_cleanup(self):
            # Design §8 row: panic terminates process without unwinding destructors or defer.
            src = (
                "module tests::l76_panic;\n"
                "import std::io::println;\n"
                "struct Boom { id: i32; }\n"
                "drop fn Boom(self: &mut Boom) { discard println(\"UNEXPECTED DROP\"); }\n"
                "fn defer_log() { discard println(\"UNEXPECTED DEFER\"); }\n"
                "fn main(): i32 {\n"
                "    let b = Boom { id: 1 };\n"
                "    defer defer_log();\n"
                "    let arr: i32[2] = [1, 2];\n"
                "    var idx: usize = 5;\n"
                "    return arr[idx] + b.id;\n"
                "}\n"
            )
            run = self.build_and_run("panic_unwind", src, expect_exit=None)
            self.assertNotEqual(run.returncode, 0)
            self.assertNotIn("UNEXPECTED DROP", run.stdout)
            self.assertNotIn("UNEXPECTED DEFER", run.stdout)

        def test_p13_joined_vs_detached_thread_cleanup(self):
            # Design §8 row: thread exit: joined thread runs capture cleanup; detached thread skips at process exit.
            src = (
                "module tests::l76_threads;\n"
                "import std::io::println;\n"
                "import std::thread;\n"
                "import std::time::Duration;\n"
                "struct DropMark { id: i32; }\n"
                "drop fn DropMark(self: &mut DropMark) { discard println($\"thread drop {self.id}\"); }\n"
                "fn main(): i32 {\n"
                "    let m = DropMark { id: 1 };\n"
                "    let h = thread::start(fn [move m](): i32 => m.id);\n"
                "    discard (move h).join();\n"
                "    let d = DropMark { id: 99 };\n"
                "    discard thread::start(fn [move d](): i32 {\n"
                "        thread::sleep(Duration::from_millis(200));\n"
                "        return d.id;\n"
                "    });\n"
                "    return 0;\n"
                "}\n"
            )
            run = self.build_and_run("threads", src, expect_exit=0)
            self.assertIn("thread drop 1", run.stdout)
            self.assertNotIn("thread drop 99", run.stdout)

        def test_p15_p16_closures_uninit_forget_and_defer_loans(self):
            # Design §8 rows: own FnOnce uncalled drops captures once; &mut FnOnce / FnOnce value
            # uncalled drops moved captures cleanly; Uninit<T> & memory::forget never drop;
            # defer holds receiver loan / runs lazily (p16).
            src = (
                "module tests::l76_p15;\n"
                "import std::io::println;\n"
                "import std::memory;\n"
                "struct Cap { id: i32; }\n"
                "drop fn Cap(self: &mut Cap) { discard println($\"drop {self.id}\"); }\n"
                "struct Boxed { c: own FnOnce(): i32; }\n"
                "fn take_once_ref(f: &mut FnOnce(): i32) { }\n"
                "fn take_once_val(f: FnOnce(): i32) { }\n"
                "fn main(): i32 {\n"
                "    {\n"
                "        let c1 = Cap { id: 51 };\n"
                "        let b = Boxed { c: new fn [move c1](): i32 => c1.id };\n"
                "        let c2 = Cap { id: 52 };\n"
                "        var cls_ref = fn [move c2](): i32 => c2.id;\n"
                "        take_once_ref(&mut cls_ref);\n"
                "        let c4 = Cap { id: 54 };\n"
                "        let cls_val = fn [move c4](): i32 => c4.id;\n"
                "        take_once_val(move cls_val);\n"
                "        discard move b;\n"
                "    }\n"
                "    var un = memory::Uninit<Cap>::new();\n"
                "    discard move un;\n"
                "    let c3 = Cap { id: 53 };\n"
                "    memory::forget(move c3);\n"
                "    return 0;\n"
                "}\n"
            )
            run = self.build_and_run("p15_closures", src, expect_exit=0)
            lines = [line.strip() for line in run.stdout.splitlines() if line.strip()]
            self.assertEqual(sorted(lines), ["drop 51", "drop 52", "drop 54"])
            p16_run = self.build_and_run(
                "p16_defer_loan",
                "module tests::l76_p16;\n"
                "struct Buf { n: i32; }\n"
                "mut fn Buf.flush() { self.n += 1; }\n"
                "mut fn Buf.push(x: i32) { self.n += x; }\n"
                "fn work(): i32 { var b = Buf { n: 0 }; defer b.flush(); b.push(4); return b.n; }\n"
                "fn main(): i32 {\n"
                "    var b = Buf { n: 0 };\n"
                "    { defer b.flush(); b.push(4); }\n"
                "    discard work();\n"
                "    return if (b.n == 5) { 0 } else { 1 };\n"
                "}\n",
                expect_exit=0,
            )
            _ = p16_run
            self.check_reject(
                "forget_linear",
                "module tests::l76_forget_lin;\n"
                "import std::memory;\n"
                "linear struct L { x: i32; }\n"
                "fn main() { let l = L { x: 1 }; memory::forget(move l); }\n",
                "E0102",
            )

        def test_async_cancellation_defer_await_and_not_across_await(self):
            # Design §8 rows: async cancellation drops live locals & linear rollback destructor;
            # linear without destructor live across cancellable suspension -> E0208;
            # `defer await` cleanup runs on async return; `@task::not_across_await` rejects suspension (E0923).
            src = (
                "module tests::l76_async_cancel;\n"
                "import std::io::println;\n"
                "import std::task;\n"
                "linear struct LGuard { tag: i32; }\n"
                "drop fn LGuard(self: &mut LGuard) { discard println($\"cancel rollback {self.tag}\"); }\n"
                "move fn LGuard.close() { }\n"
                + PENDING_ONCE +
                "async fn flush_async(id: i32): void {\n"
                "    discard println($\"defer await {id}\");\n"
                "}\n"
                "async fn with_defer_await(): i32 {\n"
                "    defer await flush_async(1);\n"
                "    defer await flush_async(2);\n"
                "    let g = LGuard { tag: 88 };\n"
                "    (move g).close();\n"
                "    return 9;\n"
                "}\n"
                "async fn work(): i32 {\n"
                "    let g = LGuard { tag: 77 };\n"
                "    discard await PendingOnce { done: false };\n"
                "    (move g).close();\n"
                "    return 0;\n"
                "}\n"
                "fn main(): i32 {\n"
                "    let out = task::block_on(with_defer_await());\n"
                "    if (out != 9) { return 1; }\n"
                "    var op = work();\n"
                "    var w = task::Waker::noop();\n"
                "    var cx = task::Cx::from_waker(&w);\n"
                "    discard op.poll(&mut cx);\n"
                "    return 0;\n"
                "}\n"
            )
            run = self.build_and_run("async_cancel", src, expect_exit=0)
            lines = [line.strip() for line in run.stdout.splitlines() if line.strip()]
            self.assertEqual(lines, ["cancel rollback 88", "defer await 2", "defer await 1", "cancel rollback 77"])
            bad_async = (
                "module tests::l76_async_nodrop;\n"
                "import std::task;\n"
                "linear struct Bare { tag: i32; }\n"
                "move fn Bare.close() {}\n"
                + PENDING_ONCE +
                "async fn bad() {\n"
                "    let b = Bare { tag: 1 };\n"
                "    discard await PendingOnce { done: false };\n"
                "    (move b).close();\n"
                "}\n"
                "fn main() {}\n"
            )
            self.check_reject("async_nodrop_lin", bad_async, "E0208")
            bad_not_across = (
                "module tests::l76_not_across_await;\n"
                "import std::task;\n"
                "@task::not_across_await\n"
                "struct PinLock { id: i32; }\n"
                + PENDING_ONCE +
                "async fn bad(): i32 {\n"
                "    let lk = PinLock { id: 3 };\n"
                "    discard await PendingOnce { done: false };\n"
                "    return lk.id;\n"
                "}\n"
                "fn main() {}\n"
            )
            self.check_reject("async_not_across_await", bad_not_across, "E0923")

        def test_bufwriter_short_write_no_implicit_retry(self):
            # LD-035 / #286: BufWriter.finish preserves unwritten tail on short/failing write without
            # implicit retry; dropping or aborting discards without retrying writes.
            src = (
                "module tests::l76_bufwriter;\n"
                "import std::io::{BufWriter, IoError, ErrorKind, Write};\n"
                "struct FailingSink: Write { calls: i32; }\n"
                "mut fn FailingSink.write(bytes: Slice<u8>): usize fails IoError {\n"
                "    self.calls += 1;\n"
                "    if (self.calls == 1 && bytes.len() >= 2) {\n"
                "        return ok(2);\n"
                "    }\n"
                "    return err(IoError { kind: ErrorKind::would_block, code: 0 });\n"
                "}\n"
                "fn main(): i32 {\n"
                "    var bw = BufWriter<FailingSink>::new(FailingSink { calls: 0 });\n"
                "    match bw.write(\"hello\".bytes()) {\n"
                "        ok(_) => {},\n"
                "        err(_) => { discard (move bw).abort(); return 1; },\n"
                "    }\n"
                "    match (move bw).finish() {\n"
                "        ok(_) => { return 2; },\n"
                "        err(e) => {\n"
                "            var w = (move e).into_writer();\n"
                "            let rem = w.buffered();\n"
                "            let sink = (move w).abort();\n"
                "            return if (rem == 3 && sink.calls == 2) { 0 } else { 3 };\n"
                "        },\n"
                "    }\n"
                "}\n"
            )
            self.build_and_run("bufwriter_noretry", src, expect_exit=0)

        def test_lsp_ownership_hovers(self):
            # D7.4 (L7.6): LSP ownership hovers display receiver view, borrow origin, Caps + failing path,
            # closure captures, live-across-await status, and allocation marker.
            text = (
                "module main;\n"
                "import std::string::StringView;\n"
                "import std::task;\n"
                "struct OwnItem { val: i32; }\n"
                "pub ref struct Holder {\n"
                "    pub name: StringView;\n"
                "    pub slot: &mut i32;\n"
                "    pub ptr: i32*;\n"
                "}\n"
                "fn Holder.peek(): StringView from self.name {\n"
                "    return self.name;\n"
                "}\n"
                "struct State { slot: i32; other: i32; }\n"
                "pub fn State.bump(self: &mut State.{slot}): i32 {\n"
                "    self.slot += 1;\n"
                "    return self.slot;\n"
                "}\n"
                + PENDING_ONCE +
                "enum BoxOpt {\n"
                "    Empty,\n"
                "    PairBox { first_num: i32, boxed_item: own OwnItem },\n"
                "}\n"
                "enum Mode {\n"
                "    Fast,\n"
                "    Tagged { first_val: i32, kept_val: i32 },\n"
                "}\n"
                "fn pick_box(opt: BoxOpt): i32 {\n"
                "    match move opt {\n"
                "        .Empty => { return 0; }\n"
                "        .PairBox { first_num, boxed_item } => { return first_num + boxed_item.val; }\n"
                "    }\n"
                "}\n"
                "async fn stepper(n: i32): i32 {\n"
                "    let transient = n * 2;\n"
                "    let saved = n + 1 + transient;\n"
                "    discard await PendingOnce { done: false };\n"
                "    return saved;\n"
                "}\n"
                "async fn stepper_match(m: Mode): i32 {\n"
                "    match m {\n"
                "        .Fast => {\n"
                "            discard await PendingOnce { done: false };\n"
                "            return 0;\n"
                "        }\n"
                "        .Tagged { first_val, kept_val } => {\n"
                "            let before_await = first_val + 1;\n"
                "            discard await PendingOnce { done: false };\n"
                "            return before_await + kept_val;\n"
                "        }\n"
                "    }\n"
                "}\n"
                "fn alloc_item(v: i32): own OwnItem {\n"
                "    return new OwnItem { val: v };\n"
                "}\n"
                "fn main(): i32 {\n"
                "    var x: i32 = 1;\n"
                "    let moved_var = OwnItem { val: 7 };\n"
                "    let heap_obj = alloc_item(42);\n"
                "    let c = fn [move moved_var](): i32 => x + moved_var.val;\n"
                "    let cv = c();\n"
                "    var px: i32 = 0;\n"
                "    let h = Holder { name: \"ok\", slot: &mut x, ptr: &raw mut px };\n"
                "    discard h.peek();\n"
                "    discard pick_box(BoxOpt::PairBox { first_num: 2, boxed_item: alloc_item(5) });\n"
                "    discard stepper(3);\n"
                "    discard stepper_match(Mode::Tagged { first_val: 1, kept_val: 2 });\n"
                "    return heap_obj.val + cv;\n"
                "}\n"
            )
            main_path = Path(self.tmp.name) / "lsp_hover" / "main.agni"
            main_path.parent.mkdir(parents=True, exist_ok=True)
            main_path.write_text(text, encoding="utf-8")

            client = LspClient(self.cli, main_path.parent)
            try:
                diags = client.open(main_path, text)
                errs = [d for d in diags if d.get("severity") == 1]
                self.assertEqual(errs, [], errs)

                bump_hover = client.hover(main_path, text, "fn State.bump", inside=10)
                self.assertIn("receiver view", bump_hover.lower(), bump_hover)
                self.assertIn("slot", bump_hover, bump_hover)

                peek_hover = client.hover(main_path, text, "fn Holder.peek", inside=10)
                self.assertIn("Borrow origin: `from self.name`", peek_hover, peek_hover)

                holder_hover = client.hover(main_path, text, "pub ref struct Holder", inside=16)
                self.assertIn("Caps:", holder_hover, holder_hover)
                self.assertIn("!Copy:", holder_hover, holder_hover)
                self.assertIn("!Transfer:", holder_hover, holder_hover)
                self.assertIn("!Share:", holder_hover, holder_hover)
                self.assertIn("slot", holder_hover, holder_hover)
                self.assertIn("ptr", holder_hover, holder_hover)

                cls_hover = client.hover(main_path, text, "let c = fn", inside=4)
                self.assertIn("Closure captures:", cls_hover, cls_hover)
                self.assertIn("`x` (&)", cls_hover, cls_hover)
                self.assertIn("`moved_var` (move)", cls_hover, cls_hover)

                async_fn_hover = client.hover(main_path, text, "async fn stepper", inside=10)
                self.assertIn("Live across await", async_fn_hover, async_fn_hover)
                self.assertIn("saved", async_fn_hover, async_fn_hover)
                self.assertNotIn("transient", async_fn_hover, async_fn_hover)
                saved_hover = client.hover(main_path, text, "let saved = n + 1", inside=4)
                self.assertIn("Across await: live in async frame", saved_hover, saved_hover)
                transient_hover = client.hover(main_path, text, "let transient = n * 2", inside=4)
                self.assertIn("Across await: not stored across await", transient_hover, transient_hover)
                self.assertNotIn("live in async frame", transient_hover, transient_hover)

                first_box_hover = client.hover(main_path, text, "first_num, boxed_item }", inside=0)
                self.assertNotIn("Allocation: owns heap", first_box_hover, first_box_hover)
                boxed_hover = client.hover(main_path, text, "boxed_item.val", inside=0)
                self.assertIn("Allocation: owns heap `own main::OwnItem`", boxed_hover, boxed_hover)

                match_fn_hover = client.hover(main_path, text, "async fn stepper_match", inside=10)
                self.assertIn("Live across await", match_fn_hover, match_fn_hover)
                self.assertIn("kept_val", match_fn_hover, match_fn_hover)
                self.assertIn("before_await", match_fn_hover, match_fn_hover)
                self.assertNotIn("first_val", match_fn_hover, match_fn_hover)

                first_val_hover = client.hover(main_path, text, "first_val, kept_val }", inside=0)
                self.assertIn("Across await: not stored across await", first_val_hover, first_val_hover)
                self.assertNotIn("live in async frame", first_val_hover, first_val_hover)

                kept_val_hover = client.hover(main_path, text, "kept_val;", inside=0)
                self.assertIn("Across await: live in async frame", kept_val_hover, kept_val_hover)

                arm_local_hover = client.hover(main_path, text, "let before_await", inside=4)
                self.assertIn("Across await: live in async frame", arm_local_hover, arm_local_hover)

                new_hover = client.hover(main_path, text, "new OwnItem", inside=1)
                self.assertIn("allocates own", new_hover, new_hover)
                heap_hover = client.hover(main_path, text, "let heap_obj = alloc_item", inside=5)
                self.assertIn("Allocation: owns heap `own main::OwnItem`", heap_hover, heap_hover)
                alloc_fn_hover = client.hover(main_path, text, "fn alloc_item", inside=4)
                self.assertIn("Allocation: returns heap-allocated `own main::OwnItem`", alloc_fn_hover, alloc_fn_hover)
            finally:
                self.assertEqual(client.stop(), 0)

    return [("CleanupAndHoversTests", L76CleanupAndHoversTests)]


def _section_callable_traits() -> list[tuple[str, type[unittest.TestCase]]]:
    import json
    import subprocess
    import sys
    import tempfile
    import unittest
    from pathlib import Path

    ROOT = _AGNI_REPO_ROOT
    COMPILER = get_compiler() if len(sys.argv) > 1 else ROOT / "build-release" / "agni.exe"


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

fn InnerCopy.get(): i32 => self.x;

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

    let s = String::from("abc");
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
    let s = String::from("hi");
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

move fn Txn.commit(fail: bool): i32 fails TxErr {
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
mut fn Tx.finish() { consume self; }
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
async move fn Tx.finish() {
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
move fn Tx.finish(): i32 {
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
move fn Tx.finish(): i32 {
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
move fn Holder.finish() {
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
move fn ForeignTx.finish() {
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
    var list = ArrayList<own FnMut(i32): i32>::new();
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
            # Build & run cleanly, AND verify emitted IR has ZERO agni_allocate for capture-free coercion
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
            self.assertIn("agni_fnstatic$", ir)
            self.assertNotRegex(ir, r"call .*@agni_allocate\(")
            self.assertRegex(ir, r"insertvalue \{ ptr, ptr \} poison, ptr null, 0")

            self.build_and_run("ldx4_all", source)

    return [("Phase4CallablesCleanupTests", Phase4CallablesCleanupTests)]


def _section_ffi_callback() -> list[tuple[str, type[unittest.TestCase]]]:
    """L7.9 Part 1 tests: `std::ffi::callback` (`Callback`, `CallbackBox`, `VoidCallback`, `StatusCallback`)."""

    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest


    ROOT = _AGNI_REPO_ROOT
    STD_ROOT = ROOT / "stdlib"


    def _resolve_compiler() -> Path:
        if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
            candidate = Path(str(get_compiler())).resolve(strict=True)
            if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
                str(get_compiler())
            return candidate
        for build_dir in ("build-release", "build", "build-debug"):
            exe = "agni.exe" if os.name == "nt" else "agni"
            candidate = ROOT / build_dir / exe
            if candidate.is_file():
                return candidate.resolve()
        raise RuntimeError("agni executable not found")


    COMPILER = get_compiler()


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

    return [("FfiCallbackTests", L79FfiCallbackTests)]


def _section_callable_fails() -> list[tuple[str, type[unittest.TestCase]]]:
    """L7.10 Part 2 tests: `fails E` in callable types and std ArrayList `retain`/`sort_by`."""

    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest

    ROOT = _AGNI_REPO_ROOT
    STD_ROOT = ROOT / "stdlib"
    EXE = ".exe" if os.name == "nt" else ""


    def _resolve_compiler() -> Path:
        if len(sys.argv) > 1 and sys.argv[1] and not sys.argv[1].startswith("-"):
            return Path(str(get_compiler())).resolve(strict=True)
        for build_dir in ("build-release", "build", "build-debug"):
            cand = ROOT / build_dir / f"agni{EXE}"
            if cand.is_file():
                return cand.resolve()
        raise RuntimeError("agni executable not found")


    COMPILER = get_compiler()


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

    return [("CallableFailsTests", L710CallableFailsTests)]


def _section_callable_hygiene() -> list[tuple[str, type[unittest.TestCase]]]:
    """Tests for L7.10 Part 1: callable hygiene lints (W0934 stricter bound, W0935 redundant ref on Fn)."""

    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest

    TESTS = _AGNI_TESTS_DIR
    ROOT = TESTS.parent
    sys.path.insert(0, str(TESTS))  # CTest runs with isolated Python (-I).
    from schema_check import validate

    SCHEMA_1_2 = json.loads((ROOT / "docs/diagnostics-1.2.schema.json").read_text(encoding="utf-8"))
    EXE = ".exe" if os.name == "nt" else ""


    def find_bin(name: str, explicit: str | None = None, env_var: str | None = None) -> Path:
        if explicit:
            return Path(explicit).resolve()
        if env_var and os.environ.get(env_var):
            return Path(os.environ[env_var]).resolve()
        for cand in (
            ROOT / "build-release" / f"{name}{EXE}",
            ROOT / "build" / f"{name}{EXE}",
            ROOT / "build" / "Release" / f"{name}{EXE}",
        ):
            if cand.is_file():
                return cand.resolve()
        raise RuntimeError(f"{name} binary not found")


    AGNI_EXE = get_compiler()
    WORK_ROOT = get_work_dir()


    def run_cmd(exe: Path, *args, cwd=None, env=None, expected=0, timeout=180):
        merged = dict(os.environ)
        merged["AGNI_DAEMON"] = "off"
        merged["AGNI_COLOR"] = "never"
        merged.setdefault("AGNI_STD_CACHE", str((cwd or ROOT) / ".std-cache"))
        if env:
            merged.update(env)
        proc = subprocess.run(
            [str(exe), *(str(a) for a in args)],
            cwd=str(cwd) if cwd else None,
            env=merged,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=timeout,
        )
        if expected is not None and proc.returncode != expected:
            raise AssertionError(
                f"{exe.name} {' '.join(str(a) for a in args)} exited {proc.returncode} (expected {expected})\n"
                f"STDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}"
            )
        return proc


    class L710CallableHygieneTests(unittest.TestCase):
        def setUp(self):
            if WORK_ROOT is not None:
                WORK_ROOT.mkdir(parents=True, exist_ok=True)
            self._tmp = tempfile.TemporaryDirectory(
                prefix="l7-10-", dir=str(WORK_ROOT) if WORK_ROOT else None
            )
            self.addCleanup(self._tmp.cleanup)
            self.tmp = Path(self._tmp.name)

        def check_12(self, name: str, source: str):
            p = self.tmp / f"{name}.agni"
            p.write_text(source, encoding="utf-8")
            res = run_cmd(
                AGNI_EXE,
                "check",
                p,
                "--lint",
                "--format",
                "json",
                "--diagnostics-version",
                "1.2",
                cwd=self.tmp,
            )
            report = json.loads(res.stdout)
            validate(report, SCHEMA_1_2)
            return report["diagnostics"]

        def test_excess_callable_bound_positive_and_negative_cases(self):
            src = (
                "module main;\n"
                "struct Box { val: i32; }\n"
                "fn call_fn_once<F: Fn(i32): i32>(f: F, x: i32): i32 {\n"
                "    return f(x);\n"
                "}\n"
                "fn call_mut_once<F: FnMut(i32): i32>(var f: F, x: i32): i32 {\n"
                "    return f(x);\n"
                "}\n"
                "fn branch_once<F: Fn(i32): i32>(cond: bool, f: F): i32 {\n"
                "    if (cond) { return f(1); }\n"
                "    return f(2);\n"
                "}\n"
                "fn loop_var_fn<F: Fn(i32): i32>(var f: F, n: i32): i32 {\n"
                "    var s = 0;\n"
                "    for (i in 0..n) { s += f(i); }\n"
                "    return s;\n"
                "}\n"
                "fn mut_ref_twice<F: Fn(i32): i32>(f: &mut F): i32 {\n"
                "    return f(1) + f(2);\n"
                "}\n"
                "fn sugar_once(f: Fn(i32): i32): i32 {\n"
                "    return f(5);\n"
                "}\n"
                "fn seq_nonvar_fn<F: Fn(i32): i32>(f: F): i32 {\n"
                "    return f(1) + f(2);\n"
                "}\n"
                "fn match_guard_multi<F: Fn(i32): i32>(var f: F, k: i32): i32 {\n"
                "    match k {\n"
                "        1 if f(1) > 10 => { return 10; },\n"
                "        2 if f(2) > 20 => { return 20; },\n"
                "        _ => { return 0; },\n"
                "    }\n"
                "}\n"
                "fn match_guard_fallthrough<F: Fn(i32): i32>(var f: F, k: i32): i32 {\n"
                "    match k {\n"
                "        1 if f(1) > 10 => { return 10; },\n"
                "        _ => { return f(2); },\n"
                "    }\n"
                "}\n"
                "fn match_arms_once<F: Fn(i32): i32>(f: F, k: i32): i32 {\n"
                "    match k {\n"
                "        1 => { return f(1); },\n"
                "        _ => { return f(2); },\n"
                "    }\n"
                "}\n"
                "fn ok_once<F: FnOnce(i32): i32>(f: F): i32 {\n"
                "    return f(1);\n"
                "}\n"
                "fn ok_mut_ref_once<F: FnMut(i32): i32>(f: &mut F): i32 {\n"
                "    return f(1);\n"
                "}\n"
                "fn ok_shared_ref<F: Fn(i32): i32>(f: &F): i32 {\n"
                "    return f(1);\n"
                "}\n"
                "fn ok_share_bound<F: Fn(i32): i32 + Share>(f: F): i32 {\n"
                "    return f(1);\n"
                "}\n"
                "fn helper_shared<F: Fn(i32): i32>(f: &F): i32 {\n"
                "    return f(2);\n"
                "}\n"
                "fn ok_aliased_shared<F: Fn(i32): i32>(f: F): i32 {\n"
                "    return helper_shared(&f);\n"
                "}\n"
                "fn main(): i32 {\n"
                "    var cb1 = fn(x: i32): i32 => x + 1;\n"
                "    var cb2 = fn(x: i32): i32 => x + 2;\n"
                "    let a = call_fn_once(cb1, 1) + call_fn_once(cb2, 2);\n"
                "    let b = call_mut_once(cb1, 1) + branch_once(true, cb1) + loop_var_fn(cb1, 3);\n"
                "    let c = mut_ref_twice(&mut cb1) + sugar_once(cb1) + seq_nonvar_fn(cb1)\n"
                "        + match_guard_multi(cb1, 1) + match_guard_fallthrough(cb1, 1) + match_arms_once(cb1, 1);\n"
                "    let d = ok_once(cb1) + ok_mut_ref_once(&mut cb1) + ok_shared_ref(&cb1)\n"
                "        + ok_share_bound(cb1) + ok_aliased_shared(cb1);\n"
                "    let bx = Box { val: a + b + c + d };\n"
                "    return bx.val;\n"
                "}\n"
            )
            diags = self.check_12("excess", src)
            w934 = [d for d in diags if d["code"] == "W0934"]
            lines = sorted(d["primary_span"]["start_line"] for d in w934)
            # Positive sites only:
            # line 3: call_fn_once (Fn -> FnOnce, has fix)
            # line 6: call_mut_once (FnMut -> FnOnce, has fix)
            # line 9: branch_once (Fn -> FnOnce, has fix)
            # line 13: loop_var_fn (Fn -> FnMut, has fix)
            # line 18: mut_ref_twice (Fn -> FnMut, has fix)
            # line 21: sugar_once (Fn -> FnOnce, has fix)
            # line 24: seq_nonvar_fn (Fn -> FnMut, advisory note only - no unsafe single-token fix)
            # line 27: match_guard_multi (accumulated guard calls -> FnMut, has fix)
            # line 34: match_guard_fallthrough (prior guard + arm body -> FnMut, has fix)
            # line 40: match_arms_once (disjoint unguarded arms -> FnOnce, has fix)
            self.assertEqual(lines, [3, 6, 9, 13, 18, 21, 24, 27, 34, 40], msg=json.dumps(w934, indent=2))
            by_line = {d["primary_span"]["start_line"]: d for d in w934}
            for d in w934:
                self.assertEqual(d["rule"], "callable.stricter-bound")
                self.assertEqual(d["kind"], "proven")
            self.assertEqual(by_line[3]["fixes"][0]["edits"][0]["replacement"], "FnOnce")
            self.assertEqual(by_line[6]["fixes"][0]["edits"][0]["replacement"], "FnOnce")
            self.assertEqual(by_line[9]["fixes"][0]["edits"][0]["replacement"], "FnOnce")
            self.assertEqual(by_line[13]["fixes"][0]["edits"][0]["replacement"], "FnMut")
            self.assertEqual(by_line[18]["fixes"][0]["edits"][0]["replacement"], "FnMut")
            self.assertEqual(by_line[21]["fixes"][0]["edits"][0]["replacement"], "FnOnce")
            self.assertEqual(by_line[24]["fixes"], [])
            self.assertIn("var f", by_line[24]["notes"][0])
            self.assertEqual(by_line[27]["fixes"][0]["edits"][0]["replacement"], "FnMut")
            self.assertEqual(by_line[34]["fixes"][0]["edits"][0]["replacement"], "FnMut")
            self.assertEqual(by_line[40]["fixes"][0]["edits"][0]["replacement"], "FnOnce")

        def test_redundant_ref_on_fn_bounds_keeps_required_transfer_and_non_fn_ref(self):
            src = (
                "module main;\n"
                "ref struct BoxedRef<ref T> { f: T; }\n"
                "ref enum EitherFn<ref T> { Ready { f: T }, Empty }\n"
                "struct Runner { bias: i32; }\n"
                "fn Runner.invoke<ref F: Fn(): i32>(f: F): i32 {\n"
                "    return self.bias + f();\n"
                "}\n"
                "fn bad_ref<ref F: Fn(i32): i32>(f: F): i32 {\n"
                "    return f(3);\n"
                "}\n"
                "fn ok_transfer_ref<ref F: FnOnce(): i32 + Transfer>(f: F): i32 {\n"
                "    return f();\n"
                "}\n"
                "fn ok_plain_ref<ref T>(x: T): T {\n"
                "    return x;\n"
                "}\n"
                "fn main(): i32 {\n"
                "    let r = Runner { bias: 1 };\n"
                "    let cb0 = fn(): i32 => 4;\n"
                "    let cb1 = fn(x: i32): i32 => x + 1;\n"
                "    let k = 9;\n"
                "    let w = BoxedRef<&i32> { f: &k };\n"
                "    let e = EitherFn<&i32>::Empty;\n"
                "    discard move e;\n"
                "    let ptr = ok_plain_ref<&i32>(&k);\n"
                "    return *ptr + *w.f + r.invoke(cb0) + bad_ref(cb1) + ok_transfer_ref(cb0);\n"
                "}\n"
            )
            diags = self.check_12("red_ref", src)
            w935 = [d for d in diags if d["code"] == "W0935"]
            lines = sorted(d["primary_span"]["start_line"] for d in w935)
            # Positive: lines 5 (Runner.invoke), 8 (bad_ref) — function/method generics only.
            # Negative: lines 2/3 (struct/enum generics must NOT be flagged),
            #           line 11 (ok_transfer_ref needs ref because + Transfer cancels implied ref),
            #           line 14 (ok_plain_ref has no Fn bound).
            self.assertEqual(lines, [5, 8], msg=json.dumps(w935, indent=2))
            for d in w935:
                self.assertEqual(d["rule"], "callable.redundant-ref")
                self.assertEqual(d["kind"], "proven")
                self.assertEqual(len(d["fixes"]), 1)
                self.assertEqual(d["fixes"][0]["applicability"], "machine_applicable")
                self.assertEqual(d["fixes"][0]["edits"][0]["replacement"], "")

        def test_agni_fix_applies_both_hygiene_fixes_cleanly(self):
            app = self.tmp / "hygiene_app"
            run_cmd(AGNI_EXE, "new", app, "--offline", cwd=self.tmp)
            manifest = app / "agni.toml"
            main_cx = app / "src" / "main.agni"
            initial = (
                "module main;\n"
                "fn apply_once<ref F: Fn(i32): i32>(f: F, x: i32): i32 {\n"
                "    return f(x);\n"
                "}\n"
                "fn apply_loop<ref F: Fn(i32): i32>(var f: F, n: i32): i32 {\n"
                "    var s = 0;\n"
                "    for (i in 0..n) { s += f(i); }\n"
                "    return s;\n"
                "}\n"
                "fn keep_transfer<ref F: FnOnce(): i32 + Transfer>(f: F): i32 {\n"
                "    return f();\n"
                "}\n"
                "fn keep_shared<F: Fn(i32): i32>(f: &F): i32 {\n"
                "    return f(2);\n"
                "}\n"
                "fn main(): i32 {\n"
                "    var cb = fn(x: i32): i32 => x + 1;\n"
                "    let cb0 = fn(): i32 => 5;\n"
                "    return apply_once(cb, 1) + apply_loop(cb, 3) + keep_transfer(cb0) + keep_shared(&cb);\n"
                "}\n"
            )
            main_cx.write_text(initial, encoding="utf-8")

            applied = json.loads(
                run_cmd(
                    AGNI_EXE,
                    "fix",
                    "--migrate",
                    "all",
                    "--apply",
                    "--manifest-path",
                    manifest,
                    "--offline",
                    "--format",
                    "json",
                    cwd=self.tmp,
                ).stdout
            )
            self.assertFalse(applied["dry_run"])
            self.assertTrue(applied["verified_empty_second_diff"])
            self.assertEqual(applied["applied_fixes"], 4)

            expected = (
                "module main;\n"
                "fn apply_once<F: FnOnce(i32): i32>(f: F, x: i32): i32 {\n"
                "    return f(x);\n"
                "}\n"
                "fn apply_loop<F: FnMut(i32): i32>(var f: F, n: i32): i32 {\n"
                "    var s = 0;\n"
                "    for (i in 0..n) { s += f(i); }\n"
                "    return s;\n"
                "}\n"
                "fn keep_transfer<ref F: FnOnce(): i32 + Transfer>(f: F): i32 {\n"
                "    return f();\n"
                "}\n"
                "fn keep_shared<F: Fn(i32): i32>(f: &F): i32 {\n"
                "    return f(2);\n"
                "}\n"
                "fn main(): i32 {\n"
                "    var cb = fn(x: i32): i32 => x + 1;\n"
                "    let cb0 = fn(): i32 => 5;\n"
                "    return apply_once(cb, 1) + apply_loop(cb, 3) + keep_transfer(cb0) + keep_shared(&cb);\n"
                "}\n"
            )
            self.assertEqual(main_cx.read_text(encoding="utf-8"), expected)

            recheck = json.loads(
                run_cmd(
                    AGNI_EXE,
                    "check",
                    main_cx,
                    "--lint",
                    "--deny-warnings",
                    "--format",
                    "json",
                    "--diagnostics-version",
                    "1.2",
                    cwd=self.tmp,
                ).stdout
            )
            self.assertEqual(recheck["diagnostics"], [])

        def test_std_iter_and_collections_clean_under_w0935(self):
            tool_dir = AGNI_EXE.parent
            source_root = tool_dir.parent / "share/agni" if tool_dir.name == "bin" else ROOT
            for rel in ("stdlib/std/iter.agni", "stdlib/std/collection/array_list.agni"):
                with self.subTest(std_file=rel):
                    res = run_cmd(
                        AGNI_EXE,
                        "check",
                        source_root / rel,
                        "--lint",
                        "--format",
                        "json",
                        "--diagnostics-version",
                        "1.2",
                        cwd=self.tmp,
                    )
                    report = json.loads(res.stdout)
                    validate(report, SCHEMA_1_2)
                    w935 = [d for d in report["diagnostics"] if d["code"] == "W0935"]
                    self.assertEqual(w935, [], json.dumps(w935, indent=2))

    return [("CallableHygieneTests", L710CallableHygieneTests)]


def _section_callable_surface() -> list[tuple[str, type[unittest.TestCase]]]:
    """Regression tests for L7.12 surface consolidation:
- pub(std) -> pub(pkg) + migration fix-it (L7.12)
- unreserved public, spawn, tasks, inline, noinline + contextual public fix-it
- inline / noinline -> @codegen::inline / @codegen::noinline + conflict E0803 + migration fix-it
- import-free gen fn (Iterator) and size_of / align_of / offset_of with lexical shadowing.
"""

    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest
    import uuid

    ROOT = _AGNI_REPO_ROOT
    sys.path.insert(0, str(ROOT / "tests"))
    from host_timing import SCALE
    from schema_check import validate

    SCHEMA_1_2 = json.loads((ROOT / "docs/diagnostics-1.2.schema.json").read_text(encoding="utf-8"))
    EXE = ".exe" if os.name == "nt" else ""
    CLI = Path(os.environ.get("AGNI_CLI") or (ROOT / "build-release" / f"agni{EXE}")).resolve()


    def apply_single_fix(text: str, diag: dict) -> str:
        fixes = diag.get("fixes", [])
        assert fixes, f"expected mechanical fix on {diag}"
        fix = fixes[0]
        assert fix["applicability"] == "machine_applicable", fix
        edit = fix["edits"][0]
        raw = text.encode("utf-8")
        out = raw[:edit["start_byte"]] + edit["replacement"].encode("utf-8") + raw[edit["end_byte"]:]
        return out.decode("utf-8")


    class L712SurfaceTests(unittest.TestCase):
        def invoke_check(self, source: str, *, extra_files: dict[str, str] | None = None):
            with tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                main_path = root / "main.agni"
                main_path.write_bytes(source.encode("utf-8"))
                if extra_files:
                    for rel, body in extra_files.items():
                        p = root / rel
                        p.parent.mkdir(parents=True, exist_ok=True)
                        p.write_bytes(body.encode("utf-8"))
                env = dict(os.environ, AGNI_DAEMON="off", AGNI_STD_CACHE="off")
                res = subprocess.run(
                    [str(CLI), "check", str(main_path), "--module-root", str(root),
                     "--format", "json", "--diagnostics-version", "1.2"],
                    cwd=root, capture_output=True, text=True, env=env, timeout=90 * SCALE,
                )
                self.assertIn(res.returncode, (0, 1), (res.returncode, res.stderr, res.stdout))
                data = json.loads(res.stdout)
                validate(data, SCHEMA_1_2)
                return res.returncode, data, source

        def run_native(self, source: str, expected_exit: int = 0):
            with tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                src = root / "main.agni"
                exe = root / ("prog.exe" if os.name == "nt" else "prog")
                src.write_bytes(source.encode("utf-8"))
                env = dict(os.environ, AGNI_DAEMON="off", AGNI_STD_CACHE="off")
                bld = subprocess.run(
                    [str(CLI), "build", str(src), "--module-root", str(root), "-o", str(exe)],
                    cwd=root, capture_output=True, text=True, env=env, timeout=120 * SCALE,
                )
                self.assertEqual(bld.returncode, 0, bld.stdout + bld.stderr)
                run = subprocess.run([str(exe)], cwd=root, capture_output=True, text=True, timeout=60 * SCALE)
                self.assertEqual(run.returncode, expected_exit, run.stdout + run.stderr)
                return run

        def test_pub_std_migration_diagnostic_and_fix(self):
            src = "module main;\npub(std) fn helper(): i32 { return 7; }\nfn main(): i32 { return helper() - 7; }\n"
            rc, data, raw = self.invoke_check(src)
            self.assertEqual(rc, 1, data)
            d = data["diagnostics"][0]
            self.assertEqual(d["code"], "E0003")
            self.assertEqual(d.get("rule"), "visibility.pub-std")
            self.assertEqual(d.get("migration_id"), "L7.12")
            fixed = apply_single_fix(raw, d)
            self.assertIn("pub(pkg) fn helper()", fixed)
            rc2, data2, _ = self.invoke_check(fixed)
            self.assertEqual(rc2, 0, data2)

        def test_unreserved_identifiers_and_contextual_public_migration(self):
            # All 5 formerly-reserved keywords work as ordinary identifiers everywhere.
            good = (
                "module main;\n"
                "interface Named { fn get(): i32; }\n"
                "struct inline: Named { public: i32; noinline: i32; spawn: i32; tasks: i32; }\n"
                "fn inline.get(): i32 { return self.public + self.noinline; }\n"
                "fn spawn(tasks: i32, inline: i32): i32 {\n"
                "    let public = tasks + inline;\n"
                "    let noinline = 3;\n"
                "    return public + noinline;\n"
                "}\n"
                "fn main(): i32 {\n"
                "    let s = inline { public: 10, noinline: 2, spawn: 1, tasks: 1 };\n"
                "    return s.get() + spawn(4, 5) - 24;\n"
                "}\n"
            )
            self.run_native(good, 0)

            # Declaration-leading `public` emits migration diagnostic + mechanical `pub` fix.
            for bad, expected_fixed in (
                ("module main;\npublic fn f(): i32 { return 1; }\nfn main() {}\n",
                 "module main;\npub fn f(): i32 { return 1; }\nfn main() {}\n"),
                ("module main;\npublic struct S { public x: i32; }\nfn main() {}\n",
                 "module main;\npub struct S { public x: i32; }\nfn main() {}\n"),
                ("module main;\npub struct S { public x: i32; }\nfn main() {}\n",
                 "module main;\npub struct S { pub x: i32; }\nfn main() {}\n"),
                ("module main;\npublic distinct Meters: i32;\nfn main() {}\n",
                 "module main;\npub distinct Meters: i32;\nfn main() {}\n"),
                ("module main;\npublic inline fn f(): i32 { return 1; }\nfn main() {}\n",
                 "module main;\n@codegen::inline pub fn f(): i32 { return 1; }\nfn main() {}\n"),
                ("module main;\npublic noinline fn f(): i32 { return 1; }\nfn main() {}\n",
                 "module main;\n@codegen::noinline pub fn f(): i32 { return 1; }\nfn main() {}\n"),
            ):
                rc, data, raw = self.invoke_check(bad)
                self.assertEqual(rc, 1, data)
                d = data["diagnostics"][0]
                self.assertEqual(d["code"], "E0003")
                self.assertEqual(d.get("rule"), "visibility.public-keyword")
                self.assertEqual(d.get("migration_id"), "L7.12")
                fixed = apply_single_fix(raw, d)
                if "inline fn" in bad:
                    rc_mid, data_mid, raw_mid = self.invoke_check(fixed)
                    self.assertEqual(rc_mid, 1, data_mid)
                    fixed = apply_single_fix(raw_mid, data_mid["diagnostics"][0])
                self.assertEqual(fixed, expected_fixed)

        def test_inline_noinline_annotations_conflict_and_migration(self):
            for bad, expected_fixed in (
                ("module main;\ninline fn add1(x: i32): i32 { return x + 1; }\nfn main() {}\n",
                 "module main;\n@codegen::inline fn add1(x: i32): i32 { return x + 1; }\nfn main() {}\n"),
                ("module main;\npub inline fn add1(x: i32): i32 { return x + 1; }\nfn main() {}\n",
                 "module main;\n@codegen::inline pub fn add1(x: i32): i32 { return x + 1; }\nfn main() {}\n"),
                ("module main;\npub(pkg) noinline unsafe fn poke() {}\nfn main() {}\n",
                 "module main;\n@codegen::noinline pub(pkg) unsafe fn poke() {}\nfn main() {}\n"),
            ):
                rc, data, raw = self.invoke_check(bad)
                self.assertEqual(rc, 1, data)
                d = data["diagnostics"][0]
                self.assertEqual(d["code"], "E0003")
                self.assertEqual(d.get("rule"), "codegen.inline-keyword")
                self.assertEqual(d.get("migration_id"), "L7.12")
                fixed = apply_single_fix(raw, d)
                self.assertEqual(fixed, expected_fixed)
                rc2, data2, _ = self.invoke_check(fixed)
                self.assertEqual(rc2, 0, data2)

            # Conflicting @codegen::inline and @codegen::noinline emits E0803.
            conflict = "module main;\n@codegen::inline @codegen::noinline fn bad() {}\nfn main() {}\n"
            rc_c, data_c, _ = self.invoke_check(conflict)
            self.assertEqual(rc_c, 1, data_c)
            self.assertEqual(data_c["diagnostics"][0]["code"], "E0803", data_c)

            # Misattached @codegen::inline on struct emits E0801.
            misattached = "module main;\n@codegen::inline struct S { x: i32; }\nfn main() {}\n"
            rc_m, data_m, _ = self.invoke_check(misattached)
            self.assertEqual(rc_m, 1, data_m)
            self.assertEqual(data_m["diagnostics"][0]["code"], "E0801", data_m)

        def test_agni_fix_migrate_l712_end_to_end(self):
            with tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                app = root / "app"
                env = dict(os.environ, AGNI_DAEMON="off", AGNI_STD_CACHE="off")
                env.pop("AGNI_BUILD_DIR", None)
                init = subprocess.run([str(CLI), "new", str(app), "--offline"], capture_output=True, text=True, env=env)
                self.assertEqual(init.returncode, 0, init.stderr + init.stdout)
                main_source = app / "src" / "main.agni"
                main_source.write_text(
                    "module app;\n"
                    "pub(std) fn helper(): i32 { return 3; }\n"
                    "pub inline fn fast(): i32 { return 4; }\n"
                    "public fn exposed(): i32 { return helper() + fast(); }\n"
                    "fn main(): i32 { return exposed() - 7; }\n",
                    encoding="utf-8",
                )
                # Apply L7.12 fixes cleanly (two passes if needed; each pass resolves without conflict).
                fix1 = subprocess.run([str(CLI), "fix", "--migrate", "L7.12", "--apply"], cwd=app, capture_output=True, text=True, env=env)
                self.assertEqual(fix1.returncode, 0, fix1.stdout + fix1.stderr)
                text = main_source.read_text(encoding="utf-8")
                self.assertNotIn("pub(std)", text)
                self.assertNotIn("public fn", text)
                self.assertNotIn("inline fn", text)
                chk = subprocess.run([str(CLI), "check"], cwd=app, capture_output=True, text=True, env=env)
                self.assertEqual(chk.returncode, 0, chk.stdout + chk.stderr)

        def test_import_free_gen_fn_and_layout_queries_with_shadowing(self):
            # Legacy gen fn syntax is retired with E0901; Iterator trait loop and layout queries work.
            rc_g, data_g, _ = self.invoke_check("module main;\ngen fn seq(): i32 { yield 1; }\nfn main() {}\n")
            self.assertEqual(rc_g, 1, data_g)
            self.assertEqual(data_g["diagnostics"][0]["code"], "E0901", data_g)

            iter_src = (
                "module main;\n"
                "import std::iter::Iterator;\n"
                "struct Seq: Iterator { cur: i32; }\n"
                "type Seq::Iterator::Item = i32;\n"
                "mut fn Seq::Iterator.next(): i32? {\n"
                "    if (self.cur >= 3) { return null; }\n"
                "    let v = if (self.cur == 0) { 10 } else if (self.cur == 1) { 20 } else { 12 };\n"
                "    self.cur += 1;\n"
                "    return v;\n"
                "}\n"
                "fn main(): i32 {\n"
                "    var sum: i32 = 0;\n"
                "    var s = Seq { cur: 0 };\n"
                "    for (v in move s) { sum += v; }\n"
                "    return sum - 42;\n"
                "}\n"
            )
            self.run_native(iter_src, 0)

            # size_of / align_of / offset_of work runtime & compile-time with NO `import std::memory;`
            layout_src = (
                "module main;\n"
                "struct Pair { a: u8; b: u32; }\n"
                "const SZ: usize = size_of<Pair>();\n"
                "const AL: usize = align_of<Pair>();\n"
                "const OFF: usize = offset_of<Pair>(.b);\n"
                "fn main(): i32 {\n"
                "    if (SZ != 8 || AL != 4 || OFF != 4) { return 1; }\n"
                "    if (size_of<u64>() != 8 || align_of<u64>() != 8) { return 2; }\n"
                "    if (offset_of<Pair>(.b) != 4) { return 3; }\n"
                "    return 0;\n"
                "}\n"
            )
            self.run_native(layout_src, 0)

            # Lexical shadowing preserves user-defined / imported size_of & local bindings.
            shadow_fn = (
                "module main;\n"
                "fn size_of<T>(): usize { return 77; }\n"
                "fn main(): i32 { return (size_of<u8>() as i32) - 77; }\n"
            )
            self.run_native(shadow_fn, 0)

            shadow_local = (
                "module main;\n"
                "fn custom(): usize { return 55; }\n"
                "fn main(): i32 { let size_of = custom; return (size_of() as i32) - 55; }\n"
            )
            self.run_native(shadow_local, 0)

            # Unrelated unknown generic call still reports E0100.
            rc_u, data_u, _ = self.invoke_check("module main;\nfn main() { let x = unknown_fn<u8>(); }\n")
            self.assertEqual(rc_u, 1, data_u)
            self.assertEqual(data_u["diagnostics"][0]["code"], "E0100", data_u)

        def test_daemon_std_namespace_e0116_preserved(self):
            with tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                src = root / "main.agni"
                env = dict(os.environ, AGNI_DAEMON="1", AGNI_DAEMON_ID="l712-" + uuid.uuid4().hex,
                           AGNI_STD_CACHE="off")
                try:
                    src.write_text("module app;\nfn main() {}\n", encoding="utf-8")
                    warm = subprocess.run(
                        [str(CLI), "check", str(src), "--daemon", "--format", "json",
                         "--diagnostics-version", "1.2"],
                        cwd=str(ROOT), capture_output=True, text=True, env=env, timeout=90 * SCALE,
                    )
                    self.assertEqual(warm.returncode, 0, warm.stdout + warm.stderr)
                    src.write_text("module std::shadowed;\nfn main() {}\n", encoding="utf-8")
                    bad = subprocess.run(
                        [str(CLI), "check", str(src), "--daemon", "--format", "json",
                         "--diagnostics-version", "1.2"],
                        cwd=str(ROOT), capture_output=True, text=True, env=env, timeout=90 * SCALE,
                    )
                    self.assertEqual(bad.returncode, 1, bad.stdout + bad.stderr)
                    payload = json.loads(bad.stdout)
                    validate(payload, SCHEMA_1_2)
                    self.assertTrue(any(d["code"] == "E0116" for d in payload["diagnostics"]), payload)
                finally:
                    subprocess.run([str(CLI), "--daemon-stop"],
                                   env=env, capture_output=True, text=True, timeout=30)

    return [("SurfaceTests", L712SurfaceTests)]


def _section_syntax_papercuts() -> list[tuple[str, type[unittest.TestCase]]]:
    """L8.1 Part 1 tests: check --target T --test, check --lint / lint on tests/, fmt long lines, lockfile LF."""

    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest


    class L81PapercutsTests(unittest.TestCase):
        def setUp(self):
            work = tempfile.TemporaryDirectory(prefix="l8_1-")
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

        def _run(self, args, cwd):
            return subprocess.run(
                [str(AGNI), *args],
                cwd=cwd,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=120,
            )

        def _fmt(self, text, cfg_path=None, engine=None):
            args = ["fmt", "--stdin", "--stdin-filepath", str(self.root / "fmt_probe.agni")]
            if cfg_path is not None:
                args.extend(["--config", str(cfg_path)])
            fmt_env = dict(self.env)
            if engine:
                fmt_env["AGNI_FMT_ENGINE"] = engine
            else:
                fmt_env.pop("AGNI_FMT_ENGINE", None)
            return subprocess.run(
                [str(AGNI), *args],
                cwd=self.root,
                env=fmt_env,
                input=text.encode("utf-8"),
                capture_output=True,
                timeout=60,
            )

        def test_check_target_test_checks_test_programs(self):
            pkg = self.root / "target_test_pkg"
            (pkg / "src").mkdir(parents=True)
            (pkg / "tests").mkdir(parents=True)
            manifest = pkg / "agni.toml"
            manifest.write_text(
                '[package]\nname = "target_test_pkg"\nversion = "0.1.0"\nentry = "src/lib.agni"\n',
                encoding="utf-8",
            )
            (pkg / "src" / "lib.agni").write_text(
                "module lib;\npub fn answer(): i32 { return 42; }\nfn main(): void {}\n",
                encoding="utf-8",
            )
            # Linux-only broken test: passes host-independent `check`, fails `--target linux-amd64 --test`.
            (pkg / "tests" / "linux_only.agni").write_text(
                'module linux_only;\nimport target_test_pkg;\n'
                '@target::os("linux") fn broken_on_linux(): i32 { return "bad"; }\n'
                'fn main(): i32 { return target_test_pkg::answer(); }\n',
                encoding="utf-8",
            )

            # Plain check without --test ignores tests/*.agni.
            plain_chk = self._run(
                ["check", "--manifest-path", str(manifest), "--target", "linux-x64"], pkg
            )
            self.assertEqual(plain_chk.returncode, 0, plain_chk.stdout + plain_chk.stderr)

            # Cross-target check with --test catches the linux-gated error.
            linux_chk = self._run(
                [
                    "check",
                    "--manifest-path",
                    str(manifest),
                    "--target",
                    "linux-x64",
                    "--test",
                    "--format",
                    "json",
                ],
                pkg,
            )
            self.assertNotEqual(linux_chk.returncode, 0, linux_chk.stdout + linux_chk.stderr)
            linux_report = json.loads(linux_chk.stdout)
            self.assertTrue(linux_report["tests"])
            self.assertTrue(any("linux_only.agni" in t["path"] and t["exit_code"] != 0 for t in linux_report["tests"]))

            # Windows target skips @target::os("linux") test body cleanly.
            win_chk = self._run(
                ["check", "--manifest-path", str(manifest), "--target", "windows-x64", "--test"],
                pkg,
            )
            self.assertEqual(win_chk.returncode, 0, win_chk.stdout + win_chk.stderr)

            # Always-active broken test fails even on host target.
            (pkg / "tests" / "bad_host.agni").write_text(
                'module bad_host;\nimport target_test_pkg;\n'
                'fn main(): i32 { return "not_an_i32"; }\n',
                encoding="utf-8",
            )
            host_fail = self._run(
                ["check", "--manifest-path", str(manifest), "--target", "windows-x64", "--test"],
                pkg,
            )
            self.assertNotEqual(host_fail.returncode, 0, host_fail.stdout + host_fail.stderr)
            self.assertIn("E0102", host_fail.stdout + host_fail.stderr)

            # Fix tests -> both targets pass `--test`.
            (pkg / "tests" / "linux_only.agni").write_text(
                "module linux_only;\nimport target_test_pkg;\nfn main(): i32 { return target_test_pkg::answer(); }\n",
                encoding="utf-8",
            )
            (pkg / "tests" / "bad_host.agni").write_text(
                "module bad_host;\nimport target_test_pkg;\nfn main(): i32 { return target_test_pkg::answer(); }\n",
                encoding="utf-8",
            )
            for tgt in ("windows-x64", "linux-x64"):
                ok = self._run(["check", "--manifest-path", str(manifest), "--target", tgt, "--test"], pkg)
                self.assertEqual(ok.returncode, 0, ok.stdout + ok.stderr)

        def test_check_lint_and_lint_command_cover_tests_dir(self):
            pkg = self.root / "lint_pkg"
            (pkg / "src").mkdir(parents=True)
            (pkg / "tests").mkdir(parents=True)
            manifest = pkg / "agni.toml"
            manifest.write_text(
                '[package]\nname = "lint_pkg"\nversion = "0.1.0"\nentry = "src/lib.agni"\n',
                encoding="utf-8",
            )
            (pkg / "src" / "lib.agni").write_text(
                "module lib;\npub fn clean(): i32 { return 7; }\nfn main(): void {}\n",
                encoding="utf-8",
            )
            # Counting C-style for-loop triggers lint W0920 inside tests/*.agni.
            (pkg / "tests" / "lint_issue.agni").write_text(
                "module lint_issue;\nimport lint_pkg;\n"
                "fn main(): i32 {\n"
                "    var total: i32 = 0;\n"
                "    for (var i: i32 = 0; i < 3; i += 1) {\n"
                "        total += i;\n"
                "    }\n"
                "    return lint_pkg::clean() + total - total;\n"
                "}\n",
                encoding="utf-8",
            )

            chk_lint = self._run(
                ["check", "--manifest-path", str(manifest), "--lint", "--format", "json"], pkg
            )
            self.assertEqual(chk_lint.returncode, 0, chk_lint.stdout + chk_lint.stderr)
            data = json.loads(chk_lint.stdout)
            self.assertTrue(
                any("lint_issue.agni" in t["path"] and "W0920" in t["compiler_report_json"] for t in data["tests"]),
                data,
            )

            # `agni lint --deny-warnings` surfaces test violations and fails nonzero.
            cmd_lint_deny = self._run(
                ["lint", "--manifest-path", str(manifest), "--deny-warnings"], pkg
            )
            self.assertNotEqual(cmd_lint_deny.returncode, 0, cmd_lint_deny.stdout + cmd_lint_deny.stderr)
            self.assertIn("lint_issue.agni", cmd_lint_deny.stdout + cmd_lint_deny.stderr)

            chk_deny = self._run(
                ["check", "--manifest-path", str(manifest), "--lint", "--deny-warnings"], pkg
            )
            self.assertNotEqual(chk_deny.returncode, 0, chk_deny.stdout + chk_deny.stderr)

        def test_formatter_long_lines_wrap_and_stay_idempotent(self):
            samples = [
                # Long signature suffix pushing line > 100 columns.
                "module m;\npub fn TarReader.from_bytes_with(bytes: Slice<u8>, limits: ArchiveLimits): TarReader<SliceReader> fails ArchiveError { return err(ArchiveError::unexpected); }\n",
                # Long multi-parameter generic declaration.
                "module m;\nstruct LongGenericStruct<AlphaTypeParam, BetaTypeParam, GammaTypeParam, DeltaTypeParam, EpsilonTypeParam> { x: i32; }\n",
                # Long `if` logical condition chain (> 100 columns).
                "module m;\nfn f(a: i32, b: i32): bool { if (a == 1 && b == 2 && a + b > 10 && a * b < 1000 && a != b && b != 0 && a + 100 > b + 200 && a + b > 0) { return true; } return false; }\n",
                # Long `return` `&&` chain.
                "module m;\nfn eq(other: &Self): bool { return self.max_entries == other.max_entries && self.max_entry_bytes == other.max_entry_bytes && self.max_total_bytes == other.max_total_bytes && self.max_ratio == other.max_ratio; }\n",
                # Nested call + trailing args + comments across width boundary.
                "module m;\nfn outer(alpha: i32, beta: i32): i32 { let r = long_helper_fn(inner_compute_value(alpha, beta, 123456), second_very_long_argument_here, third_arg /* keep */); return r; }\n",
            ]
            for idx, src in enumerate(samples):
                with self.subTest(sample=idx):
                    p1 = self._fmt(src, engine="cxx")
                    self.assertEqual(p1.returncode, 0, p1.stderr.decode("utf-8", "replace"))
                    p2 = self._fmt(p1.stdout.decode("utf-8"), engine="cxx")
                    self.assertEqual(p2.returncode, 0, p2.stderr.decode("utf-8", "replace"))
                    self.assertEqual(p1.stdout, p2.stdout, "second format drifted")
                    p_cx = self._fmt(src)
                    self.assertEqual(p_cx.returncode, 0, p_cx.stderr.decode("utf-8", "replace"))
                    self.assertEqual(p_cx.stdout, p1.stdout, f"agni fmt drifted from cxx on sample {idx}")
                    p_cx2 = self._fmt(p_cx.stdout.decode("utf-8"))
                    self.assertEqual(p_cx2.stdout, p_cx.stdout, f"agni fmt second format drifted on sample {idx}")
                    lines = p1.stdout.decode("utf-8").splitlines()
                    max_len = max((len(l) for l in lines), default=0)
                    self.assertLessEqual(max_len, 100, f"sample {idx} exceeded 100 cols ({max_len}):\n{p1.stdout.decode()}")

            # Sweep line_width=50/60 across wrap/commas combinations for strict idempotence and engine parity.
            cfg = self.root / "fmt.toml"
            for width in (50, 60):
                for wrap in ("width", "preserve", "always"):
                    for commas in ("preserve", "multiline"):
                        cfg.write_text(f'line_width={width}\nwrap="{wrap}"\ntrailing_commas="{commas}"\n', encoding="utf-8")
                        for idx, src in enumerate(samples):
                            p1 = self._fmt(src, cfg, engine="cxx")
                            self.assertEqual(p1.returncode, 0, p1.stderr.decode("utf-8", "replace"))
                            p2 = self._fmt(p1.stdout.decode("utf-8"), cfg, engine="cxx")
                            self.assertEqual(p1.stdout, p2.stdout, (width, wrap, commas, idx))
                            pcx = self._fmt(src, cfg)
                            self.assertEqual(pcx.returncode, 0, pcx.stderr.decode("utf-8", "replace"))
                            self.assertEqual(pcx.stdout, p1.stdout, ("parity", width, wrap, commas, idx))

        def test_lockfile_line_endings_are_canonical_lf_and_idempotent(self):
            # Package with a local path dependency so agni.lock has full package rows.
            dep = self.root / "dep_pkg"
            res_new_dep = self._run(["new", str(dep), "--lib"], self.root)
            self.assertEqual(res_new_dep.returncode, 0, res_new_dep.stdout + res_new_dep.stderr)

            app = self.root / "app_pkg"
            res_new_app = self._run(["new", str(app)], self.root)
            self.assertEqual(res_new_app.returncode, 0, res_new_app.stdout + res_new_app.stderr)

            add_res = self._run(["add", "dep", "--path", str(dep)], app)
            self.assertEqual(add_res.returncode, 0, add_res.stdout + add_res.stderr)

            lock = app / "agni.lock"
            self.assertTrue(lock.exists())
            initial_bytes = lock.read_bytes()
            self.assertIn(b"\n", initial_bytes)
            self.assertNotIn(b"\r", initial_bytes)

            # Repeated fetch / update must keep exact byte-for-byte LF output.
            for cmd in (["fetch", "--offline"], ["update", "--offline"], ["fetch", "--offline"]):
                r = self._run(cmd, app)
                self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                self.assertEqual(lock.read_bytes(), initial_bytes)
                self.assertNotIn(b"\r", lock.read_bytes())

            # Poison agni.lock with CRLF -> `agni fetch` normalizes back to canonical LF cleanly.
            crlf_bytes = initial_bytes.replace(b"\n", b"\r\n")
            self.assertIn(b"\r\n", crlf_bytes)
            lock.write_bytes(crlf_bytes)
            fix_fetch = self._run(["fetch", "--offline"], app)
            self.assertEqual(fix_fetch.returncode, 0, fix_fetch.stdout + fix_fetch.stderr)
            self.assertEqual(lock.read_bytes(), initial_bytes)
            self.assertNotIn(b"\r", lock.read_bytes())

        def test_slice_eq_generic_inference(self):
            src = self.root / "slice_eq_infer.agni"
            src.write_text(
                """module main;
import std::collection::ArrayList;
import std::slice;

fn main(): i32 {
    let arr: u8[2] = [97, 98];
    var mut_arr: i32[3] = [1, 2, 3];
    let rhs_i32: i32[3] = [1, 2, 3];
    var xs = ArrayList<u8>::new();
    xs.push(97);
    xs.push(98);

    if (!"ab".bytes().eq(b"ab")) { return 1; }
    if (!xs.as_slice().eq(b"ab")) { return 2; }
    if (!(&arr[..]).eq(b"ab")) { return 3; }
    if (!"ab".bytes().eq(&arr)) { return 4; }
    if (!(&mut_arr[..]).eq(&rhs_i32[..])) { return 5; }
    if (!(&mut_arr[..]).eq(&rhs_i32)) { return 6; }
    if (!(&rhs_i32[..]).starts_with(&rhs_i32[0..2])) { return 7; }
    if (!(&rhs_i32[..]).ends_with(&rhs_i32[1..3])) { return 8; }
    return 0;
}
""",
                encoding="utf-8",
            )
            res = subprocess.run(
                [str(AGNI), "run", str(src)],
                cwd=self.root,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)

        def test_u8_ascii_import_rule(self):
            for idx, imp in enumerate(("std::string::ascii", "std::string", "std::string::StringView")):
                src = self.root / f"u8_ascii_ok_{idx}.agni"
                src.write_text(
                    f"""module main;
    import {imp};

    fn main(): i32 {{
        let d: u8 = b'7';
        if (!d.is_ascii_digit() || d.is_ascii_alphabetic()) {{ return 1; }}
        if (!b'f'.is_ascii_hexdigit() || !b' '.is_ascii_whitespace()) {{ return 2; }}
        if (!b'Q'.is_ascii_alphanumeric()) {{ return 3; }}
        if (b'A'.to_ascii_lowercase() != b'a' || b'z'.to_ascii_uppercase() != b'Z') {{ return 4; }}
        return 0;
    }}
    """,
                    encoding="utf-8",
                )
                res = subprocess.run(
                    [str(AGNI), "run", str(src)],
                    cwd=self.root,
                    env=self.env,
                    capture_output=True,
                    text=True,
                    timeout=120,
                )
                self.assertEqual(res.returncode, 0, (imp, res.stdout + res.stderr))

            no_imp = self.root / "u8_ascii_missing_import.agni"
            no_imp.write_text(
                "module main;\nfn main(): i32 { return if (b'7'.is_ascii_digit()) { 0 } else { 1 }; }\n",
                encoding="utf-8",
            )
            chk = subprocess.run(
                [str(AGNI), "check", str(no_imp), "--format", "json"],
                cwd=self.root,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertNotEqual(chk.returncode, 0)
            self.assertIn("E0102", chk.stdout + chk.stderr)

    return [("PapercutsTests", L81PapercutsTests)]


def _section_derived_ops() -> list[tuple[str, type[unittest.TestCase]]]:
    """L-DX.3 tests: opt-in derived Eq, Hash, and Order via `const for` default bodies."""

    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest

    ROOT = _AGNI_REPO_ROOT
    EXE = ".exe" if os.name == "nt" else ""


    def _default_compiler() -> Path:
        if len(sys.argv) > 1 and sys.argv[1] and not sys.argv[1].startswith("-"):
            return Path(str(get_compiler())).resolve()
        for build_dir in ("build-release", "build", "build-debug"):
            cand = ROOT / build_dir / f"agni{EXE}"
            if cand.is_file():
                return cand.resolve()
        return (ROOT / "build-release" / f"agni{EXE}").resolve()


    COMPILER = get_compiler()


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

struct Empty: ops::Eq, Hash, ops::Order {}

struct Inner: ops::Eq, Hash, ops::Order {
    pub tag: u16;
    secret: i32;
}

struct Outer: ops::Eq, Hash, ops::Order {
    inner: Inner;
    name: String;
    pub weight: i32;
}

c struct CPair: ops::Eq, Hash, ops::Order {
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

    let a = Outer { inner: Inner { tag: 1, secret: 2 }, name: String::from("alpha"), weight: 10 };
    let b = Outer { inner: Inner { tag: 1, secret: 2 }, name: String::from("alpha"), weight: 10 };
    let c = Outer { inner: Inner { tag: 1, secret: 2 }, name: String::from("beta"), weight: 1 };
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

    var map = Map<Inner, i32>::new();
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

enum Color: ops::Eq, Hash, ops::Order {
    red,
    green,
    blue,
}

enum Event: ops::Eq, Hash, ops::Order {
    none,
    tick { seq: u32 },
    msg { channel: u8, label: String },
}

enum CustomEq: ops::Eq, Hash, ops::Order {
    a { code: i32, ignored: i32 },
    b { code: i32, ignored: i32 },
}

fn CustomEq.eq(other: &Self): bool {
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
    if (Color::red != Color::red || Color::red == Color::green) {
        return 1;
    }
    if (!(Color::red < Color::green) || !(Color::green < Color::blue) || Color::blue <= Color::red) {
        return 2;
    }
    if (hash::hash_one(1, 2, &Color::red) != hash::hash_one(1, 2, &Color::red) ||
        hash::hash_one(1, 2, &Color::red) == hash::hash_one(1, 2, &Color::blue)) {
        return 3;
    }

    let e0 = Event::none;
    let e1 = Event::tick { seq: 0 };
    let e2 = Event::tick { seq: 5 };
    let e3 = Event::msg { channel: 1, label: String::from("hi") };
    let e4 = Event::msg { channel: 1, label: String::from("hi") };
    let e5 = Event::msg { channel: 2, label: String::from("aa") };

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

    var map = Map<Event, i32>::new();
    discard map.insert(Event::msg { channel: 7, label: String::from("k") }, 123);
    if let v = map.get(&Event::msg { channel: 7, label: String::from("k") }) {
        if (*v != 123) {
            return 7;
        }
    } else {
        return 8;
    }

    // Custom Eq overrides default while Order & Hash keep default bodies.
    let ca = CustomEq::a { code: 5, ignored: 1 };
    let cb = CustomEq::a { code: 5, ignored: 99 };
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

struct PipelineKey: ops::Eq {
    perms: Flags<Perm>;
    stage: u32;
}

enum OpCode: u16 impl ops::Eq, Hash, ops::Order {
    ping = 10,
    pong = 20,
    close = 30,
}

struct Pair<T: ops::Eq>: ops::Eq {
    pub first: T;
    pub second: T;
}

Pair<T: ops::Eq + ops::Order> impl ops::Order;
Pair<T: ops::Eq + Hash> impl Hash;

enum Maybe<T: ops::Eq>: ops::Eq {
    nothing,
    just { value: T },
}

Maybe<T: ops::Eq + Hash> impl Hash;
Maybe<T: ops::Eq + ops::Order> impl ops::Order;

struct Dual: ops::Eq<Other> {
    x: i32;
}

struct Other {
    y: i32;
}

fn Dual::ops::Eq<Other>.eq(other: &Other): bool {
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

    if (OpCode::ping == OpCode::pong || !(OpCode::ping < OpCode::pong) || !(OpCode::pong < OpCode::close)) {
        return 4;
    }
    var cmap = Map<OpCode, i32>::new();
    discard cmap.insert(OpCode::pong, 77);
    if let ov = cmap.get(&OpCode::pong) {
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

    let m1 = Maybe<i32>::just { value: 9 };
    let m2 = Maybe<i32>::just { value: 12 };
    if (Maybe<i32>::nothing == m1 || !(Maybe<i32>::nothing < m1) || !(m1 < m2)) {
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
struct Bad: ops::Eq {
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
struct Bad: Hash {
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
struct Bad: ops::Eq, ops::Order {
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
enum Bad: ops::Eq {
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
enum Bad: ops::Eq, ops::Order {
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
struct Bad: ops::Eq<Other> {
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
fn main(): bool { return PlainEnum::a == PlainEnum::b; }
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
c union BadUnion: ops::Eq {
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
struct Wrap<T>: ops::Eq { val: T; }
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
    fn mix(other: &Rhs): bool {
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
struct Bad: Mix<Other> {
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
    fn tag_sum(): i32 {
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
    fn tag_sum_b(): i32 {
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

struct Wrap<T>: ops::Eq {
    val: T;
}

struct Both: mod_a::Codec, mod_b::Codec {
    x: i32;
    y: i32;
}

enum Kind: mod_a::Codec, mod_b::Codec {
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
    let k = Kind::beta { x: 3 };
    if (k.tag_sum() != 110 || k.tag_sum_b() != 220) {
        return 3;
    }
    return 0;
}
""",
            )

    return [("DerivedOpsTests", LDx3DerivedOpsTests)]


def _section_own_interface_any() -> list[tuple[str, type[unittest.TestCase]]]:
    """Phase 4 L-DX.6 tests: `own I` owned interface objects and `std::any` (`Any` / `TransferAny`).

Covers:
  - Former E0901 (`own I`, `new T as own I`, `move x as own I`, heterogeneous containers, returns)
  - Shared/mutable dynamic method dispatch on `own I` & borrowing `&own I -> &I` / `&mut own I -> &mut I`
  - Single-drop verification across debug (`--debug=full`) and release (`--release`) for `own I`,
    `Any.downcast<T>()` (match & mismatch), `Any.try_downcast<T>()`, ZSTs, and `TransferAny` over threads
  - Compile-fail rejections: non-`Transfer` handoffs (`own I`, `Any`, `TransferAny.new<NonTransfer>`),
    `linear` / borrowed payloads, immutable `&mut Self` calls, deref `*own I`, and missing `move` (`E0205`)
"""

    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest

    ROOT = _AGNI_REPO_ROOT


    def _default_compiler() -> Path:
        exe = "agni.exe" if os.name == "nt" else "agni"
        if build_dir := os.environ.get("AGNI_BUILD_DIR"):
            return (Path(build_dir) / exe).resolve()
        for build_dir in ("build-release", "build", "build-debug"):
            candidate = ROOT / build_dir / exe
            if candidate.is_file():
                return candidate.resolve()
        return (ROOT / "build-release" / exe).resolve()


    COMPILER = get_compiler()


    class LDx6OwnInterfaceAnyTests(unittest.TestCase):
        def setUp(self) -> None:
            tmp = tempfile.TemporaryDirectory(prefix="ldx6-")
            self.addCleanup(tmp.cleanup)
            self.root = Path(tmp.name)
            self.env = dict(
                os.environ,
                AGNI_DAEMON="off",
                AGNI_STD_CACHE="off",
                AGNI_COLOR="never",
            )

        def _invoke(self, *args: str) -> subprocess.CompletedProcess[str]:
            return subprocess.run(
                [str(COMPILER), *args],
                cwd=self.root,
                env=self.env,
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=120,
            )

        def _build_and_run(
            self, name: str, source: str, *build_flags: str, expected_exit: int = 0
        ) -> subprocess.CompletedProcess[str]:
            src = self.root / f"{name}.agni"
            exe = self.root / f"{name}{'.exe' if os.name == 'nt' else ''}"
            src.write_text(source, encoding="utf-8")
            res = self._invoke(
                "build",
                str(src),
                "-o",
                str(exe),
                "--cache-root",
                str(self.root / f"{name}-cache"),
                *build_flags,
            )
            self.assertEqual(res.returncode, 0, (name, build_flags, res.stdout, res.stderr))
            run = subprocess.run(
                [str(exe)],
                cwd=self.root,
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=60,
            )
            self.assertEqual(run.returncode, expected_exit, (name, build_flags, run.stdout, run.stderr))
            return run

        def _check_reject(
            self, name: str, source: str, expected_codes: tuple[str, ...]
        ) -> list[str]:
            src = self.root / f"{name}.agni"
            src.write_text(source, encoding="utf-8")
            res = self._invoke(
                "check",
                str(src),
                "--format",
                "json",
                "--cache-root",
                str(self.root / f"{name}-cache"),
            )
            self.assertNotEqual(res.returncode, 0, (name, res.stdout, res.stderr))
            report = json.loads(res.stdout)
            codes = [d["code"] for d in report["diagnostics"] if d["severity"] == "error"]
            self.assertTrue(
                any(c in expected_codes for c in codes),
                (name, expected_codes, codes, report),
            )
            return codes

        def test_own_interface_dispatch_collections_and_returns(self) -> None:
            source = """module main;
import std::collection::ArrayList;

interface Counter {
    fn read(): i32;
    mut fn add(delta: i32);
}

interface Marker {}

struct Step: Counter, Marker {
    val: i32;
}
fn Step.read(): i32 {
    return self.val;
}
mut fn Step.add(delta: i32) {
    self.val += delta;
}

struct DoubleStep: Counter {
    val: i32;
}
fn DoubleStep.read(): i32 {
    return self.val;
}
mut fn DoubleStep.add(delta: i32) {
    self.val += delta * 2;
}

struct Boxed<T: Counter + Owned>: Counter {
    inner: T;
}
fn Boxed.read(): i32 {
    return self.inner.read();
}
mut fn Boxed.add(delta: i32) {
    self.inner.add(delta);
}

fn read_borrowed(c: &Counter): i32 {
    return c.read();
}

fn bump_borrowed(c: &mut Counter, n: i32) {
    c.add(n);
}

fn make_step(seed: i32): own Counter {
    let s = new Step { val: seed };
    return s; // L-DX.2 implicit move + own Step -> own Counter coercion
}

fn make_boxed<T: Counter + Owned>(v: T): own Counter {
    return new Boxed<T> { inner: move v } as own Counter;
}

fn main(): i32 {
    // Former E0901 sites: `new T as own I`, empty marker interface, heterogeneous list.
    var direct = new Step { val: 10 } as own Counter;
    direct.add(5);
    if (direct.read() != 15) {
        return 1;
    }
    if (read_borrowed(&direct) != 15) {
        return 2;
    }
    bump_borrowed(&mut direct, 3);
    if (direct.read() != 18) {
        return 3;
    }

    let marker: own Marker = new Step { val: 1 } as own Marker;
    discard &marker;

    var list = ArrayList<own Counter>::new();
    list.push(move direct);
    list.push(new DoubleStep { val: 4 } as own Counter);
    list.push(make_step(7));
    list.push(make_boxed<Step>(Step { val: 20 }));

    var total: i32 = 0;
    for (var i: usize = 0; i < list.len(); i += 1) {
        list[i].add(2);
        total += list[i].read();
    }
    // direct: 18+2=20, DoubleStep: 4+4=8, make_step: 7+2=9, Boxed<Step>: 20+2=22 => 59
    if (total != 59) {
        return 4;
    }
    return 0;
}
"""
            for mode, flags in (("debug", ("--debug=full",)), ("release", ("--release",))):
                with self.subTest(mode=mode):
                    self._build_and_run(f"own_iface_{mode}", source, *flags, expected_exit=0)

        def test_single_drop_own_interface_and_any_debug_and_release(self) -> None:
            source = """module main;
import std::any::Any;
import std::any::TransferAny;
import std::atomic::Atomic;
import std::atomic::MemoryOrder;
import std::collection::ArrayList;
import std::string::String;
import std::sync::mpsc;
import std::thread;

interface Named {
    fn tag(): i32;
}

struct Tracked: Named {
    tag_val: i32;
    drops: i32*;
}
Tracked impl not Copy;

fn Tracked.tag(): i32 {
    return self.tag_val;
}

drop fn Tracked(self: &mut Tracked) {
    unsafe {
        let cur = self.drops.read();
        self.drops.write(cur + 1);
    }
}

struct ZstTracked {
    marker: u8[0];
}
ZstTracked impl not Copy;

static ZST_DROPS: Atomic<i32> = Atomic::new(0);

drop fn ZstTracked(self: &mut ZstTracked) {
    discard ZST_DROPS.fetch_add_wrapping(1);
}

struct SendTracked {
    val: i32;
    drops: const Atomic<i32>*;
}
SendTracked impl not Copy;
/// SAFETY(transfer): `drops` points to a process-lifetime static `Atomic<i32>`.
SendTracked impl unsafe Transfer;

drop fn SendTracked(self: &mut SendTracked) {
    unsafe {
        let p = self.drops;
        discard (*p).fetch_add_wrapping(1);
    }
}

static THREAD_DROPS: Atomic<i32> = Atomic::new(0);

fn main(): i32 {
    var drops: i32 = 0;

    // 1. Direct `own Named` drop on scope exit => 1 drop.
    {
        let obj: own Named = new Tracked { tag_val: 11, drops: &raw mut drops } as own Named;
        if (obj.tag() != 11) {
            return 1;
        }
    }
    if (drops != 1) {
        return 2;
    }

    // 2. Heterogeneous `ArrayList<own Named>` + `move` => exact 1 drop per element.
    {
        var items = ArrayList<own Named>::new();
        let a = new Tracked { tag_val: 22, drops: &raw mut drops } as own Named;
        items.push(move a);
        items.push(new Tracked { tag_val: 33, drops: &raw mut drops } as own Named);
        if (drops != 1) {
            return 3;
        }
    }
    if (drops != 3) {
        return 4;
    }

    // 3. `Any` dropped without downcast => 1 drop.
    {
        let boxed = Any::new(Tracked { tag_val: 44, drops: &raw mut drops });
        if (!boxed.is<Tracked>() || boxed.is<i32>()) {
            return 5;
        }
        if (drops != 3) {
            return 6;
        }
    }
    if (drops != 4) {
        return 7;
    }

    // 4. `Any` successful downcast<Tracked>() + downcast_ref / downcast_mut => exact 1 drop after caller drops value.
    {
        var a = Any::new(Tracked { tag_val: 50, drops: &raw mut drops });
        if let r = a.downcast_ref<Tracked>() {
            if (r.tag_val != 50) {
                return 8;
            }
        } else {
            return 9;
        }
        if let m = a.downcast_mut<Tracked>() {
            m.tag_val = 55;
        } else {
            return 10;
        }
        if (drops != 4) {
            return 11;
        }
        let recovered = (move a).downcast<Tracked>();
        if (drops != 4) {
            return 12;
        }
        if let val = move recovered {
            if (val.tag_val != 55) {
                return 13;
            }
        } else {
            return 14;
        }
        // `recovered` dropped at end of `if let val = ...`? Let's check after scope exits.
    }
    if (drops != 5) {
        return 15;
    }

    // 5. `Any` FAILED downcast<i32>() => payload drops ONCE immediately.
    {
        let a = Any::new(Tracked { tag_val: 66, drops: &raw mut drops });
        let wrong = (move a).downcast<i32>();
        if (wrong != null) {
            return 16;
        }
        if (drops != 6) {
            return 17;
        }
    }
    if (drops != 6) {
        return 18;
    }

    // 6. `Any.try_downcast<Wrong>()` preserves payload untouched (0 drops), drops once when `err(a)` drops.
    {
        let a = Any::new(Tracked { tag_val: 77, drops: &raw mut drops });
        match (move a).try_downcast<i32>() {
            ok(_n) => { return 19; }
            err(back) => {
                if (drops != 6) {
                    return 20;
                }
                match (move back).try_downcast<Tracked>() {
                    ok(v) => {
                        if (v.tag_val != 77 || drops != 6) {
                            return 21;
                        }
                    }
                    err(_missing) => { return 22; }
                }
            }
        }
    }
    if (drops != 7) {
        return 23;
    }

    // 7. Owned String + ZST drop tracking in `Any`.
    {
        let s_any = Any::new(String::from("agni-any"));
        let s_got = (move s_any).downcast<String>();
        if let s = move s_got {
            if (s.len() != 8) {
                return 24;
            }
        } else {
            return 25;
        }
    }
    {
        let z_ok = Any::new(ZstTracked { marker: [] });
        if ((move z_ok).downcast<ZstTracked>() == null) {
            return 26;
        }
        let z_bad = Any::new(ZstTracked { marker: [] });
        if ((move z_bad).downcast<i32>() != null) {
            return 27;
        }
    }
    if (ZST_DROPS.load() != 2) {
        return 28;
    }

    // 8. `TransferAny` over `thread::start` + `mpsc::channel`, single drop on receiver.
    let pair = mpsc::channel<TransferAny>(4);
    let tx = move pair.sender;
    let rx = move pair.receiver;
    let handle = thread::start(fn [move tx](): i32 {
        let msg = TransferAny::new(SendTracked { val: 99, drops: &raw THREAD_DROPS });
        discard tx.send(move msg);
        return 0;
    });
    if let received = rx.recv() {
        if (THREAD_DROPS.load() != 0) {
            return 29;
        }
        if let unpacked = (move received).downcast<SendTracked>() {
            if (unpacked.val != 99) {
                return 30;
            }
        } else {
            return 31;
        }
    } else {
        return 32;
    }
    if ((move handle).join() != 0) {
        return 33;
    }
    if (THREAD_DROPS.load() != 1) {
        return 34;
    }

    return 0;
}
"""
            for mode, flags in (("debug", ("--debug=full",)), ("release", ("--release",))):
                with self.subTest(mode=mode):
                    self._build_and_run(f"single_drop_{mode}", source, *flags, expected_exit=0)

        def test_negative_safety_transfer_and_linearity(self) -> None:
            # 1. Default `own I` is `!Transfer`: handing across `thread::start` or `mpsc::channel` fails E0863.
            self._check_reject(
                "reject_own_iface_thread_handoff",
                """module main;
import std::thread;

interface Work {
    fn run(): i32;
}
struct Job: Work {
    v: i32;
}
fn Job.run(): i32 {
    return self.v;
}
fn main(): i32 {
    let w: own Work = new Job { v: 1 } as own Work;
    let h = thread::start(fn [move w](): i32 {
        return w.run();
    });
    return h.join().unwrap_or(0);
}
""",
                ("E0863",),
            )
            self._check_reject(
                "reject_own_iface_channel_handoff",
                """module main;
import std::sync::mpsc;
import std::thread;

interface Work {
    fn run(): i32;
}
struct Job: Work {
    v: i32;
}
fn Job.run(): i32 {
    return self.v;
}
fn main(): i32 {
    let ch = mpsc::channel<own Work>(4);
    let tx = ch.sender;
    let h = thread::start(fn [move tx](): i32 {
        discard tx.send(new Job { v: 1 } as own Work);
        return 0;
    });
    discard move ch.receiver;
    return h.join().unwrap_or(0);
}
""",
                ("E0863",),
            )

            # 2. `Any` is `!Transfer`: handing across `thread::start` fails E0863.
            self._check_reject(
                "reject_any_thread_handoff",
                """module main;
import std::any::Any;
import std::thread;

fn main(): i32 {
    let a = Any::new(42);
    let h = thread::start(fn [move a](): i32 {
        return (move a).downcast<i32>() ?? 0;
    });
    return h.join().unwrap_or(0);
}
""",
                ("E0863",),
            )

            # 3. `TransferAny.new` rejects non-`Transfer` payloads (`Shared<i32>` / `impl not Transfer`).
            self._check_reject(
                "reject_transfer_any_non_transfer",
                """module main;
import std::any::TransferAny;
import std::shared::Shared;

fn main(): i32 {
    let ta = TransferAny::new(Shared<i32>::new(5));
    discard move ta;
    return 0;
}
""",
                ("E0863", "E0102"),
            )

            # 4. Linear payload rejected in both `new T as own I` and `Any.new(T)`.
            self._check_reject(
                "reject_linear_in_own_iface",
                """module main;

interface I {
    fn ping(): i32;
}
linear struct Token: I {
    v: i32;
}
fn Token.ping(): i32 {
    return self.v;
}
fn main(): i32 {
    let x: own I = new Token { v: 1 } as own I;
    return x.ping();
}
""",
                ("E0208", "E0102", "E0206", "E0423"),
            )
            self._check_reject(
                "reject_linear_in_any",
                """module main;
import std::any::Any;

linear struct Token {
    v: i32;
}
fn main(): i32 {
    let a = Any::new(Token { v: 1 });
    discard move a;
    return 0;
}
""",
                ("E0126", "E0102", "E0206"),
            )

            # 5. Borrowed / ref-struct payload rejected in `Any.new` (`Owned`) and `own I`.
            self._check_reject(
                "reject_borrowed_in_any",
                """module main;
import std::any::Any;
import std::string::String;

fn main(): i32 {
    let s = String::from("hi");
    let a = Any::new(s.view());
    discard move a;
    return 0;
}
""",
                ("E0102", "E0207", "E0204"),
            )

            # 6. `own I` enforces non-Copy explicit `move`, use-after-move, immutable `&mut Self`, and no `*own I`.
            self._check_reject(
                "reject_missing_move_into_own_iface",
                """module main;

interface I {
    fn get(): i32;
}
struct S: I {
    v: i32;
}
fn S.get(): i32 {
    return self.v;
}
fn main(): i32 {
    let s = new S { v: 1 };
    let x: own I = s;
    return x.get();
}
""",
                ("E0205",),
            )
            self._check_reject(
                "reject_use_after_move_own_iface",
                """module main;

interface I {
    fn get(): i32;
}
struct S: I {
    v: i32;
}
fn S.get(): i32 {
    return self.v;
}
fn main(): i32 {
    let a: own I = new S { v: 1 } as own I;
    let b: own I = move a;
    return a.get() + b.get();
}
""",
                ("E0201",),
            )
            self._check_reject(
                "reject_mut_method_on_immutable_own_iface",
                """module main;

interface I {
    mut fn bump();
}
struct S: I {
    v: i32;
}
mut fn S.bump() {
    self.v += 1;
}
fn main(): i32 {
    let a: own I = new S { v: 1 } as own I;
    a.bump();
    return 0;
}
""",
                ("E0102", "E0104"),
            )
            self._check_reject(
                "reject_deref_own_iface",
                """module main;

interface I {
    fn get(): i32;
}
struct S: I {
    v: i32;
}
fn S.get(): i32 {
    return self.v;
}
fn main(): i32 {
    let a: own I = new S { v: 1 } as own I;
    discard *a;
    return 0;
}
""",
                ("E0102",),
            )
            self._check_reject(
                "reject_non_object_safe_own_iface",
                """module main;

interface Bad {
    fn clone_self(): Self;
}
struct S: Bad {
    v: i32;
}
fn S.clone_self(): Self {
    return S { v: self.v };
}
fn main(): i32 {
    let a: own Bad = new S { v: 1 } as own Bad;
    let _b = a.clone_self();
    return 0;
}
""",
                ("E0421",),
            )

    return [("OwnInterfaceAnyTests", LDx6OwnInterfaceAnyTests)]


def _section_exclusive_for() -> list[tuple[str, type[unittest.TestCase]]]:
    """L-DX.7 Part 2 tests: exclusive `for` over &mut/SliceMut views and Iterator default methods."""

    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest


    ROOT = _AGNI_REPO_ROOT
    STD_ROOT = ROOT / "stdlib"


    def _resolve_compiler() -> Path:
        if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
            candidate = Path(str(get_compiler())).resolve(strict=True)
            if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
                str(get_compiler())
            return candidate
        for rel in ("build-release/agni.exe", "build/agni.exe", "build-release/agni", "build/agni"):
            candidate = ROOT / rel
            if candidate.is_file():
                return candidate
        raise RuntimeError("agni executable not found; pass path as argv[1]")


    COMPILER = get_compiler()


    class Ldx7ExclusiveForTests(unittest.TestCase):
        def setUp(self):
            work = tempfile.TemporaryDirectory(prefix="ldx7-")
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
                timeout=120,
            )

        def run_ok(self, name: str, source: str, expected_exit: int = 0):
            src = self.root / f"{name}.agni"
            src.write_text(source, encoding="utf-8")
            res = self.invoke("run", str(src), "--std-root", str(STD_ROOT))
            self.assertEqual(res.returncode, expected_exit, (name, res.returncode, res.stdout, res.stderr))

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

        def test_exclusive_for_over_slice_mut_and_mut_refs(self):
            self.run_ok(
                "exclusive_views_mutate",
                """module test;
import std::collection::ArrayList;

fn bump_slice_mut(px: SliceMut<i32>) {
    for (p in px) {
        *p += 1;
    }
}

fn bump_list_ref(list: &mut ArrayList<i32>) {
    for (item in list) {
        *item *= 3;
    }
}

fn bump_enumerated(px: SliceMut<i32>) {
    for ((i, p) in px.enumerate()) {
        *p += i as i32;
    }
}

fn main(): i32 {
    var xs = ArrayList<i32>::new();
    for (i in 0..4) {
        xs.push(i + 1); // [1, 2, 3, 4]
    }
    for (x in xs.as_mut_slice()) {
        *x *= 2; // [2, 4, 6, 8]
    }
    bump_slice_mut(xs.as_mut_slice()); // [3, 5, 7, 9]
    bump_list_ref(&mut xs); // [9, 15, 21, 27]
    bump_enumerated(xs.as_mut_slice()); // [9, 16, 23, 30]

    var arr: i32[3] = [10, 20, 30];
    let arr_mut: &mut i32[3] = &mut arr;
    for (v in arr_mut) {
        *v -= 5;
    }

    var sum = 0;
    for (x in xs.as_slice()) {
        sum += *x;
    }
    for (v in arr) {
        sum += *v;
    }
    // (9 + 16 + 23 + 30) + (5 + 15 + 25) = 78 + 45 = 123
    return if (sum == 123) { 0 } else { 1 };
}
""",
            )

        def test_shared_for_still_rejects_writes(self):
            self.check_reject(
                "shared_slice_rejects_write",
                """module test;
fn main(): i32 {
    var arr: i32[3] = [1, 2, 3];
    let view: Slice<i32> = &arr[..];
    for (x in view) {
        *x = 9;
    }
    return 0;
}
""",
                "E0104",
            )
            self.check_reject(
                "shared_array_rejects_write",
                """module test;
fn main(): i32 {
    var arr: i32[3] = [1, 2, 3];
    for (x in arr) {
        *x += 1;
    }
    return 0;
}
""",
                "E0104",
            )
            self.check_reject(
                "as_slice_rejects_write",
                """module test;
import std::collection::ArrayList;
fn main(): i32 {
    var xs = ArrayList<i32>::new();
    xs.push(1);
    for (x in xs.as_slice()) {
        *x = 2;
    }
    return 0;
}
""",
                "E0104",
            )
            self.check_reject(
                "shared_slice_rejects_as_mut_ptr",
                """module test;
fn main(): i32 {
    let arr: i32[3] = [1, 2, 3];
    let view: Slice<i32> = &arr[..];
    let _p = view.as_mut_ptr();
    return 0;
}
""",
                "E0102",
            )
            self.check_reject(
                "as_slice_rejects_as_mut_ptr",
                """module test;
import std::collection::ArrayList;
fn main(): i32 {
    var xs = ArrayList<i32>::new();
    xs.push(1);
    let _p = xs.as_slice().as_mut_ptr();
    return 0;
}
""",
                "E0102",
            )

        def test_iterator_generic_and_lending_default_methods_directly(self):
            self.run_ok(
                "iterator_direct_defaults",
                """module test;
import std::iter;
import std::ops;
import std::slice;

struct Countdown: iter::Iterator {
    cur: i32;
}
type Countdown::Item = i32;
mut fn Countdown.next(): i32? {
    if (self.cur <= 0) { return null; }
    let v = self.cur;
    self.cur -= 1;
    return v;
}

struct CopyCounter: iter::Iterator {
    cur: i32;
    limit: i32;
}
type CopyCounter::Item = i32;
mut fn CopyCounter.next(): i32? {
    if (self.cur >= self.limit) { return null; }
    let v = self.cur;
    self.cur += 1;
    return v;
}

ref struct SliceRefIter: iter::Iterator {
    s: Slice<i32>;
    idx: usize;
}
type SliceRefIter::Item = &i32;
mut fn SliceRefIter.next(): &i32? from self.s {
    if (self.idx >= self.s.len()) { return null; }
    let p = &self.s[self.idx];
    self.idx += 1;
    return p;
}

fn cmp_i32(a: &i32, b: &i32): ops::Ordering {
    if (*a < *b) { return ops::Ordering::less; }
    if (*a > *b) { return ops::Ordering::greater; }
    return ops::Ordering::equal;
}

fn main(): i32 {
    // Direct generic defaults on non-Copy user Iterator (no iter::from needed)
    let folded = (Countdown { cur: 6 })
        .filter(fn(x: &i32): bool => *x % 2 == 0)   // 6, 4, 2
        .map(fn(x: i32): i32 => x * 10)             // 60, 40, 20
        .take(2)                                    // 60, 40
        .fold(0, fn(acc: i32, x: i32): i32 => acc + x);
    if (folded != 100) { return 1; }

    // Copy Iterator default methods (tests Copy settlement + move forwarding)
    let copy_sum = (CopyCounter { cur: 1, limit: 6 })
        .skip(1)                                    // 2, 3, 4, 5
        .step_by(2)                                 // 2, 4
        .fold(0, fn(acc: i32, x: i32): i32 => acc + x);
    if (copy_sum != 6) { return 2; }

    if (!(CopyCounter { cur: 0, limit: 4 }).any(fn(x: i32): bool => x == 3)) { return 3; }
    if (!(CopyCounter { cur: 2, limit: 5 }).all(fn(x: i32): bool => x >= 2)) { return 4; }
    if let pos = (CopyCounter { cur: 10, limit: 15 }).position(fn(x: i32): bool => x == 13) {
        if (pos != 3) { return 5; }
    } else { return 6; }

    if let found = (Countdown { cur: 5 }).find(fn(x: &i32): bool => *x == 2) {
        if (found != 2) { return 7; }
    } else { return 8; }

    if let tail = (Countdown { cur: 5 }).last() {
        if (tail != 1) { return 9; }
    } else { return 10; }

    if let red = (Countdown { cur: 4 }).reduce(fn(a: i32, b: i32): i32 => a + b) {
        if (red != 10) { return 11; }
    } else { return 12; }

    var seen = 0;
    (Countdown { cur: 4 }).take_while(fn(x: &i32): bool => *x > 1).for_each(fn(x: i32) {
        seen += x; // 4 + 3 + 2 = 9
    });
    if (seen != 9) { return 13; }

    let zipped = (CopyCounter { cur: 1, limit: 3 })
        .zip(CopyCounter { cur: 10, limit: 12 })
        .enumerate()
        .fold(0, fn(acc: i32, e: (usize, (i32, i32))): i32 => acc + e.0 as i32 + e.1.0 + e.1.1);
    if (zipped != 25) { return 14; } // (0+1+10) + (1+2+11) = 25

    if let mn = (Countdown { cur: 5 }).min_by(cmp_i32) {
        if (mn != 1) { return 15; }
    } else { return 16; }
    if let mx = (Countdown { cur: 5 }).max_by_key(fn(x: &i32): i32 => *x * 2) {
        if (mx != 5) { return 17; }
    } else { return 18; }

    let fm = (CopyCounter { cur: 0, limit: 4 })
        .filter_map(fn(x: i32): i32? => if (x % 2 == 0) { x + 10 } else { null })
        .fold(0, fn(acc: i32, x: i32): i32 => acc + x);
    if (fm != 22) { return 19; }

    let sw = (CopyCounter { cur: 1, limit: 6 })
        .skip_while(fn(x: &i32): bool => *x < 4)
        .fold(0, fn(acc: i32, x: i32): i32 => acc + x);
    if (sw != 9) { return 20; }

    // Borrow-carrying ref-struct iterator direct default chaining
    let arr: i32[4] = [10, 20, 30, 40];
    let rsum = (SliceRefIter { s: arr[0..4], idx: 0 })
        .filter(fn(p: &&i32): bool => **p >= 20)
        .map(fn(p: &i32): i32 => *p)
        .fold(0, fn(acc: i32, x: i32): i32 => acc + x);
    if (rsum != 90) { return 21; }

    return 0;
}
""",
            )

            # Borrow safety preserved through lending Iterator default methods
            self.check_reject(
                "lending_default_borrow_conflict",
                """module test;
import std::iter;
import std::slice;

ref struct SliceRefIter: iter::Iterator {
    s: Slice<i32>;
    idx: usize;
}
type SliceRefIter::Item = &i32;
mut fn SliceRefIter.next(): &i32? from self.s {
    if (self.idx >= self.s.len()) { return null; }
    let p = &self.s[self.idx];
    self.idx += 1;
    return p;
}

fn main(): i32 {
    var arr: i32[3] = [1, 2, 3];
    var chained = (SliceRefIter { s: arr[0..3], idx: 0 }).take(2);
    arr[0] = 99;
    discard chained.count();
    return 0;
}
""",
                "E0202",
            )

    return [("Ldx7ExclusiveForTests", Ldx7ExclusiveForTests)]


def _section_stdlib_iter_deref() -> list[tuple[str, type[unittest.TestCase]]]:
    """L-DX.7 Part 1 + L7.2 Part 1 stdlib tests: Iterator defaults and Deref/DerefMut."""

    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest


    ROOT = _AGNI_REPO_ROOT
    STD_ROOT = ROOT / "stdlib"


    def _resolve_compiler():
        if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
            candidate = Path(str(get_compiler())).resolve(strict=True)
            # Accept optional second work_dir positional arg used by CTest runner.
            if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
                str(get_compiler())
            return candidate
        for rel in ("build-release/agni.exe", "build/agni.exe", "build-release/agni", "build/agni"):
            p = ROOT / rel
            if p.exists():
                return p
        raise RuntimeError("agni executable not found; pass path as argv[1]")


    class Ldx7L72StdlibTests(unittest.TestCase):
        def setUp(self):
            work = tempfile.TemporaryDirectory(prefix="ldx7_l72_")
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
                timeout=120,
            )

        def run_ok(self, source, expected_exit=0):
            path = self.root / "main.agni"
            path.write_text(source, encoding="utf-8")
            res = self.invoke("run", str(path), "--std-root", str(STD_ROOT))
            self.assertEqual(
                res.returncode,
                expected_exit,
                (res.returncode, res.stdout, res.stderr, source),
            )

        def check_reject(self, source, code):
            path = self.root / "main.agni"
            path.write_text(source, encoding="utf-8")
            res = self.invoke(
                "check",
                str(path),
                "--std-root",
                str(STD_ROOT),
                "--format",
                "json",
                "--diagnostics-version",
                "1.2",
            )
            self.assertNotEqual(res.returncode, 0, ("expected reject", res.stdout, source))
            report = json.loads(res.stdout)
            errors = [d for d in report["diagnostics"] if d["severity"] == "error"]
            self.assertTrue(errors, report)
            self.assertIn(code, {d["code"] for d in errors}, report)

        def test_iterator_default_methods_user_defined(self):
            self.run_ok(
                """module test;
import std::iter;
import std::slice;

struct Countdown: iter::Iterator {
    cur: i32;
}
type Countdown::Item = i32;
mut fn Countdown.next(): i32? {
    if (self.cur <= 0) { return null; }
    let v = self.cur;
    self.cur -= 1;
    return v;
}

ref struct SliceRefIter: iter::Iterator {
    s: Slice<i32>;
    idx: usize;
}
type SliceRefIter::Item = &i32;
mut fn SliceRefIter.next(): &i32? from self.s {
    if (self.idx >= self.s.len()) { return null; }
    let p = &self.s[self.idx];
    self.idx += 1;
    return p;
}

fn main(): i32 {
    var a = Countdown { cur: 5 };
    if (a.count() != 5) { return 1; }
    if (a.count() != 0) { return 2; }

    var b = Countdown { cur: 6 };
    if let second = b.nth(2) {
        if (second != 4) { return 3; }
    } else { return 4; }
    if (b.count() != 3) { return 5; }
    if (b.nth(0) != null) { return 6; }

    let arr: i32[4] = [10, 20, 30, 40];
    var sv1 = SliceRefIter { s: arr[0..4], idx: 0 };
    if (sv1.count() != 4) { return 7; }

    var sv2 = SliceRefIter { s: arr[0..4], idx: 0 };
    if let r = sv2.nth(2) {
        if (*r != 30) { return 8; }
    } else { return 9; }
    if (sv2.count() != 1) { return 10; }
    return 0;
}
"""
            )

        def test_iterator_fluent_and_stdlib_defaults(self):
            self.run_ok(
                """module test;
import std::iter;
import std::slice;

fn main(): i32 {
    var r = iter::range(10, 15);
    if let mid = r.nth(2) {
        if (mid != 12) { return 1; }
    } else { return 2; }
    if (r.count() != 2) { return 3; }

    var o = iter::once<i32>(77);
    if let v = o.nth(0) {
        if (v != 77) { return 4; }
    } else { return 5; }
    if (o.count() != 0) { return 6; }

    let arr: i32[5] = [1, 2, 3, 4, 5];
    let total = iter::from(arr[0..5].iter())
        .filter(fn(x: &&i32): bool => **x % 2 == 1)
        .map(fn(x: &i32): i32 => *x * 10)
        .take(2)
        .fold(0, fn(acc: i32, x: i32): i32 => acc + x);
    if (total != 40) { return 7; }

    var seen = 0;
    iter::from(iter::range(1, 5)).skip(1).for_each(fn(u: usize) { seen += u as i32; });
    if (seen != 9) { return 8; }

    if (!iter::from(iter::range(0, 4)).any(fn(u: usize): bool => u == 3)) { return 9; }
    if (!iter::from(iter::range(2, 5)).all(fn(u: usize): bool => u >= 2)) { return 10; }
    if let found = iter::from(iter::range(5, 9)).find(fn(u: &usize): bool => *u == 7) {
        if (found != 7) { return 11; }
    } else { return 12; }

    let chained = iter::from(iter::once<i32>(1)).chain(iter::once<i32>(2)).count();
    if (chained != 2) { return 13; }

    let zipped = iter::from(iter::range(1, 3))
        .zip(iter::range(10, 12))
        .enumerate()
        .fold(0 as usize, fn(acc: usize, e: (usize, (usize, usize))): usize => acc + e.0 + e.1.0 + e.1.1);
    if (zipped != 25) { return 14; }

    if let tail = iter::from(iter::range(3, 7)).last() {
        if (tail != 6) { return 15; }
    } else { return 16; }
    return 0;
}
"""
            )

        def test_deref_and_deref_mut_stdlib_and_user(self):
            self.run_ok(
                """module test;
import std::ops;
import std::memory::cleansing;
import std::memory::testing;
import std::memory::core;

struct BoxWrap<T>: ops::Deref, ops::DerefMut {
    val: T;
}
type BoxWrap::ops::Deref::Target = T;
type BoxWrap::ops::DerefMut::Target = T;

fn BoxWrap.deref(): &T from self {
    return &self.val;
}

mut fn BoxWrap.deref_mut(): &mut T from self {
    return &mut self.val;
}

fn read_target<ref D: ops::Deref>(box_ref: &D): &D::Target from box_ref {
    return box_ref.deref();
}

fn bump_target<ref D: ops::DerefMut>(box_ref: &mut D): &mut D::Target from box_ref {
    return box_ref.deref_mut();
}

fn main(): i32 {
    var b = BoxWrap<i32> { val: 41 };
    if (*read_target<BoxWrap<i32>>(&b) != 41) { return 1; }
    *bump_target<BoxWrap<i32>>(&mut b) += 1;
    if (*b.deref() != 42) { return 2; }

    var r = ops::Reverse<i32> { value: 9 };
    if (*read_target<ops::Reverse<i32>>(&r) != 9) { return 3; }
    *bump_target<ops::Reverse<i32>>(&mut r) = 19;
    if (*r.deref() != 19) { return 4; }

    var ca = cleansing::Cleansing<testing::Counting<core::Heap>>::new(
        testing::Counting<core::Heap>::new(core::Heap {})
    );
    if (ca.deref().live_blocks() != 0) { return 5; }
    discard ca.deref().deref();

    var fa = testing::Failing<testing::Counting<core::Heap>>::new(
        testing::Counting<core::Heap>::new(core::Heap {}),
        2
    );
    if (fa.deref().live_blocks() != 0) { return 6; }
    return 0;
}
"""
            )

        def test_deref_negative_borrow_and_mutex_optout(self):
            self.check_reject(
                """module test;
import std::ops;

struct BoxWrap<T>: ops::Deref {
    val: T;
}
type BoxWrap::ops::Deref::Target = T;
fn BoxWrap.deref(): &T from self { return &self.val; }

fn main(): i32 {
    var b = BoxWrap<i32> { val: 10 };
    let r = b.deref();
    b.val = 20;
    return *r;
}
""",
                "E0202",
            )

            self.check_reject(
                """module test;
import std::ops;
import std::iter;
import std::slice;

ref struct SliceRefIter: iter::Iterator {
    s: Slice<i32>;
    idx: usize;
}
type SliceRefIter::Item = &i32;
mut fn SliceRefIter.next(): &i32? from self.s {
    if (self.idx >= self.s.len()) { return null; }
    let p = &self.s[self.idx];
    self.idx += 1;
    return p;
}

fn main(): i32 {
    var arr: i32[2] = [1, 2];
    var it = SliceRefIter { s: arr[0..2], idx: 0 };
    if let r = it.nth(0) {
        arr[1] = 99;
        return *r;
    }
    return 0;
}
""",
                "E0202",
            )

            self.check_reject(
                """module test;
import std::ops;
import std::sync::mutex;

fn use_deref<ref D: ops::Deref>(d: &D): &D::Target from d {
    return d.deref();
}

fn main(): i32 {
    let m = mutex::Mutex<i32>::new(5);
    discard use_deref(&m);
    return 0;
}
""",
                "E0414",
            )

            self.check_reject(
                """module test;
import std::ops;
import std::memory::cleansing;
import std::memory::core;

fn use_deref_mut<ref D: ops::DerefMut>(d: &mut D): &mut D::Target from d {
    return d.deref_mut();
}

fn main(): i32 {
    var ca = cleansing::Cleansing<core::Heap>::new(core::Heap {});
    discard use_deref_mut(&mut ca);
    return 0;
}
""",
                "E0414",
            )

            self.check_reject(
                """module test;
import std::ops;
import std::memory::testing;
import std::memory::core;

fn use_deref_mut<ref D: ops::DerefMut>(d: &mut D): &mut D::Target from d {
    return d.deref_mut();
}

fn main(): i32 {
    var fa = testing::Failing<core::Heap>::new(core::Heap {}, 1);
    discard use_deref_mut(&mut fa);
    return 0;
}
""",
                "E0414",
            )

            self.check_reject(
                """module test;
import std::ops;
import std::memory::testing;
import std::memory::core;

fn use_deref_mut<ref D: ops::DerefMut>(d: &mut D): &mut D::Target from d {
    return d.deref_mut();
}

fn main(): i32 {
    var cnt = testing::Counting<core::Heap>::new(core::Heap {});
    discard use_deref_mut(&mut cnt);
    return 0;
}
""",
                "E0414",
            )

    return [("Ldx7L72StdlibTests", Ldx7L72StdlibTests)]


def _section_params_regression() -> list[tuple[str, type[unittest.TestCase]]]:
    """AS-11 regression suite: KEEP `params` — hardened end-to-end coverage.

Covers:
  1. Runtime: 0/1/multi args, generic, Slice<&SqlEncode>, prebuilt slice, &arr,
     L-to-R argument evaluation order, reverse non-Copy drop order, failed arg eval
     (`try` aborting mid-pack drops prior args cleanly), async suspension & cancellation.
  2. Negative diagnostics: E0102 (untyped empty & type mismatch), E0204 (illegal escape), E0124 rules.
  3. Zero heap allocation in emitted LLVM IR (exact `define` match, nonempty body, intended call/pack,
     reliable allocator regex + positive control proving allocator detection catches allocation).
  4. Formatter idempotence (`agni fmt --check` on declaration + calls).
  5. LSP signatureHelp (`textDocument/signatureHelp` via `agni lsp --stdio`).
  6. Incremental rebuild across `params` signature change.

Usage:
  python -I tests/test_as11_params_regression.py [<agni>] [<work_dir>]
"""
    import json
    import os
    from pathlib import Path
    import queue
    import re
    import shutil
    import subprocess
    import sys
    import threading
    from urllib.parse import quote

    sys.path.insert(0, str(_AGNI_TESTS_DIR))
    from agni_tool import find_agni

    HERE = _AGNI_TESTS_DIR
    REPO = HERE.parent
    EXE = ".exe" if os.name == "nt" else ""
    ALLOC_CALL_RE = re.compile(
        r"\bcall\b[^\n]*@(?:agni_allocate|crux_alloc|crux_realloc|malloc|calloc|realloc|aligned_alloc|_aligned_malloc|HeapAlloc)\b"
    )


    def run_tool(exe, args, cwd=None, env=None):
        run_env = os.environ.copy()
        if env:
            run_env.update(env)
        else:
            run_env.setdefault("AGNI_STD_CACHE", "off")
        return subprocess.run(
            [str(exe), *args],
            cwd=cwd,
            env=run_env,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
        )


    def extract_llvm_define(ir_text, symbol_name):
        pattern = re.compile(
            rf'^define\b[^\n]*@"?{re.escape(symbol_name)}"?\([^\n]*\)\s*[^{{\n]*\{{(.*?)^\}}',
            re.M | re.S,
        )
        matches = list(pattern.finditer(ir_text))
        assert len(matches) == 1, f"expected 1 define for @{symbol_name}, got {len(matches)}"
        body = matches[0].group(1)
        assert body.strip(), f"empty LLVM body for @{symbol_name}"
        return body


    def lsp_uri(path):
        text = Path(path).resolve().as_posix()
        return "file://" + ("" if text.startswith("/") else "/") + quote(text, safe="/:")


    def lsp_frame(msg):
        body = json.dumps(msg).encode("utf-8")
        return f"Content-Length: {len(body)}\r\n\r\n".encode("ascii") + body


    def test_lsp_signature_help(agni, work):
        lsp_dir = work / "lsp_pkg"
        lsp_dir.mkdir(parents=True, exist_ok=True)
        main_path = lsp_dir / "main.agni"
        text = (
            "module main;\n"
            "import std::sql::SqlEncode;\n"
            "\n"
            "fn sum(params xs: Slice<i32>): i32 { return 0; }\n"
            "fn count_sql(tag: i32, params args: Slice<&SqlEncode>): usize { return args.len(); }\n"
            "\n"
            "fn main(): i32 {\n"
            "    let id: i64 = 1;\n"
            "    let a = sum(1, 2);\n"
            "    let b = count_sql(0, &id);\n"
            "    return a + (b as i32);\n"
            "}\n"
        )
        main_path.write_text(text, encoding="utf-8")

        proc = subprocess.Popen(
            [str(agni), "lsp", "--stdio"],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            cwd=lsp_dir,
            env=dict(os.environ, AGNI_STD_CACHE="off"),
        )
        inbox = queue.Queue()

        def reader():
            try:
                while True:
                    length = None
                    while True:
                        line = proc.stdout.readline()
                        if not line:
                            inbox.put(None)
                            return
                        if line == b"\r\n":
                            break
                        k, _, v = line.decode("ascii", errors="replace").partition(":")
                        if k.lower() == "content-length":
                            length = int(v.strip())
                    payload = proc.stdout.read(length)
                    inbox.put(json.loads(payload))
            except Exception:
                inbox.put(None)

        threading.Thread(target=reader, daemon=True).start()

        def request(req_id, method, params):
            proc.stdin.write(lsp_frame({"jsonrpc": "2.0", "id": req_id, "method": method, "params": params}))
            proc.stdin.flush()
            while True:
                msg = inbox.get(timeout=30)
                assert msg is not None, f"LSP server closed before responding to {method}"
                if msg.get("id") == req_id and "method" not in msg:
                    assert "error" not in msg, msg
                    return msg["result"]

        def notify(method, params):
            proc.stdin.write(lsp_frame({"jsonrpc": "2.0", "method": method, "params": params}))
            proc.stdin.flush()

        try:
            request(1, "initialize", {"processId": None, "rootUri": lsp_uri(lsp_dir), "capabilities": {}})
            notify("initialized", {})
            notify(
                "textDocument/didOpen",
                {"textDocument": {"uri": lsp_uri(main_path), "languageId": "agni", "version": 1, "text": text}},
            )

            # Cursor inside `sum(1, 2)` at `2`
            sum_off = text.index("sum(1, 2)") + len("sum(1, ")
            sum_lines = text[:sum_off].splitlines()
            res_sum = request(
                2,
                "textDocument/signatureHelp",
                {
                    "textDocument": {"uri": lsp_uri(main_path)},
                    "position": {"line": text[:sum_off].count("\n"), "character": len(sum_lines[-1]) if sum_lines else 0},
                },
            )
            assert res_sum and res_sum["signatures"], res_sum
            assert "params xs: Slice<i32>" in res_sum["signatures"][0]["label"], res_sum

            # Cursor inside `count_sql(0, &id)` at `&id`
            sql_off = text.index("count_sql(0, &id)") + len("count_sql(0, ")
            sql_lines = text[:sql_off].splitlines()
            res_sql = request(
                3,
                "textDocument/signatureHelp",
                {
                    "textDocument": {"uri": lsp_uri(main_path)},
                    "position": {"line": text[:sql_off].count("\n"), "character": len(sql_lines[-1]) if sql_lines else 0},
                },
            )
            assert res_sql and res_sql["signatures"], res_sql
            label = res_sql["signatures"][0]["label"]
            assert "params args: Slice<&" in label and "SqlEncode>" in label, res_sql

            request(4, "shutdown", {})
            notify("exit", {})
        finally:
            if proc.poll() is None:
                proc.terminate()
            proc.wait(timeout=15)


    def test_incremental_signature_change(agni, work):
        proj = work / "inc_pkg"
        (proj / "src").mkdir(parents=True)
        (proj / "agni.toml").write_text('[package]\nname = "inc_pkg"\nversion = "0.1.0"\n', encoding="utf-8")
        helper_path = proj / "src" / "helper.agni"
        main_path = proj / "src" / "main.agni"
        helper_path.write_text(
            "module helper;\n"
            "pub fn agg(params xs: Slice<i32>): i32 {\n"
            "    var s: i32 = 0;\n"
            "    for (i in 0..xs.len()) { s += xs[i]; }\n"
            "    return s;\n"
            "}\n",
            encoding="utf-8",
        )
        main_path.write_text(
            "module main;\n"
            "import helper;\n"
            "fn main(): i32 {\n"
            "    return helper::agg(10, 20) - 30;\n"
            "}\n",
            encoding="utf-8",
        )
        env = dict(os.environ, AGNI_STD_CACHE=str(work / "std-cache"), AGNI_DAEMON="off")
        r1 = run_tool(agni, ["run"], cwd=proj, env=env)
        assert r1.returncode == 0, f"initial run failed:\n{r1.stdout}\n{r1.stderr}"

        # Change signature: add required leading parameter `bias: i32`, keep `params xs: Slice<i32>`.
        helper_path.write_text(
            "module helper;\n"
            "pub fn agg(bias: i32, params xs: Slice<i32>): i32 {\n"
            "    var s: i32 = bias;\n"
            "    for (i in 0..xs.len()) { s += xs[i]; }\n"
            "    return s;\n"
            "}\n",
            encoding="utf-8",
        )
        main_path.write_text(
            "module main;\n"
            "import helper;\n"
            "fn main(): i32 {\n"
            "    return helper::agg(5, 10, 20) - 35;\n"
            "}\n",
            encoding="utf-8",
        )
        r2 = run_tool(agni, ["run"], cwd=proj, env=env)
        assert r2.returncode == 0, f"incremental sig change run failed:\n{r2.stdout}\n{r2.stderr}"

        # Verify stale 0-arg call fails cleanly after changing to require `bias: i32`.
        main_path.write_text(
            "module main;\n"
            "import helper;\n"
            "fn main(): i32 {\n"
            "    return helper::agg();\n"
            "}\n",
            encoding="utf-8",
        )
        r3 = run_tool(agni, ["check", "--format", "json"], cwd=proj, env=env)
        assert r3.returncode != 0, "expected 0-arg call after adding required param to fail"


    def main(argv=None):
        argv = sys.argv[1:] if argv is None else argv
        agni = find_agni(argv[0] if len(argv) >= 1 else None)
        work = Path(argv[1]).resolve() if len(argv) >= 2 else (REPO / "build-release" / "test-as11-work")
        shutil.rmtree(work, ignore_errors=True)
        work.mkdir(parents=True, exist_ok=True)
        try:
            # 1. Runtime suite: 0/1/multi args, generic, heterogeneous &SqlEncode, prebuilt slice, &arr,
            #    L-to-R eval order, reverse drop order, failed arg eval, async suspension & cancellation.
            run_src = work / "params_runtime.agni"
            run_src.write_text(
                "module main;\n"
                "import std::sql::SqlEncode;\n"
                "import std::string::StringView;\n"
                "import std::task;\n"
                "\n"
                "enum EvalErr { boom }\n"
                "\n"
                "fn sum(params xs: Slice<i32>): i32 {\n"
                "    var total: i32 = 0;\n"
                "    for (i in 0..xs.len()) {\n"
                "        total += xs[i];\n"
                "    }\n"
                "    return total;\n"
                "}\n"
                "\n"
                "fn count_generic<T>(params xs: Slice<T>): usize {\n"
                "    return xs.len();\n"
                "}\n"
                "\n"
                "fn count_sql(params args: Slice<&SqlEncode>): usize {\n"
                "    var n: usize = 0;\n"
                "    for (i in 0..args.len()) {\n"
                "        discard args[i].to_sql_param();\n"
                "        n += 1;\n"
                "    }\n"
                "    return n;\n"
                "}\n"
                "\n"
                "struct Tracked {\n"
                "    id: i32;\n"
                "    drops: i32*;\n"
                "    order: i32*;\n"
                "}\n"
                "drop fn Tracked(self: &mut Tracked) {\n"
                "    unsafe {\n"
                "        self.drops.write(self.drops.read() + 1);\n"
                "        self.order.write(self.order.read() * 10 + self.id);\n"
                "    }\n"
                "}\n"
                "\n"
                "fn make_tracked(id: i32, eval_seq: i32*, drops: i32*, order: i32*): Tracked {\n"
                "    unsafe {\n"
                "        eval_seq.write(eval_seq.read() * 10 + id);\n"
                "    }\n"
                "    return Tracked { id: id, drops: drops, order: order };\n"
                "}\n"
                "\n"
                "fn fail_tracked(drops: i32*, order: i32*): Tracked fails EvalErr {\n"
                "    return err(EvalErr::boom);\n"
                "}\n"
                "\n"
                "fn sum_tracked(params items: Slice<Tracked>): i32 {\n"
                "    var s: i32 = 0;\n"
                "    for (i in 0..items.len()) {\n"
                "        s += items[i].id;\n"
                "    }\n"
                "    return s;\n"
                "}\n"
                "\n"
                "fn test_failed_arg_cleanup(drops: i32*, order: i32*): i32 fails EvalErr {\n"
                "    let _unused = sum_tracked(\n"
                "        Tracked { id: 9, drops: drops, order: order },\n"
                "        try fail_tracked(drops, order)\n"
                "    );\n"
                "    return ok(_unused);\n"
                "}\n"
                "\n"
                "struct PendingOnce: task::Operation {\n"
                "    polled: bool;\n"
                "}\n"
                "type PendingOnce::Output = i32;\n"
                "mut fn PendingOnce.poll(cx: &mut task::Cx): task::Poll<i32> {\n"
                "    if (self.polled) { return task::Poll<i32>::ready { value: 1 }; }\n"
                "    self.polled = true;\n"
                "    cx.waker().wake();\n"
                "    return task::Poll<i32>::pending;\n"
                "}\n"
                "\n"
                "async fn step(v: i32): i32 {\n"
                "    discard await PendingOnce { polled: false };\n"
                "    return v + 1;\n"
                "}\n"
                "\n"
                "async fn async_params(drops: i32*, order: i32*): i32 {\n"
                "    let a = await step(10);\n"
                "    let b = sum(a, await step(20), 3);\n"
                "    let t = sum_tracked(\n"
                "        Tracked { id: 4, drops: drops, order: order },\n"
                "        Tracked { id: 5, drops: drops, order: order }\n"
                "    );\n"
                "    let c = await step(b + t);\n"
                "    return c;\n"
                "}\n"
                "\n"
                "async fn async_cancel_before_finish(drops: i32*, order: i32*): i32 {\n"
                "    let t = Tracked { id: 6, drops: drops, order: order };\n"
                "    let k = sum(await step(1), 2);\n"
                "    return k + t.id;\n"
                "}\n"
                "\n"
                "fn main(): i32 {\n"
                "    if (sum() != 0) { return 1; }\n"
                "    if (sum(7) != 7) { return 2; }\n"
                "    if (sum(1, 2, 3, 4) != 10) { return 3; }\n"
                "    if (count_generic<i32>() != 0) { return 4; }\n"
                "    if (count_generic(10, 20) != 2) { return 5; }\n"
                "\n"
                "    let arr: i32[3] = [5, 6, 7];\n"
                "    let sl: Slice<i32> = &arr[..];\n"
                "    if (sum(sl) != 18) { return 6; }\n"
                "    if (sum(&arr) != 18) { return 7; }\n"
                "\n"
                "    let id: i64 = 42;\n"
                "    let flag: bool = true;\n"
                "    let name: StringView = \"alice\";\n"
                "    if (count_sql(&id, &flag, &name) != 3) { return 8; }\n"
                "\n"
                "    // L-to-R argument evaluation order + reverse drop order\n"
                "    var eval_seq: i32 = 0;\n"
                "    var drop_count: i32 = 0;\n"
                "    var drop_order: i32 = 0;\n"
                "    let t_sum = sum_tracked(\n"
                "        make_tracked(1, &raw mut eval_seq, &raw mut drop_count, &raw mut drop_order),\n"
                "        make_tracked(2, &raw mut eval_seq, &raw mut drop_count, &raw mut drop_order),\n"
                "        make_tracked(3, &raw mut eval_seq, &raw mut drop_count, &raw mut drop_order)\n"
                "    );\n"
                "    if (t_sum != 6 || eval_seq != 123 || drop_count != 3 || drop_order != 321) { return 9; }\n"
                "\n"
                "    // Failed arg eval drops already-evaluated Tracked(9)\n"
                "    drop_count = 0;\n"
                "    drop_order = 0;\n"
                "    match test_failed_arg_cleanup(&raw mut drop_count, &raw mut drop_order) {\n"
                "        ok(_) => { return 10; },\n"
                "        err(_) => {},\n"
                "    }\n"
                "    if (drop_count != 1 || drop_order != 9) { return 11; }\n"
                "\n"
                "    // Async suspension with params + tracked cleanup\n"
                "    drop_count = 0;\n"
                "    drop_order = 0;\n"
                "    if (task::block_on(async_params(&raw mut drop_count, &raw mut drop_order)) != 45) { return 12; }\n"
                "    if (drop_count != 2 || drop_order != 54) { return 13; }\n"
                "\n"
                "    // Async cancellation: poll once (suspends at step(1)), then drop op\n"
                "    drop_count = 0;\n"
                "    drop_order = 0;\n"
                "    {\n"
                "        let w = task::Waker::noop();\n"
                "        var cx = task::Cx::from_waker(&w);\n"
                "        var op = async_cancel_before_finish(&raw mut drop_count, &raw mut drop_order);\n"
                "        discard op.poll(&mut cx);\n"
                "    }\n"
                "    if (drop_count != 1 || drop_order != 6) { return 14; }\n"
                "    return 0;\n"
                "}\n",
                encoding="utf-8",
            )
            exe = work / f"params_runtime{EXE}"
            r_build = run_tool(agni, ["build", str(run_src), "-o", str(exe), "--format", "json"])
            assert r_build.returncode == 0, f"build failed:\n{r_build.stdout}\n{r_build.stderr}"
            r_run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=15)
            assert r_run.returncode == 0, f"runtime failed rc={r_run.returncode}\n{r_run.stdout}\n{r_run.stderr}"
            print("ok   1. params runtime: 0/1/multi, generic, &SqlEncode, slice/&arr, L-to-R eval, reverse drop, failed arg, async suspend/cancel")

            # 2. Negative diagnostics: E0102 (untyped empty & type mismatch), E0204 (illegal escape), E0124 rules.
            neg_cases = [
                (
                    "untyped_empty",
                    "module main;\nfn f<T>(params xs: Slice<T>): usize { return xs.len(); }\nfn main(): i32 { discard f(); return 0; }\n",
                    "E0102",
                ),
                (
                    "type_mismatch",
                    "module main;\nfn f(params xs: Slice<i32>): usize { return xs.len(); }\nfn main(): i32 { discard f(1, true); return 0; }\n",
                    "E0102",
                ),
                (
                    "illegal_escape",
                    "module main;\nfn first(params xs: Slice<i32>): &i32 from xs { return &xs[0]; }\nfn bad(): &i32 { return first(1, 2); }\nfn main(): i32 { return 0; }\n",
                    "E0204",
                ),
                (
                    "e0124_not_last",
                    "module main;\nfn f(params xs: Slice<i32>, y: i32) {}\nfn main(): i32 { return 0; }\n",
                    "E0124",
                ),
                (
                    "e0124_slice_mut",
                    "module main;\nfn f(params xs: SliceMut<i32>) {}\nfn main(): i32 { return 0; }\n",
                    "E0124",
                ),
                (
                    "e0124_closure",
                    "module main;\nfn main(): i32 { let f = fn (params xs: Slice<i32>) {}; discard f; return 0; }\n",
                    "E0124",
                ),
            ]
            for name, code_text, expected_code in neg_cases:
                p = work / f"{name}.agni"
                p.write_text(code_text, encoding="utf-8")
                r = run_tool(agni, ["check", str(p), "--format", "json"])
                assert r.returncode != 0, f"expected {name} to fail with {expected_code}"
                diags = json.loads(r.stdout)["diagnostics"]
                assert any(d["code"] == expected_code for d in diags), f"{name}: expected {expected_code}, got {diags}"
            print("ok   2. params negative diagnostics: E0102 (untyped empty + mismatch), E0204, E0124 rules")

            # 3. Zero heap allocation in emitted LLVM IR + positive allocator control.
            ir_src = work / "params_no_alloc.agni"
            ir_src.write_text(
                "module main;\n"
                "struct HeapBox { v: i32; }\n"
                "fn sum(params xs: Slice<i32>): i32 {\n"
                "    var s: i32 = 0;\n"
                "    for (i in 0..xs.len()) { s += xs[i]; }\n"
                "    return s;\n"
                "}\n"
                "pub fn caller(a: i32, b: i32): i32 {\n"
                "    return sum(a, b, 3);\n"
                "}\n"
                "pub fn alloc_control(v: i32): i32 {\n"
                "    let box = new HeapBox { v: v };\n"
                "    return box.v;\n"
                "}\n"
                "fn main(): i32 { return caller(1, 2) + alloc_control(0) - 6; }\n",
                encoding="utf-8",
            )
            ir_cache = work / "ir-cache"
            ir_exe = work / f"params_no_alloc{EXE}"
            r_ir = run_tool(
                agni,
                [
                    "build",
                    str(ir_src),
                    "--backend=llvm",
                    "--emit-llvm",
                    "--cache-root",
                    str(ir_cache),
                    "-o",
                    str(ir_exe),
                    "--format",
                    "json",
                ],
            )
            assert r_ir.returncode == 0, f"emit-llvm failed:\n{r_ir.stdout}\n{r_ir.stderr}"
            ll_files = list(ir_cache.rglob("*.ll"))
            assert ll_files, f"no .ll files emitted under {ir_cache}"
            ir_text = "\n".join(p.read_text(encoding="utf-8", errors="replace") for p in ll_files)

            caller_ir = extract_llvm_define(ir_text, "agni_fn_main$caller")
            assert "alloca" in caller_ir, f"expected stack pack alloca in caller IR:\n{caller_ir}"
            assert "agni_fn_main$sum" in caller_ir, f"expected call to main$sum in caller IR:\n{caller_ir}"
            assert not ALLOC_CALL_RE.search(caller_ir), f"unexpected heap allocation in caller IR:\n{caller_ir}"

            ctrl_ir = extract_llvm_define(ir_text, "agni_fn_main$alloc_control")
            assert ALLOC_CALL_RE.search(ctrl_ir), f"positive allocator control failed to detect allocation:\n{ctrl_ir}"
            print("ok   3. params pack zero heap allocation verified in exact LLVM IR define + positive control")

            # 4. Formatter preserves `params` declaration and calls idempotently.
            fmt_src = work / "params_fmt.agni"
            fmt_src.write_text(
                "module main;\n\n"
                "fn sum(params xs: Slice<i32>): i32 {\n"
                "    return 0;\n"
                "}\n\n"
                "fn main(): i32 {\n"
                "    return sum(1, 2, 3);\n"
                "}\n",
                encoding="utf-8",
            )
            r_fmt = run_tool(agni, ["fmt", "--check", str(fmt_src)])
            assert r_fmt.returncode == 0, f"fmt --check failed:\n{r_fmt.stdout}\n{r_fmt.stderr}"
            print("ok   4. formatter preserves `params` declaration and calls idempotently")

            # 5. LSP signatureHelp on `params` calls.
            test_lsp_signature_help(agni, work)
            print("ok   5. LSP signatureHelp shows `params` parameter signature")

            # 6. Incremental signature change rebuild.
            test_incremental_signature_change(agni, work)
            print("ok   6. incremental rebuild across `params` signature change verified")
        finally:
            shutil.rmtree(work, ignore_errors=True)

    class _WrappedScriptTests(unittest.TestCase):
        def test_params_regression(self) -> None:
            rc = main([str(get_compiler()), str(get_work_dir() / 'params_regression')])
            if isinstance(rc, int):
                self.assertEqual(rc, 0)

    return [("ParamsRegressionTests", _WrappedScriptTests)]


def _section_deferred_static_assert() -> list[tuple[str, type[unittest.TestCase]]]:
    """P1 regression tests for deferred generic static_assert over const fn and std::meta queries."""


    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest

    sys.path.insert(0, str(_AGNI_TESTS_DIR))
    from agni_tool import unittest_agni

    HERE = _AGNI_TESTS_DIR
    REPO = HERE.parent
    EXE = ".exe" if os.name == "nt" else ""


    AGNI = get_compiler()

    HELPER_CX = r'''module helper;

import std::meta;
import std::string::StringView;

@meta::annotation("field") pub ref struct Rename: Copy { pub name: StringView; }
@meta::annotation("field") pub struct Skip: Copy {}
@meta::annotation("struct") pub struct Tag: Copy {}

pub struct Support: Copy {
    pub rename: bool;
    pub skip: bool;
}

pub const fn unsupported<T: meta::Record>(s: Support): bool {
    const for (f in meta::fields<T>()) {
        if (!s.rename && f.has<Rename>()) { return true; }
        if (!s.skip && f.has<Skip>()) { return true; }
    }
    return false;
}

pub const ONLY_RENAME: Support = Support { rename: true, skip: false };

pub interface Codec {
    fn codec_ok(): i32 {
        static_assert(!unsupported<Self>(ONLY_RENAME), "codec does not support @Skip");
        return 11;
    }
}
'''


    def base_env() -> dict[str, str]:
        env = os.environ.copy()
        env.setdefault("AGNI_STDLIB_DIR", str(REPO / "stdlib"))
        if "AGNI_INTERNAL_VENDOR_ROOT" not in env:
            for cand in (
                REPO / "build-release" / "vendor-stage",
                REPO.parent / "cairn" / "build-release" / "vendor-stage",
            ):
                if cand.is_dir():
                    env["AGNI_INTERNAL_VENDOR_ROOT"] = str(cand)
                    break
        env["AGNI_STD_CACHE"] = "off"
        env["AGNI_DAEMON"] = "off"
        env["AGNI_COLOR"] = "never"
        return env


    def run_agni(args: list[str], cwd: Path) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [str(AGNI), *args],
            cwd=cwd,
            env=base_env(),
            capture_output=True,
            text=True,
            timeout=120,
        )


    def parse_json_envelope(proc: subprocess.CompletedProcess[str]) -> dict:
        try:
            return json.loads(proc.stdout)
        except json.JSONDecodeError as exc:
            raise AssertionError(
                f"expected JSON output, got rc={proc.returncode}\nstdout:\n{proc.stdout}\nstderr:\n{proc.stderr}"
            ) from exc


    class DeferredStaticAssertTests(unittest.TestCase):
        def _run_module_case(self, files: dict[str, str], check_only: bool = True) -> dict:
            with tempfile.TemporaryDirectory() as td:
                root = Path(td)
                for name, content in files.items():
                    p = root / name
                    p.parent.mkdir(parents=True, exist_ok=True)
                    p.write_text(content, encoding="utf-8")
                main_cx = root / "main.agni"
                cache_dir = root / "cache"
                if check_only:
                    res = run_agni(["check", str(main_cx), "--cache-root", str(cache_dir), "--format", "json"], root)
                    return parse_json_envelope(res)

                exe = root / f"app{EXE}"
                res = run_agni(
                    ["build", str(main_cx), "-o", str(exe), "--cache-root", str(cache_dir), "--format", "json"],
                    root,
                )
                env = base_env()
                data = parse_json_envelope(res)
                self.assertEqual(res.returncode, 0, data)
                self.assertEqual(data.get("status"), "success", data)
                run = subprocess.run([str(exe)], cwd=root, env=env, capture_output=True, text=True, timeout=30)
                self.assertEqual(run.returncode, 42, (run.returncode, run.stdout, run.stderr))
                return data

        def test_passing_const_fn_meta_and_generic_impl_build_and_run(self) -> None:
            main_cx = r'''module main;

import std::meta;
import helper;

@helper::Tag
struct Good: helper::Codec {
    @helper::Rename { name: "id" }
    pub value: i32;
}

struct Wrap<T: meta::Record> {
    pub inner: T;
}

fn Wrap.verify(): i32 {
    static_assert(!helper::unsupported<T>(helper::ONLY_RENAME), "wrap rejects @Skip");
    static_assert(meta::of<T>().has<helper::Tag>(), "wrap requires @Tag");
    return 31;
}

fn verify_generic<U: Copy + meta::Record>(x: &U): i32 {
    static_assert(!helper::unsupported<U>(helper::ONLY_RENAME), "fn rejects @Skip");
    static_assert(meta::of<U>().has<helper::Tag>(), "fn requires @Tag");
    let w = Wrap<U> { inner: *x };
    return w.verify();
}

fn main(): i32 {
    let g = Good { value: 1 };
    let a = g.codec_ok();
    let b = verify_generic<Good>(&g);
    return a + b;
}
'''
            self._run_module_case({"helper.agni": HELPER_CX, "main.agni": main_cx}, check_only=False)

        def test_failing_generic_fn_reports_e0835(self) -> None:
            main_cx = r'''module main;

import std::meta;
import helper;

struct HasSkip {
    @helper::Skip
    pub secret: i32;
}

fn verify_generic<U: meta::Record>() {
    static_assert(!helper::unsupported<U>(helper::ONLY_RENAME), "fn rejects @Skip");
}

fn main() {
    verify_generic<HasSkip>();
}
'''
            data = self._run_module_case({"helper.agni": HELPER_CX, "main.agni": main_cx}, check_only=True)
            diags = data.get("diagnostics", [])
            self.assertTrue(any(d["code"] == "E0835" and "fn rejects @Skip" in d["message"] for d in diags), data)

        def test_failing_default_interface_and_generic_method_report_e0835(self) -> None:
            default_fail_cx = r'''module main;

import helper;

struct BadCodec: helper::Codec {
    @helper::Skip
    pub x: i32;
}

fn main(): i32 {
    let b = BadCodec { x: 1 };
    return b.codec_ok();
}
'''
            data = self._run_module_case({"helper.agni": HELPER_CX, "main.agni": default_fail_cx}, check_only=True)
            diags = data.get("diagnostics", [])
            self.assertTrue(
                any(d["code"] == "E0835" and "codec does not support @Skip" in d["message"] for d in diags),
                data,
            )

            generic_impl_fail_cx = r'''module main;

import std::meta;
import helper;

struct BadInner {
    @helper::Skip
    pub x: i32;
}

struct Wrap<T: meta::Record> {
    pub inner: T;
}

fn Wrap.verify(): i32 {
    static_assert(!helper::unsupported<T>(helper::ONLY_RENAME), "wrap rejects @Skip");
    return 1;
}

fn forward_wrap<U: meta::Record>(w: &Wrap<U>): i32 {
    return w.verify();
}

fn main(): i32 {
    let w = Wrap<BadInner> { inner: BadInner { x: 5 } };
    return forward_wrap<BadInner>(&w);
}
'''
            data2 = self._run_module_case({"helper.agni": HELPER_CX, "main.agni": generic_impl_fail_cx}, check_only=True)
            diags2 = data2.get("diagnostics", [])
            self.assertTrue(
                any(d["code"] == "E0835" and "wrap rejects @Skip" in d["message"] for d in diags2),
                data2,
            )

        def test_generic_conformance_instantiation_checks_deferred_assert(self) -> None:
            # Generic conformance `Wrap<T> impl helper::Codec`: checker skips the open target
            # during conformance check; Instantiator::check_deferred_assert checks the concrete
            # Wrap<BadWrap> instance during build.
            conformance_fail_cx = r'''module main;

import helper;

struct Wrap<T>: helper::Codec {
    @helper::Skip
    pub inner: T;
}

fn run_codec<C: helper::Codec>(c: &C): i32 {
    return c.codec_ok();
}

fn main(): i32 {
    let w = Wrap<i32> { inner: 1 };
    return run_codec<Wrap<i32>>(&w);
}
'''
            with tempfile.TemporaryDirectory() as td:
                root = Path(td)
                (root / "helper.agni").write_text(HELPER_CX, encoding="utf-8")
                main_cx = root / "main.agni"
                main_cx.write_text(conformance_fail_cx, encoding="utf-8")
                exe = root / f"app{EXE}"
                res = run_agni(
                    ["build", str(main_cx), "-o", str(exe), "--cache-root", str(root / "cache"), "--format", "json"],
                    root,
                )
                data = parse_json_envelope(res)
                self.assertNotEqual(res.returncode, 0, data)
                diags = data.get("diagnostics", [])
                self.assertTrue(
                    any(d["code"] == "E0835" and "codec does not support @Skip" in d["message"] for d in diags),
                    data,
                )

        def test_failing_meta_of_has_reports_e0835(self) -> None:
            main_cx = r'''module main;

import std::meta;
import helper;

struct Plain {
    pub x: i32;
}

fn need_tag<T>() {
    static_assert(meta::of<T>().has<helper::Tag>(), "missing @Tag");
}

fn main() {
    need_tag<Plain>();
}
'''
            data = self._run_module_case({"helper.agni": HELPER_CX, "main.agni": main_cx}, check_only=True)
            diags = data.get("diagnostics", [])
            self.assertTrue(any(d["code"] == "E0835" and "missing @Tag" in d["message"] for d in diags), data)

        def test_bare_generic_layout_query_pin_kept_e0835(self) -> None:
            main_cx = r'''module main;

import std::memory;

fn f<T>() {
    static_assert(memory::size_of<T>() == 1, "generic");
}

fn main() {}
'''
            data = self._run_module_case({"main.agni": main_cx}, check_only=True)
            diags = data.get("diagnostics", [])
            self.assertTrue(
                any(d["code"] == "E0835" and "not a constant" in d["message"] for d in diags),
                data,
            )

    return [("DeferredStaticAssertTests", DeferredStaticAssertTests)]


def _section_compiler_bug_regressions() -> list[tuple[str, type[unittest.TestCase]]]:
    """Regression tests for Fable Compiler Batch 2 bugs and String interpolation extensions."""

    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest


    class CompilerBatch2Tests(unittest.TestCase):
        def setUp(self):
            work = tempfile.TemporaryDirectory(prefix="batch2-")
            self.addCleanup(work.cleanup)
            self.root = Path(work.name)
            self.env = dict(
                os.environ,
                AGNI_DAEMON="off",
                AGNI_STD_CACHE=str(self.root / "std-cache"),
                AGNI_INTERNAL_SINK_CHECK="",
                AGNI_INTERNAL_BORROW_SMALL="",
            )
            self.env.pop("CRUX_DAEMON", None)

        def invoke(self, *args, env_extra=None):
            env = dict(self.env, **(env_extra or {}))
            return subprocess.run(
                [str(COMPILER), *args],
                cwd=self.root,
                env=env,
                capture_output=True,
                text=True,
                timeout=120,
            )

        def check_ok(self, source):
            path = self.root / "main.agni"
            path.write_text(source, encoding="utf-8")
            res = self.invoke("check", str(path), "--cache-root", str(self.root / "cache"))
            self.assertEqual(res.returncode, 0, (source, res.stdout, res.stderr))

        def check_err(self, source, code):
            path = self.root / "bad.agni"
            path.write_text(source, encoding="utf-8")
            res = self.invoke("check", str(path), "--cache-root", str(self.root / "cache"))
            self.assertNotEqual(res.returncode, 0, (source, res.stdout, res.stderr))
            self.assertIn(code, res.stdout + res.stderr, (res.stdout, res.stderr))

        def build_and_run(self, source, expected_exit=0, expected_stdout=None):
            src = self.root / "main.agni"
            exe = self.root / ("main.exe" if os.name == "nt" else "main")
            src.write_text(source, encoding="utf-8")
            res = self.invoke("build", str(src), "-o", str(exe), "--cache-root", str(self.root / "cache"))
            self.assertEqual(res.returncode, 0, (res.stdout, res.stderr))
            run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
            self.assertEqual(run.returncode, expected_exit, (run.stdout, run.stderr))
            if expected_stdout is not None:
                self.assertEqual(run.stdout, expected_stdout, (run.stdout, run.stderr))

        def test_string_write_and_format_interpolation(self):
            self.build_and_run(
                """module main;
import std::fmt;
import std::string::String;
import std::string::StringView;

struct Holder {
    pub buf: String;
}

struct Tag: fmt::Describe {
    pub flag: bool;
}
fn Tag.description(): StringView {
    return if (self.flag) { "ok" } else { "no" };
}

fn generic_format<T: fmt::Describe>(label: StringView, value: T): String {
    return String::format($"{label}={value}");
}

fn take_string(s: String): bool {
    return s == "arg:42";
}

fn take_two_strings(a: String, b: String): bool {
    return a == "first=12" && b == "second=abc";
}

fn main(): i32 {
    let assert = 1;
    var s = String::new();
    let count: i32 = 12;
    let tag: StringView = "abc";
    s.write($"n={count},tag={tag},");
    s.write("raw;");

    var holder = Holder { buf: String::new() };
    holder.buf.write($"hex={0x2a:x}");
    let sv: StringView = "|tail";
    holder.buf.write(sv);

    let f1 = String::format($"a={count},b={tag}");
    let t = Tag { flag: true };
    let f2 = generic_format("k", t);
    let f3 = String::format("literal");
    let f4 = String::format(tag);

    if (assert != 1) { return 99; }
    if (s != "n=12,tag=abc,raw;") { return 1; }
    if (holder.buf != "hex=2a|tail") { return 2; }
    if (f1 != "a=12,b=abc") { return 3; }
    if (f2 != "k=ok") { return 4; }
    if (f3 != "literal") { return 5; }
    if (f4 != "abc") { return 6; }
    if (!take_string(String::format($"arg:{count + 30}"))) { return 7; }
    if (!take_two_strings(String::format($"first={count}"), String::format($"second={tag}"))) { return 8; }
    return 0;
}
"""
            )
            self.check_err(
                """module main;
import std::string::String;
fn main(): i32 {
    let bad = String::format<i32>($"x={1}");
    discard bad;
    return 0;
}
""",
                "E0",
            )
            self.check_err(
                """module main;
import std::string::String;
fn main(): i32 {
    var s = String::new();
    s.write<i32>($"x={1}");
    return 0;
}
""",
                "E0",
            )

        def test_string_format_early_exit_drops_outer_temp_once(self):
            self.build_and_run(
                """module main;
import std::string::String;

struct DropWatch {
    pub count: i32*;
}

drop fn DropWatch(self: &mut DropWatch) {
    unsafe {
        self.count.write(self.count.read() + 1);
    }
}

fn fallible_hole(ok_flag: bool): i32 fails i32 {
    if (ok_flag) { return ok(7); }
    return err(99);
}

fn consume_pair(w: DropWatch, s: String): i32 {
    if (s != "v=7") { return -1; }
    discard move w;
    return 1;
}

fn run_early_exit(flag: bool, drops: i32*): i32 fails i32 {
    return ok(consume_pair(
        DropWatch { count: drops },
        String::format($"v={try fallible_hole(flag)}")
    ));
}

fn main(): i32 {
    var drops: i32 = 0;
    let ptr = &raw mut drops;
    match run_early_exit(false, ptr) {
        ok(_) => { return 1; },
        err(code) => {
            if (code != 99 || drops != 1) { return 2; }
        },
    }
    match run_early_exit(true, ptr) {
        ok(v) => {
            if (v != 1 || drops != 2) { return 3; }
        },
        err(_) => { return 4; },
    }
    return 0;
}
"""
            )

        def test_associated_type_copy_bound_in_struct(self):
            self.build_and_run(
                """module main;

pub interface Backend {
    type CommandList: Copy + Transfer;
    fn Self::make_cmd(id: u32): Self::CommandList;
    fn Self::cmd_id(cmd: Self::CommandList): u32;
}

pub struct DummyCmd: Copy {
    pub raw: u32;
}

pub struct DummyBackend: Backend, Copy {}
type DummyBackend::CommandList = DummyCmd;
pub fn DummyBackend::make_cmd(id: u32): DummyCmd { return DummyCmd { raw: id }; }
pub fn DummyBackend::cmd_id(cmd: DummyCmd): u32 { return cmd.raw; }

pub struct GraphCmdHandle<B: Backend>: Copy {
    pub cmd: B::CommandList;
}

pub struct HandleWrapper<B: Backend>: Copy {
    pub inner: GraphCmdHandle<B>;
    pub tag: u32;
}

fn dup_handle<B: Backend>(h: GraphCmdHandle<B>): (u32, u32) {
    let copy_h = h;
    return (B::cmd_id(h.cmd), B::cmd_id(copy_h.cmd));
}

fn main(): i32 {
    let h = GraphCmdHandle<DummyBackend> { cmd: DummyBackend::make_cmd(7) };
    let w = HandleWrapper<DummyBackend> { inner: h, tag: 9 };
    let (a, b) = dup_handle<DummyBackend>(w.inner);
    if (a != 7 || b != 7 || w.tag != 9) { return 1; }
    return 0;
}
"""
            )
            self.check_err(
                """module main;
pub interface Backend {
    type NonCopy;
}
pub struct BadHandle<B: Backend>: Copy {
    pub item: B::NonCopy;
}
fn main(): i32 { return 0; }
""",
                "E0102",
            )

        def test_nested_generic_field_receiver_call(self):
            self.build_and_run(
                """module main;

pub interface Backend {
    type Device;
    fn Self::create_device(): Self::Device;
    fn Self::score(dev: &Self::Device, v: u32): u32;
}

pub struct CpuDev { pub scale: u32; }
pub struct CpuBackend: Backend {}
type CpuBackend::Device = CpuDev;
pub fn CpuBackend::create_device(): CpuDev { return CpuDev { scale: 3 }; }
pub fn CpuBackend::score(dev: &CpuDev, v: u32): u32 { return dev.scale * v; }

pub struct Renderer<B: Backend> {
    pub dev: B::Device;
    pub passes: u32;
}

pub mut fn Renderer.render_into_ex(w: u32, h: u32, flag: bool): u32 {
    if (flag) {
        self.passes += 1;
    }
    return B::score(&self.dev, w + h) + self.passes;
}

pub struct EmbeddedHost<B: Backend> {
    pub id: u32;
    pub renderer: Renderer<B>;
    pub phys_width: u32;
    pub phys_height: u32;
}

fn step_host<B: Backend>(eh: &mut EmbeddedHost<B>, flag: bool): u32 {
    return eh.renderer.render_into_ex(eh.phys_width, eh.phys_height, flag);
}

fn main(): i32 {
    var host = EmbeddedHost<CpuBackend> {
        id: 1,
        renderer: Renderer<CpuBackend> { dev: CpuBackend::create_device(), passes: 0 },
        phys_width: 4,
        phys_height: 5,
    };
    let res = step_host(&mut host, true);
    if (res != 28) { return 1; }
    return 0;
}
"""
            )

        def test_arena_create_closure_and_arenalist_fn_in_generic_fn(self):
            self.build_and_run(
                """module main;
import std::memory::AllocRef;
import std::memory::arena::Arena;
import std::memory::arena::ArenaList;

pub interface Backend {
    fn Self::bias(): i32;
}

pub struct AddBackend: Backend {}
pub fn AddBackend::bias(): i32 { return 10; }

fn run_with_arena<B: Backend>(seed: i32): i32 {
    let arena = Arena::new(AllocRef::heap());
    var list: ArenaList<&Fn(i32): i32> = ArenaList::new(&arena);
    let cb = arena.create(fn(x: i32): i32 { return x + seed + B::bias(); });
    let direct = cb(20);
    let cb2 = arena.create(fn(x: i32): i32 { return x + seed + B::bias(); });
    list.push(move cb2);
    if let found = list.get(0) {
        return direct + (*found)(20);
    }
    return -1;
}

fn main(): i32 {
    let out = run_with_arena<AddBackend>(12);
    if (out != 84) { return 1; }
    return 0;
}
"""
            )

        def test_multi_format_imports_no_e0413_flake(self):
            source = """module main;
import std::csv;
import std::json::typed as json;
import std::xml;
import std::toml::typed as toml;

fn main(): i32 {
    return 0;
}
"""
            for _ in range(4):
                self.check_ok(source)

    return [("CompilerBatch2Tests", CompilerBatch2Tests)]


def _section_defaults_contextual() -> list[tuple[str, type[unittest.TestCase]]]:
    """Kiln compiler regression tests: Item 5 (struct const defaults) & Item 6 (&.name() contextual calls)."""
    import os
    import shutil
    import subprocess
    import sys
    import tempfile
    import unittest
    from pathlib import Path

    AGNI_EXE = get_compiler()
    WORK_ROOT = get_work_dir()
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


    class KilnDefaultsAndContextualTests(unittest.TestCase):
        def setUp(self):
            self.tmp = Path(tempfile.mkdtemp(prefix="agni-kiln-56-", dir=str(WORK_ROOT)))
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

        def check_fail(self, src, extra=(), code=None, contains=None):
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
            return proc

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

        # ------------------------------------------------------------------
        # Item 5: struct / composite constant as parameter default
        # ------------------------------------------------------------------
        def test_item5_exact_repro(self):
            src = self.write_file(
                "fr5_exact.agni",
                """module main;

struct Options {
    scale: i32 = 1;
}

const DEFAULTS: Options = {};

fn area(size: i32, options: Options = DEFAULTS): i32 {
    return size * options.scale;
}

fn main(): i32 {
    return area(3) - 3;
}
""",
            )
            self.build_and_run(src, expected_rc=0)

        def test_item5_explicit_nested_optional_assoc_and_override(self):
            src = self.write_file(
                "fr5_rich.agni",
                """module main;

struct Inner {
    bias: i32 = 7;
}

struct Options {
    scale: i32 = 2;
    inner: Inner = {};
}

const EXPLICIT: Options = Options { scale: 4, inner: Inner { bias: 5 } };
const CHAINED: Options = EXPLICIT;
const DEFAULT_NESTED: Options = {};

fn score_explicit(size: i32, options: Options = EXPLICIT): i32 {
    return size * options.scale + options.inner.bias;
}

fn score_chained(size: i32, options: Options = CHAINED): i32 {
    return size * options.scale + options.inner.bias;
}

fn score_nested(size: i32, options: Options = DEFAULT_NESTED): i32 {
    return size * options.scale + options.inner.bias;
}

fn score_opt(size: i32, options: Options? = EXPLICIT): i32 {
    if let o = options {
        return size * o.scale + o.inner.bias;
    }
    return 0;
}

fn score_shadow(size: i32, options: Options = EXPLICIT): i32 {
    return size * options.scale + options.inner.bias;
}

fn main(): i32 {
    let EXPLICIT = 999;
    if (EXPLICIT != 999) { return 1; }
    if (score_explicit(3) != 17) { return 2; }
    if (score_chained(3) != 17) { return 3; }
    if (score_nested(3) != 13) { return 4; }
    if (score_opt(3) != 17) { return 5; }
    if (score_opt(3, null) != 0) { return 6; }
    if (score_shadow(3) != 17) { return 9; }
    if (score_explicit(3, Options { scale: 10, inner: Inner { bias: 1 } }) != 31) { return 10; }
    return 0;
}
""",
            )
            self.build_and_run(src, expected_rc=0)

        def test_item5_cross_module_pub_const_default(self):
            self.write_file(
                "cfg.agni",
                """module cfg;

pub struct Options {
    pub scale: i32 = 3;
}

pub const DEFAULTS: Options = {};
""",
            )
            src = self.write_file(
                "fr5_cross_mod.agni",
                """module main;

import cfg;

fn area(size: i32, options: cfg::Options = cfg::DEFAULTS): i32 {
    return size * options.scale;
}

fn main(): i32 {
    if (area(4) != 12) { return 1; }
    if (area(4, cfg::Options { scale: 5 }) != 20) { return 2; }
    return 0;
}
""",
            )
            self.build_and_run(src, extra=("--module-root", self.tmp), expected_rc=0)

        def test_item5_reject_wrong_type_call_and_param_ref(self):
            wrong_src = self.write_file(
                "fr5_wrong_type.agni",
                """module main;

struct Options {
    scale: i32 = 1;
}

struct Other {
    scale: i32 = 2;
}

const OTHER_DEFAULT: Other = {};

fn area(size: i32, options: Options = OTHER_DEFAULT): i32 {
    return size * options.scale;
}

fn main(): i32 {
    return area(3);
}
""",
            )
            self.check_fail(wrong_src, code="E0102")

            call_src = self.write_file(
                "fr5_non_const_call.agni",
                """module main;

struct Options {
    scale: i32 = 1;
}

fn make_opts(): Options {
    return {};
}

fn area(size: i32, options: Options = make_opts()): i32 {
    return size * options.scale;
}

fn main(): i32 {
    return area(3);
}
""",
            )
            self.check_fail(call_src, code="E0003")

            param_src = self.write_file(
                "fr5_param_ref.agni",
                """module main;

struct Options {
    scale: i32 = 1;
}

fn area(a: Options, b: Options = a): i32 {
    return a.scale + b.scale;
}

fn main(): i32 {
    return area(Options { scale: 2 });
}
""",
            )
            self.check_fail(param_src, code="E0102")

        # ------------------------------------------------------------------
        # Item 6: &.name() borrowed contextual call
        # ------------------------------------------------------------------
        def test_item6_exact_repro(self):
            src = self.write_file(
                "fr6_exact.agni",
                """module main;

struct Options {
    scale: i32;
}

fn Options::doubled(): Options {
    return { scale: 2 };
}

fn area(size: i32, options: &Options): i32 {
    return size * options.scale;
}

fn main(): i32 {
    let named: Options = .doubled();
    let first = area(3, &named);
    let second = area(3, &.doubled());
    return first - second;
}
""",
            )
            self.build_and_run(src, expected_rc=0)

        def test_item6_generic_owner_let_opt_and_peer_inference(self):
            src = self.write_file(
                "fr6_rich.agni",
                """module main;

struct Options {
    scale: i32;
}

fn Options::doubled(): Options {
    return { scale: 2 };
}

struct Box<T> {
    value: T;
}

fn Box::create(value: T): Box<T> {
    return { value: move value };
}

fn read_box(b: &Box<i32>): i32 {
    return b.value;
}

fn same<T>(a: &T, b: &T): i32 {
    discard a;
    discard b;
    return 1;
}

fn take_opt_ref(o: (&Options)?): i32 {
    if let r = o {
        return r.scale;
    }
    return 0;
}

fn read_opt(r: &Options): i32 {
    return r.scale;
}

fn main(): i32 {
    if (read_opt(&.doubled()) != 2) { return 1; }
    if (read_box(&.create(42)) != 42) { return 2; }
    let named: Options = .doubled();
    if (same(&named, &.doubled()) != 1) { return 3; }
    if (same(&.doubled(), &named) != 1) { return 4; }
    if (take_opt_ref(&.doubled()) != 2) { return 5; }
    return 0;
}
""",
            )
            self.build_and_run(src, expected_rc=0)

        def test_item6_reject_untyped_and_mut_borrow(self):
            untyped_src = self.write_file(
                "fr6_untyped.agni",
                """module main;

struct Options {
    scale: i32;
}

fn Options::doubled(): Options {
    return { scale: 2 };
}

fn main(): i32 {
    let r = &.doubled();
    return r.scale;
}
""",
            )
            self.check_fail(untyped_src, code="E0102", contains="cannot resolve contextual call")

            mut_src = self.write_file(
                "fr6_mut_borrow.agni",
                """module main;

struct Options {
    scale: i32;
}

fn Options::doubled(): Options {
    return { scale: 2 };
}

fn main(): i32 {
    let r: &mut Options = &mut .doubled();
    return r.scale;
}
""",
            )
            self.check_fail(mut_src, code="E0102")

    return [("KilnDefaultsAndContextualTests", KilnDefaultsAndContextualTests)]


def _section_lang_ergonomics() -> list[tuple[str, type[unittest.TestCase]]]:
    """Regression tests for Fable Language Ergonomics Compiler Batch 1 (P0-4, P1-1, P1-2, P1-7, P2-10).

Usage:
  python -I tests/test_fable_lang_ergonomics_1.py [<agni>] [-v]
"""


    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest

    sys.path.insert(0, str(_AGNI_TESTS_DIR))
    from agni_tool import unittest_agni

    HERE = _AGNI_TESTS_DIR
    REPO = HERE.parent
    EXE = ".exe" if os.name == "nt" else ""


    AGNI = get_compiler()


    def base_env() -> dict[str, str]:
        env = os.environ.copy()
        env.setdefault("AGNI_STDLIB_DIR", str(REPO / "stdlib"))
        if "AGNI_INTERNAL_VENDOR_ROOT" not in env:
            for cand in (
                REPO / "build-release" / "vendor-stage",
                REPO.parent / "cairn" / "build-release" / "vendor-stage",
            ):
                if cand.is_dir():
                    env["AGNI_INTERNAL_VENDOR_ROOT"] = str(cand)
                    break
        return env


    def run_agni(args: list[str], cwd: Path) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [str(AGNI), *args],
            cwd=cwd,
            env=base_env(),
            capture_output=True,
            text=True,
            timeout=120,
        )


    class FableLangErgonomicsBatch1Tests(unittest.TestCase):
        def setUp(self) -> None:
            self.tmp = Path(tempfile.mkdtemp(prefix="fable_erg1_"))

        def tearDown(self) -> None:
            import shutil

            shutil.rmtree(self.tmp, ignore_errors=True)

        def _compile_and_run(self, name: str, src_text: str, expect_exit: int = 0) -> None:
            src = self.tmp / f"{name}.agni"
            src.write_text(src_text, encoding="utf-8")
            for opt_flags, tag in (([], "dbg"), (["--release"], "rel")):
                out = self.tmp / f"{name}_{tag}{EXE}"
                res = run_agni(["build", *opt_flags, str(src), "-o", str(out)], self.tmp)
                self.assertEqual(res.returncode, 0, f"{name} ({tag}) failed:\n{res.stdout}\n{res.stderr}")
                run_r = subprocess.run([str(out)], capture_output=True, text=True, timeout=30)
                self.assertEqual(
                    run_r.returncode,
                    expect_exit,
                    f"{name} ({tag}) exit mismatch: got {run_r.returncode}, stderr={run_r.stderr}",
                )

        def _expect_check_error(
            self,
            name: str,
            src_text: str,
            code: str | None = None,
            extra_args: list[str] | None = None,
        ) -> list[dict]:
            src = self.tmp / f"{name}.agni"
            src.write_text(src_text, encoding="utf-8")
            res = run_agni(["check", *(extra_args or []), "--format", "json", str(src)], self.tmp)
            self.assertNotEqual(res.returncode, 0, f"{name} unexpectedly succeeded:\n{res.stdout}\n{res.stderr}")
            diags = json.loads(res.stdout)["diagnostics"]
            self.assertTrue(diags, f"{name} produced no diagnostics")
            if code is not None:
                self.assertTrue(
                    any(d["code"] == code for d in diags),
                    f"{name} missing {code} in {diags}",
                )
            return diags

        def _expect_build_error(self, name: str, src_text: str, code: str | None = None) -> None:
            src = self.tmp / f"{name}.agni"
            src.write_text(src_text, encoding="utf-8")
            out = self.tmp / f"{name}{EXE}"
            res = run_agni(["build", "--format", "json", str(src), "-o", str(out)], self.tmp)
            self.assertNotEqual(res.returncode, 0, f"{name} build unexpectedly succeeded:\n{res.stdout}\n{res.stderr}")
            combined = res.stdout + "\n" + res.stderr
            if code is not None:
                self.assertIn(code, combined, f"{name} missing {code} in {combined}")

        def test_p0_4_meta_field_has_default_and_default(self) -> None:
            src = r'''module main;

import std::meta;

pub interface ToU32 {
    fn to_u32(): u32;
}

u8 impl ToU32;
pub fn u8.to_u32(): u32 { return *self as u32; }
u16 impl ToU32;
pub fn u16.to_u32(): u32 { return *self as u32; }
u32 impl ToU32;
pub fn u32.to_u32(): u32 { return *self; }
i32 impl ToU32;
pub fn i32.to_u32(): u32 { return *self as u32; }
bool impl ToU32;
pub fn bool.to_u32(): u32 { return if *self { 1 } else { 0 }; }

pub struct ServerCfg: Copy {
    pub retries: u8 = 3;
    pub port: u16 = 8080;
    pub tls: bool;
}

pub struct MetricsCfg: Copy {
    pub count: u32 = 7;
    pub limit: i32;
}

pub enum Tag {
    Empty,
    Num { val: i32 },
}

const fn count_defaults<T: meta::Record>(): usize {
    var total: usize = 0;
    const for (f in meta::fields<T>()) {
        if (f.has_default()) {
            total += 1;
        }
    }
    return total;
}

const fn default_u16_size(): usize {
    var total: usize = 0;
    const for <F: ToU32> (f in meta::fields<ServerCfg>()) {
        if (f.has_default() && f.is<u16>()) {
            let _v: F = f.default();
            total += size_of<F>();
        }
    }
    return total;
}

fn check_variant_has_no_defaults(): usize {
    var hits: usize = 0;
    const for (v in meta::variants<Tag>()) {
        const for (f in v.fields()) {
            if (f.has_default()) {
                hits += 1;
            }
        }
    }
    return hits;
}

fn main(): i32 {
    static_assert(count_defaults<ServerCfg>() == 2, "expected 2 defaults on ServerCfg");
    static_assert(default_u16_size() == 2, "expected u16 default size 2 in const fn");
    static_assert(count_defaults<MetricsCfg>() == 1, "expected 1 default on MetricsCfg");

    var cfg_sum: u32 = 0;
    const for <F: ToU32> (f in meta::fields<ServerCfg>()) {
        if (f.has_default()) {
            let v: F = f.default();
            cfg_sum += v.to_u32();
        }
    }
    var g_count: u32 = 0;
    const for <F: ToU32> (f in meta::fields<MetricsCfg>()) {
        if (f.has_default()) {
            let v: F = f.default();
            g_count += v.to_u32();
        }
    }
    if (cfg_sum != 8083 || g_count != 7) {
        return 1;
    }
    if (check_variant_has_no_defaults() != 0) {
        return 2;
    }
    return 0;
}
'''
            self._compile_and_run("p0_4_ok", src, expect_exit=0)

            bad_no_default = r'''module main;
import std::meta;
struct S { pub a: i32 = 1; pub b: i32; }
fn main(): i32 {
    const for (f in meta::fields<S>()) {
        let _x = f.default();
    }
    return 0;
}
'''
            self._expect_build_error("p0_4_bad_build", bad_no_default, code="E0102")

            bad_no_default_const = r'''module main;
import std::meta;
struct S { pub a: i32 = 1; pub b: i32; }
const fn check_s(): i32 {
    const for (f in meta::fields<S>()) {
        let _x = f.default();
    }
    return 0;
}
fn main(): i32 {
    static_assert(check_s() == 0, "should fail");
    return 0;
}
'''
            self._expect_check_error("p0_4_bad_const", bad_no_default_const, code="E0835")

        def test_p1_1_indexing_widening_and_range_contextual_typing(self) -> None:
            src = r'''module main;

import std::ops::Index;

struct Table: Index {
    data: i32[8];
}
type Table::Output = i32;
fn Table.index(idx: usize): &i32 from self {
    return &self.data[idx];
}

fn fn_i32(x: i32): usize {
    return x as usize;
}

fn sum_slice(s: Slice<i32>, a: u8, b: u16): i32 {
    let part = &s[a..b];
    return part[0] + s[b];
}

fn main(): i32 {
    var raw: i32[8] = [0; 8];
    for (i in 0..8) {
        raw[i] = (i * 2) as i32;
    }
    for (i in 0..=7) {
        raw[i] = raw[i] + 1;
    }
    var fn_idx_sum: i32 = 0;
    for (i in 0..4) {
        fn_idx_sum += raw[fn_i32(i)];
    }

    let i8u: u8 = 1;
    let i16u: u16 = 3;
    let i32u: u32 = 7;
    let tbl = Table { data: raw };

    let total = raw[i8u] + raw[i16u] + tbl[i32u] + sum_slice(&raw[..], i8u, i16u);
    // raw = [1, 3, 5, 7, 9, 11, 13, 15]
    // raw[1]=3, raw[3]=7, tbl[7]=15, part[0]=raw[1]=3, s[3]=7 => 35
    if (total != 35 || fn_idx_sum != 16) {
        return 1;
    }
    return 0;
}
'''
            self._compile_and_run("p1_1_ok", src, expect_exit=0)

            bad_signed = r'''module main;
fn main(): i32 {
    let a: i32[4] = [1, 2, 3, 4];
    let idx: i32 = 1;
    return a[idx];
}
'''
            self._expect_check_error("p1_1_signed_idx", bad_signed, code="E0102")

            bad_u64_idx = r'''module main;
fn main(): i32 {
    let a: i32[4] = [1, 2, 3, 4];
    let x: u64 = 1;
    return a[x];
}
'''
            self._expect_check_error("p1_1_u64_idx_no_widen", bad_u64_idx, code="E0102")

            bad_oob = r'''module main;
const IDX: u32 = 9;
fn main(): i32 {
    let a: i32[4] = [1, 2, 3, 4];
    return a[IDX];
}
'''
            self._expect_check_error("p1_1_oob", bad_oob, code="E0501")

        def test_range_indexing_loop_local_values(self) -> None:
            self._compile_and_run("range_local", r'''module main;
fn signed(i: i32): i32 { return i; }
fn main(): i32 {
    let items: i32[3] = [11, 13, 17];
    var total: i32 = 0;
    for (i in 0..2) {
        let view = &items[..];
        total += view[0] + signed(i);
    }
    for (i in 0..=1) {
        let view = &items[..];
        total += view[i + 1];
    }
    return total;
}
''', expect_exit=53)
            self._expect_check_error("range_missing", r'''module main;
fn main() {
    for (i in 0..2) {
        discard missing[i];
    }
}
''', code="E0100")

        def test_range_indexing_pattern_bindings(self) -> None:
            self._compile_and_run("range_patterns", r'''module main;
enum Message {
    Pair { values: i32[2] },
    Empty,
}

fn main(): i32 {
    var total: i32 = 0;
    for (i in 0..2) {
        let pair: i32[2]? = [3, 4];
        if let view = pair {
            total += view[i];
        }
    }
    for (i in 0..2) {
        let msg = Message::Pair { values: [5, 6] };
        match msg {
            .Pair { values: view } => { total += view[i]; },
            .Empty => { return 1; },
        }
    }
    return total;
}
''', expect_exit=18)

        def test_p1_2_auto_deref_indexing_call_and_raw_pointers(self) -> None:
            src = r'''module main;

import std::ops::Index;
import std::ops::IndexMut;
import std::ops::Deref;

struct Pairs: Index, IndexMut {
    vals: i32[4];
}
type Pairs::Output = i32;
fn Pairs.index(idx: usize): &i32 from self {
    return &self.vals[idx];
}
mut fn Pairs.index_mut(idx: usize): &mut i32 from self {
    return &mut self.vals[idx];
}

struct DerefBox: Deref {
    inner: Pairs;
}
type DerefBox::Target = Pairs;
fn DerefBox.deref(): &Pairs from self {
    return &self.inner;
}

struct ArrBox: Deref {
    items: i32[2];
}
type ArrBox::Target = i32[2];
fn ArrBox.deref(): &i32[2] from self {
    return &self.items;
}

struct Client {
    pub closed: bool;
    pub count: i32;
}
mut fn Client.bump(delta: i32): i32 {
    self.count += delta;
    return self.count;
}
fn Client.read_count(): i32 {
    return self.count;
}

ref struct RefHolder {
    pub view: &i32;
    pub len: i32;
}
fn RefHolder.read_val(): i32 {
    return *self.view + self.len;
}

fn add2(a: i32, b: i32): i32 {
    return a + b;
}

fn call_ref_iface(f: &Fn(i32, i32): i32, a: i32, b: i32): i32 {
    let rf: & &Fn(i32, i32): i32 = &f;
    return f(a, b) + rf(a, b);
}

fn call_mut_ref_iface(f: &mut FnMut(i32, i32): i32, a: i32, b: i32): i32 {
    return f(a, b);
}

fn main(): i32 {
    // 1. Indexing through &T / &mut T / Deref
    var p = Pairs { vals: [10, 20, 30, 40] };
    let rp: &Pairs = &p;
    if (rp[1] != 20) { return 1; }
    let rmp: &mut Pairs = &mut p;
    rmp[2] = 33;
    if (rmp[2] != 33) { return 2; }
    let bx = DerefBox { inner: p };
    if (bx[2] != 33) { return 3; }
    let ab = ArrBox { items: [7, 8] };
    if (ab[0] + ab[1] != 15) { return 4; }

    // 2. Calling through &Fn / &mut Fn / &fn(...)
    let fn_ptr: fn(i32, i32): i32 = add2;
    let ref_fn: &fn(i32, i32): i32 = &fn_ptr;
    if (ref_fn(3, 4) != 7) { return 5; }
    var mut_fn = add2;
    let mref_fn: &mut fn(i32, i32): i32 = &mut mut_fn;
    if (mref_fn(5, 6) != 11) { return 6; }
    let bias: i32 = 2;
    let c1 = fn(a: i32, b: i32): i32 => a + b + bias;
    if (call_ref_iface(&c1, 1, 2) != 10) { return 7; }
    var acc: i32 = 0;
    var c2 = fn(a: i32, b: i32): i32 { acc += a + b; return acc; };
    if (call_mut_ref_iface(&mut c2, 4, 5) != 9 || acc != 9) { return 8; }

    // 3. Raw pointer auto-deref for fields & methods inside unsafe, pointer methods still safe
    var cl = Client { closed: false, count: 10 };
    let raw: Client* = &raw mut cl;
    if (raw.addr() == 0) { return 9; }
    var got: i32 = 0;
    unsafe {
        raw.closed = true;
        got = raw.bump(5);
        let craw: const Client* = &raw cl;
        if (!craw.closed || craw.read_count() != 15) {
            return 10;
        }
    }
    if (!cl.closed || got != 15) { return 11; }
    let sl: Slice<i32> = &p.vals[..];
    let rsl: &Slice<i32> = &sl;
    if ((*rsl)[1] != 20) { return 12; }
    let base_v: i32 = 77;
    let rh = RefHolder { view: &base_v, len: 5 };
    let prh: const RefHolder* = &raw rh;
    unsafe {
        if (prh.len != 5 || prh.read_val() != 82) { return 13; }
    }
    return 0;
}
'''
            self._compile_and_run("p1_2_ok", src, expect_exit=0)

            bad_field_safe = r'''module main;
struct Cl { pub closed: bool; }
fn main(): i32 {
    var c = Cl { closed: false };
    let p: Cl* = &raw mut c;
    return if p.closed { 1 } else { 0 };
}
'''
            self._expect_check_error("p1_2_field_outside_unsafe", bad_field_safe, code="E0830")

            bad_method_safe = r'''module main;
struct Cl { pub v: i32; }
fn Cl.get(): i32 { return self.v; }
fn main(): i32 {
    let c = Cl { v: 1 };
    let p: const Cl* = &raw c;
    return p.get();
}
'''
            self._expect_check_error("p1_2_method_outside_unsafe", bad_method_safe, code="E0830")

            bad_const_write = r'''module main;
struct Cl { pub closed: bool; }
fn main(): i32 {
    let c = Cl { closed: false };
    let p: const Cl* = &raw c;
    unsafe {
        p.closed = true;
    }
    return 0;
}
'''
            self._expect_check_error("p1_2_const_ptr_write", bad_const_write, code="E0104")

            bad_ptr_index = r'''module main;
fn main(): i32 {
    let a: i32[2] = [1, 2];
    let p: const i32[2]* = &raw a;
    unsafe {
        return p[0];
    }
}
'''
            self._expect_check_error("p1_2_ptr_index", bad_ptr_index, code="E0830")

            bad_raw_by_val_borrow = r'''module main;
ref struct Holder { pub view: &i32; }
move fn Holder.consume(): i32 { return *self.view; }
fn main(): i32 {
    let x: i32 = 5;
    let h = Holder { view: &x };
    let p: const Holder* = &raw h;
    unsafe {
        return p.consume();
    }
}
'''
            self._expect_check_error("p1_2_raw_by_val_borrow", bad_raw_by_val_borrow, code="E0102")

        def test_p1_7_enum_variant_or_patterns(self) -> None:
            src = r'''module main;

enum Blend {
    Zero,
    One,
    Src1Color,
    OneMinusSrc1Color,
}

interface DefaultOrMatcher {
    fn is_dual_default(): bool {
        return match (Blend::Src1Color) {
            .Src1Color | .OneMinusSrc1Color => true,
            .Zero | .One => false,
        };
    }
}

struct BlendHarness: DefaultOrMatcher {
    pub dummy: i32;
}

enum Msg {
    Pair { x: i32, y: i32 },
    Swapped { y: i32, x: i32 },
    Empty,
}

fn is_dual_src(b: Blend): bool {
    return match (b) {
        .Src1Color | .OneMinusSrc1Color => true,
        .Zero | .One => false,
    };
}

fn extract_msg(m: Msg, flag: bool): i32 {
    return match (m) {
        .Pair { x, y } | .Swapped { y, x } if flag => x * 10 + y,
        .Pair { x, y: _ } | .Swapped { y: _, x } => x,
        .Empty => -1,
    };
}

fn unwrap_both(r: Result<i32, i32>): i32 {
    return match (r) {
        ok(v) | err(v) => v,
    };
}

fn main(): i32 {
    if (!is_dual_src(Blend::Src1Color) || !is_dual_src(Blend::OneMinusSrc1Color)) {
        return 1;
    }
    if (is_dual_src(Blend::Zero) || is_dual_src(Blend::One)) {
        return 2;
    }
    if (extract_msg(Msg::Pair { x: 2, y: 3 }, true) != 23) {
        return 3;
    }
    if (extract_msg(Msg::Swapped { y: 5, x: 4 }, true) != 45) {
        return 4;
    }
    if (extract_msg(Msg::Swapped { y: 5, x: 4 }, false) != 4) {
        return 5;
    }
    if (extract_msg(Msg::Empty, true) != -1) {
        return 6;
    }
    if (unwrap_both(ok(9)) != 9 || unwrap_both(err(12)) != 12) {
        return 7;
    }
    let bh = BlendHarness { dummy: 0 };
    if (!bh.is_dual_default()) {
        return 9;
    }
    if let .Zero | .One = Blend::One {
        return 0;
    }
    return 8;
}
'''
            self._compile_and_run("p1_7_ok", src, expect_exit=0)

            bad_names = r'''module main;
enum E { A { x: i32 }, B { y: i32 } }
fn f(e: E): i32 {
    return match (e) {
        .A { x } | .B { y } => 1,
    };
}
fn main(): i32 { return 0; }
'''
            self._expect_check_error("p1_7_bad_names", bad_names, code="E0102")

            bad_missing_bind = r'''module main;
enum E { A { x: i32 }, B }
fn f(e: E): i32 {
    return match (e) {
        .A { x } | .B => 1,
    };
}
fn main(): i32 { return 0; }
'''
            self._expect_check_error("p1_7_missing_bind", bad_missing_bind, code="E0102")

            bad_types = r'''module main;
enum E { A { v: i32 }, B { v: f64 } }
fn f(e: E): i32 {
    return match (e) {
        .A { v } | .B { v } => 1,
    };
}
fn main(): i32 { return 0; }
'''
            self._expect_check_error("p1_7_bad_types", bad_types, code="E0102")

            bad_dup = r'''module main;
enum E { A, B }
fn f(e: E): i32 {
    return match (e) {
        .A | .A => 1,
        .B => 2,
    };
}
fn main(): i32 { return 0; }
'''
            self._expect_check_error("p1_7_dup", bad_dup, code="E0311")

            bad_wild = r'''module main;
enum E { A, B }
fn f(e: E): i32 {
    return match (e) {
        .A | _ => 1,
    };
}
fn main(): i32 { return 0; }
'''
            self._expect_check_error("p1_7_wild", bad_wild, code="E0003")

        def test_p2_10_w0928_diverging_and_err_mapping_arms(self) -> None:
            clean_src = self.tmp / "p2_10_clean.agni"
            clean_src.write_text(
                r'''module main;

import std::process;

fn work(ok_flag: bool): i32 fails i32 {
    if (ok_flag) {
        return ok(7);
    }
    return err(4);
}

fn propagate_block(flag: bool): i32 fails i32 {
    match (work(flag)) {
        ok(v) => { return ok(v); },
        err(_) => { return err(99); },
    }
}

fn map_err_expr(flag: bool): Result<i32, i32> {
    return match (work(flag)) {
        ok(v) => ok(v),
        err(_) => err(42),
    };
}

fn loop_break_continue(flag: bool): i32 {
    var i: i32 = 0;
    while (i < 2) {
        i += 1;
        match (work(flag)) {
            ok(_) => { continue; },
            err(_) => { break; },
        }
    }
    return i;
}

fn panic_arm(flag: bool): i32 {
    return match (work(flag)) {
        ok(v) => v,
        err(_) => process::exit(1),
    };
}

fn main(): i32 {
    discard propagate_block(true);
    discard map_err_expr(false);
    if (loop_break_continue(true) != 2) {
        return 1;
    }
    if (false && panic_arm(true) < 0) {
        return 2;
    }
    return 0;
}
''',
                encoding="utf-8",
            )
            res = run_agni(["check", "--lint", "--deny-warnings", "--format", "json", str(clean_src)], self.tmp)
            self.assertEqual(res.returncode, 0, f"unexpected lint/warning:\n{res.stdout}\n{res.stderr}")
            diags = json.loads(res.stdout)["diagnostics"]
            w928 = [d for d in diags if d["code"] == "W0928"]
            self.assertEqual(w928, [], f"expected zero W0928 warnings, got {w928}")

            swallow_src = self.tmp / "p2_10_swallow.agni"
            swallow_src.write_text(
                r'''module main;
fn work(): i32 fails i32 { return err(1); }
fn main(): i32 {
    return match (work()) {
        ok(v) => v,
        err(_) => 0,
    };
}
''',
                encoding="utf-8",
            )
            res_bad = run_agni(["check", "--lint", "--format", "json", str(swallow_src)], self.tmp)
            self.assertEqual(res_bad.returncode, 0, res_bad.stdout + res_bad.stderr)
            diags_bad = json.loads(res_bad.stdout)["diagnostics"]
            self.assertTrue(any(d["code"] == "W0928" for d in diags_bad), f"expected W0928 in {diags_bad}")

    return [("ErgonomicsBatch1Tests", FableLangErgonomicsBatch1Tests)]


def _section_std_ergonomics() -> list[tuple[str, type[unittest.TestCase]]]:
    """Fable Stdlib Ergonomics Batch 1 + G3.6 Tests."""


    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest

    sys.path.insert(0, str(_AGNI_TESTS_DIR))
    from agni_tool import unittest_agni

    HERE = _AGNI_TESTS_DIR
    REPO = HERE.parent
    EXE = ".exe" if os.name == "nt" else ""


    AGNI = get_compiler()


    def base_env() -> dict[str, str]:
        env = os.environ.copy()
        if "AGNI_INTERNAL_VENDOR_ROOT" not in env:
            for cand in (
                REPO / "build-release" / "vendor-stage",
                REPO.parent / "cairn" / "build-release" / "vendor-stage",
            ):
                if cand.is_dir():
                    env["AGNI_INTERNAL_VENDOR_ROOT"] = str(cand)
                    break
        env["AGNI_STD_CACHE"] = "off"
        env["AGNI_DAEMON"] = "off"
        env["AGNI_COLOR"] = "never"
        return env


    def run_agni(args: list[str], cwd: Path) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [str(AGNI), *args],
            cwd=cwd,
            env=base_env(),
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=180,
        )


    def build_and_run_cx(code: str, tmp: Path, name: str, mode: str) -> int:
        src = tmp / f"{name}_{mode}.agni"
        exe = tmp / f"{name}_{mode}{EXE}"
        src.write_text(code, encoding="utf-8")
        flags = ["build", str(src), "-o", str(exe)]
        if mode == "release":
            flags.append("--release")
        res = run_agni(flags, tmp)
        if res.returncode != 0:
            raise AssertionError(f"agni {mode} build failed for {name}:\n{res.stdout}\n{res.stderr}")
        run = subprocess.run(
            [str(exe)],
            cwd=tmp,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=60,
        )
        if run.returncode != 0:
            raise AssertionError(
                f"{name} ({mode}) exited {run.returncode}:\nstdout={run.stdout}\nstderr={run.stderr}"
            )
        return run.returncode


    class FableStdErgonomicsTests(unittest.TestCase):
        def run_both_modes(self, code: str, name: str) -> None:
            for mode in ("debug", "release"):
                with self.subTest(mode=mode):
                    with tempfile.TemporaryDirectory() as tmp:
                        self.assertEqual(build_and_run_cx(code, Path(tmp), name, mode), 0)

        def test_01_p0_2_string_fmt_handler(self) -> None:
            """String impl fmt::Handler supports direct interpolation via try_write plus format/write."""
            code = r'''module main;

import std::fmt;
import std::string::String;
import std::string::StringView;

pub struct MyErr: fmt::Describe, Copy {
    pub code: i32;
}
pub fn MyErr.description(): StringView {
    return "bad_input";
}

fn main(): i32 {
    var s = String::new();
    let n: i32 = -42;
    let u: u32 = 255;
    let flag = true;
    let ch = 'λ';
    let name = String::from("agni");
    let pi: f64 = 3.14159;
    let e = MyErr { code: 7 };
    match s.try_write($"n={n} hex={u,4:X2} hex4={u:X4} b={flag} c={ch} s={name,-6} f={pi:F2} e={e}") {
        ok() => {},
        err(_) => { return 1; },
    }
    if (s != "n=-42 hex=  FF hex4=00FF b=true c=λ s=agni   f=3.14 e=bad_input") {
        return 2;
    }

    // Grows past any fixed stack buffer size (> 4 KiB) without overflow.
    var big = String::new();
    var chunk = String::new();
    var i: usize = 0;
    while (i < 500) {
        chunk.push_str("0123456789");
        i += 1;
    }
    match big.try_write($"head:{chunk}:tail") {
        ok() => {},
        err(_) => { return 3; },
    }
    if (big.len() != 5010) { return 4; }

    // Constant-folded $"..." with String.format and String.write.
    let c_txt = String::format($"val={"12"}");
    if (c_txt != "val=12") { return 5; }
    let raw_txt = String::format("raw-text");
    if (raw_txt != "raw-text") { return 6; }
    var w = String::from("a:");
    w.write($"b");
    if (w != "a:b") { return 7; }

    return 0;
}
'''
            self.run_both_modes(code, "p0_2_string_fmt")

        def test_02_p1_9_guard_deref_and_deref_mut(self) -> None:
            """MutexGuard, RwLockReadGuard, and RwLockWriteGuard implement Deref/DerefMut cleanly."""
            code = r'''module main;

import std::sync::mutex::Mutex;
import std::sync::rwlock::RwLock;

struct Counter {
    pub count: i32;
    pub label: i32;
}
fn Counter.total(): i32 {
    return self.count + self.label;
}
mut fn Counter.inc(delta: i32) {
    self.count += delta;
}

fn main(): i32 {
    let m = Mutex::new(Counter { count: 10, label: 5 });
    {
        var g = m.lock();
        if (g.count != 10 || g.total() != 15) { return 1; }
        g.count += 5;
        g.inc(3);
        if (g.get().count != 18) { return 2; }
        g.get_mut().label = 2;
    }
    {
        let g2 = m.lock();
        if (g2.total() != 20) { return 3; }
    }

    let rw = RwLock::new(Counter { count: 100, label: 7 });
    {
        let rg = rw.read();
        if (rg.count != 100 || rg.total() != 107 || rg.get().count != 100) { return 4; }
    }
    {
        var wg = rw.write();
        wg.count += 10;
        wg.inc(5);
        wg.get_mut().label = 8;
        if (wg.total() != 123) { return 5; }
    }
    {
        let rg2 = rw.read();
        if (rg2.count != 115 || rg2.label != 8) { return 6; }
    }
    return 0;
}
'''
            self.run_both_modes(code, "p1_9_guard_deref")

            bad_cases = [
                (
                    "read_guard_no_mut.agni",
                    "module main;\nimport std::sync::rwlock::RwLock;\n"
                    "struct C { pub x: i32; }\n"
                    "fn main(): i32 {\n"
                    "    let rw = RwLock::new(C { x: 1 });\n"
                    "    var rg = rw.read();\n"
                    "    rg.x = 2;\n"
                    "    return 0;\n"
                    "}\n",
                ),
                (
                    "mutex_no_deref.agni",
                    "module main;\nimport std::sync::mutex::Mutex;\n"
                    "struct C { pub x: i32; }\n"
                    "fn main(): i32 {\n"
                    "    let m = Mutex::new(C { x: 1 });\n"
                    "    return m.x;\n"
                    "}\n",
                ),
            ]
            with tempfile.TemporaryDirectory() as tmp:
                tdir = Path(tmp)
                for fname, bad in bad_cases:
                    with self.subTest(neg=fname):
                        p = tdir / fname
                        p.write_text(bad, encoding="utf-8")
                        res = run_agni(["check", str(p)], tdir)
                        self.assertNotEqual(res.returncode, 0, f"{fname} unexpectedly compiled")

        def test_03_p1_11_option_result_combinators(self) -> None:
            """Option.ok_or_else and Result.{map, and_then, or_else} work with non-Copy values and lazy closures."""
            code = r'''module main;

import std::ops::Eq;
import std::option;
import std::result;
import std::string::String;

pub enum Err: Copy, Eq {
    missing,
    bad,
    recovered,
}

fn parse_pos(n: i32): i32 fails Err {
    if (n > 0) { return ok(n * 2); }
    return err(.bad);
}

fn non_empty(s: String): i32 fails Err {
    if (s.len() == 0) { return err(.missing); }
    return ok(s.len() as i32);
}

fn main(): i32 {
    var lazy_calls: i32 = 0;
    let some_v: i32? = 21;
    let r1 = some_v.ok_or_else(fn (): Err {
        lazy_calls += 1;
        return .missing;
    });
    if ((r1.ok() ?? 0) != 21 || lazy_calls != 0) { return 1; }

    let none_v: i32? = null;
    let r2 = none_v.ok_or_else(fn (): Err {
        lazy_calls += 1;
        return .missing;
    });
    if ((r2.err() ?? .bad) != .missing || lazy_calls != 1) { return 2; }

    let m1 = parse_pos(5).map(fn (x: i32): i32 { return x + 1; });
    if ((m1.ok() ?? 0) != 11) { return 3; }

    let s_ok: Result<String, Err> = ok(String::from("hello"));
    let s_len = (move s_ok)
        .map(fn (s: String): String {
            var out = move s;
            out.push_str("!");
            return move out;
        })
        .and_then(fn (s: String): i32 fails Err { return non_empty(move s); });
    if ((s_len.ok() ?? 0) != 6) { return 4; }

    var or_calls: i32 = 0;
    let ok_keep = parse_pos(3).or_else(fn (_e: Err): i32 fails Err {
        or_calls += 1;
        return ok(99);
    });
    if ((ok_keep.ok() ?? 0) != 6 || or_calls != 0) { return 5; }

    let recovered = parse_pos(-1).or_else(fn (e: Err): i32 fails Err {
        or_calls += 1;
        if (e != .bad) { return err(.recovered); }
        return ok(77);
    });
    if ((recovered.ok() ?? 0) != 77 || or_calls != 1) { return 6; }

    let still_err = parse_pos(-1).or_else(fn (_e: Err): i32 fails Err { return err(.recovered); });
    if ((still_err.err() ?? .bad) != .recovered) { return 7; }

    return 0;
}
'''
            self.run_both_modes(code, "p1_11_combinators")

        def test_04_p2_2_map_get_or_insert_str(self) -> None:
            """Map<String, V>.get_or_insert_str / _with / try_ probe once and avoid String allocation on hit."""
            code = r'''module main;

import std::collection::Map;
import std::string::String;
import std::string::StringView;

fn bump(m: &mut Map<String, i32>, key: StringView): i32 {
    let slot = m.get_or_insert_str(key, 0);
    *slot += 1;
    return *slot;
}

fn main(): i32 {
    var m: Map<String, i32> = Map::new();
    if (bump(&mut m, "hits") != 1) { return 1; }
    if (bump(&mut m, "hits") != 2) { return 2; }
    let kept = m.get_or_insert_str("hits", 999);
    if (*kept != 2) { return 3; }

    var make_calls: i32 = 0;
    let a = m.get_or_insert_str_with("lazy", fn (): i32 {
        make_calls += 1;
        return 42;
    });
    if (*a != 42 || make_calls != 1) { return 4; }
    let b = m.get_or_insert_str_with("lazy", fn (): i32 {
        make_calls += 1;
        return 999;
    });
    if (*b != 42 || make_calls != 1) { return 5; }

    let tc = match m.try_get_or_insert_str("try_key", 7) { ok(p) => *p, err(_) => { return 6; } };
    let td = match m.try_get_or_insert_str("try_key", 88) { ok(p) => *p, err(_) => { return 7; } };
    if (tc != 7 || td != 7 || m.len() != 3) { return 8; }

    return 0;
}
'''
            self.run_both_modes(code, "p2_2_map_get_or_insert_str")

        def test_05_sql_executor_prepare_streaming(self) -> None:
            """SqlExecutor.prepare compiles and streams RowRef uniformly on Connection, Tx, Savepoint, PooledConn."""
            code = r'''module main;

import std::sql::conn::Connection;
import std::sql::conn::SqlExecutor;
import std::sql::error::SqlError;
import std::sql::pool::Pool;
import std::sql::pool::PoolConfig;
import std::sql::testing::FakeCell;
import std::sql::testing::FakeResult;
import std::sql::testing::FakeServer;
import std::sql::value::SqlParam;
import std::string::String;

fn sum_items<ref E: SqlExecutor>(exec: &mut E, min_id: i64): i64 fails SqlError {
    var st = try exec.prepare("SELECT id, tag, score FROM items WHERE id >= ?1 ORDER BY id");
    let params: SqlParam[1] = [SqlParam::i64_val { v: min_id }];
    var rows = try st.cursor(&params);
    var acc: i64 = 0;
    while (true) {
        if let rr = try rows.next_ref() {
            let id = try rr.get<i64>(0);
            let tag = try rr.text(1);
            let score = try rr.get<i64>(2);
            acc += id + (tag.byte_len() as i64) + score;
        } else {
            break;
        }
    }
    return ok(acc);
}

fn make_fake_result(): FakeResult {
    var r = FakeResult::new();
    r.col("id");
    r.col("tag");
    r.col("score");
    r.row();
    r.cell(FakeCell::int { v: 1 });
    r.cell(FakeCell::text { v: String::from("aa") });
    r.cell(FakeCell::int { v: 10 });
    r.row();
    r.cell(FakeCell::int { v: 2 });
    r.cell(FakeCell::text { v: String::from("bbb") });
    r.cell(FakeCell::int { v: 20 });
    return move r;
}

fn run_sql(): i32 fails SqlError {
    let sql = "SELECT id, tag, score FROM items WHERE id >= ?1 ORDER BY id";
    let expected: i64 = (1 + 2 + 10) + (2 + 3 + 20);
    let srv = FakeServer::new(.sqlite);
    srv.on_query(sql, make_fake_result());
    srv.on_exec("SAVEPOINT sp1", 0);
    srv.on_exec("RELEASE SAVEPOINT sp1", 0);

    // 1. Direct Connection through SqlExecutor.prepare
    var conn = srv.connect();
    if ((try sum_items(&mut conn, 1)) != expected) { return ok(1); }

    // 2. Tx + Savepoint through SqlExecutor.prepare
    {
        var tx = try conn.begin();
        if ((try sum_items(&mut tx, 1)) != expected) { return ok(2); }
        {
            var sp = try tx.savepoint("sp1");
            if ((try sum_items(&mut sp, 1)) != expected) { return ok(3); }
            try sp.release();
        }
        try tx.commit();
    }

    // 3. PooledConn through SqlExecutor.prepare
    var cfg = PoolConfig::default();
    cfg.max_size = 1;
    let pool = try srv.pool(cfg);
    {
        var pc = try pool.acquire();
        if ((try sum_items(&mut pc, 1)) != expected) { return ok(4); }
    }
    pool.close();

    return ok(0);
}

fn main(): i32 {
    return match run_sql() {
        ok(c) => c,
        err(_) => 99,
    };
}
'''
            self.run_both_modes(code, "sql_executor_prepare")

        def test_06_g3_6_request_scheme_and_is_secure(self) -> None:
            """http::Request carries validated scheme + is_secure with safe defaults."""
            code = r'''module main;

import std::collection::ArrayList;
import std::http::message::Request;
import std::http::message::Scheme;
import std::http::types::Headers;
import std::http::types::Method;
import std::http::types::QueryParam;
import std::http::types::Uri;
import std::string::String;

fn main(): i32 {
    if (Scheme::http.as_str() != "http" || Scheme::http.is_secure()) { return 1; }
    if (Scheme::https.as_str() != "https" || !Scheme::https.is_secure()) { return 2; }
    if (Scheme::ws.as_str() != "ws" || Scheme::ws.is_secure()) { return 3; }
    if (Scheme::wss.as_str() != "wss" || !Scheme::wss.is_secure()) { return 4; }

    let r0 = match Request::new(.get, "/hello") { ok(r) => move r, err(_) => { return 5; } };
    if (r0.scheme != .http || r0.is_secure) { return 6; }

    let r_https = (move r0).with_scheme(.https);
    if (r_https.scheme != .https || !r_https.is_secure) { return 7; }

    let r_ws = (move r_https).with_scheme(.ws);
    if (r_ws.scheme != .ws || r_ws.is_secure) { return 8; }

    let r_wss = (move r_ws).with_scheme(.wss);
    if (r_wss.scheme != .wss || !r_wss.is_secure) { return 9; }

    let r_override = (move r_wss).with_secure(false);
    if (r_override.scheme != .wss || r_override.is_secure) { return 10; }

    // Existing struct literal callers omitting `scheme` / `is_secure` get safe `.http` / `false` defaults.
    let parsed_uri = match Uri::parse("/lit") { ok(u) => move u, err(_) => { return 11; } };
    let r_lit = Request {
        method: .get,
        raw_method: String::from("GET"),
        uri: move parsed_uri,
        version_major: 1,
        version_minor: 1,
        headers: Headers::new(),
        path_params: ArrayList<QueryParam>::new(),
        remote_addr: String::new(),
        protocol: null,
        body_buf: ArrayList<u8>::new(),
        body_loaded: true,
    };
    if (r_lit.scheme != .http || r_lit.is_secure) { return 12; }

    return 0;
}
'''
            self.run_both_modes(code, "g3_6_request_scheme")

    return [("ErgonomicsTests", FableStdErgonomicsTests)]


def _section_pinning_packet_b2() -> list[tuple[str, type[unittest.TestCase]]]:
    """Packet B2 pinning regressions: CR-027..CR-036 and U-005."""

    import json
    import os
    from pathlib import Path
    import subprocess
    import tempfile
    import unittest

    COMPILER = get_compiler()

    _PIN_HEAD = """module main;
import std::memory::core as memory;
import std::task;

@task::fixed
struct FixedLeaf: task::Operation { v: i32; }
type FixedLeaf::Output = i32;
fn FixedLeaf.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>::ready { value: self.v };
}
"""

    class PacketB2PinningTests(unittest.TestCase):
        def setUp(self):
            work = tempfile.TemporaryDirectory(prefix="b2-pin-")
            self.addCleanup(work.cleanup)
            self.root = Path(work.name)
            self.env = dict(
                os.environ,
                AGNI_STD_CACHE=str(self.root / "std-cache"),
                AGNI_INTERNAL_SINK_CHECK="",
                AGNI_INTERNAL_BORROW_SMALL="",
            )
            self.env.pop("AGNI_DAEMON", None)

        def check_report(self, name: str, source: str, extra_files: dict[str, str] | None = None):
            if extra_files:
                for rel, text in extra_files.items():
                    path = self.root / rel
                    path.parent.mkdir(parents=True, exist_ok=True)
                    path.write_text(text, encoding="utf-8")
            src = self.root / f"{name}.agni"
            src.write_text(source, encoding="utf-8")
            res = subprocess.run(
                [
                    str(COMPILER),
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
                ],
                cwd=self.root,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=120,
            )
            return res.returncode, json.loads(res.stdout), res.stderr

        def assert_accept(self, name: str, source: str, extra_files: dict[str, str] | None = None):
            rc, report, stderr = self.check_report(name, source, extra_files)
            self.assertEqual(rc, 0, (name, report, stderr))

        def assert_reject(self, name: str, source: str, rule: str | None = None):
            rc, report, stderr = self.check_report(name, source)
            self.assertNotEqual(rc, 0, (name, report, stderr))
            errs = [d for d in report["diagnostics"] if d["severity"] == "error"]
            self.assertTrue(any(d["code"] == "E0211" for d in errs), (name, report))
            if rule is not None:
                self.assertTrue(any(d.get("rule") == rule for d in errs), (name, rule, report))

        def test_cr027_match_scrutinee_reset_between_matches(self):
            src_order_a = _PIN_HEAD + """
fn main(): i32 {
    var pinned = FixedLeaf { v: 1 };
    var unpinned = FixedLeaf { v: 2 };
    let wk = task::Waker::noop();
    var cx = task::Cx::from_waker(&wk);
    discard pinned.poll(&mut cx);
    let p_res: Result<&mut FixedLeaf, i32> = ok(&mut pinned);
    match move p_res {
        ok(op) => { discard op.v; },
        err(_) => {},
    }
    let u_res: Result<&mut FixedLeaf, i32> = ok(&mut unpinned);
    match move u_res {
        ok(op2) => { discard memory::replace(op2, FixedLeaf { v: 3 }); },
        err(_) => {},
    }
    return 0;
}
"""
            src_order_b = _PIN_HEAD + """
fn main(): i32 {
    var pinned = FixedLeaf { v: 1 };
    var unpinned = FixedLeaf { v: 2 };
    let wk = task::Waker::noop();
    var cx = task::Cx::from_waker(&wk);
    discard pinned.poll(&mut cx);
    let u_res: Result<&mut FixedLeaf, i32> = ok(&mut unpinned);
    match move u_res {
        ok(op2) => { discard memory::replace(op2, FixedLeaf { v: 3 }); },
        err(_) => {},
    }
    let p_res: Result<&mut FixedLeaf, i32> = ok(&mut pinned);
    match move p_res {
        ok(op) => { discard op.v; },
        err(_) => {},
    }
    return 0;
}
"""
            self.assert_accept("cr027_order_a", src_order_a)
            self.assert_accept("cr027_order_b", src_order_b)

        def test_cr028_generic_value_param_mut_ref_vs_owned(self):
            src_ref = _PIN_HEAD + """
fn sink<ref T>(x: T) { discard move x; }
fn bad(pin op: &mut FixedLeaf) {
    sink(move op);
}
fn main(): i32 { return 0; }
"""
            src_own = _PIN_HEAD + """
fn sink<T>(x: T) { discard move x; }
fn bad(b: own FixedLeaf) {
    sink(*b);
}
fn main(): i32 { return 0; }
"""
            self.assert_reject("cr028_pinned_ref_generic", src_ref, "pin.store-ref")
            self.assert_reject("cr028_owned_unbox_generic", src_own, "pin.own-unbox")

        def test_cr029_loop_origin_growth_converges(self):
            src = _PIN_HEAD + """
struct Node {
    next: (own Node)?;
    op: FixedLeaf;
}
fn make_leaf(): Node {
    return Node { next: null, op: FixedLeaf { v: 1 } };
}
fn advance() {
    var root = make_leaf();
    let wk = task::Waker::noop();
    var cx = task::Cx::from_waker(&wk);
    if let a1 = &mut root.next {
        let r1 = &mut **a1;
        if let a2 = &mut r1.next {
            let r2 = &mut **a2;
            if let a3 = &mut r2.next {
                let r3 = &mut **a3;
                if let a4 = &mut r3.next {
                    let r4 = &mut **a4;
                    if let a5 = &mut r4.next {
                        let r5 = &mut **a5;
                        if let a6 = &mut r5.next {
                            let r6 = &mut **a6;
                            if let a7 = &mut r6.next {
                                let r7 = &mut **a7;
                                if let a8 = &mut r7.next {
                                    let r8 = &mut **a8;
                                    if let a9 = &mut r8.next {
                                        let r9 = &mut **a9;
                                        if let a10 = &mut r9.next {
                                            let r10 = &mut **a10;
                                            discard r10.op.poll(&mut cx);
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }
}
fn main(): i32 { return 0; }
"""
            self.assert_reject("cr029_loop_origin_bound", src, "pin.untracked-place")

        def test_cr030_and_cr036_optional_result_mut_ref_tracking(self):
            src_opt_origin = _PIN_HEAD + """
fn main(): i32 {
    var op = FixedLeaf { v: 1 };
    let wk = task::Waker::noop();
    var cx = task::Cx::from_waker(&wk);
    {
        let opt: (&mut FixedLeaf)? = &mut op;
        if let r = move opt {
            discard r.poll(&mut cx);
        }
    }
    let moved = move op;
    discard move moved;
    return 0;
}
"""
            src_opt_unknown = _PIN_HEAD + """
struct BoxOp { op: FixedLeaf; }
mut fn BoxOp.maybe_op(): (&mut FixedLeaf)? from self {
    return &mut self.op;
}
fn main(): i32 {
    var b = BoxOp { op: FixedLeaf { v: 1 } };
    let wk = task::Waker::noop();
    var cx = task::Cx::from_waker(&wk);
    let opt = b.maybe_op();
    if let r = move opt {
        discard r.poll(&mut cx);
    }
    return 0;
}
"""
            src_res_origin = _PIN_HEAD + """
fn main(): i32 {
    var op = FixedLeaf { v: 1 };
    let wk = task::Waker::noop();
    var cx = task::Cx::from_waker(&wk);
    {
        let res: Result<&mut FixedLeaf, i32> = ok(&mut op);
        match move res {
            ok(r) => { discard r.poll(&mut cx); },
            err(_) => {},
        }
    }
    let moved = move op;
    discard move moved;
    return 0;
}
"""
            self.assert_reject("cr030_opt_origin_move", src_opt_origin, "pin.move")
            self.assert_reject("cr036_opt_unknown_origin", src_opt_unknown, "pin.untracked-place")
            self.assert_reject("cr030_res_origin_move", src_res_origin, "pin.move")

        def test_cr031_match_expr_joins_arm_pin_status(self):
            src_all_pinned = _PIN_HEAD + """
fn bad(cond: bool, pin a: &mut FixedLeaf, pin b: &mut FixedLeaf) {
    let chosen = match cond {
        true => move a,
        false => move b,
    };
    discard memory::replace(chosen, FixedLeaf { v: 9 });
}
fn main(): i32 { return 0; }
"""
            src_div_a = _PIN_HEAD + """
fn bad(cond: bool, pin a: &mut FixedLeaf) {
    let chosen = match cond {
        true => move a,
        false => { return; },
    };
    discard memory::replace(chosen, FixedLeaf { v: 9 });
}
fn main(): i32 { return 0; }
"""
            src_div_b = _PIN_HEAD + """
fn bad(cond: bool, pin a: &mut FixedLeaf) {
    let chosen = match cond {
        false => { return; },
        true => move a,
    };
    discard memory::replace(chosen, FixedLeaf { v: 9 });
}
fn main(): i32 { return 0; }
"""
            self.assert_reject("cr031_all_pinned", src_all_pinned, "pin.non-pin-mut")
            self.assert_reject("cr031_diverging_a", src_div_a, "pin.non-pin-mut")
            self.assert_reject("cr031_diverging_b", src_div_b, "pin.non-pin-mut")

        def test_cr032_derive_pin_from_origins_alias_vs_disjoint(self):
            src_alias = _PIN_HEAD + """
fn main(): i32 {
    var op = FixedLeaf { v: 1 };
    let wk = task::Waker::noop();
    var cx = task::Cx::from_waker(&wk);
    let r = &mut op;
    {
        let r2 = &mut *r;
        discard r2.poll(&mut cx);
    }
    discard memory::replace(r, FixedLeaf { v: 2 });
    return 0;
}
"""
            src_disjoint = _PIN_HEAD + """
struct Pair { a: FixedLeaf; b: FixedLeaf; }
fn main(): i32 {
    var p = Pair { a: FixedLeaf { v: 1 }, b: FixedLeaf { v: 2 } };
    let wk = task::Waker::noop();
    var cx = task::Cx::from_waker(&wk);
    let r1 = &mut p.a;
    let r2 = &mut p.b;
    discard r1.poll(&mut cx);
    discard memory::replace(r2, FixedLeaf { v: 3 });
    return 0;
}
"""
            self.assert_reject("cr032_alias_pinned", src_alias, "pin.non-pin-mut")
            self.assert_accept("cr032_disjoint_fields", src_disjoint)

        def test_cr033_try_preserves_pin_status(self):
            src = _PIN_HEAD + """
fn bad(pin a: &mut FixedLeaf): i32 fails i32 {
    let res: Result<&mut FixedLeaf, i32> = ok(move a);
    let unwrapped = try move res;
    discard memory::replace(unwrapped, FixedLeaf { v: 5 });
    return ok(0);
}
fn main(): i32 { return 0; }
"""
            self.assert_reject("cr033_try_pin_preserved", src, "pin.non-pin-mut")

        def test_cr034_dynamic_slice_index_drops_pin_tracking(self):
            src = _PIN_HEAD + """
fn bad(pin xs: SliceMut<FixedLeaf>, i: usize) {
    let wk = task::Waker::noop();
    var cx = task::Cx::from_waker(&wk);
    discard (&mut xs[i]).poll(&mut cx);
}
fn main(): i32 { return 0; }
"""
            self.assert_reject("cr034_dynamic_slice_index", src, "pin.untracked-place")

        def test_cr035_match_expr_nested_control_flow_and_defer(self):
            src_if = _PIN_HEAD + """
fn bad(cond: bool): i32 {
    var op = FixedLeaf { v: 1 };
    let wk = task::Waker::noop();
    var cx = task::Cx::from_waker(&wk);
    match cond {
        true => {
            if (cond) {
                discard op.poll(&mut cx);
                let moved = move op;
                discard move moved;
            }
        },
        false => {},
    }
    return 0;
}
fn main(): i32 { return 0; }
"""
            src_defer = _PIN_HEAD + """
fn bad(cond: bool): i32 {
    var op = FixedLeaf { v: 1 };
    let wk = task::Waker::noop();
    var cx = task::Cx::from_waker(&wk);
    match cond {
        true => {
            defer {
                let moved = move op;
                discard move moved;
            }
            discard op.poll(&mut cx);
        },
        false => {},
    }
    return 0;
}
fn main(): i32 { return 0; }
"""
            self.assert_reject("cr035_expr_match_if", src_if, "pin.move")
            self.assert_reject("cr035_expr_match_defer", src_defer, "pin.move")

        def test_u005_dyn_interface_same_name_not_hijacked(self):
            other_unit = """module other_pin;
import std::task;
@task::fixed
pub struct FixedLeaf: task::Operation { pub v: i32; }
type FixedLeaf::Output = i32;
pub fn FixedLeaf.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>::ready { value: self.v };
}
pub fn step(pin x: &mut FixedLeaf) {
    let wk = task::Waker::noop();
    var cx = task::Cx::from_waker(&wk);
    discard x.poll(&mut cx);
}
"""
            src = """module main;
import other_pin;
import std::task;

interface Runner {
    mut fn step(x: &mut other_pin::FixedLeaf);
}
struct Impl: Runner { n: i32; }
mut fn Impl::Runner.step(x: &mut other_pin::FixedLeaf) {
    x.v += self.n;
}
fn call_dyn(r: &mut Runner, x: &mut other_pin::FixedLeaf) {
    r.step(x);
}
fn main(): i32 {
    var impl_v = Impl { n: 1 };
    var p = other_pin::FixedLeaf { v: 2 };
    call_dyn(&mut impl_v, &mut p);
    return 0;
}
"""
            self.assert_accept("u005_dyn_not_hijacked", src, extra_files={"other_pin.agni": other_unit})

    return [("PacketB2PinningTests", PacketB2PinningTests)]


for _factory in (
    _section_deref,
    _section_closure_typing,
    _section_fnonce_and_defer,
    _section_result_adapters,
    _section_cleanup_and_hovers,
    _section_callable_traits,
    _section_ffi_callback,
    _section_callable_fails,
    _section_callable_hygiene,
    _section_callable_surface,
    _section_syntax_papercuts,
    _section_derived_ops,
    _section_own_interface_any,
    _section_exclusive_for,
    _section_stdlib_iter_deref,
    _section_params_regression,
    _section_deferred_static_assert,
    _section_compiler_bug_regressions,
    _section_defaults_contextual,
    _section_lang_ergonomics,
    _section_std_ergonomics,
    _section_pinning_packet_b2,
):
    for _pub_name, _cls in _factory():
        _cls.__name__ = _pub_name
        _cls.__qualname__ = _pub_name
        globals()[_pub_name] = _cls


def _run_main() -> None:
    args = list(_REMAINING_ARGV)
    if os.environ.get("AGNI_TEST_SHARD") and not args:
        mod = sys.modules[__name__]
        suite = unittest.defaultTestLoader.loadTestsFromModule(mod)
        all_names: list[str] = []
        for group in suite:
            for case in group:
                all_names.append(f"{case.__class__.__name__}.{case._testMethodName}")
        all_names.sort()
        selected = ctest_shard.pick(all_names)
        if not selected:
            return
        args = selected
    unittest.main(argv=[sys.argv[0], *args])


if __name__ == "__main__":
    _run_main()
