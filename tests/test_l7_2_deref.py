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


ROOT = Path(__file__).resolve().parents[1]
STD_ROOT = ROOT / "stdlib"


def _resolve_tools():
    clynxc = None
    clynx = None
    for idx in range(len(sys.argv) - 1, 0, -1):
        arg = sys.argv[idx]
        if arg.startswith("-"):
            continue
        p = Path(arg)
        if p.name.startswith("clynxc") and p.is_file():
            clynxc = p.resolve()
            sys.argv.pop(idx)
        elif p.name.startswith("clynx") and p.is_file():
            clynx = p.resolve()
            sys.argv.pop(idx)
        elif p.is_dir():
            sys.argv.pop(idx)
    if clynxc is None:
        for rel in ("build-release/clynxc.exe", "build/clynxc.exe", "build-release/clynxc", "build/clynxc"):
            p = ROOT / rel
            if p.is_file():
                clynxc = p
                break
    if clynx is None and clynxc is not None:
        sib = clynxc.parent / ("clynx.exe" if os.name == "nt" else "clynx")
        if sib.is_file():
            clynx = sib
    if clynxc is None or clynx is None:
        raise RuntimeError("clynxc/clynx executables not found")
    return clynxc, clynx


COMPILER, TOOL = _resolve_tools()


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

    def run_ok(self, name: str, source: str):
        src = self.root / f"{name}.cx"
        src.write_text(source, encoding="utf-8")
        res = self.invoke("run", str(src), "--std-root", str(STD_ROOT))
        self.assertEqual(res.returncode, 0, (name, res.returncode, res.stdout, res.stderr))

    def check_report(self, name: str, source: str, extra_args=()):
        src = self.root / f"{name}.cx"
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

fn Inner.get(self: &Self): i32 {
    return self.count;
}

fn Inner.inc(self: &mut Self, delta: i32) {
    self.count += delta;
}

struct BoxWrap<T> impl ops::Deref, ops::DerefMut {
    val: T;
}
type BoxWrap.Target = T;

fn BoxWrap.deref(self: &Self): &T from self {
    return &self.val;
}

fn BoxWrap.deref_mut(self: &mut Self): &mut T from self {
    return &mut self.val;
}

struct Outer<T> impl ops::Deref, ops::DerefMut {
    mid: T;
}
type Outer.Target = T;

fn Outer.deref(self: &Self): &T from self {
    return &self.mid;
}

fn Outer.deref_mut(self: &mut Self): &mut T from self {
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

    let str_box = BoxWrap<string::String> { val: string::String.from("abc") };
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
fn Inner.tag(self: &Self): i32 { return 10; }
fn Inner.only_inner(self: &Self): i32 { return 7; }

struct Outer impl ops::Deref, ops::DerefMut {
    inner: Inner;
    pub value: i32;
}
type Outer.Target = Inner;

fn Outer.deref(self: &Self): &Inner from self { return &self.inner; }
fn Outer.deref_mut(self: &mut Self): &mut Inner from self { return &mut self.inner; }
fn Outer.tag(self: &Self): i32 { return 99; }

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
fn Inner.inc(self: &mut Self) { self.count += 1; }
struct Ro<T> impl ops::Deref { val: T; }
type Ro.Target = T;
fn Ro.deref(self: &Self): &T from self { return &self.val; }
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
struct Rw<T> impl ops::Deref, ops::DerefMut { val: T; }
type Rw.Target = T;
fn Rw.deref(self: &Self): &T from self { return &self.val; }
fn Rw.deref_mut(self: &mut Self): &mut T from self { return &mut self.val; }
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
    let m = Mutex<Counter>.new(Counter { count: 0 });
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
interface A { fn ping(self: &Self): i32; }
interface B { fn ping(self: &Self): i32; }
struct Target impl A, B { x: i32; }
fn Target.A.ping(self: &Self): i32 { return 1; }
fn Target.B.ping(self: &Self): i32 { return 2; }
struct Wrap impl ops::Deref { t: Target; }
type Wrap.Target = Target;
fn Wrap.deref(self: &Self): &Target from self { return &self.t; }
fn main(): i32 { let w = Wrap { t: Target { x: 0 } }; return w.ping(); }
""",
            "E0416",
        )
        # Cyclic Deref hits bounded step limit
        self.check_reject(
            "cyclic_deref_bounded",
            """module test;
import std::ops;
struct Cycle impl ops::Deref { v: i32; }
type Cycle.Target = Cycle;
fn Cycle.deref(self: &Self): &Cycle from self { return self; }
fn main(): i32 { let c = Cycle { v: 1 }; return c.missing_field; }
""",
            "E0102",
        )

    def test_lsp_hover_shows_deref_steps(self):
        src = self.root / "hover_deref.cx"
        text = """module main;
import std::ops;

struct Inner {
    pub count: i32;
}
fn Inner.get(self: &Self): i32 { return self.count; }
fn Inner.inc(self: &mut Self) { self.count += 1; }

struct BoxWrap<T> impl ops::Deref, ops::DerefMut {
    val: T;
}
type BoxWrap.Target = T;
fn BoxWrap.deref(self: &Self): &T from self { return &self.val; }
fn BoxWrap.deref_mut(self: &mut Self): &mut T from self { return &mut self.val; }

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

struct Bad impl ops::Deref, ops::DerefMut {
    a: Small;
    b: Big;
}
type Bad.ops::Deref.Target = Small;
type Bad.ops::DerefMut.Target = Big;

fn Bad.deref(self: &Self): &Small from self {
    return &self.a;
}

fn Bad.deref_mut(self: &mut Self): &mut Big from self {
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


if __name__ == "__main__":
    unittest.main()
