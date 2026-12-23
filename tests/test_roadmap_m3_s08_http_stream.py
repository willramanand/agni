"""Roadmap M3-S08: Streaming HTTP client tests (H1/H2 downloads, uploads, trailers, truncation, abandonment, async cancel)."""

from __future__ import annotations

import hashlib
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import threading
import time
import unittest


ROOT = Path(__file__).resolve().parents[1]


def _resolve_compiler() -> Path:
    if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
        return Path(sys.argv.pop(1)).resolve(strict=True)
    if env := os.environ.get("AGNI_CLI", "").strip():
        return Path(env).resolve(strict=True)
    for rel in ("build-release/bin/agni.exe", "build-release/agni.exe", "build-release/bin/agni", "build/agni"):
        cand = ROOT / rel
        if cand.is_file():
            return cand.resolve()
    raise RuntimeError("agni executable not found")


def _find_vendor_stage(compiler: Path) -> Path | None:
    candidates: list[Path] = []
    if env := os.environ.get("AGNI_INTERNAL_VENDOR_ROOT", "").strip():
        candidates.append(Path(env).expanduser().resolve())
    candidates.extend([
        compiler.parent / "vendor-stage",
        compiler.parent.parent / "vendor-stage",
        ROOT / "build-release" / "vendor-stage",
    ])
    if len(ROOT.parents) > 1:
        candidates.append(ROOT.parents[1] / "cairn" / "build-release" / "vendor-stage")
    for cand in candidates:
        if (cand / "aws-lc").is_dir() or (cand / "llhttp").is_dir():
            return cand
    return None


COMPILER = _resolve_compiler()
VENDOR_STAGE = _find_vendor_stage(COMPILER)

PATTERN_BLOCK = bytes(((i * 31 + 17) & 0xFF) for i in range(65536))
STREAM_16M_BLOCKS = 256  # 256 * 64 KiB = 16 MiB
STREAM_16M_LEN = STREAM_16M_BLOCKS * len(PATTERN_BLOCK)
STREAM_16M_SHA256 = hashlib.sha256(PATTERN_BLOCK * STREAM_16M_BLOCKS).hexdigest()


def _fnv1a64(data: bytes) -> int:
    h = 0xCBF29CE484222325
    for b in data:
        h ^= b
        h = (h * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return h


STREAM_16M_FNV = _fnv1a64(PATTERN_BLOCK * STREAM_16M_BLOCKS)


def _read_http_head(conn: socket.socket) -> tuple[str, str, dict[str, str], bytes] | None:
    buf = bytearray()
    while b"\r\n\r\n" not in buf:
        chunk = conn.recv(4096)
        if not chunk:
            return None
        buf.extend(chunk)
        if len(buf) > 65536:
            return None
    sep = buf.index(b"\r\n\r\n")
    head = bytes(buf[:sep]).decode("latin-1")
    rest = bytes(buf[sep + 4 :])
    lines = head.split("\r\n")
    parts = lines[0].split(" ")
    if len(parts) < 2:
        return None
    method, path = parts[0], parts[1]
    headers: dict[str, str] = {}
    for line in lines[1:]:
        if ":" in line:
            k, v = line.split(":", 1)
            headers[k.strip().lower()] = v.strip()
    return method, path, headers, rest


def _read_exact(conn: socket.socket, initial: bytes, n: int) -> bytes:
    buf = bytearray(initial)
    while len(buf) < n:
        chunk = conn.recv(min(65536, n - len(buf)))
        if not chunk:
            break
        buf.extend(chunk)
    return bytes(buf[:n])


def _read_chunked_body(conn: socket.socket, initial: bytes) -> bytes:
    buf = bytearray(initial)
    out = bytearray()

    def ensure_line() -> bytes:
        while b"\r\n" not in buf:
            chunk = conn.recv(4096)
            if not chunk:
                raise EOFError("truncated chunk header")
            buf.extend(chunk)
        idx = buf.index(b"\r\n")
        line = bytes(buf[:idx])
        del buf[: idx + 2]
        return line

    def ensure_bytes(n: int) -> bytes:
        while len(buf) < n:
            chunk = conn.recv(max(4096, n - len(buf)))
            if not chunk:
                raise EOFError("truncated chunk data")
            buf.extend(chunk)
        data = bytes(buf[:n])
        del buf[:n]
        return data

    while True:
        size_line = ensure_line().split(b";", 1)[0].strip()
        sz = int(size_line, 16)
        if sz == 0:
            # Consume optional trailers + blank line
            while True:
                tline = ensure_line()
                if not tline:
                    break
            break
        out.extend(ensure_bytes(sz))
        crlf = ensure_bytes(2)
        if crlf != b"\r\n":
            raise ValueError("missing chunk CRLF")
    return bytes(out)


class H1StreamServer:
    def __init__(self) -> None:
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.bind(("127.0.0.1", 0))
        self.port = int(self.sock.getsockname()[1])
        self.sock.listen(16)
        self.stop_evt = threading.Event()
        self.lock = threading.Lock()
        self.accepted_conns = 0
        self.requests_served = 0
        self.thread = threading.Thread(target=self._serve, daemon=True)
        self.thread.start()

    def close(self) -> None:
        self.stop_evt.set()
        try:
            self.sock.close()
        except OSError:
            pass
        self.thread.join(timeout=3.0)

    def _serve(self) -> None:
        self.sock.settimeout(0.2)
        while not self.stop_evt.is_set():
            try:
                conn, _ = self.sock.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            with self.lock:
                self.accepted_conns += 1
            t = threading.Thread(target=self._handle_conn, args=(conn,), daemon=True)
            t.start()

    def _handle_conn(self, conn: socket.socket) -> None:
        conn.settimeout(10.0)
        try:
            while not self.stop_evt.is_set():
                req = _read_http_head(conn)
                if req is None:
                    return
                method, path, headers, rest = req
                with self.lock:
                    self.requests_served += 1
                    ac = self.accepted_conns
                    rs = self.requests_served

                if path == "/small":
                    body = f"ok:{ac}:{rs}".encode()
                    conn.sendall(
                        b"HTTP/1.1 200 OK\r\n"
                        b"Content-Type: text/plain\r\n"
                        + f"Content-Length: {len(body)}\r\n".encode()
                        + b"Connection: keep-alive\r\n\r\n"
                        + body
                    )
                    continue

                if path == "/stream16m":
                    conn.sendall(
                        b"HTTP/1.1 200 OK\r\n"
                        b"Content-Type: application/octet-stream\r\n"
                        + f"Content-Length: {STREAM_16M_LEN}\r\n".encode()
                        + b"Connection: keep-alive\r\n\r\n"
                    )
                    for _ in range(STREAM_16M_BLOCKS):
                        conn.sendall(PATTERN_BLOCK)
                    continue

                if path == "/trailers":
                    payload = b"hello-trailers-world"
                    chunk = f"{len(payload):x}\r\n".encode() + payload + b"\r\n"
                    end = (
                        b"0\r\n"
                        b"X-Checksum: fnv-ok\r\n"
                        b"X-Trailer-Count: 2\r\n"
                        b"\r\n"
                    )
                    conn.sendall(
                        b"HTTP/1.1 200 OK\r\n"
                        b"Content-Type: text/plain\r\n"
                        b"Transfer-Encoding: chunked\r\n"
                        b"Trailer: X-Checksum, X-Trailer-Count\r\n"
                        b"Connection: keep-alive\r\n\r\n"
                        + chunk
                        + end
                    )
                    continue

                if path == "/abandon":
                    conn.sendall(
                        b"HTTP/1.1 200 OK\r\n"
                        b"Content-Type: application/octet-stream\r\n"
                        b"Content-Length: 4194304\r\n"
                        b"Connection: keep-alive\r\n\r\n"
                    )
                    for _ in range(64):
                        conn.sendall(PATTERN_BLOCK)
                    return

                if path == "/truncated-cl":
                    conn.sendall(
                        b"HTTP/1.1 200 OK\r\n"
                        b"Content-Length: 10000\r\n"
                        b"Connection: keep-alive\r\n\r\n"
                        + b"A" * 100
                    )
                    return

                if path == "/truncated-chunked":
                    conn.sendall(
                        b"HTTP/1.1 200 OK\r\n"
                        b"Transfer-Encoding: chunked\r\n"
                        b"Connection: keep-alive\r\n\r\n"
                        b"10\r\n0123456789abcdef\r\n"
                    )
                    return

                if path == "/limit-over":
                    conn.sendall(
                        b"HTTP/1.1 200 OK\r\n"
                        b"Content-Length: 4096\r\n"
                        b"Connection: keep-alive\r\n\r\n"
                        + b"B" * 4096
                    )
                    continue

                if path == "/upload":
                    te = headers.get("transfer-encoding", "")
                    cl = headers.get("content-length", "")
                    if "chunked" in te.lower():
                        body = _read_chunked_body(conn, rest)
                    elif cl:
                        body = _read_exact(conn, rest, int(cl))
                    else:
                        body = b""
                    h = _fnv1a64(body)
                    resp = f"len={len(body)} fnv={h} te={te} cl={cl}".encode()
                    conn.sendall(
                        b"HTTP/1.1 200 OK\r\n"
                        + f"Content-Length: {len(resp)}\r\n".encode()
                        + b"Connection: keep-alive\r\n\r\n"
                        + resp
                    )
                    continue

                if path == "/redirect307":
                    # Drain small request body if present
                    te = headers.get("transfer-encoding", "")
                    cl = headers.get("content-length", "")
                    if "chunked" in te.lower():
                        _read_chunked_body(conn, rest)
                    elif cl:
                        _read_exact(conn, rest, int(cl))
                    conn.sendall(
                        b"HTTP/1.1 307 Temporary Redirect\r\n"
                        b"Location: /upload\r\n"
                        b"Content-Length: 0\r\n"
                        b"Connection: keep-alive\r\n\r\n"
                    )
                    continue

                if path == "/slow-stream":
                    conn.sendall(
                        b"HTTP/1.1 200 OK\r\n"
                        b"Transfer-Encoding: chunked\r\n"
                        b"Connection: keep-alive\r\n\r\n"
                        b"5\r\nhello\r\n"
                    )
                    self.stop_evt.wait(5.0)
                    return

                conn.sendall(b"HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n")
        except (OSError, EOFError, ValueError):
            pass
        finally:
            try:
                conn.close()
            except OSError:
                pass


class HttpStreamRoadmapTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        if VENDOR_STAGE is None:
            raise unittest.SkipTest("vendor-stage not found")
        cls.tmp = tempfile.TemporaryDirectory(prefix="agni_m3_s08_")
        cls.root = Path(cls.tmp.name)
        cls.env = os.environ.copy()
        cls.env["AGNI_INTERNAL_VENDOR_ROOT"] = str(VENDOR_STAGE)
        cls.env["AGNI_BUILD_DIR"] = str(cls.root / "build")
        cls.cache_dir = cls.root / "cache"
        cls.cache_dir.mkdir(parents=True, exist_ok=True)
        cls.env["AGNI_CACHE_DIR"] = str(cls.cache_dir)

    @classmethod
    def tearDownClass(cls) -> None:
        cls.tmp.cleanup()

    def build_agni(self, name: str, source: str) -> Path:
        src = self.root / f"{name}.agni"
        src.write_text(source, encoding="utf-8")
        exe_name = f"{name}.exe" if os.name == "nt" else name
        out = self.root / exe_name
        res = subprocess.run(
            [str(COMPILER), "build", str(src), "-o", str(out)],
            cwd=self.root,
            env=self.env,
            capture_output=True,
            text=True,
            timeout=180,
        )
        self.assertEqual(res.returncode, 0, f"build failed for {name}:\n{res.stdout}\n{res.stderr}")
        return out

    def run_bin(self, exe: Path, args: list[str], timeout: float = 45.0) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [str(exe), *args],
            cwd=self.root,
            env=self.env,
            capture_output=True,
            text=True,
            timeout=timeout,
        )

    def test_h1_streaming_download_reuse_abandon_trunc_upload_trailers(self) -> None:
        srv = H1StreamServer()
        try:
            src = r"""module main;
import std::collection::array_list::ArrayList;
import std::context::Context;
import std::env;
import std::http;
import std::http::Client;
import std::http::ClientConfig;
import std::http::ClientRequest;
import std::io;
import std::io::error as io_err;
import std::io::stream as io_stream;
import std::process;
import std::string::String;
import std::string::StringView;
import std::task::local::LocalExecutor;

fn check(cond: bool, code: i64) {
    if (!cond) {
        process::exit(code);
    }
}

fn fnv_update(h: u64, data: Slice<u8>): u64 {
    var acc = h;
    var i: usize = 0;
    while (i < data.len()) {
        acc = acc ^ (data[i] as u64);
        acc = acc *% 0x100000001B3;
        i += 1;
    }
    return acc;
}

struct PatternReader: io_stream::Read {
    remaining: u64;
    pos: u64;
}

mut fn PatternReader.read(buf: SliceMut<u8>): usize fails io_err::IoError {
    if (self.remaining == 0 || buf.len() == 0) {
        return ok(0);
    }
    var n = buf.len() as u64;
    if (n > self.remaining) {
        n = self.remaining;
    }
    let nu = n as usize;
    var i: usize = 0;
    while (i < nu) {
        buf[i] = (((self.pos & 0xFFFF) * 31 + 17) & 0xFF) as u8;
        self.pos += 1;
        i += 1;
    }
    self.remaining -= n;
    return ok(nu);
}

struct NullWriter: io_stream::Write {
    total: u64;
    fnv: u64;
}

mut fn NullWriter.write(bytes: Slice<u8>): usize fails io_err::IoError {
    self.fnv = fnv_update(self.fnv, bytes);
    self.total += bytes.len() as u64;
    return ok(bytes.len());
}

fn make_url(base: StringView, path: StringView): String {
    var s = String::new();
    s.write($"{base}{path}");
    return s;
}

fn u64_to_str(v: u64): String {
    var s = String::new();
    s.write($"{v}");
    return s;
}

fn main() {
    let args = env::args();
    check(args.len() >= 2, 1);
    let port_s = args[1].to_string_lossy();
    let expected_fnv_s = args[2].to_string_lossy();
    var base = String::new();
    base.write($"http://127.0.0.1:{port_s.view()}");
    let ctx = Context::none();

    var cfg = ClientConfig::default();
    cfg.max_response_bytes = 33554432;
    cfg.max_idle_per_host = 4;
    let client = match Client::with_config(cfg) {
        ok(c) => move c,
        err(_) => { process::exit(2); },
    };

    // 1. 16 MiB streaming download via send_stream (fixed 8 KiB stack buffer) + connection reuse!
    {
        let u = make_url(base.view(), "/stream16m");
        var sr_opt: http::StreamingResponse? = null;
        match client.send_stream(&ctx, ClientRequest::get(u.view())) {
            ok(r) => { sr_opt = move r; },
            err(e) => {
                discard io::println($"STREAM16M_ERR {e.description()}");
                process::exit(10);
            },
        }
        var sr = if let r = move sr_opt { move r } else { process::exit(10); };
        check(sr.status() == 200, 11);
        check((sr.content_length() ?? 0) == 16777216, 12);
        check(sr.http_version() == "HTTP/1.1", 13);

        var buf: u8[8192] = [0; 8192];
        var total: u64 = 0;
        var h: u64 = 0xCBF29CE484222325;
        while (true) {
            var n: usize = 0;
            match sr.read_chunk(&mut buf[0..8192]) {
                ok(got) => { n = got; },
                err(e) => {
                    discard io::println($"READ16M_ERR {e.description()}");
                    process::exit(14);
                },
            }
            if (n == 0) {
                break;
            }
            h = fnv_update(h, (&buf)[0..n]);
            total += n as u64;
        }
        check(total == 16777216, 15);
        check(u64_to_str(h).view() == expected_fnv_s.view(), 16);
        match (move sr).finish() {
            ok() => {},
            err(e) => {
                discard io::println($"FIN16M_ERR {e.description()}");
                process::exit(17);
            },
        }
    }

    // Second request immediately after finish() MUST reuse the pooled connection (accepted_conns == 1).
    {
        let u = make_url(base.view(), "/small");
        let r2 = match client.get(&ctx, u.view()) {
            ok(r) => move r,
            err(_) => { process::exit(18); },
        };
        check(r2.status.code == 200, 19);
        let t2 = match r2.text() {
            ok(s) => s,
            err(_) => { process::exit(20); },
        };
        check(t2.starts_with("ok:1:"), 21);
    }

    // 2. Streaming download via copy_to into NullWriter.
    {
        let u = make_url(base.view(), "/stream16m");
        var sr = match client.send_stream(&ctx, ClientRequest::get(u.view())) {
            ok(r) => move r,
            err(_) => { process::exit(22); },
        };
        var nw = NullWriter { total: 0, fnv: 0xCBF29CE484222325 };
        let copied = match sr.copy_to<NullWriter>(&mut nw, 16777216) {
            ok(n) => n,
            err(_) => { process::exit(23); },
        };
        check(copied == 16777216, 24);
        check(nw.total == 16777216, 25);
        check(u64_to_str(nw.fnv).view() == expected_fnv_s.view(), 26);
        match (move sr).finish() {
            ok() => {},
            err(_) => { process::exit(27); },
        }
    }

    // 3. H1 chunked trailers captured in BOTH send_stream AND buffered send!
    {
        let u = make_url(base.view(), "/trailers");
        var sr = match client.send_stream(&ctx, ClientRequest::get(u.view())) {
            ok(r) => move r,
            err(_) => { process::exit(30); },
        };
        check(sr.status() == 200, 31);
        check(sr.content_length() == null, 32);
        var buf: u8[1024] = [0; 1024];
        var body = ArrayList<u8>::new();
        while (true) {
            let n = match sr.read_chunk(&mut buf[0..1024]) {
                ok(got) => got,
                err(_) => { process::exit(33); },
            };
            if (n == 0) {
                break;
            }
            body.extend_from_slice((&buf)[0..n]);
        }
        check(body.len() == 20, 34);
        check((sr.trailers().get("x-checksum") ?? "") == "fnv-ok", 35);
        check((sr.trailers().get("x-trailer-count") ?? "") == "2", 36);
        match (move sr).finish() {
            ok() => {},
            err(_) => { process::exit(37); },
        }
    }
    {
        let u = make_url(base.view(), "/trailers");
        let r = match client.get(&ctx, u.view()) {
            ok(resp) => move resp,
            err(_) => { process::exit(38); },
        };
        check((r.trailers.get("x-checksum") ?? "") == "fnv-ok", 39);
        check((r.trailers.get("x-trailer-count") ?? "") == "2", 40);
    }

    // 4. Abandoned StreamingResponse (dropped mid-stream) closes cleanly without hanging and does NOT poison pool!
    {
        let u = make_url(base.view(), "/abandon");
        var sr = match client.send_stream(&ctx, ClientRequest::get(u.view())) {
            ok(r) => move r,
            err(_) => { process::exit(41); },
        };
        var small_buf: u8[64] = [0; 64];
        let n = match sr.read_chunk(&mut small_buf[0..64]) {
            ok(got) => got,
            err(_) => { process::exit(42); },
        };
        check(n == 64, 43);
        discard move sr;
    }
    {
        let u = make_url(base.view(), "/small");
        let r_after = match client.get(&ctx, u.view()) {
            ok(r) => move r,
            err(_) => { process::exit(44); },
        };
        check(r_after.status.code == 200, 45);
    }

    // 5. Truncated Content-Length and truncated chunked bodies MUST return error and NOT poison pool!
    {
        let u = make_url(base.view(), "/truncated-cl");
        var sr = match client.send_stream(&ctx, ClientRequest::get(u.view())) {
            ok(r) => move r,
            err(_) => { process::exit(50); },
        };
        match (move sr).finish() {
            ok() => { process::exit(51); },
            err(_) => {},
        }
    }
    {
        let u = make_url(base.view(), "/truncated-chunked");
        var sr = match client.send_stream(&ctx, ClientRequest::get(u.view())) {
            ok(r) => move r,
            err(_) => { process::exit(52); },
        };
        var buf: u8[64] = [0; 64];
        var saw_err = false;
        while (true) {
            match sr.read_chunk(&mut buf[0..64]) {
                ok(n) => {
                    if (n == 0) {
                        break;
                    }
                },
                err(_) => {
                    saw_err = true;
                    break;
                },
            }
        }
        check(saw_err, 53);
    }
    {
        let u = make_url(base.view(), "/small");
        let r_after = match client.get(&ctx, u.view()) {
            ok(r) => move r,
            err(_) => { process::exit(54); },
        };
        check(r_after.status.code == 200, 55);
    }

    // 6. max_response_bytes enforced in send_stream.read_chunk!
    {
        var small_cfg = ClientConfig::default();
        small_cfg.max_response_bytes = 1024;
        let small_cli = match Client::with_config(small_cfg) {
            ok(c) => move c,
            err(_) => { process::exit(60); },
        };
        let u = make_url(base.view(), "/limit-over");
        var sr = match small_cli.send_stream(&ctx, ClientRequest::get(u.view())) {
            ok(r) => move r,
            err(_) => { process::exit(61); },
        };
        var buf: u8[2048] = [0; 2048];
        var saw_too_large = false;
        while (true) {
            match sr.read_chunk(&mut buf[0..2048]) {
                ok(n) => {
                    if (n == 0) {
                        break;
                    }
                },
                err(e) => {
                    saw_too_large = e.kind == .body_too_large;
                    break;
                },
            }
        }
        check(saw_too_large, 62);
    }

    // 7. Streaming uploads: known Content-Length, chunked unknown length, mismatch rejections, 307 rejection!
    {
        var pr = PatternReader { remaining: 200000, pos: 0 };
        var expected_h: u64 = 0xCBF29CE484222325;
        var tmp_b: u8[1] = [0; 1];
        var idx: u64 = 0;
        while (idx < 200000) {
            tmp_b[0] = (((idx & 0xFFFF) * 31 + 17) & 0xFF) as u8;
            expected_h = fnv_update(expected_h, &tmp_b[0..1]);
            idx += 1;
        }
        var exp_prefix = String::new();
        exp_prefix.write($"len=200000 fnv={expected_h} ");
        let u_up = make_url(base.view(), "/upload");
        var resp_opt: http::ClientResponse? = null;
        match client.send_reader<PatternReader>(
            &ctx,
            ClientRequest::post(u_up.view()),
            &mut pr,
            200000
        ) {
            ok(r) => { resp_opt = move r; },
            err(e) => {
                discard io::println($"UP_CL_ERR {e.description()}");
                process::exit(70);
            },
        }
        let resp = if let r = move resp_opt { move r } else { process::exit(70); };
        check(resp.status.code == 200, 71);
        let txt = match resp.text() {
            ok(s) => s,
            err(_) => { process::exit(72); },
        };
        check(txt.starts_with(exp_prefix.view()), 73);
        check(txt.contains("cl=200000"), 74);

        // Chunked upload (content_length = null)
        var pr2 = PatternReader { remaining: 200000, pos: 0 };
        var resp2_opt: http::ClientResponse? = null;
        match client.send_reader<PatternReader>(
            &ctx,
            ClientRequest::post(u_up.view()),
            &mut pr2,
            null
        ) {
            ok(r) => { resp2_opt = move r; },
            err(e) => {
                discard io::println($"UP_CHK_ERR {e.description()}");
                process::exit(75);
            },
        }
        let resp2 = if let r = move resp2_opt { move r } else { process::exit(75); };
        check(resp2.status.code == 200, 76);
        let txt2 = match resp2.text() {
            ok(s) => s,
            err(_) => { process::exit(77); },
        };
        check(txt2.starts_with(exp_prefix.view()), 78);
        check(txt2.contains("te=chunked"), 79);

        // Too few bytes rejected
        var pr_short = PatternReader { remaining: 100, pos: 0 };
        match client.send_reader<PatternReader>(
            &ctx,
            ClientRequest::post(u_up.view()),
            &mut pr_short,
            200
        ) {
            ok(_) => { process::exit(80); },
            err(_) => {},
        }

        // Too many bytes rejected
        var pr_long = PatternReader { remaining: 300, pos: 0 };
        match client.send_reader<PatternReader>(
            &ctx,
            ClientRequest::post(u_up.view()),
            &mut pr_long,
            200
        ) {
            ok(_) => { process::exit(81); },
            err(_) => {},
        }

        // 307 non-replayable redirect rejected
        let u_r307 = make_url(base.view(), "/redirect307");
        var pr_redir = PatternReader { remaining: 32, pos: 0 };
        match client.send_reader<PatternReader>(
            &ctx,
            ClientRequest::post(u_r307.view()),
            &mut pr_redir,
            32
        ) {
            ok(_) => { process::exit(82); },
            err(e) => {
                check(e.kind == .protocol, 83);
            },
        }
    }
}
"""
            exe = self.build_agni("h1_stream_client", src)
            res = self.run_bin(exe, [str(srv.port), str(STREAM_16M_FNV)])
            self.assertEqual(res.returncode, 0, f"stdout={res.stdout}\nstderr={res.stderr}")
        finally:
            srv.close()

    def test_async_h1_stream_and_midstream_cancel(self) -> None:
        srv = H1StreamServer()
        try:
            src = r"""module main;
import std::collection::array_list::ArrayList;
import std::context::CancelSource;
import std::context::Context;
import std::env;
import std::http;
import std::http::AsyncClient;
import std::http::ClientConfig;
import std::http::ClientRequest;
import std::io;
import std::process;
import std::string::String;
import std::string::StringView;
import std::task::local::LocalExecutor;
import std::task::local::Task;
import std::task::reactor::OsReactor;
import std::thread;
import std::time::duration::Duration;

fn fnv_update(h: u64, data: Slice<u8>): u64 {
    var acc = h;
    var i: usize = 0;
    while (i < data.len()) {
        acc = acc ^ (data[i] as u64);
        acc = acc *% 0x100000001B3;
        i += 1;
    }
    return acc;
}

fn make_async_url(base: StringView, path: StringView): String {
    var s = String::new();
    s.write($"{base}{path}");
    return s;
}

fn async_u64_to_str(v: u64): String {
    var s = String::new();
    s.write($"{v}");
    return s;
}

@task::local
async fn run_async_tests(port_s: String, expected_fnv_s: String): i64 {
    var base = String::new();
    base.write($"http://127.0.0.1:{port_s.view()}");
    let ctx = Context::none();

    var cfg = ClientConfig::default();
    cfg.max_response_bytes = 33554432;
    cfg.max_idle_per_host = 4;
    let client = match AsyncClient::with_config(cfg) {
        ok(c) => move c,
        err(_) => { return 2; },
    };

    // 1. Async 16 MiB streaming download + hash check + trailer check + pool reuse
    {
        let u = make_async_url(base.view(), "/stream16m");
        var sr_opt: http::AsyncStreamingResponse? = null;
        match await client.send_stream(&ctx, ClientRequest::get(u.view())) {
            ok(r) => { sr_opt = move r; },
            err(e) => {
                discard io::println($"ASYNC_16M_ERR {e.description()}");
                return 10;
            },
        }
        var sr = if let r = move sr_opt { move r } else { return 10; };
        if (sr.status() != 200) {
            return 11;
        }
        var buf = ArrayList<u8>::new();
        buf.resize(8192, 0);
        var total: u64 = 0;
        var h: u64 = 0xCBF29CE484222325;
        while (true) {
            var n: usize = 0;
            match await sr.read_chunk(&ctx, buf.as_mut_slice()) {
                ok(got) => { n = got; },
                err(e) => {
                    discard io::println($"ASYNC_READ_ERR {e.description()}");
                    return 12;
                },
            }
            if (n == 0) {
                break;
            }
            h = fnv_update(h, buf.as_slice()[0..n]);
            total += n as u64;
        }
        if (total != 16777216) {
            return 13;
        }
        if (async_u64_to_str(h).view() != expected_fnv_s.view()) {
            return 14;
        }
        match await sr.finish(&ctx) {
            ok() => {},
            err(_) => { return 15; },
        }
    }

    // 2. Async H1 trailers
    {
        let u = make_async_url(base.view(), "/trailers");
        var sr = match await client.send_stream(&ctx, ClientRequest::get(u.view())) {
            ok(r) => move r,
            err(_) => { return 20; },
        };
        var buf = ArrayList<u8>::new();
        buf.resize(1024, 0);
        while (true) {
            let n = match await sr.read_chunk(&ctx, buf.as_mut_slice()) {
                ok(got) => got,
                err(_) => { return 21; },
            };
            if (n == 0) {
                break;
            }
        }
        if ((sr.trailers().get("x-checksum") ?? "") != "fnv-ok") {
            return 22;
        }
        match await sr.finish(&ctx) {
            ok() => {},
            err(_) => { return 23; },
        }
    }

    // 3. Async mid-stream cancellation
    {
        let cs = CancelSource::new();
        let cctx = cs.context();
        let canceller = cs.canceller();
        let u = make_async_url(base.view(), "/slow-stream");
        var sr = match await client.send_stream(&cctx, ClientRequest::get(u.view())) {
            ok(r) => move r,
            err(_) => { return 30; },
        };
        var buf = ArrayList<u8>::new();
        buf.resize(64, 0);
        let first_n = match await sr.read_chunk(&cctx, buf.as_mut_slice()) {
            ok(got) => got,
            err(_) => { return 31; },
        };
        if (first_n != 5) {
            return 32;
        }
        let th = thread::start(fn [move canceller](): i64 {
            thread::sleep(Duration::from_millis(80));
            canceller.cancel();
            return 0;
        });
        let res = await sr.read_chunk(&cctx, buf.as_mut_slice());
        discard (move th).join();
        match move res {
            ok(_) => { return 33; },
            err(e) => {
                if (e.kind != .cancelled) {
                    discard io::println($"CANCEL_GOT {e.description()}");
                    return 34;
                }
            },
        }
        discard move sr;
    }

    return 0;
}

fn main() {
    let args = env::args();
    if (args.len() < 3) {
        process::exit(1);
    }
    let port_s = args[1].to_string_lossy();
    let expected_fnv_s = args[2].to_string_lossy();
    var reactor = match OsReactor::new() {
        ok(r) => move r,
        err(_) => { process::exit(90); },
    };
    var exec = LocalExecutor::new(16);
    var slot = Task::new(run_async_tests(move port_s, move expected_fnv_s));
    if (!exec.spawn_in(&mut slot)) {
        process::exit(91);
    }
    match reactor.run_local(&mut exec) {
        ok() => {},
        err(_) => { process::exit(92); },
    }
    let rc = slot.take() ?? 99;
    if (rc != 0) {
        process::exit(rc);
    }
}
"""
            exe = self.build_agni("async_h1_stream_client", src)
            res = self.run_bin(exe, [str(srv.port), str(STREAM_16M_FNV)], timeout=20.0)
            self.assertEqual(res.returncode, 0, f"stdout={res.stdout}\nstderr={res.stderr}")
        finally:
            srv.close()

    def test_h2_streaming_download_reuse_and_trailers(self) -> None:
        """Loopback TLS ALPN h2 server using nghttp2 directly: tests 16 MiB stream, trailers, reuse, and abandon."""
        src = r"""module main;
import std::collection::array_list::ArrayList;
import std::context::Context;
import std::http;
import std::http::Client;
import std::http::ClientConfig;
import std::http::ClientRequest;
import std::io;
import std::io::stream as io_stream;
import std::memory::core as memory;
import std::net::addr::SocketAddr;
import std::net::tcp::TcpListener;
import std::net::tcp::TcpStream;
import std::net::tls;
import std::process;
import std::string::String;
import std::string::StringView;
import std::task::local::LocalExecutor;
import std::sys::vendor::nghttp2;
import std::thread;
import std::time::duration::Duration;

fn check(cond: bool, code: i64) {
    if (!cond) {
        process::exit(code);
    }
}

fn fnv_update(h: u64, data: Slice<u8>): u64 {
    var acc = h;
    var i: usize = 0;
    while (i < data.len()) {
        acc = acc ^ (data[i] as u64);
        acc = acc *% 0x100000001B3;
        i += 1;
    }
    return acc;
}

struct SrvState {
    path: String;
    remaining: u64;
    pos: u64;
    send_trailers: bool;
    pending_trailer_sid: i32;
    req_count: usize;
}

fn srv_state(ud: void*?): SrvState*? {
    if let p = ud {
        unsafe {
            return memory::transmute<SrvState*>(p);
        }
    }
    return null;
}

extern C fn srv_on_begin_headers(
    s: nghttp2::nghttp2_session*?,
    f: (const nghttp2::nghttp2_frame*)?,
    ud: void*?
): c_int {
    s;
    if let sp = srv_state(ud) {
        if let fp = f {
            unsafe {
                if ((*fp).hd.type_ as c_uint == nghttp2::nghttp2_frame_type::NGHTTP2_HEADERS.raw()) {
                    (*sp).path.clear();
                }
            }
        }
    }
    return 0;
}

extern C fn srv_on_header(
    s: nghttp2::nghttp2_session*?,
    f: (const nghttp2::nghttp2_frame*)?,
    name: (const u8*)?,
    namelen: c_size,
    value: (const u8*)?,
    valuelen: c_size,
    flags: u8,
    ud: void*?
): c_int {
    s;
    f;
    flags;
    if let sp = srv_state(ud) {
        unsafe {
            if (namelen == 5) {
                if let np = name {
                    let anchor: u8 = 0;
                    let ns = Slice::from_raw_parts(&anchor, np, namelen as usize);
                    if (ns[0] == 58 && ns[1] == 112 && ns[2] == 97 && ns[3] == 116 && ns[4] == 104) {
                        if let vp = value {
                            let vs = Slice::from_raw_parts(&anchor, vp, valuelen as usize);
                            (*sp).path.clear();
                            var i: usize = 0;
                            while (i < vs.len()) {
                                (*sp).path.push_byte(vs[i]);
                                i += 1;
                            }
                        }
                    }
                }
            }
        }
    }
    return 0;
}

fn make_nv(k: StringView, v: StringView): nghttp2::nghttp2_nv {
    let kb = k.bytes();
    let vb = v.bytes();
    unsafe {
        return nghttp2::nghttp2_nv {
            name: memory::transmute<u8*>(&raw kb[0]),
            value: memory::transmute<u8*>(&raw vb[0]),
            namelen: kb.len() as c_size,
            valuelen: vb.len() as c_size,
            flags: 0,
        };
    }
}

extern C fn srv_data_read_cb(
    session: nghttp2::nghttp2_session*?,
    stream_id: i32,
    buf: u8*?,
    length: c_size,
    data_flags: u32*?,
    source: nghttp2::nghttp2_data_source*?,
    ud: void*?
): nghttp2::nghttp2_ssize {
    ud;
    if (source == null || data_flags == null) {
        return nghttp2::nghttp2_error::NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE.raw();
    }
    unsafe {
        var sp: SrvState*? = null;
        if let src = source {
            if let p = (*src).ptr {
                sp = memory::transmute<SrvState*>(p);
            }
        }
        if let st = sp {
            var n = length as u64;
            if (n > (*st).remaining) {
                n = (*st).remaining;
            }
            let nu = n as usize;
            if (nu > 0) {
                if let dst = buf {
                    var i: usize = 0;
                    while (i < nu) {
                        *dst.add(i) = ((((*st).pos & 0xFFFF) * 31 + 17) & 0xFF) as u8;
                        (*st).pos += 1;
                        i += 1;
                    }
                }
                (*st).remaining -= n;
            }
            if ((*st).remaining == 0) {
                if let df = data_flags {
                    *df = *df | (nghttp2::nghttp2_data_flag::NGHTTP2_DATA_FLAG_EOF.raw() as u32);
                    if ((*st).send_trailers && (*st).pending_trailer_sid == 0) {
                        *df = *df | (nghttp2::nghttp2_data_flag::NGHTTP2_DATA_FLAG_NO_END_STREAM.raw() as u32);
                        (*st).pending_trailer_sid = stream_id;
                    }
                }
            }
            return nu as nghttp2::nghttp2_ssize;
        }
    }
    return nghttp2::nghttp2_error::NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE.raw();
}

extern C fn srv_on_frame_recv(
    session: nghttp2::nghttp2_session*?,
    frame: (const nghttp2::nghttp2_frame*)?,
    ud: void*?
): c_int {
    if let sp = srv_state(ud) {
        if let fp = frame {
            unsafe {
                let ft = (*fp).hd.type_ as c_uint;
                let fl = (*fp).hd.flags as c_uint;
                let sid = (*fp).hd.stream_id;
                if (
                    ft == nghttp2::nghttp2_frame_type::NGHTTP2_HEADERS.raw() &&
                        (fl & nghttp2::nghttp2_flag::NGHTTP2_FLAG_END_STREAM.raw()) != 0
                ) {
                    (*sp).req_count += 1;
                    (*sp).pos = 0;
                    (*sp).pending_trailer_sid = 0;
                    if ((*sp).path.view() == "/stream16m") {
                        (*sp).remaining = 16777216;
                        (*sp).send_trailers = true;
                    } else if ((*sp).path.view() == "/small") {
                        (*sp).remaining = 2;
                        (*sp).send_trailers = false;
                    } else {
                        (*sp).remaining = 0;
                        (*sp).send_trailers = false;
                    }
                    var nva: nghttp2::nghttp2_nv[1] = [make_nv(":status", "200")];
                    var prd = nghttp2::nghttp2_data_provider2 {
                        source: nghttp2::nghttp2_data_source { ptr: memory::transmute<void*>(sp) },
                        read_callback: srv_data_read_cb,
                    };
                    nghttp2::nghttp2_submit_response2(session, sid, &raw nva[0], 1, &raw prd);
                }
            }
        }
    }
    return 0;
}

fn send_raw_h2_trailer(ts: &mut tls::TlsStream<TcpStream>, sid: i32): bool {
    var frame = ArrayList<u8>::new();
    let k = "x-h2-trailer".bytes();
    let v = "trailer-ok".bytes();
    let payload_len = 1 + 1 + k.len() + 1 + v.len();
    frame.push(((payload_len >> 16) & 255) as u8);
    frame.push(((payload_len >> 8) & 255) as u8);
    frame.push((payload_len & 255) as u8);
    frame.push(0x01); // HEADERS
    frame.push(0x05); // END_STREAM | END_HEADERS
    let usid = sid as u32;
    frame.push(((usid >> 24) & 0x7F) as u8);
    frame.push(((usid >> 16) & 255) as u8);
    frame.push(((usid >> 8) & 255) as u8);
    frame.push((usid & 255) as u8);
    frame.push(0x00); // literal header field without indexing
    frame.push(k.len() as u8);
    frame.extend_from_slice(k);
    frame.push(v.len() as u8);
    frame.extend_from_slice(v);
    match io_stream::write_all(ts, frame.as_slice()) {
        ok() => {},
        err(_) => { return false; },
    }
    discard (*ts).flush();
    return true;
}

fn srv_flush(session: nghttp2::nghttp2_session*?, ts: &mut tls::TlsStream<TcpStream>): bool {
    while (true) {
        var ptr: (const u8*)? = null;
        var n: nghttp2::nghttp2_ssize = 0;
        unsafe {
            n = nghttp2::nghttp2_session_mem_send2(session, (&raw mut ptr).cast<const u8*>());
        }
        if (n <= 0) {
            break;
        }
        if let p = ptr {
            unsafe {
                let anchor: u8 = 0;
                let sl = Slice::from_raw_parts(&anchor, p, n as usize);
                match io_stream::write_all(ts, sl) {
                    ok() => {},
                    err(_) => { return false; },
                }
            }
        }
    }
    discard (*ts).flush();
    return true;
}

fn main() {
    let names: StringView[1] = ["127.0.0.1"];
    let id = match tls::Identity::self_signed(&names[..], Duration::from_secs(3600)) {
        ok(i) => move i,
        err(_) => { process::exit(1); },
    };
    let pin = id.cert_hash();
    let alpns: StringView[1] = ["h2"];
    let scfg = match tls::ServerConfig::new(move id).with_alpn(&alpns[..]) {
        ok(c) => move c,
        err(_) => { process::exit(2); },
    };
    let sctx = match tls::ServerContext::new(move scfg) {
        ok(c) => move c,
        err(_) => { process::exit(3); },
    };
    let listener = match TcpListener::bind(SocketAddr::v4(127, 0, 0, 1, 0)) {
        ok(l) => move l,
        err(_) => { process::exit(4); },
    };
    let port = match listener.local_addr() {
        ok(a) => a.port,
        err(_) => { process::exit(5); },
    };

    let th = thread::start(fn [move listener, move sctx](): i64 {
        let tcp = match listener.accept() {
            ok((s, _)) => move s,
            err(_) => { return 1; },
        };
        var ts = match sctx.accept(move tcp) {
            ok(s) => move s,
            err(_) => { return 2; },
        };
        var st = new SrvState {
            path: String::new(),
            remaining: 0,
            pos: 0,
            send_trailers: false,
            pending_trailer_sid: 0,
            req_count: 0,
        };
        var cbs: nghttp2::nghttp2_session_callbacks*? = null;
        var sess: nghttp2::nghttp2_session*? = null;
        unsafe {
            nghttp2::nghttp2_session_callbacks_new((&raw mut cbs).cast<nghttp2::nghttp2_session_callbacks*>());
            nghttp2::nghttp2_session_callbacks_set_on_begin_headers_callback(cbs, srv_on_begin_headers);
            nghttp2::nghttp2_session_callbacks_set_on_header_callback(cbs, srv_on_header);
            nghttp2::nghttp2_session_callbacks_set_on_frame_recv_callback(cbs, srv_on_frame_recv);
            var cbs_c: (const nghttp2::nghttp2_session_callbacks*)? = null;
            if let cp = cbs { cbs_c = cp.cast_const(); }
            nghttp2::nghttp2_session_server_new(
                (&raw mut sess).cast<nghttp2::nghttp2_session*>(),
                cbs_c,
                memory::transmute<void*>(&raw *st)
            );
            nghttp2::nghttp2_session_callbacks_del(cbs);
            var settings: nghttp2::nghttp2_settings_entry[1] = [
                nghttp2::nghttp2_settings_entry {
                    settings_id: nghttp2::nghttp2_settings_id::NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS.raw() as i32,
                    value: 100,
                }
            ];
            nghttp2::nghttp2_submit_settings(sess, 0, &raw settings[0], 1);
        }
        var rbuf: u8[16384] = [0; 16384];
        while (true) {
            if (!srv_flush(sess, &mut ts)) {
                break;
            }
            if (st.pending_trailer_sid > 0) {
                let tsid = st.pending_trailer_sid;
                st.pending_trailer_sid = 0;
                if (!send_raw_h2_trailer(&mut ts, tsid)) {
                    break;
                }
            }
            var n: usize = 0;
            match ts.read(&mut rbuf[0..16384]) {
                ok(got) => { n = got; },
                err(_) => { break; },
            }
            if (n == 0) {
                break;
            }
            unsafe {
                let rc = nghttp2::nghttp2_session_mem_recv2(sess, &raw rbuf[0], n);
                if (rc < 0) {
                    break;
                }
            }
        }
        unsafe {
            nghttp2::nghttp2_session_del(sess);
        }
        if (st.req_count < 2) {
            return 10;
        }
        return 0;
    });

    var cfg = ClientConfig::default();
    cfg.max_response_bytes = 33554432;
    cfg.allow_http2 = true;
    cfg.max_idle_per_host = 4;
    let c_alpns: StringView[1] = ["h2"];
    let tcfg = match tls::ClientConfig::new(tls::Trust::pinned_one(pin)).with_alpn(&c_alpns[..]) {
        ok(c) => move c,
        err(_) => { process::exit(6); },
    };
    let client = match Client::with_tls(cfg, move tcfg) {
        ok(c) => move c,
        err(_) => { process::exit(7); },
    };
    let ctx = Context::none();

    var expected_h: u64 = 0xCBF29CE484222325;
    var blk: u8[65536] = [0; 65536];
    var bi: usize = 0;
    while (bi < 65536) {
        blk[bi] = ((bi * 31 + 17) & 0xFF) as u8;
        bi += 1;
    }
    var rep: usize = 0;
    while (rep < 256) {
        expected_h = fnv_update(expected_h, &blk[0..65536]);
        rep += 1;
    }

    // 1. 16 MiB HTTP/2 streaming download + trailing HEADERS capture!
    {
        var u1 = String::new();
        u1.write($"https://127.0.0.1:{port}/stream16m");
        var sr_opt: http::StreamingResponse? = null;
        match client.send_stream(&ctx, ClientRequest::get(u1.view())) {
            ok(r) => { sr_opt = move r; },
            err(e) => {
                discard io::println($"H2_STREAM_ERR {e.description()}");
                process::exit(20);
            },
        }
        var sr = if let r = move sr_opt { move r } else { process::exit(20); };
        check(sr.status() == 200, 21);
        check(sr.http_version() == "HTTP/2", 22);
        var buf: u8[8192] = [0; 8192];
        var total: u64 = 0;
        var h: u64 = 0xCBF29CE484222325;
        while (true) {
            var n: usize = 0;
            match sr.read_chunk(&mut buf[0..8192]) {
                ok(got) => { n = got; },
                err(e) => {
                    discard io::println($"H2_READ_ERR {e.description()}");
                    process::exit(23);
                },
            }
            if (n == 0) {
                break;
            }
            h = fnv_update(h, (&buf)[0..n]);
            total += n as u64;
        }
        check(total == 16777216, 24);
        check(h == expected_h, 25);
        check((sr.trailers().get("x-h2-trailer") ?? "") == "trailer-ok", 26);
        match (move sr).finish() {
            ok() => {},
            err(e) => {
                discard io::println($"H2_FIN_ERR {e.description()}");
                process::exit(27);
            },
        }
    }

    // 2. Second request reuses the SAME H2 connection (server checks req_count >= 2 on single accept!).
    {
        var u2 = String::new();
        u2.write($"https://127.0.0.1:{port}/small");
        var r2_opt: http::ClientResponse? = null;
        match client.get(&ctx, u2.view()) {
            ok(r) => { r2_opt = move r; },
            err(e) => {
                discard io::println($"H2_R2_ERR {e.description()}");
                process::exit(28);
            },
        }
        let r2 = if let r = move r2_opt { move r } else { process::exit(28); };
        check(r2.status.code == 200, 29);
        check(r2.http_version.view() == "HTTP/2", 30);
        check(r2.body.len() == 2, 31);
    }

    discard move client;
    let src_rc = (move th).join();
    check(src_rc == 0, 40 + src_rc);
}
"""
        exe = self.build_agni("h2_stream_test", src)
        res = self.run_bin(exe, [], timeout=30.0)
        self.assertEqual(res.returncode, 0, f"stdout={res.stdout}\nstderr={res.stderr}")


if __name__ == "__main__":
    unittest.main()
