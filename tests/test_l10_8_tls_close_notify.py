"""L10.8 Part 2 tests: `AsyncTlsStream.close_notify` under `defer await` and shielded `shield_for` grace."""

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
    for key in ("AGNI_COMPILER", "CRUX_BIN"):
        if env := os.environ.get(key, "").strip():
            candidate = Path(env).resolve()
            if candidate.is_file():
                return candidate
    for build_dir in ("build-release", "build", "build-debug"):
        exe = "agnic.exe" if os.name == "nt" else "agnic"
        candidate = ROOT / build_dir / exe
        if candidate.is_file():
            return candidate.resolve()
    raise RuntimeError("agnic executable not found")


def _find_vendor_stage(compiler: Path) -> Path | None:
    candidates: list[Path] = []
    if env := os.environ.get("CRUX_INTERNAL_VENDOR_ROOT", "").strip():
        candidates.append(Path(env).expanduser().resolve())
    candidates.extend([
        compiler.parent / "vendor-stage",
        compiler.parent.parent / "vendor-stage",
        ROOT / "build-release" / "vendor-stage",
    ])
    if len(ROOT.parents) > 1:
        candidates.append(ROOT.parents[1] / "cairn" / "build-release" / "vendor-stage")
    for cand in candidates:
        if (cand / "aws-lc" / "DEPS").is_file() or (cand / "aws-lc").is_dir():
            return cand
    return None


COMPILER = _resolve_compiler()
VENDOR_STAGE = _find_vendor_stage(COMPILER)
HAS_AWS_LC = VENDOR_STAGE is not None


TLS_PRELUDE = """module main;
import std::collection::ArrayList;
import std::io::error as io;
import std::memory::core as memory;
import std::memory::core::InteriorMut;
import std::net::async_tcp::AsyncRead;
import std::net::async_tcp::AsyncWrite;
import std::net::async_tls::AsyncTlsStream;
import std::net::tls;
import std::shared::Shared;
import std::slice;
import std::string::String;
import std::string::StringView;
import std::task;
import std::task::CancelScope;
import std::time::Duration;

struct PipeCore {
    c2s: ArrayList<u8>;
    c2s_pos: usize;
    s2c: ArrayList<u8>;
    s2c_pos: usize;
    c_closed: bool;
    s_closed: bool;
    stall_c_write: bool;
    c_clear_write_calls: usize;
    c_write_bytes_total: usize;
    c_read_waker: task::Waker?;
    s_read_waker: task::Waker?;
    c_write_waker: task::Waker?;
    s_write_waker: task::Waker?;
}

fn PipeCore.new(): Shared<InteriorMut<PipeCore>> {
    return Shared.new(
        InteriorMut.new(
            PipeCore {
                c2s: ArrayList<u8>.new(),
                c2s_pos: 0,
                s2c: ArrayList<u8>.new(),
                s2c_pos: 0,
                c_closed: false,
                s_closed: false,
                stall_c_write: false,
                c_clear_write_calls: 0,
                c_write_bytes_total: 0,
                c_read_waker: null,
                s_read_waker: null,
                c_write_waker: null,
                s_write_waker: null,
            }
        )
    );
}

struct PipeStream impl AsyncRead, AsyncWrite {
    core: Shared<InteriorMut<PipeCore>>;
    is_client: bool;
}

fn wake_opt(wk: &mut (task::Waker?)) {
    if let w = memory::replace<task::Waker?>(wk, null) {
        w.wake();
    }
}

fn compact_if_empty(buf: &mut ArrayList<u8>, pos: &mut usize) {
    if (*pos >= buf.len()) {
        buf.clear();
        *pos = 0;
    }
}

pub fn PipeStream.AsyncRead.poll_read(
    self: &mut Self,
    cx: &mut task::Cx,
    buf: SliceMut<u8>
): task::Poll<Result<usize, io::IoError>> {
    if (buf.len() == 0) {
        return task::Poll<Result<usize, io::IoError>>.ready { value: ok(0) };
    }
    unsafe {
        let c = self.core.get().get_ptr();
        if (self.is_client) {
            let avail = (*c).s2c.len() - (*c).s2c_pos;
            if (avail == 0) {
                if ((*c).s_closed) {
                    return task::Poll<Result<usize, io::IoError>>.ready { value: ok(0) };
                }
                (*c).c_read_waker = cx.waker().clone();
                return task::Poll<Result<usize, io::IoError>>.pending;
            }
            var take = avail;
            if (take > buf.len()) { take = buf.len(); }
            var i: usize = 0;
            while (i < take) {
                buf[i] = (*c).s2c[(*c).s2c_pos + i];
                i += 1;
            }
            (*c).s2c_pos += take;
            compact_if_empty(&mut (*c).s2c, &mut (*c).s2c_pos);
            wake_opt(&mut (*c).s_write_waker);
            return task::Poll<Result<usize, io::IoError>>.ready { value: ok(take) };
        } else {
            let avail = (*c).c2s.len() - (*c).c2s_pos;
            if (avail == 0) {
                if ((*c).c_closed) {
                    return task::Poll<Result<usize, io::IoError>>.ready { value: ok(0) };
                }
                (*c).s_read_waker = cx.waker().clone();
                return task::Poll<Result<usize, io::IoError>>.pending;
            }
            var take = avail;
            if (take > buf.len()) { take = buf.len(); }
            var i: usize = 0;
            while (i < take) {
                buf[i] = (*c).c2s[(*c).c2s_pos + i];
                i += 1;
            }
            (*c).c2s_pos += take;
            compact_if_empty(&mut (*c).c2s, &mut (*c).c2s_pos);
            wake_opt(&mut (*c).c_write_waker);
            return task::Poll<Result<usize, io::IoError>>.ready { value: ok(take) };
        }
    }
}

pub fn PipeStream.AsyncRead.clear_read_watch(self: &mut Self) {
    unsafe {
        let c = self.core.get().get_ptr();
        if (self.is_client) {
            (*c).c_read_waker = null;
        } else {
            (*c).s_read_waker = null;
        }
    }
}

pub fn PipeStream.AsyncWrite.poll_write(
    self: &mut Self,
    cx: &mut task::Cx,
    bytes: Slice<u8>
): task::Poll<Result<usize, io::IoError>> {
    if (bytes.len() == 0) {
        return task::Poll<Result<usize, io::IoError>>.ready { value: ok(0) };
    }
    unsafe {
        let c = self.core.get().get_ptr();
        if (self.is_client) {
            if ((*c).stall_c_write) {
                (*c).c_write_waker = cx.waker().clone();
                return task::Poll<Result<usize, io::IoError>>.pending;
            }
            if ((*c).c_closed) {
                return task::Poll<Result<usize, io::IoError>>.ready {
                    value: err(io::IoError { kind: .broken_pipe, code: 0 }),
                };
            }
            var i: usize = 0;
            while (i < bytes.len()) {
                (*c).c2s.push(bytes[i]);
                i += 1;
            }
            (*c).c_write_bytes_total += bytes.len();
            wake_opt(&mut (*c).s_read_waker);
            return task::Poll<Result<usize, io::IoError>>.ready { value: ok(bytes.len()) };
        } else {
            if ((*c).s_closed) {
                return task::Poll<Result<usize, io::IoError>>.ready {
                    value: err(io::IoError { kind: .broken_pipe, code: 0 }),
                };
            }
            var i: usize = 0;
            while (i < bytes.len()) {
                (*c).s2c.push(bytes[i]);
                i += 1;
            }
            wake_opt(&mut (*c).c_read_waker);
            return task::Poll<Result<usize, io::IoError>>.ready { value: ok(bytes.len()) };
        }
    }
}

pub fn PipeStream.AsyncWrite.poll_flush(self: &mut Self, _cx: &mut task::Cx): task::Poll<io::IoError?> {
    return task::Poll<io::IoError?>.ready { value: null };
}

pub fn PipeStream.AsyncWrite.poll_shutdown(self: &mut Self, _cx: &mut task::Cx): task::Poll<io::IoError?> {
    unsafe {
        let c = self.core.get().get_ptr();
        if (self.is_client) {
            (*c).c_closed = true;
            wake_opt(&mut (*c).s_read_waker);
        } else {
            (*c).s_closed = true;
            wake_opt(&mut (*c).c_read_waker);
        }
    }
    return task::Poll<io::IoError?>.ready { value: null };
}

pub fn PipeStream.AsyncWrite.clear_write_watch(self: &mut Self) {
    unsafe {
        let c = self.core.get().get_ptr();
        if (self.is_client) {
            (*c).c_write_waker = null;
            (*c).c_clear_write_calls += 1;
        } else {
            (*c).s_write_waker = null;
        }
    }
}

struct TlsCtxPair {
    srv: tls::ServerContext;
    cli: tls::ClientContext;
}

fn make_tls_pair(): TlsCtxPair? {
    let names: StringView[1] = ["localhost"];
    let id = match tls::Identity.self_signed(&names[..], Duration.from_secs(3600)) {
        ok(v) => move v,
        err(_) => { return null; },
    };
    let pin = id.cert_hash();
    let srv_ctx = match tls::ServerContext.new(tls::ServerConfig.new(move id)) {
        ok(c) => move c,
        err(_) => { return null; },
    };
    let cli_ctx = match tls::ClientContext.new(tls::ClientConfig.new(tls::Trust.pinned_one(pin))) {
        ok(c) => move c,
        err(_) => { return null; },
    };
    return TlsCtxPair { srv: move srv_ctx, cli: move cli_ctx };
}
"""


class L108TlsCloseNotifyTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="l10_8_tls-")
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)
        self.env = dict(
            os.environ,
            AGNI_DAEMON="off",
            AGNI_STD_CACHE=str(self.root / "std-cache"),
            CRUX_INTERNAL_SINK_CHECK="",
            CRUX_INTERNAL_BORROW_SMALL="",
        )
        if VENDOR_STAGE is not None:
            self.env["CRUX_INTERNAL_VENDOR_ROOT"] = str(VENDOR_STAGE)
        self.env.pop("CRUX_DAEMON", None)

    def invoke(self, *args):
        return subprocess.run(
            [str(COMPILER), *args],
            cwd=self.root,
            env=self.env,
            capture_output=True,
            text=True,
            timeout=180,
        )

    def check_targets(self, name: str, source: str):
        src = self.root / f"{name}.agni"
        src.write_text(source, encoding="utf-8")
        for target in ("windows-x64", "linux-x64"):
            res = self.invoke(
                "check",
                str(src),
                "--target",
                target,
                "--std-root",
                str(STD_ROOT),
                "--cache-root",
                str(self.root / f"cache-{target}"),
            )
            self.assertEqual(res.returncode, 0, (name, target, res.stdout, res.stderr))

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

    def test_cross_target_windows_and_linux(self):
        src = self.root / "cross_check.agni"
        src.write_text(
            """module main;
import std::io::error as io;
import std::net::async_tcp::AsyncRead;
import std::net::async_tcp::AsyncWrite;
import std::net::async_tls::AsyncTlsStream;
import std::net::tls;
import std::task;
import std::time::Duration;

struct DummyStream impl AsyncRead, AsyncWrite { x: i32; }
fn DummyStream.poll_read(self: &mut Self, _cx: &mut task::Cx, _buf: SliceMut<u8>): task::Poll<Result<usize, io::IoError>> {
    return task::Poll<Result<usize, io::IoError>>.ready { value: ok(0) };
}
fn DummyStream.clear_read_watch(self: &mut Self) {}
fn DummyStream.poll_write(self: &mut Self, _cx: &mut task::Cx, bytes: Slice<u8>): task::Poll<Result<usize, io::IoError>> {
    return task::Poll<Result<usize, io::IoError>>.ready { value: ok(bytes.len()) };
}
fn DummyStream.poll_flush(self: &mut Self, _cx: &mut task::Cx): task::Poll<io::IoError?> {
    return task::Poll<io::IoError?>.ready { value: null };
}
fn DummyStream.poll_shutdown(self: &mut Self, _cx: &mut task::Cx): task::Poll<io::IoError?> {
    return task::Poll<io::IoError?>.ready { value: null };
}
fn DummyStream.clear_write_watch(self: &mut Self) {}

async fn handler_default(stream: &mut AsyncTlsStream<DummyStream>): i32 fails tls::TlsError {
    defer discard await stream.close_notify();
    discard await stream.flush();
    return ok(1);
}

async fn handler_grace(stream: &mut AsyncTlsStream<DummyStream>): i32 fails tls::TlsError {
    defer discard await stream.close_notify_with_grace(Duration.from_millis(50));
    discard await stream.flush();
    return ok(2);
}

fn main(): i32 {
    return 0;
}
""",
            encoding="utf-8",
        )
        for target in ("windows-x64", "linux-x64"):
            res = self.invoke(
                "check",
                str(src),
                "--target",
                target,
                "--std-root",
                str(STD_ROOT),
                "--cache-root",
                str(self.root / f"cache-{target}"),
            )
            self.assertEqual(res.returncode, 0, (target, res.stdout, res.stderr))

    def test_graceful_and_cancel_shielded_close_notify(self):
        src = TLS_PRELUDE + """
async fn client_early_exit(
    ctx: &tls::ClientContext,
    pipe: PipeStream,
): i32 fails tls::TlsError {
    var cli = try await AsyncTlsStream<PipeStream>.connect(ctx, "localhost", move pipe);
    defer discard await cli.close_notify();
    let msg: u8[5] = [104, 101, 108, 108, 111]; // "hello"
    match await cli.write_all(&msg[..]) {
        ok() => {},
        err(e) => { return err(tls::TlsError { kind: .io, io_kind: e.kind, detail: String.from("io") }); },
    }
    return ok(10);
}

async fn client_cancelled_shielded(
    ctx: &tls::ClientContext,
    pipe: PipeStream,
    canceller: task::Canceller,
): i32 fails tls::TlsError {
    var cli = try await AsyncTlsStream<PipeStream>.connect(ctx, "localhost", move pipe);
    defer discard await cli.close_notify_with_grace(Duration.from_millis(500));
    let msg: u8[4] = [112, 105, 110, 103]; // "ping"
    match await cli.write_all(&msg[..]) {
        ok() => {},
        err(e) => { return err(tls::TlsError { kind: .io, io_kind: e.kind, detail: String.from("io") }); },
    }
    canceller.cancel();
    match await task::checkpoint() {
        ok() => {},
        err(e) => { return err(tls::TlsError { kind: .io, io_kind: e.kind, detail: String.from("io") }); },
    }
    return ok(0);
}

async fn server_expect_clean_eof(
    ctx: &tls::ServerContext,
    pipe: PipeStream,
    expected_len: usize,
    first_byte: u8,
): i32 {
    var srv = match await AsyncTlsStream<PipeStream>.accept(ctx, move pipe) {
        ok(s) => move s,
        err(_) => { return 20; },
    };
    var buf: u8[64] = [0; 64];
    var total: usize = 0;
    while (total < expected_len) {
        match await srv.read((&mut buf)[total..64]) {
            ok(n) => {
                if (n == 0) { return 21; }
                total += n;
            },
            err(_) => { return 22; },
        }
    }
    if (total != expected_len || buf[0] != first_byte) { return 23; }
    // Peer must have delivered TLS close_notify: next read returns ok(0), NOT err(.unexpected_eof)!
    match await srv.read(&mut buf[..]) {
        ok(n) => {
            if (n != 0) { return 24; }
        },
        err(_) => { return 25; },
    }
    return 0;
}

async fn run_client_early_exit(
    ctx: &tls::ClientContext,
    pipe: PipeStream,
): i32 {
    match await client_early_exit(ctx, move pipe) {
        ok(v) => { return v; },
        err(_) => { return -1; },
    }
}

async fn run_client_cancelled_shielded(
    ctx: &tls::ClientContext,
    pipe: PipeStream,
    canceller: task::Canceller,
): i32 {
    match await client_cancelled_shielded(ctx, move pipe, move canceller) {
        ok(_) => { return 3; },
        err(e) => {
            if let k = e.io_kind {
                match k {
                    .cancelled => { return 0; },
                    _ => { return 4; },
                }
            }
            return 5;
        },
    }
}

@task::local
async fn run_case_a(pair: &TlsCtxPair): i32 {
    let core = PipeCore.new();
    let cli_pipe = PipeStream { core: core.clone(), is_client: true };
    let srv_pipe = PipeStream { core: core.clone(), is_client: false };
    let (cr, sr) = await task::join(
        run_client_early_exit(&pair.cli, move cli_pipe),
        server_expect_clean_eof(&pair.srv, move srv_pipe, 5, 104),
    );
    if (cr != 10) { return 1; }
    if (sr != 0) { return 100 + sr; }
    return 0;
}

@task::local
async fn run_case_b(pair: &TlsCtxPair, canceller: task::Canceller): i32 {
    let core = PipeCore.new();
    let cli_pipe = PipeStream { core: core.clone(), is_client: true };
    let srv_pipe = PipeStream { core: core.clone(), is_client: false };
    // Run the server task under `task::shield` so cancelling the client's scope doesn't abort
    // `srv.read` via G3.5 cancel-safe reads before the client's shielded `close_notify` lands.
    let (cr, sr) = await task::join(
        run_client_cancelled_shielded(&pair.cli, move cli_pipe, move canceller),
        task::shield(server_expect_clean_eof(&pair.srv, move srv_pipe, 4, 112)),
    );
    if (cr != 0) { return cr; }
    if (sr != 0) { return 200 + sr; }
    return 0;
}

fn main(): i32 {
    if let pair = make_tls_pair() {
        let a = task::block_on(run_case_a(&pair));
        if (a != 0) { return a; }
        let cs = CancelScope.new();
        let scope = cs.scope();
        let b = task::block_on_ctx(&scope, run_case_b(&pair, cs.canceller()));
        if (b != 0) { return b; }
        return 0;
    }
    return 90;
}
"""
        self.check_targets("graceful_and_cancel_shielded", src)
        if HAS_AWS_LC:
            print(f"[L10.8] running real aws-lc runtime test (vendor-stage={VENDOR_STAGE})")
            self.build_and_run("graceful_and_cancel_shielded", src, expected_exit=0)
        elif os.environ.get("CAIRN_REQUIRE_VENDOR") == "1":
            self.fail("CAIRN_REQUIRE_VENDOR=1 set, but aws-lc vendor-stage was not found")
        else:
            print("[L10.8] aws-lc vendor-stage absent; real aws-lc runtime skipped (loopback mock covers state machine)")

    def test_grace_timeout_and_abrupt_drop(self):
        src = TLS_PRELUDE + """
struct HandshakeStreams {
    cli: AsyncTlsStream<PipeStream>;
    srv: AsyncTlsStream<PipeStream>;
}

async fn connect_opt(ctx: &tls::ClientContext, pipe: PipeStream): AsyncTlsStream<PipeStream>? {
    match await AsyncTlsStream<PipeStream>.connect(ctx, "localhost", move pipe) {
        ok(s) => { return move s; },
        err(_) => { return null; },
    }
}

async fn accept_opt(ctx: &tls::ServerContext, pipe: PipeStream): AsyncTlsStream<PipeStream>? {
    match await AsyncTlsStream<PipeStream>.accept(ctx, move pipe) {
        ok(s) => { return move s; },
        err(_) => { return null; },
    }
}

fn setup_handshake_pair(pair: &TlsCtxPair, core: Shared<InteriorMut<PipeCore>>): HandshakeStreams? {
    let cli_pipe = PipeStream { core: core.clone(), is_client: true };
    let srv_pipe = PipeStream { core: core.clone(), is_client: false };
    let (cr, sr) = task::block_on(
        task::join(
            connect_opt(&pair.cli, move cli_pipe),
            accept_opt(&pair.srv, move srv_pipe),
        )
    );
    if let c = move cr {
        if let s = move sr {
            return HandshakeStreams { cli: move c, srv: move s };
        }
        return null;
    }
    discard move sr;
    return null;
}

@task::local
async fn run_grace_timeout(
    cli_in: AsyncTlsStream<PipeStream>,
    core: Shared<InteriorMut<PipeCore>>,
    canceller: task::Canceller,
): i32 {
    var cli = move cli_in;
    // Simulate unresponsive peer whose socket stops accepting bytes; outer scope is ALSO cancelled.
    unsafe {
        let p = core.get().get_ptr();
        (*p).stall_c_write = true;
    }
    canceller.cancel();
    let res = await cli.close_notify_with_grace(Duration.from_millis(40));
    match move res {
        ok() => { return 32; },
        err(e) => {
            if let k = e.io_kind {
                match k {
                    .timed_out => {},
                    _ => { return 33; },
                }
            } else {
                return 34;
            }
        },
    }
    var clears: usize = 0;
    unsafe {
        let p = core.get().get_ptr();
        clears = (*p).c_clear_write_calls;
    }
    if (clears == 0) { return 35; }
    return 0;
}

async fn parked_client_with_defer(cli_in: AsyncTlsStream<PipeStream>): i32 {
    var cli = move cli_in;
    defer discard await cli.close_notify();
    var buf: u8[8] = [0; 8];
    discard await cli.read(&mut buf[..]);
    return 0;
}

fn test_grace_timeout(pair: &TlsCtxPair): i32 {
    let core = PipeCore.new();
    if let hs = setup_handshake_pair(pair, core.clone()) {
        let cs = CancelScope.new();
        let scope = cs.scope();
        let rc = task::block_on_ctx(&scope, run_grace_timeout(move hs.cli, move core, cs.canceller()));
        discard move hs.srv;
        return rc;
    }
    return 30;
}

fn test_abrupt_drop(pair: &TlsCtxPair): i32 {
    let core = PipeCore.new();
    if let hs = setup_handshake_pair(pair, core.clone()) {
        var bytes_before: usize = 0;
        unsafe {
            let p = core.get().get_ptr();
            bytes_before = (*p).c_write_bytes_total;
        }
        let w = task::Waker.noop();
        var cx = task::Cx.from_waker(&w);
        {
            var op = parked_client_with_defer(move hs.cli);
            match op.poll(&mut cx) {
                .pending => {},
                .ready { value: _ } => { discard move hs.srv; return 40; },
            }
            // Drop `op` abruptly mid-read: defer await MUST NOT run synchronously!
        }
        var bytes_after: usize = 0;
        unsafe {
            let p = core.get().get_ptr();
            bytes_after = (*p).c_write_bytes_total;
        }
        discard move hs.srv;
        if (bytes_after != bytes_before) { return 41; }
        return 0;
    }
    return 31;
}

fn main(): i32 {
    if let pair = make_tls_pair() {
        let c = test_grace_timeout(&pair);
        if (c != 0) { return c; }
        let d = test_abrupt_drop(&pair);
        if (d != 0) { return d; }
        return 0;
    }
    return 90;
}
"""
        self.check_targets("grace_timeout_and_abrupt_drop", src)
        if HAS_AWS_LC:
            print(f"[L10.8] running real aws-lc grace timeout runtime test (vendor-stage={VENDOR_STAGE})")
            self.build_and_run("grace_timeout_and_abrupt_drop", src, expected_exit=0)
        elif os.environ.get("CAIRN_REQUIRE_VENDOR") == "1":
            self.fail("CAIRN_REQUIRE_VENDOR=1 set, but aws-lc vendor-stage was not found")
        else:
            print("[L10.8] aws-lc vendor-stage absent; real aws-lc grace timeout runtime skipped (loopback mock covers state machine)")

    def test_loopback_shielded_close_state_machine_runtime(self):
        # Runnable in debug + release with zero external vendor libs: mirrors AsyncTlsStream's
        # `TlsCloseOutcome` + `TlsCloseNotifyOp` + `task::shield_for` + `clear_watches` over PipeStream.
        src = """module main;
import std::collection::ArrayList;
import std::io::error as io;
import std::memory::core as memory;
import std::memory::core::InteriorMut;
import std::net::async_tcp::AsyncRead;
import std::net::async_tcp::AsyncWrite;
import std::shared::Shared;
import std::task;
import std::task::CancelScope;
import std::time::Duration;

const CLOSE_NOTIFY_TAG: u8 = 254;

struct PipeCore {
    c2s: ArrayList<u8>;
    c2s_pos: usize;
    c_closed: bool;
    stall_c_write: bool;
    c_clear_write_calls: usize;
    c_clear_read_calls: usize;
    c_read_waker: task::Waker?;
    s_read_waker: task::Waker?;
    c_write_waker: task::Waker?;
}

fn PipeCore.new(): Shared<InteriorMut<PipeCore>> {
    return Shared.new(
        InteriorMut.new(
            PipeCore {
                c2s: ArrayList<u8>.new(),
                c2s_pos: 0,
                c_closed: false,
                stall_c_write: false,
                c_clear_write_calls: 0,
                c_clear_read_calls: 0,
                c_read_waker: null,
                s_read_waker: null,
                c_write_waker: null,
            }
        )
    );
}

struct PipeStream impl AsyncRead, AsyncWrite {
    core: Shared<InteriorMut<PipeCore>>;
    is_client: bool;
}

fn wake_opt(wk: &mut (task::Waker?)) {
    if let w = memory::replace<task::Waker?>(wk, null) {
        w.wake();
    }
}

pub fn PipeStream.AsyncRead.poll_read(
    self: &mut Self,
    cx: &mut task::Cx,
    buf: SliceMut<u8>
): task::Poll<Result<usize, io::IoError>> {
    if (buf.len() == 0) {
        return task::Poll<Result<usize, io::IoError>>.ready { value: ok(0) };
    }
    unsafe {
        let c = self.core.get().get_ptr();
        if (self.is_client) {
            (*c).c_read_waker = cx.waker().clone();
            return task::Poll<Result<usize, io::IoError>>.pending;
        }
        let avail = (*c).c2s.len() - (*c).c2s_pos;
        if (avail == 0) {
            if ((*c).c_closed) {
                return task::Poll<Result<usize, io::IoError>>.ready { value: ok(0) };
            }
            (*c).s_read_waker = cx.waker().clone();
            return task::Poll<Result<usize, io::IoError>>.pending;
        }
        var take = avail;
        if (take > buf.len()) { take = buf.len(); }
        var i: usize = 0;
        while (i < take) {
            buf[i] = (*c).c2s[(*c).c2s_pos + i];
            i += 1;
        }
        (*c).c2s_pos += take;
        return task::Poll<Result<usize, io::IoError>>.ready { value: ok(take) };
    }
}

pub fn PipeStream.AsyncRead.clear_read_watch(self: &mut Self) {
    unsafe {
        let c = self.core.get().get_ptr();
        if (self.is_client) {
            (*c).c_read_waker = null;
            (*c).c_clear_read_calls += 1;
        } else {
            (*c).s_read_waker = null;
        }
    }
}

pub fn PipeStream.AsyncWrite.poll_write(
    self: &mut Self,
    cx: &mut task::Cx,
    bytes: Slice<u8>
): task::Poll<Result<usize, io::IoError>> {
    unsafe {
        let c = self.core.get().get_ptr();
        if (self.is_client && (*c).stall_c_write) {
            (*c).c_write_waker = cx.waker().clone();
            return task::Poll<Result<usize, io::IoError>>.pending;
        }
        var i: usize = 0;
        while (i < bytes.len()) {
            (*c).c2s.push(bytes[i]);
            i += 1;
        }
        wake_opt(&mut (*c).s_read_waker);
        return task::Poll<Result<usize, io::IoError>>.ready { value: ok(bytes.len()) };
    }
}

pub fn PipeStream.AsyncWrite.poll_flush(self: &mut Self, _cx: &mut task::Cx): task::Poll<io::IoError?> {
    return task::Poll<io::IoError?>.ready { value: null };
}

pub fn PipeStream.AsyncWrite.poll_shutdown(self: &mut Self, _cx: &mut task::Cx): task::Poll<io::IoError?> {
    unsafe {
        let c = self.core.get().get_ptr();
        (*c).c_closed = true;
        wake_opt(&mut (*c).s_read_waker);
    }
    return task::Poll<io::IoError?>.ready { value: null };
}

pub fn PipeStream.AsyncWrite.clear_write_watch(self: &mut Self) {
    unsafe {
        let c = self.core.get().get_ptr();
        if (self.is_client) {
            (*c).c_write_waker = null;
            (*c).c_clear_write_calls += 1;
        }
    }
}

struct MockTlsStream<S: AsyncRead + AsyncWrite> {
    inner: S;
    notify_sent: bool;
    yield_once_before_write: bool;
    out_step: u8;
    close_done: bool;
    close_err: io::IoError?;
}

fn MockTlsStream.new(inner: S, yield_once: bool): Self {
    return MockTlsStream<S> {
        inner: move inner,
        notify_sent: false,
        yield_once_before_write: yield_once,
        out_step: 0,
        close_done: false,
        close_err: null,
    };
}

fn MockTlsStream.clear_watches(self: &mut Self) {
    self.inner.clear_read_watch();
    self.inner.clear_write_watch();
}

ref struct MockCloseOp<S: AsyncRead + AsyncWrite> impl task::Operation {
    stream: &mut MockTlsStream<S>;
    pending: bool;
}

type MockCloseOp.Output = bool;

drop fn MockCloseOp(self: &mut MockCloseOp<S>) {
    if (self.pending) {
        self.stream.clear_watches();
        self.pending = false;
    }
}

fn MockCloseOp.poll(self: &mut Self, cx: &mut task::Cx): task::Poll<bool> {
    if (self.stream.yield_once_before_write && self.stream.out_step == 0) {
        self.stream.out_step = 1;
        self.pending = true;
        cx.waker().wake();
        return task::Poll<bool>.pending;
    }
    if (!self.stream.notify_sent) {
        let alert: u8[1] = [CLOSE_NOTIFY_TAG];
        match self.stream.inner.poll_write(cx, &alert[..]) {
            .pending => {
                self.pending = true;
                return task::Poll<bool>.pending;
            },
            .ready { value } => {
                match value {
                    ok(_) => { self.stream.notify_sent = true; },
                    err(e) => {
                        self.stream.close_err = e;
                        self.stream.close_done = true;
                        self.pending = false;
                        return task::Poll<bool>.ready { value: true };
                    },
                }
            },
        }
    }
    match self.stream.inner.poll_flush(cx) {
        .pending => {
            self.pending = true;
            return task::Poll<bool>.pending;
        },
        .ready { value } => {
            self.stream.close_err = value;
            self.stream.close_done = true;
            self.pending = false;
            return task::Poll<bool>.ready { value: true };
        },
    }
}

fn make_close_op<S: AsyncRead + AsyncWrite>(
    s: &mut MockTlsStream<S>,
): MockCloseOp<S> from s {
    return MockCloseOp<S> { stream: move s, pending: false };
}

async fn MockTlsStream.close_notify_with_grace(self: &mut Self, grace: Duration): void fails io::IoError {
    self.close_done = false;
    self.close_err = null;
    discard await task::shield_for(grace, make_close_op<S>(self));
    if (!self.close_done) {
        self.clear_watches();
        return err(io::IoError { kind: .timed_out, code: 0 });
    }
    if let e = self.close_err {
        return err(e);
    }
    return ok();
}

async fn client_early_exit(s_in: MockTlsStream<PipeStream>): i32 {
    var s = move s_in;
    defer discard await s.close_notify_with_grace(Duration.from_millis(200));
    discard await task::yield_now();
    return 7;
}

async fn client_cancelled_shielded(s_in: MockTlsStream<PipeStream>, canceller: task::Canceller): i32 fails io::IoError {
    var s = move s_in;
    defer discard await s.close_notify_with_grace(Duration.from_millis(500));
    canceller.cancel();
    discard try await task::checkpoint();
    return ok(0);
}

@task::local
async fn client_stalled_timeout(
    s_in: MockTlsStream<PipeStream>,
    core: Shared<InteriorMut<PipeCore>>,
    canceller: task::Canceller,
): i32 {
    var s = move s_in;
    unsafe {
        let p = core.get().get_ptr();
        (*p).stall_c_write = true;
    }
    canceller.cancel();
    match await s.close_notify_with_grace(Duration.from_millis(35)) {
        ok() => { return 21; },
        err(e) => {
            match e.kind {
                .timed_out => {},
                _ => { return 22; },
            }
        },
    }
    var clears: usize = 0;
    unsafe {
        let p = core.get().get_ptr();
        clears = (*p).c_clear_write_calls;
    }
    if (clears == 0) { return 23; }
    return 0;
}

async fn client_parked_read(s_in: MockTlsStream<PipeStream>): i32 {
    var s = move s_in;
    defer discard await s.close_notify_with_grace(Duration.from_millis(200));
    var buf: u8[4] = [0; 4];
    var op = task::yield_now();
    discard await move op;
    discard &mut buf;
    let w = task::Waker.noop();
    var lcx = task::Cx.from_waker(&w);
    match s.inner.poll_read(&mut lcx, &mut buf[..]) {
        .pending => {
            discard await task::checkpoint();
        },
        .ready { value } => { discard value; },
    }
    return 0;
}

fn core_c2s_len_and_last(core: &Shared<InteriorMut<PipeCore>>): (usize, u8) {
    unsafe {
        let p = core.get().get_ptr();
        let n = (*p).c2s.len();
        let last = if (n > 0) { (*p).c2s[n - 1] } else { 0 };
        return (n, last);
    }
}

fn main(): i32 {
    // 1. Early return runs defer discard await close_notify cleanly
    let c1 = PipeCore.new();
    let r1 = task::block_on(client_early_exit(MockTlsStream<PipeStream>.new(PipeStream { core: c1.clone(), is_client: true }, true)));
    if (r1 != 7) { return 1; }
    let (n1, last1) = core_c2s_len_and_last(&c1);
    if (n1 != 1 || last1 != CLOSE_NOTIFY_TAG) { return 2; }

    // 2. Cancelled outer scope still runs defer discard await close_notify_with_grace shielded!
    let c2 = PipeCore.new();
    let cs2 = CancelScope.new();
    let scope2 = cs2.scope();
    let r2 = task::block_on_ctx(
        &scope2,
        client_cancelled_shielded(MockTlsStream<PipeStream>.new(PipeStream { core: c2.clone(), is_client: true }, true), cs2.canceller()),
    );
    match r2 {
        ok(_) => { return 3; },
        err(e) => {
            match e.kind {
                .cancelled => {},
                _ => { return 4; },
            }
        },
    }
    let (n2, last2) = core_c2s_len_and_last(&c2);
    if (n2 != 1 || last2 != CLOSE_NOTIFY_TAG) { return 5; }

    // 3. Stalled write under cancelled outer scope triggers shield_for 35ms timeout + clear_watches()
    let c3 = PipeCore.new();
    let cs3 = CancelScope.new();
    let scope3 = cs3.scope();
    let r3 = task::block_on_ctx(
        &scope3,
        client_stalled_timeout(
            MockTlsStream<PipeStream>.new(PipeStream { core: c3.clone(), is_client: true }, false),
            c3.clone(),
            cs3.canceller(),
        ),
    );
    if (r3 != 0) { return r3; }
    let (n3, _) = core_c2s_len_and_last(&c3);
    if (n3 != 0) { return 24; }

    // 4. Abrupt drop before exit skips defer await (no CLOSE_NOTIFY sent)
    let c4 = PipeCore.new();
    let w4 = task::Waker.noop();
    var cx4 = task::Cx.from_waker(&w4);
    {
        var op4 = client_parked_read(MockTlsStream<PipeStream>.new(PipeStream { core: c4.clone(), is_client: true }, false));
        match op4.poll(&mut cx4) {
            .pending => {},
            .ready { value: _ } => { return 30; },
        }
    }
    let (n4, _) = core_c2s_len_and_last(&c4);
    if (n4 != 0) { return 31; }

    // 5. Moving close_notify future across frames BEFORE first poll stays valid and completes
    let c5 = PipeCore.new();
    var s5 = MockTlsStream<PipeStream>.new(PipeStream { core: c5.clone(), is_client: true }, true);
    let w5 = task::Waker.noop();
    var cx5 = task::Cx.from_waker(&w5);
    {
        var op5a = s5.close_notify_with_grace(Duration.from_millis(200));
        var op5b = move op5a;
        match op5b.poll(&mut cx5) {
            .pending => {},
            .ready { value } => { discard value; return 32; },
        }
        match op5b.poll(&mut cx5) {
            .pending => { return 33; },
            .ready { value } => {
                match value {
                    ok() => {},
                    err(_) => { return 34; },
                }
            },
        }
    }
    let (n5, last5) = core_c2s_len_and_last(&c5);
    if (n5 != 1 || last5 != CLOSE_NOTIFY_TAG) { return 35; }
    return 0;
}
"""
        self.build_and_run("loopback_shielded_close_state_machine", src, expected_exit=0)

        # Moving a suspended `Operation` AFTER first poll must be rejected by pinning (`E0211`).
        bad_src = src.replace(
            "        var op5b = move op5a;\n        match op5b.poll(&mut cx5) {\n            .pending => {},\n            .ready { value } => { discard value; return 32; },\n        }",
            "        match op5a.poll(&mut cx5) {\n            .pending => {},\n            .ready { value } => { discard value; return 32; },\n        }\n        var op5b = move op5a;",
        )
        self.assertNotEqual(bad_src, src)
        bad_path = self.root / "loopback_shielded_close_move_after_poll.agni"
        bad_path.write_text(bad_src, encoding="utf-8")
        res = self.invoke(
            "check",
            str(bad_path),
            "--std-root",
            str(STD_ROOT),
            "--cache-root",
            str(self.root / "cache-pin-reject"),
        )
        self.assertNotEqual(res.returncode, 0, (res.stdout, res.stderr))
        self.assertIn("E0211", res.stdout + res.stderr)


if __name__ == "__main__":
    unittest.main()
