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


ROOT = Path(__file__).resolve().parent.parent
DEFAULT_CRUXC = ROOT / "build-release" / ("agnic.exe" if os.name == "nt" else "agnic")
DEFAULT_CRUX = ROOT / "build-release" / ("agni.exe" if os.name == "nt" else "agni")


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
            "params": {"textDocument": {"uri": uri(path), "languageId": "crux", "version": 1, "text": text}},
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
    "struct PendingOnce impl task::Operation { done: bool; }\n"
    "type PendingOnce.Output = i32;\n"
    "fn PendingOnce.poll(self: &mut PendingOnce, _cx: &mut task::Cx): task::Poll<i32> {\n"
    "    if (self.done) { return task::Poll<i32>.ready { value: 1 }; }\n"
    "    self.done = true;\n"
    "    return task::Poll<i32>.pending;\n"
    "}\n"
)


class L76CleanupAndHoversTests(unittest.TestCase):
    cruxc = Path(os.environ.get("AGNI_COMPILER") or os.environ.get("CRUXC", str(DEFAULT_CRUXC)))
    crux = Path(os.environ.get("AGNI_CLI") or os.environ.get("CRUX", str(DEFAULT_CRUX)))
    tmp = None

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(prefix="l7_6_")

    @classmethod
    def tearDownClass(cls):
        if cls.tmp:
            cls.tmp.cleanup()

    def run_cruxc(self, *args):
        env = dict(os.environ, AGNI_STD_CACHE="off", AGNI_DAEMON="off")
        return subprocess.run([str(self.cruxc), *args], capture_output=True, text=True, timeout=60, env=env)

    def write_case(self, name: str, source: str) -> Path:
        d = Path(self.tmp.name) / name
        d.mkdir(parents=True, exist_ok=True)
        p = d / "main.agni"
        p.write_text(source, encoding="utf-8")
        return p

    def build_and_run(self, name: str, source: str, expect_exit=0):
        src = self.write_case(name, source)
        exe = src.parent / ("prog.exe" if os.name == "nt" else "prog")
        build = self.run_cruxc("build", str(src), "-o", str(exe), "--format", "json")
        data = json.loads(build.stdout)
        self.assertEqual(build.returncode, 0, data)
        run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
        if expect_exit is not None:
            self.assertEqual(run.returncode, expect_exit, (run.stdout, run.stderr))
        return run

    def check_reject(self, name: str, source: str, expected_code: str):
        src = self.write_case(name, source)
        res = self.run_cruxc("check", str(src), "--format", "json")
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
            "fn Txn.commit(self: Txn) { discard println($\"commit {self.id}\"); }\n"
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
            "        thread::sleep(Duration.from_millis(200));\n"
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
            "    var un = memory::Uninit<Cap>.new();\n"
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
            "fn Buf.flush(self: &mut Buf) { self.n += 1; }\n"
            "fn Buf.push(self: &mut Buf, x: i32) { self.n += x; }\n"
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
            "fn LGuard.close(self: LGuard) { }\n"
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
            "    var w = task::Waker.noop();\n"
            "    var cx = task::Cx.from_waker(&w);\n"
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
            "fn Bare.close(self: Bare) {}\n"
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
            "struct FailingSink impl Write { calls: i32; }\n"
            "fn FailingSink.write(self: &mut FailingSink, bytes: Slice<u8>): usize fails IoError {\n"
            "    self.calls += 1;\n"
            "    if (self.calls == 1 && bytes.len() >= 2) {\n"
            "        return ok(2);\n"
            "    }\n"
            "    return err(IoError { kind: ErrorKind.would_block, code: 0 });\n"
            "}\n"
            "fn main(): i32 {\n"
            "    var bw = BufWriter<FailingSink>.new(FailingSink { calls: 0 });\n"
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
            "fn Holder.peek(self: &Holder): StringView from self.name {\n"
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
            "    discard pick_box(BoxOpt.PairBox { first_num: 2, boxed_item: alloc_item(5) });\n"
            "    discard stepper(3);\n"
            "    discard stepper_match(Mode.Tagged { first_val: 1, kept_val: 2 });\n"
            "    return heap_obj.val + cv;\n"
            "}\n"
        )
        main_path = Path(self.tmp.name) / "lsp_hover" / "main.agni"
        main_path.parent.mkdir(parents=True, exist_ok=True)
        main_path.write_text(text, encoding="utf-8")

        client = LspClient(self.crux, main_path.parent)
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


if __name__ == "__main__":
    unittest.main(verbosity=2)
