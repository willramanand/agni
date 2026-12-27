"""Standard library HTTP, async server, DNS/UDP, TLS, mTLS, X.509, AEAD, RSA/ECDSA, and PQC integration suite."""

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

def _section_http_core() -> list[tuple[str, type[unittest.TestCase]]]:
    """G5.1 Phase 1 + G3.5 verification tests (debug + release):
1. G3.5 cancel-safe async read (`async_tcp::read` + `shield_for`) & sync H1 plain/TLS WS close(1001) preserving write half.
2. Sans-IO HTTP/1.1 (`std::http::core::h1`: incremental feed, chunked, pipelining, client/server encoders).
3. Sans-IO HTTP/2 (`std::http::core::h2`: loopback nghttp2 client<->server request/streaming/GOAWAY/anti-spoof).
4. Sans-IO WebSocket (`std::http::core::ws`: fragmented UTF-8 split across frames, masking, Close(1001)).
5. `task::spawn_local` on `LocalExecutor` + `OsReactor` (borrow-safe local child + inline fallback + drop cancel).
"""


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


    def find_vendor_stage() -> Path | None:
        cands = [
            AGNI.parent / "vendor-stage",
            REPO / "build-release" / "vendor-stage",
        ]
        if len(REPO.parents) > 1:
            cands.append(REPO.parents[1] / "cairn" / "build-release" / "vendor-stage")
        for cand in cands:
            if cand.is_dir():
                return cand.resolve()
        return None


    SRC = r'''module main;

import std::atomic::Atomic;
import std::collection::array_list::ArrayList;
import std::context::CancelSource;
import std::context::Context;
import std::http;
import std::http::core as http_core;
import std::http::websocket;
import std::io::error::ErrorKind as IoErrorKind;
import std::net::addr::SocketAddr;
import std::net::async_tcp;
import std::net::tcp;
import std::net::tls;
import std::slice;
import std::string::String;
import std::string::StringView;
import std::sync;
import std::task;
import std::task::erased;
import std::task::group::Group;
import std::task::local::LocalExecutor;
import std::task::local::Task;
import std::task::reactor::OsReactor;
import std::task::timer;
import std::thread;
import std::time::duration::Duration;

fn pump_h2_wire(src: &mut http_core::H2SessionCore, dst: &mut http_core::H2SessionCore): usize {
    var out = ArrayList<u8>::new();
    var total: usize = 0;
    while (true) {
        let n = match src.drain_tx(&mut out, http_core::H2_DEFAULT_FLUSH_CAP) {
            ok(k) => k,
            err(_) => {
                assert(false, "h2 drain_tx");
                return total;
            },
        };
        if (n == 0) {
            break;
        }
        total += n;
    }
    if (!out.is_empty()) {
        match dst.feed(out.as_slice()) {
            ok(fed) => {
                assert(fed == out.len(), "h2 feed consumed all bytes");
            },
            err(_) => {
                assert(false, "h2 feed failed");
            },
        }
    }
    return total;
}

fn test_sans_io_h1() {
    let limits = http::ServerLimits::default();
    var srv = http_core::H1ServerCore::new(limits);

    var req_hdrs = http::Headers::new();
    match req_hdrs.append("X-Trace", "abc-123") {
        ok() => {},
        err(_) => { assert(false, "append req header"); },
    }

    var wire_req = ArrayList<u8>::new();
    match http_core::encode_request_head(
        &mut wire_req,
        .post,
        "/submit?k=1",
        "example.test",
        &req_hdrs,
        http_core::HeadOptions { chunked: true, keep_alive: true, .. }
    ) {
        ok() => {},
        err(_) => { assert(false, "encode_request_head"); },
    }
    http_core::encode_chunk_frame(&mut wire_req, "hello ".bytes());
    http_core::encode_chunk_frame(&mut wire_req, "world!".bytes());
    http_core::encode_chunk_end(&mut wire_req);

    // Append a second pipelined GET request immediately behind the first body.
    var get_hdrs = http::Headers::new();
    match http_core::encode_request_head(
        &mut wire_req,
        .get,
        "/next",
        "example.test",
        &get_hdrs,
        http_core::HeadOptions { .. }
    ) {
        ok() => {},
        err(_) => { assert(false, "encode_request_head 2"); },
    }

    // Feed 5 bytes at a time to test incremental header/chunk parsing without sockets.
    let raw = wire_req.as_slice();
    var pos: usize = 0;
    var parsed_head: http::ParsedHead? = null;
    while (pos < raw.len() && parsed_head == null) {
        let end = if (pos + 5 <= raw.len()) { pos + 5 } else { raw.len() };
        srv.feed(raw[pos..end]);
        pos = end;
        match srv.poll_head("127.0.0.1:9000") {
            ok(h) => { parsed_head = move h; },
            err(_) => { assert(false, "srv.poll_head 1"); },
        }
    }
    if let h1 = move parsed_head {
        assert(h1.keep_alive, "h1 keep_alive");
        assert(h1.has_body, "h1 has_body");
        assert(h1.request.method == .post, "h1 method");
        assert(h1.request.uri.path.view() == "/submit", "h1 path");
        assert((h1.request.header("x-trace") ?? "") == "abc-123", "h1 x-trace");
    } else {
        assert(false, "missing h1 parsed head");
    }

    var body = ArrayList<u8>::new();
    var tmp: u8[4] = [0; 4];
    var body_eof = false;
    while (!body_eof) {
        match srv.poll_body_chunk(&mut tmp[..], 4096) {
            ok((n, eof)) => {
                if (n > 0) {
                    body.extend_from_slice((&tmp)[0..n]);
                    continue;
                }
                if (eof) {
                    body_eof = true;
                    break;
                }
            },
            err(_) => { assert(false, "poll_body_chunk"); },
        }
        assert(pos < raw.len(), "expected remaining wire bytes");
        let end = if (pos + 3 <= raw.len()) { pos + 3 } else { raw.len() };
        srv.feed(raw[pos..end]);
        pos = end;
    }
    if (pos < raw.len()) {
        srv.feed(raw[pos..raw.len()]);
    }
    assert(body.as_slice().eq("hello world!".bytes()), "h1 chunked body mismatch");

    // Pipelined second request must parse immediately after reset_for_next.
    srv.reset_for_next();
    match srv.poll_head("127.0.0.1:9000") {
        ok(h2_opt) => {
            if let h2 = move h2_opt {
                assert(!h2.keep_alive, "second req Connection: close");
                assert(!h2.has_body, "second req no body");
                assert(h2.request.uri.path.view() == "/next", "second req path");
            } else {
                assert(false, "missing pipelined second head");
            }
        },
        err(_) => { assert(false, "poll_head pipelined"); },
    }

    // Response encoder -> H1ClientCore decode roundtrip.
    var resp_hdrs = http::Headers::new();
    match resp_hdrs.append("Content-Type", "text/plain") {
        ok() => {},
        err(_) => { assert(false, "append resp hdr"); },
    }
    var wire_resp = ArrayList<u8>::new();
    match http_core::encode_response_head(
        &mut wire_resp,
        http::Status::created(),
        &resp_hdrs,
        http_core::HeadOptions { chunked: true, keep_alive: true, .. }
    ) {
        ok() => {},
        err(_) => { assert(false, "encode_response_head"); },
    }
    http_core::encode_chunk_frame(&mut wire_resp, "ok-chunk".bytes());
    http_core::encode_chunk_end(&mut wire_resp);

    var cli = http_core::H1ClientCore::new(limits.max_header_bytes, limits.max_header_count, limits.max_body_bytes);
    cli.feed(wire_resp.as_slice());
    match cli.poll_head(false) {
        ok(rh_opt) => {
            if let rh = move rh_opt {
                assert(rh.status.code == 201, "client status 201");
                assert(rh.keep_alive, "client keep_alive");
                assert(rh.has_body, "client has_body");
                assert((rh.headers.get("content-type") ?? "") == "text/plain", "client ct");
            } else {
                assert(false, "missing client resp head");
            }
        },
        err(_) => { assert(false, "client poll_head"); },
    }
    var rbody = ArrayList<u8>::new();
    var rbuf: u8[16] = [0; 16];
    var reof = false;
    while (!reof) {
        match cli.poll_body_chunk(&mut rbuf[..]) {
            ok((n, eof)) => {
                if (n > 0) {
                    rbody.extend_from_slice((&rbuf)[0..n]);
                }
                reof = eof;
            },
            err(_) => { assert(false, "client poll_body_chunk"); },
        }
    }
    assert(rbody.as_slice().eq("ok-chunk".bytes()), "client chunk body mismatch");

    // Verify encode_request_head rejects CRLF / space request splitting in target & host.
    let empty_hdrs = http::Headers::new();
    var bad_req = ArrayList<u8>::new();
    match http_core::encode_request_head(&mut bad_req, .get, "/bad path", "example.com", &empty_hdrs, http_core::HeadOptions { keep_alive: true, .. }) {
        ok() => { assert(false, "target space must fail"); },
        err(_) => {},
    }
    match http_core::encode_request_head(&mut bad_req, .get, "/x\r\nInjected: 1", "example.com", &empty_hdrs, http_core::HeadOptions { keep_alive: true, .. }) {
        ok() => { assert(false, "target CRLF must fail"); },
        err(_) => {},
    }
    match http_core::encode_request_head(&mut bad_req, .get, "/", "bad host", &empty_hdrs, http_core::HeadOptions { keep_alive: true, .. }) {
        ok() => { assert(false, "host space must fail"); },
        err(_) => {},
    }
    match http_core::encode_request_head(&mut bad_req, .get, "/", "bad\r\nhost", &empty_hdrs, http_core::HeadOptions { keep_alive: true, .. }) {
        ok() => { assert(false, "host CRLF must fail"); },
        err(_) => {},
    }

    // Verify HEAD response with Content-Length completes with has_body=false and clean finish_eof().
    var head_cli = http_core::H1ClientCore::new(16384, 64, 65536);
    head_cli.feed("HTTP/1.1 200 OK\r\nContent-Length: 123\r\n\r\n".bytes());
    match head_cli.poll_head(true) {
        ok(rh_opt) => {
            if let rh = move rh_opt {
                assert(rh.status.code == 200, "HEAD status 200");
                assert(!rh.has_body, "HEAD has_body == false");
            } else {
                assert(false, "HEAD missing head");
            }
        },
        err(_) => { assert(false, "HEAD poll_head"); },
    }
    assert(head_cli.finish_eof() == null, "HEAD finish_eof clean");

    // Verify 101 Switching Protocols accepts HPE_PAUSED_UPGRADE with has_body=false and clean finish_eof().
    var upg_cli = http_core::H1ClientCore::new(16384, 64, 65536);
    upg_cli.feed("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n\r\n".bytes());
    match upg_cli.poll_head(false) {
        ok(rh_opt) => {
            if let rh = move rh_opt {
                assert(rh.status.code == 101, "101 status");
                assert(!rh.has_body, "101 has_body == false");
            } else {
                assert(false, "101 missing head");
            }
        },
        err(_) => { assert(false, "101 poll_head"); },
    }
    assert(upg_cli.finish_eof() == null, "101 finish_eof clean");
}

fn test_sans_io_h2() {
    var srv = match http_core::H2SessionCore::server(http_core::H2Config::default(true)) {
        ok(s) => move s,
        err(_) => { assert(false, "H2SessionCore.server"); return; },
    };
    var cli = match http_core::H2SessionCore::client(http_core::H2Config::default(true)) {
        ok(c) => move c,
        err(_) => { assert(false, "H2SessionCore.client"); return; },
    };

    // Exchange connection prefaces & SETTINGS.
    discard pump_h2_wire(&mut cli, &mut srv);
    discard pump_h2_wire(&mut srv, &mut cli);
    discard pump_h2_wire(&mut cli, &mut srv);

    // Submit a streaming POST request from client -> server.
    var req_h = http::Headers::new();
    match req_h.append("x-mode", "sans-io") {
        ok() => {},
        err(_) => { assert(false, "h2 req header"); },
    }
    let sid = match cli.submit_request(
        "POST",
        "https",
        "api.example.test",
        "/v1/echo",
        &req_h,
        "hello-".bytes(),
        false
    ) {
        ok(id) => id,
        err(_) => { assert(false, "h2 submit_request"); return; },
    };
    match cli.write_stream_data(sid, "h2".bytes(), true) {
        ok(n) => { assert(n == 2, "write_stream_data"); },
        err(_) => { assert(false, "h2 write_stream_data"); },
    }
    discard pump_h2_wire(&mut cli, &mut srv);

    if let h_ev = srv.pop_head() {
        assert(h_ev.stream_id == sid, "h2 sid match");
        assert(h_ev.err_status == 0, "h2 valid req");
        assert(h_ev.method.view() == "POST", "h2 method");
        assert(h_ev.scheme.view() == "https", "h2 scheme");
        assert(h_ev.authority.view() == "api.example.test", "h2 authority");
        assert(h_ev.path.view() == "/v1/echo", "h2 path");
        assert((h_ev.headers.get("x-mode") ?? "") == "sans-io", "h2 header");
    } else {
        assert(false, "expected h2 server head");
    }

    var rx_body = ArrayList<u8>::new();
    var got_end = false;
    while (true) {
        if let d = srv.pop_data() {
            if (!d.data.is_empty()) {
                srv.consume_recv(d.stream_id, d.data.len());
                rx_body.extend_from_slice(d.data.as_slice());
            }
            if (d.end_stream) {
                got_end = true;
            }
        } else {
            break;
        }
    }
    assert(got_end, "h2 server saw END_STREAM");
    assert(rx_body.as_slice().eq("hello-h2".bytes()), "h2 body mismatch");

    // Server streams response back.
    var resp_h = http::Headers::new();
    match resp_h.append("x-reply", "async") {
        ok() => {},
        err(_) => { assert(false, "h2 resp header"); },
    }
    match srv.submit_response(sid, 200, &resp_h, "ok-".bytes(), false) {
        ok() => {},
        err(_) => { assert(false, "h2 submit_response"); },
    }
    // Duplicate submit_response on active streaming stream_id must be rejected cleanly.
    match srv.submit_response(sid, 200, &resp_h, "dup".bytes(), true) {
        ok() => { assert(false, "duplicate submit_response must fail"); },
        err(_) => {},
    }
    match srv.write_stream_data(sid, "done".bytes(), true) {
        ok(_) => {},
        err(_) => { assert(false, "h2 write_stream_data resp"); },
    }
    discard pump_h2_wire(&mut srv, &mut cli);

    if let rh = cli.pop_head() {
        assert(rh.stream_id == sid && rh.status == 200, "h2 client 200");
        assert((rh.headers.get("x-reply") ?? "") == "async", "h2 x-reply");
    } else {
        assert(false, "expected h2 client head");
    }
    var cbody = ArrayList<u8>::new();
    var cend = false;
    while (true) {
        if let d = cli.pop_data() {
            if (!d.data.is_empty()) {
                cbody.extend_from_slice(d.data.as_slice());
            }
            if (d.end_stream) {
                cend = true;
            }
        } else {
            break;
        }
    }
    assert(cend && cbody.as_slice().eq("ok-done".bytes()), "h2 resp body mismatch");

    // Server sends GOAWAY -> client observes last_stream_id.
    match srv.submit_goaway(sid, 0) {
        ok() => {},
        err(_) => { assert(false, "submit_goaway"); },
    }
    discard pump_h2_wire(&mut srv, &mut cli);
    if let g = cli.goaway_last_stream_id() {
        assert(g == sid, "client observed GOAWAY last_stream_id");
    } else {
        assert(false, "expected GOAWAY last_stream_id");
    }

    // Cleartext h2c rejects spoofed :scheme https with err_status = 400.
    var h2c_srv = match http_core::H2SessionCore::server(http_core::H2Config::default(false)) {
        ok(s) => move s,
        err(_) => { assert(false, "h2c server"); return; },
    };
    var h2c_cli = match http_core::H2SessionCore::client(http_core::H2Config::default(false)) {
        ok(c) => move c,
        err(_) => { assert(false, "h2c client"); return; },
    };
    discard pump_h2_wire(&mut h2c_cli, &mut h2c_srv);
    discard pump_h2_wire(&mut h2c_srv, &mut h2c_cli);
    discard pump_h2_wire(&mut h2c_cli, &mut h2c_srv);
    let empty_h = http::Headers::new();
    discard h2c_cli.submit_request("GET", "https", "example.test", "/", &empty_h, "".bytes(), true);
    discard pump_h2_wire(&mut h2c_cli, &mut h2c_srv);
    if let bad_h = h2c_srv.pop_head() {
        assert(bad_h.err_status == 400, "cleartext h2c rejects https :scheme");
    } else {
        assert(false, "expected invalid scheme event");
    }

    // Large streaming StreamTx (> 80 KiB queued) exercises StreamTx.buf compaction across chunks.
    var big_srv = match http_core::H2SessionCore::server(http_core::H2Config::default(true)) {
        ok(s) => move s,
        err(_) => { assert(false, "big h2 server"); return; },
    };
    var big_cli = match http_core::H2SessionCore::client(http_core::H2Config::default(true)) {
        ok(c) => move c,
        err(_) => { assert(false, "big h2 client"); return; },
    };
    discard pump_h2_wire(&mut big_cli, &mut big_srv);
    discard pump_h2_wire(&mut big_srv, &mut big_cli);
    discard pump_h2_wire(&mut big_cli, &mut big_srv);
    let big_sid = match big_cli.submit_request("GET", "https", "stream.test", "/big", &empty_h, "".bytes(), true) {
        ok(id) => id,
        err(_) => { assert(false, "big req"); return; },
    };
    discard pump_h2_wire(&mut big_cli, &mut big_srv);
    discard big_srv.pop_head();
    var chunk = ArrayList<u8>::new();
    var ci: usize = 0;
    while (ci < 24576) {
        chunk.push((ci & 0x7f) as u8);
        ci += 1;
    }
    var big_ok_hdr = http::Headers::new();
    // 4 chunks * 24 KiB = 96 KiB (> 32 KiB compaction threshold)
    match big_srv.submit_response(big_sid, 200, &big_ok_hdr, chunk.as_slice(), false) {
        ok() => {},
        err(_) => { assert(false, "big submit_response"); },
    }
    match big_srv.write_stream_data(big_sid, chunk.as_slice(), false) {
        ok(_) => {},
        err(_) => { assert(false, "big write 1"); },
    }
    match big_srv.write_stream_data(big_sid, chunk.as_slice(), false) {
        ok(_) => {},
        err(_) => { assert(false, "big write 2"); },
    }
    match big_srv.write_stream_data(big_sid, chunk.as_slice(), true) {
        ok(_) => {},
        err(_) => { assert(false, "big write 3"); },
    }
    var pump_guard = 0;
    var big_got: usize = 0;
    var big_done = false;
    while (!big_done && pump_guard < 32) {
        discard pump_h2_wire(&mut big_srv, &mut big_cli);
        discard pump_h2_wire(&mut big_cli, &mut big_srv);
        while (true) {
            if let d = big_cli.pop_data() {
                big_got += d.data.len();
                if (d.end_stream) {
                    big_done = true;
                }
            } else {
                break;
            }
        }
        pump_guard += 1;
    }
    assert(big_done && big_got == 98304, "h2 large StreamTx compaction byte count");
}

fn test_sans_io_ws() {
    let mask_chk: u8[4] = [0x11, 0x22, 0x33, 0x44];
    // max_fragments == 0 must reject initial fragmented frame without mutating state.
    var srv_no_frag = http_core::WsConnCore::with_limits(.server, 65536, 16, 0);
    var nf_wire = ArrayList<u8>::new();
    websocket::encode_frame_header(&mut nf_wire, false, .text, 2, mask_chk);
    let nf_start = nf_wire.len();
    nf_wire.extend_from_slice("ab".bytes());
    let nf_end = nf_wire.len();
    websocket::xor_mask_in_place(nf_wire.as_mut_slice()[nf_start..nf_end], mask_chk);
    srv_no_frag.feed(nf_wire.as_slice());
    match srv_no_frag.poll_event() {
        ok(_) => { assert(false, "max_fragments=0 must reject !fin frame"); },
        err(_) => {},
    }

    // max_message_bytes must reject oversized masked single frame cleanly.
    var srv_small = http_core::WsConnCore::with_limits(.server, 65536, 4, 4);
    var ov_wire = ArrayList<u8>::new();
    websocket::encode_frame_header(&mut ov_wire, true, .text, 5, mask_chk);
    let ov_start = ov_wire.len();
    ov_wire.extend_from_slice("12345".bytes());
    let ov_end = ov_wire.len();
    websocket::xor_mask_in_place(ov_wire.as_mut_slice()[ov_start..ov_end], mask_chk);
    srv_small.feed(ov_wire.as_slice());
    match srv_small.poll_event() {
        ok(_) => { assert(false, "max_message_bytes must reject 5-byte frame"); },
        err(_) => {},
    }

    var cli = http_core::WsConnCore::new(.client);
    var srv = http_core::WsConnCore::new(.server);
    let mask: u8[4] = [0x12, 0x34, 0x56, 0x78];

    // Manually build a masked fragmented UTF-8 text message splitting 4-byte '🚀' (F0 9F 9A 80) across two frames.
    var wire = ArrayList<u8>::new();
    let msg = "hi🚀!";
    let mb = msg.bytes(); // len == 7: [h, i, F0, 9F, 9A, 80, !]
    websocket::encode_frame_header(&mut wire, false, .text, 4, mask);
    let p1_start = wire.len();
    wire.extend_from_slice(mb[0..4]);
    let p1_end = wire.len();
    websocket::xor_mask_in_place(wire.as_mut_slice()[p1_start..p1_end], mask);

    websocket::encode_frame_header(&mut wire, true, .continuation, 3, mask);
    let p2_start = wire.len();
    wire.extend_from_slice(mb[4..7]);
    let p2_end = wire.len();
    websocket::xor_mask_in_place(wire.as_mut_slice()[p2_start..p2_end], mask);

    match cli.encode_ping(&mut wire, "p".bytes(), mask) {
        ok() => {},
        err(_) => { assert(false, "ws encode_ping"); },
    }
    match cli.encode_close(&mut wire, 1001, "shutting down", mask) {
        ok() => {},
        err(_) => { assert(false, "ws encode_close"); },
    }
    assert(cli.is_close_sent(), "cli close_sent");

    // Feed 3 bytes at a time to server core.
    let wslice = wire.as_slice();
    var pos: usize = 0;
    var got_text = false;
    var got_ping = false;
    var got_close = false;
    while (pos < wslice.len()) {
        let end = if (pos + 3 <= wslice.len()) { pos + 3 } else { wslice.len() };
        srv.feed(wslice[pos..end]);
        pos = end;
        while (true) {
            match srv.poll_event() {
                ok(ev_opt) => {
                    if let ev = move ev_opt {
                        match move ev {
                            .text { text } => {
                                assert(text.view() == "hi🚀!", "ws fragmented utf8 mismatch");
                                got_text = true;
                            },
                            .ping { payload } => {
                                assert(payload.as_slice().eq("p".bytes()), "ws ping");
                                got_ping = true;
                            },
                            .close { code, reason } => {
                                if let c = code {
                                    assert(c == 1001 && reason.view() == "shutting down", "ws close");
                                } else {
                                    assert(false, "ws close missing code");
                                }
                                got_close = true;
                            },
                            _ => { assert(false, "unexpected ws event"); },
                        }
                    } else {
                        break;
                    }
                },
                err(_) => { assert(false, "srv.poll_event"); return; },
            }
        }
    }
    assert(got_text && got_ping && got_close, "ws saw text, ping, and close");
    assert(srv.is_close_received(), "srv close_received");
}

async fn bump_owned(start: i32, delta: i32): i32 {
    await task::yield_now();
    return start + delta;
}

async fn slow_sleep_child(done_flag: sync::AtomicShared<Atomic<bool>>): i32 {
    discard await timer::sleep(Duration::from_millis(500));
    done_flag.get().store_explicit(true, .release);
    return 1;
}

async fn bump_borrowed(target: &mut i32, delta: i32): i32 {
    *target = *target + delta;
    await task::yield_now();
    return *target;
}

@task::local
async fn run_spawn_local_check(early_flag: sync::AtomicShared<Atomic<bool>>): i32 {
    // 1. Owned (!Transfer) child via `task::spawn_local`:
    let t = await task::spawn_local(bump_owned(10, 32));
    let v1 = await t;
    // 2. Early drop/cancel of an in-flight `LocalTask` cleanly unlinks without waiting 500ms:
    let cancelled_task = await task::spawn_local(slow_sleep_child(move early_flag));
    cancelled_task.cancel();
    discard move cancelled_task;
    // 3. Borrowing child via `task::Group` + `ErasedOp`:
    var local_val: i32 = 10;
    var g = Group<erased::BoxedOp<i32>>::new(2);
    assert(await g.spawn(erased::boxed(bump_borrowed(&mut local_val, 32))), "Group.spawn");
    let v2 = (await g.next()) ?? 0;
    let _u = await (move g).close();
    return v1 + v2;
}

fn test_spawn_local() {
    // Runs on LocalExecutor (linked via Cx.spawner).
    let early_flag = sync::AtomicShared::new(Atomic<bool>::new(false));
    var reactor = match OsReactor::new() {
        ok(r) => move r,
        err(_) => { assert(false, "OsReactor.new"); return; },
    };
    var exec = LocalExecutor::new(16);
    var slot = Task::new(run_spawn_local_check(early_flag.clone()));
    assert(exec.spawn_in(&mut slot), "spawn_in spawn_local test");
    match reactor.run_local(&mut exec) {
        ok() => {},
        err(_) => { assert(false, "run_local"); },
    }
    if let res = slot.take() {
        assert(res == 84, "spawn_local + Group result == 84");
    } else {
        assert(false, "spawn_local missing result");
    }
    assert(!early_flag.get().load_explicit(.acquire), "dropped LocalTask never completed slow sleep");

    // Inline fallback when no Cx.spawner is active (block_on).
    let early2 = sync::AtomicShared::new(Atomic<bool>::new(false));
    let res2 = task::block_on(run_spawn_local_check(move early2));
    assert(res2 == 84, "spawn_local block_on inline == 84");
}

fn io_is_cancelled(k: IoErrorKind): bool {
    return match k {
        .cancelled => true,
        _ => false,
    };
}

fn io_is_timed_out_or_cancelled(k: IoErrorKind): bool {
    return match k {
        .timed_out => true,
        .cancelled => true,
        _ => false,
    };
}

async fn read_into_cancel_flag(s: &mut async_tcp::AsyncTcpStream): bool {
    var buf: u8[32] = [0; 32];
    match await async_tcp::read(s, &mut buf[..]) {
        ok(_) => {
            return false;
        },
        err(e) => {
            return io_is_cancelled(e.kind);
        },
    }
}

async fn write_close_after_cancel(s: &mut async_tcp::AsyncTcpStream): bool {
    match await async_tcp::write_all(s, "CLOSE1001".bytes()) {
        ok() => {
            return true;
        },
        err(_) => {
            return false;
        },
    }
}

async fn server_cancel_and_close(var srv: async_tcp::AsyncTcpStream): bool {
    // Wait until timeout cancels read via ambient task::Scope, then verify write half stays open.
    var saw_cancel = false;
    match await task::timeout(Duration::from_millis(20), read_into_cancel_flag(&mut srv)) {
        ok(inner_cancelled) => {
            saw_cancel = inner_cancelled;
        },
        err(e) => {
            saw_cancel = io_is_timed_out_or_cancelled(e.kind);
        },
    }
    assert(saw_cancel, "async read stopped on timeout/cancel");
    match await task::shield_for(
        Duration::from_secs(2),
        write_close_after_cancel(&mut srv)
    ) {
        ok(wrote_ok) => {
            assert(wrote_ok, "write_all after read cancel succeeded");
            return wrote_ok;
        },
        err(_) => {
            assert(false, "shield_for timed out");
            return false;
        },
    }
}

async fn read_peer_after_cancel(var cli: async_tcp::AsyncTcpStream): ArrayList<u8> {
    var out = ArrayList<u8>::new();
    var rbuf: u8[32] = [0; 32];
    match await async_tcp::read(&mut cli, &mut rbuf[..]) {
        ok(got) => {
            out.extend_from_slice((&rbuf)[0..got]);
        },
        err(_) => {
            assert(false, "client read failed");
        },
    }
    return move out;
}

@task::local
async fn drive_async_read_cancel_half_close(): bool {
    var listener = match async_tcp::AsyncTcpListener::bind(SocketAddr::v4(127, 0, 0, 1, 0)) {
        ok(l) => move l,
        err(_) => { assert(false, "AsyncTcpListener.bind"); return false; },
    };
    let addr = match listener.local_addr() {
        ok(a) => a,
        err(_) => { assert(false, "local_addr"); return false; },
    };
    let ctx = Context::timeout(Duration::from_secs(5));
    let cli_task = await task::spawn_local(async_tcp::AsyncTcpStream::connect(&ctx, addr));
    var srv_s = match await listener.accept() {
        ok(s) => move s,
        err(_) => { assert(false, "accept"); return false; },
    };
    var cli_s = match await cli_task {
        ok(s) => move s,
        err(_) => { assert(false, "connect"); return false; },
    };

    let srv_task = await task::spawn_local(server_cancel_and_close(move srv_s));
    let cli_read_task = await task::spawn_local(read_peer_after_cancel(move cli_s));
    let wrote_ok = await srv_task;
    let peer_bytes = await cli_read_task;
    assert(wrote_ok, "server wrote Close1001");
    assert(peer_bytes.as_slice().eq("CLOSE1001".bytes()), "peer read Close1001 after cancel");
    return wrote_ok;
}

fn test_g3_5_async_read_cancel_preserves_write_half() {
    var reactor = match OsReactor::new() {
        ok(r) => move r,
        err(_) => { assert(false, "OsReactor.new g3_5"); return; },
    };
    var exec = LocalExecutor::new(16);
    var slot = Task::new(drive_async_read_cancel_half_close());
    assert(exec.spawn_in(&mut slot), "spawn_in g3_5");
    match reactor.run_local(&mut exec) {
        ok() => {},
        err(_) => { assert(false, "run_local g3_5"); },
    }
    assert((slot.take() ?? false), "drive_async_read_cancel_half_close completed");
}

fn test_g3_5_sync_h1_ws_close_1001() {
    let lst = match tcp::TcpListener::bind(SocketAddr::v4(127, 0, 0, 1, 0)) {
        ok(l) => move l,
        err(_) => { assert(false, "sync ws bind"); return; },
    };
    let addr = match lst.local_addr() {
        ok(a) => a,
        err(_) => { assert(false, "sync ws local_addr"); return; },
    };

    let entered = sync::AtomicShared::new(Atomic<bool>::new(false));
    let en = entered.clone();
    let srv = http::Server::new(
        fn [move en](ex: &mut http::Exchange): http::Response {
            let e_i = en.clone();
            return websocket::upgrade_or_reject(
                &(*ex).req,
                websocket::WsServerConfig::new(),
                fn [move e_i](ws: &mut websocket::WebSocket, sc: &Context) {
                    e_i.get().store_explicit(true, .release);
                    match (*ws).read_message(sc) {
                        ok(_) => {},
                        err(e) => {
                            if (e.kind == .cancelled) {
                                // G3.5: H1 write half must remain open to send Close(1001).
                                let c_ctx = Context::timeout(Duration::from_secs(2));
                                match (*ws).close(&c_ctx, 1001, "shutting down") {
                                    ok() => {},
                                    err(_) => { assert(false, "ws.close(1001) failed after read cancel"); },
                                }
                            }
                        },
                    }
                }
            );
        }
    );
    let sa = sync::AtomicShared::new(move srv);
    let stop = CancelSource::new();
    let tok = stop.context();
    let th = thread::start(
        fn [move sa, move lst, move tok](): bool {
            return http::Server::serve_with_drain(&sa, &lst, &tok, Duration::from_secs(3));
        }
    );

    var url = String::from("ws://127.0.0.1:");
    var d: u8[8] = [0; 8];
    var dlen: usize = 0;
    var p = addr.port;
    while (p > 0) {
        d[dlen] = (48 + (p % 10)) as u8;
        p = p / 10;
        dlen += 1;
    }
    while (dlen > 0) {
        dlen -= 1;
        url.push_byte(d[dlen]);
    }
    url.push_str("/hold");

    let cctx = Context::timeout(Duration::from_secs(5));
    var ws = match websocket::connect(&cctx, url.view()) {
        ok(w) => move w,
        err(_) => {
            stop.cancel();
            discard (move th).join();
            assert(false, "ws connect");
            return;
        },
    };
    while (!entered.get().load_explicit(.acquire)) {
        thread::sleep(Duration::from_millis(2));
    }
    stop.cancel();
    var got_close_eof = false;
    match ws.read_message(&cctx) {
        ok(m) => { got_close_eof = m == null; },
        err(_) => {},
    }
    assert(got_close_eof, "h1 peer received clean close instead of abrupt EOF");
    var close_code: u16 = 0;
    if let cf = ws.received_close() {
        if let c = cf.code {
            close_code = c;
        }
    }
    assert(close_code == 1001, "h1 peer received Close(1001)");
    discard move ws;
    assert((move th).join(), "server drained cleanly");
}

fn test_g3_5_sync_h1_tls_ws_close_1001() {
    let lst = match tcp::TcpListener::bind(SocketAddr::v4(127, 0, 0, 1, 0)) {
        ok(l) => move l,
        err(_) => { assert(false, "tls ws bind"); return; },
    };
    let addr = match lst.local_addr() {
        ok(a) => a,
        err(_) => { assert(false, "tls ws local_addr"); return; },
    };
    let hosts: StringView[2] = ["127.0.0.1", "localhost"];
    let ident = match tls::Identity::self_signed(&hosts[..], Duration::from_secs(3600)) {
        ok(i) => move i,
        err(_) => { assert(false, "tls self_signed"); return; },
    };
    let pin = ident.cert_hash();
    let alpns: StringView[1] = ["http/1.1"];
    let scfg = match tls::ServerConfig::new(move ident).with_alpn(&alpns[..]) {
        ok(c) => move c,
        err(_) => { assert(false, "tls ServerConfig"); return; },
    };
    let sctx = match tls::ServerContext::new(move scfg) {
        ok(s) => sync::AtomicShared::new(move s),
        err(_) => { assert(false, "tls ServerContext"); return; },
    };

    let entered = sync::AtomicShared::new(Atomic<bool>::new(false));
    let en = entered.clone();
    let srv = http::Server::new(
        fn [move en](ex: &mut http::Exchange): http::Response {
            let e_i = en.clone();
            return websocket::upgrade_or_reject(
                &(*ex).req,
                websocket::WsServerConfig::new(),
                fn [move e_i](ws: &mut websocket::WebSocket, sc: &Context) {
                    e_i.get().store_explicit(true, .release);
                    match (*ws).read_message(sc) {
                        ok(_) => {},
                        err(e) => {
                            if (e.kind == .cancelled) {
                                // G3.5: H1 TLS write half remains intact to encrypt Close(1001).
                                let c_ctx = Context::timeout(Duration::from_secs(2));
                                match (*ws).close(&c_ctx, 1001, "tls bye") {
                                    ok() => {},
                                    err(_) => { assert(false, "tls ws.close(1001) failed"); },
                                }
                            }
                        },
                    }
                }
            );
        }
    );
    let sa = sync::AtomicShared::new(move srv);
    let stop = CancelSource::new();
    let tok = stop.context();
    let th = thread::start(
        fn [move sa, move lst, move sctx, move tok](): bool {
            return http::Server::serve_tls_with_drain(&sa, &lst, &sctx, &tok, Duration::from_secs(3));
        }
    );

    var url = String::from("wss://127.0.0.1:");
    var d: u8[8] = [0; 8];
    var dlen: usize = 0;
    var p = addr.port;
    while (p > 0) {
        d[dlen] = (48 + (p % 10)) as u8;
        p = p / 10;
        dlen += 1;
    }
    while (dlen > 0) {
        dlen -= 1;
        url.push_byte(d[dlen]);
    }
    url.push_str("/hold");

    let cctx = Context::timeout(Duration::from_secs(5));
    let ccfg = websocket::WsClientConfig::new()
        .with_alpn(.http1_only)
        .with_tls_config(tls::ClientConfig::new(tls::Trust::pinned_one(pin)));
    var ws = match websocket::connect_with(&cctx, url.view(), move ccfg) {
        ok(w) => move w,
        err(_) => {
            stop.cancel();
            discard (move th).join();
            assert(false, "wss connect");
            return;
        },
    };
    while (!entered.get().load_explicit(.acquire)) {
        thread::sleep(Duration::from_millis(2));
    }
    stop.cancel();
    var got_close_eof = false;
    match ws.read_message(&cctx) {
        ok(m) => { got_close_eof = m == null; },
        err(_) => {},
    }
    assert(got_close_eof, "h1 tls peer received clean close");
    var close_code: u16 = 0;
    if let cf = ws.received_close() {
        if let c = cf.code {
            close_code = c;
        }
    }
    assert(close_code == 1001, "h1 tls peer received Close(1001)");
    discard move ws;
    assert((move th).join(), "tls server drained cleanly");
}

fn main(): i32 {
    test_sans_io_h1();
    test_sans_io_h2();
    test_sans_io_ws();
    test_spawn_local();
    test_g3_5_async_read_cancel_preserves_write_half();
    test_g3_5_sync_h1_ws_close_1001();
    test_g3_5_sync_h1_tls_ws_close_1001();
    return 0;
}
'''


    class G51HttpCoreTests(unittest.TestCase):
        def test_debug_and_release(self) -> None:
            with tempfile.TemporaryDirectory() as td:
                root = Path(td)
                src = root / "main.agni"
                src.write_text(SRC, encoding="utf-8")

                env = os.environ.copy()
                env["AGNI_STDLIB_DIR"] = str(REPO / "stdlib")
                env["AGNI_STD_CACHE"] = str(root / "std-cache")
                env["AGNI_DAEMON"] = "off"
                env["AGNI_COLOR"] = "never"
                if vs := find_vendor_stage():
                    env.setdefault("AGNI_INTERNAL_VENDOR_ROOT", str(vs))

                for mode_name, extra_flags in (("debug", []), ("release", ["--release"])):
                    with self.subTest(mode=mode_name):
                        exe = root / f"main_{mode_name}{EXE}"
                        cache = root / f"cache_{mode_name}"
                        cmd = [
                            str(AGNI),
                            "build",
                            str(src),
                            "-o",
                            str(exe),
                            "--cache-root",
                            str(cache),
                            *extra_flags,
                        ]
                        build = subprocess.run(cmd, cwd=root, env=env, capture_output=True, text=True, timeout=180)
                        self.assertEqual(build.returncode, 0, (mode_name, build.stdout, build.stderr))
                        run = subprocess.run([str(exe)], cwd=root, env=env, capture_output=True, text=True, timeout=30)
                        self.assertEqual(run.returncode, 0, (mode_name, run.stdout, run.stderr))

    return [("HttpCoreTests", G51HttpCoreTests)]


def _section_http_async_server() -> list[tuple[str, type[unittest.TestCase]]]:
    """G5.1 Phase 2 async-native std::http::server + AsyncClient verification (debug + release):
1. Custom `AsyncHandler` (`serve_async_with_drain`), `AsyncClient` HTTP/1.1 keep-alive, `ex.async_body()` streaming echo,
   302 redirect following, concurrent `task::Group` requests, `AsyncClient.send_ctx` cancellation, and graceful drain.
2. `serve_async_tls_with_drain` + `AsyncClient.with_tls` verifying ALPN `"HTTP/2"` (`allow_http2 = true`) with concurrent
   requests + `post_bytes`, and ALPN `"HTTP/1.1"` (`allow_http2 = false`) with keep-alive reuse.
3. G3.5 `AsyncWebSocket` (`try await ex.upgrade_ws`) + `task::shield_for(..., ws.close_if_open(1001, ...))` across:
   - H1 plaintext (`ws://`)
   - H1 TLS (`wss://`, `.http1_only`)
   - H2 RFC 8441 (`wss://`, `.h2_only`)
   verifying clients receive `Close(1001)` and `serve_async*_with_drain` returns `true` (`drained`).
"""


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


    def find_vendor_stage() -> Path | None:
        cands = [
            AGNI.parent / "vendor-stage",
            REPO / "build-release" / "vendor-stage",
        ]
        if len(REPO.parents) > 1:
            cands.append(REPO.parents[1] / "cairn" / "build-release" / "vendor-stage")
        for cand in cands:
            if cand.is_dir():
                return cand.resolve()
        return None


    SRC = r'''module main;

import std::atomic::Atomic;
import std::collection::array_list::ArrayList;
import std::context::CancelSource;
import std::context::Context;
import std::http;
import std::http::core::ws as ws_core;
import std::http::server as http_server;
import std::http::websocket;
import std::io::error::ErrorKind as IoErrorKind;
import std::io::stream as io_stream;
import std::net::addr::SocketAddr;
import std::net::tcp;
import std::net::tls;
import std::string::String;
import std::string::StringView;
import std::sync;
import std::task;
import std::task::erased;
import std::task::erased::BoxedOp;
import std::task::group::Group;
import std::task::reactor::OsReactor;
import std::task::timer;
import std::thread;
import std::time::duration::Duration;
import std::time::instant::Instant;

fn push_u16(dst: &mut String, v: u16) {
    var buf: u8[8] = [0; 8];
    var len: usize = 0;
    var n = v;
    if (n == 0) {
        dst.push_str("0");
        return;
    }
    while (n > 0) {
        buf[len] = (48 + (n % 10)) as u8;
        n = n / 10;
        len += 1;
    }
    var rev = ArrayList<u8>::new();
    while (len > 0) {
        len -= 1;
        rev.push(buf[len]);
    }
    dst.push_str(String::from_utf8_lossy(rev.as_slice()).view());
}

fn make_url(scheme: StringView, port: u16, path: StringView): String {
    var out = String::from(scheme);
    out.push_str("://127.0.0.1:");
    push_u16(&mut out, port);
    out.push_str(path);
    return move out;
}

fn bind_loopback(): (tcp::TcpListener, u16) {
    match tcp::TcpListener::bind(SocketAddr::v4(127, 0, 0, 1, 0)) {
        ok(lst) => {
            let port = match lst.local_addr() {
                ok(a) => a.port,
                err(_) => 0,
            };
            assert(port != 0, "local_addr");
            return (move lst, port);
        },
        err(_) => {
            assert(false, "bind_loopback");
            while (true) {}
        },
    }
}

fn make_tls_pair(alpns: Slice<StringView>): (tls::ServerContext, u8[32]) {
    let hosts: StringView[2] = ["127.0.0.1", "localhost"];
    match tls::Identity::self_signed(&hosts[..], Duration::from_secs(3600)) {
        ok(ident) => {
            let pin = ident.cert_hash();
            match tls::ServerConfig::new(move ident).with_alpn(alpns) {
                ok(scfg) => {
                    match tls::ServerContext::new(move scfg) {
                        ok(sctx) => { return (move sctx, pin); },
                        err(_) => {},
                    }
                },
                err(_) => {},
            }
        },
        err(_) => {},
    }
    assert(false, "make_tls_pair");
    while (true) {}
}

struct AppHandler: http::AsyncHandler {
    req_count: sync::AtomicShared<Atomic<usize>>;
    conn_opened: sync::AtomicShared<Atomic<usize>>;
    conn_closed: sync::AtomicShared<Atomic<usize>>;
    server_limits: http::ServerLimits;
}

async fn AppHandler.handle(ex: &mut http::Exchange): http::Response {
    discard self.req_count.get().fetch_add_wrapping(1);
    let path = (*ex).req.uri.path.view();
    if (path == "/hello") {
        if ((*ex).req.scheme != .http || (*ex).req.is_secure) {
            return http::Response::text(500, "bad-plain-h1-scheme");
        }
        return http::Response::text(200, "hello-async");
    }
    if (path == "/proto") {
        if ((*ex).req.scheme != .https || !(*ex).req.is_secure) {
            return http::Response::text(500, "bad-tls-scheme");
        }
        if ((*ex).req.version_major == 2) {
            return http::Response::text(200, "h2");
        }
        return http::Response::text(200, "h1");
    }
    if (path == "/echo") {
        var reader = match (*ex).async_body() {
            ok(r) => move r,
            err(e) => {
                return http::Response::problem(400, "Bad Request", e.description());
            },
        };
        var out = ArrayList<u8>::new();
        var tmp = ArrayList<u8>::new();
        tmp.resize(1024, 0);
        while (true) {
            match await reader.read_chunk(tmp.as_mut_slice()) {
                ok(n) => {
                    if (n == 0) {
                        break;
                    }
                    out.extend_from_slice(tmp.as_slice()[0..n]);
                },
                err(e) => {
                    return http::Response::problem(400, "Bad Request", e.description());
                },
            }
        }
        return http::Response::bytes(200, "application/octet-stream", move out);
    }
    if (path == "/redir") {
        var r = http::Response::text(302, "");
        discard r.headers.set("Location", "/final");
        return move r;
    }
    if (path == "/final") {
        return http::Response::text(200, "final-ok");
    }
    if (path == "/slow") {
        discard await timer::sleep(Duration::from_millis(800));
        return http::Response::text(200, "slow-done");
    }
    return http::Response::text(404, "missing");
}

fn AppHandler.limits(): http::ServerLimits {
    return self.server_limits;
}

fn AppHandler.has_server_events(): bool {
    return true;
}

fn AppHandler.emit_server_event(event: &http::ServerEvent) {
    match (*event).kind {
        .conn_opened => { discard self.conn_opened.get().fetch_add_wrapping(1); },
        .conn_closed => { discard self.conn_closed.get().fetch_add_wrapping(1); },
        _ => {},
    }
}

@task::local
async fn h1_client_suite(port: u16): bool {
    let cli = match http::AsyncClient::new() {
        ok(c) => move c,
        err(_) => { return false; },
    };

    // 1. Keep-alive reuse + GET /hello twice.
    let u_hello1 = make_url("http", port, "/hello");
    let r1 = match await cli.get(u_hello1.view()) {
        ok(r) => move r,
        err(_) => { return false; },
    };
    if (r1.status.code != 200 || r1.http_version.view() != "HTTP/1.1") {
        return false;
    }
    let t1 = match r1.text() {
        ok(t) => t,
        err(_) => { return false; },
    };
    if (t1 != "hello-async") {
        return false;
    }

    let u_hello2 = make_url("http", port, "/hello");
    let r2 = match await cli.get(u_hello2.view()) {
        ok(r) => move r,
        err(_) => { return false; },
    };
    if (r2.status.code != 200) {
        return false;
    }

    // 2. Streaming async_body() echo via post_bytes.
    let payload = "streamed-payload-123-async";
    let u_echo = make_url("http", port, "/echo");
    let r_echo = match await cli.post_bytes(
        u_echo.view(),
        "text/plain",
        payload.bytes()
    ) {
        ok(r) => move r,
        err(_) => { return false; },
    };
    if (r_echo.status.code != 200) {
        return false;
    }
    let echo_txt = match r_echo.text() {
        ok(t) => t,
        err(_) => { return false; },
    };
    if (echo_txt != payload) {
        return false;
    }

    // 3. Automatic 302 redirect follow.
    let u_redir = make_url("http", port, "/redir");
    let r_red = match await cli.get(u_redir.view()) {
        ok(r) => move r,
        err(_) => { return false; },
    };
    if (r_red.status.code != 200) {
        return false;
    }
    let red_txt = match r_red.text() {
        ok(t) => t,
        err(_) => { return false; },
    };
    if (red_txt != "final-ok") {
        return false;
    }

    // 4. Concurrent Group requests on AsyncClient.
    let cli_shared = sync::AtomicShared::new(move cli);
    var grp = Group<BoxedOp<Result<http::ClientResponse, http::HttpError>>>::new(8);
    var ci: usize = 0;
    while (ci < 6) {
        let c_ref = cli_shared.clone();
        let url = make_url("http", port, "/hello");
        discard await grp.spawn(erased::boxed(fetch_one_get(move c_ref, move url)));
        ci += 1;
    }
    var conc_ok: usize = 0;
    while (true) {
        if let rv = await grp.next() {
            match move rv {
                ok(resp) => {
                    if (resp.status.code == 200) {
                        conc_ok += 1;
                    }
                },
                err(_) => {},
            }
        } else {
            break;
        }
    }
    discard await (move grp).close();
    if (conc_ok != 6) {
        return false;
    }

    // 5. AsyncClient.get_ctx cancellation (< 500ms against 800ms /slow).
    let cs = CancelSource::new();
    let slow_ctx = cs.context().with_timeout(Duration::from_millis(60));
    let t0 = Instant::now();
    var saw_cancel = false;
    let u_slow = make_url("http", port, "/slow");
    match await cli_shared.get().get_ctx(&slow_ctx, u_slow.view()) {
        ok(_) => {},
        err(e) => {
            saw_cancel = e.kind == .cancelled || e.kind == .timeout;
        },
    }
    return saw_cancel && t0.elapsed() < Duration::from_millis(500);
}

@task::local
async fn fetch_one_get(
    c_ref: sync::AtomicShared<http::AsyncClient>,
    url: String
): Result<http::ClientResponse, http::HttpError> {
    return await c_ref.get().get(url.view());
}

fn test_async_h1_client_redirects_cancel() {
    let (lst, port) = bind_loopback();
    let count = sync::AtomicShared::new(Atomic<usize>::new(0));
    let opened = sync::AtomicShared::new(Atomic<usize>::new(0));
    let closed = sync::AtomicShared::new(Atomic<usize>::new(0));
    var lim = http::ServerLimits::default();
    lim.workers = 2;
    let app = sync::AtomicShared::new(
        AppHandler {
            req_count: count.clone(),
            conn_opened: opened.clone(),
            conn_closed: closed.clone(),
            server_limits: lim,
        }
    );
    let stop = CancelSource::new();
    let sctx = stop.context();
    let app_srv = app.clone();
    let th = thread::start(
        fn [move app_srv, move lst, move sctx](): bool {
            return http_server::serve_async_with_drain(&app_srv, &lst, &sctx, Duration::from_secs(2));
        }
    );

    var r_opt: OsReactor? = null;
    match OsReactor::new() {
        ok(r) => { r_opt = move r; },
        err(_) => {},
    }
    assert(r_opt != null, "reactor");
    var reactor = if let r = move r_opt { move r } else { return; };
    let ok_flag = match reactor.block_on(h1_client_suite(port)) {
        ok(b) => b,
        err(_) => false,
    };
    assert(ok_flag, "async h1 client suite failed");
    stop.cancel();
    assert((move th).join(), "async h1 server drained");
    assert(count.get().load_explicit(.acquire) >= 11, "all requests counted");
    let n_open = opened.get().load_explicit(.acquire);
    let n_closed = closed.get().load_explicit(.acquire);
    assert(n_open >= 1 && n_closed == n_open, "every idle/active H1 conn emitted conn_closed");
}

@task::local
async fn post_one_h2_echo(ch: sync::AtomicShared<http::AsyncClient>, url: String): bool {
    let r = match await ch.get().post_bytes(url.view(), "text/plain", "h2-body-check".bytes()) {
        ok(resp) => move resp,
        err(_) => { return false; },
    };
    if (r.status.code != 200 || r.http_version.view() != "HTTP/2") {
        return false;
    }
    return match r.text() {
        ok(t) => t == "h2-body-check",
        err(_) => false,
    };
}

@task::local
async fn tls_h1_h2_client_suite(port: u16, pin: u8[32]): bool {
    // 1. H2 ALPN AsyncClient (allow_http2 = true).
    var cfg_h2 = http::ClientConfig::default();
    cfg_h2.allow_http2 = true;
    let tls_h2 = tls::ClientConfig::new(tls::Trust::pinned_one(pin));
    let cli_h2 = match http::AsyncClient::with_tls(cfg_h2, move tls_h2) {
        ok(c) => move c,
        err(_) => { return false; },
    };
    let u_h2_proto = make_url("https", port, "/proto");
    let h2_r1 = match await cli_h2.get(u_h2_proto.view()) {
        ok(r) => move r,
        err(_) => { return false; },
    };
    if (h2_r1.status.code != 200 || h2_r1.http_version.view() != "HTTP/2") {
        return false;
    }
    let h2_b1 = match h2_r1.text() {
        ok(t) => t,
        err(_) => { return false; },
    };
    if (h2_b1 != "h2") {
        return false;
    }

    // Concurrent H2 POST + GET over pooled AsyncClient.
    let h2_shared = sync::AtomicShared::new(move cli_h2);
    var h2_grp = Group<BoxedOp<bool>>::new(8);
    var hi: usize = 0;
    while (hi < 4) {
        let ch = h2_shared.clone();
        let url = make_url("https", port, "/echo");
        discard await h2_grp.spawn(erased::boxed(post_one_h2_echo(move ch, move url)));
        hi += 1;
    }
    var h2_conc_ok: usize = 0;
    while (true) {
        if let ok_item = await h2_grp.next() {
            if (ok_item) {
                h2_conc_ok += 1;
            }
        } else {
            break;
        }
    }
    discard await (move h2_grp).close();
    if (h2_conc_ok != 4) {
        return false;
    }

    // 2. H1-over-TLS AsyncClient (allow_http2 = false) + keep-alive reuse.
    var cfg_h1 = http::ClientConfig::default();
    cfg_h1.allow_http2 = false;
    let tls_h1 = tls::ClientConfig::new(tls::Trust::pinned_one(pin));
    let cli_h1 = match http::AsyncClient::with_tls(cfg_h1, move tls_h1) {
        ok(c) => move c,
        err(_) => { return false; },
    };
    let u_h1_proto = make_url("https", port, "/proto");
    let r_a = match await cli_h1.get(u_h1_proto.view()) {
        ok(r) => move r,
        err(_) => { return false; },
    };
    let u_h1_echo = make_url("https", port, "/echo");
    let r_b = match await cli_h1.post_bytes(
        u_h1_echo.view(),
        "text/plain",
        "h1-tls-keepalive".bytes()
    ) {
        ok(r) => move r,
        err(_) => { return false; },
    };
    let t_a = match r_a.text() {
        ok(t) => t,
        err(_) => { return false; },
    };
    let t_b = match r_b.text() {
        ok(t) => t,
        err(_) => { return false; },
    };
    return r_a.http_version.view() == "HTTP/1.1"
        && t_a == "h1"
        && r_b.http_version.view() == "HTTP/1.1"
        && t_b == "h1-tls-keepalive";
}

fn test_async_tls_h1_and_h2_client() {
    let (lst, port) = bind_loopback();
    let alpns: StringView[2] = ["h2", "http/1.1"];
    let (sctx_raw, pin) = make_tls_pair(&alpns[..]);
    let sctx = sync::AtomicShared::new(move sctx_raw);
    let count = sync::AtomicShared::new(Atomic<usize>::new(0));
    let opened = sync::AtomicShared::new(Atomic<usize>::new(0));
    let closed = sync::AtomicShared::new(Atomic<usize>::new(0));
    var lim = http::ServerLimits::default();
    lim.workers = 2;
    let app = sync::AtomicShared::new(
        AppHandler {
            req_count: count.clone(),
            conn_opened: opened.clone(),
            conn_closed: closed.clone(),
            server_limits: lim,
        }
    );
    let stop = CancelSource::new();
    let tok = stop.context();
    let app_srv = app.clone();
    let tls_srv = sctx.clone();
    let th = thread::start(
        fn [move app_srv, move lst, move tls_srv, move tok](): bool {
            return http_server::serve_async_tls_with_drain(
                &app_srv,
                &lst,
                &tls_srv,
                &tok,
                Duration::from_secs(2)
            );
        }
    );

    var r_opt: OsReactor? = null;
    match OsReactor::new() {
        ok(r) => { r_opt = move r; },
        err(_) => {},
    }
    assert(r_opt != null, "reactor");
    var reactor = if let r = move r_opt { move r } else { return; };
    let ok_flag = match reactor.block_on(tls_h1_h2_client_suite(port, pin)) {
        ok(b) => b,
        err(_) => false,
    };
    assert(ok_flag, "async tls h1+h2 client suite failed");
    stop.cancel();
    assert((move th).join(), "async tls server drained");
}

struct AsyncWsEchoHandler: http::AsyncHandler {
    entered: sync::AtomicShared<Atomic<bool>>;
    expect_tls: bool;
    server_limits: http::ServerLimits;
}

async fn AsyncWsEchoHandler.handle(ex: &mut http::Exchange): http::Response {
    if ((*ex).req.uri.path.view() == "/deny") {
        return http::Response::text(403, "origin-denied");
    }
    var ws = match await (*ex).upgrade_ws(websocket::WsServerConfig::new()) {
        ok(w) => move w,
        err(e) => {
            return http::Response::problem(400, "Bad Request", e.description());
        },
    };
    assert((*ex).req.is_secure == self.expect_tls, "ws req.is_secure");
    assert(
        (*ex).req.scheme == if (self.expect_tls) { http::Scheme::wss } else { http::Scheme::ws },
        "ws req.scheme"
    );
    self.entered.get().store_explicit(true, .release);

    while (true) {
        let rx_res = await ws.recv();
        var msg_opt: websocket::Message? = null;
        var rx_err = false;
        match move rx_res {
            ok(mo) => { msg_opt = move mo; },
            err(_) => { rx_err = true; },
        }
        if (rx_err) {
            break;
        }
        if let msg = move msg_opt {
            var reply_txt: String? = null;
            var reply_bin: ArrayList<u8>? = null;
            match move msg {
                .text { data } => {
                    var reply = String::from("pong:");
                    reply.push_str(data.view());
                    reply_txt = move reply;
                },
                .binary { data } => {
                    reply_bin = move data;
                },
            }
            if let rt = move reply_txt {
                match await ws.send_text(rt.view()) {
                    ok() => {},
                    err(_) => { break; },
                }
            }
            if let rb = move reply_bin {
                match await ws.send_binary(rb.as_slice()) {
                    ok() => {},
                    err(_) => { break; },
                }
            }
        } else {
            break;
        }
    }

    let close_op = ws.close_if_open(1001, "going away");
    discard await task::shield_for(
        Duration::from_secs(2),
        move close_op
    );
    return http::Response::text(200, "");
}

fn AsyncWsEchoHandler.limits(): http::ServerLimits {
    return self.server_limits;
}

fn AsyncWsEchoHandler.has_server_events(): bool {
    return false;
}

fn AsyncWsEchoHandler.emit_server_event(_event: &http::ServerEvent) {}

fn run_ws_1001_case(use_tls: bool, alpn_mode: websocket::WsAlpnMode) {
    let (lst, port) = bind_loopback();
    let entered = sync::AtomicShared::new(Atomic<bool>::new(false));
    var lim = http::ServerLimits::default();
    lim.workers = 2;
    let app = sync::AtomicShared::new(
        AsyncWsEchoHandler {
            entered: entered.clone(),
            expect_tls: use_tls,
            server_limits: lim,
        }
    );
    let stop = CancelSource::new();
    let tok = stop.context();

    var pin: u8[32] = [0; 32];
    var sctx_opt: sync::AtomicShared<tls::ServerContext>? = null;
    if (use_tls) {
        let alpns: StringView[2] = ["h2", "http/1.1"];
        let (sc, p_hash) = make_tls_pair(&alpns[..]);
        pin = p_hash;
        sctx_opt = sync::AtomicShared::new(move sc);
    }

    let app_srv = app.clone();
    let th = if let sc_shared = move sctx_opt {
        thread::start(
            fn [move app_srv, move lst, move sc_shared, move tok](): bool {
                return http_server::serve_async_tls_with_drain(
                    &app_srv,
                    &lst,
                    &sc_shared,
                    &tok,
                    Duration::from_secs(3)
                );
            }
        )
    } else {
        thread::start(
            fn [move app_srv, move lst, move tok](): bool {
                return http_server::serve_async_with_drain(
                    &app_srv,
                    &lst,
                    &tok,
                    Duration::from_secs(3)
                );
            }
        )
    };

    let cctx = Context::none().with_timeout(Duration::from_secs(5));
    let ccfg = if (use_tls) {
        websocket::WsClientConfig::new()
            .with_alpn(alpn_mode)
            .with_tls_config(tls::ClientConfig::new(tls::Trust::pinned_one(pin)))
    } else {
        websocket::WsClientConfig::new().with_alpn(alpn_mode)
    };
    let scheme = if (use_tls) { "wss" } else { "ws" };
    let url = make_url(scheme, port, "/ws");
    var ws_opt: websocket::WebSocket? = null;
    match websocket::connect_with(&cctx, url.view(), move ccfg) {
        ok(w) => { ws_opt = move w; },
        err(_) => {},
    }
    assert(ws_opt != null, "ws client connect");
    var ws = if let w = move ws_opt { move w } else { while (true) {} };
    while (!entered.get().load_explicit(.acquire)) {
        thread::sleep(Duration::from_millis(2));
    }

    match ws.send_text(&cctx, "ping-async") {
        ok() => {},
        err(_) => { assert(false, "ws send_text"); },
    }
    var got_echo = false;
    match ws.read_message(&cctx) {
        ok(m_opt) => {
            if let m = move m_opt {
                match move m {
                    .text { data } => { got_echo = data.view() == "pong:ping-async"; },
                    _ => {},
                }
            }
        },
        err(_) => {},
    }
    assert(got_echo, "ws echo before cancel");

    if (use_tls) {
        let deny_cfg = websocket::WsClientConfig::new()
            .with_alpn(alpn_mode)
            .with_tls_config(tls::ClientConfig::new(tls::Trust::pinned_one(pin)));
        let deny_url = make_url(scheme, port, "/deny");
        var deny_status: u16 = 0;
        match websocket::connect_with(&cctx, deny_url.view(), move deny_cfg) {
            ok(dw) => {
                discard move dw;
                assert(false, "expected 403 rejection on /deny");
            },
            err(we) => {
                deny_status = we.status_code;
            },
        }
        assert(deny_status == 403, "Extended CONNECT / H1 upgrade rejection preserved 403 status");
    }

    // Cancel server context -> triggers AsyncWebSocket.recv() error + shielded Close(1001).
    stop.cancel();
    var got_eof = false;
    match ws.read_message(&cctx) {
        ok(m) => { got_eof = m == null; },
        err(_) => {},
    }
    assert(got_eof, "peer received clean Close EOF on cancel");
    var code: u16 = 0;
    if let cf = ws.received_close() {
        if let c = cf.code {
            code = c;
        }
    }
    assert(code == 1001, "peer received Close(1001)");
    discard move ws;
    assert((move th).join(), "async ws server drained cleanly");
}

fn test_g3_5_async_ws_graceful_1001_h1_tls_h2() {
    run_ws_1001_case(false, .http1_only);
    run_ws_1001_case(true, .http1_only);
    run_ws_1001_case(true, .h2_only);
}

struct AsyncWsPushHandler: http_server::AsyncHandler {
    tx_slot: sync::AtomicShared<sync::Mutex<websocket::AsyncWsSender?>>;
    max_send_buf: usize;
    server_limits: http::ServerLimits;
}

async fn AsyncWsPushHandler.handle(ex: &mut http::Exchange): http::Response {
    var ws_opt: websocket::AsyncWebSocket? = null;
    match await (*ex).upgrade_ws(websocket::WsServerConfig::new()) {
        ok(w) => { ws_opt = move w; },
        err(_) => { return http::Response::text(400, "bad ws"); },
    }
    var ws = if let w = move ws_opt { move w } else { return http::Response::text(500, "err"); };
    ws.set_max_send_buffer_bytes(self.max_send_buf);
    let tx = ws.sender();
    {
        var g = self.tx_slot.get().lock();
        *g.get_mut() = move tx;
    }

    while (true) {
        var msg_opt: websocket::Message? = null;
        var failed = false;
        match await ws.recv() {
            ok(m) => { msg_opt = move m; },
            err(_) => { failed = true; },
        }
        if (failed || msg_opt == null) {
            break;
        }
    }
    let close_op = ws.close_if_open(1001, "going away");
    discard await task::shield_for(Duration::from_secs(2), move close_op);
    return http::Response::text(200, "");
}

fn AsyncWsPushHandler.limits(): http::ServerLimits {
    return self.server_limits;
}

fn AsyncWsPushHandler.has_server_events(): bool {
    return false;
}

fn AsyncWsPushHandler.emit_server_event(_event: &http::ServerEvent) {}

fn run_ws_cross_thread_push_case(use_tls: bool, alpn_mode: websocket::WsAlpnMode) {
    let (lst, port) = bind_loopback();
    let tx_slot: sync::AtomicShared<sync::Mutex<websocket::AsyncWsSender?>> =
        sync::AtomicShared::new(sync::Mutex<websocket::AsyncWsSender?>::new(null));
    var lim = http::ServerLimits::default();
    lim.workers = 2;
    let app = sync::AtomicShared::new(
        AsyncWsPushHandler {
            tx_slot: tx_slot.clone(),
            max_send_buf: websocket::DEFAULT_WS_MAX_SEND_BUFFER_BYTES,
            server_limits: lim,
        }
    );
    let stop = CancelSource::new();
    let tok = stop.context();

    var pin: u8[32] = [0; 32];
    var sctx_opt: sync::AtomicShared<tls::ServerContext>? = null;
    if (use_tls) {
        let alpns: StringView[2] = ["h2", "http/1.1"];
        let (sc, p_hash) = make_tls_pair(&alpns[..]);
        pin = p_hash;
        sctx_opt = sync::AtomicShared::new(move sc);
    }

    let app_srv = app.clone();
    let th = if let sc_shared = move sctx_opt {
        thread::start(
            fn [move app_srv, move lst, move sc_shared, move tok](): bool {
                return http_server::serve_async_tls_with_drain(
                    &app_srv,
                    &lst,
                    &sc_shared,
                    &tok,
                    Duration::from_secs(3)
                );
            }
        )
    } else {
        thread::start(
            fn [move app_srv, move lst, move tok](): bool {
                return http_server::serve_async_with_drain(
                    &app_srv,
                    &lst,
                    &tok,
                    Duration::from_secs(3)
                );
            }
        )
    };

    let cctx = Context::none().with_timeout(Duration::from_secs(5));
    let ccfg = if (use_tls) {
        websocket::WsClientConfig::new()
            .with_alpn(alpn_mode)
            .with_tls_config(tls::ClientConfig::new(tls::Trust::pinned_one(pin)))
    } else {
        websocket::WsClientConfig::new().with_alpn(alpn_mode)
    };
    let scheme = if (use_tls) { "wss" } else { "ws" };
    let url = make_url(scheme, port, "/ws");
    var ws_opt: websocket::WebSocket? = null;
    match websocket::connect_with(&cctx, url.view(), move ccfg) {
        ok(w) => { ws_opt = move w; },
        err(_) => {},
    }
    assert(ws_opt != null, "ws push client connect");
    var ws = if let w = move ws_opt { move w } else { while (true) {} };

    var tx_opt: websocket::AsyncWsSender? = null;
    while (tx_opt == null) {
        {
            var g = tx_slot.get().lock();
            if let s = g.get() {
                tx_opt = (*s).clone();
            }
        }
        if (tx_opt == null) {
            thread::sleep(Duration::from_millis(2));
        }
    }
    let tx = if let t = move tx_opt { move t } else { while (true) {} };
    assert(tx.max_send_buffer_bytes() == websocket::DEFAULT_WS_MAX_SEND_BUFFER_BYTES, "default tx cap");

    // Let shard park completely idle in AsyncWebSocket.recv() before pushing from another OS thread.
    thread::sleep(Duration::from_millis(25));
    let push_started = Instant::now();
    let tx_bg = tx.clone();
    let pusher = thread::start(
        fn [move tx_bg](): bool {
            match tx_bg.send_text("hub-push-hello") {
                ok() => {},
                err(_) => { return false; },
            }
            var bin = ArrayList<u8>::new();
            bin.push(11);
            bin.push(22);
            bin.push(33);
            match tx_bg.send_binary(bin.as_slice()) {
                ok() => {},
                err(_) => { return false; },
            }
            match tx_bg.close(1000, "hub-bye") {
                ok() => {},
                err(_) => { return false; },
            }
            return true;
        }
    );

    var got_txt = false;
    match ws.read_message(&cctx) {
        ok(m_opt) => {
            if let m = move m_opt {
                match move m {
                    .text { data } => { got_txt = data.view() == "hub-push-hello"; },
                    _ => {},
                }
            }
        },
        err(_) => {},
    }
    let wake_elapsed = push_started.elapsed();
    assert(got_txt, "client received cross-thread pushed text");
    assert(wake_elapsed < Duration::from_secs(2), "cross-thread push woke idle shard promptly");

    var got_bin = false;
    match ws.read_message(&cctx) {
        ok(m_opt) => {
            if let m = move m_opt {
                match move m {
                    .binary { data } => {
                        got_bin = data.len() == 3 && data[0] == 11 && data[1] == 22 && data[2] == 33;
                    },
                    _ => {},
                }
            }
        },
        err(_) => {},
    }
    assert(got_bin, "client received cross-thread pushed binary");

    var got_eof = false;
    match ws.read_message(&cctx) {
        ok(m) => { got_eof = m == null; },
        err(_) => {},
    }
    assert(got_eof, "client received clean Close from AsyncWsSender.close");
    var close_code: u16 = 0;
    if let cf = ws.received_close() {
        if let c = cf.code {
            close_code = c;
        }
    }
    assert(close_code == 1000, "client received Close(1000) from AsyncWsSender.close");
    assert((move pusher).join(), "background pusher thread succeeded");
    discard move ws;
    stop.cancel();
    assert((move th).join(), "push server drained cleanly");
}

fn test_async_ws_sender_cross_thread_push() {
    run_ws_cross_thread_push_case(false, .http1_only);
    run_ws_cross_thread_push_case(true, .h2_only);
}

fn test_async_ws_bounded_send_buffer_backpressure() {
    let (lst, port) = bind_loopback();
    let tx_slot: sync::AtomicShared<sync::Mutex<websocket::AsyncWsSender?>> =
        sync::AtomicShared::new(sync::Mutex<websocket::AsyncWsSender?>::new(null));
    var lim = http::ServerLimits::default();
    lim.workers = 1;
    let cap: usize = 512;
    let app = sync::AtomicShared::new(
        AsyncWsPushHandler {
            tx_slot: tx_slot.clone(),
            max_send_buf: cap,
            server_limits: lim,
        }
    );
    let stop = CancelSource::new();
    let tok = stop.context();
    let app_srv = app.clone();
    let th = thread::start(
        fn [move app_srv, move lst, move tok](): bool {
            return http_server::serve_async_with_drain(
                &app_srv,
                &lst,
                &tok,
                Duration::from_secs(3)
            );
        }
    );

    let cctx = Context::none().with_timeout(Duration::from_secs(5));
    let url = make_url("ws", port, "/ws");
    var ws_opt: websocket::WebSocket? = null;
    match websocket::connect_with(&cctx, url.view(), websocket::WsClientConfig::new()) {
        ok(w) => { ws_opt = move w; },
        err(_) => {},
    }
    assert(ws_opt != null, "bounded tx client connect");
    // Client intentionally stalls and never calls read_message.
    var stalled_client = if let w = move ws_opt { move w } else { while (true) {} };

    var tx_opt: websocket::AsyncWsSender? = null;
    while (tx_opt == null) {
        {
            var g = tx_slot.get().lock();
            if let s = g.get() {
                tx_opt = (*s).clone();
            }
        }
        if (tx_opt == null) {
            thread::sleep(Duration::from_millis(2));
        }
    }
    let tx = if let t = move tx_opt { move t } else { while (true) {} };
    assert(tx.max_send_buffer_bytes() == cap, "configured max_send_buffer_bytes");

    // 1. Frame larger than cap must immediately fail with backpressure (would_block).
    var big = ArrayList<u8>::new();
    big.resize(cap + 64, 0x41);
    var big_would_block = false;
    match tx.send_binary(big.as_slice()) {
        ok() => {},
        err(we) => {
            if let ik = we.io_kind {
                big_would_block = match ik {
                    .would_block => true,
                    _ => false,
                };
            }
        },
    }
    assert(big_would_block, "oversized frame rejected with would_block backpressure");
    assert(tx.buffered_bytes() <= cap, "buffer never exceeds cap after oversized rejection");

    // 2. Flood smaller frames against stalled reader until backpressure triggers.
    var chunk = ArrayList<u8>::new();
    chunk.resize(200, 0x42);
    var hit_backpressure = false;
    var i: usize = 0;
    while (i < 20000) {
        match tx.send_binary(chunk.as_slice()) {
            ok() => {},
            err(we) => {
                if let ik = we.io_kind {
                    hit_backpressure = match ik {
                        .would_block => true,
                        _ => false,
                    };
                }
                break;
            },
        }
        i += 1;
    }
    assert(hit_backpressure, "stalled reader triggered bounded tx backpressure");
    assert(tx.buffered_bytes() <= cap, "buffered_bytes bounded by max_send_buffer_bytes");

    // 3. Cleanly close the slow consumer even while send buffer is full.
    match tx.close(1008, "slow consumer") {
        ok() => {},
        err(_) => { assert(false, "tx.close on slow consumer"); },
    }
    assert(tx.is_closed(), "sender marked closed after close()");
    discard move stalled_client;
    stop.cancel();
    assert((move th).join(), "bounded tx server drained cleanly");
}

fn find_header_value(raw: StringView, key: StringView): String? {
    let rb = raw.bytes();
    let kb = key.bytes();
    var i: usize = 0;
    while (i + kb.len() < rb.len()) {
        var matched = true;
        var j: usize = 0;
        while (j < kb.len()) {
            var a = rb[i + j];
            var b = kb[j];
            if (a >= 65 && a <= 90) { a += 32; }
            if (b >= 65 && b <= 90) { b += 32; }
            if (a != b) {
                matched = false;
                break;
            }
            j += 1;
        }
        if (matched && rb[i + kb.len()] == 58) {
            var start = i + kb.len() + 1;
            while (start < rb.len() && (rb[start] == 32 || rb[start] == 9)) {
                start += 1;
            }
            var end = start;
            while (end < rb.len() && rb[end] != 13 && rb[end] != 10) {
                end += 1;
            }
            var out = ArrayList<u8>::new();
            out.extend_from_slice(rb[start..end]);
            match String::from_utf8(move out) {
                ok(s) => { return move s; },
                err(_) => { return null; },
            }
        }
        i += 1;
    }
    return null;
}

fn test_ws_mid_fragment_idle_timeout_safety() {
    // Part A: WsConnCore mid-fragment abort clears partial buffer and fails closed.
    {
        var core = ws_core::WsConnCore::new(.server);
        // Masked client non-FIN text fragment ("hi"): fin=0, opcode=1, mask=1, len=2, key=0,0,0,0, payload="hi"
        var frag1: u8[8] = [0x01, 0x82, 0x00, 0x00, 0x00, 0x00, 0x68, 0x69];
        core.feed((&frag1)[..]);
        var ev_is_null = false;
        match core.poll_event() {
            ok(ev) => { ev_is_null = ev == null; },
            err(_) => {},
        }
        assert(ev_is_null, "WsConnCore waits for continuation after non-FIN fragment");
        assert(core.in_fragment(), "WsConnCore tracks active fragment");
        core.abort_fragment();
        assert(!core.in_fragment(), "abort_fragment resets fragment state");
        assert(core.buffered_bytes() == 0, "abort_fragment releases buffered bytes");
        var post_abort_proto = false;
        match core.poll_event() {
            ok(_) => {},
            err(we) => { post_abort_proto = we.kind == .protocol; },
        }
        assert(post_abort_proto, "WsConnCore fails closed after abort_fragment");
    }

    // Part B: Real TCP WebSocket.read_message mid-fragment idle timeout fails closed without corruption.
    let (lst, port) = bind_loopback();
    let release_srv = sync::AtomicShared::new(Atomic<bool>::new(false));
    let release_w = release_srv.clone();
    let srv_th = thread::start(
        fn [move lst, move release_w](): bool {
            var stream_opt: tcp::TcpStream? = null;
            match lst.accept() {
                ok(pair) => { stream_opt = move pair.0; },
                err(_) => { return false; },
            }
            var stream = if let s = move stream_opt { move s } else { return false; };
            var req_buf = ArrayList<u8>::new();
            var tmp: u8[1024] = [0; 1024];
            while (req_buf.len() < 4096) {
                match stream.read(&mut tmp[..]) {
                    ok(n) => {
                        if (n == 0) { break; }
                        req_buf.extend_from_slice((&tmp)[0..n]);
                        let view = String::from_utf8_lossy(req_buf.as_slice());
                        if (find_header_value(view.view(), "sec-websocket-key") != null) {
                            break;
                        }
                    },
                    err(_) => { return false; },
                }
            }
            let req_str = String::from_utf8_lossy(req_buf.as_slice());
            let key = if let k = find_header_value(req_str.view(), "sec-websocket-key") {
                move k
            } else {
                return false;
            };
            let accept = websocket::compute_accept_key(key.view());
            var resp = String::from("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: ");
            resp.push_str(accept.view());
            resp.push_str("\r\n\r\n");
            match io_stream::write_all(&mut stream, resp.view().bytes()) {
                ok() => {},
                err(_) => { return false; },
            }
            // Send unmasked server non-FIN text fragment ("part1"), then stall without continuation!
            var frag_wire: u8[7] = [0x01, 0x05, 0x70, 0x61, 0x72, 0x74, 0x31];
            match io_stream::write_all(&mut stream, (&frag_wire)[..]) {
                ok() => {},
                err(_) => { return false; },
            }
            while (!release_w.get().load_explicit(.acquire)) {
                thread::sleep(Duration::from_millis(5));
            }
            return true;
        }
    );

    let cctx = Context::none().with_timeout(Duration::from_secs(5));
    let url = make_url("ws", port, "/frag");
    var ws_opt: websocket::WebSocket? = null;
    match websocket::connect_with(&cctx, url.view(), websocket::WsClientConfig::new()) {
        ok(w) => { ws_opt = move w; },
        err(_) => {},
    }
    assert(ws_opt != null, "mid-fragment client connect");
    var ws = if let w = move ws_opt { move w } else { while (true) {} };

    let idle_ctx = Context::none().with_timeout(Duration::from_millis(120));
    var timed_out = false;
    match ws.read_message(&idle_ctx) {
        ok(_) => {},
        err(we) => {
            timed_out = we.kind == .timeout;
        },
    }
    assert(timed_out, "mid-fragment read_message returned timeout");
    assert(ws.is_closed(), "mid-fragment timeout marked WebSocket failed-closed");

    // Subsequent read_message must fail closed immediately with protocol error (no frame corruption).
    var failed_closed = false;
    match ws.read_message(&cctx) {
        ok(_) => {},
        err(we) => {
            failed_closed = we.kind == .protocol;
        },
    }
    assert(failed_closed, "subsequent read_message after mid-fragment timeout fails closed");

    release_srv.get().store_explicit(true, .release);
    discard move ws;
    assert((move srv_th).join(), "raw fragment server thread exited cleanly");
}

fn main(): i32 {
    test_async_h1_client_redirects_cancel();
    test_async_tls_h1_and_h2_client();
    test_g3_5_async_ws_graceful_1001_h1_tls_h2();
    test_async_ws_sender_cross_thread_push();
    test_async_ws_bounded_send_buffer_backpressure();
    test_ws_mid_fragment_idle_timeout_safety();
    return 0;
}
'''


    class G51AsyncServerTests(unittest.TestCase):
        def test_debug_and_release(self) -> None:
            with tempfile.TemporaryDirectory() as td:
                root = Path(td)
                src = root / "main.agni"
                src.write_text(SRC, encoding="utf-8")

                env = os.environ.copy()
                env["AGNI_STDLIB_DIR"] = str(REPO / "stdlib")
                env["AGNI_STD_CACHE"] = str(root / "std-cache")
                env["AGNI_DAEMON"] = "off"
                env["AGNI_COLOR"] = "never"
                if vs := find_vendor_stage():
                    env.setdefault("AGNI_INTERNAL_VENDOR_ROOT", str(vs))

                for mode_name, extra_flags in (("debug", []), ("release", ["--release"])):
                    with self.subTest(mode=mode_name):
                        exe = root / f"main_{mode_name}{EXE}"
                        cache = root / f"cache_{mode_name}"
                        cmd = [
                            str(AGNI),
                            "build",
                            str(src),
                            "-o",
                            str(exe),
                            "--cache-root",
                            str(cache),
                            *extra_flags,
                        ]
                        build = subprocess.run(cmd, cwd=root, env=env, capture_output=True, text=True, timeout=180)
                        self.assertEqual(build.returncode, 0, (mode_name, build.stdout, build.stderr))
                        run = subprocess.run([str(exe)], cwd=root, env=env, capture_output=True, text=True, timeout=45)
                        self.assertEqual(run.returncode, 0, (mode_name, run.stdout, run.stderr))

    return [("AsyncServerTests", G51AsyncServerTests)]


def _section_pqc_primitives() -> list[tuple[str, type[unittest.TestCase]]]:
    """End-to-end and OpenSSL 3.6.0 interop tests for std::crypto::mlkem and std::crypto::mldsa.

Usage: python tests/test_pqc_primitives.py <path/to/agni>

Covers:
- All 3 ML-KEM sets (512, 768, 1024): sizes, keygen, clone, encap/decap, implicit rejection,
  raw validation, SPKI DER/PEM, seed-only PKCS#8 DER/PEM, redacted descriptions.
- All 3 ML-DSA sets (44, 65, 87): sizes, keygen, from_seed determinism, pure sign/verify with
  empty and 0..255 byte contexts, context > 255 rejection, raw validation, SPKI DER/PEM,
  seed-only PKCS#8 DER/PEM, redacted descriptions.
- Strict RFC 9935 / RFC 9881 DER/PEM negative cases: trailing bytes, NULL params, v1 version,
  expanded-only (0x04) and combined (0x30) PKCS#8 -> unsupported, wrong family, bad unused bits,
  oversized DER/PEM bounds, multi-block PEM, trailing PEM garbage, label mismatches.
- Bidirectional OpenSSL 3.6.0 cross-implementation interop across all 6 parameter sets
  (skipped explicitly only if OpenSSL 3.6+ is unavailable).
- Compile-fail tests asserting secret types are move-only and lack Eq.
"""

    import os
    from pathlib import Path
    import shutil
    import subprocess
    import sys
    import tempfile

    OPENSSL_CANDIDATES = [
        Path(r"C:\openssl\bin\openssl.exe"),
        Path(shutil.which("openssl") or ""),
    ]


    def find_openssl_35() -> Path | None:
        for cand in OPENSSL_CANDIDATES:
            if not cand or not cand.is_file():
                continue
            r = subprocess.run([str(cand), "version"], capture_output=True, text=True)
            if r.returncode != 0:
                continue
            parts = r.stdout.strip().split()
            if len(parts) >= 2 and parts[0] == "OpenSSL":
                ver = parts[1].split(".")
                try:
                    major, minor = int(ver[0]), int(ver[1])
                except (IndexError, ValueError):
                    continue
                if (major, minor) >= (3, 5):
                    return cand
        return None


    def compile_and_run(agni: Path, work: Path, name: str, source: str, args: list[str] | None = None) -> subprocess.CompletedProcess[str]:
        src = work / f"{name}.agni"
        exe = work / (f"{name}.exe" if os.name == "nt" else name)
        src.write_text(source, encoding="utf-8")
        env = os.environ.copy()
        env.setdefault("AGNI_DAEMON", "off")
        b = subprocess.run([str(agni), "build", str(src), "-o", str(exe), "--no-daemon"],
                           capture_output=True, text=True, env=env, timeout=180)
        if b.returncode != 0:
            raise RuntimeError(f"build failed for {name}:\n{b.stdout}\n{b.stderr}")
        run = subprocess.run([str(exe), *(args or [])], capture_output=True, text=True, env=env, timeout=120)
        return run


    def expect_compile_fail(agni: Path, work: Path, name: str, source: str) -> None:
        src = work / f"{name}.agni"
        src.write_text(source, encoding="utf-8")
        env = os.environ.copy()
        env.setdefault("AGNI_DAEMON", "off")
        r = subprocess.run([str(agni), "check", str(src), "--no-daemon"],
                           capture_output=True, text=True, env=env, timeout=120)
        if r.returncode == 0:
            raise RuntimeError(f"expected compile-fail for {name}, but check succeeded")
        print(f"ok   compile-fail {name}")


    CORE_TEST = r"""module main;

import std::collection::array_list::ArrayList;
import std::crypto::CryptoError;
import std::crypto::mldsa;
import std::crypto::mlkem;
import std::string::StringView;

fn check_mlkem_set(
    set: mlkem::ParameterSet,
    pub_len: usize,
    priv_len: usize,
    ct_len: usize,
    desc: StringView
) fails CryptoError {
    assert(set.public_key_len() == pub_len, "kem pub len");
    assert(set.private_key_len() == priv_len, "kem priv len");
    assert(set.seed_len() == 64, "kem seed len");
    assert(set.ciphertext_len() == ct_len, "kem ct len");
    assert(set.shared_secret_len() == 32, "kem ss len");
    assert(set.description() == desc, "kem desc");

    let dk = try mlkem::DecapsulationKey::generate(set);
    assert(dk.description() == "DecapsulationKey(redacted)", "dk redacted");
    assert(dk.parameter_set() == set, "dk set");

    let ek = dk.encapsulation_key();
    let ek2 = ek.clone();
    assert(ek == ek2, "ek clone eq");
    assert(ek.as_bytes().len() == pub_len, "ek raw len");

    // Raw public key round-trip.
    let ek_raw = try mlkem::EncapsulationKey::from_bytes(set, ek.as_bytes());
    assert(ek == ek_raw, "ek raw rt");

    // Wrong length raw import -> invalid_length.
    var short_buf: u8[4] = [0; 4];
    match mlkem::EncapsulationKey::from_bytes(set, (&short_buf)[0..4]) {
        ok(_) => { assert(false, "short ek must fail"); },
        err(e) => {
            match e {
                .invalid_length => {},
                _ => { assert(false, "want invalid_length for short ek"); },
            }
        },
    }

    // Encapsulate / decapsulate round-trip.
    let enc = try ek.encapsulate();
    assert(enc.ciphertext.as_bytes().len() == ct_len, "ct len");
    assert(enc.ciphertext.parameter_set() == set, "ct set");
    assert(enc.shared_secret.len() == 32, "ss len");
    assert(enc.shared_secret.description() == "SharedSecret(redacted)", "ss redacted");

    let ss_recv = try dk.decapsulate(&enc.ciphertext);
    assert(ss_recv.matches(enc.shared_secret.expose()), "ss match");

    // Implicit rejection: flip 1 bit of ciphertext -> decapsulate succeeds with different secret.
    var tampered = ArrayList<u8>::with_capacity(ct_len);
    tampered.extend_from_slice(enc.ciphertext.as_bytes());
    let t0 = tampered.as_slice()[0];
    tampered.as_mut_slice()[0] = t0 ^ 0x01;
    let bad_ct = try mlkem::Ciphertext::from_bytes(set, tampered.as_slice());
    let ss_rej = try dk.decapsulate(&bad_ct);
    assert(!ss_rej.matches(enc.shared_secret.expose()), "implicit rejection differs");

    // SPKI DER & PEM round-trip.
    let spki_der = try ek.to_spki_der();
    let ek_der = try mlkem::EncapsulationKey::from_spki_der(spki_der.as_slice());
    assert(ek == ek_der, "ek spki der rt");

    let spki_pem = try ek.to_spki_pem();
    let ek_pem = try mlkem::EncapsulationKey::from_spki_pem(spki_pem.view().bytes());
    assert(ek == ek_pem, "ek spki pem rt");

    // PKCS#8 seed-only DER & PEM round-trip (exact 86 bytes).
    let p8_der = try dk.export_pkcs8_der();
    assert(p8_der.len() == 86, "mlkem pkcs8 seed der len 86");
    let dk_der = try mlkem::DecapsulationKey::from_pkcs8_der(p8_der.expose());
    assert(dk_der.encapsulation_key() == ek, "dk pkcs8 der pub match");
    let ss_der = try dk_der.decapsulate(&enc.ciphertext);
    assert(ss_der.matches(enc.shared_secret.expose()), "dk pkcs8 der decap");

    let p8_pem = try dk.export_pkcs8_pem();
    let dk_pem = try mlkem::DecapsulationKey::from_pkcs8_pem(p8_pem.expose());
    assert(dk_pem.encapsulation_key() == ek, "dk pkcs8 pem pub match");

    return ok();
}

fn check_mldsa_set(
    set: mldsa::ParameterSet,
    pub_len: usize,
    priv_len: usize,
    sig_len: usize,
    desc: StringView
) fails CryptoError {
    assert(set.public_key_len() == pub_len, "dsa pub len");
    assert(set.private_key_len() == priv_len, "dsa priv len");
    assert(set.seed_len() == 32, "dsa seed len");
    assert(set.signature_len() == sig_len, "dsa sig len");
    assert(set.description() == desc, "dsa desc");

    let sk = try mldsa::SigningKey::generate(set);
    assert(sk.description() == "SigningKey(redacted)", "sk redacted");
    assert(sk.parameter_set() == set, "sk set");

    let vk = sk.verifying_key();
    let vk2 = vk.clone();
    assert(vk == vk2, "vk clone eq");
    assert(vk.as_bytes().len() == pub_len, "vk raw len");

    // Deterministic from_seed.
    var seed: u8[32] = [0x42; 32];
    seed[0] = (pub_len & 0xFF) as u8;
    let sk_s1 = try mldsa::SigningKey::from_seed(set, &seed);
    let sk_s2 = try mldsa::SigningKey::from_seed(set, &seed);
    assert(sk_s1.verifying_key() == sk_s2.verifying_key(), "from_seed deterministic");

    // Sign & verify empty message and context.
    let empty_msg: u8[0] = [];
    let sig_empty = try sk.sign((&empty_msg)[0..0]);
    assert(sig_empty.as_bytes().len() == sig_len, "sig len");
    try vk.verify((&empty_msg)[0..0], &sig_empty);

    // Sign & verify with context string.
    let msg = "agni-pqc-test-message".bytes();
    let ctx = "example/v1".bytes();
    let sig_ctx = try sk.sign_with_context(msg, ctx);
    try vk.verify_with_context(msg, &sig_ctx, ctx);

    // Wrong context -> bad_signature.
    match vk.verify_with_context(msg, &sig_ctx, "example/v2".bytes()) {
        ok() => { assert(false, "wrong ctx must fail"); },
        err(e) => {
            match e {
                .bad_signature => {},
                _ => { assert(false, "want bad_signature for wrong ctx"); },
            }
        },
    }

    // Wrong message -> bad_signature.
    match vk.verify_with_context("tampered".bytes(), &sig_ctx, ctx) {
        ok() => { assert(false, "wrong msg must fail"); },
        err(e) => {
            match e {
                .bad_signature => {},
                _ => { assert(false, "want bad_signature for wrong msg"); },
            }
        },
    }

    // 1-bit flipped signature -> bad_signature.
    var bad_sig_bytes = ArrayList<u8>::with_capacity(sig_len);
    bad_sig_bytes.extend_from_slice(sig_ctx.as_bytes());
    let s10 = bad_sig_bytes.as_slice()[10];
    bad_sig_bytes.as_mut_slice()[10] = s10 ^ 0x01;
    let bad_sig = try mldsa::Signature::from_bytes(set, bad_sig_bytes.as_slice());
    match vk.verify_with_context(msg, &bad_sig, ctx) {
        ok() => { assert(false, "flipped sig must fail"); },
        err(e) => {
            match e {
                .bad_signature => {},
                _ => { assert(false, "want bad_signature for flipped sig"); },
            }
        },
    }

    // Context 255 bytes succeeds; 256 bytes -> params_out_of_range.
    var ctx255: u8[255] = [0xAB; 255];
    let sig255 = try sk.sign_with_context(msg, &ctx255);
    try vk.verify_with_context(msg, &sig255, &ctx255);

    var ctx256: u8[256] = [0xAB; 256];
    match sk.sign_with_context(msg, &ctx256) {
        ok(_) => { assert(false, "ctx 256 sign must fail"); },
        err(e) => {
            match e {
                .params_out_of_range => {},
                _ => { assert(false, "want params_out_of_range on sign ctx 256"); },
            }
        },
    }
    match vk.verify_with_context(msg, &sig255, &ctx256) {
        ok() => { assert(false, "ctx 256 verify must fail"); },
        err(e) => {
            match e {
                .params_out_of_range => {},
                _ => { assert(false, "want params_out_of_range on verify ctx 256"); },
            }
        },
    }

    // SPKI DER & PEM round-trip.
    let spki_der = try vk.to_spki_der();
    let vk_der = try mldsa::VerifyingKey::from_spki_der(spki_der.as_slice());
    assert(vk == vk_der, "vk spki der rt");

    let spki_pem = try vk.to_spki_pem();
    let vk_pem = try mldsa::VerifyingKey::from_spki_pem(spki_pem.view().bytes());
    assert(vk == vk_pem, "vk spki pem rt");

    // PKCS#8 seed-only DER & PEM round-trip (exact 54 bytes).
    let p8_der = try sk.export_pkcs8_der();
    assert(p8_der.len() == 54, "mldsa pkcs8 seed der len 54");
    let sk_der = try mldsa::SigningKey::from_pkcs8_der(p8_der.expose());
    assert(sk_der.verifying_key() == vk, "sk pkcs8 der pub match");
    let sig_rt = try sk_der.sign_with_context(msg, ctx);
    try vk.verify_with_context(msg, &sig_rt, ctx);

    let p8_pem = try sk.export_pkcs8_pem();
    let sk_pem = try mldsa::SigningKey::from_pkcs8_pem(p8_pem.expose());
    assert(sk_pem.verifying_key() == vk, "sk pkcs8 pem pub match");

    return ok();
}

fn check_negative_codecs() fails CryptoError {
    let dk768 = try mlkem::DecapsulationKey::generate(.ml_kem_768);
    let ek768 = dk768.encapsulation_key();
    let sk65 = try mldsa::SigningKey::generate(.ml_dsa_65);
    let vk65 = sk65.verifying_key();

    // Cross-set mismatches -> params_out_of_range.
    let dk512 = try mlkem::DecapsulationKey::generate(.ml_kem_512);
    let enc768 = try ek768.encapsulate();
    match dk512.decapsulate(&enc768.ciphertext) {
        ok(_) => { assert(false, "cross-set decap must fail"); },
        err(e) => {
            match e {
                .params_out_of_range => {},
                _ => { assert(false, "want params_out_of_range cross-set decap"); },
            }
        },
    }
    let sk44 = try mldsa::SigningKey::generate(.ml_dsa_44);
    let sig65 = try sk65.sign("x".bytes());
    match sk44.verifying_key().verify("x".bytes(), &sig65) {
        ok() => { assert(false, "cross-set verify must fail"); },
        err(e) => {
            match e {
                .params_out_of_range => {},
                _ => { assert(false, "want params_out_of_range cross-set verify"); },
            }
        },
    }

    // Wrong family SPKI / PKCS#8 -> malformed.
    let vk65_spki = try vk65.to_spki_der();
    match mlkem::EncapsulationKey::from_spki_der(vk65_spki.as_slice()) {
        ok(_) => { assert(false, "mldsa spki in mlkem must fail"); },
        err(e) => {
            match e {
                .malformed => {},
                _ => { assert(false, "want malformed wrong family spki"); },
            }
        },
    }
    let sk65_p8 = try sk65.export_pkcs8_der();
    match mlkem::DecapsulationKey::from_pkcs8_der(sk65_p8.expose()) {
        ok(_) => { assert(false, "mldsa pkcs8 in mlkem must fail"); },
        err(e) => {
            match e {
                .malformed => {},
                _ => { assert(false, "want malformed wrong family pkcs8"); },
            }
        },
    }

    // Trailing byte on SPKI and PKCS#8 -> malformed.
    var trailing_p8 = ArrayList<u8>::new();
    trailing_p8.extend_from_slice(sk65_p8.expose());
    trailing_p8.push(0x00);
    match mldsa::SigningKey::from_pkcs8_der(trailing_p8.as_slice()) {
        ok(_) => { assert(false, "trailing byte pkcs8 must fail"); },
        err(e) => {
            match e {
                .malformed => {},
                _ => { assert(false, "want malformed trailing byte pkcs8"); },
            }
        },
    }

    // Non-v0 version in PKCS#8 -> malformed (byte index 4 is version value).
    var v1_p8 = ArrayList<u8>::new();
    v1_p8.extend_from_slice(sk65_p8.expose());
    v1_p8.as_mut_slice()[4] = 0x01;
    match mldsa::SigningKey::from_pkcs8_der(v1_p8.as_slice()) {
        ok(_) => { assert(false, "v1 pkcs8 must fail"); },
        err(e) => {
            match e {
                .malformed => {},
                _ => { assert(false, "want malformed v1 pkcs8"); },
            }
        },
    }

    // AlgorithmIdentifier with NULL parameter (05 00) -> malformed.
    var null_param_p8: u8[56] = [
        0x30, 0x36, 0x02, 0x01, 0x00,
        0x30, 0x0D, 0x06, 0x09, 0x60, 0x86, 0x48, 0x01, 0x65, 0x03, 0x04, 0x03, 0x12, 0x05, 0x00,
        0x04, 0x22, 0x80, 0x20,
        0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0
    ];
    match mldsa::SigningKey::from_pkcs8_der(&null_param_p8) {
        ok(_) => { assert(false, "null param pkcs8 must fail"); },
        err(e) => {
            match e {
                .malformed => {},
                _ => { assert(false, "want malformed null param pkcs8"); },
            }
        },
    }

    // Expanded-only inner OCTET STRING (0x04) -> unsupported.
    var expanded_p8: u8[54] = [0; 54];
    var i: usize = 0;
    while (i < 54) {
        expanded_p8[i] = sk65_p8.expose()[i];
        i += 1;
    }
    expanded_p8[20] = 0x04;
    match mldsa::SigningKey::from_pkcs8_der(&expanded_p8) {
        ok(_) => { assert(false, "expanded pkcs8 must fail"); },
        err(e) => {
            match e {
                .unsupported => {},
                _ => { assert(false, "want unsupported expanded pkcs8"); },
            }
        },
    }

    // Combined inner SEQUENCE (0x30) -> unsupported.
    var combined_p8: u8[54] = [0; 54];
    i = 0;
    while (i < 54) {
        combined_p8[i] = sk65_p8.expose()[i];
        i += 1;
    }
    combined_p8[20] = 0x30;
    match mldsa::SigningKey::from_pkcs8_der(&combined_p8) {
        ok(_) => { assert(false, "combined pkcs8 must fail"); },
        err(e) => {
            match e {
                .unsupported => {},
                _ => { assert(false, "want unsupported combined pkcs8"); },
            }
        },
    }

    // Non-zero unused bits in SPKI BIT STRING -> malformed.
    var bad_unused = ArrayList<u8>::new();
    bad_unused.extend_from_slice(vk65_spki.as_slice());
    // Header: 30 82 07 b2 | 30 0b 06 09 <9> | 03 82 07 a1 <unused_bits=index 21>
    bad_unused.as_mut_slice()[21] = 0x01;
    match mldsa::VerifyingKey::from_spki_der(bad_unused.as_slice()) {
        ok(_) => { assert(false, "nonzero unused bits must fail"); },
        err(e) => {
            match e {
                .malformed => {},
                _ => { assert(false, "want malformed unused bits"); },
            }
        },
    }

    // Oversized DER (> 16384B) -> invalid_length.
    var big_der = ArrayList<u8>::new();
    big_der.resize_zeroed(16385);
    match mldsa::VerifyingKey::from_spki_der(big_der.as_slice()) {
        ok(_) => { assert(false, "oversized der must fail"); },
        err(e) => {
            match e {
                .invalid_length => {},
                _ => { assert(false, "want invalid_length oversized der"); },
            }
        },
    }

    // Oversized PEM (> 32768B) -> invalid_length.
    var big_pem = ArrayList<u8>::new();
    big_pem.resize_zeroed(32769);
    match mldsa::VerifyingKey::from_spki_pem(big_pem.as_slice()) {
        ok(_) => { assert(false, "oversized pem must fail"); },
        err(e) => {
            match e {
                .invalid_length => {},
                _ => { assert(false, "want invalid_length oversized pem"); },
            }
        },
    }

    // Wrong PEM label -> malformed.
    let spki_pem = try vk65.to_spki_pem();
    match mldsa::SigningKey::from_pkcs8_pem(spki_pem.view().bytes()) {
        ok(_) => { assert(false, "public pem in private import must fail"); },
        err(e) => {
            match e {
                .malformed => {},
                _ => { assert(false, "want malformed wrong pem label"); },
            }
        },
    }

    // Trailing garbage after PEM footer -> malformed.
    var garbage_pem = ArrayList<u8>::new();
    garbage_pem.extend_from_slice(spki_pem.view().bytes());
    garbage_pem.extend_from_slice("EXTRA\n".bytes());
    match mldsa::VerifyingKey::from_spki_pem(garbage_pem.as_slice()) {
        ok(_) => { assert(false, "trailing pem garbage must fail"); },
        err(e) => {
            match e {
                .malformed => {},
                _ => { assert(false, "want malformed trailing pem garbage"); },
            }
        },
    }

    // Multiple PEM blocks -> malformed.
    var double_pem = ArrayList<u8>::new();
    double_pem.extend_from_slice(spki_pem.view().bytes());
    double_pem.extend_from_slice(spki_pem.view().bytes());
    match mldsa::VerifyingKey::from_spki_pem(double_pem.as_slice()) {
        ok(_) => { assert(false, "double pem must fail"); },
        err(e) => {
            match e {
                .malformed => {},
                _ => { assert(false, "want malformed double pem"); },
            }
        },
    }

    return ok();
}

fn main(): i32 {
    match check_mlkem_set(.ml_kem_512, 800, 1632, 768, "ML-KEM-512") {
        ok() => {},
        err(_) => { assert(false, "ml_kem_512 failed"); },
    }
    match check_mlkem_set(.ml_kem_768, 1184, 2400, 1088, "ML-KEM-768") {
        ok() => {},
        err(_) => { assert(false, "ml_kem_768 failed"); },
    }
    match check_mlkem_set(.ml_kem_1024, 1568, 3168, 1568, "ML-KEM-1024") {
        ok() => {},
        err(_) => { assert(false, "ml_kem_1024 failed"); },
    }
    match check_mldsa_set(.ml_dsa_44, 1312, 2560, 2420, "ML-DSA-44") {
        ok() => {},
        err(_) => { assert(false, "ml_dsa_44 failed"); },
    }
    match check_mldsa_set(.ml_dsa_65, 1952, 4032, 3309, "ML-DSA-65") {
        ok() => {},
        err(_) => { assert(false, "ml_dsa_65 failed"); },
    }
    match check_mldsa_set(.ml_dsa_87, 2592, 4896, 4627, "ML-DSA-87") {
        ok() => {},
        err(_) => { assert(false, "ml_dsa_87 failed"); },
    }
    match check_negative_codecs() {
        ok() => {},
        err(_) => { assert(false, "negative codecs failed"); },
    }
    return 0;
}
"""

    INTEROP_TOOL = r"""module main;

import std::collection::array_list::ArrayList;
import std::crypto::CryptoError;
import std::crypto::mldsa;
import std::crypto::mlkem;
import std::env;
import std::ffi::OsString;
import std::fs;
import std::string::String;
import std::string::StringView;

fn read_all(path: StringView): ArrayList<u8> {
    match fs::read_bytes(path) {
        ok(b) => { return b; },
        err(_) => { assert(false, "read_bytes failed"); while (true) {} },
    }
}

fn write_all(path: StringView, data: Slice<u8>) {
    match fs::write_file(path, data) {
        ok() => {},
        err(_) => { assert(false, "write_file failed"); },
    }
}

fn arg_str(s: &OsString): StringView {
    match s.to_str() {
        ok(v) => { return v; },
        err(_) => { assert(false, "non-utf8 arg"); while (true) {} },
    }
}

fn parse_kem(name: StringView): mlkem::ParameterSet {
    if (name == "ML-KEM-512") { return .ml_kem_512; }
    if (name == "ML-KEM-768") { return .ml_kem_768; }
    if (name == "ML-KEM-1024") { return .ml_kem_1024; }
    assert(false, "unknown kem set");
    while (true) {}
}

fn parse_dsa(name: StringView): mldsa::ParameterSet {
    if (name == "ML-DSA-44") { return .ml_dsa_44; }
    if (name == "ML-DSA-65") { return .ml_dsa_65; }
    if (name == "ML-DSA-87") { return .ml_dsa_87; }
    assert(false, "unknown dsa set");
    while (true) {}
}

fn main(): i32 {
    let args = env::args();
    assert(args.len() >= 2, "missing cmd");
    let cmd = arg_str(&args[1]);

    if (cmd == "reject-combined-kem") {
        let data = read_all(arg_str(&args[2]));
        match mlkem::DecapsulationKey::from_pkcs8_der(data.as_slice()) {
            ok(_) => { return 2; },
            err(e) => {
                return match e {
                    .unsupported => 0,
                    _ => 3,
                };
            },
        }
    }
    if (cmd == "reject-combined-dsa") {
        let data = read_all(arg_str(&args[2]));
        match mldsa::SigningKey::from_pkcs8_der(data.as_slice()) {
            ok(_) => { return 2; },
            err(e) => {
                return match e {
                    .unsupported => 0,
                    _ => 3,
                };
            },
        }
    }
    if (cmd == "kem-decap") {
        // args: kem-decap priv.der priv.pem pub.der pub.pem ct.bin ss_out.bin
        let priv_der = read_all(arg_str(&args[2]));
        let priv_pem = read_all(arg_str(&args[3]));
        let pub_der = read_all(arg_str(&args[4]));
        let pub_pem = read_all(arg_str(&args[5]));
        let ct_bytes = read_all(arg_str(&args[6]));
        match mlkem::DecapsulationKey::from_pkcs8_der(priv_der.as_slice()) {
            ok(dk) => {
                let dk2 = match mlkem::DecapsulationKey::from_pkcs8_pem(priv_pem.as_slice()) {
                    ok(k) => move k,
                    err(_) => { return 10; },
                };
                let ek = match mlkem::EncapsulationKey::from_spki_der(pub_der.as_slice()) {
                    ok(k) => move k,
                    err(_) => { return 11; },
                };
                let ek2 = match mlkem::EncapsulationKey::from_spki_pem(pub_pem.as_slice()) {
                    ok(k) => move k,
                    err(_) => { return 12; },
                };
                if (!(dk.encapsulation_key() == ek) || !(dk2.encapsulation_key() == ek2)) {
                    return 13;
                }
                let ct = match mlkem::Ciphertext::from_bytes(dk.parameter_set(), ct_bytes.as_slice()) {
                    ok(c) => move c,
                    err(_) => { return 14; },
                };
                let ss = match dk.decapsulate(&ct) {
                    ok(s) => move s,
                    err(_) => { return 15; },
                };
                write_all(arg_str(&args[7]), ss.expose());
                return 0;
            },
            err(_) => { return 16; },
        }
    }
    if (cmd == "kem-gen-encap") {
        // args: kem-gen-encap SET priv.der priv.pem pub.der pub.pem ct.bin ss.bin
        let set = parse_kem(arg_str(&args[2]));
        let dk = match mlkem::DecapsulationKey::generate(set) {
            ok(k) => move k,
            err(_) => { return 20; },
        };
        let p8_der = match dk.export_pkcs8_der() { ok(b) => move b, err(_) => { return 21; } };
        let p8_pem = match dk.export_pkcs8_pem() { ok(b) => move b, err(_) => { return 22; } };
        let spki_der = match dk.encapsulation_key().to_spki_der() { ok(b) => move b, err(_) => { return 23; } };
        let spki_pem = match dk.encapsulation_key().to_spki_pem() { ok(b) => move b, err(_) => { return 24; } };
        let enc = match dk.encapsulation_key().encapsulate() { ok(e) => move e, err(_) => { return 25; } };
        write_all(arg_str(&args[3]), p8_der.expose());
        write_all(arg_str(&args[4]), p8_pem.expose());
        write_all(arg_str(&args[5]), spki_der.as_slice());
        write_all(arg_str(&args[6]), spki_pem.view().bytes());
        write_all(arg_str(&args[7]), enc.ciphertext.as_bytes());
        write_all(arg_str(&args[8]), enc.shared_secret.expose());
        return 0;
    }
    if (cmd == "dsa-verify") {
        // args: dsa-verify priv.der priv.pem pub.der pub.pem msg.bin ctx.bin sig.bin
        let priv_der = read_all(arg_str(&args[2]));
        let priv_pem = read_all(arg_str(&args[3]));
        let pub_der = read_all(arg_str(&args[4]));
        let pub_pem = read_all(arg_str(&args[5]));
        let msg = read_all(arg_str(&args[6]));
        let ctx = read_all(arg_str(&args[7]));
        let sig_bytes = read_all(arg_str(&args[8]));
        let sk = match mldsa::SigningKey::from_pkcs8_der(priv_der.as_slice()) {
            ok(k) => move k,
            err(_) => { return 30; },
        };
        let sk2 = match mldsa::SigningKey::from_pkcs8_pem(priv_pem.as_slice()) {
            ok(k) => move k,
            err(_) => { return 31; },
        };
        let vk = match mldsa::VerifyingKey::from_spki_der(pub_der.as_slice()) {
            ok(k) => move k,
            err(_) => { return 32; },
        };
        let vk2 = match mldsa::VerifyingKey::from_spki_pem(pub_pem.as_slice()) {
            ok(k) => move k,
            err(_) => { return 33; },
        };
        if (!(sk.verifying_key() == vk) || !(sk2.verifying_key() == vk2)) {
            return 34;
        }
        let sig = match mldsa::Signature::from_bytes(vk.parameter_set(), sig_bytes.as_slice()) {
            ok(s) => move s,
            err(_) => { return 35; },
        };
        match vk.verify_with_context(msg.as_slice(), &sig, ctx.as_slice()) {
            ok() => { return 0; },
            err(_) => { return 36; },
        }
    }
    if (cmd == "dsa-gen-sign") {
        // args: dsa-gen-sign SET priv.der priv.pem pub.der pub.pem msg.bin ctx.bin sig.bin
        let set = parse_dsa(arg_str(&args[2]));
        let sk = match mldsa::SigningKey::generate(set) { ok(k) => move k, err(_) => { return 40; } };
        let msg = read_all(arg_str(&args[7]));
        let ctx = read_all(arg_str(&args[8]));
        let p8_der = match sk.export_pkcs8_der() { ok(b) => move b, err(_) => { return 41; } };
        let p8_pem = match sk.export_pkcs8_pem() { ok(b) => move b, err(_) => { return 42; } };
        let spki_der = match sk.verifying_key().to_spki_der() { ok(b) => move b, err(_) => { return 43; } };
        let spki_pem = match sk.verifying_key().to_spki_pem() { ok(b) => move b, err(_) => { return 44; } };
        let sig = match sk.sign_with_context(msg.as_slice(), ctx.as_slice()) { ok(s) => move s, err(_) => { return 45; } };
        write_all(arg_str(&args[3]), p8_der.expose());
        write_all(arg_str(&args[4]), p8_pem.expose());
        write_all(arg_str(&args[5]), spki_der.as_slice());
        write_all(arg_str(&args[6]), spki_pem.view().bytes());
        write_all(arg_str(&args[9]), sig.as_bytes());
        return 0;
    }
    return 99;
}
"""


    def run_openssl(ossl: Path, *args: str) -> None:
        r = subprocess.run([str(ossl), *args], capture_output=True, text=True, timeout=60)
        if r.returncode != 0:
            raise RuntimeError(f"openssl {' '.join(args)} failed (rc={r.returncode}):\n{r.stderr}")


    def test_openssl_interop(agni: Path, work: Path, ossl: Path) -> None:
        exe = work / ("pqc_interop.exe" if os.name == "nt" else "pqc_interop")
        src = work / "pqc_interop.agni"
        src.write_text(INTEROP_TOOL, encoding="utf-8")
        env = os.environ.copy()
        env.setdefault("AGNI_DAEMON", "off")
        b = subprocess.run([str(agni), "build", str(src), "-o", str(exe), "--no-daemon"],
                           capture_output=True, text=True, env=env, timeout=180)
        if b.returncode != 0:
            raise RuntimeError(f"build failed for pqc_interop:\n{b.stdout}\n{b.stderr}")

        def run_tool(*args: str) -> None:
            r = subprocess.run([str(exe), *args], capture_output=True, text=True, env=env, timeout=60)
            if r.returncode != 0:
                raise RuntimeError(f"pqc_interop {' '.join(args)} failed rc={r.returncode}: {r.stdout}{r.stderr}")

        for alg in ("ML-KEM-512", "ML-KEM-768", "ML-KEM-1024"):
            d = work / f"ossl_{alg}"
            d.mkdir()
            # Direction 1: OpenSSL keygen/encap -> Agni import & decap.
            comb_der = d / "combined.der"
            seed_der = d / "seed.der"
            seed_pem = d / "seed.pem"
            pub_der = d / "pub.der"
            pub_pem = d / "pub.pem"
            ct_bin = d / "ct.bin"
            ss_ossl = d / "ss_ossl.bin"
            ss_agni = d / "ss_agni.bin"
            run_openssl(ossl, "genpkey", "-algorithm", alg, "-outform", "DER", "-out", str(comb_der))
            run_tool("reject-combined-kem", str(comb_der))
            run_openssl(ossl, "pkey", "-in", str(comb_der), "-inform", "DER", "-outform", "DER",
                        "-out", str(seed_der), "-provparam", "ml-kem.output_formats=seed-only")
            run_openssl(ossl, "pkey", "-in", str(comb_der), "-inform", "DER", "-outform", "PEM",
                        "-out", str(seed_pem), "-provparam", "ml-kem.output_formats=seed-only")
            run_openssl(ossl, "pkey", "-in", str(seed_der), "-inform", "DER", "-pubout", "-outform", "DER", "-out", str(pub_der))
            run_openssl(ossl, "pkey", "-in", str(seed_der), "-inform", "DER", "-pubout", "-outform", "PEM", "-out", str(pub_pem))
            run_openssl(ossl, "pkeyutl", "-encap", "-pubin", "-inkey", str(pub_der), "-keyform", "DER",
                        "-out", str(ct_bin), "-secret", str(ss_ossl))
            run_tool("kem-decap", str(seed_der), str(seed_pem), str(pub_der), str(pub_pem), str(ct_bin), str(ss_agni))
            if ss_ossl.read_bytes() != ss_agni.read_bytes():
                raise RuntimeError(f"{alg}: OpenSSL->Agni shared secret mismatch")

            # Direction 2: Agni keygen/export/encap -> OpenSSL import & decap.
            a_priv_der = d / "a_priv.der"
            a_priv_pem = d / "a_priv.pem"
            a_pub_der = d / "a_pub.der"
            a_pub_pem = d / "a_pub.pem"
            a_ct = d / "a_ct.bin"
            a_ss = d / "a_ss.bin"
            o_ss = d / "o_ss.bin"
            run_tool("kem-gen-encap", alg, str(a_priv_der), str(a_priv_pem), str(a_pub_der), str(a_pub_pem), str(a_ct), str(a_ss))
            run_openssl(ossl, "pkeyutl", "-decap", "-inkey", str(a_priv_der), "-keyform", "DER",
                        "-in", str(a_ct), "-secret", str(o_ss))
            if a_ss.read_bytes() != o_ss.read_bytes():
                raise RuntimeError(f"{alg}: Agni->OpenSSL DER shared secret mismatch")
            o_ss2 = d / "o_ss2.bin"
            run_openssl(ossl, "pkeyutl", "-decap", "-inkey", str(a_priv_pem), "-keyform", "PEM",
                        "-in", str(a_ct), "-secret", str(o_ss2))
            if a_ss.read_bytes() != o_ss2.read_bytes():
                raise RuntimeError(f"{alg}: Agni->OpenSSL PEM shared secret mismatch")
            print(f"ok   interop {alg} (OpenSSL 3.6+ <-> Agni)")

        for alg in ("ML-DSA-44", "ML-DSA-65", "ML-DSA-87"):
            d = work / f"ossl_{alg}"
            d.mkdir()
            comb_der = d / "combined.der"
            seed_der = d / "seed.der"
            seed_pem = d / "seed.pem"
            pub_der = d / "pub.der"
            pub_pem = d / "pub.pem"
            msg_bin = d / "msg.bin"
            empty_ctx = d / "empty.ctx"
            ctx_bin = d / "ctx.bin"
            sig_empty = d / "sig_empty.bin"
            sig_ctx = d / "sig_ctx.bin"
            msg_bin.write_bytes(b"cross-impl ML-DSA payload")
            empty_ctx.write_bytes(b"")
            ctx_bin.write_bytes(b"agni/openssl/v1")

            run_openssl(ossl, "genpkey", "-algorithm", alg, "-outform", "DER", "-out", str(comb_der))
            run_tool("reject-combined-dsa", str(comb_der))
            run_openssl(ossl, "pkey", "-in", str(comb_der), "-inform", "DER", "-outform", "DER",
                        "-out", str(seed_der), "-provparam", "ml-dsa.output_formats=seed-only")
            run_openssl(ossl, "pkey", "-in", str(comb_der), "-inform", "DER", "-outform", "PEM",
                        "-out", str(seed_pem), "-provparam", "ml-dsa.output_formats=seed-only")
            run_openssl(ossl, "pkey", "-in", str(seed_der), "-inform", "DER", "-pubout", "-outform", "DER", "-out", str(pub_der))
            run_openssl(ossl, "pkey", "-in", str(seed_der), "-inform", "DER", "-pubout", "-outform", "PEM", "-out", str(pub_pem))

            # Direction 1: OpenSSL sign -> Agni verify (empty + non-empty context).
            run_openssl(ossl, "pkeyutl", "-sign", "-rawin", "-inkey", str(seed_der), "-keyform", "DER",
                        "-in", str(msg_bin), "-out", str(sig_empty))
            run_tool("dsa-verify", str(seed_der), str(seed_pem), str(pub_der), str(pub_pem),
                     str(msg_bin), str(empty_ctx), str(sig_empty))
            run_openssl(ossl, "pkeyutl", "-sign", "-rawin", "-inkey", str(seed_der), "-keyform", "DER",
                        "-pkeyopt", "context-string:agni/openssl/v1",
                        "-in", str(msg_bin), "-out", str(sig_ctx))
            run_tool("dsa-verify", str(seed_der), str(seed_pem), str(pub_der), str(pub_pem),
                     str(msg_bin), str(ctx_bin), str(sig_ctx))

            # Direction 2: Agni keygen/export/sign -> OpenSSL verify (empty + non-empty context).
            for label, cfile, cargs in (
                ("empty-ctx", empty_ctx, []),
                ("with-ctx", ctx_bin, ["-pkeyopt", "context-string:agni/openssl/v1"]),
            ):
                a_priv_der = d / f"a_priv_{label}.der"
                a_priv_pem = d / f"a_priv_{label}.pem"
                a_pub_der = d / f"a_pub_{label}.der"
                a_pub_pem = d / f"a_pub_{label}.pem"
                a_sig = d / f"a_sig_{label}.bin"
                run_tool("dsa-gen-sign", alg, str(a_priv_der), str(a_priv_pem), str(a_pub_der),
                         str(a_pub_pem), str(msg_bin), str(cfile), str(a_sig))
                run_openssl(ossl, "pkeyutl", "-verify", "-rawin", "-pubin", "-inkey", str(a_pub_der),
                            "-keyform", "DER", *cargs, "-in", str(msg_bin), "-sigfile", str(a_sig))
                run_openssl(ossl, "pkeyutl", "-verify", "-rawin", "-pubin", "-inkey", str(a_pub_pem),
                            "-keyform", "PEM", *cargs, "-in", str(msg_bin), "-sigfile", str(a_sig))
                # Verify OpenSSL accepts Agni-exported private DER/PEM.
                test_sig = d / f"o_sig_{label}.bin"
                run_openssl(ossl, "pkeyutl", "-sign", "-rawin", "-inkey", str(a_priv_der), "-keyform", "DER",
                            *cargs, "-in", str(msg_bin), "-out", str(test_sig))
                run_openssl(ossl, "pkeyutl", "-verify", "-rawin", "-pubin", "-inkey", str(a_pub_pem),
                            "-keyform", "PEM", *cargs, "-in", str(msg_bin), "-sigfile", str(test_sig))
            print(f"ok   interop {alg} (OpenSSL 3.6+ <-> Agni)")


    def main() -> int:
        if len(sys.argv) < 2:
            print("usage: test_pqc_primitives.py <path/to/agni>", file=sys.stderr)
            return 2
        agni = get_compiler()
        with tempfile.TemporaryDirectory(prefix="agni-pqc-") as tmp:
            work = Path(tmp)
            r = compile_and_run(agni, work, "pqc_core", CORE_TEST)
            if r.returncode != 0:
                raise RuntimeError(f"pqc_core failed rc={r.returncode}:\n{r.stdout}\n{r.stderr}")
            print("ok   pqc_core (all 6 sets + negative codecs)")

            expect_compile_fail(
                agni, work, "cf_dk_copy",
                "module main;\nimport std::crypto::mlkem;\n"
                "fn f(k: mlkem::DecapsulationKey) { let a = k; let b = k; discard a; discard b; }\n"
            )
            expect_compile_fail(
                agni, work, "cf_ss_copy",
                "module main;\nimport std::crypto::mlkem;\n"
                "fn f(s: mlkem::SharedSecret) { let a = s; let b = s; discard a; discard b; }\n"
            )
            expect_compile_fail(
                agni, work, "cf_sk_copy",
                "module main;\nimport std::crypto::mldsa;\n"
                "fn f(k: mldsa::SigningKey) { let a = k; let b = k; discard a; discard b; }\n"
            )
            expect_compile_fail(
                agni, work, "cf_ss_eq",
                "module main;\nimport std::crypto::mlkem;\n"
                "fn f(a: mlkem::SharedSecret, b: mlkem::SharedSecret): bool { return a == b; }\n"
            )

            ossl = find_openssl_35()
            if ossl is None:
                print("SKIP OpenSSL 3.5+ interop (host OpenSSL < 3.5 or missing)")
            else:
                test_openssl_interop(agni, work, ossl)

        print("test_pqc_primitives: ok")
        return 0

    class _WrappedScriptTests(unittest.TestCase):
        def test_pqc_primitives(self) -> None:
            _old_argv = sys.argv
            try:
                sys.argv = ['pqc_primitives', str(get_compiler()), str(get_work_dir() / 'pqc_primitives')]
                rc = main()
            finally:
                sys.argv = _old_argv
            if isinstance(rc, int):
                self.assertEqual(rc, 0)

    return [("PqcPrimitivesTests", _WrappedScriptTests)]


def _section_pqc_tls_http() -> list[tuple[str, type[unittest.TestCase]]]:
    """Stage 3 PQC TLS tests: policy decision table, sync/async loopback, OpenSSL 3.6.0 interop, HTTP/WS strict checks."""


    import os
    from pathlib import Path
    import shutil
    import socket
    import subprocess
    import sys
    import tempfile
    import threading
    import time
    import unittest


    ROOT = _AGNI_REPO_ROOT
    STD_ROOT = ROOT / "stdlib"


    def _resolve_compiler() -> Path:
        if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
            candidate = Path(str(get_compiler())).resolve(strict=True)
            if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
                str(get_compiler())
            return candidate
        if env := os.environ.get("AGNI_CLI", "").strip():
            return Path(env).resolve(strict=True)
        for build_dir in ("build-release", "build", "build-debug"):
            exe = "agni.exe" if os.name == "nt" else "agni"
            candidate = ROOT / build_dir / exe
            if candidate.is_file():
                return candidate.resolve()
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
            if (cand / "aws-lc" / "DEPS").is_file() or (cand / "aws-lc").is_dir():
                return cand
        return None


    def _openssl_supports_pqc_groups(openssl: Path) -> bool:
        try:
            res = subprocess.run(
                [str(openssl), "list", "-tls-groups"],
                capture_output=True,
                text=True,
                timeout=10,
            )
        except OSError:
            return False
        return res.returncode == 0 and "X25519MLKEM768" in res.stdout


    def _find_openssl() -> Path | None:
        for cand in (
            Path(r"C:\openssl\bin\openssl.exe"),
            Path(shutil.which("openssl") or ""),
        ):
            if cand and cand.is_file():
                return cand
        return None


    def _free_port() -> int:
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
            s.bind(("127.0.0.1", 0))
            return int(s.getsockname()[1])


    def _wait_for_port(port: int, timeout: float = 5.0) -> None:
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            try:
                with socket.create_connection(("127.0.0.1", port), timeout=0.2):
                    return
            except OSError:
                time.sleep(0.05)
        raise TimeoutError(f"port {port} did not open within {timeout}s")


    COMPILER = get_compiler()
    VENDOR_STAGE = _find_vendor_stage(COMPILER)
    OPENSSL = _find_openssl()


    class PqcTlsHttpTests(unittest.TestCase):
        @classmethod
        def setUpClass(cls) -> None:
            if VENDOR_STAGE is None:
                raise unittest.SkipTest("AWS-LC vendor-stage not found")
            cls.tmp = tempfile.TemporaryDirectory(prefix="agni_pqc_tls_")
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

        def run_bin(self, exe: Path, args: list[str] | None = None, timeout: float = 30.0) -> subprocess.CompletedProcess[str]:
            return subprocess.run(
                [str(exe), *(args or [])],
                cwd=self.root,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=timeout,
            )

        def test_policy_decision_table(self) -> None:
            src = r"""module main;
import std::net::tls_policy;
import std::process;

fn check(cond: bool, code: i64) {
    if (!cond) {
        process::exit(code);
    }
}

fn main() {
    // Group classification
    check(tls_policy::classify_group(0x11EC) == .hybrid, 1);
    check(tls_policy::classify_group(0x11EB) == .hybrid, 2);
    check(tls_policy::classify_group(0x11ED) == .hybrid, 3);
    check(tls_policy::classify_group(0x001D) == .classical, 4);
    check(tls_policy::classify_group(0x0017) == .classical, 5);
    check(tls_policy::classify_group(0x0018) == .classical, 6);
    check(tls_policy::classify_group(0x0019) == .classical, 7);
    check(tls_policy::classify_group(0x001E) == .classical, 8);
    check(tls_policy::classify_group(0x0200) == .pure_pq, 9);
    check(tls_policy::classify_group(0x0201) == .pure_pq, 10);
    check(tls_policy::classify_group(0x0202) == .pure_pq, 11);
    check(tls_policy::classify_group(0x0000) == .unknown, 12);
    check(tls_policy::classify_group(0x9999) == .unknown, 13);

    // Signature schemes
    check(tls_policy::is_ml_dsa_signature_scheme(0x0904), 14);
    check(tls_policy::is_ml_dsa_signature_scheme(0x0905), 15);
    check(tls_policy::is_ml_dsa_signature_scheme(0x0906), 16);
    check(!tls_policy::is_ml_dsa_signature_scheme(0x0403), 17);
    check(!tls_policy::is_ml_dsa_signature_scheme(0x0807), 18);
    check(!tls_policy::is_ml_dsa_signature_scheme(0), 19);

    // Names
    check(tls_policy::group_name(0x11EC) == "X25519MLKEM768", 20);
    check(tls_policy::group_name(0x11EB) == "SecP256r1MLKEM768", 21);
    check(tls_policy::group_name(0x11ED) == "SecP384r1MLKEM1024", 22);
    check(tls_policy::group_name(0x9999) == "unknown", 23);
    check(tls_policy::signature_scheme_name(0x0905) == "mldsa65", 24);
    check(tls_policy::signature_scheme_name(0x9999) == "unknown", 25);

    // 1. Fresh TLS 1.3 hybrid + classical cert (ECDSA P-256)
    let hyb_classical_cert = tls_policy::HandshakeInfo::from_wire(0x0304, false, 0x11EC, 0x0403);
    check(hyb_classical_cert.is_tls13(), 30);
    check(hyb_classical_cert.is_hybrid_key_exchange(), 31);
    check(!hyb_classical_cert.is_ml_dsa_peer_signature(), 32);
    check(tls_policy::evaluate_handshake_policy(.provider_default, .provider_default, &hyb_classical_cert) == .allow, 33);
    check(tls_policy::evaluate_handshake_policy(.prefer_hybrid, .provider_default, &hyb_classical_cert) == .allow, 34);
    check(tls_policy::evaluate_handshake_policy(.require_hybrid, .provider_default, &hyb_classical_cert) == .allow, 35);
    check(tls_policy::evaluate_handshake_policy(.require_hybrid, .require_ml_dsa, &hyb_classical_cert) == .reject_peer_signature, 36);
    check(tls_policy::evaluate_handshake_policy(.provider_default, .require_ml_dsa, &hyb_classical_cert) == .reject_peer_signature, 37);

    // 2. Fresh TLS 1.3 classical X25519 + ML-DSA-65 sig
    let cls_mldsa = tls_policy::HandshakeInfo::from_wire(0x0304, false, 0x001D, 0x0905);
    check(!cls_mldsa.is_hybrid_key_exchange(), 40);
    check(cls_mldsa.is_ml_dsa_peer_signature(), 41);
    check(tls_policy::evaluate_handshake_policy(.provider_default, .provider_default, &cls_mldsa) == .allow, 42);
    check(tls_policy::evaluate_handshake_policy(.prefer_hybrid, .provider_default, &cls_mldsa) == .allow, 43);
    check(tls_policy::evaluate_handshake_policy(.require_hybrid, .provider_default, &cls_mldsa) == .reject_group, 44);
    check(tls_policy::evaluate_handshake_policy(.provider_default, .require_ml_dsa, &cls_mldsa) == .allow, 45);
    check(tls_policy::evaluate_handshake_policy(.require_hybrid, .require_ml_dsa, &cls_mldsa) == .reject_group, 46);

    // 3. Fresh TLS 1.3 hybrid + ML-DSA-87 sig
    let both_ok = tls_policy::HandshakeInfo::from_wire(0x0304, false, 0x11ED, 0x0906);
    check(tls_policy::evaluate_handshake_policy(.require_hybrid, .require_ml_dsa, &both_ok) == .allow, 50);

    // 4. Pure PQ group does NOT satisfy require_hybrid
    let pure_pq = tls_policy::HandshakeInfo::from_wire(0x0304, false, 0x0201, 0x0904);
    check(pure_pq.group_class == .pure_pq, 60);
    check(tls_policy::evaluate_handshake_policy(.require_hybrid, .provider_default, &pure_pq) == .reject_group, 61);
    check(tls_policy::evaluate_handshake_policy(.prefer_hybrid, .provider_default, &pure_pq) == .allow, 62);

    // 5. Unknown / absent group rejected by require_hybrid
    let unknown_g = tls_policy::HandshakeInfo::from_wire(0x0304, false, 0x9999, 0x0403);
    check(unknown_g.group_class == .unknown, 70);
    check(tls_policy::evaluate_handshake_policy(.require_hybrid, .provider_default, &unknown_g) == .reject_group, 71);
    let absent_g = tls_policy::HandshakeInfo::from_wire(0x0304, false, 0, 0);
    check(absent_g.group_id == null, 72);
    check(absent_g.group_class == .unknown, 73);
    check(absent_g.peer_signature_scheme == null, 74);
    check(tls_policy::evaluate_handshake_policy(.require_hybrid, .provider_default, &absent_g) == .reject_group, 75);

    // 6. TLS 1.2 rejected by strict policies
    let tls12 = tls_policy::HandshakeInfo::from_wire(0x0303, false, 0x001D, 0x0403);
    check(!tls12.is_tls13(), 80);
    check(tls_policy::evaluate_handshake_policy(.provider_default, .provider_default, &tls12) == .allow, 81);
    check(tls_policy::evaluate_handshake_policy(.prefer_hybrid, .provider_default, &tls12) == .allow, 82);
    check(tls_policy::evaluate_handshake_policy(.require_hybrid, .provider_default, &tls12) == .reject_version, 83);
    check(tls_policy::evaluate_handshake_policy(.provider_default, .require_ml_dsa, &tls12) == .reject_version, 84);

    // 7. Resumed session clears fresh evidence and fails strict policies
    let resumed = tls_policy::HandshakeInfo::from_wire(0x0304, true, 0x11EC, 0x0905);
    check(resumed.resumed, 90);
    check(resumed.group_id == null, 91);
    check(resumed.group_class == .unknown, 92);
    check(resumed.peer_signature_scheme == null, 93);
    check(!resumed.is_hybrid_key_exchange(), 94);
    check(!resumed.is_ml_dsa_peer_signature(), 95);
    check(tls_policy::evaluate_handshake_policy(.provider_default, .provider_default, &resumed) == .allow, 96);
    check(tls_policy::evaluate_handshake_policy(.require_hybrid, .provider_default, &resumed) == .reject_resumed, 97);
    check(tls_policy::evaluate_handshake_policy(.provider_default, .require_ml_dsa, &resumed) == .reject_resumed, 98);
    check(tls_policy::evaluate_handshake_policy(.require_hybrid, .require_ml_dsa, &resumed) == .reject_resumed, 99);
}
"""
            exe = self.build_agni("policy_table", src)
            res = self.run_bin(exe)
            self.assertEqual(res.returncode, 0, (res.stdout, res.stderr))

        def test_config_validation_and_sync_async_loopback(self) -> None:
            src = r"""module main;
import std::context::Context;
import std::io;
import std::io::error as io_err;
import std::net::addr::SocketAddr;
import std::net::async_tcp;
import std::net::async_tls;
import std::net::async_tls::AsyncTlsStream;
import std::net::tcp::TcpListener;
import std::net::tcp::TcpStream;
import std::net::tls;
import std::process;
import std::string::String;
import std::string::StringView;
import std::sync::AtomicShared;
import std::task;
import std::task::local::LocalExecutor;
import std::task::local::Task;
import std::task::reactor::OsReactor;
import std::thread;
import std::time::duration::Duration;

fn check(cond: bool, code: i64) {
    if (!cond) {
        process::exit(code);
    }
}

fn check_invalid_client(cfg: tls::ClientConfig, code: i64) {
    match tls::ClientContext::new(move cfg) {
        ok(_) => {
            process::exit(code);
        },
        err(e) => {
            check(e.kind == .invalid_input, code + 100);
        },
    }
}

fn check_invalid_server(cfg: tls::ServerConfig, code: i64) {
    match tls::ServerContext::new(move cfg) {
        ok(_) => {
            process::exit(code);
        },
        err(e) => {
            check(e.kind == .invalid_input, code + 100);
        },
    }
}

fn run_sync_mode(policy: tls::KeyExchangePolicy, base_code: i64) {
    let names: StringView[1] = ["127.0.0.1"];
    let id = match tls::Identity::self_signed(&names[..], Duration::from_secs(3600)) {
        ok(i) => move i,
        err(_) => {
            process::exit(base_code);
        },
    };
    let pin = id.cert_hash();
    let scfg = tls::ServerConfig::new(move id).with_key_exchange(policy);
    let sctx = match tls::ServerContext::new(move scfg) {
        ok(c) => move c,
        err(_) => {
            process::exit(base_code + 1);
        },
    };
    let ccfg = tls::ClientConfig::new(tls::Trust::pinned_one(pin)).with_key_exchange(policy);
    let cctx = match tls::ClientContext::new(move ccfg) {
        ok(c) => move c,
        err(_) => {
            process::exit(base_code + 2);
        },
    };

    // Unstarted session reports null handshake_info
    let probe = match cctx.new_session("127.0.0.1") {
        ok(s) => move s,
        err(_) => {
            process::exit(base_code + 3);
        },
    };
    check(probe.handshake_info() == null, base_code + 4);
    discard move probe;

    let listener = match TcpListener::bind(SocketAddr::v4(127, 0, 0, 1, 0)) {
        ok(l) => move l,
        err(_) => {
            process::exit(base_code + 5);
        },
    };
    let port = match listener.local_addr() {
        ok(a) => a.port,
        err(_) => {
            process::exit(base_code + 6);
        },
    };
    let th = thread::start(fn [move listener, move sctx](): i64 {
        let tcp = match listener.accept() {
            ok((s, _)) => move s,
            err(_) => { return 10; },
        };
        var ts = match sctx.accept(move tcp) {
            ok(s) => move s,
            err(_) => { return 11; },
        };
        if let info = ts.handshake_info() {
            if (!info.is_tls13() || !info.is_hybrid_key_exchange() || info.resumed) {
                return 12;
            }
        } else {
            return 13;
        }
        var buf: u8[32] = [0; 32];
        let n = match ts.read(&mut buf[..]) {
            ok(k) => k,
            err(_) => { return 14; },
        };
        match ts.write(&buf[0..n]) {
            ok(_) => {},
            err(_) => { return 15; },
        }
        discard ts.flush();
        discard ts.shutdown();
        return 0;
    });

    let ctcp = match TcpStream::connect_host(&Context::none(), "127.0.0.1", port) {
        ok(s) => move s,
        err(_) => {
            process::exit(base_code + 7);
        },
    };
    var cts = match cctx.connect("127.0.0.1", move ctcp) {
        ok(s) => move s,
        err(_) => {
            process::exit(base_code + 8);
        },
    };
    if let info = cts.handshake_info() {
        check(info.is_tls13(), base_code + 9);
        check(info.is_hybrid_key_exchange(), base_code + 10);
        check(!info.resumed, base_code + 11);
        check(info.group_id != null, base_code + 12);
    } else {
        process::exit(base_code + 13);
    }
    let msg = "pqc-sync";
    match cts.write(msg.bytes()) {
        ok(n) => { check(n == msg.byte_len(), base_code + 14); },
        err(_) => { process::exit(base_code + 15); },
    }
    discard cts.flush();
    var rbuf: u8[32] = [0; 32];
    let rn = match cts.read(&mut rbuf[..]) {
        ok(k) => k,
        err(_) => { process::exit(base_code + 16); },
    };
    check(rn == msg.byte_len(), base_code + 17);
    discard cts.shutdown();
    let srv_rc = (move th).join();
    check(srv_rc == 0, base_code + 20 + srv_rc);
}

@task::local
async fn async_server_task(
    var listener: async_tcp::AsyncTcpListener,
    sctx: tls::ServerContext
): i64 {
    let tcp_res = await listener.accept();
    var tcp_opt: async_tcp::AsyncTcpStream? = null;
    match move tcp_res {
        ok(s) => { tcp_opt = move s; },
        err(e) => {
            discard io::println($"SRV_ACCEPT_ERR {e.description()}");
            return 20;
        },
    }
    let tcp = if let s = move tcp_opt { move s } else { return 20; };
    let sess = match sctx.new_session() {
        ok(s) => move s,
        err(_) => { return 26; },
    };
    if (sess.handshake_info() != null) {
        return 27;
    }
    let st = AsyncTlsStream<async_tcp::AsyncTcpStream>::unstarted(move tcp, move sess);
    var ats = match await async_tls::TlsConnectOp<async_tcp::AsyncTcpStream>::new(move st) {
        ok(s) => move s,
        err(_) => { return 21; },
    };
    if let info = ats.handshake_info() {
        if (!info.is_hybrid_key_exchange() || !info.is_tls13() || info.resumed) {
            return 22;
        }
    } else {
        return 23;
    }
    var buf: u8[32] = [0; 32];
    let n = match await ats.read(&mut buf[..]) {
        ok(k) => k,
        err(_) => { return 24; },
    };
    match await ats.write_all(&buf[0..n]) {
        ok() => {},
        err(_) => { return 25; },
    }
    discard await ats.shutdown();
    return 0;
}

@task::local
async fn async_client_task(port: u16, cctx: tls::ClientContext): i64 {
    let cctx_to = Context::timeout(Duration::from_secs(5));
    let ctcp_res = await async_tcp::AsyncTcpStream::connect(&cctx_to, SocketAddr::v4(127, 0, 0, 1, port));
    var ctcp_opt: async_tcp::AsyncTcpStream? = null;
    match move ctcp_res {
        ok(s) => { ctcp_opt = move s; },
        err(e) => {
            discard io::println($"CLI_CONN_ERR {e.description()}");
            return 6;
        },
    }
    let ctcp = if let s = move ctcp_opt { move s } else { return 6; };
    let sess = match cctx.new_session("127.0.0.1") {
        ok(s) => move s,
        err(_) => { return 16; },
    };
    if (sess.handshake_info() != null) {
        return 17;
    }
    let st = AsyncTlsStream<async_tcp::AsyncTcpStream>::unstarted(move ctcp, move sess);
    var cats = match await async_tls::TlsConnectOp<async_tcp::AsyncTcpStream>::new(move st) {
        ok(s) => move s,
        err(_) => { return 7; },
    };
    if let info = cats.handshake_info() {
        if (!info.is_hybrid_key_exchange() || !info.is_tls13() || info.resumed) {
            return 8;
        }
    } else {
        return 9;
    }
    let msg = "pqc-async";
    match await cats.write_all(msg.bytes()) {
        ok() => {},
        err(_) => { return 10; },
    }
    var rbuf: u8[32] = [0; 32];
    let rn = match await cats.read(&mut rbuf[..]) {
        ok(k) => k,
        err(_) => { return 11; },
    };
    if (rn != msg.byte_len()) {
        return 12;
    }
    discard await cats.shutdown();
    return 0;
}

@task::local
async fn run_async_require_hybrid(): i64 {
    let names: StringView[1] = ["127.0.0.1"];
    let id = match tls::Identity::self_signed(&names[..], Duration::from_secs(3600)) {
        ok(i) => move i,
        err(_) => { return 1; },
    };
    let pin = id.cert_hash();
    let scfg = tls::ServerConfig::new(move id).with_key_exchange(.require_hybrid);
    let sctx = match tls::ServerContext::new(move scfg) {
        ok(c) => move c,
        err(_) => { return 2; },
    };
    let ccfg = tls::ClientConfig::new(tls::Trust::pinned_one(pin)).with_key_exchange(.require_hybrid);
    let cctx = match tls::ClientContext::new(move ccfg) {
        ok(c) => move c,
        err(_) => { return 3; },
    };
    let listener = match async_tcp::AsyncTcpListener::bind(SocketAddr::v4(127, 0, 0, 1, 0)) {
        ok(l) => move l,
        err(_) => { return 4; },
    };
    let port = match listener.local_addr() {
        ok(a) => a.port,
        err(_) => { return 5; },
    };
    let srv_task = await task::spawn_local(async_server_task(move listener, move sctx));
    let cli_task = await task::spawn_local(async_client_task(port, move cctx));
    let src = await srv_task;
    let crc = await cli_task;
    if (src != 0) {
        return src;
    }
    return crc;
}

fn main() {
    // Client config validation (order-independent)
    check_invalid_client(tls::ClientConfig::system().with_max_version(.tls1_2).with_key_exchange(.prefer_hybrid), 1);
    check_invalid_client(tls::ClientConfig::system().with_key_exchange(.prefer_hybrid).with_max_version(.tls1_2), 2);
    check_invalid_client(tls::ClientConfig::system().with_max_version(.tls1_2).with_key_exchange(.require_hybrid), 3);
    check_invalid_client(tls::ClientConfig::system().with_key_exchange(.require_hybrid).with_max_version(.tls1_2), 4);
    check_invalid_client(tls::ClientConfig::system().with_max_version(.tls1_2).with_peer_signature(.require_ml_dsa), 5);
    check_invalid_client(tls::ClientConfig::system().with_key_exchange(.require_hybrid).without_cert_verify(), 6);
    check_invalid_client(tls::ClientConfig::system().without_cert_verify().with_key_exchange(.require_hybrid), 7);
    check_invalid_client(tls::ClientConfig::system().with_key_exchange(.require_hybrid).without_hostname_check(), 8);
    check_invalid_client(tls::ClientConfig::system().without_hostname_check().with_peer_signature(.require_ml_dsa), 9);

    // Server config validation
    let names: StringView[1] = ["127.0.0.1"];
    let id1 = match tls::Identity::self_signed(&names[..], Duration::from_secs(3600)) { ok(i) => move i, err(_) => { process::exit(10); } };
    check_invalid_server(tls::ServerConfig::new(move id1).with_max_version(.tls1_2).with_prefer_dummy_skip(), 11);
    let id2 = match tls::Identity::self_signed(&names[..], Duration::from_secs(3600)) { ok(i) => move i, err(_) => { process::exit(12); } };
    check_invalid_server(tls::ServerConfig::new(move id2).with_peer_signature(.require_ml_dsa), 13);

    // Sync loopback across all 3 modes
    run_sync_mode(.provider_default, 20);
    run_sync_mode(.prefer_hybrid, 50);
    run_sync_mode(.require_hybrid, 80);

    // Async loopback strict hybrid
    var reactor = match OsReactor::new() {
        ok(r) => move r,
        err(_) => { process::exit(138); },
    };
    var exec = LocalExecutor::new(16);
    var slot = Task::new(run_async_require_hybrid());
    check(exec.spawn_in(&mut slot), 139);
    match reactor.run_local(&mut exec) {
        ok() => {},
        err(_) => { process::exit(137); },
    }
    let arc = slot.take() ?? 99;
    check(arc == 0, 140 + arc);
}
"""
            # Replace placeholder helper in server config check cleanly
            src = src.replace(".with_prefer_dummy_skip()", ".with_key_exchange(.prefer_hybrid)")
            exe = self.build_agni("sync_async_loopback", src)
            res = self.run_bin(exe)
            self.assertEqual(res.returncode, 0, (res.stdout, res.stderr))

        def test_openssl_interop(self) -> None:
            if OPENSSL is None:
                self.skipTest("OpenSSL not available")
            if not _openssl_supports_pqc_groups(OPENSSL):
                self.skipTest("OpenSSL lacks X25519MLKEM768 hybrid group support (< 3.5)")
            # Generate CA + server leaf cert signed by CA with SAN IP:127.0.0.1,DNS:localhost
            ca_key = self.root / "ca.key"
            ca_pem = self.root / "ca.pem"
            srv_key = self.root / "srv.key"
            srv_csr = self.root / "srv.csr"
            srv_pem = self.root / "srv.pem"
            ext_cnf = self.root / "srv_ext.cnf"
            ext_cnf.write_text(
                "basicConstraints=critical,CA:FALSE\n"
                "keyUsage=critical,digitalSignature\n"
                "extendedKeyUsage=serverAuth\n"
                "subjectAltName=IP:127.0.0.1,DNS:localhost\n",
                encoding="utf-8",
            )
            for cmd in (
                [str(OPENSSL), "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:prime256v1",
                 "-nodes", "-keyout", str(ca_key), "-out", str(ca_pem), "-days", "2", "-subj", "/CN=AgniPqcTestCA"],
                [str(OPENSSL), "req", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:prime256v1",
                 "-nodes", "-keyout", str(srv_key), "-out", str(srv_csr), "-subj", "/CN=127.0.0.1"],
                [str(OPENSSL), "x509", "-req", "-in", str(srv_csr), "-CA", str(ca_pem), "-CAkey", str(ca_key),
                 "-CAcreateserial", "-out", str(srv_pem), "-days", "2", "-extfile", str(ext_cnf)],
            ):
                r = subprocess.run(cmd, capture_output=True, text=True, timeout=30)
                self.assertEqual(r.returncode, 0, f"openssl cert gen failed: {r.stderr}")

            client_src = r"""module main;
import std::context::Context;
import std::env;
import std::fs;
import std::io;
import std::net::tcp::TcpStream;
import std::net::tls;
import std::process;
import std::string::String;
import std::string::StringView;
import std::time::duration::Duration;

fn main() {
    let args = env::args();
    if (args.len() < 4) {
        process::exit(2);
    }
    let port_str = args[1].to_string_lossy();
    let mode_str = args[2].to_string_lossy();
    let ca_str = args[3].to_string_lossy();
    let port_s = port_str.view();
    let mode_s = mode_str.view();
    let ca_path = ca_str.view();
    var port: u16 = 0;
    let pbytes = port_s.bytes();
    var pi: usize = 0;
    while (pi < pbytes.len()) {
        port = port * 10 + ((pbytes[pi] - 48) as u16);
        pi += 1;
    }
    let ca_pem = match fs::read_bytes(ca_path) {
        ok(b) => move b,
        err(_) => { process::exit(3); },
    };
    let policy = if (mode_s == "require_hybrid") {
        tls::KeyExchangePolicy::require_hybrid
    } else if (mode_s == "prefer_hybrid") {
        tls::KeyExchangePolicy::prefer_hybrid
    } else {
        tls::KeyExchangePolicy::provider_default
    };
    let cfg = tls::ClientConfig::new(tls::Trust::from_ca_pem(ca_pem.as_slice())).with_key_exchange(policy);
    let ctx_res = tls::ClientContext::new(move cfg);
    var ctx_opt: tls::ClientContext? = null;
    match move ctx_res {
        ok(c) => {
            ctx_opt = move c;
        },
        err(e) => {
            discard io::println($"CTX_ERR {e.description()}");
            process::exit(4);
        },
    }
    let ctx = if let c = move ctx_opt { move c } else { process::exit(4); };
    let tcp = match TcpStream::connect_host(&Context::none(), "127.0.0.1", port) {
        ok(s) => move s,
        err(_) => { process::exit(5); },
    };
    let ts_res = ctx.connect("127.0.0.1", move tcp);
    var ts_opt: tls::TlsStream<TcpStream>? = null;
    match move ts_res {
        ok(s) => {
            ts_opt = move s;
        },
        err(e) => {
            var k = "other";
            if (e.kind == .policy_mismatch) {
                k = "policy_mismatch";
            } else if (e.kind == .handshake_failed) {
                k = "handshake_failed";
            } else if (e.kind == .certificate_invalid) {
                k = "certificate_invalid";
            }
            discard io::println($"CONNECT_ERR {k} {e.description()}");
            process::exit(10);
        },
    }
    var ts = if let s = move ts_opt { move s } else { process::exit(12); };
    if let info = ts.handshake_info() {
        let gid = info.group_id ?? 0;
        let cls = match info.group_class {
            .hybrid => "hybrid",
            .classical => "classical",
            .pure_pq => "pure_pq",
            .unknown => "unknown",
        };
        discard io::println($"OK ver={info.protocol_version_wire} gid={gid} class={cls} resumed={info.resumed}");
    } else {
        process::exit(11);
    }
    discard ts.write("HELLO_FROM_AGNI\n".bytes());
    discard ts.flush();
    var ebuf: u8[64] = [0; 64];
    match ts.read(&mut ebuf[..]) {
        ok(n) => {
            if (n > 0) {
                let echo = String::from_utf8_lossy(&ebuf[0..n]);
                discard io::println($"ECHO {echo.view()}");
            }
        },
        err(_) => {},
    }
    discard ts.shutdown();
}
"""
            client_exe = self.build_agni("ossl_client", client_src)

            def run_ossl_server_case(server_args: list[str], mode: str) -> tuple[subprocess.CompletedProcess[str], str]:
                port = _free_port()
                proc = subprocess.Popen(
                    [
                        str(OPENSSL), "s_server",
                        "-accept", f"127.0.0.1:{port}",
                        "-cert", str(srv_pem),
                        "-key", str(srv_key),
                        "-rev",
                        "-naccept", "1",
                        *server_args,
                    ],
                    stdin=subprocess.DEVNULL,
                    stdout=subprocess.PIPE,
                    stderr=subprocess.PIPE,
                    text=True,
                )
                try:
                    assert proc.stdout is not None
                    deadline = time.monotonic() + 5.0
                    while True:
                        if time.monotonic() > deadline:
                            raise TimeoutError("openssl s_server did not print ACCEPT")
                        line = proc.stdout.readline()
                        if not line:
                            if proc.poll() is not None:
                                raise RuntimeError(f"openssl s_server exited early: {proc.stderr.read() if proc.stderr else ''}")
                            time.sleep(0.02)
                            continue
                        if "ACCEPT" in line:
                            break
                    res = self.run_bin(client_exe, [str(port), mode, str(ca_pem)], timeout=15.0)
                    try:
                        srv_out, srv_err = proc.communicate(timeout=5.0)
                    except subprocess.TimeoutExpired:
                        proc.kill()
                        srv_out, srv_err = proc.communicate()
                    return res, srv_out + "\n" + srv_err
                finally:
                    if proc.poll() is None:
                        proc.kill()
                        proc.wait(timeout=5.0)

            # Each hybrid group individually
            for gname, expected_id in (
                ("X25519MLKEM768", 0x11EC),
                ("SecP256r1MLKEM768", 0x11EB),
                ("SecP384r1MLKEM1024", 0x11ED),
            ):
                res, srv_out = run_ossl_server_case(["-groups", gname], "require_hybrid")
                self.assertEqual(res.returncode, 0, f"{gname}: {res.stdout} {res.stderr} | srv={srv_out}")
                self.assertIn(f"gid={expected_id} class=hybrid resumed=false", res.stdout)
                self.assertIn("ECHO INGA_MORF_OLLEH", res.stdout)

            # Classical X25519 only: prefer_hybrid accepts & reports classical; require_hybrid rejects with zero app data
            res, srv_out = run_ossl_server_case(["-groups", "X25519"], "prefer_hybrid")
            self.assertEqual(res.returncode, 0, (res.stdout, res.stderr, srv_out))
            self.assertIn(f"gid={0x001D} class=classical resumed=false", res.stdout)
            self.assertIn("ECHO INGA_MORF_OLLEH", res.stdout)

            res, srv_out = run_ossl_server_case(["-groups", "X25519"], "require_hybrid")
            self.assertNotEqual(res.returncode, 0, (res.stdout, res.stderr))
            self.assertNotIn("ECHO ", res.stdout)

            # TLS 1.2 only: prefer_hybrid accepts TLS 1.2; require_hybrid rejects with zero app data
            res, srv_out = run_ossl_server_case(["-tls1_2"], "prefer_hybrid")
            self.assertEqual(res.returncode, 0, (res.stdout, res.stderr, srv_out))
            self.assertIn(f"ver={0x0303}", res.stdout)
            self.assertIn("ECHO INGA_MORF_OLLEH", res.stdout)

            res, srv_out = run_ossl_server_case(["-tls1_2"], "require_hybrid")
            self.assertNotEqual(res.returncode, 0, (res.stdout, res.stderr))
            self.assertNotIn("ECHO ", res.stdout)

            # Agni server (require_hybrid) vs OpenSSL s_client
            server_src = r"""module main;
import std::env;
import std::fs;
import std::io;
import std::string::String;
import std::net::addr::SocketAddr;
import std::net::tcp::TcpListener;
import std::net::tcp::TcpStream;
import std::net::tls;
import std::process;

fn main() {
    let args = env::args();
    if (args.len() < 4) { process::exit(2); }
    let pf_s = args[1].to_string_lossy();
    let cert_s = args[2].to_string_lossy();
    let key_s = args[3].to_string_lossy();
    let port_file = pf_s.view();
    let cert_pem = match fs::read_bytes(cert_s.view()) { ok(b) => move b, err(_) => { process::exit(3); } };
    let key_pem = match fs::read_bytes(key_s.view()) { ok(b) => move b, err(_) => { process::exit(4); } };
    let id = match tls::Identity::from_pem(cert_pem.as_slice(), key_pem.as_slice()) { ok(i) => move i, err(_) => { process::exit(5); } };
    let scfg = tls::ServerConfig::new(move id).with_key_exchange(.require_hybrid);
    let sctx = match tls::ServerContext::new(move scfg) { ok(c) => move c, err(_) => { process::exit(6); } };
    let listener = match TcpListener::bind(SocketAddr::v4(127, 0, 0, 1, 0)) { ok(l) => move l, err(_) => { process::exit(7); } };
    let port = match listener.local_addr() { ok(a) => a.port, err(_) => { process::exit(8); } };
    var ptxt = String::new();
    discard ptxt.try_write($"{port}");
    discard fs::write_file(port_file, ptxt.view().bytes());
    let tcp = match listener.accept() { ok((s, _)) => move s, err(_) => { process::exit(9); } };
    let ts_res = sctx.accept(move tcp);
    var ts_opt: tls::TlsStream<TcpStream>? = null;
    match move ts_res {
        ok(s) => {
            ts_opt = move s;
        },
        err(e) => {
            discard io::println($"SRV_REJECT {e.description()}");
            process::exit(10);
        },
    }
    var ts = if let s = move ts_opt { move s } else { process::exit(10); };
    if let info = ts.handshake_info() {
        let gid = info.group_id ?? 0;
        discard io::println($"SRV_OK gid={gid}");
    } else {
        process::exit(11);
    }
    var buf: u8[64] = [0; 64];
    let n = match ts.read(&mut buf[..]) {
        ok(k) => k,
        err(_) => 0,
    };
    if (n > 0) {
        discard ts.write("APP_ECHO_OK\n".bytes());
        discard ts.flush();
    }
    discard ts.shutdown();
}
"""
            server_exe = self.build_agni("ossl_srv", server_src)

            def run_agni_server_case(client_args: list[str]) -> tuple[subprocess.CompletedProcess[str], subprocess.CompletedProcess[str]]:
                pf = self.root / f"srv_port_{_free_port()}.txt"
                srv = subprocess.Popen(
                    [str(server_exe), str(pf), str(srv_pem), str(srv_key)],
                    stdout=subprocess.PIPE,
                    stderr=subprocess.PIPE,
                    text=True,
                )
                try:
                    deadline = time.monotonic() + 5.0
                    while not pf.is_file() or not pf.read_text().strip():
                        if time.monotonic() > deadline:
                            raise TimeoutError("Agni server did not write port")
                        time.sleep(0.05)
                    port = int(pf.read_text().strip())
                    cli = subprocess.run(
                        [
                            str(OPENSSL), "s_client",
                            "-connect", f"127.0.0.1:{port}",
                            "-CAfile", str(ca_pem),
                            "-verify_ip", "127.0.0.1",
                            "-quiet",
                            *client_args,
                        ],
                        input="PING\n",
                        capture_output=True,
                        text=True,
                        timeout=10.0,
                    )
                    so, se = srv.communicate(timeout=10.0)
                    return subprocess.CompletedProcess(srv.args, srv.returncode, so, se), cli
                finally:
                    if srv.poll() is None:
                        srv.kill()
                        srv.wait(timeout=5.0)

            # Hybrid accepted
            srv_res, cli_res = run_agni_server_case(["-groups", "X25519MLKEM768"])
            self.assertEqual(srv_res.returncode, 0, (srv_res.stdout, srv_res.stderr, cli_res.stderr))
            self.assertIn(f"SRV_OK gid={0x11EC}", srv_res.stdout)
            self.assertIn("APP_ECHO_OK", cli_res.stdout)

            # Classical X25519 rejected
            srv_res, cli_res = run_agni_server_case(["-groups", "X25519"])
            self.assertNotEqual(srv_res.returncode, 0, (srv_res.stdout, cli_res.stdout))
            self.assertNotIn("APP_ECHO_OK", cli_res.stdout)

            # TLS 1.2 rejected
            srv_res, cli_res = run_agni_server_case(["-tls1_2"])
            self.assertNotEqual(srv_res.returncode, 0, (srv_res.stdout, cli_res.stdout))
            self.assertNotIn("APP_ECHO_OK", cli_res.stdout)

        def test_http_and_ws_strict_rejects_plaintext_and_downgrade(self) -> None:
            # Plaintext sink listener: MUST receive 0 connections
            plain_sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            plain_sock.bind(("127.0.0.1", 0))
            plain_sock.listen(5)
            plain_sock.settimeout(0.2)
            plain_port = int(plain_sock.getsockname()[1])
            plain_hits: list[bytes] = []
            stop_evt = threading.Event()

            def plain_loop() -> None:
                while not stop_evt.is_set():
                    try:
                        conn, _ = plain_sock.accept()
                    except socket.timeout:
                        continue
                    except OSError:
                        break
                    with conn:
                        conn.settimeout(0.5)
                        try:
                            plain_hits.append(conn.recv(4096))
                        except OSError:
                            plain_hits.append(b"")

            th = threading.Thread(target=plain_loop, daemon=True)
            th.start()
            try:
                src = r"""module main;
import std::context::Context;
import std::env;
import std::http::async_client::AsyncClient;
import std::http::client::Client;
import std::http::client::ClientConfig;
import std::http::client::ClientRequest;
import std::http::websocket::client::WsClientConfig;
import std::http::websocket::client::connect_with;
import std::net::addr::SocketAddr;
import std::net::tcp::TcpListener;
import std::net::tcp::TcpStream;
import std::net::tls;
import std::process;
import std::string::String;
import std::string::StringView;
import std::sync::AtomicShared;
import std::task;
import std::task::local::LocalExecutor;
import std::task::local::Task;
import std::task::reactor::OsReactor;
import std::thread;
import std::time::duration::Duration;

fn check(cond: bool, code: i64) {
    if (!cond) { process::exit(code); }
}

@task::local
async fn async_reject_plain(cli_ref: AtomicShared<AsyncClient>, url: String): bool {
    let r = match await cli_ref.get().get(url.view()) {
        ok(resp) => move resp,
        err(_) => {
            return true;
        },
    };
    discard move r;
    return false;
}

fn main() {
    let args = env::args();
    if (args.len() < 2) { process::exit(2); }
    let plain_port_str = args[1].to_string_lossy();
    let plain_port_s = plain_port_str.view();
    var plain_url = String::new();
    discard plain_url.try_write($"http://127.0.0.1:{plain_port_s}/secret");
    var ws_url = String::new();
    discard ws_url.try_write($"ws://127.0.0.1:{plain_port_s}/ws");

    // 1. Strict sync HTTP client rejects http://
    let tcfg1 = tls::ClientConfig::system().with_key_exchange(.require_hybrid);
    let cli = match Client::with_tls(ClientConfig::default(), move tcfg1) {
        ok(c) => move c,
        err(_) => { process::exit(3); },
    };
    match cli.get(&Context::none(), plain_url.view()) {
        ok(_) => { process::exit(4); },
        err(_) => {},
    }

    // 2. Strict async HTTP client rejects http://
    let tcfg2 = tls::ClientConfig::system().with_key_exchange(.require_hybrid);
    let acli = match AsyncClient::with_tls(ClientConfig::default(), move tcfg2) {
        ok(c) => move c,
        err(_) => { process::exit(5); },
    };
    let acli_shared = AtomicShared::new(move acli);
    var a_url = String::from(plain_url.view());
    var reactor = match OsReactor::new() {
        ok(r) => move r,
        err(_) => { process::exit(5); },
    };
    var exec = LocalExecutor::new(8);
    var slot = Task::new(async_reject_plain(acli_shared.clone(), move a_url));
    check(exec.spawn_in(&mut slot), 6);
    match reactor.run_local(&mut exec) {
        ok() => {},
        err(_) => { process::exit(6); },
    }
    check(slot.take() ?? false, 6);

    // 3. Strict WebSocket client rejects ws://
    let wcfg = WsClientConfig::new().with_tls_config(tls::ClientConfig::system().with_key_exchange(.require_hybrid));
    match connect_with(&Context::none(), ws_url.view(), move wcfg) {
        ok(_) => { process::exit(7); },
        err(_) => {},
    }

    // 4. Strict HTTP client rejects HTTPS -> HTTP redirect downgrade
    let names: StringView[1] = ["127.0.0.1"];
    let id = match tls::Identity::self_signed(&names[..], Duration::from_secs(3600)) {
        ok(i) => move i,
        err(_) => { process::exit(8); },
    };
    let pin = id.cert_hash();
    let scfg = tls::ServerConfig::new(move id).with_key_exchange(.require_hybrid);
    let sctx = match tls::ServerContext::new(move scfg) {
        ok(c) => move c,
        err(_) => { process::exit(9); },
    };
    let listener = match TcpListener::bind(SocketAddr::v4(127, 0, 0, 1, 0)) {
        ok(l) => move l,
        err(_) => { process::exit(10); },
    };
    let https_port = match listener.local_addr() {
        ok(a) => a.port,
        err(_) => { process::exit(11); },
    };
    var redir_loc = String::new();
    discard redir_loc.try_write($"http://127.0.0.1:{plain_port_s}/downgraded");
    let srv_th = thread::start(fn [move listener, move sctx, move redir_loc](): i64 {
        let tcp = match listener.accept() { ok((s, _)) => move s, err(_) => { return 1; } };
        var ts = match sctx.accept(move tcp) { ok(s) => move s, err(_) => { return 2; } };
        var buf: u8[1024] = [0; 1024];
        discard ts.read(&mut buf[..]);
        var resp = String::new();
        discard resp.try_write($"HTTP/1.1 302 Found\r\nLocation: {redir_loc.view()}\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        discard ts.write(resp.view().bytes());
        discard ts.flush();
        discard ts.shutdown();
        return 0;
    });
    let r_tcfg = tls::ClientConfig::new(tls::Trust::pinned_one(pin)).with_key_exchange(.require_hybrid);
    let r_cli = match Client::with_tls(ClientConfig::default(), move r_tcfg) {
        ok(c) => move c,
        err(_) => { process::exit(12); },
    };
    var https_url = String::new();
    discard https_url.try_write($"https://127.0.0.1:{https_port}/redir");
    match r_cli.get(&Context::none(), https_url.view()) {
        ok(_) => { process::exit(13); },
        err(_) => {},
    }
    let rc = (move srv_th).join();
    check(rc == 0, 14);
}
"""
                exe = self.build_agni("http_ws_strict", src)
                res = self.run_bin(exe, [str(plain_port)])
                self.assertEqual(res.returncode, 0, (res.stdout, res.stderr))
                self.assertEqual(plain_hits, [], f"plaintext listener unexpectedly hit: {plain_hits}")
            finally:
                stop_evt.set()
                plain_sock.close()
                th.join(timeout=2.0)

    return [("PqcTlsHttpTests", PqcTlsHttpTests)]


def _section_pqc_x509_tls_auth() -> list[tuple[str, type[unittest.TestCase]]]:
    """Stage 4 PQC X.509 & TLS peer authentication tests (V12):
ML-DSA-44/65/87 CSRs, self-signed certs, CA/mixed chains, OpenSSL 3.6.0 cross-verification,
legacy String-key rejection, tls_server_end_point failure, and TLS 1.3
PeerSignaturePolicy::require_ml_dsa (+ combined require_hybrid).
"""


    import base64
    import os
    from pathlib import Path
    import shutil
    import socket
    import subprocess
    import sys
    import tempfile
    import time
    import unittest


    ROOT = _AGNI_REPO_ROOT


    def _resolve_compiler() -> Path:
        if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
            candidate = Path(str(get_compiler())).resolve(strict=True)
            if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
                str(get_compiler())
            return candidate
        if env := os.environ.get("AGNI_CLI", "").strip():
            return Path(env).resolve(strict=True)
        for build_dir in ("build-release", "build", "build-debug"):
            exe = "agni.exe" if os.name == "nt" else "agni"
            candidate = ROOT / build_dir / exe
            if candidate.is_file():
                return candidate.resolve()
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
            if (cand / "aws-lc" / "DEPS").is_file() or (cand / "aws-lc").is_dir():
                return cand
        return None


    def _openssl_is_35_or_newer(openssl: Path) -> bool:
        try:
            res = subprocess.run([str(openssl), "version"], capture_output=True, text=True, timeout=10)
        except OSError:
            return False
        if res.returncode != 0:
            return False
        parts = res.stdout.strip().split()
        if len(parts) >= 2 and parts[0] == "OpenSSL":
            ver = parts[1].split(".")
            try:
                return (int(ver[0]), int(ver[1])) >= (3, 5)
            except (IndexError, ValueError):
                return False
        return False


    def _find_openssl() -> Path | None:
        for cand in (
            Path(r"C:\openssl\bin\openssl.exe"),
            Path(shutil.which("openssl") or ""),
        ):
            if cand and cand.is_file() and _openssl_is_35_or_newer(cand):
                return cand
        return None


    def _free_port() -> int:
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
            s.bind(("127.0.0.1", 0))
            return int(s.getsockname()[1])


    def _wait_for_port(port: int, timeout: float = 5.0) -> None:
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            try:
                with socket.create_connection(("127.0.0.1", port), timeout=0.2):
                    return
            except OSError:
                time.sleep(0.05)
        raise TimeoutError(f"port {port} did not open within {timeout}s")


    def _run_openssl(args: list[str], cwd: Path, check: bool = True) -> subprocess.CompletedProcess[str]:
        assert OPENSSL is not None
        res = subprocess.run(
            [str(OPENSSL), *args],
            cwd=cwd,
            capture_output=True,
            text=True,
            timeout=30,
        )
        if check and res.returncode != 0:
            raise AssertionError(
                f"openssl {' '.join(args)} failed (rc={res.returncode}):\n"
                f"STDOUT:\n{res.stdout}\nSTDERR:\n{res.stderr}"
            )
        return res


    def _flip_der_signature_byte(pem_text: str, label: str) -> str:
        begin = f"-----BEGIN {label}-----"
        end = f"-----END {label}-----"
        lines = pem_text.strip().splitlines()
        b64 = "".join(ln.strip() for ln in lines if ln.strip() not in (begin, end))
        raw = bytearray(base64.b64decode(b64))
        raw[-1] ^= 0xFF
        enc = base64.encodebytes(bytes(raw)).decode("ascii")
        return f"{begin}\n{enc}{end}\n"


    COMPILER = get_compiler()
    VENDOR_STAGE = _find_vendor_stage(COMPILER)
    OPENSSL = _find_openssl()


    class PqcX509TlsAuthTests(unittest.TestCase):
        @classmethod
        def setUpClass(cls) -> None:
            if VENDOR_STAGE is None:
                raise unittest.SkipTest("AWS-LC vendor-stage not found")
            cls.tmp = tempfile.TemporaryDirectory(prefix="agni_pqc_x509_")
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
            self.assertEqual(
                res.returncode,
                0,
                f"build failed for {name}:\n{res.stdout}\n{res.stderr}",
            )
            return out

        def run_bin(
            self,
            exe: Path,
            args: list[str] | None = None,
            timeout: float = 30.0,
        ) -> subprocess.CompletedProcess[str]:
            return subprocess.run(
                [str(exe), *(args or [])],
                cwd=self.root,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=timeout,
            )

        def _openssl_make_cert_chain(
            self,
            prefix: str,
            ca_alg: str,
            leaf_alg: str,
            dns: str = "localhost",
            ip: str = "127.0.0.1",
        ) -> dict[str, Path]:
            d = self.root / f"ossl_{prefix}"
            d.mkdir(parents=True, exist_ok=True)
            ca_key = d / "ca.key"
            ca_cert = d / "ca.pem"
            leaf_key = d / "leaf.key"
            leaf_csr = d / "leaf.csr"
            leaf_cert = d / "leaf.pem"
            leaf_ext = d / "leaf.ext"
            leaf_ext.write_text(
                "basicConstraints=critical,CA:FALSE\n"
                "keyUsage=critical,digitalSignature\n"
                "extendedKeyUsage=serverAuth,clientAuth\n"
                f"subjectAltName=DNS:{dns},IP:{ip}\n",
                encoding="utf-8",
            )

            def _genkey(alg: str, out: Path) -> None:
                if alg == "ecdsa_p256":
                    _run_openssl(
                        ["genpkey", "-algorithm", "EC", "-pkeyopt", "ec_paramgen_curve:P-256", "-out", str(out)],
                        d,
                    )
                elif alg == "ed25519":
                    _run_openssl(["genpkey", "-algorithm", "ED25519", "-out", str(out)], d)
                else:
                    _run_openssl(["genpkey", "-algorithm", alg, "-out", str(out)], d)

            _genkey(ca_alg, ca_key)
            _run_openssl(
                [
                    "req", "-new", "-x509", "-key", str(ca_key), "-out", str(ca_cert),
                    "-subj", f"/CN={prefix}-ca", "-days", "30",
                    "-addext", "basicConstraints=critical,CA:TRUE",
                    "-addext", "keyUsage=critical,digitalSignature,keyCertSign,cRLSign",
                ],
                d,
            )
            _genkey(leaf_alg, leaf_key)
            _run_openssl(
                [
                    "req", "-new", "-key", str(leaf_key), "-out", str(leaf_csr),
                    "-subj", f"/CN={dns}",
                    "-addext", f"subjectAltName=DNS:{dns},IP:{ip}",
                ],
                d,
            )
            _run_openssl(
                [
                    "x509", "-req", "-in", str(leaf_csr), "-CA", str(ca_cert), "-CAkey", str(ca_key),
                    "-CAcreateserial", "-out", str(leaf_cert), "-days", "30", "-extfile", str(leaf_ext),
                ],
                d,
            )
            return {
                "dir": d,
                "ca_key": ca_key,
                "ca_cert": ca_cert,
                "leaf_key": leaf_key,
                "leaf_csr": leaf_csr,
                "leaf_cert": leaf_cert,
            }

        def test_01_mldsa_x509_api_negative_and_openssl_export(self) -> None:
            if OPENSSL is None:
                self.skipTest("OpenSSL 3.6.0 not available")
            out_dir = self.root / "agni_export"
            out_dir.mkdir(parents=True, exist_ok=True)
            src = r"""module main;

import std::crypto::mldsa;
import std::crypto::x509;
import std::env;
import std::fs;
import std::io;
import std::net::addr::IpAddr;
import std::net::tls;
import std::process;
import std::string::String;
import std::string::StringView;
import std::time::duration::Duration;
import std::time::system::SystemTime;

fn fail_msg(msg: StringView, code: i32) {
    discard io::eprintln(msg);
    process::exit(code);
}

fn check(cond: bool, msg: StringView, code: i32) {
    if (!cond) {
        fail_msg(msg, code);
    }
}

fn write_bytes(path: StringView, data: Slice<u8>) {
    match fs::write_file(path, data) {
        ok() => {},
        err(_) => { fail_msg("write failed", 99); },
    }
}

fn join_path(dir: StringView, name: StringView): String {
    var p = String::from(dir);
    p.push_str("/");
    p.push_str(name);
    return p;
}

fn run_all(out_dir: StringView) {
    // 1. KeyAlgorithm enum checks
    let a44 = x509::KeyAlgorithm::ml_dsa_44;
    let a65 = x509::KeyAlgorithm::ml_dsa_65;
    let a87 = x509::KeyAlgorithm::ml_dsa_87;
    check(a44.is_ml_dsa(), "a44", 1);
    check(a65.is_ml_dsa(), "a65", 2);
    check(a87.is_ml_dsa(), "a87", 3);
    check(!x509::KeyAlgorithm::ecdsa_p256.is_ml_dsa(), "ec", 4);
    check(!x509::KeyAlgorithm::ed25519.is_ml_dsa(), "ed", 5);
    check(a44 != a65 && a65 != a87, "neq", 6);
    check(a44.description() == "ML-DSA-44", "d44", 7);
    check(a65.description() == "ML-DSA-65", "d65", 8);
    check(a87.description() == "ML-DSA-87", "d87", 9);

    // 2. Legacy paths MUST reject ML-DSA with X509Error::unsupported
    let algs: x509::KeyAlgorithm[3] = [.ml_dsa_44, .ml_dsa_65, .ml_dsa_87];
    var i: usize = 0;
    while (i < 3) {
        let cp = x509::CsrParams::defaults("legacy.test").with_key_algorithm(algs[i]);
        match x509::Csr::generate(&cp) {
            ok(_) => { fail_msg("legacy Csr::generate accepted ML-DSA", 10); },
            err(e) => { check(e == .unsupported, "legacy csr err", 11); },
        }
        let sp = x509::SelfSignedParams::defaults("legacy.test").with_key_algorithm(algs[i]);
        match x509::generate_self_signed(&sp) {
            ok(_) => { fail_msg("legacy generate_self_signed accepted ML-DSA", 12); },
            err(e) => { check(e == .unsupported, "legacy ss err", 13); },
        }
        i += 1;
    }

    // 3. Mismatched explicit params.key_algorithm vs key parameter set rejected
    let k65 = match mldsa::SigningKey::generate(.ml_dsa_65) { ok(k) => move k, err(_) => { fail_msg("k65", 14); process::exit(14); } };
    let bad_cp = x509::CsrParams::defaults("bad.test").with_key_algorithm(.ml_dsa_44);
    match x509::Csr::create_with_mldsa(&bad_cp, &k65) {
        ok(_) => { fail_msg("mismatch csr", 15); },
        err(e) => { check(e == .invalid_config, "mismatch csr err", 16); },
    }
    let bad_sp = x509::SelfSignedParams::defaults("bad.test").with_key_algorithm(.ml_dsa_87);
    match x509::self_signed_with_mldsa(&bad_sp, &k65) {
        ok(_) => { fail_msg("mismatch ss", 17); },
        err(e) => { check(e == .invalid_config, "mismatch ss err", 18); },
    }

    // 4. Legacy sign_csr MUST reject ML-DSA issuer key PEM passed as ordinary text
    let tmp_ca = match x509::self_signed_with_mldsa(&x509::SelfSignedParams::defaults("tmp-ca").with_is_ca(true), &k65) {
        ok(c) => move c, err(_) => { fail_msg("tmp ca", 19); process::exit(19); }
    };
    let tmp_csr = match x509::Csr::create_with_mldsa(&x509::CsrParams::defaults("tmp-leaf").with_dns("tmp.test"), &k65) {
        ok(c) => move c, err(_) => { fail_msg("tmp csr", 20); process::exit(20); }
    };
    let tmp_key_pem = match k65.export_pkcs8_pem() {
        ok(s) => move s, err(_) => { fail_msg("tmp pem", 21); process::exit(21); }
    };
    let tmp_key_str = String::from_utf8_lossy(tmp_key_pem.expose());
    match x509::sign_csr(&tmp_csr, &tmp_ca, tmp_key_str.view(), &x509::IssueParams::leaf(Duration::from_secs(3600))) {
        ok(_) => { fail_msg("legacy sign_csr accepted ML-DSA", 22); },
        err(e) => { check(e == .unsupported, "legacy sign_csr err", 23); },
    }

    // 5. Caller keeps ownership of SigningKey after Csr::create_with_mldsa & self_signed_with_mldsa
    let sig_check = match k65.sign("still-usable".bytes()) { ok(s) => move s, err(_) => { fail_msg("sign", 24); process::exit(24); } };
    match k65.verifying_key().verify("still-usable".bytes(), &sig_check) { ok() => {}, err(_) => { fail_msg("verify", 25); } }

    // 6. All three ML-DSA sets: self-signed CA, intermediate, leaf, CSR, DER/PEM round-trip
    let sets: mldsa::ParameterSet[3] = [.ml_dsa_44, .ml_dsa_65, .ml_dsa_87];
    let tags: StringView[3] = ["44", "65", "87"];
    let ip_lo = match IpAddr::parse("127.0.0.1") { ok(ip) => ip, err(_) => { fail_msg("ip", 26); process::exit(26); } };
    let now_s = SystemTime::now().unix_secs();

    var si: usize = 0;
    while (si < 3) {
        let s = sets[si];
        let tag = tags[si];
        let ca_id = match x509::generate_mldsa_self_signed(
            &x509::SelfSignedParams::defaults("agni-mldsa-ca").with_is_ca(true).with_valid_for(Duration::from_secs(86400 * 30)),
            s
        ) { ok(v) => move v, err(_) => { fail_msg("ca gen", 30); process::exit(30); } };
        match ca_id.cert.verify_signature(&ca_id.cert) { ok() => {}, err(_) => { fail_msg("ca self sig", 31); } }
        check(ca_id.cert.is_ca(), "ca flag", 32);

        // tls_server_end_point must fail cleanly (no fabricated digest)
        let ca_der = match ca_id.cert.to_der() { ok(d) => move d, err(_) => { fail_msg("ca der", 33); process::exit(33); } };
        match tls::tls_server_end_point(ca_der.as_slice()) {
            ok(_) => { fail_msg("end point ok", 34); },
            err(e) => { check(e.kind == .protocol, "end point kind", 35); },
        }

        // Intermediate CA
        let inter_key = match mldsa::SigningKey::generate(s) { ok(k) => move k, err(_) => { fail_msg("inter k", 36); process::exit(36); } };
        let inter_csr = match x509::Csr::create_with_mldsa(&x509::CsrParams::defaults("agni-mldsa-inter"), &inter_key) {
            ok(c) => move c, err(_) => { fail_msg("inter csr", 37); process::exit(37); }
        };
        match inter_csr.verify_signature() { ok() => {}, err(_) => { fail_msg("inter csr verify", 38); } }
        let inter_cert = match x509::sign_csr_with_mldsa(
            &inter_csr, &ca_id.cert, &ca_id.key, &x509::IssueParams::ca(Duration::from_secs(86400 * 15), 0)
        ) { ok(c) => move c, err(_) => { fail_msg("inter sign", 39); process::exit(39); } };
        check(inter_cert.is_ca(), "inter is_ca", 40);
        match inter_cert.verify_signature(&ca_id.cert) { ok() => {}, err(_) => { fail_msg("inter verify", 41); } }

        // Leaf CSR + cert signed by intermediate
        let leaf_key = match mldsa::SigningKey::generate(s) { ok(k) => move k, err(_) => { fail_msg("leaf k", 42); process::exit(42); } };
        let leaf_csr = match x509::Csr::create_with_mldsa(
            &x509::CsrParams::defaults("localhost").with_dns("localhost").with_ip(ip_lo),
            &leaf_key
        ) { ok(c) => move c, err(_) => { fail_msg("leaf csr", 43); process::exit(43); } };
        match leaf_csr.verify_signature() { ok() => {}, err(_) => { fail_msg("leaf csr verify", 44); } }
        let leaf_cert = match x509::sign_csr_with_mldsa(
            &leaf_csr, &inter_cert, &inter_key, &x509::IssueParams::leaf(Duration::from_secs(86400 * 7))
        ) { ok(c) => move c, err(_) => { fail_msg("leaf sign", 45); process::exit(45); } };
        check(!leaf_cert.is_ca(), "leaf not ca", 46);
        match leaf_cert.verify_signature(&inter_cert) { ok() => {}, err(_) => { fail_msg("leaf verify", 47); } }

        // Self-signed non-CA leaf with allow_self_signed
        let ss_leaf = match x509::self_signed_with_mldsa(
            &x509::SelfSignedParams::defaults("ss.local").with_dns("ss.local").with_valid_for(Duration::from_secs(3600)),
            &leaf_key
        ) { ok(c) => move c, err(_) => { fail_msg("ss leaf", 48); process::exit(48); } };
        let empty_store = match x509::TrustStore::new() { ok(st) => move st, err(_) => { fail_msg("empty st", 49); process::exit(49); } };
        let empty_inters: x509::Certificate[0] = [];
        match x509::verify_chain(&ss_leaf, &empty_inters[..], &empty_store, &x509::VerifyOptions::for_host("ss.local")) {
            ok() => { fail_msg("ss untrusted ok", 50); },
            err(e) => { check(e == .untrusted_root, "ss untrusted err", 51); },
        }
        match x509::verify_chain(
            &ss_leaf, &empty_inters[..], &empty_store,
            &x509::VerifyOptions::for_host("ss.local").with_allow_self_signed(true)
        ) { ok() => {}, err(_) => { fail_msg("ss allow failed", 52); } }

        // Chain verification checks
        var store = match x509::TrustStore::new() { ok(st) => move st, err(_) => { fail_msg("store", 53); process::exit(53); } };
        match store.add_cert(&ca_id.cert) { ok() => {}, err(_) => { fail_msg("add ca", 54); } }
        let inters: x509::Certificate[1] = [inter_cert.clone()];
        match x509::verify_chain(&leaf_cert, &inters[..], &store, &x509::VerifyOptions::for_host("localhost")) { ok() => {}, err(_) => { fail_msg("chain host", 55); } }
        match x509::verify_chain(&leaf_cert, &inters[..], &store, &x509::VerifyOptions::for_ip(ip_lo)) { ok() => {}, err(_) => { fail_msg("chain ip", 56); } }
        match x509::verify_chain(&leaf_cert, &inters[..], &store, &x509::VerifyOptions::for_host("wrong.example")) {
            ok() => { fail_msg("wrong host ok", 57); },
            err(e) => { check(e == .hostname_mismatch, "wrong host err", 58); },
        }
        match x509::verify_chain(&leaf_cert, &inters[..], &empty_store, &x509::VerifyOptions::for_host("localhost")) {
            ok() => { fail_msg("unknown root ok", 59); },
            err(e) => { check(e == .untrusted_root, "unknown root err", 60); },
        }
        match x509::verify_chain(
            &leaf_cert, &inters[..], &store,
            &x509::VerifyOptions::for_host("localhost").with_time(SystemTime::from_unix_secs(now_s + 86400 * 365, 0))
        ) {
            ok() => { fail_msg("expired ok", 61); },
            err(e) => { check(e == .expired, "expired err", 62); },
        }
        match x509::verify_chain(
            &leaf_cert, &inters[..], &store,
            &x509::VerifyOptions::for_host("localhost").with_time(SystemTime::from_unix_secs(now_s - 86400 * 365, 0))
        ) {
            ok() => { fail_msg("nyv ok", 63); },
            err(e) => { check(e == .not_yet_valid, "nyv err", 64); },
        }
        match x509::sign_csr_with_mldsa(&leaf_csr, &ca_id.cert, &inter_key, &x509::IssueParams::leaf(Duration::from_secs(3600))) {
            ok(_) => { fail_msg("mismatch issuer ok", 65); },
            err(e) => { check(e == .invalid_key, "mismatch issuer err", 66); },
        }
        match leaf_cert.verify_signature(&ca_id.cert) {
            ok() => { fail_msg("wrong issuer ok", 67); },
            err(e) => { check(e == .bad_signature, "wrong issuer err", 68); },
        }

        // tls::Identity::from_der and Identity::from_pem load ML-DSA cert + SecretBytes seamlessly
        let leaf_der = match leaf_cert.to_der() { ok(d) => move d, err(_) => { fail_msg("leaf der", 69); process::exit(69); } };
        let leaf_key_der = match leaf_key.export_pkcs8_der() { ok(d) => move d, err(_) => { fail_msg("leaf key der", 70); process::exit(70); } };
        let leaf_pem = match leaf_cert.to_pem() { ok(p) => move p, err(_) => { fail_msg("leaf pem", 71); process::exit(71); } };
        let leaf_key_pem = match leaf_key.export_pkcs8_pem() { ok(p) => move p, err(_) => { fail_msg("leaf key pem", 72); process::exit(72); } };
        match tls::Identity::from_der(leaf_der.as_slice(), leaf_key_der.expose()) { ok(_) => {}, err(_) => { fail_msg("id from_der", 73); } }
        match tls::Identity::from_pem(leaf_pem.view().bytes(), leaf_key_pem.expose()) { ok(_) => {}, err(_) => { fail_msg("id from_pem", 74); } }
        let ca_key_pem = match ca_id.key.export_pkcs8_pem() { ok(p) => move p, err(_) => { fail_msg("ca key pem", 75); process::exit(75); } };
        match tls::Identity::from_pem(leaf_pem.view().bytes(), ca_key_pem.expose()) {
            ok(_) => { fail_msg("id mismatch ok", 76); },
            err(e) => { check(e.kind == .invalid_input, "id mismatch err", 77); },
        }

        // Export for OpenSSL 3.6.0 verification
        let ca_pem = match ca_id.cert.to_pem() { ok(p) => move p, err(_) => { fail_msg("ca pem", 78); process::exit(78); } };
        let inter_pem = match inter_cert.to_pem() { ok(p) => move p, err(_) => { fail_msg("inter pem", 79); process::exit(79); } };
        let csr_pem = match leaf_csr.to_pem() { ok(p) => move p, err(_) => { fail_msg("csr pem", 80); process::exit(80); } };
        var n_ca = String::from("ca_"); n_ca.push_str(tag); n_ca.push_str(".pem");
        var n_inter = String::from("inter_"); n_inter.push_str(tag); n_inter.push_str(".pem");
        var n_leaf = String::from("leaf_"); n_leaf.push_str(tag); n_leaf.push_str(".pem");
        var n_csr = String::from("leaf_"); n_csr.push_str(tag); n_csr.push_str(".csr");
        var n_key = String::from("leaf_"); n_key.push_str(tag); n_key.push_str(".key");
        write_bytes(join_path(out_dir, n_ca.view()).view(), ca_pem.view().bytes());
        write_bytes(join_path(out_dir, n_inter.view()).view(), inter_pem.view().bytes());
        write_bytes(join_path(out_dir, n_leaf.view()).view(), leaf_pem.view().bytes());
        write_bytes(join_path(out_dir, n_csr.view()).view(), csr_pem.view().bytes());
        write_bytes(join_path(out_dir, n_key.view()).view(), leaf_key_pem.expose());
        si += 1;
    }

    // 7. Mixed chains:
    let no_inters: x509::Certificate[0] = [];
    // (a) ECDSA P-256 CA -> ML-DSA-65 leaf
    let ec_ca = match x509::generate_self_signed(&x509::SelfSignedParams::defaults("ec-ca").with_is_ca(true).with_key_algorithm(.ecdsa_p256)) {
        ok(v) => move v, err(_) => { fail_msg("ec ca", 81); process::exit(81); }
    };
    let mldsa_leaf_k = match mldsa::SigningKey::generate(.ml_dsa_65) { ok(k) => move k, err(_) => { fail_msg("mk", 82); process::exit(82); } };
    let mldsa_csr = match x509::Csr::create_with_mldsa(&x509::CsrParams::defaults("mixed-mldsa.test").with_dns("mixed-mldsa.test"), &mldsa_leaf_k) {
        ok(c) => move c, err(_) => { fail_msg("mcsr", 83); process::exit(83); }
    };
    let mldsa_under_ec = match x509::sign_csr(&mldsa_csr, &ec_ca.cert, ec_ca.key_pem.view(), &x509::IssueParams::leaf(Duration::from_secs(3600))) {
        ok(c) => move c, err(_) => { fail_msg("ec->mldsa", 84); process::exit(84); }
    };
    var ec_store = match x509::TrustStore::new() { ok(st) => move st, err(_) => { fail_msg("ec st", 85); process::exit(85); } };
    match ec_store.add_cert(&ec_ca.cert) { ok() => {}, err(_) => { fail_msg("add ec", 86); } }
    match x509::verify_chain(&mldsa_under_ec, &no_inters[..], &ec_store, &x509::VerifyOptions::for_host("mixed-mldsa.test")) { ok() => {}, err(_) => { fail_msg("verify ec->mldsa", 87); } }

    // (b) Ed25519 CA -> ML-DSA-44 leaf
    let ed_ca = match x509::generate_self_signed(&x509::SelfSignedParams::defaults("ed-ca").with_is_ca(true).with_key_algorithm(.ed25519)) {
        ok(v) => move v, err(_) => { fail_msg("ed ca", 88); process::exit(88); }
    };
    let mldsa44_k = match mldsa::SigningKey::generate(.ml_dsa_44) { ok(k) => move k, err(_) => { fail_msg("mk44", 89); process::exit(89); } };
    let mldsa44_csr = match x509::Csr::create_with_mldsa(&x509::CsrParams::defaults("ed-mldsa.test").with_dns("ed-mldsa.test"), &mldsa44_k) {
        ok(c) => move c, err(_) => { fail_msg("m44 csr", 90); process::exit(90); }
    };
    let mldsa_under_ed = match x509::sign_csr(&mldsa44_csr, &ed_ca.cert, ed_ca.key_pem.view(), &x509::IssueParams::leaf(Duration::from_secs(3600))) {
        ok(c) => move c, err(_) => { fail_msg("ed->mldsa", 91); process::exit(91); }
    };
    var ed_store = match x509::TrustStore::new() { ok(st) => move st, err(_) => { fail_msg("ed st", 92); process::exit(92); } };
    match ed_store.add_cert(&ed_ca.cert) { ok() => {}, err(_) => { fail_msg("add ed", 93); } }
    match x509::verify_chain(&mldsa_under_ed, &no_inters[..], &ed_store, &x509::VerifyOptions::for_host("ed-mldsa.test")) { ok() => {}, err(_) => { fail_msg("verify ed->mldsa", 94); } }

    // (c) ML-DSA-65 CA -> ECDSA P-256 leaf
    let mldsa_ca = match x509::generate_mldsa_self_signed(&x509::SelfSignedParams::defaults("mldsa-ca").with_is_ca(true), .ml_dsa_65) {
        ok(v) => move v, err(_) => { fail_msg("mldsa ca", 95); process::exit(95); }
    };
    let ec_csr_gen = match x509::Csr::generate(&x509::CsrParams::defaults("mixed-ec.test").with_dns("mixed-ec.test").with_key_algorithm(.ecdsa_p256)) {
        ok(v) => move v, err(_) => { fail_msg("ec csr", 96); process::exit(96); }
    };
    let ec_under_mldsa = match x509::sign_csr_with_mldsa(&ec_csr_gen.csr, &mldsa_ca.cert, &mldsa_ca.key, &x509::IssueParams::leaf(Duration::from_secs(3600))) {
        ok(c) => move c, err(_) => { fail_msg("mldsa->ec", 97); process::exit(97); }
    };
    var mldsa_store = match x509::TrustStore::new() { ok(st) => move st, err(_) => { fail_msg("mst", 98); process::exit(98); } };
    match mldsa_store.add_cert(&mldsa_ca.cert) { ok() => {}, err(_) => { fail_msg("add mca", 99); } }
    match x509::verify_chain(&ec_under_mldsa, &no_inters[..], &mldsa_store, &x509::VerifyOptions::for_host("mixed-ec.test")) { ok() => {}, err(_) => { fail_msg("verify mldsa->ec", 100); } }

    // (d) ML-DSA-65 CA -> Ed25519 leaf
    let ed_csr_gen = match x509::Csr::generate(&x509::CsrParams::defaults("mixed-ed.test").with_dns("mixed-ed.test").with_key_algorithm(.ed25519)) {
        ok(v) => move v, err(_) => { fail_msg("ed csr", 101); process::exit(101); }
    };
    let ed_under_mldsa = match x509::sign_csr_with_mldsa(&ed_csr_gen.csr, &mldsa_ca.cert, &mldsa_ca.key, &x509::IssueParams::leaf(Duration::from_secs(3600))) {
        ok(c) => move c, err(_) => { fail_msg("mldsa->ed", 102); process::exit(102); }
    };
    match x509::verify_chain(&ed_under_mldsa, &no_inters[..], &mldsa_store, &x509::VerifyOptions::for_host("mixed-ed.test")) { ok() => {}, err(_) => { fail_msg("verify mldsa->ed", 103); } }

    // Export mixed chains for OpenSSL 3.6.0
    let p_mue = match mldsa_under_ec.to_pem() { ok(p) => move p, err(_) => { fail_msg("p", 104); process::exit(104); } };
    let p_mca = match mldsa_ca.cert.to_pem() { ok(p) => move p, err(_) => { fail_msg("p", 105); process::exit(105); } };
    let p_eum = match ec_under_mldsa.to_pem() { ok(p) => move p, err(_) => { fail_msg("p", 106); process::exit(106); } };
    let p_dum = match ed_under_mldsa.to_pem() { ok(p) => move p, err(_) => { fail_msg("p", 107); process::exit(107); } };
    write_bytes(join_path(out_dir, "mixed_ec_ca.pem").view(), ec_ca.cert_pem.view().bytes());
    write_bytes(join_path(out_dir, "mixed_mldsa_under_ec.pem").view(), p_mue.view().bytes());
    write_bytes(join_path(out_dir, "mixed_mldsa_ca.pem").view(), p_mca.view().bytes());
    write_bytes(join_path(out_dir, "mixed_ec_under_mldsa.pem").view(), p_eum.view().bytes());
    write_bytes(join_path(out_dir, "mixed_ed_under_mldsa.pem").view(), p_dum.view().bytes());

    // 8. Non-CA leaf used as issuer fails chain verification
    let non_ca = match x509::generate_mldsa_self_signed(&x509::SelfSignedParams::defaults("not-a-ca").with_is_ca(false), .ml_dsa_65) {
        ok(v) => move v, err(_) => { fail_msg("non ca", 108); process::exit(108); }
    };
    let bad_child = match x509::sign_csr_with_mldsa(&mldsa_csr, &non_ca.cert, &non_ca.key, &x509::IssueParams::leaf(Duration::from_secs(3600))) {
        ok(c) => move c, err(_) => { fail_msg("bad child", 109); process::exit(109); }
    };
    var bad_ca_store = match x509::TrustStore::new() { ok(st) => move st, err(_) => { fail_msg("bad st", 110); process::exit(110); } };
    match bad_ca_store.add_cert(&non_ca.cert) { ok() => {}, err(_) => { fail_msg("add bad", 111); } }
    match x509::verify_chain(&bad_child, &no_inters[..], &bad_ca_store, &x509::VerifyOptions::for_host("mixed-mldsa.test")) {
        ok() => { fail_msg("non-CA issuer accepted", 112); },
        err(_) => {},
    }

    discard io::println("OK:X509_API");
}

fn main() {
    let args = env::args();
    let out_dir_s = args[1].to_string_lossy();
    run_all(out_dir_s.view());
}
"""
            exe = self.build_agni("x509_api_export", src)
            res = self.run_bin(exe, [str(out_dir)])
            self.assertEqual(res.returncode, 0, f"{res.stdout}\n{res.stderr}")
            self.assertIn("OK:X509_API", res.stdout)

            # OpenSSL 3.6.0 independently validates all Agni-generated ML-DSA certs, CSRs, and mixed chains
            for tag, ossl_name in (("44", "ML-DSA-44"), ("65", "ML-DSA-65"), ("87", "ML-DSA-87")):
                ca = out_dir / f"ca_{tag}.pem"
                inter = out_dir / f"inter_{tag}.pem"
                leaf = out_dir / f"leaf_{tag}.pem"
                csr = out_dir / f"leaf_{tag}.csr"

                _run_openssl(["req", "-verify", "-noout", "-in", str(csr)], out_dir)
                _run_openssl(["verify", "-CAfile", str(ca), "-untrusted", str(inter), str(leaf)], out_dir)

                text = _run_openssl(["x509", "-noout", "-text", "-in", str(leaf)], out_dir).stdout
                self.assertIn(ossl_name, text)
                self.assertIn("Digital Signature", text)
                self.assertNotIn("Key Encipherment", text)

            _run_openssl(["verify", "-CAfile", str(out_dir / "mixed_ec_ca.pem"), str(out_dir / "mixed_mldsa_under_ec.pem")], out_dir)
            _run_openssl(["verify", "-CAfile", str(out_dir / "mixed_mldsa_ca.pem"), str(out_dir / "mixed_ec_under_mldsa.pem")], out_dir)
            _run_openssl(["verify", "-CAfile", str(out_dir / "mixed_mldsa_ca.pem"), str(out_dir / "mixed_ed_under_mldsa.pem")], out_dir)

        def test_02_openssl_generated_mldsa_verified_by_agni(self) -> None:
            if OPENSSL is None:
                self.skipTest("OpenSSL 3.6.0 not available")

            chains = {
                "m44": self._openssl_make_cert_chain("m44", "ML-DSA-44", "ML-DSA-44"),
                "m65": self._openssl_make_cert_chain("m65", "ML-DSA-65", "ML-DSA-65"),
                "m87": self._openssl_make_cert_chain("m87", "ML-DSA-87", "ML-DSA-87"),
                "ec_to_m65": self._openssl_make_cert_chain("ec_to_m65", "ecdsa_p256", "ML-DSA-65"),
                "m65_to_ec": self._openssl_make_cert_chain("m65_to_ec", "ML-DSA-65", "ecdsa_p256"),
            }

            bad_csr = self.root / "bad_m65.csr"
            bad_csr.write_text(
                _flip_der_signature_byte(
                    chains["m65"]["leaf_csr"].read_text(encoding="utf-8"),
                    "CERTIFICATE REQUEST",
                ),
                encoding="utf-8",
            )
            bad_cert = self.root / "bad_m65.pem"
            bad_cert.write_text(
                _flip_der_signature_byte(
                    chains["m65"]["leaf_cert"].read_text(encoding="utf-8"),
                    "CERTIFICATE",
                ),
                encoding="utf-8",
            )

            src = r"""module main;

import std::crypto::x509;
import std::env;
import std::fs;
import std::io;
import std::net::tls;
import std::process;
import std::string::String;
import std::string::StringView;

fn fail_msg(msg: StringView, code: i32) {
    discard io::eprintln(msg);
    process::exit(code);
}

fn read_text(path: StringView): String {
    let bytes = match fs::read_bytes(path) {
        ok(b) => move b,
        err(_) => { fail_msg("read failed", 1); process::exit(1); },
    };
    return String::from_utf8_lossy(bytes.as_slice());
}

fn check_chain(ca_path: StringView, leaf_path: StringView, csr_path: StringView, key_path: StringView) {
    let ca_pem = read_text(ca_path);
    let leaf_pem = read_text(leaf_path);
    let csr_pem = read_text(csr_path);
    let key_pem = read_text(key_path);
    let ca = match x509::Certificate::from_pem(ca_pem.view()) { ok(c) => move c, err(_) => { fail_msg("parse ca", 2); process::exit(2); } };
    let leaf = match x509::Certificate::from_pem(leaf_pem.view()) { ok(c) => move c, err(_) => { fail_msg("parse leaf", 3); process::exit(3); } };
    let csr = match x509::Csr::from_pem(csr_pem.view()) { ok(c) => move c, err(_) => { fail_msg("parse csr", 4); process::exit(4); } };
    match csr.verify_signature() { ok() => {}, err(_) => { fail_msg("csr verify", 5); } }
    match leaf.verify_signature(&ca) { ok() => {}, err(_) => { fail_msg("leaf verify", 6); } }
    var store = match x509::TrustStore::new() { ok(s) => move s, err(_) => { fail_msg("store", 7); process::exit(7); } };
    match store.add_cert(&ca) { ok() => {}, err(_) => { fail_msg("add ca", 8); } }
    let empty: x509::Certificate[0] = [];
    match x509::verify_chain(&leaf, &empty[..], &store, &x509::VerifyOptions::for_host("localhost")) {
        ok() => {}, err(_) => { fail_msg("chain verify", 9); }
    }
    match tls::Identity::from_pem(leaf_pem.view().bytes(), key_pem.view().bytes()) {
        ok(_) => {}, err(_) => { fail_msg("identity load", 10); }
    }
}

fn main() {
    let a = env::args();
    var i: usize = 0;
    while (i < 5) {
        let b = 1 + i * 4;
        let s1 = a[b].to_string_lossy();
        let s2 = a[b + 1].to_string_lossy();
        let s3 = a[b + 2].to_string_lossy();
        let s4 = a[b + 3].to_string_lossy();
        check_chain(s1.view(), s2.view(), s3.view(), s4.view());
        i += 1;
    }

    let bad_csr_s = a[21].to_string_lossy();
    let bad_csr_pem = read_text(bad_csr_s.view());
    let bad_csr = match x509::Csr::from_pem(bad_csr_pem.view()) { ok(c) => move c, err(_) => { fail_msg("parse bad csr", 20); process::exit(20); } };
    match bad_csr.verify_signature() {
        ok() => { fail_msg("tampered csr accepted", 21); },
        err(e) => { if (e != .bad_signature) { fail_msg("bad csr err", 22); } },
    }
    let ca65_s = a[5].to_string_lossy();
    let ca65_pem = read_text(ca65_s.view());
    let ca65 = match x509::Certificate::from_pem(ca65_pem.view()) { ok(c) => move c, err(_) => { fail_msg("parse ca65", 23); process::exit(23); } };
    let bad_cert_s = a[22].to_string_lossy();
    let bad_cert_pem = read_text(bad_cert_s.view());
    let bad_cert = match x509::Certificate::from_pem(bad_cert_pem.view()) { ok(c) => move c, err(_) => { fail_msg("parse bad cert", 24); process::exit(24); } };
    match bad_cert.verify_signature(&ca65) {
        ok() => { fail_msg("tampered cert accepted", 25); },
        err(e) => { if (e != .bad_signature) { fail_msg("bad cert err", 26); } },
    }
    var st = match x509::TrustStore::new() { ok(s) => move s, err(_) => { fail_msg("st", 27); process::exit(27); } };
    match st.add_cert(&ca65) { ok() => {}, err(_) => { fail_msg("add ca65", 28); } }
    let empty: x509::Certificate[0] = [];
    match x509::verify_chain(&bad_cert, &empty[..], &st, &x509::VerifyOptions::for_host("localhost")) {
        ok() => { fail_msg("tampered cert chain accepted", 29); },
        err(e) => { if (e != .bad_signature) { fail_msg("bad chain err", 30); } },
    }
    discard io::println("OK:OSSL_TO_AGNI");
}
"""
            exe = self.build_agni("ossl_to_agni", src)
            args: list[str] = []
            for k in ("m44", "m65", "m87", "ec_to_m65", "m65_to_ec"):
                c = chains[k]
                args.extend([str(c["ca_cert"]), str(c["leaf_cert"]), str(c["leaf_csr"]), str(c["leaf_key"])])
            args.extend([str(bad_csr), str(bad_cert)])
            res = self.run_bin(exe, args)
            self.assertEqual(res.returncode, 0, f"{res.stdout}\n{res.stderr}")
            self.assertIn("OK:OSSL_TO_AGNI", res.stdout)

        def test_03_tls_loopback_peer_signature_policy(self) -> None:
            src = r"""module main;

import std::context::Context;
import std::crypto::mldsa;
import std::crypto::x509;
import std::io;
import std::net::addr::SocketAddr;
import std::net::tcp::TcpListener;
import std::net::tcp::TcpStream;
import std::net::tls;
import std::net::tls_policy;
import std::process;
import std::string::StringView;
import std::thread;
import std::time::duration::Duration;

fn fail_msg(msg: StringView, code: i32) {
    discard io::eprintln(msg);
    process::exit(code);
}

fn check(cond: bool, msg: StringView, code: i32) {
    if (!cond) {
        fail_msg(msg, code);
    }
}

fn run_mldsa_case(set: mldsa::ParameterSet, want_scheme: u16, combine_hybrid: bool) {
    let ca_id = match x509::generate_mldsa_self_signed(
        &x509::SelfSignedParams::defaults("tls-mldsa-ca").with_is_ca(true),
        set
    ) { ok(v) => move v, err(_) => { fail_msg("ca gen", 1); process::exit(1); } };
    let leaf_key = match mldsa::SigningKey::generate(set) { ok(k) => move k, err(_) => { fail_msg("leaf k", 2); process::exit(2); } };
    let leaf_csr = match x509::Csr::create_with_mldsa(
        &x509::CsrParams::defaults("localhost").with_dns("localhost"),
        &leaf_key
    ) { ok(c) => move c, err(_) => { fail_msg("leaf csr", 3); process::exit(3); } };
    let leaf_cert = match x509::sign_csr_with_mldsa(
        &leaf_csr, &ca_id.cert, &ca_id.key, &x509::IssueParams::leaf(Duration::from_secs(3600))
    ) { ok(c) => move c, err(_) => { fail_msg("leaf sign", 4); process::exit(4); } };
    let leaf_der = match leaf_cert.to_der() { ok(d) => move d, err(_) => { fail_msg("leaf der", 5); process::exit(5); } };
    let leaf_key_der = match leaf_key.export_pkcs8_der() { ok(d) => move d, err(_) => { fail_msg("leaf key der", 6); process::exit(6); } };
    let ca_pem = match ca_id.cert.to_pem() { ok(p) => move p, err(_) => { fail_msg("ca pem", 7); process::exit(7); } };

    let srv_id = match tls::Identity::from_der(leaf_der.as_slice(), leaf_key_der.expose()) {
        ok(id) => move id, err(_) => { fail_msg("srv id", 8); process::exit(8); }
    };
    let srv_ctx = match tls::ServerContext::new(tls::ServerConfig::new(move srv_id)) {
        ok(c) => move c, err(_) => { fail_msg("srv ctx", 9); process::exit(9); }
    };
    let listener = match TcpListener::bind(SocketAddr::v4(127, 0, 0, 1, 0)) {
        ok(l) => move l, err(_) => { fail_msg("bind", 10); process::exit(10); }
    };
    let port = match listener.local_addr() { ok(a) => a.port, err(_) => { fail_msg("laddr", 11); process::exit(11); } };
    let t = thread::start(fn [move listener, move srv_ctx](): i64 {
        let tcp = match listener.accept() { ok((s, _)) => move s, err(_) => { return 1; } };
        var s = match srv_ctx.accept(move tcp) { ok(x) => move x, err(_) => { return 2; } };
        var buf: u8[16] = [0; 16];
        let n = match s.read(&mut buf[..]) { ok(k) => k, err(_) => { return 3; } };
        if (n != 4) { return 4; }
        match s.write(&buf[0..n]) { ok(_) => {}, err(_) => { return 5; } }
        discard s.shutdown();
        return 0;
    });

    let cli_cfg = if (combine_hybrid) {
        tls::ClientConfig::new(tls::Trust::from_ca_pem(ca_pem.view().bytes()))
            .with_peer_signature(.require_ml_dsa)
            .with_key_exchange(.require_hybrid)
    } else {
        tls::ClientConfig::new(tls::Trust::from_ca_pem(ca_pem.view().bytes()))
            .with_peer_signature(.require_ml_dsa)
    };
    let cli_ctx = match tls::ClientContext::new(move cli_cfg) { ok(c) => move c, err(_) => { fail_msg("cli ctx", 13); process::exit(13); } };
    let tcp = match TcpStream::connect_host(&Context::none(), "127.0.0.1", port) {
        ok(s) => move s, err(_) => { fail_msg("connect", 14); process::exit(14); }
    };
    var c = match cli_ctx.connect("localhost", move tcp) { ok(s) => move s, err(_) => { fail_msg("tls connect", 15); process::exit(15); } };
    if let info = c.handshake_info() {
        check(info.is_tls13(), "tls13", 16);
        check(!info.resumed, "not resumed", 17);
        check(info.is_ml_dsa_peer_signature(), "is mldsa sig", 18);
        if let sig = info.peer_signature_scheme {
            check(sig == want_scheme, "sig scheme", 19);
        } else {
            fail_msg("sig null", 20);
        }
        if (combine_hybrid) {
            check(info.is_hybrid_key_exchange(), "hybrid kex", 21);
        }
    } else {
        fail_msg("info null", 22);
    }
    match c.tls_server_end_point() {
        ok(_) => { fail_msg("endpoint ok", 23); },
        err(e) => { check(e.kind == .protocol, "endpoint kind", 24); },
    }
    match c.write("ping".bytes()) { ok(_) => {}, err(_) => { fail_msg("write", 25); } }
    var rbuf: u8[16] = [0; 16];
    let rn = match c.read(&mut rbuf[..]) { ok(k) => k, err(_) => { fail_msg("read", 26); process::exit(26); } };
    check(rn == 4, "rn == 4", 27);
    discard c.shutdown();
    let rc = (move t).join();
    check(rc == 0, "srv thread", 29);
}

fn main() {
    // 1. Server require_ml_dsa without client-cert verification REJECTED at construction
    let srv_id = match tls::Identity::self_signed(&["localhost"], Duration::from_secs(3600)) {
        ok(id) => move id, err(_) => { fail_msg("ec id", 40); process::exit(40); }
    };
    match tls::ServerContext::new(tls::ServerConfig::new(move srv_id).with_peer_signature(.require_ml_dsa)) {
        ok(_) => { fail_msg("server require_ml_dsa accepted", 41); },
        err(e) => { check(e.kind == .invalid_input, "server err kind", 42); },
    }

    // 2. All three ML-DSA sets over loopback TLS 1.3 (+ combined require_hybrid on 65)
    run_mldsa_case(.ml_dsa_44, tls_policy::SIG_MLDSA44, false);
    run_mldsa_case(.ml_dsa_65, tls_policy::SIG_MLDSA65, true);
    run_mldsa_case(.ml_dsa_87, tls_policy::SIG_MLDSA87, false);

    // 3. Hybrid connection with classical ECDSA cert REJECTED when require_ml_dsa is set
    let ec_ca = match x509::generate_self_signed(&x509::SelfSignedParams::defaults("ec-ca").with_is_ca(true)) {
        ok(v) => move v, err(_) => { fail_msg("ec ca", 50); process::exit(50); }
    };
    let ec_csr = match x509::Csr::generate(&x509::CsrParams::defaults("localhost").with_dns("localhost")) {
        ok(v) => move v, err(_) => { fail_msg("ec csr", 51); process::exit(51); }
    };
    let ec_leaf = match x509::sign_csr(&ec_csr.csr, &ec_ca.cert, ec_ca.key_pem.view(), &x509::IssueParams::leaf(Duration::from_secs(3600))) {
        ok(v) => move v, err(_) => { fail_msg("ec leaf", 52); process::exit(52); }
    };
    let ec_leaf_pem = match ec_leaf.to_pem() { ok(p) => move p, err(_) => { fail_msg("ec pem", 53); process::exit(53); } };
    let ec_id = match tls::Identity::from_pem(ec_leaf_pem.view().bytes(), ec_csr.key_pem.view().bytes()) {
        ok(id) => move id, err(_) => { fail_msg("ec id", 54); process::exit(54); }
    };
    let ec_ctx = match tls::ServerContext::new(tls::ServerConfig::new(move ec_id).with_key_exchange(.require_hybrid)) {
        ok(c) => move c, err(_) => { fail_msg("ec ctx", 55); process::exit(55); }
    };
    let l2 = match TcpListener::bind(SocketAddr::v4(127, 0, 0, 1, 0)) { ok(l) => move l, err(_) => { fail_msg("bind2", 56); process::exit(56); } };
    let p2 = match l2.local_addr() { ok(a) => a.port, err(_) => { fail_msg("laddr2", 57); process::exit(57); } };
    let t2 = thread::start(fn [move l2, move ec_ctx](): i64 {
        match l2.accept() {
            ok((tcp, _)) => {
                discard ec_ctx.accept(move tcp);
            },
            err(_) => {},
        }
        return 0;
    });
    let strict_cli = match tls::ClientContext::new(
        tls::ClientConfig::new(tls::Trust::from_ca_pem(ec_ca.cert_pem.view().bytes()))
            .with_key_exchange(.require_hybrid)
            .with_peer_signature(.require_ml_dsa)
    ) { ok(c) => move c, err(_) => { fail_msg("strict cli", 59); process::exit(59); } };
    let tcp2 = match TcpStream::connect_host(&Context::none(), "127.0.0.1", p2) {
        ok(s) => move s, err(_) => { fail_msg("conn2", 60); process::exit(60); }
    };
    match strict_cli.connect("localhost", move tcp2) {
        ok(c_bad) => { discard move c_bad; fail_msg("classical cert accepted under require_ml_dsa", 61); },
        err(e) => {
            if (!(e.kind == .policy_mismatch || e.kind == .handshake_failed || e.kind == .certificate_invalid)) {
                discard io::eprintln(e.detail.view());
                fail_msg("reject kind", 62);
            }
        },
    }
    discard (move t2).join();

    discard io::println("OK:TLS_LOOPBACK");
}
"""
            exe = self.build_agni("tls_mldsa_loopback", src)
            res = self.run_bin(exe, timeout=60.0)
            self.assertEqual(res.returncode, 0, f"{res.stdout}\n{res.stderr}")
            self.assertIn("OK:TLS_LOOPBACK", res.stdout)

        def test_04_openssl_tls_interop_and_classical_group_rejection(self) -> None:
            if OPENSSL is None:
                self.skipTest("OpenSSL 3.6.0 not available")

            client_src = r"""module main;

import std::collection::array_list::ArrayList;
import std::context::Context;
import std::env;
import std::fs;
import std::io;
import std::net::tcp::TcpStream;
import std::net::tls;
import std::process;
import std::string::String;
import std::string::StringView;

fn read_bytes(path: StringView): ArrayList<u8> {
    match fs::read_bytes(path) {
        ok(b) => { return move b; },
        err(_) => { discard io::eprintln("read failed"); process::exit(1); },
    }
}

fn parse_u16_dec(s: StringView): u16 {
    var out: u16 = 0;
    let b = s.bytes();
    var i: usize = 0;
    while (i < b.len()) {
        out = out * 10 + ((b[i] - 48) as u16);
        i += 1;
    }
    return out;
}

fn main() {
    let a = env::args();
    let port_os = a[1].to_string_lossy();
    let ca_os = a[2].to_string_lossy();
    let mode_os = a[3].to_string_lossy();
    let sig_os = a[4].to_string_lossy();
    let port = parse_u16_dec(port_os.view());
    let ca_bytes = read_bytes(ca_os.view());
    let mode = mode_os.view();
    let want_sig = parse_u16_dec(sig_os.view());

    let cfg = if (mode == "ml_dsa_only") {
        tls::ClientConfig::new(tls::Trust::from_ca_pem(ca_bytes.as_slice()))
            .with_peer_signature(.require_ml_dsa)
    } else if (mode == "both") {
        tls::ClientConfig::new(tls::Trust::from_ca_pem(ca_bytes.as_slice()))
            .with_key_exchange(.require_hybrid)
            .with_peer_signature(.require_ml_dsa)
    } else if (mode == "hybrid_only") {
        tls::ClientConfig::new(tls::Trust::from_ca_pem(ca_bytes.as_slice()))
            .with_key_exchange(.require_hybrid)
    } else {
        tls::ClientConfig::new(tls::Trust::from_ca_pem(ca_bytes.as_slice()))
    };
    let ctx = match tls::ClientContext::new(move cfg) { ok(c) => move c, err(_) => { process::exit(5); } };
    let tcp = match TcpStream::connect_host(&Context::none(), "127.0.0.1", port) { ok(s) => move s, err(_) => { process::exit(6); } };
    match ctx.connect("localhost", move tcp) {
        ok(c0) => {
            var c = move c0;
            if let info = c.handshake_info() {
                if let s = info.peer_signature_scheme {
                    if (s != want_sig) {
                        discard io::eprintln($"SIG_MISMATCH:{s}");
                        process::exit(3);
                    }
                } else {
                    discard io::eprintln("SIG_NULL");
                    process::exit(4);
                }
                discard c.write("GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n".bytes());
                var buf: u8[256] = [0; 256];
                discard c.read(&mut buf[..]);
                discard c.shutdown();
                discard io::println($"OK:{info.group_class.description()}:{want_sig}");
            } else {
                process::exit(7);
            }
        },
        err(e) => {
            discard io::eprintln($"ERR:{e.detail}");
            process::exit(2);
        },
    }
}
"""
            client_exe = self.build_agni("ossl_tls_client", client_src)

            for tag, alg, want_sig in (
                ("m44", "ML-DSA-44", str(0x0904)),
                ("m65", "ML-DSA-65", str(0x0905)),
                ("m87", "ML-DSA-87", str(0x0906)),
            ):
                chain = self._openssl_make_cert_chain(f"tls_{tag}", alg, alg)
                port = _free_port()
                proc = subprocess.Popen(
                    [
                        str(OPENSSL), "s_server",
                        "-accept", f"127.0.0.1:{port}",
                        "-cert", str(chain["leaf_cert"]),
                        "-key", str(chain["leaf_key"]),
                        "-tls1_3",
                        "-groups", "X25519MLKEM768:X25519",
                        "-www",
                        "-naccept", "2",
                        "-quiet",
                    ],
                    cwd=chain["dir"],
                    stdout=subprocess.DEVNULL,
                    stderr=subprocess.PIPE,
                    text=True,
                )
                try:
                    _wait_for_port(port)
                    res = self.run_bin(client_exe, [str(port), str(chain["ca_cert"]), "both", want_sig])
                    self.assertEqual(res.returncode, 0, f"{tag} both failed:\n{res.stdout}\n{res.stderr}")
                    self.assertIn(f"OK:hybrid:{want_sig}", res.stdout)
                finally:
                    proc.terminate()
                    try:
                        proc.wait(timeout=5)
                    except subprocess.TimeoutExpired:
                        proc.kill()
                    if proc.stderr is not None:
                        proc.stderr.close()

            # Classical group (X25519 only) with ML-DSA-65 cert MUST be REJECTED when require_hybrid is set
            chain65 = self._openssl_make_cert_chain("tls_classic_grp", "ML-DSA-65", "ML-DSA-65")
            port_c = _free_port()
            proc_c = subprocess.Popen(
                [
                    str(OPENSSL), "s_server",
                    "-accept", f"127.0.0.1:{port_c}",
                    "-cert", str(chain65["leaf_cert"]),
                    "-key", str(chain65["leaf_key"]),
                    "-tls1_3",
                    "-groups", "X25519",
                    "-www",
                    "-naccept", "2",
                    "-quiet",
                ],
                cwd=chain65["dir"],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.PIPE,
                text=True,
            )
            try:
                _wait_for_port(port_c)
                res_c = self.run_bin(client_exe, [str(port_c), str(chain65["ca_cert"]), "hybrid_only", str(0x0905)])
                self.assertNotEqual(res_c.returncode, 0, f"expected classical group rejection: {res_c.stdout}")
            finally:
                proc_c.terminate()
                try:
                    proc_c.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc_c.kill()
                if proc_c.stderr is not None:
                    proc_c.stderr.close()

            # Agni server (ML-DSA-65 cert) <-> OpenSSL 3.6.0 s_client
            server_src = r"""module main;

import std::crypto::mldsa;
import std::crypto::x509;
import std::env;
import std::fs;
import std::io;
import std::net::addr::SocketAddr;
import std::net::tcp::TcpListener;
import std::net::tls;
import std::process;
import std::string::String;
import std::string::StringView;
import std::time::duration::Duration;

fn write_bytes(path: StringView, data: Slice<u8>) {
    match fs::write_file(path, data) { ok() => {}, err(_) => { process::exit(9); } }
}

fn main() {
    let a = env::args();
    let port_os = a[1].to_string_lossy();
    let ca_os = a[2].to_string_lossy();
    let ca_id = match x509::generate_mldsa_self_signed(
        &x509::SelfSignedParams::defaults("agni-s-ca").with_is_ca(true),
        .ml_dsa_65
    ) { ok(v) => move v, err(_) => { process::exit(1); } };
    let leaf_k = match mldsa::SigningKey::generate(.ml_dsa_65) { ok(k) => move k, err(_) => { process::exit(2); } };
    let leaf_csr = match x509::Csr::create_with_mldsa(
        &x509::CsrParams::defaults("localhost").with_dns("localhost"),
        &leaf_k
    ) { ok(c) => move c, err(_) => { process::exit(3); } };
    let leaf_cert = match x509::sign_csr_with_mldsa(
        &leaf_csr, &ca_id.cert, &ca_id.key, &x509::IssueParams::leaf(Duration::from_secs(3600))
    ) { ok(c) => move c, err(_) => { process::exit(4); } };
    let ca_pem = match ca_id.cert.to_pem() { ok(p) => move p, err(_) => { process::exit(5); } };
    write_bytes(ca_os.view(), ca_pem.view().bytes());
    let lder = match leaf_cert.to_der() { ok(d) => move d, err(_) => { process::exit(6); } };
    let kder = match leaf_k.export_pkcs8_der() { ok(d) => move d, err(_) => { process::exit(7); } };
    let srv_id = match tls::Identity::from_der(lder.as_slice(), kder.expose()) { ok(id) => move id, err(_) => { process::exit(8); } };
    let srv_ctx = match tls::ServerContext::new(tls::ServerConfig::new(move srv_id).with_key_exchange(.require_hybrid)) {
        ok(c) => move c, err(_) => { process::exit(10); }
    };
    let listener = match TcpListener::bind(SocketAddr::v4(127, 0, 0, 1, 0)) { ok(l) => move l, err(_) => { process::exit(11); } };
    let port = match listener.local_addr() { ok(ad) => ad.port, err(_) => { process::exit(12); } };
    var p_str = String::new();
    discard p_str.try_write($"{port}");
    write_bytes(port_os.view(), p_str.view().bytes());
    let (tcp, _) = match listener.accept() { ok(p) => move p, err(_) => { process::exit(13); } };
    var s = match srv_ctx.accept(move tcp) { ok(x) => move x, err(_) => { process::exit(14); } };
    discard s.write("HELLO_MLDSA".bytes());
    discard s.shutdown();
    discard io::println("OK:AGNI_SRV");
}
"""
            srv_exe = self.build_agni("agni_mldsa_srv", server_src)
            port_file = self.root / "srv_port.txt"
            ca_file = self.root / "srv_ca.pem"
            srv_proc = subprocess.Popen(
                [str(srv_exe), str(port_file), str(ca_file)],
                cwd=self.root,
                env=self.env,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
            )
            try:
                deadline = time.monotonic() + 10.0
                while time.monotonic() < deadline and not port_file.is_file():
                    if srv_proc.poll() is not None:
                        out, err = srv_proc.communicate()
                        self.fail(f"agni server exited early:\n{out}\n{err}")
                    time.sleep(0.05)
                srv_port = int(port_file.read_text(encoding="utf-8").strip())
                s_res = subprocess.run(
                    [
                        str(OPENSSL), "s_client",
                        "-connect", f"127.0.0.1:{srv_port}",
                        "-CAfile", str(ca_file),
                        "-verify_hostname", "localhost",
                        "-verify_return_error",
                        "-tls1_3",
                        "-groups", "X25519MLKEM768",
                    ],
                    input="",
                    capture_output=True,
                    text=True,
                    timeout=20,
                )
                self.assertEqual(s_res.returncode, 0, f"s_client failed:\n{s_res.stdout}\n{s_res.stderr}")
                self.assertIn("HELLO_MLDSA", s_res.stdout)
                out, err = srv_proc.communicate(timeout=10)
                self.assertEqual(srv_proc.returncode, 0, f"{out}\n{err}")
                self.assertIn("OK:AGNI_SRV", out)
            finally:
                if srv_proc.poll() is None:
                    srv_proc.terminate()
                    srv_proc.wait(timeout=5)
                if srv_proc.stdout is not None:
                    srv_proc.stdout.close()
                if srv_proc.stderr is not None:
                    srv_proc.stderr.close()

    return [("PqcX509TlsAuthTests", PqcX509TlsAuthTests)]


def _section_protected_secret() -> list[tuple[str, type[unittest.TestCase]]]:
    """Roadmap M2-S04: ProtectedBytes (OS page locking, dump exclusion, redaction, wipe) and GuardedAllocator."""

    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest


    class ProtectedSecretAndGuardedTests(unittest.TestCase):
        def setUp(self):
            work = tempfile.TemporaryDirectory(prefix="m2-s04-")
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

        def invoke(self, *args):
            return subprocess.run(
                [str(COMPILER), *args],
                cwd=self.root,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=120,
            )

        def check_fail(self, source, expected_code):
            path = self.root / "fail.agni"
            path.write_text(source, encoding="utf-8")
            res = self.invoke("check", str(path), "--cache-root", str(self.root / "cache"))
            self.assertNotEqual(res.returncode, 0, (source, res.stdout, res.stderr))
            combined = res.stdout + "\n" + res.stderr
            self.assertIn(expected_code, combined, (expected_code, combined))

        def build_exe(self, source, name="main"):
            src = self.root / f"{name}.agni"
            exe = self.root / (f"{name}.exe" if os.name == "nt" else name)
            src.write_text(source, encoding="utf-8")
            res = self.invoke(
                "build", str(src), "-o", str(exe), "--cache-root", str(self.root / "cache")
            )
            self.assertEqual(res.returncode, 0, (res.stdout, res.stderr))
            return exe

        def build_and_run(self, source, expected_exit=0):
            exe = self.build_exe(source)
            run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
            self.assertEqual(run.returncode, expected_exit, (run.stdout, run.stderr))

        def test_protected_bytes_policies_operations_and_lifecycle(self):
            is_windows = "true" if os.name == "nt" else "false"
            is_linux = "true" if sys.platform.startswith("linux") else "false"
            self.build_and_run(
                f"""module main;
    import std::fmt;
    import std::memory::protected::DumpExclusion;
    import std::memory::protected::LockMode;
    import std::memory::protected::ProtectError;
    import std::memory::protected::ProtectedBytes;
    import std::memory::protected::ProtectedInitError;
    import std::memory::protected::Protection;
    import std::memory::protected::ProtectionOutcome;
    import std::string::String;
    import std::string::StringView;

    fn check_send_sync<T: Transfer + Share>(_v: &T): bool {{
        return true;
    }}

    fn take_by_move(var s: ProtectedBytes): bool {{
        if (!s.matches("top-secret-key".bytes())) {{
            return false;
        }}
        s.wipe();
        let exposed = s.expose();
        if (exposed.len() != 14) {{
            return false;
        }}
        var i: usize = 0;
        while (i < exposed.len()) {{
            if (exposed[i] != 0) {{
                return false;
            }}
            i += 1;
        }}
        return !s.matches("top-secret-key".bytes());
    }}

    fn main(): i32 {{
        let is_windows = {is_windows};
        let is_linux = {is_linux};

        // 1. Empty zero-page handle.
        let empty_opts = Protection::new().with_locking(.required).with_dump_exclusion(.required);
        let empty = match ProtectedBytes::from_slice("".bytes(), empty_opts) {{
            ok(b) => move b,
            err(_) => {{ return 1; }},
        }};
        if (!empty.is_empty() || empty.len() != 0 || !empty.matches("".bytes())) {{
            return 2;
        }}
        let er = empty.protection();
        if (er.locking != .disabled || er.dump_exclusion != .disabled || er.locked_bytes != 0 || er.page_size == 0) {{
            return 3;
        }}

        // 2. Disabled locking & dump exclusion.
        let disabled_opts = Protection::new().with_locking(.disabled).with_dump_exclusion(.disabled);
        let s_dis = match ProtectedBytes::from_slice("alpha".bytes(), disabled_opts) {{
            ok(b) => move b,
            err(_) => {{ return 10; }},
        }};
        if (s_dis.len() != 5 || s_dis.is_empty()) {{ return 11; }}
        if (!s_dis.matches("alpha".bytes()) || s_dis.matches("alphb".bytes()) || s_dis.matches("alph".bytes())) {{
            return 12;
        }}
        let dr = s_dis.protection();
        if (dr.locking != .disabled || dr.dump_exclusion != .disabled || dr.locked_bytes != 0) {{
            return 13;
        }}
        if (!(dr.description() == "ProtectionReport(locking=disabled, dump_exclusion=disabled)")) {{
            return 14;
        }}

        // 3. Redaction via fmt::Describe and interpolation.
        if (!(s_dis.description() == "ProtectedBytes(redacted)")) {{
            return 20;
        }}
        var buf_storage: u8[64] = [0; 64];
        var fbuf = fmt::Buffer::over(&mut buf_storage);
        match fbuf.try_write($"{{s_dis}}") {{
            ok() => {{}},
            err(_) => {{ return 21; }},
        }}
        let fbytes = fbuf.as_bytes();
        let expected = "ProtectedBytes(redacted)".bytes();
        if (fbytes.len() != expected.len()) {{
            return 22;
        }}
        var fi: usize = 0;
        while (fi < fbytes.len()) {{
            if (fbytes[fi] != expected[fi]) {{
                return 22;
            }}
            fi += 1;
        }}

        // 4. Best-effort policy.
        let best = match ProtectedBytes::from_slice("best-secret".bytes(), Protection::new()) {{
            ok(b) => move b,
            err(_) => {{ return 30; }},
        }};
        let br = best.protection();
        if (is_windows) {{
            if (br.locking != .applied || br.locked_bytes < br.page_size) {{ return 31; }}
            if (br.dump_exclusion != .unsupported) {{ return 32; }}
        }}
        if (is_linux) {{
            if (br.dump_exclusion != .applied && br.dump_exclusion != .denied) {{ return 33; }}
        }}
        if (!check_send_sync(&best)) {{ return 34; }}

        // 5. Required locking succeeds for small allocation.
        let req_lock = Protection::new().with_locking(.required).with_dump_exclusion(.disabled);
        let locked = match ProtectedBytes::from_slice("locked-material".bytes(), req_lock) {{
            ok(b) => move b,
            err(_) => {{ return 40; }},
        }};
        let lr = locked.protection();
        if (lr.locking != .applied || lr.locked_bytes != lr.page_size) {{ return 41; }}
        if (lr.dump_exclusion != .disabled) {{ return 42; }}
        if (!locked.matches("locked-material".bytes())) {{ return 43; }}

        // 6. Required dump exclusion reports unsupported on Windows/macOS.
        if (!is_linux) {{
            let req_dump = Protection::new().with_locking(.required).with_dump_exclusion(.required);
            match ProtectedBytes::from_slice("never-copied".bytes(), req_dump) {{
                ok(_) => {{ return 50; }},
                err(e) => {{
                    if (e != .dump_exclusion_unsupported) {{ return 51; }}
                }},
            }}
        }}

        // 7. Giant required lock request triggers lock_denied (or allocation_failed on low-quota hosts).
        if (is_windows) {{
            let giant_len: usize = 512 * 1024 * 1024;
            match ProtectedBytes::zeroed(giant_len, req_lock) {{
                ok(_) => {{ return 55; }},
                err(e) => {{
                    if (e != .lock_denied && e != .allocation_failed) {{ return 56; }}
                }},
            }}
        }}

        // 8. Overflowing length fails with invalid_length.
        let huge_len: usize = 9223372036854775807;
        match ProtectedBytes::zeroed(huge_len, disabled_opts) {{
            ok(_) => {{ return 58; }},
            err(e) => {{
                if (e != .invalid_length) {{ return 59; }}
            }},
        }}

        // 9. zeroed() produces all zeros.
        let z = match ProtectedBytes::zeroed(64, req_lock) {{
            ok(b) => move b,
            err(_) => {{ return 60; }},
        }};
        let zb = z.expose();
        var zi: usize = 0;
        while (zi < zb.len()) {{
            if (zb[zi] != 0) {{ return 61; }}
            zi += 1;
        }}

        // 10. init_with() writes directly into protected locked page, then moves & wipes.
        let inited = match ProtectedBytes::init_with(14, req_lock, fn(dst: SliceMut<u8>) {{
            let src = "top-secret-key".bytes();
            var i: usize = 0;
            while (i < src.len()) {{
                dst[i] = src[i];
                i += 1;
            }}
        }}) {{
            ok(b) => move b,
            err(_) => {{ return 70; }},
        }};
        if (!inited.matches("top-secret-key".bytes())) {{ return 71; }}
        if (!take_by_move(move inited)) {{ return 72; }}

        // 11. try_init_with() succeeds and propagates callback error after wiping/releasing.
        let tri_ok = match ProtectedBytes::try_init_with(4, req_lock, fn(dst: SliceMut<u8>): void fails i32 {{
            dst[0] = 0xAA;
            dst[1] = 0xBB;
            dst[2] = 0xCC;
            dst[3] = 0xDD;
            return ok();
        }}) {{
            ok(b) => move b,
            err(_) => {{ return 80; }},
        }};
        let tb = tri_ok.expose();
        if (tb[0] != 0xAA || tb[1] != 0xBB || tb[2] != 0xCC || tb[3] != 0xDD) {{
            return 81;
        }}
        match ProtectedBytes::try_init_with(16, req_lock, fn(dst: SliceMut<u8>): void fails i32 {{
            dst[0] = 0x5A;
            dst[15] = 0xA5;
            return err(77);
        }}) {{
            ok(_) => {{ return 82; }},
            err(e) => {{
                match (move e) {{
                    .protect {{ cause: _ }} => {{ return 83; }},
                    .callback {{ cause }} => {{
                        if (cause != 77) {{ return 84; }}
                    }},
                }}
            }},
        }}

        // 12. Repeated alloc/lock/drop cycles release pages cleanly.
        var iter: usize = 0;
        while (iter < 64) {{
            let tmp = match ProtectedBytes::from_slice("cycle-secret-data".bytes(), req_lock) {{
                ok(b) => move b,
                err(_) => {{ return 90; }},
            }};
            if (!tmp.matches("cycle-secret-data".bytes())) {{ return 91; }}
            iter += 1;
        }}

        return 0;
    }}
    """,
                expected_exit=0,
            )

        def test_protected_bytes_compile_fail_no_copy_and_no_eq(self):
            self.check_fail(
                """module main;
import std::memory::protected::ProtectedBytes;
import std::memory::protected::Protection;

fn main(): i32 {
    let a = match ProtectedBytes::from_slice("secret".bytes(), Protection::new().with_locking(.disabled)) {
        ok(b) => move b,
        err(_) => { return 1; },
    };
    let b = a;
    return if (a.len() == b.len()) { 0 } else { 1 };
}
""",
                "E0205",
            )
            self.check_fail(
                """module main;
import std::memory::protected::ProtectedBytes;
import std::memory::protected::Protection;

fn main(): i32 {
    let a = match ProtectedBytes::from_slice("secret".bytes(), Protection::new().with_locking(.disabled)) {
        ok(b) => move b,
        err(_) => { return 1; },
    };
    let b = match ProtectedBytes::from_slice("secret".bytes(), Protection::new().with_locking(.disabled)) {
        ok(x) => move x,
        err(_) => { return 2; },
    };
    return if (a == b) { 0 } else { 1 };
}
""",
                "E",
            )

        def test_guarded_allocator_with_containers_and_zero_leaks(self):
            self.build_and_run(
                """module main;
import std::collection::array_list::ArrayList;
import std::collection::hash_map::Map;
import std::memory::alloc_ref::AllocRef;
import std::memory::core::Allocator;
import std::memory::core::Layout;
import std::memory::guarded::GuardedAllocator;
import std::sync::arc::AtomicShared;

fn main(): i32 {
    let guard = AtomicShared<GuardedAllocator>::new(GuardedAllocator::new());
    let aref = AllocRef::shared(guard.clone());
    if (guard.get().page_size() == 0 || guard.get().live_allocations() != 0) {
        return 1;
    }

    // 1. ArrayList::using triggers alloc, multiple realloc growths, and free.
    {
        var list = ArrayList<u64>::using(aref.clone());
        var i: u64 = 0;
        while (i < 200) {
            list.push(i * 3 + 1);
            i += 1;
        }
        if (guard.get().live_allocations() == 0 || guard.get().live_bytes() == 0) {
            return 2;
        }
        i = 0;
        while (i < 200) {
            if (list[i as usize] != i * 3 + 1) {
                return 3;
            }
            i += 1;
        }
    }
    if (guard.get().live_allocations() != 0 || guard.get().live_bytes() != 0) {
        return 4;
    }

    // 2. Map::using exercises allocations, resizing, lookups, and teardown.
    {
        var m = Map<u64, u64>::using(aref.clone());
        var k: u64 = 0;
        while (k < 64) {
            m.insert(k, k * 10 + 7);
            k += 1;
        }
        k = 0;
        while (k < 64) {
            if let v = m.get(&k) {
                if (*v != k * 10 + 7) {
                    return 5;
                }
            } else {
                return 6;
            }
            k += 1;
        }
    }
    if (guard.get().live_allocations() != 0 || guard.get().live_bytes() != 0) {
        return 7;
    }

    // 3. Direct zero-sized and aligned allocations.
    let zlayout = match Layout::from_size_align(0, 8) {
        ok(l) => l,
        err(_) => { return 8; },
    };
    let zptr = match guard.get().alloc(zlayout) {
        ok(p) => p,
        err(_) => { return 9; },
    };
    if (guard.get().live_allocations() != 1) {
        return 10;
    }
    unsafe {
        guard.get().free(zptr, zlayout);
    }
    if (guard.get().live_allocations() != 0 || guard.get().live_bytes() != 0) {
        return 11;
    }

    // 4. Alignment above page size is rejected cleanly.
    let too_aligned = match Layout::from_size_align(16, guard.get().page_size() * 2) {
        ok(l) => l,
        err(_) => { return 12; },
    };
    match guard.get().alloc(too_aligned) {
        ok(_) => { return 13; },
        err(e) => {
            match e {
                .invalid_layout => {},
                .out_of_memory => { return 14; },
            }
        },
    }

    if (guard.get().total_allocations() < 4) {
        return 15;
    }
    return 0;
}
""",
                expected_exit=0,
            )

        def test_guarded_allocator_catches_one_byte_overflow_in_subprocess(self):
            exe = self.build_exe(
                """module main;
import std::memory::core::Allocator;
import std::memory::core::Layout;
import std::memory::guarded::GuardedAllocator;

fn main(): i32 {
    let g = GuardedAllocator::new();
    let layout = match Layout::from_size_align(17, 1) {
        ok(l) => l,
        err(_) => { return 1; },
    };
    let ptr = match g.alloc(layout) {
        ok(p) => p,
        err(_) => { return 2; },
    };
    unsafe {
        // Valid last byte.
        ptr.add(16).write_volatile(0x42);
        // 1-byte overflow right onto trailing guard page: must fault.
        ptr.add(17).write_volatile(0x99);
        g.free(ptr, layout);
    }
    return 0;
}
""",
                name="overflow_guard",
            )
            run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
            self.assertNotEqual(run.returncode, 0, "expected guard page fault on 1-byte overflow")

    return [("ProtectedSecretAndGuardedTests", ProtectedSecretAndGuardedTests)]


def _section_mtls_revocation() -> list[tuple[str, type[unittest.TestCase]]]:
    """M2-S05 tests: TLS ClientAuth (mTLS), VerifiedPeer, X.509 Purpose/CRL/OCSP revocation,
OCSP stapling, and TLS 1.3 Exporters / RFC 9266 `tls-exporter` channel binding.
"""


    import hashlib
    import os
    from pathlib import Path
    import shutil
    import subprocess
    import sys
    import tempfile
    import unittest


    ROOT = _AGNI_REPO_ROOT


    def _resolve_compiler() -> Path:
        if env := os.environ.get("AGNI_CLI", "").strip():
            return Path(env).resolve(strict=True)
        for build_dir in ("build-release", "build", "build-debug"):
            exe = "agni.exe" if os.name == "nt" else "agni"
            for sub in (Path(build_dir) / "bin" / exe, Path(build_dir) / exe):
                candidate = ROOT / sub
                if candidate.is_file():
                    return candidate.resolve()
        raise RuntimeError("agni executable not found")


    def _find_vendor_stage(compiler: Path) -> Path | None:
        candidates: list[Path] = []
        if env := os.environ.get("AGNI_INTERNAL_VENDOR_ROOT", "").strip():
            candidates.append(Path(env).expanduser().resolve())
        candidates.extend([
            compiler.parent / "vendor-stage",
            compiler.parent.parent / "vendor-stage",
            ROOT / "build-release" / "vendor-stage",
            Path(r"C:\repos\cairn\build-release\vendor-stage"),
        ])
        for cand in candidates:
            if (cand / "aws-lc").is_dir():
                return cand
        return None


    def _openssl_is_35_or_newer(openssl: Path) -> bool:
        try:
            r = subprocess.run([str(openssl), "version"], capture_output=True, text=True, timeout=10)
        except OSError:
            return False
        if r.returncode != 0:
            return False
        parts = r.stdout.strip().split()
        if len(parts) >= 2 and parts[0] == "OpenSSL":
            ver = parts[1].split(".")
            try:
                return (int(ver[0]), int(ver[1])) >= (3, 5)
            except (IndexError, ValueError):
                return False
        return False


    def _find_openssl() -> Path:
        for cand in (
            Path(r"C:\openssl\bin\openssl.exe"),
            Path(shutil.which("openssl") or ""),
        ):
            if cand and cand.is_file():
                return cand
        raise RuntimeError("openssl executable not found")


    def _run_openssl(openssl: Path, args: list[str], cwd: Path) -> subprocess.CompletedProcess[str]:
        proc = subprocess.run(
            [str(openssl), *args],
            cwd=cwd,
            capture_output=True,
            text=True,
            timeout=30,
        )
        if proc.returncode != 0:
            raise RuntimeError(
                f"openssl {' '.join(args)} failed (rc={proc.returncode}):\n"
                f"STDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}"
            )
        return proc


    def _write_ca_conf(path: Path, ca_dir: Path, eku_default: str = "clientAuth") -> None:
        dir_posix = ca_dir.as_posix()
        path.write_text(
            f"""
    [ ca ]
    default_ca = CA_default

    [ CA_default ]
    dir               = {dir_posix}
    certs             = $dir
    crl_dir           = $dir
    new_certs_dir     = $dir
    database          = $dir/index.txt
    serial            = $dir/serial
    crlnumber         = $dir/crlnumber
    default_md        = sha256
    preserve          = no
    policy            = policy_any
    unique_subject    = no
    default_days      = 365
    default_crl_days  = 30
    copy_extensions   = copy

    [ policy_any ]
    commonName        = supplied

    [ req ]
    distinguished_name = req_dn
    prompt             = no

    [ req_dn ]
    CN = test

    [ v3_ca ]
    basicConstraints = critical, CA:TRUE
    keyUsage = critical, keyCertSign, cRLSign, digitalSignature
    subjectKeyIdentifier = hash

    [ v3_server ]
    basicConstraints = critical, CA:FALSE
    keyUsage = critical, digitalSignature
    extendedKeyUsage = serverAuth
    subjectAltName = DNS:localhost, IP:127.0.0.1

    [ v3_client ]
    basicConstraints = critical, CA:FALSE
    keyUsage = critical, digitalSignature
    extendedKeyUsage = clientAuth
    subjectAltName = DNS:client.local

    [ v3_ocsp ]
    basicConstraints = critical, CA:FALSE
    keyUsage = critical, digitalSignature
    extendedKeyUsage = OCSPSigning

    [ v3_crl ]
    authorityKeyIdentifier = keyid:always
    """,
            encoding="utf-8",
        )


    def _init_ca_dir(ca_dir: Path) -> None:
        ca_dir.mkdir(parents=True, exist_ok=True)
        (ca_dir / "index.txt").write_text("", encoding="utf-8")
        (ca_dir / "index.txt.attr").write_text("unique_subject = no\n", encoding="utf-8")
        (ca_dir / "serial").write_text("1000\n", encoding="utf-8")
        (ca_dir / "crlnumber").write_text("1000\n", encoding="utf-8")


    def _generate_ec_key_and_cert(
        openssl: Path,
        ca_conf: Path,
        ca_cert: Path,
        ca_key: Path,
        prefix: Path,
        cn: str,
        ext_section: str,
        startdate: str | None = None,
        enddate: str | None = None,
    ) -> tuple[Path, Path, Path]:
        key = prefix.with_suffix(".key.pem")
        csr = prefix.with_suffix(".csr.pem")
        cert = prefix.with_suffix(".cert.pem")
        der = prefix.with_suffix(".cert.der")
        _run_openssl(
            openssl,
            ["genpkey", "-algorithm", "EC", "-pkeyopt", "ec_paramgen_curve:P-256", "-out", str(key)],
            prefix.parent,
        )
        _run_openssl(
            openssl,
            ["req", "-new", "-key", str(key), "-subj", f"/CN={cn}", "-out", str(csr)],
            prefix.parent,
        )
        ca_args = [
            "ca", "-batch", "-config", str(ca_conf),
            "-cert", str(ca_cert), "-keyfile", str(ca_key),
            "-extensions", ext_section,
            "-in", str(csr), "-out", str(cert),
        ]
        if startdate and enddate:
            ca_args.extend(["-startdate", startdate, "-enddate", enddate])
        _run_openssl(openssl, ca_args, prefix.parent)
        _run_openssl(
            openssl,
            ["x509", "-in", str(cert), "-outform", "DER", "-out", str(der)],
            prefix.parent,
        )
        return key, cert, der


    def _generate_mldsa_key_and_cert(
        openssl: Path,
        ca_conf: Path,
        ca_cert: Path,
        ca_key: Path,
        prefix: Path,
        cn: str,
        ext_section: str,
    ) -> tuple[Path, Path]:
        key = prefix.with_suffix(".key.pem")
        csr = prefix.with_suffix(".csr.pem")
        cert = prefix.with_suffix(".cert.pem")
        _run_openssl(openssl, ["genpkey", "-algorithm", "ML-DSA-65", "-out", str(key)], prefix.parent)
        _run_openssl(
            openssl,
            ["req", "-new", "-key", str(key), "-subj", f"/CN={cn}", "-out", str(csr)],
            prefix.parent,
        )
        _run_openssl(
            openssl,
            [
                "ca", "-batch", "-config", str(ca_conf),
                "-cert", str(ca_cert), "-keyfile", str(ca_key),
                "-extensions", ext_section,
                "-md", "null",
                "-in", str(csr), "-out", str(cert),
            ],
            prefix.parent,
        )
        return key, cert


    def _tamper_last_byte(src: Path, dst: Path) -> None:
        data = bytearray(src.read_bytes())
        data[-1] ^= 0xFF
        dst.write_bytes(bytes(data))


    def _bytes_decl(name: str, path: Path) -> str:
        data = path.read_bytes()
        vals = ", ".join(str(b) for b in data)
        return f"let {name}: u8[{len(data)}] = [{vals}];"


    def _sha256_hex_for_spki(openssl: Path, cert_path: Path, cwd: Path) -> bytes:
        pub = subprocess.run(
            [str(openssl), "x509", "-in", str(cert_path), "-pubkey", "-noout"],
            cwd=cwd, capture_output=True, check=True,
        ).stdout
        spki_der = subprocess.run(
            [str(openssl), "pkey", "-pubin", "-outform", "DER"],
            cwd=cwd, input=pub, capture_output=True, check=True,
        ).stdout
        return hashlib.sha256(spki_der).digest()


    def _bytes_array_literal(b: bytes) -> str:
        return "[" + ", ".join(str(x) for x in b) + "]"


    class TestRoadmapM2S05MtlsRevocation(unittest.TestCase):
        compiler: Path
        vendor_stage: Path | None
        openssl: Path

        @classmethod
        def setUpClass(cls) -> None:
            cls.compiler = _resolve_compiler()
            cls.vendor_stage = _find_vendor_stage(cls.compiler)
            cls.openssl = _find_openssl()

        def _run_agni(self, source: str, work: Path, name: str = "main") -> subprocess.CompletedProcess[str]:
            src = work / f"{name}.agni"
            exe = work / (f"{name}.exe" if os.name == "nt" else name)
            src.write_text(source, encoding="utf-8")
            env = os.environ.copy()
            if self.vendor_stage is not None:
                env["AGNI_INTERNAL_VENDOR_ROOT"] = str(self.vendor_stage)
            build = subprocess.run(
                [str(self.compiler), "build", str(src), "-o", str(exe), "--no-daemon"],
                cwd=work,
                env=env,
                capture_output=True,
                text=True,
                timeout=120,
            )
            if build.returncode != 0:
                self.fail(
                    f"agni build failed (rc={build.returncode}):\n"
                    f"STDOUT:\n{build.stdout}\nSTDERR:\n{build.stderr}"
                )
            run = subprocess.run(
                [str(exe)],
                cwd=work,
                env=env,
                capture_output=True,
                text=True,
                timeout=60,
            )
            if run.returncode != 0:
                self.fail(
                    f"agni binary failed (rc={run.returncode}):\n"
                    f"STDOUT:\n{run.stdout}\nSTDERR:\n{run.stderr}"
                )
            return run

        def test_x509_purpose_spki_crl_and_ocsp(self) -> None:
            with tempfile.TemporaryDirectory(prefix="agni_m2_s05_x509_") as tmp:
                work = Path(tmp)
                ca_dir = work / "ca"
                other_dir = work / "other_ca"
                _init_ca_dir(ca_dir)
                _init_ca_dir(other_dir)
                ca_conf = work / "ca.cnf"
                other_conf = work / "other.cnf"
                _write_ca_conf(ca_conf, ca_dir)
                _write_ca_conf(other_conf, other_dir)

                ca_key = ca_dir / "ca.key.pem"
                ca_cert = ca_dir / "ca.cert.pem"
                _run_openssl(
                    self.openssl,
                    [
                        "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256",
                        "-nodes", "-keyout", str(ca_key), "-out", str(ca_cert),
                        "-days", "365", "-subj", "/CN=RootCA",
                        "-config", str(ca_conf), "-extensions", "v3_ca",
                    ],
                    work,
                )

                other_key = other_dir / "ca.key.pem"
                other_cert = other_dir / "ca.cert.pem"
                _run_openssl(
                    self.openssl,
                    [
                        "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256",
                        "-nodes", "-keyout", str(other_key), "-out", str(other_cert),
                        "-days", "365", "-subj", "/CN=OtherCA",
                        "-config", str(other_conf), "-extensions", "v3_ca",
                    ],
                    work,
                )

                _, server_cert, server_der = _generate_ec_key_and_cert(
                    self.openssl, ca_conf, ca_cert, ca_key, work / "server", "localhost", "v3_server",
                )
                _, good_client_cert, good_client_der = _generate_ec_key_and_cert(
                    self.openssl, ca_conf, ca_cert, ca_key, work / "good_client", "good.client", "v3_client",
                )
                _, rev_client_cert, rev_client_der = _generate_ec_key_and_cert(
                    self.openssl, ca_conf, ca_cert, ca_key, work / "rev_client", "rev.client", "v3_client",
                )

                # Revoke rev_client
                _run_openssl(
                    self.openssl,
                    ["ca", "-batch", "-config", str(ca_conf), "-cert", str(ca_cert), "-keyfile", str(ca_key), "-revoke", str(rev_client_cert)],
                    work,
                )

                # Generate fresh CRL (valid for 30 days)
                crl_pem = work / "ca.crl.pem"
                crl_der = work / "ca.crl.der"
                _run_openssl(
                    self.openssl,
                    ["ca", "-batch", "-gencrl", "-config", str(ca_conf), "-cert", str(ca_cert), "-keyfile", str(ca_key), "-crldays", "30", "-out", str(crl_pem)],
                    work,
                )
                _run_openssl(
                    self.openssl,
                    ["crl", "-in", str(crl_pem), "-outform", "DER", "-out", str(crl_der)],
                    work,
                )
                tampered_crl_der = work / "ca.crl.tampered.der"
                _tamper_last_byte(crl_der, tampered_crl_der)

                # Generate OCSP responses (good, revoked, tampered) using CA as signer
                ocsp_good_req = work / "ocsp_good.req"
                ocsp_good_der = work / "ocsp_good.der"
                _run_openssl(
                    self.openssl,
                    ["ocsp", "-issuer", str(ca_cert), "-cert", str(good_client_cert), "-no_nonce", "-reqout", str(ocsp_good_req)],
                    work,
                )
                _run_openssl(
                    self.openssl,
                    [
                        "ocsp", "-index", str(ca_dir / "index.txt"), "-CA", str(ca_cert),
                        "-rsigner", str(ca_cert), "-rkey", str(ca_key),
                        "-reqin", str(ocsp_good_req), "-respout", str(ocsp_good_der),
                        "-ndays", "7",
                    ],
                    work,
                )

                ocsp_rev_req = work / "ocsp_rev.req"
                ocsp_rev_der = work / "ocsp_rev.der"
                _run_openssl(
                    self.openssl,
                    ["ocsp", "-issuer", str(ca_cert), "-cert", str(rev_client_cert), "-no_nonce", "-reqout", str(ocsp_rev_req)],
                    work,
                )
                _run_openssl(
                    self.openssl,
                    [
                        "ocsp", "-index", str(ca_dir / "index.txt"), "-CA", str(ca_cert),
                        "-rsigner", str(ca_cert), "-rkey", str(ca_key),
                        "-reqin", str(ocsp_rev_req), "-respout", str(ocsp_rev_der),
                        "-ndays", "7",
                    ],
                    work,
                )
                ocsp_good_nocerts_der = work / "ocsp_good_nocerts.der"
                _run_openssl(
                    self.openssl,
                    [
                        "ocsp", "-index", str(ca_dir / "index.txt"), "-CA", str(ca_cert),
                        "-rsigner", str(ca_cert), "-rkey", str(ca_key),
                        "-reqin", str(ocsp_good_req), "-respout", str(ocsp_good_nocerts_der),
                        "-resp_no_certs", "-ndays", "7",
                    ],
                    work,
                )
                tampered_ocsp_der = work / "ocsp_good.tampered.der"
                _tamper_last_byte(ocsp_good_nocerts_der, tampered_ocsp_der)

                expected_spki = _sha256_hex_for_spki(self.openssl, server_cert, work)
                ca_der = work / "ca.cert.der"
                other_der = work / "other_ca.cert.der"
                _run_openssl(self.openssl, ["x509", "-in", str(ca_cert), "-outform", "DER", "-out", str(ca_der)], work)
                _run_openssl(self.openssl, ["x509", "-in", str(other_cert), "-outform", "DER", "-out", str(other_der)], work)

                src = f"""
    module main;

    import std::crypto::x509;
    import std::crypto::x509::revocation;
    import std::time::system::SystemTime;
    import std::collection::array_list::ArrayList;
    import std::string::String;

    fn eq32(a: u8[32], b: u8[32]): bool {{
        var i: usize = 0;
        while (i < 32) {{
            if (a[i] != b[i]) {{ return false; }}
            i += 1;
        }}
        return true;
    }}

    fn main(): i32 {{
        {_bytes_decl("ca_bytes", ca_der)}
        {_bytes_decl("other_bytes", other_der)}
        {_bytes_decl("srv_bytes", server_der)}
        {_bytes_decl("good_bytes", good_client_der)}
        {_bytes_decl("rev_bytes", rev_client_der)}
        {_bytes_decl("crl_der_bytes", crl_der)}
        {_bytes_decl("crl_pem_bytes", crl_pem)}
        {_bytes_decl("bad_crl_bytes", tampered_crl_der)}
        {_bytes_decl("ocsp_good_bytes", ocsp_good_der)}
        {_bytes_decl("ocsp_rev_bytes", ocsp_rev_der)}
        {_bytes_decl("ocsp_bad_bytes", tampered_ocsp_der)}
        let expected_spki: u8[32] = {_bytes_array_literal(expected_spki)};

        let ca = match x509::Certificate::from_der(&ca_bytes[..]) {{ ok(c) => move c, err(_) => {{ return 1; }} }};
        let other = match x509::Certificate::from_der(&other_bytes[..]) {{ ok(c) => move c, err(_) => {{ return 2; }} }};
        let srv = match x509::Certificate::from_der(&srv_bytes[..]) {{ ok(c) => move c, err(_) => {{ return 3; }} }};
        let good = match x509::Certificate::from_der(&good_bytes[..]) {{ ok(c) => move c, err(_) => {{ return 4; }} }};
        let rev = match x509::Certificate::from_der(&rev_bytes[..]) {{ ok(c) => move c, err(_) => {{ return 5; }} }};

        // 1. spki_sha256 matches OpenSSL and differs from fingerprint_sha256
        let spki = match srv.spki_sha256() {{ ok(h) => h, err(_) => {{ return 10; }} }};
        let fp = match srv.fingerprint_sha256() {{ ok(h) => h, err(_) => {{ return 11; }} }};
        if (!eq32(spki, expected_spki)) {{ return 12; }}
        if (eq32(spki, fp)) {{ return 13; }}

        // 2. VerifyPurpose checks
        var store = match x509::TrustStore::new() {{ ok(s) => move s, err(_) => {{ return 20; }} }};
        match store.add_cert(&ca) {{ ok() => {{}}, err(_) => {{ return 21; }} }}
        let empty_inter: x509::Certificate[0] = [];
        let opt_srv = x509::VerifyOptions::defaults().with_purpose(.tls_server);
        let opt_cli = x509::VerifyOptions::defaults().with_purpose(.tls_client);
        match x509::verify_chain(&srv, &empty_inter[..], &store, &opt_srv) {{ ok() => {{}}, err(_) => {{ return 22; }} }}
        match x509::verify_chain(&srv, &empty_inter[..], &store, &opt_cli) {{ ok() => {{ return 23; }}, err(_) => {{}} }}
        match x509::verify_chain(&good, &empty_inter[..], &store, &opt_cli) {{ ok() => {{}}, err(_) => {{ return 24; }} }}
        match x509::verify_chain(&good, &empty_inter[..], &store, &opt_srv) {{ ok() => {{ return 25; }}, err(_) => {{}} }}

        // 3. CRL parse, trailing bytes reject, round-trip, issuer check, check_cert
        let empty_u8: u8[0] = [];
        match revocation::Crl::from_der(&empty_u8[..]) {{ ok(_) => {{ return 30; }}, err(e) => {{ if (e != .invalid_der) {{ return 31; }} }} }}
        var trailing = ArrayList<u8>::new();
        var ti: usize = 0;
        while (ti < crl_der_bytes.len()) {{ trailing.push(crl_der_bytes[ti]); ti += 1; }}
        trailing.push(0);
        match revocation::Crl::from_der(trailing.as_slice()) {{ ok(_) => {{ return 32; }}, err(e) => {{ if (e != .invalid_der) {{ return 33; }} }} }}

        let crl = match revocation::Crl::from_der(&crl_der_bytes[..]) {{ ok(c) => move c, err(_) => {{ return 34; }} }};
        let crl_pem_str = String::from_utf8_lossy(&crl_pem_bytes[..]);
        let _crl2 = match revocation::Crl::from_pem(crl_pem_str.view()) {{ ok(c) => move c, err(_) => {{ return 35; }} }};
        let crl_rt = match crl.to_der() {{ ok(d) => move d, err(_) => {{ return 36; }} }};
        if (crl_rt.len() != crl_der_bytes.len()) {{ return 37; }}

        match crl.verify_issuer(&ca) {{ ok() => {{}}, err(_) => {{ return 38; }} }}
        match crl.verify_issuer(&other) {{ ok() => {{ return 39; }}, err(_) => {{}} }}

        let st_good = match crl.check_cert(&good, &ca, null) {{ ok(s) => s, err(_) => {{ return 40; }} }};
        if (st_good != .good) {{ return 41; }}
        let st_rev = match crl.check_cert(&rev, &ca, null) {{ ok(s) => s, err(_) => {{ return 42; }} }};
        if (st_rev != .revoked) {{ return 43; }}

        // Stale CRL check (far future & far past)
        let now_s = SystemTime::now().unix_secs();
        let future = SystemTime::from_unix_secs(now_s + 60 * 86400, 0);
        let past = SystemTime::from_unix_secs(now_s - 60 * 86400, 0);
        let st_future = match crl.check_cert(&good, &ca, future) {{ ok(s) => s, err(_) => {{ return 44; }} }};
        if (st_future != .stale) {{ return 45; }}
        let st_past = match crl.check_cert(&good, &ca, past) {{ ok(s) => s, err(_) => {{ return 46; }} }};
        if (st_past != .stale) {{ return 47; }}

        // Tampered CRL signature must fail bad_signature
        let bad_crl = match revocation::Crl::from_der(&bad_crl_bytes[..]) {{ ok(c) => move c, err(_) => {{ return 48; }} }};
        match bad_crl.check_cert(&good, &ca, null) {{
            ok(_) => {{ return 49; }},
            err(e) => {{ if (e != .bad_signature) {{ return 50; }} }},
        }}

        // 4. TrustStore.add_crl + VerifyOptions.with_crl_check
        match store.add_crl(&crl) {{ ok() => {{}}, err(_) => {{ return 51; }} }}
        let opt_crl = x509::VerifyOptions::defaults().with_crl_check(false);
        match x509::verify_chain(&good, &empty_inter[..], &store, &opt_crl) {{ ok() => {{}}, err(_) => {{ return 52; }} }}
        match x509::verify_chain(&rev, &empty_inter[..], &store, &opt_crl) {{
            ok() => {{ return 53; }},
            err(e) => {{ if (e != .revoked) {{ return 54; }} }},
        }}
        let opt_crl_stale = x509::VerifyOptions::defaults().with_crl_check(false).with_time(future);
        match x509::verify_chain(&good, &empty_inter[..], &store, &opt_crl_stale) {{
            ok() => {{ return 55; }},
            err(e) => {{ if (e != .revocation_stale) {{ return 56; }} }},
        }}

        // 5. OCSP parse, good, revoked, stale, tampered sig, wrong trust store
        match revocation::OcspResponse::from_der(&empty_u8[..]) {{ ok(_) => {{ return 60; }}, err(e) => {{ if (e != .invalid_der) {{ return 61; }} }} }}
        var ocsp_trailing = ArrayList<u8>::new();
        var oi: usize = 0;
        while (oi < ocsp_good_bytes.len()) {{ ocsp_trailing.push(ocsp_good_bytes[oi]); oi += 1; }}
        ocsp_trailing.push(0);
        match revocation::OcspResponse::from_der(ocsp_trailing.as_slice()) {{ ok(_) => {{ return 62; }}, err(e) => {{ if (e != .invalid_der) {{ return 63; }} }} }}

        let ocsp_good = match revocation::OcspResponse::from_der(&ocsp_good_bytes[..]) {{ ok(r) => move r, err(_) => {{ return 64; }} }};
        let ocsp_rev = match revocation::OcspResponse::from_der(&ocsp_rev_bytes[..]) {{ ok(r) => move r, err(_) => {{ return 65; }} }};
        let ocsp_bad = match revocation::OcspResponse::from_der(&ocsp_bad_bytes[..]) {{ ok(r) => move r, err(_) => {{ return 66; }} }};

        let os_good = match ocsp_good.verify_for_cert(&good, &ca, &store, null, 86400) {{ ok(s) => s, err(_) => {{ return 67; }} }};
        if (os_good != .good) {{ return 68; }}
        let os_rev = match ocsp_rev.verify_for_cert(&rev, &ca, &store, null, 86400) {{ ok(s) => s, err(_) => {{ return 69; }} }};
        if (os_rev != .revoked) {{ return 70; }}
        // Stale at future time
        let os_stale = match ocsp_good.verify_for_cert(&good, &ca, &store, future, 86400) {{ ok(s) => s, err(_) => {{ return 71; }} }};
        if (os_stale != .stale) {{ return 72; }}
        // Tampered OCSP signature -> bad_signature
        match ocsp_bad.verify_for_cert(&good, &ca, &store, null, 86400) {{
            ok(_) => {{ return 73; }},
            err(e) => {{ if (e != .bad_signature) {{ return 74; }} }},
        }}
        // Untrusted store -> bad_signature
        var other_store = match x509::TrustStore::new() {{ ok(s) => move s, err(_) => {{ return 75; }} }};
        match other_store.add_cert(&other) {{ ok() => {{}}, err(_) => {{ return 76; }} }}
        match ocsp_good.verify_for_cert(&good, &ca, &other_store, null, 86400) {{
            ok(_) => {{ return 77; }},
            err(e) => {{ if (e != .bad_signature) {{ return 78; }} }},
        }}

        return 0;
    }}
    """
                self._run_agni(src, work, "x509_revocation")

        def test_mtls_verified_peer_stapling_and_exporters(self) -> None:
            with tempfile.TemporaryDirectory(prefix="agni_m2_s05_tls_") as tmp:
                work = Path(tmp)
                srv_ca_dir = work / "srv_ca"
                cli_ca_dir = work / "cli_ca"
                wrong_ca_dir = work / "wrong_ca"
                pq_ca_dir = work / "pq_ca"
                for d in (srv_ca_dir, cli_ca_dir, wrong_ca_dir, pq_ca_dir):
                    _init_ca_dir(d)
                srv_conf = work / "srv.cnf"
                cli_conf = work / "cli.cnf"
                wrong_conf = work / "wrong.cnf"
                pq_conf = work / "pq.cnf"
                _write_ca_conf(srv_conf, srv_ca_dir)
                _write_ca_conf(cli_conf, cli_ca_dir)
                _write_ca_conf(wrong_conf, wrong_ca_dir)
                _write_ca_conf(pq_conf, pq_ca_dir)

                # Server CA + server cert
                srv_ca_key = srv_ca_dir / "ca.key.pem"
                srv_ca_cert = srv_ca_dir / "ca.cert.pem"
                _run_openssl(
                    self.openssl,
                    [
                        "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256",
                        "-nodes", "-keyout", str(srv_ca_key), "-out", str(srv_ca_cert),
                        "-days", "365", "-subj", "/CN=ServerRootCA",
                        "-config", str(srv_conf), "-extensions", "v3_ca",
                    ],
                    work,
                )
                srv_key, srv_cert, _ = _generate_ec_key_and_cert(
                    self.openssl, srv_conf, srv_ca_cert, srv_ca_key, work / "server", "localhost", "v3_server",
                )

                # OCSP staple for server cert
                srv_ocsp_req = work / "srv_ocsp.req"
                srv_ocsp_der = work / "srv_ocsp.der"
                _run_openssl(
                    self.openssl,
                    ["ocsp", "-issuer", str(srv_ca_cert), "-cert", str(srv_cert), "-no_nonce", "-reqout", str(srv_ocsp_req)],
                    work,
                )
                _run_openssl(
                    self.openssl,
                    [
                        "ocsp", "-index", str(srv_ca_dir / "index.txt"), "-CA", str(srv_ca_cert),
                        "-rsigner", str(srv_ca_cert), "-rkey", str(srv_ca_key),
                        "-reqin", str(srv_ocsp_req), "-respout", str(srv_ocsp_der),
                        "-ndays", "7",
                    ],
                    work,
                )

                # Client CA + good client cert + expired client cert + wrong-purpose cert
                cli_ca_key = cli_ca_dir / "ca.key.pem"
                cli_ca_cert = cli_ca_dir / "ca.cert.pem"
                _run_openssl(
                    self.openssl,
                    [
                        "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256",
                        "-nodes", "-keyout", str(cli_ca_key), "-out", str(cli_ca_cert),
                        "-days", "365", "-subj", "/CN=ClientRootCA",
                        "-config", str(cli_conf), "-extensions", "v3_ca",
                    ],
                    work,
                )
                cli_key, cli_cert, _ = _generate_ec_key_and_cert(
                    self.openssl, cli_conf, cli_ca_cert, cli_ca_key, work / "client_good", "alice.client", "v3_client",
                )
                exp_key, exp_cert, _ = _generate_ec_key_and_cert(
                    self.openssl, cli_conf, cli_ca_cert, cli_ca_key, work / "client_exp", "expired.client", "v3_client",
                    startdate="20200101000000Z", enddate="20200102000000Z",
                )
                wp_key, wp_cert, _ = _generate_ec_key_and_cert(
                    self.openssl, cli_conf, cli_ca_cert, cli_ca_key, work / "client_wrong_purpose", "wrong.purpose", "v3_server",
                )

                # Wrong CA + untrusted client cert
                wrong_ca_key = wrong_ca_dir / "ca.key.pem"
                wrong_ca_cert = wrong_ca_dir / "ca.cert.pem"
                _run_openssl(
                    self.openssl,
                    [
                        "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256",
                        "-nodes", "-keyout", str(wrong_ca_key), "-out", str(wrong_ca_cert),
                        "-days", "365", "-subj", "/CN=WrongCA",
                        "-config", str(wrong_conf), "-extensions", "v3_ca",
                    ],
                    work,
                )
                untr_key, untr_cert, _ = _generate_ec_key_and_cert(
                    self.openssl, wrong_conf, wrong_ca_cert, wrong_ca_key, work / "client_untrusted", "mallory.client", "v3_client",
                )

                # ML-DSA-65 CA + client cert for require_ml_dsa mTLS test
                has_mldsa = _openssl_is_35_or_newer(self.openssl)
                pq_decls = ""
                pq_block = ""
                if has_mldsa:
                    pq_ca_key = pq_ca_dir / "ca.key.pem"
                    pq_ca_cert = pq_ca_dir / "ca.cert.pem"
                    _run_openssl(
                        self.openssl,
                        [
                            "req", "-x509", "-newkey", "ML-DSA-65",
                            "-nodes", "-keyout", str(pq_ca_key), "-out", str(pq_ca_cert),
                            "-days", "365", "-subj", "/CN=PqClientCA",
                            "-config", str(pq_conf), "-extensions", "v3_ca",
                        ],
                        work,
                    )
                    pq_cli_key, pq_cli_cert = _generate_mldsa_key_and_cert(
                        self.openssl, pq_conf, pq_ca_cert, pq_ca_key, work / "client_mldsa", "pq.client", "v3_client",
                    )
                    pq_decls = "\n    ".join([
                        _bytes_decl("pq_ca_pem", pq_ca_cert),
                        _bytes_decl("pq_cli_cert_pem", pq_cli_cert),
                        _bytes_decl("pq_cli_key_pem", pq_cli_key),
                    ])
                    pq_block = """
    // 4. mTLS with PeerSignaturePolicy::require_ml_dsa
    let sid_pq = match tls::Identity::from_pem(&srv_cert_pem[..], &srv_key_pem[..]) { ok(i) => move i, err(_) => { return 111; } };
    let auth_pq = match tls::ClientAuth::required(&pq_ca_pem[..]) { ok(a) => move a, err(_) => { return 112; } };
    let sctx_pq = match tls::ServerContext::new(
        tls::ServerConfig::new(move sid_pq)
            .with_client_auth(move auth_pq)
            .with_peer_signature(.require_ml_dsa)
    ) { ok(c) => move c, err(_) => { return 113; } };
    let cid_pq = match tls::Identity::from_pem(&pq_cli_cert_pem[..], &pq_cli_key_pem[..]) { ok(i) => move i, err(_) => { return 114; } };
    let cctx_pq = match tls::ClientContext::new(tls::ClientConfig::new(tls::Trust::from_ca_pem(&srv_ca_pem[..])).with_identity(move cid_pq)) { ok(c) => move c, err(_) => { return 115; } };
    var c_pq = match cctx_pq.new_session("localhost") { ok(s) => move s, err(_) => { return 116; } };
    var s_pq = match sctx_pq.new_session() { ok(s) => move s, err(_) => { return 117; } };
    if (pump_handshake(&mut c_pq, &mut s_pq) != 0) { return 118; }
    if let vp_pq = s_pq.verified_peer() {
        if let sig = vp_pq.peer_sig_scheme {
            if (sig != 0x0905) { return 119; }
        } else {
            return 120;
        }
    } else {
        return 121;
    }

    // ECDSA client rejected by require_ml_dsa server even if CA were trusted
    let mut_ca_bundle = ArrayList<u8>::new();
    var both_ca = move mut_ca_bundle;
    var bi: usize = 0;
    while (bi < pq_ca_pem.len()) { both_ca.push(pq_ca_pem[bi]); bi += 1; }
    both_ca.push(10);
    var bj: usize = 0;
    while (bj < cli_ca_pem.len()) { both_ca.push(cli_ca_pem[bj]); bj += 1; }
    let sid_pq2 = match tls::Identity::from_pem(&srv_cert_pem[..], &srv_key_pem[..]) { ok(i) => move i, err(_) => { return 122; } };
    let auth_pq2 = match tls::ClientAuth::required(both_ca.as_slice()) { ok(a) => move a, err(_) => { return 123; } };
    let sctx_pq2 = match tls::ServerContext::new(
        tls::ServerConfig::new(move sid_pq2)
            .with_client_auth(move auth_pq2)
            .with_peer_signature(.require_ml_dsa)
    ) { ok(c) => move c, err(_) => { return 124; } };
    var c_ec_rej = match cctx_good.new_session("localhost") { ok(s) => move s, err(_) => { return 125; } };
    var s_ec_rej = match sctx_pq2.new_session() { ok(s) => move s, err(_) => { return 126; } };
    if (pump_handshake(&mut c_ec_rej, &mut s_ec_rej) == 0) { return 127; }
"""

                cli_spki = _sha256_hex_for_spki(self.openssl, cli_cert, work)
                srv_ca_der = work / "srv_ca.der"
                srv_cert_der = work / "srv_cert.der"
                _run_openssl(self.openssl, ["x509", "-in", str(srv_ca_cert), "-outform", "DER", "-out", str(srv_ca_der)], work)
                _run_openssl(self.openssl, ["x509", "-in", str(srv_cert), "-outform", "DER", "-out", str(srv_cert_der)], work)

                src = f"""
    module main;

    import std::net::tls;
    import std::crypto::x509;
    import std::crypto::x509::revocation;
    import std::collection::array_list::ArrayList;

    fn eq32(a: u8[32], b: u8[32]): bool {{
        var i: usize = 0;
        while (i < 32) {{
            if (a[i] != b[i]) {{ return false; }}
            i += 1;
        }}
        return true;
    }}

    fn eq_slice(a: Slice<u8>, b: Slice<u8>): bool {{
        if (a.len() != b.len()) {{ return false; }}
        var i: usize = 0;
        while (i < a.len()) {{
            if (a[i] != b[i]) {{ return false; }}
            i += 1;
        }}
        return true;
    }}

    fn pump_handshake(cli: &mut tls::TlsSession, srv: &mut tls::TlsSession): i32 {{
        var scratch: u8[16384] = [0; 16384];
        var iters: usize = 0;
        while (iters < 32) {{
            var c_done = cli.is_handshake_done();
            var s_done = srv.is_handshake_done();
            if (!c_done) {{
                match cli.handshake() {{
                    ok(d) => {{ c_done = d; }},
                    err(_) => {{ return -1; }},
                }}
            }}
            while (cli.pending_output() > 0) {{
                let n = cli.take_output(&mut scratch[..]);
                if (n > 0) {{
                    match srv.feed(&scratch[0..n]) {{ ok(_) => {{}}, err(_) => {{ return -2; }} }}
                }}
            }}
            if (!s_done) {{
                match srv.handshake() {{
                    ok(d) => {{ s_done = d; }},
                    err(_) => {{ return -3; }},
                }}
            }}
            while (srv.pending_output() > 0) {{
                let n = srv.take_output(&mut scratch[..]);
                if (n > 0) {{
                    match cli.feed(&scratch[0..n]) {{ ok(_) => {{}}, err(_) => {{ return -4; }} }}
                }}
            }}
            if (cli.is_handshake_done() && srv.is_handshake_done()) {{
                return 0;
            }}
            iters += 1;
        }}
        return -5;
    }}

    fn main(): i32 {{
        {_bytes_decl("srv_ca_pem", srv_ca_cert)}
        {_bytes_decl("srv_ca_der", srv_ca_der)}
        {_bytes_decl("srv_cert_pem", srv_cert)}
        {_bytes_decl("srv_cert_der", srv_cert_der)}
        {_bytes_decl("srv_key_pem", srv_key)}
        {_bytes_decl("srv_ocsp_der", srv_ocsp_der)}

        {_bytes_decl("cli_ca_pem", cli_ca_cert)}
        {_bytes_decl("cli_cert_pem", cli_cert)}
        {_bytes_decl("cli_key_pem", cli_key)}
        {_bytes_decl("exp_cert_pem", exp_cert)}
        {_bytes_decl("exp_key_pem", exp_key)}
        {_bytes_decl("wp_cert_pem", wp_cert)}
        {_bytes_decl("wp_key_pem", wp_key)}
        {_bytes_decl("untr_cert_pem", untr_cert)}
        {_bytes_decl("untr_key_pem", untr_key)}

        {pq_decls}
        let expected_cli_spki: u8[32] = {_bytes_array_literal(cli_spki)};

        let empty_u8: u8[0] = [];
        // Reject empty CA PEM for optional/required
        match tls::ClientAuth::optional(&empty_u8[..]) {{ ok(_) => {{ return 1; }}, err(e) => {{ if (e.kind != .invalid_input) {{ return 2; }} }} }}
        match tls::ClientAuth::required(&empty_u8[..]) {{ ok(_) => {{ return 3; }}, err(e) => {{ if (e.kind != .invalid_input) {{ return 4; }} }} }}

        // require_ml_dsa without mandatory client auth must STILL fail closed
        let sid0 = match tls::Identity::from_pem(&srv_cert_pem[..], &srv_key_pem[..]) {{ ok(i) => move i, err(_) => {{ return 5; }} }};
        match tls::ServerContext::new(tls::ServerConfig::new(move sid0).with_peer_signature(.require_ml_dsa)) {{
            ok(_) => {{ return 6; }},
            err(e) => {{ if (e.kind != .invalid_input) {{ return 7; }} }},
        }}
        let sid0b = match tls::Identity::from_pem(&srv_cert_pem[..], &srv_key_pem[..]) {{ ok(i) => move i, err(_) => {{ return 8; }} }};
        let opt_auth_b = match tls::ClientAuth::optional(&cli_ca_pem[..]) {{ ok(a) => move a, err(_) => {{ return 9; }} }};
        match tls::ServerContext::new(tls::ServerConfig::new(move sid0b).with_client_auth(move opt_auth_b).with_peer_signature(.require_ml_dsa)) {{
            ok(_) => {{ return 10; }},
            err(e) => {{ if (e.kind != .invalid_input) {{ return 11; }} }},
        }}

        // 1. ClientAuth::disabled -> anonymous client OK, verified_peer null on server
        let sid_dis = match tls::Identity::from_pem(&srv_cert_pem[..], &srv_key_pem[..]) {{ ok(i) => move i, err(_) => {{ return 12; }} }};
        let sctx_dis = match tls::ServerContext::new(tls::ServerConfig::new(move sid_dis).with_ocsp_staple(&srv_ocsp_der[..])) {{ ok(c) => move c, err(_) => {{ return 13; }} }};
        let cctx_anon = match tls::ClientContext::new(tls::ClientConfig::new(tls::Trust::from_ca_pem(&srv_ca_pem[..])).with_ocsp_stapling(true)) {{ ok(c) => move c, err(_) => {{ return 14; }} }};
        var c1 = match cctx_anon.new_session("localhost") {{ ok(s) => move s, err(_) => {{ return 15; }} }};
        var s1 = match sctx_dis.new_session() {{ ok(s) => move s, err(_) => {{ return 16; }} }};
        if (pump_handshake(&mut c1, &mut s1) != 0) {{ return 17; }}
        if (s1.verified_peer() != null) {{ return 18; }}
        if (c1.verified_peer() == null) {{ return 19; }}

        // OCSP staple received on client and verifies as .good
        if let staple = c1.ocsp_response_der() {{
            if (!eq_slice(staple.as_slice(), &srv_ocsp_der[..])) {{ return 20; }}
            let ocsp_resp = match revocation::OcspResponse::from_der(staple.as_slice()) {{ ok(r) => move r, err(_) => {{ return 21; }} }};
            let srv_leaf = match x509::Certificate::from_der(&srv_cert_der[..]) {{ ok(c) => move c, err(_) => {{ return 22; }} }};
            let srv_issuer = match x509::Certificate::from_der(&srv_ca_der[..]) {{ ok(c) => move c, err(_) => {{ return 23; }} }};
            var tstore = match x509::TrustStore::new() {{ ok(st) => move st, err(_) => {{ return 24; }} }};
            match tstore.add_cert(&srv_issuer) {{ ok() => {{}}, err(_) => {{ return 25; }} }}
            let rst = match ocsp_resp.verify_for_cert(&srv_leaf, &srv_issuer, &tstore, null, 86400) {{ ok(r) => r, err(_) => {{ return 26; }} }};
            if (rst != .good) {{ return 27; }}
        }} else {{
            return 28;
        }}

        // TLS 1.3 RFC 9266 tls-exporter & export_keying_material
        let cb_c = match c1.tls_exporter_channel_binding() {{ ok(b) => move b, err(_) => {{ return 30; }} }};
        let cb_s = match s1.tls_exporter_channel_binding() {{ ok(b) => move b, err(_) => {{ return 31; }} }};
        if (cb_c.bytes.len() != 32 || !eq_slice(cb_c.bytes.expose(), cb_s.bytes.expose())) {{ return 32; }}
        // Reserved label rejected
        match c1.export_keying_material("EXPORTER-Channel-Binding", &empty_u8[..], 32) {{
            ok(_) => {{ return 33; }},
            err(e) => {{ if (e.kind != .invalid_input) {{ return 34; }} }},
        }}
        // Bounded length checks
        match c1.export_keying_material("EXPORTER-test", &empty_u8[..], 0) {{ ok(_) => {{ return 35; }}, err(e) => {{ if (e.kind != .invalid_input) {{ return 36; }} }} }}
        match c1.export_keying_material("EXPORTER-test", &empty_u8[..], 4097) {{ ok(_) => {{ return 37; }}, err(e) => {{ if (e.kind != .invalid_input) {{ return 38; }} }} }}
        let ctx_a: u8[3] = [1, 2, 3];
        let ctx_b: u8[3] = [1, 2, 4];
        let ek_c = match c1.export_keying_material("EXPORTER-test", &ctx_a[..], 48) {{ ok(b) => move b, err(_) => {{ return 39; }} }};
        let ek_s = match s1.export_keying_material("EXPORTER-test", &ctx_a[..], 48) {{ ok(b) => move b, err(_) => {{ return 40; }} }};
        let ek_b = match c1.export_keying_material("EXPORTER-test", &ctx_b[..], 48) {{ ok(b) => move b, err(_) => {{ return 41; }} }};
        if (!eq_slice(ek_c.expose(), ek_s.expose())) {{ return 42; }}
        if (eq_slice(ek_c.expose(), ek_b.expose())) {{ return 43; }}

        // TLS 1.2 rejects exporter & channel binding with .unsupported
        let sid_12 = match tls::Identity::from_pem(&srv_cert_pem[..], &srv_key_pem[..]) {{ ok(i) => move i, err(_) => {{ return 44; }} }};
        let sctx_12 = match tls::ServerContext::new(tls::ServerConfig::new(move sid_12).with_max_version(.tls1_2)) {{ ok(c) => move c, err(_) => {{ return 45; }} }};
        let cctx_12 = match tls::ClientContext::new(tls::ClientConfig::new(tls::Trust::from_ca_pem(&srv_ca_pem[..])).with_max_version(.tls1_2)) {{ ok(c) => move c, err(_) => {{ return 46; }} }};
        var c12 = match cctx_12.new_session("localhost") {{ ok(s) => move s, err(_) => {{ return 47; }} }};
        var s12 = match sctx_12.new_session() {{ ok(s) => move s, err(_) => {{ return 48; }} }};
        if (pump_handshake(&mut c12, &mut s12) != 0) {{ return 49; }}
        match c12.tls_exporter_channel_binding() {{ ok(_) => {{ return 50; }}, err(e) => {{ if (e.kind != .unsupported) {{ return 51; }} }} }}
        match c12.export_keying_material("EXPORTER-test", &ctx_a[..], 32) {{ ok(_) => {{ return 52; }}, err(e) => {{ if (e.kind != .unsupported) {{ return 53; }} }} }}

        // 2. ClientAuth::optional
        let sid_opt = match tls::Identity::from_pem(&srv_cert_pem[..], &srv_key_pem[..]) {{ ok(i) => move i, err(_) => {{ return 60; }} }};
        let auth_opt = match tls::ClientAuth::optional(&cli_ca_pem[..]) {{ ok(a) => move a, err(_) => {{ return 61; }} }};
        let sctx_opt = match tls::ServerContext::new(tls::ServerConfig::new(move sid_opt).with_client_auth(move auth_opt)) {{ ok(c) => move c, err(_) => {{ return 62; }} }};
        // anonymous optional -> OK, verified_peer null
        var c_opt_anon = match cctx_anon.new_session("localhost") {{ ok(s) => move s, err(_) => {{ return 63; }} }};
        var s_opt_anon = match sctx_opt.new_session() {{ ok(s) => move s, err(_) => {{ return 64; }} }};
        if (pump_handshake(&mut c_opt_anon, &mut s_opt_anon) != 0) {{ return 65; }}
        if (s_opt_anon.verified_peer() != null) {{ return 66; }}

        // valid client cert -> OK, verified_peer populated
        let cid_good = match tls::Identity::from_pem(&cli_cert_pem[..], &cli_key_pem[..]) {{ ok(i) => move i, err(_) => {{ return 67; }} }};
        let cctx_good = match tls::ClientContext::new(tls::ClientConfig::new(tls::Trust::from_ca_pem(&srv_ca_pem[..])).with_identity(move cid_good)) {{ ok(c) => move c, err(_) => {{ return 68; }} }};
        var c_opt_good = match cctx_good.new_session("localhost") {{ ok(s) => move s, err(_) => {{ return 69; }} }};
        var s_opt_good = match sctx_opt.new_session() {{ ok(s) => move s, err(_) => {{ return 70; }} }};
        if (pump_handshake(&mut c_opt_good, &mut s_opt_good) != 0) {{ return 71; }}
        if let vp = s_opt_good.verified_peer() {{
            if (!eq32(vp.spki_sha256, expected_cli_spki)) {{ return 72; }}
            if (eq32(vp.spki_sha256, vp.cert_sha256)) {{ return 73; }}
            if let cn = move vp.subject_cn {{
                if (cn.view() != "alice.client") {{ return 74; }}
            }} else {{
                return 75;
            }}
            if (vp.san_dns_names.len() == 0 || vp.san_dns_names[0].view() != "client.local") {{ return 76; }}
        }} else {{
            return 77;
        }}
        if (s_opt_good.peer_cert_chain_der().len() < 1) {{ return 78; }}

        // 3. ClientAuth::required matrix
        let sid_req = match tls::Identity::from_pem(&srv_cert_pem[..], &srv_key_pem[..]) {{ ok(i) => move i, err(_) => {{ return 80; }} }};
        let auth_req = match tls::ClientAuth::required(&cli_ca_pem[..]) {{ ok(a) => move a, err(_) => {{ return 81; }} }};
        let sctx_req = match tls::ServerContext::new(tls::ServerConfig::new(move sid_req).with_client_auth(move auth_req)) {{ ok(c) => move c, err(_) => {{ return 82; }} }};

        // Absent client cert -> FAIL
        var c_req_anon = match cctx_anon.new_session("localhost") {{ ok(s) => move s, err(_) => {{ return 83; }} }};
        var s_req_anon = match sctx_req.new_session() {{ ok(s) => move s, err(_) => {{ return 84; }} }};
        if (pump_handshake(&mut c_req_anon, &mut s_req_anon) == 0) {{ return 85; }}
        if (s_req_anon.verified_peer() != null) {{ return 86; }}

        // Valid client cert -> PASS
        var c_req_good = match cctx_good.new_session("localhost") {{ ok(s) => move s, err(_) => {{ return 87; }} }};
        var s_req_good = match sctx_req.new_session() {{ ok(s) => move s, err(_) => {{ return 88; }} }};
        if (pump_handshake(&mut c_req_good, &mut s_req_good) != 0) {{ return 89; }}
        if (s_req_good.verified_peer() == null) {{ return 90; }}

        // Untrusted CA client cert -> FAIL
        let cid_untr = match tls::Identity::from_pem(&untr_cert_pem[..], &untr_key_pem[..]) {{ ok(i) => move i, err(_) => {{ return 91; }} }};
        let cctx_untr = match tls::ClientContext::new(tls::ClientConfig::new(tls::Trust::from_ca_pem(&srv_ca_pem[..])).with_identity(move cid_untr)) {{ ok(c) => move c, err(_) => {{ return 92; }} }};
        var c_req_untr = match cctx_untr.new_session("localhost") {{ ok(s) => move s, err(_) => {{ return 93; }} }};
        var s_req_untr = match sctx_req.new_session() {{ ok(s) => move s, err(_) => {{ return 94; }} }};
        if (pump_handshake(&mut c_req_untr, &mut s_req_untr) == 0) {{ return 95; }}

        // Expired client cert -> FAIL
        let cid_exp = match tls::Identity::from_pem(&exp_cert_pem[..], &exp_key_pem[..]) {{ ok(i) => move i, err(_) => {{ return 96; }} }};
        let cctx_exp = match tls::ClientContext::new(tls::ClientConfig::new(tls::Trust::from_ca_pem(&srv_ca_pem[..])).with_identity(move cid_exp)) {{ ok(c) => move c, err(_) => {{ return 97; }} }};
        var c_req_exp = match cctx_exp.new_session("localhost") {{ ok(s) => move s, err(_) => {{ return 98; }} }};
        var s_req_exp = match sctx_req.new_session() {{ ok(s) => move s, err(_) => {{ return 99; }} }};
        if (pump_handshake(&mut c_req_exp, &mut s_req_exp) == 0) {{ return 100; }}

        // Wrong-purpose cert (serverAuth EKU) -> FAIL
        let cid_wp = match tls::Identity::from_pem(&wp_cert_pem[..], &wp_key_pem[..]) {{ ok(i) => move i, err(_) => {{ return 101; }} }};
        let cctx_wp = match tls::ClientContext::new(tls::ClientConfig::new(tls::Trust::from_ca_pem(&srv_ca_pem[..])).with_identity(move cid_wp)) {{ ok(c) => move c, err(_) => {{ return 102; }} }};
        var c_req_wp = match cctx_wp.new_session("localhost") {{ ok(s) => move s, err(_) => {{ return 103; }} }};
        var s_req_wp = match sctx_req.new_session() {{ ok(s) => move s, err(_) => {{ return 104; }} }};
        if (pump_handshake(&mut c_req_wp, &mut s_req_wp) == 0) {{ return 105; }}

        // Server's own identity cert NOT trusted as client cert -> FAIL
        let cid_self = match tls::Identity::from_pem(&srv_cert_pem[..], &srv_key_pem[..]) {{ ok(i) => move i, err(_) => {{ return 106; }} }};
        let cctx_self = match tls::ClientContext::new(tls::ClientConfig::new(tls::Trust::from_ca_pem(&srv_ca_pem[..])).with_identity(move cid_self)) {{ ok(c) => move c, err(_) => {{ return 107; }} }};
        var c_req_self = match cctx_self.new_session("localhost") {{ ok(s) => move s, err(_) => {{ return 108; }} }};
        var s_req_self = match sctx_req.new_session() {{ ok(s) => move s, err(_) => {{ return 109; }} }};
        if (pump_handshake(&mut c_req_self, &mut s_req_self) == 0) {{ return 110; }}

    {pq_block}
        return 0;
    }}
    """
                self._run_agni(src, work, "tls_mtls")

        def test_async_and_sync_tls_stream_mtls_and_exporters(self) -> None:
            with tempfile.TemporaryDirectory(prefix="agni_m2_s05_stream_") as tmp:
                work = Path(tmp)
                srv_ca_dir = work / "srv_ca"
                cli_ca_dir = work / "cli_ca"
                _init_ca_dir(srv_ca_dir)
                _init_ca_dir(cli_ca_dir)
                srv_conf = work / "srv.cnf"
                cli_conf = work / "cli.cnf"
                _write_ca_conf(srv_conf, srv_ca_dir)
                _write_ca_conf(cli_conf, cli_ca_dir)

                srv_ca_key = srv_ca_dir / "ca.key.pem"
                srv_ca_cert = srv_ca_dir / "ca.cert.pem"
                _run_openssl(
                    self.openssl,
                    [
                        "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256",
                        "-nodes", "-keyout", str(srv_ca_key), "-out", str(srv_ca_cert),
                        "-days", "365", "-subj", "/CN=ServerCA",
                        "-config", str(srv_conf), "-extensions", "v3_ca",
                    ],
                    work,
                )
                srv_key, srv_cert, _ = _generate_ec_key_and_cert(
                    self.openssl, srv_conf, srv_ca_cert, srv_ca_key, work / "server", "localhost", "v3_server",
                )
                srv_ocsp_req = work / "srv_ocsp.req"
                srv_ocsp_der = work / "srv_ocsp.der"
                _run_openssl(
                    self.openssl,
                    ["ocsp", "-issuer", str(srv_ca_cert), "-cert", str(srv_cert), "-no_nonce", "-reqout", str(srv_ocsp_req)],
                    work,
                )
                _run_openssl(
                    self.openssl,
                    [
                        "ocsp", "-index", str(srv_ca_dir / "index.txt"), "-CA", str(srv_ca_cert),
                        "-rsigner", str(srv_ca_cert), "-rkey", str(srv_ca_key),
                        "-reqin", str(srv_ocsp_req), "-respout", str(srv_ocsp_der),
                        "-ndays", "7",
                    ],
                    work,
                )

                cli_ca_key = cli_ca_dir / "ca.key.pem"
                cli_ca_cert = cli_ca_dir / "ca.cert.pem"
                _run_openssl(
                    self.openssl,
                    [
                        "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256",
                        "-nodes", "-keyout", str(cli_ca_key), "-out", str(cli_ca_cert),
                        "-days", "365", "-subj", "/CN=ClientCA",
                        "-config", str(cli_conf), "-extensions", "v3_ca",
                    ],
                    work,
                )
                cli_key, cli_cert, _ = _generate_ec_key_and_cert(
                    self.openssl, cli_conf, cli_ca_cert, cli_ca_key, work / "client", "async.client", "v3_client",
                )

                src = f"""
    module main;

    import std::context::Context;
    import std::io;
    import std::net::tls;
    import std::net::async_tls;
    import std::net::async_tcp;
    import std::net::tcp;
    import std::net::addr;
    import std::thread;
    import std::task;
    import std::task::local::LocalExecutor;
    import std::task::local::Task;
    import std::task::reactor::OsReactor;
    import std::time::duration::Duration;
    import std::collection::array_list::ArrayList;

    fn eq_slice(a: Slice<u8>, b: Slice<u8>): bool {{
        if (a.len() != b.len()) {{ return false; }}
        var i: usize = 0;
        while (i < a.len()) {{
            if (a[i] != b[i]) {{ return false; }}
            i += 1;
        }}
        return true;
    }}

    @task::local
    async fn run_async_server(
        var listener: async_tcp::AsyncTcpListener,
        sc: tls::ServerContext
    ): i32 {{
        let tcp_res = await listener.accept();
        var tcp_opt: async_tcp::AsyncTcpStream? = null;
        match move tcp_res {{
            ok(s) => {{ tcp_opt = move s; }},
            err(e) => {{
                discard io::println($"SRV_ACCEPT_ERR {{e.description()}}");
                return 40;
            }},
        }}
        let raw = if let s = move tcp_opt {{ move s }} else {{ return 40; }};
        let sess = match sc.new_session() {{ ok(s) => move s, err(_) => {{ return 11; }} }};
        let st = async_tls::AsyncTlsStream<async_tcp::AsyncTcpStream>::unstarted(move raw, move sess);
        var tls_s = match await async_tls::TlsConnectOp<async_tcp::AsyncTcpStream>::new(move st) {{
            ok(s) => move s,
            err(_) => {{ return 11; }},
        }};
        if (tls_s.verified_peer() == null) {{ return 12; }}
        if (tls_s.peer_cert_chain_der().len() < 1) {{ return 13; }}
        let cb = match tls_s.tls_exporter_channel_binding() {{ ok(b) => move b, err(_) => {{ return 14; }} }};
        var buf: u8[32] = [0; 32];
        let n = match await tls_s.read(&mut buf[..]) {{ ok(k) => k, err(_) => {{ return 15; }} }};
        if (n != 32 || !eq_slice(&buf[..], cb.bytes.expose())) {{ return 16; }}
        let ek = match tls_s.export_keying_material("EXPORTER-async", null, 16) {{ ok(b) => move b, err(_) => {{ return 17; }} }};
        match await tls_s.write_all(ek.expose()) {{ ok() => {{}}, err(_) => {{ return 18; }} }}
        discard await tls_s.shutdown();
        return 0;
    }}

    @task::local
    async fn run_async_client(
        target: addr::SocketAddr,
        cctx: tls::ClientContext
    ): i32 {{
        let ctx = Context::timeout(Duration::from_secs(5));
        let ctcp_res = await async_tcp::AsyncTcpStream::connect(&ctx, target);
        var ctcp_opt: async_tcp::AsyncTcpStream? = null;
        match move ctcp_res {{
            ok(s) => {{ ctcp_opt = move s; }},
            err(e) => {{
                discard io::println($"CLI_CONN_ERR {{e.description()}}");
                return 20;
            }},
        }}
        let raw_c = if let s = move ctcp_opt {{ move s }} else {{ return 20; }};
        let csess = match cctx.new_session("localhost") {{ ok(s) => move s, err(_) => {{ return 21; }} }};
        let cst = async_tls::AsyncTlsStream<async_tcp::AsyncTcpStream>::unstarted(move raw_c, move csess);
        var tls_c = match await async_tls::TlsConnectOp<async_tcp::AsyncTcpStream>::new(move cst) {{
            ok(s) => move s,
            err(_) => {{ return 21; }},
        }};
        if (tls_c.verified_peer() == null) {{ return 22; }}
        if (tls_c.ocsp_response_der() == null) {{ return 23; }}
        let cb = match tls_c.tls_exporter_channel_binding() {{ ok(b) => move b, err(_) => {{ return 24; }} }};
        match await tls_c.write_all(cb.bytes.expose()) {{ ok() => {{}}, err(_) => {{ return 25; }} }}
        let ek_c = match tls_c.export_keying_material("EXPORTER-async", null, 16) {{ ok(b) => move b, err(_) => {{ return 26; }} }};
        var rbuf: u8[16] = [0; 16];
        let rn = match await tls_c.read(&mut rbuf[..]) {{ ok(k) => k, err(_) => {{ return 27; }} }};
        if (rn != 16 || !eq_slice(&rbuf[..], ek_c.expose())) {{ return 28; }}
        discard await tls_c.shutdown();
        return 0;
    }}

    @task::local
    async fn run_async_pair(
        sctx: tls::ServerContext,
        cctx: tls::ClientContext
    ): i32 {{
        let loopback = addr::SocketAddr::v4(127, 0, 0, 1, 0);
        let listener = match async_tcp::AsyncTcpListener::bind(loopback) {{ ok(l) => move l, err(_) => {{ return 1; }} }};
        let port = match listener.local_addr() {{ ok(a) => a.port, err(_) => {{ return 2; }} }};
        let target = addr::SocketAddr::v4(127, 0, 0, 1, port);
        let srv_task = await task::spawn_local(run_async_server(move listener, move sctx));
        let cli_task = await task::spawn_local(run_async_client(target, move cctx));
        let sres = await srv_task;
        let cres = await cli_task;
        if (sres != 0) {{ return sres; }}
        return cres;
    }}

    fn main(): i32 {{
        {_bytes_decl("srv_ca_pem", srv_ca_cert)}
        {_bytes_decl("srv_cert_pem", srv_cert)}
        {_bytes_decl("srv_key_pem", srv_key)}
        {_bytes_decl("srv_ocsp_der", srv_ocsp_der)}
        {_bytes_decl("cli_ca_pem", cli_ca_cert)}
        {_bytes_decl("cli_cert_pem", cli_cert)}
        {_bytes_decl("cli_key_pem", cli_key)}

        let sid = match tls::Identity::from_pem(&srv_cert_pem[..], &srv_key_pem[..]) {{ ok(i) => move i, err(_) => {{ return 1; }} }};
        let auth = match tls::ClientAuth::required(&cli_ca_pem[..]) {{ ok(a) => move a, err(_) => {{ return 2; }} }};
        let sctx = match tls::ServerContext::new(
            tls::ServerConfig::new(move sid)
                .with_client_auth(move auth)
                .with_ocsp_staple(&srv_ocsp_der[..])
        ) {{ ok(c) => move c, err(_) => {{ return 3; }} }};
        let cid = match tls::Identity::from_pem(&cli_cert_pem[..], &cli_key_pem[..]) {{ ok(i) => move i, err(_) => {{ return 4; }} }};
        let cctx = match tls::ClientContext::new(
            tls::ClientConfig::new(tls::Trust::from_ca_pem(&srv_ca_pem[..]))
                .with_identity(move cid)
                .with_ocsp_stapling(true)
        ) {{ ok(c) => move c, err(_) => {{ return 5; }} }};

        // Check sync TlsStream methods over loopback TCP
        let sid_sync = match tls::Identity::from_pem(&srv_cert_pem[..], &srv_key_pem[..]) {{ ok(i) => move i, err(_) => {{ return 50; }} }};
        let auth_sync = match tls::ClientAuth::required(&cli_ca_pem[..]) {{ ok(a) => move a, err(_) => {{ return 51; }} }};
        let sctx_sync = match tls::ServerContext::new(
            tls::ServerConfig::new(move sid_sync)
                .with_client_auth(move auth_sync)
                .with_ocsp_staple(&srv_ocsp_der[..])
        ) {{ ok(c) => move c, err(_) => {{ return 52; }} }};
        let lb = addr::SocketAddr::v4(127, 0, 0, 1, 0);
        let lst = match tcp::TcpListener::bind(lb) {{ ok(l) => move l, err(_) => {{ return 6; }} }};
        let port = match lst.local_addr() {{ ok(a) => a.port, err(_) => {{ return 7; }} }};
        let tgt = addr::SocketAddr::v4(127, 0, 0, 1, port);
        let th = thread::start(fn [move lst, move sctx_sync](): i32 {{
            let raw = match lst.accept() {{ ok(p) => move p.0, err(_) => {{ return 30; }} }};
            var ts = match sctx_sync.accept(move raw) {{ ok(s) => move s, err(_) => {{ return 31; }} }};
            if (ts.verified_peer() == null) {{ return 32; }}
            if (ts.peer_cert_chain_der().len() < 1) {{ return 33; }}
            let cb = match ts.tls_exporter_channel_binding() {{ ok(b) => move b, err(_) => {{ return 34; }} }};
            var b: u8[32] = [0; 32];
            let n = match ts.read(&mut b[..]) {{ ok(k) => k, err(_) => {{ return 35; }} }};
            if (n != 32 || !eq_slice(&b[..], cb.bytes.expose())) {{ return 36; }}
            discard ts.shutdown();
            return 0;
        }});
        let raw_c = match tcp::TcpStream::connect(&Context::none(), tgt) {{ ok(s) => move s, err(_) => {{ return 8; }} }};
        var tc = match cctx.connect("localhost", move raw_c) {{ ok(s) => move s, err(_) => {{ return 9; }} }};
        if (tc.verified_peer() == null) {{ return 10; }}
        if (tc.ocsp_response_der() == null) {{ return 11; }}
        let cb_c = match tc.tls_exporter_channel_binding() {{ ok(b) => move b, err(_) => {{ return 12; }} }};
        discard tc.write(cb_c.bytes.expose());
        discard tc.flush();
        discard tc.shutdown();
        let sres = (move th).join();
        if (sres != 0) {{ return sres; }}

        var reactor = match OsReactor::new() {{ ok(r) => move r, err(_) => {{ return 60; }} }};
        var exec = LocalExecutor::new(16);
        var slot = Task::new(run_async_pair(move sctx, move cctx));
        if (!exec.spawn_in(&mut slot)) {{ return 61; }}
        match reactor.run_local(&mut exec) {{
            ok() => {{}},
            err(_) => {{ return 62; }},
        }}
        return slot.take() ?? 63;
    }}
    """
                self._run_agni(src, work, "tls_streams")

    return [("MtlsRevocation", TestRoadmapM2S05MtlsRevocation)]


def _section_keys_pass_aead() -> list[tuple[str, type[unittest.TestCase]]]:
    """End-to-end and OpenSSL 3.6.0 interop tests for M2-S06:
- Uniform key interchange (SPKI + PKCS#8 + PBES2 ENCRYPTED PRIVATE KEY + spki_sha256)
  across Ed25519, X25519, ML-KEM-768, and ML-DSA-65
- std::crypto::password PasswordPolicy / needs_rehash / verify_with_policy / verify_with_policy_in
- std::crypto::aead Key::seal_random / Key::open_prefixed

Usage: python tests/test_roadmap_m2_s06_keys_pass_aead.py <path/to/agni>
"""

    import hashlib
    import os
    from pathlib import Path
    import shutil
    import subprocess
    import sys
    import tempfile

    OPENSSL_CANDIDATES = [
        Path(r"C:\openssl\bin\openssl.exe"),
        Path(shutil.which("openssl") or ""),
    ]


    def find_openssl_35() -> Path | None:
        for cand in OPENSSL_CANDIDATES:
            if not cand or not cand.is_file():
                continue
            r = subprocess.run([str(cand), "version"], capture_output=True, text=True)
            if r.returncode != 0:
                continue
            parts = r.stdout.strip().split()
            if len(parts) >= 2 and parts[0] == "OpenSSL":
                ver = parts[1].split(".")
                try:
                    major, minor = int(ver[0]), int(ver[1])
                except (IndexError, ValueError):
                    continue
                if (major, minor) >= (3, 5):
                    return cand
        return None


    def compile_and_run(
        agni: Path,
        work: Path,
        name: str,
        source: str,
        args: list[str] | None = None,
    ) -> subprocess.CompletedProcess[str]:
        src = work / f"{name}.agni"
        exe = work / (f"{name}.exe" if os.name == "nt" else name)
        src.write_text(source, encoding="utf-8")
        env = os.environ.copy()
        env.setdefault("AGNI_DAEMON", "off")
        b = subprocess.run(
            [str(agni), "build", str(src), "-o", str(exe), "--no-daemon"],
            capture_output=True,
            text=True,
            env=env,
            timeout=180,
        )
        if b.returncode != 0:
            raise RuntimeError(f"build failed for {name}:\n{b.stdout}\n{b.stderr}")
        run = subprocess.run(
            [str(exe), *(args or [])],
            capture_output=True,
            text=True,
            env=env,
            timeout=120,
        )
        return run


    def run_openssl(openssl: Path, args: list[str], *, check: bool = True) -> subprocess.CompletedProcess[bytes]:
        r = subprocess.run([str(openssl), *args], capture_output=True)
        if check and r.returncode != 0:
            raise RuntimeError(
                f"openssl {' '.join(args)} failed ({r.returncode}):\n"
                f"{r.stdout.decode(errors='replace')}\n{r.stderr.decode(errors='replace')}"
            )
        return r


    CORE_SELF_TEST = r"""module main;

import std::collection::array_list::ArrayList;
import std::crypto::aead;
import std::crypto::CryptoError;
import std::crypto::ed25519;
import std::crypto::mldsa;
import std::crypto::mlkem;
import std::crypto::password;
import std::crypto::sha2;
import std::crypto::x25519;
import std::memory::alloc_ref::AllocRef;
import std::memory::core::Heap;
import std::memory::testing::Counting;
import std::string::String;
import std::string::StringView;
import std::sync::arc::AtomicShared;

fn bytes_eq(a: Slice<u8>, b: Slice<u8>): bool {
    if (a.len() != b.len()) {
        return false;
    }
    var i: usize = 0;
    while (i < a.len()) {
        if (a[i] != b[i]) {
            return false;
        }
        i += 1;
    }
    return true;
}

fn all_zero(buf: Slice<u8>): bool {
    var i: usize = 0;
    while (i < buf.len()) {
        if (buf[i] != 0) {
            return false;
        }
        i += 1;
    }
    return true;
}

fn fill_byte(buf: SliceMut<u8>, v: u8) {
    var i: usize = 0;
    while (i < buf.len()) {
        buf[i] = v;
        i += 1;
    }
}

fn expect_auth_failed<T>(res: Result<T, CryptoError>) {
    match move res {
        ok(_) => { assert(false, "expected authentication_failed, got ok"); },
        err(e) => {
            match e {
                .authentication_failed => {},
                _ => { assert(false, "expected authentication_failed"); },
            }
        },
    }
}

fn expect_malformed<T>(res: Result<T, CryptoError>) {
    match move res {
        ok(_) => { assert(false, "expected malformed, got ok"); },
        err(e) => {
            match e {
                .malformed => {},
                _ => { assert(false, "expected malformed"); },
            }
        },
    }
}

fn expect_invalid_length<T>(res: Result<T, CryptoError>) {
    match move res {
        ok(_) => { assert(false, "expected invalid_length, got ok"); },
        err(e) => {
            match e {
                .invalid_length => {},
                _ => { assert(false, "expected invalid_length"); },
            }
        },
    }
}

fn expect_params_out_of_range<T>(res: Result<T, CryptoError>) {
    match move res {
        ok(_) => { assert(false, "expected params_out_of_range, got ok"); },
        err(e) => {
            match e {
                .params_out_of_range => {},
                _ => { assert(false, "expected params_out_of_range"); },
            }
        },
    }
}

fn append_trailing(src: Slice<u8>, byte: u8): ArrayList<u8> {
    var out = ArrayList<u8>::with_capacity(src.len() + 1);
    out.extend_from_slice(src);
    out.push(byte);
    return out;
}

fn der_with_null_param(src: Slice<u8>, alg_len_idx: usize, oid_len: usize): ArrayList<u8> {
    // Inserts ASN.1 NULL (05 00) after OID inside AlgorithmIdentifier and bumps outer/alg lengths.
    // Works for single-byte DER lengths (< 128).
    var out = ArrayList<u8>::with_capacity(src.len() + 2);
    let insert_at = alg_len_idx + 1 + 2 + oid_len;
    var i: usize = 0;
    while (i < insert_at) {
        out.push(src[i]);
        i += 1;
    }
    out.push(0x05);
    out.push(0x00);
    while (i < src.len()) {
        out.push(src[i]);
        i += 1;
    }
    out.as_mut_slice()[1] = src[1] + 2;
    out.as_mut_slice()[alg_len_idx] = src[alg_len_idx] + 2;
    return out;
}

fn test_key_interchange() fails CryptoError {
    let pass = "correct-horse-battery-staple".bytes();
    let wrong = "wrong-horse-battery-staple".bytes();
    let empty: u8[0] = [];
    let msg = "s06-interchange-message".bytes();

    // --- Ed25519 ---
    let ed_sk = try ed25519::SigningKey::generate();
    let ed_vk = ed_sk.verifying_key();
    let ed_spki_der = try ed_vk.to_spki_der();
    let ed_spki_pem = try ed_vk.to_spki_pem();
    let ed_fp = try ed_vk.spki_sha256();
    assert(bytes_eq(&ed_fp[..], &sha2::sha256(ed_spki_der.as_slice())[..]), "ed fp");
    let ed_vk_d = try ed25519::VerifyingKey::from_spki_der(ed_spki_der.as_slice());
    let ed_vk_p = try ed25519::VerifyingKey::from_spki_pem(ed_spki_pem.view().bytes());
    assert(ed_vk == ed_vk_d && ed_vk == ed_vk_p, "ed spki rt");

    let ed_pk8_der = try ed_sk.export_pkcs8_der();
    let ed_pk8_pem = try ed_sk.export_pkcs8_pem();
    let ed_sk_d = try ed25519::SigningKey::from_pkcs8_der(ed_pk8_der.expose());
    let ed_sk_p = try ed25519::SigningKey::from_pkcs8_pem(ed_pk8_pem.expose());
    assert(ed_sk_d.verifying_key() == ed_vk && ed_sk_p.verifying_key() == ed_vk, "ed pk8 rt");
    let ed_sig = ed_sk_d.sign(msg);
    try ed_vk_p.verify(msg, &ed_sig);

    let ed_enc_der = try ed_sk.export_encrypted_pkcs8_der_with_iterations(pass, 10000);
    let ed_enc_pem = try ed_sk.export_encrypted_pkcs8_pem_with_iterations(pass, 10000);
    assert(ed_enc_pem.view().contains("BEGIN ENCRYPTED PRIVATE KEY"), "ed enc header");
    let ed_sk_ed = try ed25519::SigningKey::from_encrypted_pkcs8_der(ed_enc_der.as_slice(), pass);
    let ed_sk_ep = try ed25519::SigningKey::from_encrypted_pkcs8_pem(ed_enc_pem.view().bytes(), pass);
    assert(ed_sk_ed.verifying_key() == ed_vk && ed_sk_ep.verifying_key() == ed_vk, "ed enc rt");
    expect_auth_failed(ed25519::SigningKey::from_encrypted_pkcs8_der(ed_enc_der.as_slice(), wrong));
    expect_auth_failed(ed25519::SigningKey::from_encrypted_pkcs8_pem(ed_enc_pem.view().bytes(), wrong));
    expect_malformed(ed25519::SigningKey::from_encrypted_pkcs8_pem(ed_pk8_pem.expose(), pass));
    expect_invalid_length(ed_sk.export_encrypted_pkcs8_der(&empty[..]));
    expect_params_out_of_range(ed_sk.export_encrypted_pkcs8_der_with_iterations(pass, 9999));
    expect_params_out_of_range(ed_sk.export_encrypted_pkcs8_der_with_iterations(pass, 2000001));

    // Trailing bytes + NULL params on Ed25519.
    let ed_spki_trail = append_trailing(ed_spki_der.as_slice(), 0x00);
    expect_malformed(ed25519::VerifyingKey::from_spki_der(ed_spki_trail.as_slice()));
    let ed_pk8_trail = append_trailing(ed_pk8_der.expose(), 0x00);
    expect_malformed(ed25519::SigningKey::from_pkcs8_der(ed_pk8_trail.as_slice()));
    let ed_enc_trail = append_trailing(ed_enc_der.as_slice(), 0x00);
    expect_malformed(ed25519::SigningKey::from_encrypted_pkcs8_der(ed_enc_trail.as_slice(), pass));
    let ed_spki_null = der_with_null_param(ed_spki_der.as_slice(), 3, 3);
    expect_malformed(ed25519::VerifyingKey::from_spki_der(ed_spki_null.as_slice()));
    let ed_pk8_null = der_with_null_param(ed_pk8_der.expose(), 6, 3);
    expect_malformed(ed25519::SigningKey::from_pkcs8_der(ed_pk8_null.as_slice()));

    // --- X25519 ---
    let x_sk = try x25519::Secret::generate();
    let x_pk = x_sk.public_key();
    let x_spki_der = try x_pk.to_spki_der();
    let x_spki_pem = try x_pk.to_spki_pem();
    let x_fp = try x_pk.spki_sha256();
    assert(bytes_eq(&x_fp[..], &sha2::sha256(x_spki_der.as_slice())[..]), "x fp");
    let x_pk_d = try x25519::PublicKey::from_spki_der(x_spki_der.as_slice());
    let x_pk_p = try x25519::PublicKey::from_spki_pem(x_spki_pem.view().bytes());
    assert(x_pk == x_pk_d && x_pk == x_pk_p, "x spki rt");

    let x_pk8_der = try x_sk.export_pkcs8_der();
    let x_pk8_pem = try x_sk.export_pkcs8_pem();
    let x_sk_d = try x25519::Secret::from_pkcs8_der(x_pk8_der.expose());
    let x_sk_p = try x25519::Secret::from_pkcs8_pem(x_pk8_pem.expose());
    assert(x_sk_d.public_key() == x_pk && x_sk_p.public_key() == x_pk, "x pk8 rt");
    let x_enc_der = try x_sk.export_encrypted_pkcs8_der_with_iterations(pass, 10000);
    let x_enc_pem = try x_sk.export_encrypted_pkcs8_pem_with_iterations(pass, 10000);
    let x_sk_ed = try x25519::Secret::from_encrypted_pkcs8_der(x_enc_der.as_slice(), pass);
    let x_sk_ep = try x25519::Secret::from_encrypted_pkcs8_pem(x_enc_pem.view().bytes(), pass);
    assert(x_sk_ed.public_key() == x_pk && x_sk_ep.public_key() == x_pk, "x enc rt");
    expect_auth_failed(x25519::Secret::from_encrypted_pkcs8_der(x_enc_der.as_slice(), wrong));
    expect_malformed(x25519::Secret::from_encrypted_pkcs8_pem(x_pk8_pem.expose(), pass));

    let peer_sk = try x25519::Secret::generate();
    let s1 = try x_sk_ep.diffie_hellman(&peer_sk.public_key());
    let s2 = try peer_sk.diffie_hellman(&x_pk_p);
    assert(bytes_eq(&s1.as_bytes()[..], &s2.as_bytes()[..]), "x dh eq");

    // Cross-family rejection.
    expect_malformed(ed25519::VerifyingKey::from_spki_der(x_spki_der.as_slice()));
    expect_malformed(x25519::PublicKey::from_spki_der(ed_spki_der.as_slice()));
    expect_malformed(ed25519::SigningKey::from_pkcs8_der(x_pk8_der.expose()));
    expect_malformed(x25519::Secret::from_pkcs8_der(ed_pk8_der.expose()));
    expect_malformed(ed25519::SigningKey::from_encrypted_pkcs8_der(x_enc_der.as_slice(), pass));
    expect_malformed(x25519::Secret::from_encrypted_pkcs8_der(ed_enc_der.as_slice(), pass));

    // --- ML-KEM-768 ---
    let kem_dk = try mlkem::DecapsulationKey::generate(.ml_kem_768);
    let kem_ek = kem_dk.encapsulation_key();
    let kem_spki = try kem_ek.to_spki_der();
    let kem_fp = try kem_ek.spki_sha256();
    assert(bytes_eq(&kem_fp[..], &sha2::sha256(kem_spki.as_slice())[..]), "kem fp");
    let kem_enc_der = try kem_dk.export_encrypted_pkcs8_der_with_iterations(pass, 10000);
    let kem_enc_pem = try kem_dk.export_encrypted_pkcs8_pem_with_iterations(pass, 10000);
    let kem_dk_ed = try mlkem::DecapsulationKey::from_encrypted_pkcs8_der(kem_enc_der.as_slice(), pass);
    let kem_dk_ep = try mlkem::DecapsulationKey::from_encrypted_pkcs8_pem(kem_enc_pem.view().bytes(), pass);
    assert(kem_dk_ed.encapsulation_key() == kem_ek && kem_dk_ep.encapsulation_key() == kem_ek, "kem enc rt");
    let kem_plain_pem = try kem_dk.export_pkcs8_pem();
    expect_malformed(mlkem::DecapsulationKey::from_encrypted_pkcs8_pem(kem_plain_pem.expose(), pass));
    expect_auth_failed(mlkem::DecapsulationKey::from_encrypted_pkcs8_der(kem_enc_der.as_slice(), wrong));
    let encap = try kem_ek.encapsulate();
    let decap = try kem_dk_ep.decapsulate(&encap.ciphertext);
    assert(decap.matches(encap.shared_secret.expose()), "kem ss match");

    // --- ML-DSA-65 ---
    let dsa_sk = try mldsa::SigningKey::generate(.ml_dsa_65);
    let dsa_vk = dsa_sk.verifying_key();
    let dsa_spki = try dsa_vk.to_spki_der();
    let dsa_fp = try dsa_vk.spki_sha256();
    assert(bytes_eq(&dsa_fp[..], &sha2::sha256(dsa_spki.as_slice())[..]), "dsa fp");
    let dsa_enc_der = try dsa_sk.export_encrypted_pkcs8_der_with_iterations(pass, 10000);
    let dsa_enc_pem = try dsa_sk.export_encrypted_pkcs8_pem_with_iterations(pass, 10000);
    let dsa_sk_ed = try mldsa::SigningKey::from_encrypted_pkcs8_der(dsa_enc_der.as_slice(), pass);
    let dsa_sk_ep = try mldsa::SigningKey::from_encrypted_pkcs8_pem(dsa_enc_pem.view().bytes(), pass);
    assert(dsa_sk_ed.verifying_key() == dsa_vk && dsa_sk_ep.verifying_key() == dsa_vk, "dsa enc rt");
    let dsa_plain_pem = try dsa_sk.export_pkcs8_pem();
    expect_malformed(mldsa::SigningKey::from_encrypted_pkcs8_pem(dsa_plain_pem.expose(), pass));
    expect_auth_failed(mldsa::SigningKey::from_encrypted_pkcs8_der(dsa_enc_der.as_slice(), wrong));
    let dsa_sig = try dsa_sk_ep.sign(msg);
    try dsa_vk.verify(msg, &dsa_sig);

    // Cross-family classical <-> PQC.
    expect_malformed(mlkem::DecapsulationKey::from_encrypted_pkcs8_der(dsa_enc_der.as_slice(), pass));
    expect_malformed(mldsa::SigningKey::from_encrypted_pkcs8_der(kem_enc_der.as_slice(), pass));
    expect_malformed(mlkem::DecapsulationKey::from_encrypted_pkcs8_der(ed_enc_der.as_slice(), pass));
    expect_malformed(ed25519::SigningKey::from_encrypted_pkcs8_der(dsa_enc_der.as_slice(), pass));

    // Default safe iteration export smoke (single Ed25519 check).
    let ed_def_pem = try ed_sk.export_encrypted_pkcs8_pem(pass);
    let ed_def_sk = try ed25519::SigningKey::from_encrypted_pkcs8_pem(ed_def_pem.view().bytes(), pass);
    assert(ed_def_sk.verifying_key() == ed_vk, "ed default iters rt");

    // PBES2 over-iteration-cap DoS rejection (iterationCount = 2000001 -> params_out_of_range).
    var dos_der: u8[94] = [
        0x30, 0x5C,
        0x30, 0x48,
        0x06, 0x09, 0x2A, 0x86, 0x48, 0x86, 0xF7, 0x0D, 0x01, 0x05, 0x0D,
        0x30, 0x3B,
        0x30, 0x1A,
        0x06, 0x09, 0x2A, 0x86, 0x48, 0x86, 0xF7, 0x0D, 0x01, 0x05, 0x0C,
        0x30, 0x0D,
        0x04, 0x06, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06,
        0x02, 0x03, 0x1E, 0x84, 0x81,
        0x30, 0x1D,
        0x06, 0x09, 0x60, 0x86, 0x48, 0x01, 0x65, 0x03, 0x04, 0x01, 0x2A,
        0x04, 0x10, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15,
        0x04, 0x10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0
    ];
    expect_params_out_of_range(
        ed25519::SigningKey::from_encrypted_pkcs8_der(&dos_der[..], pass)
    );

    return ok();
}

fn test_password_policy() fails CryptoError {
    let pw = "correct-horse-battery".bytes();
    let bad_pw = "wrong-password".bytes();
    let salt16 = "0123456789abcdef".bytes();
    let salt8 = "01234567".bytes();

    // Use small costs so tests stay fast while validating exact threshold logic.
    let target = password::Params::new(64, 2, 1);
    let caps = password::Params::new(512, 6, 4);
    let policy = password::PasswordPolicy::new(target).with_verify_caps(caps);

    var phc_eq = String::new();
    try password::hash_with_salt(.id, pw, salt16, target, &mut phc_eq);
    assert(!(try password::needs_rehash(phc_eq.view(), &policy)), "eq needs_rehash false");
    let st_eq = try password::verify_with_policy(pw, phc_eq.view(), &policy);
    assert(st_eq == .current && st_eq.description() == "current", "eq current");
    expect_auth_failed(password::verify_with_policy(bad_pw, phc_eq.view(), &policy));

    // Below target memory.
    var phc_low_m = String::new();
    try password::hash_with_salt(.id, pw, salt16, password::Params::new(32, 2, 1), &mut phc_low_m);
    assert(try password::needs_rehash(phc_low_m.view(), &policy), "low_m rehash");
    let st_low_m = try password::verify_with_policy(pw, phc_low_m.view(), &policy);
    assert(st_low_m == .upgrade_recommended && st_low_m.description() == "upgrade_recommended", "low_m upgrade");
    expect_auth_failed(password::verify_with_policy(bad_pw, phc_low_m.view(), &policy));

    // Below target iterations.
    var phc_low_t = String::new();
    try password::hash_with_salt(.id, pw, salt16, password::Params::new(64, 1, 1), &mut phc_low_t);
    assert(try password::needs_rehash(phc_low_t.view(), &policy), "low_t rehash");
    assert((try password::verify_with_policy(pw, phc_low_t.view(), &policy)) == .upgrade_recommended, "low_t upgrade");

    // Below target parallelism.
    let policy_p2 = password::PasswordPolicy::new(password::Params::new(64, 2, 2)).with_verify_caps(caps);
    assert(try password::needs_rehash(phc_eq.view(), &policy_p2), "low_p rehash");
    assert((try password::verify_with_policy(pw, phc_eq.view(), &policy_p2)) == .upgrade_recommended, "low_p upgrade");

    // Above target within verify_caps -> NEVER downgrades!
    var phc_strong = String::new();
    try password::hash_with_salt(.id, pw, salt16, password::Params::new(128, 3, 2), &mut phc_strong);
    assert(!(try password::needs_rehash(phc_strong.view(), &policy)), "strong no downgrade");
    assert((try password::verify_with_policy(pw, phc_strong.view(), &policy)) == .current, "strong current");

    // Mixed params: higher m (128 > 64), lower t (1 < 2) -> upgrade_recommended.
    var phc_mixed = String::new();
    try password::hash_with_salt(.id, pw, salt16, password::Params::new(128, 1, 1), &mut phc_mixed);
    assert(try password::needs_rehash(phc_mixed.view(), &policy), "mixed rehash");
    assert((try password::verify_with_policy(pw, phc_mixed.view(), &policy)) == .upgrade_recommended, "mixed upgrade");

    // Wrong variant (argon2i when policy requires argon2id).
    var phc_i = String::new();
    try password::hash_with_salt(.i, pw, salt16, target, &mut phc_i);
    assert(try password::needs_rehash(phc_i.view(), &policy), "variant rehash");
    assert((try password::verify_with_policy(pw, phc_i.view(), &policy)) == .upgrade_recommended, "variant upgrade");

    // Short salt (8B < min_salt_len 16B).
    var phc_s8 = String::new();
    try password::hash_with_salt(.id, pw, salt8, target, &mut phc_s8);
    assert(try password::needs_rehash(phc_s8.view(), &policy), "short salt rehash");
    assert((try password::verify_with_policy(pw, phc_s8.view(), &policy)) == .upgrade_recommended, "short salt upgrade");

    // Minimums & min_lengths builders.
    let policy_strict = policy.with_minimums(128, 2, 1).with_min_lengths(16, 32).with_require_variant(.id);
    assert(try password::needs_rehash(phc_eq.view(), &policy_strict), "strict min_m rehash");

    // Counting allocator zero-allocation check on over-cap rejection!
    var over_phc = String::new();
    try password::hash_with_salt(.id, pw, salt16, password::Params::new(1024, 2, 1), &mut over_phc);
    let counting = AtomicShared<Counting<Heap>>::new(Counting<Heap>::new(Heap {}));
    let aref = AllocRef::shared(counting.clone());
    expect_params_out_of_range(
        password::verify_with_policy_in(pw, over_phc.view(), &policy, move aref)
    );
    assert(counting.get().allocations() == 0, "zero alloc on over-cap");
    assert(counting.get().peak_bytes() == 0, "zero peak on over-cap");

    // In-cap verify_with_policy_in succeeds and leaves live_blocks == 0.
    let aref2 = AllocRef::shared(counting.clone());
    let st_in = try password::verify_with_policy_in(pw, phc_eq.view(), &policy, move aref2);
    assert(st_in == .current, "verify_with_policy_in ok");
    assert(counting.get().allocations() > 0, "in-cap used allocator");
    assert(counting.get().live_blocks() == 0, "in-cap no leaks");

    return ok();
}

fn check_aead_alg(alg: aead::Algorithm) fails CryptoError {
    var key_bytes: u8[32] = [0x42; 32];
    let key = try aead::Key::new(alg, &key_bytes[0..alg.key_len()]);
    let nlen = alg.nonce_len();
    let tlen = alg.tag_len();
    let aad = "s06-aead-aad".bytes();
    let plain = "hello random-nonce AEAD world!".bytes();
    let empty: u8[0] = [];

    var c1: u8[128] = [0; 128];
    var c2: u8[128] = [0; 128];
    let l1 = try key.seal_random(aad, plain, &mut c1[..]);
    let l2 = try key.seal_random(aad, plain, &mut c2[..]);
    assert(l1 == nlen + plain.len() + tlen, "seal len");
    assert(l2 == l1, "seal len 2");
    assert(!bytes_eq(&c1[0..nlen], &c2[0..nlen]), "distinct random nonces");

    var out: u8[128] = [0xAA; 128];
    let olen = try key.open_prefixed(aad, &c1[0..l1], &mut out[..]);
    assert(olen == plain.len(), "open len");
    assert(bytes_eq(&out[0..olen], plain), "open rt");

    // Empty plaintext round-trip.
    var ce: u8[64] = [0; 64];
    let le = try key.seal_random(&empty[..], &empty[..], &mut ce[..]);
    assert(le == nlen + tlen, "empty seal len");
    var oe: u8[16] = [0xAA; 16];
    let oe_len = try key.open_prefixed(&empty[..], &ce[0..le], &mut oe[..]);
    assert(oe_len == 0, "empty open len");

    // Tampered nonce wipes dst.
    var bad_n: u8[128] = [0; 128];
    var i: usize = 0;
    while (i < l1) { bad_n[i] = c1[i]; i += 1; }
    bad_n[0] ^= 0x01;
    fill_byte(&mut out[..], 0xAA);
    expect_auth_failed(key.open_prefixed(aad, &bad_n[0..l1], &mut out[..]));
    assert(all_zero(&out[..]), "wiped on tampered nonce");

    // Tampered ciphertext wipes dst.
    bad_n[0] ^= 0x01;
    bad_n[nlen] ^= 0x80;
    fill_byte(&mut out[..], 0xAA);
    expect_auth_failed(key.open_prefixed(aad, &bad_n[0..l1], &mut out[..]));
    assert(all_zero(&out[..]), "wiped on tampered ct");

    // Tampered AAD wipes dst.
    fill_byte(&mut out[..], 0xAA);
    expect_auth_failed(key.open_prefixed("wrong-aad".bytes(), &c1[0..l1], &mut out[..]));
    assert(all_zero(&out[..]), "wiped on tampered aad");

    // Short prefixed inputs wipe dst.
    fill_byte(&mut out[..], 0xAA);
    expect_invalid_length(key.open_prefixed(aad, &c1[0..nlen - 1], &mut out[..]));
    assert(all_zero(&out[..]), "wiped on short nonce");
    fill_byte(&mut out[..], 0xAA);
    expect_auth_failed(key.open_prefixed(aad, &c1[0..nlen + tlen - 1], &mut out[..]));
    assert(all_zero(&out[..]), "wiped on short tag");

    // Short dst on seal_random wipes dst.
    var tiny: u8[16] = [0xAA; 16];
    expect_invalid_length(key.seal_random(aad, plain, &mut tiny[..]));
    assert(all_zero(&tiny[..]), "wiped on short seal dst");

    return ok();
}

fn test_aead() fails CryptoError {
    try check_aead_alg(.aes_256_gcm);
    try check_aead_alg(.chacha20_poly1305);
    try check_aead_alg(.xchacha20_poly1305);
    try check_aead_alg(.aes_256_gcm_siv);
    return ok();
}

pub fn main(): i32 {
    match test_key_interchange() {
        ok() => {},
        err(_) => {
            assert(false, "test_key_interchange failed");
            return 1;
        },
    }
    match test_password_policy() {
        ok() => {},
        err(_) => {
            assert(false, "test_password_policy failed");
            return 2;
        },
    }
    match test_aead() {
        ok() => {},
        err(_) => {
            assert(false, "test_aead failed");
            return 3;
        },
    }
    return 0;
}
"""


    INTEROP_EXPORT_SRC = r"""module main;

import std::crypto::CryptoError;
import std::crypto::ed25519;
import std::crypto::mldsa;
import std::crypto::mlkem;
import std::crypto::x25519;
import std::env;
import std::ffi::OsString;
import std::fs;
import std::string::String;
import std::string::StringView;

fn arg_str(s: &OsString): StringView {
    match s.to_str() {
        ok(v) => { return v; },
        err(_) => { assert(false, "non-utf8 arg"); while (true) {} },
    }
}

fn write_bytes(dir: StringView, name: StringView, data: Slice<u8>) {
    var p = String::from(dir);
    p.push_str("/");
    p.push_str(name);
    match fs::write_file(p.view(), data) {
        ok() => {},
        err(_) => { assert(false, "write_file failed"); },
    }
}

fn run(dir: StringView, pass_sv: StringView) fails CryptoError {
    let pass = pass_sv.bytes();

    // Ed25519
    let ed_sk = try ed25519::SigningKey::generate();
    let ed_vk = ed_sk.verifying_key();
    let ed_spki_der = try ed_vk.to_spki_der();
    let ed_spki_pem = try ed_vk.to_spki_pem();
    let ed_fp = try ed_vk.spki_sha256();
    let ed_pk8_der = try ed_sk.export_pkcs8_der();
    let ed_pk8_pem = try ed_sk.export_pkcs8_pem();
    let ed_enc_der = try ed_sk.export_encrypted_pkcs8_der_with_iterations(pass, 10000);
    let ed_enc_pem = try ed_sk.export_encrypted_pkcs8_pem_with_iterations(pass, 10000);
    write_bytes(dir, "ed25519_spki.der", ed_spki_der.as_slice());
    write_bytes(dir, "ed25519_spki.pem", ed_spki_pem.view().bytes());
    write_bytes(dir, "ed25519_fp.bin", &ed_fp[..]);
    write_bytes(dir, "ed25519_pk8.der", ed_pk8_der.expose());
    write_bytes(dir, "ed25519_pk8.pem", ed_pk8_pem.expose());
    write_bytes(dir, "ed25519_enc.der", ed_enc_der.as_slice());
    write_bytes(dir, "ed25519_enc.pem", ed_enc_pem.view().bytes());

    // X25519
    let x_sk = try x25519::Secret::generate();
    let x_pk = x_sk.public_key();
    let x_spki_der = try x_pk.to_spki_der();
    let x_spki_pem = try x_pk.to_spki_pem();
    let x_fp = try x_pk.spki_sha256();
    let x_pk8_der = try x_sk.export_pkcs8_der();
    let x_pk8_pem = try x_sk.export_pkcs8_pem();
    let x_enc_der = try x_sk.export_encrypted_pkcs8_der_with_iterations(pass, 10000);
    let x_enc_pem = try x_sk.export_encrypted_pkcs8_pem_with_iterations(pass, 10000);
    write_bytes(dir, "x25519_spki.der", x_spki_der.as_slice());
    write_bytes(dir, "x25519_spki.pem", x_spki_pem.view().bytes());
    write_bytes(dir, "x25519_fp.bin", &x_fp[..]);
    write_bytes(dir, "x25519_pk8.der", x_pk8_der.expose());
    write_bytes(dir, "x25519_pk8.pem", x_pk8_pem.expose());
    write_bytes(dir, "x25519_enc.der", x_enc_der.as_slice());
    write_bytes(dir, "x25519_enc.pem", x_enc_pem.view().bytes());

    // ML-KEM-768
    let kem_dk = try mlkem::DecapsulationKey::generate(.ml_kem_768);
    let kem_ek = kem_dk.encapsulation_key();
    let kem_spki_der = try kem_ek.to_spki_der();
    let kem_spki_pem = try kem_ek.to_spki_pem();
    let kem_fp = try kem_ek.spki_sha256();
    let kem_pk8_der = try kem_dk.export_pkcs8_der();
    let kem_pk8_pem = try kem_dk.export_pkcs8_pem();
    let kem_enc_der = try kem_dk.export_encrypted_pkcs8_der_with_iterations(pass, 10000);
    let kem_enc_pem = try kem_dk.export_encrypted_pkcs8_pem_with_iterations(pass, 10000);
    write_bytes(dir, "mlkem768_spki.der", kem_spki_der.as_slice());
    write_bytes(dir, "mlkem768_spki.pem", kem_spki_pem.view().bytes());
    write_bytes(dir, "mlkem768_fp.bin", &kem_fp[..]);
    write_bytes(dir, "mlkem768_pk8.der", kem_pk8_der.expose());
    write_bytes(dir, "mlkem768_pk8.pem", kem_pk8_pem.expose());
    write_bytes(dir, "mlkem768_enc.der", kem_enc_der.as_slice());
    write_bytes(dir, "mlkem768_enc.pem", kem_enc_pem.view().bytes());

    // ML-DSA-65
    let dsa_sk = try mldsa::SigningKey::generate(.ml_dsa_65);
    let dsa_vk = dsa_sk.verifying_key();
    let dsa_spki_der = try dsa_vk.to_spki_der();
    let dsa_spki_pem = try dsa_vk.to_spki_pem();
    let dsa_fp = try dsa_vk.spki_sha256();
    let dsa_pk8_der = try dsa_sk.export_pkcs8_der();
    let dsa_pk8_pem = try dsa_sk.export_pkcs8_pem();
    let dsa_enc_der = try dsa_sk.export_encrypted_pkcs8_der_with_iterations(pass, 10000);
    let dsa_enc_pem = try dsa_sk.export_encrypted_pkcs8_pem_with_iterations(pass, 10000);
    write_bytes(dir, "mldsa65_spki.der", dsa_spki_der.as_slice());
    write_bytes(dir, "mldsa65_spki.pem", dsa_spki_pem.view().bytes());
    write_bytes(dir, "mldsa65_fp.bin", &dsa_fp[..]);
    write_bytes(dir, "mldsa65_pk8.der", dsa_pk8_der.expose());
    write_bytes(dir, "mldsa65_pk8.pem", dsa_pk8_pem.expose());
    write_bytes(dir, "mldsa65_enc.der", dsa_enc_der.as_slice());
    write_bytes(dir, "mldsa65_enc.pem", dsa_enc_pem.view().bytes());

    return ok();
}

pub fn main(): i32 {
    let args = env::args();
    assert(args.len() == 3, "want dir and pass");
    match run(arg_str(&args[1]), arg_str(&args[2])) {
        ok() => { return 0; },
        err(_) => {
            assert(false, "interop failed");
            return 1;
        },
    }
}
"""


    INTEROP_IMPORT_SRC = r"""module main;

import std::collection::array_list::ArrayList;
import std::crypto::CryptoError;
import std::crypto::ed25519;
import std::crypto::mldsa;
import std::crypto::mlkem;
import std::crypto::x25519;
import std::env;
import std::ffi::OsString;
import std::fs;
import std::string::String;
import std::string::StringView;

fn arg_str(s: &OsString): StringView {
    match s.to_str() {
        ok(v) => { return v; },
        err(_) => { assert(false, "non-utf8 arg"); while (true) {} },
    }
}

fn read_bytes(dir: StringView, name: StringView): ArrayList<u8> {
    var p = String::from(dir);
    p.push_str("/");
    p.push_str(name);
    match fs::read_bytes(p.view()) {
        ok(b) => { return b; },
        err(_) => {
            assert(false, "read_bytes failed");
            while (true) {}
        },
    }
}

fn bytes_eq(a: Slice<u8>, b: Slice<u8>): bool {
    if (a.len() != b.len()) { return false; }
    var i: usize = 0;
    while (i < a.len()) {
        if (a[i] != b[i]) { return false; }
        i += 1;
    }
    return true;
}

fn expect_auth_failed<T>(res: Result<T, CryptoError>) {
    match move res {
        ok(_) => { assert(false, "expected authentication_failed, got ok"); },
        err(e) => {
            match e {
                .authentication_failed => {},
                _ => { assert(false, "expected authentication_failed"); },
            }
        },
    }
}

fn expect_unsupported<T>(res: Result<T, CryptoError>) {
    match move res {
        ok(_) => { assert(false, "expected unsupported, got ok"); },
        err(e) => {
            match e {
                .unsupported => {},
                .malformed => { assert(false, "expected unsupported, got malformed"); },
                .authentication_failed => { assert(false, "expected unsupported, got authentication_failed"); },
                .invalid_length => { assert(false, "expected unsupported, got invalid_length"); },
                .provider_failed => { assert(false, "expected unsupported, got provider_failed"); },
                _ => { assert(false, "expected unsupported, got other"); },
            }
        },
    }
}

fn run(dir: StringView, pass_sv: StringView) fails CryptoError {
    let pass = pass_sv.bytes();
    let wrong = "wrong-openssl-pass".bytes();
    let msg = "openssl-to-agni-test".bytes();

    // Ed25519 from OpenSSL
    let ed_vk_d = match ed25519::VerifyingKey::from_spki_der(read_bytes(dir, "ossl_ed25519_spki.der").as_slice()) { ok(v) => v, err(e) => { assert(false, "ed spki der"); return err(e); } };
    let ed_vk_p = match ed25519::VerifyingKey::from_spki_pem(read_bytes(dir, "ossl_ed25519_spki.pem").as_slice()) { ok(v) => v, err(e) => { assert(false, "ed spki pem"); return err(e); } };
    let ed_fp = try ed_vk_d.spki_sha256();
    assert(bytes_eq(&ed_fp[..], read_bytes(dir, "ossl_ed25519_fp.bin").as_slice()), "ossl ed fp");
    let ed_sk_ed = match ed25519::SigningKey::from_encrypted_pkcs8_der(read_bytes(dir, "ossl_ed25519_enc.der").as_slice(), pass) { ok(v) => move v, err(e) => { assert(false, "ed enc der"); return err(e); } };
    let ed_sk_ep = match ed25519::SigningKey::from_encrypted_pkcs8_pem(read_bytes(dir, "ossl_ed25519_enc.pem").as_slice(), pass) { ok(v) => move v, err(e) => { assert(false, "ed enc pem"); return err(e); } };
    assert(ed_sk_ed.verifying_key() == ed_vk_d && ed_sk_ep.verifying_key() == ed_vk_p, "ossl ed match");
    try ed_vk_d.verify(msg, &ed_sk_ep.sign(msg));
    expect_auth_failed(ed25519::SigningKey::from_encrypted_pkcs8_pem(read_bytes(dir, "ossl_ed25519_enc.pem").as_slice(), wrong));

    // X25519 from OpenSSL
    let x_pk_d = match x25519::PublicKey::from_spki_der(read_bytes(dir, "ossl_x25519_spki.der").as_slice()) { ok(v) => v, err(e) => { assert(false, "x spki der"); return err(e); } };
    let x_pk_p = match x25519::PublicKey::from_spki_pem(read_bytes(dir, "ossl_x25519_spki.pem").as_slice()) { ok(v) => v, err(e) => { assert(false, "x spki pem"); return err(e); } };
    let x_fp = try x_pk_d.spki_sha256();
    assert(bytes_eq(&x_fp[..], read_bytes(dir, "ossl_x25519_fp.bin").as_slice()), "ossl x fp");
    let x_sk_ed = match x25519::Secret::from_encrypted_pkcs8_der(read_bytes(dir, "ossl_x25519_enc.der").as_slice(), pass) { ok(v) => move v, err(e) => { assert(false, "x enc der"); return err(e); } };
    let x_sk_ep = match x25519::Secret::from_encrypted_pkcs8_pem(read_bytes(dir, "ossl_x25519_enc.pem").as_slice(), pass) { ok(v) => move v, err(e) => { assert(false, "x enc pem"); return err(e); } };
    assert(x_sk_ed.public_key() == x_pk_d && x_sk_ep.public_key() == x_pk_p, "ossl x match");
    expect_auth_failed(x25519::Secret::from_encrypted_pkcs8_pem(read_bytes(dir, "ossl_x25519_enc.pem").as_slice(), wrong));

    // ML-KEM-768 from OpenSSL (seed-only + expanded-only encrypted rejection)
    let kem_ek_d = match mlkem::EncapsulationKey::from_spki_der(read_bytes(dir, "ossl_mlkem768_spki.der").as_slice()) { ok(v) => move v, err(e) => { assert(false, "kem spki der"); return err(e); } };
    let kem_ek_p = match mlkem::EncapsulationKey::from_spki_pem(read_bytes(dir, "ossl_mlkem768_spki.pem").as_slice()) { ok(v) => move v, err(e) => { assert(false, "kem spki pem"); return err(e); } };
    let kem_fp = try kem_ek_d.spki_sha256();
    assert(bytes_eq(&kem_fp[..], read_bytes(dir, "ossl_mlkem768_fp.bin").as_slice()), "ossl kem fp");
    let kem_dk_ed = match mlkem::DecapsulationKey::from_encrypted_pkcs8_der(read_bytes(dir, "ossl_mlkem768_enc.der").as_slice(), pass) { ok(v) => move v, err(e) => { assert(false, "kem enc der"); return err(e); } };
    let kem_dk_ep = match mlkem::DecapsulationKey::from_encrypted_pkcs8_pem(read_bytes(dir, "ossl_mlkem768_enc.pem").as_slice(), pass) { ok(v) => move v, err(e) => { assert(false, "kem enc pem"); return err(e); } };
    assert(kem_dk_ed.encapsulation_key() == kem_ek_d && kem_dk_ep.encapsulation_key() == kem_ek_p, "ossl kem match");
    let encap = try kem_ek_d.encapsulate();
    let decap = try kem_dk_ep.decapsulate(&encap.ciphertext);
    assert(decap.matches(encap.shared_secret.expose()), "ossl kem ss");
    expect_auth_failed(mlkem::DecapsulationKey::from_encrypted_pkcs8_pem(read_bytes(dir, "ossl_mlkem768_enc.pem").as_slice(), wrong));
    expect_unsupported(
        mlkem::DecapsulationKey::from_encrypted_pkcs8_pem(read_bytes(dir, "ossl_mlkem768_expanded_enc.pem").as_slice(), pass)
    );
    expect_unsupported(
        mlkem::DecapsulationKey::from_encrypted_pkcs8_pem(read_bytes(dir, "ossl_mlkem768_combined_enc.pem").as_slice(), pass)
    );

    // ML-DSA-65 from OpenSSL (seed-only + expanded-only + combined encrypted rejection)
    let dsa_vk_d = match mldsa::VerifyingKey::from_spki_der(read_bytes(dir, "ossl_mldsa65_spki.der").as_slice()) { ok(v) => move v, err(e) => { assert(false, "dsa spki der"); return err(e); } };
    let dsa_vk_p = match mldsa::VerifyingKey::from_spki_pem(read_bytes(dir, "ossl_mldsa65_spki.pem").as_slice()) { ok(v) => move v, err(e) => { assert(false, "dsa spki pem"); return err(e); } };
    let dsa_fp = try dsa_vk_d.spki_sha256();
    assert(bytes_eq(&dsa_fp[..], read_bytes(dir, "ossl_mldsa65_fp.bin").as_slice()), "ossl dsa fp");
    let dsa_sk_ed = match mldsa::SigningKey::from_encrypted_pkcs8_der(read_bytes(dir, "ossl_mldsa65_enc.der").as_slice(), pass) { ok(v) => move v, err(e) => { assert(false, "dsa enc der"); return err(e); } };
    let dsa_sk_ep = match mldsa::SigningKey::from_encrypted_pkcs8_pem(read_bytes(dir, "ossl_mldsa65_enc.pem").as_slice(), pass) { ok(v) => move v, err(e) => { assert(false, "dsa enc pem"); return err(e); } };
    assert(dsa_sk_ed.verifying_key() == dsa_vk_d && dsa_sk_ep.verifying_key() == dsa_vk_p, "ossl dsa match");
    try dsa_vk_d.verify(msg, &(try dsa_sk_ep.sign(msg)));
    expect_auth_failed(mldsa::SigningKey::from_encrypted_pkcs8_pem(read_bytes(dir, "ossl_mldsa65_enc.pem").as_slice(), wrong));
    expect_unsupported(
        mldsa::SigningKey::from_encrypted_pkcs8_pem(read_bytes(dir, "ossl_mldsa65_expanded_enc.pem").as_slice(), pass)
    );
    expect_unsupported(
        mldsa::SigningKey::from_encrypted_pkcs8_pem(read_bytes(dir, "ossl_mldsa65_combined_enc.pem").as_slice(), pass)
    );

    return ok();
}

pub fn main(): i32 {
    let args = env::args();
    assert(args.len() == 3, "want dir and pass");
    match run(arg_str(&args[1]), arg_str(&args[2])) {
        ok() => { return 0; },
        err(_) => {
            assert(false, "interop failed");
            return 1;
        },
    }
}
"""


    def main() -> int:
        if len(sys.argv) != 2:
            print(f"usage: {sys.argv[0]} <path/to/agni>", file=sys.stderr)
            return 2
        agni = get_compiler()
        openssl = find_openssl_35()

        with tempfile.TemporaryDirectory(prefix="agni-s06-") as td:
            work = Path(td)
            passphrase = "s06-openssl-interop-passphrase!"

            r = compile_and_run(agni, work, "s06_core", CORE_SELF_TEST)
            if r.returncode != 0:
                raise RuntimeError(f"s06_core failed ({r.returncode}):\n{r.stdout}\n{r.stderr}")
            print("ok   s06_core (keys, password policy + Counting, aead seal_random/open_prefixed)")

            if openssl is None:
                print("skip openssl 3.5+ interop (not available on this host)")
                print("PASS test_roadmap_m2_s06_keys_pass_aead")
                return 0

            # Agni -> OpenSSL 3.6.0
            exp_dir = work / "interop"
            exp_dir.mkdir()
            r = compile_and_run(agni, work, "s06_export", INTEROP_EXPORT_SRC, [str(exp_dir), passphrase])
            if r.returncode != 0:
                raise RuntimeError(f"s06_export failed ({r.returncode}):\n{r.stdout}\n{r.stderr}")

            for alg in ("ed25519", "x25519", "mlkem768", "mldsa65"):
                spki_der = exp_dir / f"{alg}_spki.der"
                spki_pem = exp_dir / f"{alg}_spki.pem"
                fp_bin = exp_dir / f"{alg}_fp.bin"
                pk8_der = exp_dir / f"{alg}_pk8.der"
                pk8_pem = exp_dir / f"{alg}_pk8.pem"
                enc_der = exp_dir / f"{alg}_enc.der"
                enc_pem = exp_dir / f"{alg}_enc.pem"

                # Verify Agni spki_sha256 matches Python SHA-256 and OpenSSL pkey -pubout -outform DER
                ossl_pub_der = run_openssl(openssl, ["pkey", "-pubin", "-inform", "PEM", "-in", str(spki_pem), "-outform", "DER"]).stdout
                assert hashlib.sha256(spki_der.read_bytes()).digest() == fp_bin.read_bytes(), f"{alg} der fp"
                assert hashlib.sha256(ossl_pub_der).digest() == fp_bin.read_bytes(), f"{alg} ossl fp"

                # OpenSSL reads plaintext PKCS#8 DER/PEM and derives matching SPKI DER
                for fmt, pk8 in (("DER", pk8_der), ("PEM", pk8_pem)):
                    out = run_openssl(openssl, ["pkey", "-inform", fmt, "-in", str(pk8), "-pubout", "-outform", "DER"]).stdout
                    assert hashlib.sha256(out).digest() == fp_bin.read_bytes(), f"{alg} ossl pk8 {fmt}"

                # OpenSSL decrypts PBES2 ENCRYPTED PRIVATE KEY DER/PEM with right passphrase
                for fmt, enc in (("DER", enc_der), ("PEM", enc_pem)):
                    out = run_openssl(
                        openssl,
                        ["pkey", "-inform", fmt, "-in", str(enc), "-passin", f"pass:{passphrase}", "-pubout", "-outform", "DER"],
                    ).stdout
                    assert hashlib.sha256(out).digest() == fp_bin.read_bytes(), f"{alg} ossl enc {fmt}"
                    # Wrong passphrase must fail in OpenSSL
                    bad = run_openssl(
                        openssl,
                        ["pkey", "-inform", fmt, "-in", str(enc), "-passin", "pass:wrong-pass", "-pubout", "-outform", "DER"],
                        check=False,
                    )
                    assert bad.returncode != 0, f"{alg} ossl accepted wrong pass for {fmt}"

                print(f"ok   agni->openssl {alg}")

            # OpenSSL 3.6.0 -> Agni
            ossl_specs = [
                ("ed25519", "ED25519", None),
                ("x25519", "X25519", None),
                ("mlkem768", "ML-KEM-768", "seed-only"),
                ("mldsa65", "ML-DSA-65", "seed-only"),
            ]
            for tag, ossl_alg, out_fmt in ossl_specs:
                raw_pem = exp_dir / f"ossl_{tag}_pk8.pem"
                if out_fmt is not None:
                    prefix = "ml-kem" if tag.startswith("mlkem") else "ml-dsa"
                    run_openssl(
                        openssl,
                        ["genpkey", "-algorithm", ossl_alg, "-provparam", f"{prefix}.output_formats=seed-only", "-out", str(raw_pem)],
                    )
                    exp_pem = exp_dir / f"ossl_{tag}_expanded_pk8.pem"
                    run_openssl(
                        openssl,
                        ["genpkey", "-algorithm", ossl_alg, "-provparam", f"{prefix}.output_formats=bare-priv", "-out", str(exp_pem)],
                    )
                    exp_enc = exp_dir / f"ossl_{tag}_expanded_enc.pem"
                    run_openssl(
                        openssl,
                        [
                            "pkcs8", "-topk8", "-in", str(exp_pem), "-out", str(exp_enc),
                            "-v2", "aes-256-cbc", "-v2prf", "hmacWithSHA256",
                            "-passout", f"pass:{passphrase}",
                        ],
                    )
                    comb_enc = exp_dir / f"ossl_{tag}_combined_enc.pem"
                    run_openssl(
                        openssl,
                        [
                            "pkcs8", "-topk8", "-in", str(raw_pem), "-out", str(comb_enc),
                            "-v2", "aes-256-cbc", "-v2prf", "hmacWithSHA256",
                            "-passout", f"pass:{passphrase}",
                            "-provparam", f"{prefix}.output_formats=seed-priv",
                        ],
                    )
                else:
                    run_openssl(openssl, ["genpkey", "-algorithm", ossl_alg, "-out", str(raw_pem)])

                spki_pem = exp_dir / f"ossl_{tag}_spki.pem"
                spki_der = exp_dir / f"ossl_{tag}_spki.der"
                run_openssl(openssl, ["pkey", "-in", str(raw_pem), "-pubout", "-outform", "PEM", "-out", str(spki_pem)])
                run_openssl(openssl, ["pkey", "-in", str(raw_pem), "-pubout", "-outform", "DER", "-out", str(spki_der)])
                (exp_dir / f"ossl_{tag}_fp.bin").write_bytes(hashlib.sha256(spki_der.read_bytes()).digest())

                enc_pem = exp_dir / f"ossl_{tag}_enc.pem"
                enc_der = exp_dir / f"ossl_{tag}_enc.der"
                extra_prov = (
                    ["-provparam", f"{'ml-kem' if tag.startswith('mlkem') else 'ml-dsa'}.output_formats=seed-only"]
                    if out_fmt is not None
                    else []
                )
                run_openssl(
                    openssl,
                    [
                        "pkcs8", "-topk8", "-in", str(raw_pem), "-outform", "PEM", "-out", str(enc_pem),
                        "-v2", "aes-256-cbc", "-v2prf", "hmacWithSHA256",
                        "-passout", f"pass:{passphrase}",
                        *extra_prov,
                    ],
                )
                run_openssl(
                    openssl,
                    [
                        "pkcs8", "-topk8", "-in", str(raw_pem), "-outform", "DER", "-out", str(enc_der),
                        "-v2", "aes-256-cbc", "-v2prf", "hmacWithSHA256",
                        "-passout", f"pass:{passphrase}",
                        *extra_prov,
                    ],
                )

            r = compile_and_run(agni, work, "s06_import", INTEROP_IMPORT_SRC, [str(exp_dir), passphrase])
            if r.returncode != 0:
                raise RuntimeError(f"s06_import failed ({r.returncode}):\n{r.stdout}\n{r.stderr}")
            print("ok   openssl->agni (ed25519, x25519, mlkem768, mldsa65 + expanded-only encrypted reject)")

        print("PASS test_roadmap_m2_s06_keys_pass_aead")
        return 0

    class _WrappedScriptTests(unittest.TestCase):
        def test_keys_pass_aead(self) -> None:
            _old_argv = sys.argv
            try:
                sys.argv = ['keys_pass_aead', str(get_compiler())]
                rc = main()
            finally:
                sys.argv = _old_argv
            if isinstance(rc, int):
                self.assertEqual(rc, 0)

    return [("KeysPassAeadTests", _WrappedScriptTests)]


def _section_rsa_ecdsa() -> list[tuple[str, type[unittest.TestCase]]]:
    """End-to-end and OpenSSL 3.6.0 interop tests for M2-S07 classical asymmetric crypto:
std::crypto::rsa (RSA-PSS, PKCS#1v1.5, OAEP, SPKI/PKCS#8) and std::crypto::ecdsa
(P-256 signing & P-384 sign/verify/interchange).

Usage: python tests/test_roadmap_m2_s07_rsa_ecdsa.py <path/to/agni>
"""

    import os
    from pathlib import Path
    import shutil
    import subprocess
    import sys
    import tempfile

    OPENSSL_CANDIDATES = [
        Path(r"C:\openssl\bin\openssl.exe"),
        Path(shutil.which("openssl") or ""),
    ]


    def find_openssl() -> Path:
        for cand in OPENSSL_CANDIDATES:
            if not cand or not cand.is_file():
                continue
            r = subprocess.run([str(cand), "version"], capture_output=True, text=True)
            if r.returncode == 0 and "OpenSSL" in r.stdout:
                return cand
        raise RuntimeError("OpenSSL peer not found")


    def run_cmd(cmd: list[str], *, check: bool = True, input_bytes: bytes | None = None) -> subprocess.CompletedProcess[bytes]:
        r = subprocess.run(cmd, input=input_bytes, capture_output=True, timeout=180)
        if check and r.returncode != 0:
            raise RuntimeError(
                f"command failed ({r.returncode}): {cmd}\n"
                f"stdout: {r.stdout.decode(errors='replace')}\n"
                f"stderr: {r.stderr.decode(errors='replace')}"
            )
        return r


    def compile_binary(agni: Path, work: Path, name: str, source: str) -> Path:
        src = work / f"{name}.agni"
        exe = work / (f"{name}.exe" if os.name == "nt" else name)
        src.write_text(source, encoding="utf-8")
        env = os.environ.copy()
        env.setdefault("AGNI_DAEMON", "off")
        b = subprocess.run(
            [str(agni), "build", str(src), "-o", str(exe), "--no-daemon"],
            capture_output=True,
            text=True,
            env=env,
            timeout=180,
        )
        if b.returncode != 0:
            raise RuntimeError(f"build failed for {name}:\n{b.stdout}\n{b.stderr}")
        return exe


    def run_tool(exe: Path, args: list[str]) -> None:
        env = os.environ.copy()
        env.setdefault("AGNI_DAEMON", "off")
        r = subprocess.run([str(exe), *args], capture_output=True, text=True, env=env, timeout=120)
        if r.returncode != 0:
            raise RuntimeError(f"tool failed ({r.returncode}): {args}\nstdout: {r.stdout}\nstderr: {r.stderr}")


    def expect_compile_fail(agni: Path, work: Path, name: str, source: str) -> None:
        src = work / f"{name}.agni"
        src.write_text(source, encoding="utf-8")
        env = os.environ.copy()
        env.setdefault("AGNI_DAEMON", "off")
        r = subprocess.run(
            [str(agni), "check", str(src), "--no-daemon"],
            capture_output=True,
            text=True,
            env=env,
            timeout=120,
        )
        if r.returncode == 0:
            raise RuntimeError(f"expected compile-fail for {name}, but check succeeded")
        print(f"ok   compile-fail {name}")


    def der_encode_int(n: int) -> bytes:
        raw = n.to_bytes((n.bit_length() + 7) // 8 or 1, "big")
        if raw[0] & 0x80:
            raw = b"\x00" + raw
        return bytes([0x02, len(raw)]) + raw


    def rs_to_der(sig_rs: bytes) -> bytes:
        half = len(sig_rs) // 2
        r = int.from_bytes(sig_rs[:half], "big")
        s = int.from_bytes(sig_rs[half:], "big")
        body = der_encode_int(r) + der_encode_int(s)
        assert len(body) < 128
        return bytes([0x30, len(body)]) + body


    def der_to_rs(der: bytes, coord_len: int) -> bytes:
        assert der[0] == 0x30
        seq_len = der[1]
        assert seq_len == len(der) - 2
        pos = 2
        assert der[pos] == 0x02
        r_len = der[pos + 1]
        r_bytes = der[pos + 2 : pos + 2 + r_len]
        pos += 2 + r_len
        assert der[pos] == 0x02
        s_len = der[pos + 1]
        s_bytes = der[pos + 2 : pos + 2 + s_len]
        assert pos + 2 + s_len == len(der)
        r = int.from_bytes(r_bytes, "big")
        s = int.from_bytes(s_bytes, "big")
        return r.to_bytes(coord_len, "big") + s.to_bytes(coord_len, "big")


    CORE_TEST = r"""module main;

import std::collection::array_list::ArrayList;
import std::crypto::ecdsa;
import std::crypto::error::CryptoError;
import std::crypto::rsa;
import std::crypto::sha2;
import std::string::String;
import std::string::StringView;

fn bytes_eq(a: Slice<u8>, b: Slice<u8>): bool {
    if (a.len() != b.len()) {
        return false;
    }
    var i: usize = 0;
    while (i < a.len()) {
        if (a[i] != b[i]) {
            return false;
        }
        i += 1;
    }
    return true;
}

fn check_rsa_bits(bits: usize) fails CryptoError {
    let priv_key = try rsa::RsaPrivateKey::generate(bits);
    assert(priv_key.description() == "RsaPrivateKey(redacted)", "rsa redacted");
    assert(priv_key.modulus_bits() == bits, "rsa priv bits");
    assert(priv_key.modulus_len() == bits / 8, "rsa priv mod len");

    let pub_key = try priv_key.public_key();
    assert(pub_key.bits() == bits, "rsa pub bits");
    assert(pub_key.modulus_bits() == bits, "rsa pub modulus_bits");
    assert(pub_key.modulus_len() == bits / 8, "rsa pub mod len");

    // SPKI DER & PEM round-trip + fingerprint.
    let spki_der = try pub_key.to_spki_der();
    let spki_pem = try pub_key.to_spki_pem();
    let fp = try pub_key.spki_sha256();
    let expected_fp = sha2::sha256(spki_der.as_slice());
    assert(bytes_eq(&fp, &expected_fp), "rsa spki sha256");

    let pub_from_der = try rsa::RsaPublicKey::from_spki_der(spki_der.as_slice());
    let pub_from_pem = try rsa::RsaPublicKey::from_spki_pem(spki_pem.view().bytes());
    let fp2 = try pub_from_der.spki_sha256();
    let fp3 = try pub_from_pem.spki_sha256();
    assert(bytes_eq(&fp, &fp2), "rsa spki der rt fp");
    assert(bytes_eq(&fp, &fp3), "rsa spki pem rt fp");

    // Trailing SPKI DER byte rejected.
    var trailing_spki = ArrayList<u8>::new();
    trailing_spki.extend_from_slice(spki_der.as_slice());
    trailing_spki.push(0x00);
    match rsa::RsaPublicKey::from_spki_der(trailing_spki.as_slice()) {
        ok(_) => { assert(false, "trailing spki der must fail"); },
        err(e) => {
            match e {
                .malformed => {},
                _ => { assert(false, "want malformed trailing spki der"); },
            }
        },
    }

    // Wrong label & trailing garbage on SPKI PEM rejected.
    var bad_pem = String::from(spki_pem.view());
    bad_pem.push_str("trailing");
    match rsa::RsaPublicKey::from_spki_pem(bad_pem.view().bytes()) {
        ok(_) => { assert(false, "trailing spki pem must fail"); },
        err(e) => {
            match e {
                .malformed => {},
                _ => { assert(false, "want malformed trailing spki pem"); },
            }
        },
    }
    var dbl_pem = String::from(spki_pem.view());
    dbl_pem.push_str(spki_pem.view());
    match rsa::RsaPublicKey::from_spki_pem(dbl_pem.view().bytes()) {
        ok(_) => { assert(false, "double spki pem must fail"); },
        err(e) => {
            match e {
                .malformed => {},
                _ => { assert(false, "want malformed double spki pem"); },
            }
        },
    }

    // PKCS#8 DER & PEM round-trip.
    let p8_der = try priv_key.export_pkcs8_der();
    let p8_pem = try priv_key.export_pkcs8_pem();
    assert(p8_der.description() == "SecretBytes(redacted)", "p8 der redacted");
    assert(p8_pem.description() == "SecretBytes(redacted)", "p8 pem redacted");

    let priv_from_der = try rsa::RsaPrivateKey::from_pkcs8_der(p8_der.expose());
    let priv_from_pem = try rsa::RsaPrivateKey::from_pkcs8_pem(p8_pem.expose());
    let pub_rt = try priv_from_der.public_key();
    let fp_rt = try pub_rt.spki_sha256();
    assert(bytes_eq(&fp, &fp_rt), "rsa p8 der rt fp");
    let pub_rt2 = try priv_from_pem.public_key();
    let fp_rt2 = try pub_rt2.spki_sha256();
    assert(bytes_eq(&fp, &fp_rt2), "rsa p8 pem rt fp");

    // Trailing PKCS#8 DER byte rejected.
    var trailing_p8 = ArrayList<u8>::new();
    trailing_p8.extend_from_slice(p8_der.expose());
    trailing_p8.push(0x00);
    match rsa::RsaPrivateKey::from_pkcs8_der(trailing_p8.as_slice()) {
        ok(_) => { assert(false, "trailing p8 der must fail"); },
        err(e) => {
            match e {
                .malformed => {},
                _ => { assert(false, "want malformed trailing p8 der"); },
            }
        },
    }

    // Wrong label: PKCS#8 PEM passed to from_spki_pem.
    match rsa::RsaPublicKey::from_spki_pem(p8_pem.expose()) {
        ok(_) => { assert(false, "wrong label spki pem must fail"); },
        err(e) => {
            match e {
                .malformed => {},
                _ => { assert(false, "want malformed wrong label spki pem"); },
            }
        },
    }

    // Wrong label: SPKI PEM passed to from_pkcs8_pem.
    match rsa::RsaPrivateKey::from_pkcs8_pem(spki_pem.view().bytes()) {
        ok(_) => { assert(false, "wrong label p8 pem must fail"); },
        err(e) => {
            match e {
                .malformed => {},
                _ => { assert(false, "want malformed wrong label p8 pem"); },
            }
        },
    }

    let msg: StringView = "Agni M2-S07 RSA signature message";
    let bad_msg: StringView = "Agni M2-S07 RSA signature messagf";
    let empty: u8[0] = [];

    // RSASSA-PSS (SHA-256/384/512) & PKCS#1v1.5 (SHA-256/384/512).
    var h_idx: usize = 0;
    while (h_idx < 3) {
        let h: rsa::RsaSigHash = match h_idx {
            0 => .sha256,
            1 => .sha384,
            _ => .sha512,
        };
        let pss_sig = try priv_key.sign_pss(h, msg.bytes());
        assert(pss_sig.len() == bits / 8, "pss sig len");
        try pub_key.verify_pss(h, msg.bytes(), pss_sig.as_slice());
        try pub_rt.verify_pss(h, msg.bytes(), pss_sig.as_slice());

        let pss_empty = try priv_key.sign_pss(h, (&empty)[0..0]);
        try pub_key.verify_pss(h, (&empty)[0..0], pss_empty.as_slice());

        match pub_key.verify_pss(h, bad_msg.bytes(), pss_sig.as_slice()) {
            ok() => { assert(false, "pss bad msg must fail"); },
            err(e) => {
                match e {
                    .bad_signature => {},
                    _ => { assert(false, "want bad_signature pss bad msg"); },
                }
            },
        }
        var tampered_pss = ArrayList<u8>::new();
        tampered_pss.extend_from_slice(pss_sig.as_slice());
        let tp = tampered_pss.as_mut_slice();
        tp[0] = tp[0] ^ 0x01;
        match pub_key.verify_pss(h, msg.bytes(), tampered_pss.as_slice()) {
            ok() => { assert(false, "pss tampered sig must fail"); },
            err(e) => {
                match e {
                    .bad_signature => {},
                    _ => { assert(false, "want bad_signature pss tampered"); },
                }
            },
        }
        match pub_key.verify_pss(h, msg.bytes(), pss_sig.as_slice()[0..pss_sig.len() - 1]) {
            ok() => { assert(false, "pss short sig must fail"); },
            err(e) => {
                match e {
                    .bad_signature => {},
                    _ => { assert(false, "want bad_signature pss short"); },
                }
            },
        }

        let pkcs_sig = try priv_key.sign_pkcs1v15(h, msg.bytes());
        assert(pkcs_sig.len() == bits / 8, "pkcs1v15 sig len");
        assert(try pub_key.verify_pkcs1v15(h, msg.bytes(), pkcs_sig.as_slice()), "pkcs1v15 ok");
        assert(!(try pub_key.verify_pkcs1v15(h, bad_msg.bytes(), pkcs_sig.as_slice())), "pkcs1v15 bad msg");
        var tampered_pkcs = ArrayList<u8>::new();
        tampered_pkcs.extend_from_slice(pkcs_sig.as_slice());
        let tk = tampered_pkcs.as_mut_slice();
        tk[1] = tk[1] ^ 0x01;
        assert(!(try pub_key.verify_pkcs1v15(h, msg.bytes(), tampered_pkcs.as_slice())), "pkcs1v15 tampered");

        // Cross-padding rejection: PSS sig must not verify as PKCS#1v1.5 and vice versa.
        assert(!(try pub_key.verify_pkcs1v15(h, msg.bytes(), pss_sig.as_slice())), "pss not pkcs1v15");
        match pub_key.verify_pss(h, msg.bytes(), pkcs_sig.as_slice()) {
            ok() => { assert(false, "pkcs1v15 must not verify as pss"); },
            err(_) => {},
        }

        h_idx += 1;
    }

    // OAEP encrypt/decrypt (SHA-1, SHA-256, SHA-384, SHA-512).
    var o_idx: usize = 0;
    while (o_idx < 4) {
        let oh: rsa::OaepHash = match o_idx {
            0 => .sha1,
            1 => .sha256,
            2 => .sha384,
            _ => .sha512,
        };
        let ct = try pub_key.encrypt_oaep(oh, msg.bytes());
        let pt = try priv_key.decrypt_oaep(oh, ct.as_slice());
        assert(bytes_eq(pt.expose(), msg.bytes()), "oaep roundtrip");

        let ct_empty = try pub_key.encrypt_oaep(oh, (&empty)[0..0]);
        let pt_empty = try priv_key.decrypt_oaep(oh, ct_empty.as_slice());
        assert(pt_empty.len() == 0, "oaep empty roundtrip");

        // Tampered ciphertext -> authentication_failed.
        var bad_ct = ArrayList<u8>::new();
        bad_ct.extend_from_slice(ct.as_slice());
        let bc = bad_ct.as_mut_slice();
        let last_i = bc.len() - 1;
        bc[last_i] = bc[last_i] ^ 0x80;
        match priv_key.decrypt_oaep(oh, bad_ct.as_slice()) {
            ok(_) => { assert(false, "oaep tampered must fail"); },
            err(e) => {
                match e {
                    .authentication_failed => {},
                    _ => { assert(false, "want authentication_failed oaep tampered"); },
                }
            },
        }
        // Wrong length ciphertext -> invalid_length.
        match priv_key.decrypt_oaep(oh, ct.as_slice()[0..ct.len() - 1]) {
            ok(_) => { assert(false, "oaep short ct must fail"); },
            err(e) => {
                match e {
                    .invalid_length => {},
                    _ => { assert(false, "want invalid_length oaep short"); },
                }
            },
        }
        o_idx += 1;
    }

    return ok();
}

fn check_rsa_invalid_bits() {
    let bad_bits: usize[5] = [1024, 2040, 2047, 2049, 16392];
    var i: usize = 0;
    while (i < 5) {
        match rsa::RsaPrivateKey::generate(bad_bits[i]) {
            ok(_) => { assert(false, "invalid rsa bits must fail"); },
            err(e) => {
                match e {
                    .params_out_of_range => {},
                    _ => { assert(false, "want params_out_of_range for bad rsa bits"); },
                }
            },
        }
        i += 1;
    }
}

fn check_ecdsa_core() fails CryptoError {
    let msg: StringView = "Agni M2-S07 ECDSA message";
    let bad_msg: StringView = "Agni M2-S07 ECDSA messagf";
    let empty: u8[0] = [];

    // P-256.
    let sk256 = try ecdsa::P256SigningKey::generate();
    assert(sk256.description() == "P256SigningKey(redacted)", "p256 sk redacted");
    let pk256 = try sk256.public_key();
    let sec1_256 = try pk256.to_sec1();
    assert(sec1_256[0] == 0x04, "p256 sec1 prefix");
    let pk256_sec1 = try ecdsa::P256PublicKey::from_sec1(&sec1_256);
    let spki256_der = try pk256.to_spki_der();
    let spki256_pem = try pk256.to_spki_pem();
    let fp256 = try pk256.spki_sha256();
    let exp256 = sha2::sha256(spki256_der.as_slice());
    assert(bytes_eq(&fp256, &exp256), "p256 spki fp");
    let pk256_der = try ecdsa::P256PublicKey::from_spki_der(spki256_der.as_slice());
    let pk256_pem = try ecdsa::P256PublicKey::from_spki_pem(spki256_pem.view().bytes());
    let sec1_256_b = try pk256_der.to_sec1();
    let sec1_256_c = try pk256_pem.to_sec1();
    assert(bytes_eq(&sec1_256, &sec1_256_b), "p256 der rt sec1");
    assert(bytes_eq(&sec1_256, &sec1_256_c), "p256 pem rt sec1");

    let p8_256_der = try sk256.export_pkcs8_der();
    let p8_256_pem = try sk256.export_pkcs8_pem();
    let sk256_der = try ecdsa::P256SigningKey::from_pkcs8_der(p8_256_der.expose());
    let sk256_pem = try ecdsa::P256SigningKey::from_pkcs8_pem(p8_256_pem.expose());

    let sig256_der = try sk256.sign_asn1_der(msg.bytes());
    assert(try pk256.verify_asn1_der(msg.bytes(), sig256_der.as_slice()), "p256 der verify");
    assert(try pk256_sec1.verify_asn1_der(msg.bytes(), sig256_der.as_slice()), "p256 sec1 verify");
    assert(!(try pk256.verify_asn1_der(bad_msg.bytes(), sig256_der.as_slice())), "p256 der bad msg");

    let sig256_der_empty = try sk256_der.sign_asn1_der((&empty)[0..0]);
    assert(try pk256.verify_asn1_der((&empty)[0..0], sig256_der_empty.as_slice()), "p256 der empty");

    var sig256_der_trail = ArrayList<u8>::new();
    sig256_der_trail.extend_from_slice(sig256_der.as_slice());
    sig256_der_trail.push(0x00);
    assert(!(try pk256.verify_asn1_der(msg.bytes(), sig256_der_trail.as_slice())), "p256 der trailing");

    let sig256_raw = try sk256_pem.sign_es256(msg.bytes());
    assert(try pk256.verify_es256(msg.bytes(), &sig256_raw), "p256 es256 verify");
    assert(!(try pk256.verify_es256(bad_msg.bytes(), &sig256_raw)), "p256 es256 bad msg");
    var sig256_raw_bad = sig256_raw;
    sig256_raw_bad[63] = sig256_raw_bad[63] ^ 0x01;
    assert(!(try pk256.verify_es256(msg.bytes(), &sig256_raw_bad)), "p256 es256 tampered");

    // P-384.
    let sk384 = try ecdsa::P384SigningKey::generate();
    assert(sk384.description() == "P384SigningKey(redacted)", "p384 sk redacted");
    let pk384 = try sk384.public_key();
    let sec1_384 = try pk384.to_sec1();
    assert(sec1_384[0] == 0x04, "p384 sec1 prefix");
    let pk384_sec1 = try ecdsa::P384PublicKey::from_sec1(&sec1_384);
    let spki384_der = try pk384.to_spki_der();
    let spki384_pem = try pk384.to_spki_pem();
    let fp384 = try pk384.spki_sha256();
    let exp384 = sha2::sha256(spki384_der.as_slice());
    assert(bytes_eq(&fp384, &exp384), "p384 spki fp");
    let pk384_der = try ecdsa::P384PublicKey::from_spki_der(spki384_der.as_slice());
    let pk384_pem = try ecdsa::P384PublicKey::from_spki_pem(spki384_pem.view().bytes());
    let sec1_384_b = try pk384_der.to_sec1();
    let sec1_384_c = try pk384_pem.to_sec1();
    assert(bytes_eq(&sec1_384, &sec1_384_b), "p384 der rt sec1");
    assert(bytes_eq(&sec1_384, &sec1_384_c), "p384 pem rt sec1");

    let p8_384_der = try sk384.export_pkcs8_der();
    let p8_384_pem = try sk384.export_pkcs8_pem();
    let sk384_der = try ecdsa::P384SigningKey::from_pkcs8_der(p8_384_der.expose());
    let sk384_pem = try ecdsa::P384SigningKey::from_pkcs8_pem(p8_384_pem.expose());

    let sig384_der = try sk384.sign_asn1_der(msg.bytes());
    assert(try pk384.verify_asn1_der(msg.bytes(), sig384_der.as_slice()), "p384 der verify");
    assert(try pk384_sec1.verify_asn1_der(msg.bytes(), sig384_der.as_slice()), "p384 sec1 verify");
    assert(!(try pk384.verify_asn1_der(bad_msg.bytes(), sig384_der.as_slice())), "p384 der bad msg");

    let sig384_der_empty = try sk384_der.sign_asn1_der((&empty)[0..0]);
    assert(try pk384.verify_asn1_der((&empty)[0..0], sig384_der_empty.as_slice()), "p384 der empty");

    var sig384_der_trail = ArrayList<u8>::new();
    sig384_der_trail.extend_from_slice(sig384_der.as_slice());
    sig384_der_trail.push(0x00);
    assert(!(try pk384.verify_asn1_der(msg.bytes(), sig384_der_trail.as_slice())), "p384 der trailing");

    let sig384_raw = try sk384_pem.sign_es384(msg.bytes());
    assert(try pk384.verify_es384(msg.bytes(), &sig384_raw), "p384 es384 verify");
    assert(!(try pk384.verify_es384(bad_msg.bytes(), &sig384_raw)), "p384 es384 bad msg");
    var sig384_raw_bad = sig384_raw;
    sig384_raw_bad[95] = sig384_raw_bad[95] ^ 0x01;
    assert(!(try pk384.verify_es384(msg.bytes(), &sig384_raw_bad)), "p384 es384 tampered");

    // Trailing DER bytes rejected on SPKI and PKCS#8.
    var trailing_spki256 = ArrayList<u8>::new();
    trailing_spki256.extend_from_slice(spki256_der.as_slice());
    trailing_spki256.push(0x00);
    match ecdsa::P256PublicKey::from_spki_der(trailing_spki256.as_slice()) {
        ok(_) => { assert(false, "trailing spki256 must fail"); },
        err(e) => {
            match e {
                .malformed => {},
                _ => { assert(false, "want malformed trailing spki256"); },
            }
        },
    }
    var trailing_p8_384 = ArrayList<u8>::new();
    trailing_p8_384.extend_from_slice(p8_384_der.expose());
    trailing_p8_384.push(0x00);
    match ecdsa::P384SigningKey::from_pkcs8_der(trailing_p8_384.as_slice()) {
        ok(_) => { assert(false, "trailing p8_384 must fail"); },
        err(e) => {
            match e {
                .malformed => {},
                _ => { assert(false, "want malformed trailing p8_384"); },
            }
        },
    }

    // Curve confusion rejected.
    match ecdsa::P384PublicKey::from_spki_der(spki256_der.as_slice()) {
        ok(_) => { assert(false, "p256 spki as p384 must fail"); },
        err(e) => {
            match e {
                .unsupported => {},
                _ => { assert(false, "want unsupported p256 as p384 spki"); },
            }
        },
    }
    match ecdsa::P256PublicKey::from_spki_der(spki384_der.as_slice()) {
        ok(_) => { assert(false, "p384 spki as p256 must fail"); },
        err(e) => {
            match e {
                .unsupported => {},
                _ => { assert(false, "want unsupported p384 as p256 spki"); },
            }
        },
    }
    match ecdsa::P384SigningKey::from_pkcs8_der(p8_256_der.expose()) {
        ok(_) => { assert(false, "p256 p8 as p384 must fail"); },
        err(e) => {
            match e {
                .unsupported => {},
                _ => { assert(false, "want unsupported p256 as p384 p8"); },
            }
        },
    }
    match ecdsa::P256SigningKey::from_pkcs8_der(p8_384_der.expose()) {
        ok(_) => { assert(false, "p384 p8 as p256 must fail"); },
        err(e) => {
            match e {
                .unsupported => {},
                _ => { assert(false, "want unsupported p384 as p256 p8"); },
            }
        },
    }

    // Cross-family rejection: EC key as RSA and RSA key as EC.
    match rsa::RsaPublicKey::from_spki_der(spki256_der.as_slice()) {
        ok(_) => { assert(false, "ec spki as rsa must fail"); },
        err(e) => {
            match e {
                .unsupported => {},
                _ => { assert(false, "want unsupported ec as rsa spki"); },
            }
        },
    }
    match rsa::RsaPrivateKey::from_pkcs8_der(p8_256_der.expose()) {
        ok(_) => { assert(false, "ec p8 as rsa must fail"); },
        err(e) => {
            match e {
                .unsupported => {},
                _ => { assert(false, "want unsupported ec as rsa p8"); },
            }
        },
    }

    return ok();
}

fn main(): i32 {
    check_rsa_invalid_bits();
    match check_rsa_bits(2048) {
        ok() => {},
        err(_) => {
            assert(false, "rsa 2048 core failed");
        },
    }
    match check_rsa_bits(3072) {
        ok() => {},
        err(_) => {
            assert(false, "rsa 3072 core failed");
        },
    }
    match check_ecdsa_core() {
        ok() => {},
        err(_) => {
            assert(false, "ecdsa core failed");
        },
    }
    return 0;
}
"""

    INTEROP_TOOL = r"""module main;

import std::collection::array_list::ArrayList;
import std::crypto::ecdsa;
import std::crypto::error::CryptoError;
import std::crypto::rsa;
import std::env;
import std::ffi::OsString;
import std::fs;
import std::string::StringView;

fn read_all(path: StringView): ArrayList<u8> {
    match fs::read_bytes(path) {
        ok(b) => { return b; },
        err(_) => {
            assert(false, "read_bytes failed");
            while (true) {}
        },
    }
}

fn write_all(path: StringView, bytes: Slice<u8>) {
    match fs::write_file(path, bytes) {
        ok() => {},
        err(_) => {
            assert(false, "write_file failed");
        },
    }
}

fn arg_str(s: &OsString): StringView {
    match s.to_str() {
        ok(v) => { return v; },
        err(_) => {
            assert(false, "non-utf8 arg");
            while (true) {}
        },
    }
}

fn parse_sig_hash(s: StringView): rsa::RsaSigHash {
    if (s == "sha256") { return .sha256; }
    if (s == "sha384") { return .sha384; }
    if (s == "sha512") { return .sha512; }
    assert(false, "bad sig hash");
    while (true) {}
}

fn parse_oaep_hash(s: StringView): rsa::OaepHash {
    if (s == "sha1") { return .sha1; }
    if (s == "sha256") { return .sha256; }
    if (s == "sha384") { return .sha384; }
    if (s == "sha512") { return .sha512; }
    assert(false, "bad oaep hash");
    while (true) {}
}

fn run_cmd(args: &ArrayList<OsString>): i32 fails CryptoError {
    let cmd = arg_str(&args.as_slice()[1]);

    if (cmd == "rsa-gen") {
        let bits: usize = if (arg_str(&args.as_slice()[2]) == "3072") { 3072 } else { 2048 };
        let sk = try rsa::RsaPrivateKey::generate(bits);
        let pk = try sk.public_key();
        let p8_pem = try sk.export_pkcs8_pem();
        let p8_der = try sk.export_pkcs8_der();
        let spki_pem = try pk.to_spki_pem();
        let spki_der = try pk.to_spki_der();
        write_all(arg_str(&args.as_slice()[3]), p8_pem.expose());
        write_all(arg_str(&args.as_slice()[4]), p8_der.expose());
        write_all(arg_str(&args.as_slice()[5]), spki_pem.view().bytes());
        write_all(arg_str(&args.as_slice()[6]), spki_der.as_slice());
        return ok(0);
    }

    if (cmd == "rsa-sign-pss") {
        let h = parse_sig_hash(arg_str(&args.as_slice()[2]));
        let p8 = read_all(arg_str(&args.as_slice()[3]));
        let msg = read_all(arg_str(&args.as_slice()[4]));
        let sk = try rsa::RsaPrivateKey::from_pkcs8_der(p8.as_slice());
        let sig = try sk.sign_pss(h, msg.as_slice());
        write_all(arg_str(&args.as_slice()[5]), sig.as_slice());
        return ok(0);
    }

    if (cmd == "rsa-verify-pss") {
        let h = parse_sig_hash(arg_str(&args.as_slice()[2]));
        let policy: rsa::PssSaltLen = if (arg_str(&args.as_slice()[3]) == "auto") {
            .auto_verify
        } else {
            .digest_len
        };
        let spki = read_all(arg_str(&args.as_slice()[4]));
        let msg = read_all(arg_str(&args.as_slice()[5]));
        let sig = read_all(arg_str(&args.as_slice()[6]));
        let pk = try rsa::RsaPublicKey::from_spki_der(spki.as_slice());
        try pk.verify_pss_with_saltlen(h, policy, msg.as_slice(), sig.as_slice());
        return ok(0);
    }

    if (cmd == "rsa-verify-pss-expect-bad") {
        let h = parse_sig_hash(arg_str(&args.as_slice()[2]));
        let spki = read_all(arg_str(&args.as_slice()[3]));
        let msg = read_all(arg_str(&args.as_slice()[4]));
        let sig = read_all(arg_str(&args.as_slice()[5]));
        let pk = try rsa::RsaPublicKey::from_spki_der(spki.as_slice());
        match pk.verify_pss(h, msg.as_slice(), sig.as_slice()) {
            ok() => { return ok(1); },
            err(e) => {
                match e {
                    .bad_signature => { return ok(0); },
                    _ => { return ok(2); },
                }
            },
        }
    }

    if (cmd == "rsa-sign-pkcs1") {
        let h = parse_sig_hash(arg_str(&args.as_slice()[2]));
        let p8 = read_all(arg_str(&args.as_slice()[3]));
        let msg = read_all(arg_str(&args.as_slice()[4]));
        let sk = try rsa::RsaPrivateKey::from_pkcs8_der(p8.as_slice());
        let sig = try sk.sign_pkcs1v15(h, msg.as_slice());
        write_all(arg_str(&args.as_slice()[5]), sig.as_slice());
        return ok(0);
    }

    if (cmd == "rsa-verify-pkcs1") {
        let h = parse_sig_hash(arg_str(&args.as_slice()[2]));
        let spki = read_all(arg_str(&args.as_slice()[3]));
        let msg = read_all(arg_str(&args.as_slice()[4]));
        let sig = read_all(arg_str(&args.as_slice()[5]));
        let pk = try rsa::RsaPublicKey::from_spki_der(spki.as_slice());
        let valid = try pk.verify_pkcs1v15(h, msg.as_slice(), sig.as_slice());
        assert(valid, "verify_pkcs1v15 failed");
        return ok(0);
    }

    if (cmd == "rsa-encrypt-oaep") {
        let h = parse_oaep_hash(arg_str(&args.as_slice()[2]));
        let spki = read_all(arg_str(&args.as_slice()[3]));
        let msg = read_all(arg_str(&args.as_slice()[4]));
        let pk = try rsa::RsaPublicKey::from_spki_der(spki.as_slice());
        let ct = try pk.encrypt_oaep(h, msg.as_slice());
        write_all(arg_str(&args.as_slice()[5]), ct.as_slice());
        return ok(0);
    }

    if (cmd == "rsa-decrypt-oaep") {
        let h = parse_oaep_hash(arg_str(&args.as_slice()[2]));
        let p8 = read_all(arg_str(&args.as_slice()[3]));
        let ct = read_all(arg_str(&args.as_slice()[4]));
        let sk = try rsa::RsaPrivateKey::from_pkcs8_der(p8.as_slice());
        let pt = try sk.decrypt_oaep(h, ct.as_slice());
        write_all(arg_str(&args.as_slice()[5]), pt.expose());
        return ok(0);
    }

    if (cmd == "rsa-expect-weak-rejected") {
        let p8 = read_all(arg_str(&args.as_slice()[2]));
        match rsa::RsaPrivateKey::from_pkcs8_der(p8.as_slice()) {
            ok(_) => { return ok(1); },
            err(e) => {
                match e {
                    .params_out_of_range => { return ok(0); },
                    _ => { return ok(2); },
                }
            },
        }
    }

    if (cmd == "ec-gen-p256") {
        let sk = try ecdsa::P256SigningKey::generate();
        let pk = try sk.public_key();
        let p8_pem = try sk.export_pkcs8_pem();
        let p8_der = try sk.export_pkcs8_der();
        let spki_pem = try pk.to_spki_pem();
        let spki_der = try pk.to_spki_der();
        let sec1 = try pk.to_sec1();
        write_all(arg_str(&args.as_slice()[2]), p8_pem.expose());
        write_all(arg_str(&args.as_slice()[3]), p8_der.expose());
        write_all(arg_str(&args.as_slice()[4]), spki_pem.view().bytes());
        write_all(arg_str(&args.as_slice()[5]), spki_der.as_slice());
        write_all(arg_str(&args.as_slice()[6]), &sec1);
        return ok(0);
    }

    if (cmd == "ec-sign-p256-der") {
        let p8 = read_all(arg_str(&args.as_slice()[2]));
        let msg = read_all(arg_str(&args.as_slice()[3]));
        let sk = try ecdsa::P256SigningKey::from_pkcs8_der(p8.as_slice());
        let sig = try sk.sign_asn1_der(msg.as_slice());
        write_all(arg_str(&args.as_slice()[4]), sig.as_slice());
        return ok(0);
    }

    if (cmd == "ec-sign-p256-raw") {
        let p8 = read_all(arg_str(&args.as_slice()[2]));
        let msg = read_all(arg_str(&args.as_slice()[3]));
        let sk = try ecdsa::P256SigningKey::from_pkcs8_der(p8.as_slice());
        let sig = try sk.sign_es256(msg.as_slice());
        write_all(arg_str(&args.as_slice()[4]), &sig);
        return ok(0);
    }

    if (cmd == "ec-verify-p256-der") {
        let spki = read_all(arg_str(&args.as_slice()[2]));
        let msg = read_all(arg_str(&args.as_slice()[3]));
        let sig = read_all(arg_str(&args.as_slice()[4]));
        let pk = try ecdsa::P256PublicKey::from_spki_der(spki.as_slice());
        assert(try pk.verify_asn1_der(msg.as_slice(), sig.as_slice()), "p256 der verify");
        return ok(0);
    }

    if (cmd == "ec-verify-p256-raw") {
        let spki = read_all(arg_str(&args.as_slice()[2]));
        let msg = read_all(arg_str(&args.as_slice()[3]));
        let sig = read_all(arg_str(&args.as_slice()[4]));
        let pk = try ecdsa::P256PublicKey::from_spki_der(spki.as_slice());
        assert(try pk.verify_es256(msg.as_slice(), sig.as_slice()), "p256 raw verify");
        return ok(0);
    }

    if (cmd == "ec-gen-p384") {
        let sk = try ecdsa::P384SigningKey::generate();
        let pk = try sk.public_key();
        let p8_pem = try sk.export_pkcs8_pem();
        let p8_der = try sk.export_pkcs8_der();
        let spki_pem = try pk.to_spki_pem();
        let spki_der = try pk.to_spki_der();
        let sec1 = try pk.to_sec1();
        write_all(arg_str(&args.as_slice()[2]), p8_pem.expose());
        write_all(arg_str(&args.as_slice()[3]), p8_der.expose());
        write_all(arg_str(&args.as_slice()[4]), spki_pem.view().bytes());
        write_all(arg_str(&args.as_slice()[5]), spki_der.as_slice());
        write_all(arg_str(&args.as_slice()[6]), &sec1);
        return ok(0);
    }

    if (cmd == "ec-sign-p384-der") {
        let p8 = read_all(arg_str(&args.as_slice()[2]));
        let msg = read_all(arg_str(&args.as_slice()[3]));
        let sk = try ecdsa::P384SigningKey::from_pkcs8_der(p8.as_slice());
        let sig = try sk.sign_asn1_der(msg.as_slice());
        write_all(arg_str(&args.as_slice()[4]), sig.as_slice());
        return ok(0);
    }

    if (cmd == "ec-sign-p384-raw") {
        let p8 = read_all(arg_str(&args.as_slice()[2]));
        let msg = read_all(arg_str(&args.as_slice()[3]));
        let sk = try ecdsa::P384SigningKey::from_pkcs8_der(p8.as_slice());
        let sig = try sk.sign_es384(msg.as_slice());
        write_all(arg_str(&args.as_slice()[4]), &sig);
        return ok(0);
    }

    if (cmd == "ec-verify-p384-der") {
        let spki = read_all(arg_str(&args.as_slice()[2]));
        let msg = read_all(arg_str(&args.as_slice()[3]));
        let sig = read_all(arg_str(&args.as_slice()[4]));
        let pk = try ecdsa::P384PublicKey::from_spki_der(spki.as_slice());
        assert(try pk.verify_asn1_der(msg.as_slice(), sig.as_slice()), "p384 der verify");
        return ok(0);
    }

    if (cmd == "ec-verify-p384-raw") {
        let spki = read_all(arg_str(&args.as_slice()[2]));
        let msg = read_all(arg_str(&args.as_slice()[3]));
        let sig = read_all(arg_str(&args.as_slice()[4]));
        let pk = try ecdsa::P384PublicKey::from_spki_der(spki.as_slice());
        assert(try pk.verify_es384(msg.as_slice(), sig.as_slice()), "p384 raw verify");
        return ok(0);
    }

    if (cmd == "ec-verify-p384-x509") {
        let cert = read_all(arg_str(&args.as_slice()[2]));
        let msg = read_all(arg_str(&args.as_slice()[3]));
        let sig = read_all(arg_str(&args.as_slice()[4]));
        let pk = try ecdsa::P384PublicKey::from_x509_der(cert.as_slice());
        assert(try pk.verify_asn1_der(msg.as_slice(), sig.as_slice()), "p384 x509 verify");
        return ok(0);
    }

    assert(false, "unknown subcommand");
    return ok(2);
}

fn main(): i32 {
    let args = env::args();
    match run_cmd(&args) {
        ok(code) => { return code; },
        err(_) => {
            assert(false, "interop error");
            return 1;
        },
    }
}
"""


    def main() -> int:
        if len(sys.argv) != 2:
            print("usage: python tests/test_roadmap_m2_s07_rsa_ecdsa.py <path/to/agni>", file=sys.stderr)
            return 2
        agni = get_compiler()
        openssl = find_openssl()
        print(f"using OpenSSL: {run_cmd([str(openssl), 'version']).stdout.decode().strip()}")

        with tempfile.TemporaryDirectory(prefix="agni_m2_s07_") as tmp:
            work = Path(tmp)

            # 1. Core Agni tests.
            core_exe = compile_binary(agni, work, "core_s07", CORE_TEST)
            run_tool(core_exe, [])
            print("ok   core RSA (2048/3072) + ECDSA (P-256/P-384) tests")

            # 2. Bidirectional OpenSSL interop.
            tool = compile_binary(agni, work, "interop_s07", INTEROP_TOOL)
            msg_path = work / "msg.bin"
            msg_bytes = b"Agni M2-S07 bidirectional OpenSSL 3.6.0 interop payload\x00\x01\x02"
            msg_path.write_bytes(msg_bytes)

            # Weak RSA-1024 key rejected by RsaPrivateKey::from_pkcs8_der.
            weak_pem = work / "rsa1024.pem"
            weak_der = work / "rsa1024.der"
            run_cmd([str(openssl), "genpkey", "-algorithm", "RSA", "-pkeyopt", "rsa_keygen_bits:1024", "-out", str(weak_pem)])
            run_cmd([str(openssl), "pkcs8", "-topk8", "-nocrypt", "-in", str(weak_pem), "-outform", "DER", "-out", str(weak_der)])
            run_tool(tool, ["rsa-expect-weak-rejected", str(weak_der)])
            print("ok   RSA-1024 PKCS#8 rejected with params_out_of_range")

            # RSA-2048 and RSA-3072 interop.
            for bits in (2048, 3072):
                p8_pem = work / f"rsa{bits}_p8.pem"
                p8_der = work / f"rsa{bits}_p8.der"
                spki_pem = work / f"rsa{bits}_spki.pem"
                spki_der = work / f"rsa{bits}_spki.der"
                run_tool(tool, ["rsa-gen", str(bits), str(p8_pem), str(p8_der), str(spki_pem), str(spki_der)])

                # OpenSSL parses Agni-exported PKCS#8 and SPKI (PEM & DER).
                run_cmd([str(openssl), "pkey", "-in", str(p8_pem), "-check", "-noout"])
                run_cmd([str(openssl), "pkey", "-inform", "DER", "-in", str(p8_der), "-check", "-noout"])
                run_cmd([str(openssl), "pkey", "-pubin", "-in", str(spki_pem), "-noout"])
                run_cmd([str(openssl), "pkey", "-pubin", "-inform", "DER", "-in", str(spki_der), "-noout"])

                for h in ("sha256", "sha384", "sha512"):
                    # PSS: Agni -> OpenSSL.
                    sig_agni_pss = work / f"rsa{bits}_pss_{h}.agni.sig"
                    run_tool(tool, ["rsa-sign-pss", h, str(p8_der), str(msg_path), str(sig_agni_pss)])
                    run_cmd([
                        str(openssl), "dgst", f"-{h}", "-verify", str(spki_pem),
                        "-sigopt", "rsa_padding_mode:pss",
                        "-sigopt", "rsa_pss_saltlen:digest",
                        "-sigopt", f"rsa_mgf1_md:{h}",
                        "-signature", str(sig_agni_pss),
                        str(msg_path),
                    ])

                    # PSS: OpenSSL -> Agni.
                    sig_ossl_pss = work / f"rsa{bits}_pss_{h}.ossl.sig"
                    run_cmd([
                        str(openssl), "dgst", f"-{h}", "-sign", str(p8_pem),
                        "-sigopt", "rsa_padding_mode:pss",
                        "-sigopt", "rsa_pss_saltlen:digest",
                        "-sigopt", f"rsa_mgf1_md:{h}",
                        "-out", str(sig_ossl_pss),
                        str(msg_path),
                    ])
                    run_tool(tool, ["rsa-verify-pss", h, "digest", str(spki_der), str(msg_path), str(sig_ossl_pss)])

                    # PSS non-digest saltlen (20): strict digest_len rejects, auto_verify accepts.
                    sig_ossl_pss20 = work / f"rsa{bits}_pss_{h}_s20.ossl.sig"
                    run_cmd([
                        str(openssl), "dgst", f"-{h}", "-sign", str(p8_pem),
                        "-sigopt", "rsa_padding_mode:pss",
                        "-sigopt", "rsa_pss_saltlen:20",
                        "-sigopt", f"rsa_mgf1_md:{h}",
                        "-out", str(sig_ossl_pss20),
                        str(msg_path),
                    ])
                    run_tool(tool, ["rsa-verify-pss-expect-bad", h, str(spki_der), str(msg_path), str(sig_ossl_pss20)])
                    run_tool(tool, ["rsa-verify-pss", h, "auto", str(spki_der), str(msg_path), str(sig_ossl_pss20)])

                    # PKCS#1v1.5: Agni -> OpenSSL.
                    sig_agni_pkcs = work / f"rsa{bits}_pkcs_{h}.agni.sig"
                    run_tool(tool, ["rsa-sign-pkcs1", h, str(p8_der), str(msg_path), str(sig_agni_pkcs)])
                    run_cmd([
                        str(openssl), "dgst", f"-{h}", "-verify", str(spki_pem),
                        "-signature", str(sig_agni_pkcs),
                        str(msg_path),
                    ])

                    # PKCS#1v1.5: OpenSSL -> Agni.
                    sig_ossl_pkcs = work / f"rsa{bits}_pkcs_{h}.ossl.sig"
                    run_cmd([
                        str(openssl), "dgst", f"-{h}", "-sign", str(p8_pem),
                        "-out", str(sig_ossl_pkcs),
                        str(msg_path),
                    ])
                    run_tool(tool, ["rsa-verify-pkcs1", h, str(spki_der), str(msg_path), str(sig_ossl_pkcs)])

                # OAEP (SHA-1/256/384/512) bidirectional.
                for oh in ("sha1", "sha256", "sha384", "sha512"):
                    ct_agni = work / f"rsa{bits}_oaep_{oh}.agni.ct"
                    run_tool(tool, ["rsa-encrypt-oaep", oh, str(spki_der), str(msg_path), str(ct_agni)])
                    pt_ossl = run_cmd([
                        str(openssl), "pkeyutl", "-decrypt", "-inkey", str(p8_pem),
                        "-in", str(ct_agni),
                        "-pkeyopt", "rsa_padding_mode:oaep",
                        "-pkeyopt", f"rsa_oaep_md:{oh}",
                        "-pkeyopt", f"rsa_mgf1_md:{oh}",
                    ]).stdout
                    assert pt_ossl == msg_bytes, f"OAEP Agni->OpenSSL mismatch ({bits}, {oh})"

                    ct_ossl = work / f"rsa{bits}_oaep_{oh}.ossl.ct"
                    run_cmd([
                        str(openssl), "pkeyutl", "-encrypt", "-pubin", "-inkey", str(spki_pem),
                        "-in", str(msg_path),
                        "-out", str(ct_ossl),
                        "-pkeyopt", "rsa_padding_mode:oaep",
                        "-pkeyopt", f"rsa_oaep_md:{oh}",
                        "-pkeyopt", f"rsa_mgf1_md:{oh}",
                    ])
                    pt_agni_path = work / f"rsa{bits}_oaep_{oh}.agni.pt"
                    run_tool(tool, ["rsa-decrypt-oaep", oh, str(p8_der), str(ct_ossl), str(pt_agni_path)])
                    assert pt_agni_path.read_bytes() == msg_bytes, f"OAEP OpenSSL->Agni mismatch ({bits}, {oh})"

                print(f"ok   OpenSSL interop RSA-{bits} (PSS/PKCS#1v1.5/OAEP/SPKI/PKCS#8)")

            # ECDSA P-256 and P-384 bidirectional interop.
            for curve, ossl_curve, hash_name, coord_len in (
                ("p256", "P-256", "sha256", 32),
                ("p384", "P-384", "sha384", 48),
            ):
                p8_pem = work / f"{curve}_p8.pem"
                p8_der = work / f"{curve}_p8.der"
                spki_pem = work / f"{curve}_spki.pem"
                spki_der = work / f"{curve}_spki.der"
                sec1_path = work / f"{curve}_sec1.bin"
                run_tool(tool, [f"ec-gen-{curve}", str(p8_pem), str(p8_der), str(spki_pem), str(spki_der), str(sec1_path)])

                run_cmd([str(openssl), "pkey", "-in", str(p8_pem), "-check", "-noout"])
                run_cmd([str(openssl), "pkey", "-inform", "DER", "-in", str(p8_der), "-check", "-noout"])
                run_cmd([str(openssl), "pkey", "-pubin", "-in", str(spki_pem), "-noout"])
                run_cmd([str(openssl), "pkey", "-pubin", "-inform", "DER", "-in", str(spki_der), "-noout"])
                assert len(sec1_path.read_bytes()) == 1 + 2 * coord_len

                # Agni DER -> OpenSSL verify.
                sig_agni_der = work / f"{curve}.agni.der.sig"
                run_tool(tool, [f"ec-sign-{curve}-der", str(p8_der), str(msg_path), str(sig_agni_der)])
                run_cmd([
                    str(openssl), "dgst", f"-{hash_name}", "-verify", str(spki_pem),
                    "-signature", str(sig_agni_der), str(msg_path),
                ])

                # Agni raw (ES256/ES384) -> DER -> OpenSSL verify.
                sig_agni_raw = work / f"{curve}.agni.raw.sig"
                run_tool(tool, [f"ec-sign-{curve}-raw", str(p8_der), str(msg_path), str(sig_agni_raw)])
                raw_bytes = sig_agni_raw.read_bytes()
                assert len(raw_bytes) == 2 * coord_len
                sig_raw_as_der = work / f"{curve}.agni.raw2der.sig"
                sig_raw_as_der.write_bytes(rs_to_der(raw_bytes))
                run_cmd([
                    str(openssl), "dgst", f"-{hash_name}", "-verify", str(spki_pem),
                    "-signature", str(sig_raw_as_der), str(msg_path),
                ])

                # OpenSSL DER -> Agni DER verify AND -> raw (ES256/ES384) verify.
                sig_ossl_der = work / f"{curve}.ossl.der.sig"
                run_cmd([
                    str(openssl), "dgst", f"-{hash_name}", "-sign", str(p8_pem),
                    "-out", str(sig_ossl_der), str(msg_path),
                ])
                run_tool(tool, [f"ec-verify-{curve}-der", str(spki_der), str(msg_path), str(sig_ossl_der)])
                sig_ossl_raw = work / f"{curve}.ossl.raw.sig"
                sig_ossl_raw.write_bytes(der_to_rs(sig_ossl_der.read_bytes(), coord_len))
                run_tool(tool, [f"ec-verify-{curve}-raw", str(spki_der), str(msg_path), str(sig_ossl_raw)])

                # OpenSSL-generated key -> Agni verify.
                ossl_p8_pem = work / f"{curve}_ossl_p8.pem"
                ossl_p8_der = work / f"{curve}_ossl_p8.der"
                ossl_spki_der = work / f"{curve}_ossl_spki.der"
                run_cmd([str(openssl), "genpkey", "-algorithm", "EC", "-pkeyopt", f"ec_paramgen_curve:{ossl_curve}", "-out", str(ossl_p8_pem)])
                run_cmd([str(openssl), "pkcs8", "-topk8", "-nocrypt", "-in", str(ossl_p8_pem), "-outform", "DER", "-out", str(ossl_p8_der)])
                run_cmd([str(openssl), "pkey", "-in", str(ossl_p8_pem), "-pubout", "-outform", "DER", "-out", str(ossl_spki_der)])
                sig_ossl2_der = work / f"{curve}.ossl2.der.sig"
                run_cmd([
                    str(openssl), "dgst", f"-{hash_name}", "-sign", str(ossl_p8_pem),
                    "-out", str(sig_ossl2_der), str(msg_path),
                ])
                run_tool(tool, [f"ec-verify-{curve}-der", str(ossl_spki_der), str(msg_path), str(sig_ossl2_der)])

                if curve == "p384":
                    cert_der = work / "p384_cert.der"
                    run_cmd([
                        str(openssl), "req", "-new", "-x509", "-key", str(ossl_p8_pem),
                        "-subj", "/CN=agni-s07-p384", "-days", "1", "-outform", "DER", "-out", str(cert_der),
                    ])
                    run_tool(tool, ["ec-verify-p384-x509", str(cert_der), str(msg_path), str(sig_ossl2_der)])

                print(f"ok   OpenSSL interop ECDSA {ossl_curve} (DER/raw/SPKI/PKCS#8)")

            # 3. Compile-fail checks for move-only & no Eq on private keys.
            expect_compile_fail(agni, work, "cf_rsa_move", r"""module main;
import std::crypto::rsa;
fn main(): i32 {
    match rsa::RsaPrivateKey::generate(2048) {
        ok(k) => {
            let k2 = k;
            let _ = k.modulus_bits();
            let _ = k2.modulus_bits();
        },
        err(_) => {},
    }
    return 0;
}
""")
            expect_compile_fail(agni, work, "cf_rsa_eq", r"""module main;
import std::crypto::rsa;
fn eq_check(a: &rsa::RsaPrivateKey, b: &rsa::RsaPrivateKey): bool {
    return *a == *b;
}
fn main(): i32 { return 0; }
""")
            expect_compile_fail(agni, work, "cf_p256_move", r"""module main;
import std::crypto::ecdsa;
fn main(): i32 {
    match ecdsa::P256SigningKey::generate() {
        ok(k) => {
            let k2 = k;
            let _ = k.description();
            let _ = k2.description();
        },
        err(_) => {},
    }
    return 0;
}
""")
            expect_compile_fail(agni, work, "cf_p256_eq", r"""module main;
import std::crypto::ecdsa;
fn eq_check(a: &ecdsa::P256SigningKey, b: &ecdsa::P256SigningKey): bool {
    return *a == *b;
}
fn main(): i32 { return 0; }
""")
            expect_compile_fail(agni, work, "cf_p384_move", r"""module main;
import std::crypto::ecdsa;
fn main(): i32 {
    match ecdsa::P384SigningKey::generate() {
        ok(k) => {
            let k2 = k;
            let _ = k.description();
            let _ = k2.description();
        },
        err(_) => {},
    }
    return 0;
}
""")
            expect_compile_fail(agni, work, "cf_p384_eq", r"""module main;
import std::crypto::ecdsa;
fn eq_check(a: &ecdsa::P384SigningKey, b: &ecdsa::P384SigningKey): bool {
    return *a == *b;
}
fn main(): i32 { return 0; }
""")

        print("ALL M2-S07 TESTS PASSED")
        return 0

    class _WrappedScriptTests(unittest.TestCase):
        def test_rsa_ecdsa(self) -> None:
            _old_argv = sys.argv
            try:
                sys.argv = ['rsa_ecdsa', str(get_compiler())]
                rc = main()
            finally:
                sys.argv = _old_argv
            if isinstance(rc, int):
                self.assertEqual(rc, 0)

    return [("RsaEcdsaTests", _WrappedScriptTests)]


def _section_http_stream() -> list[tuple[str, type[unittest.TestCase]]]:
    """Roadmap M3-S08: Streaming HTTP client tests (H1/H2 downloads, uploads, trailers, truncation, abandonment, async cancel)."""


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


    ROOT = _AGNI_REPO_ROOT


    def _resolve_compiler() -> Path:
        if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
            return Path(str(get_compiler())).resolve(strict=True)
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


    COMPILER = get_compiler()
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

    return [("HttpStreamRoadmapTests", HttpStreamRoadmapTests)]


def _section_net_dns_udp() -> list[tuple[str, type[unittest.TestCase]]]:
    """M3-S10 Networking, DNS Caching + Coalescing, Happy Eyeballs Dialer, TCP Keepalive,
and UDP Multicast + recv_batch tests (zero external network).
"""
    import os
    from pathlib import Path
    import socket
    import struct
    import subprocess
    import sys
    import tempfile
    import threading
    import time


    def _encode_dns_name(name: str) -> bytes:
        out = bytearray()
        for label in name.strip(".").split("."):
            if not label:
                continue
            b = label.encode("ascii")
            out.append(len(b))
            out.extend(b)
        out.append(0)
        return bytes(out)


    def _decode_dns_qname(pkt: bytes, off: int):
        labels = []
        while off < len(pkt):
            ln = pkt[off]
            off += 1
            if ln == 0:
                break
            labels.append(pkt[off : off + ln].decode("ascii").lower())
            off += ln
        return ".".join(labels), off


    def _build_soa_rdata(zone: str, minimum: int) -> bytes:
        mname = _encode_dns_name("ns1." + zone)
        rname = _encode_dns_name("hostmaster." + zone)
        return mname + rname + struct.pack("!IIIII", 1, 3600, 600, 86400, minimum)


    class MockDnsServer:
        def __init__(self):
            self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            self.sock.bind(("127.0.0.1", 0))
            self.sock.settimeout(0.05)
            self.port = self.sock.getsockname()[1]
            self.stop_event = threading.Event()
            self.lock = threading.Lock()
            self.counts = {}
            self.thread = threading.Thread(target=self._serve, daemon=True)

        def start(self):
            self.thread.start()

        def stop(self):
            self.stop_event.set()
            self.thread.join(timeout=2.0)
            self.sock.close()

        def count(self, name: str) -> int:
            with self.lock:
                return self.counts.get(name.lower(), 0)

        def reset_counts(self):
            with self.lock:
                self.counts.clear()

        def _send_delayed(self, resp: bytes, addr, delay_s: float):
            time.sleep(delay_s)
            if not self.stop_event.is_set():
                try:
                    self.sock.sendto(resp, addr)
                except OSError:
                    pass

        def _serve(self):
            while not self.stop_event.is_set():
                try:
                    data, addr = self.sock.recvfrom(4096)
                except socket.timeout:
                    continue
                except OSError:
                    break
                if len(data) < 12:
                    continue
                txid, _flags, qdcount, _an, _ns, _ar = struct.unpack("!HHHHHH", data[:12])
                if qdcount < 1:
                    continue
                qname, off = _decode_dns_qname(data, 12)
                if off + 4 > len(data):
                    continue
                qtype, qclass = struct.unpack("!HH", data[off : off + 4])
                question = data[12 : off + 4]
                with self.lock:
                    self.counts[qname] = self.counts.get(qname, 0) + 1
                    seq = self.counts[qname]

                if qname == "fail.test":
                    # SERVFAIL (RCODE = 2), no answers
                    hdr = struct.pack("!HHHHHH", txid, 0x8182, 1, 0, 0, 0)
                    self.sock.sendto(hdr + question, addr)
                elif qname == "missing.test":
                    # NXDOMAIN (RCODE = 3) with SOA TTL=10, MINIMUM=3 -> neg TTL = 3s
                    hdr = struct.pack("!HHHHHH", txid, 0x8583, 1, 0, 1, 0)
                    soa_rd = _build_soa_rdata("test", 3)
                    soa_rr = (
                        _encode_dns_name("test")
                        + struct.pack("!HHIH", 6, 1, 10, len(soa_rd))
                        + soa_rd
                    )
                    self.sock.sendto(hdr + question + soa_rr, addr)
                elif qname == "empty.test":
                    # NODATA (NOERROR, 0 answers) with SOA TTL=10, MINIMUM=4 -> neg TTL = 4s
                    hdr = struct.pack("!HHHHHH", txid, 0x8580, 1, 0, 1, 0)
                    soa_rd = _build_soa_rdata("test", 4)
                    soa_rr = (
                        _encode_dns_name("test")
                        + struct.pack("!HHIH", 6, 1, 10, len(soa_rd))
                        + soa_rd
                    )
                    self.sock.sendto(hdr + question + soa_rr, addr)
                elif qname == "zero.test":
                    hdr = struct.pack("!HHHHHH", txid, 0x8180, 1, 1, 0, 0)
                    rr = (
                        _encode_dns_name(qname)
                        + struct.pack("!HHIH", 1, 1, 0, 4)
                        + bytes([10, 0, 0, min(seq, 250)])
                    )
                    self.sock.sendto(hdr + question + rr, addr)
                elif qname in ("slow.test", "cancel.test"):
                    hdr = struct.pack("!HHHHHH", txid, 0x8180, 1, 1, 0, 0)
                    rr = (
                        _encode_dns_name(qname)
                        + struct.pack("!HHIH", 1, 1, 30, 4)
                        + bytes([10, 2, 3, 4])
                    )
                    delay_s = 0.12 if qname == "slow.test" else 0.15
                    threading.Thread(
                        target=self._send_delayed,
                        args=(hdr + question + rr, addr, delay_s),
                        daemon=True,
                    ).start()
                else:
                    # Positive A record with TTL=5s; last octet varies by query seq
                    hdr = struct.pack("!HHHHHH", txid, 0x8180, 1, 1, 0, 0)
                    rr = (
                        _encode_dns_name(qname)
                        + struct.pack("!HHIH", 1, 1, 5, 4)
                        + bytes([10, 1, 0, min(seq, 250)])
                    )
                    self.sock.sendto(hdr + question + rr, addr)


    def run_agni(agni_exe: str, name: str, source: str) -> None:
        env = dict(os.environ, AGNI_DAEMON="off")
        with tempfile.TemporaryDirectory(prefix=f"agni_s10_{name}_") as td:
            root = Path(td)
            src_path = root / f"{name}.agni"
            exe_path = root / (f"{name}.exe" if os.name == "nt" else name)
            src_path.write_text(source, encoding="utf-8")
            build = subprocess.run(
                [str(Path(agni_exe).resolve()), "build", str(src_path), "-o", str(exe_path)],
                cwd=root,
                capture_output=True,
                text=True,
                timeout=240,
                env=env,
            )
            if build.returncode != 0:
                raise AssertionError(
                    f"{name} build failed (rc={build.returncode}):\n"
                    f"STDOUT:\n{build.stdout}\nSTDERR:\n{build.stderr}"
                )
            proc = subprocess.run(
                [str(exe_path)],
                cwd=root,
                capture_output=True,
                text=True,
                timeout=60,
            )
            if proc.returncode != 0:
                raise AssertionError(
                    f"{name} failed (rc={proc.returncode}):\n"
                    f"STDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}"
                )


    def test_dns_cache_and_coalescing(agni_exe: str) -> None:
        srv = MockDnsServer()
        srv.start()
        try:
            src = f"""module s10_dns_cache;
    import std::collection::array_list::ArrayList;
    import std::context::CancelSource;
    import std::context::Context;
    import std::net::addr::Ipv4Addr;
    import std::net::addr::Ipv6Addr;
    import std::net::addr::SocketAddr;
    import std::net::dns::CacheOptions;
    import std::net::dns::DnsConfig;
    import std::net::dns::RecordType;
    import std::net::dns::Resolver;
    import std::net::dns::RData;
    import std::net::dns::Response;
    import std::thread;
    import std::time::clock::ManualClock;
    import std::time::duration::Duration;

    fn first_a_last_octet(resp: &Response): u8 {{
        var i: usize = 0;
        while (i < resp.answers.len()) {{
            match &resp.answers[i].rdata {{
                .a {{ addr }} => {{
                    return addr.octets()[3];
                }},
                _ => {{}},
            }}
            i += 1;
        }}
        return 0;
    }}

    fn main(): i32 {{
        let clk = ManualClock::zero();
        var cfg = DnsConfig::defaults()
            .with_nameserver(SocketAddr::v4(127, 0, 0, 1, {srv.port}))
            .with_edns0(false)
            .with_hosts(false)
            .with_attempts(1)
            .with_timeout(Duration::from_secs(2));
        var opts = CacheOptions::default();
        opts.max_entries = 2;
        opts.min_ttl = Duration::from_secs(0);
        opts.max_ttl = Duration::from_secs(60);
        opts.max_negative_ttl = Duration::from_secs(30);

        let r0 = match Resolver::with_config(move cfg) {{
            ok(x) => move x,
            err(_) => {{ return 1; }},
        }};
        let r = (move r0).with_cache(opts).with_clock(clk.clone());
        let ctx = Context::timeout(Duration::from_secs(3));

        // 1. Positive TTL hit (case-insensitive) + ManualClock expiry
        let resp1 = match r.query(&ctx, "example.test", RecordType::a) {{
            ok(x) => move x,
            err(_) => {{ return 2; }},
        }};
        if (first_a_last_octet(&resp1) != 1) {{ return 3; }}

        clk.advance(Duration::from_secs(2));
        let resp2 = match r.query(&ctx, "EXAMPLE.TEST", RecordType::a) {{
            ok(x) => move x,
            err(_) => {{ return 4; }},
        }};
        if (first_a_last_octet(&resp2) != 1) {{ return 5; }}
        var st = r.cache_stats();
        if (st.misses != 1 || st.hits != 1) {{ return 6; }}

        // Advance past 5s TTL -> miss & re-query
        clk.advance(Duration::from_secs(3));
        let resp3 = match r.query(&ctx, "example.test", RecordType::a) {{
            ok(x) => move x,
            err(_) => {{ return 7; }},
        }};
        if (first_a_last_octet(&resp3) != 2) {{ return 8; }}
        st = r.cache_stats();
        if (st.misses != 2 || st.hits != 1) {{ return 9; }}

        // 2. flush_cache clears entries & bumps generation
        r.flush_cache();
        let resp4 = match r.query(&ctx, "example.test", RecordType::a) {{
            ok(x) => move x,
            err(_) => {{ return 10; }},
        }};
        if (first_a_last_octet(&resp4) != 3) {{ return 11; }}

        // 3. TTL=0 is never cached
        let z1 = match r.query(&ctx, "zero.test", RecordType::a) {{
            ok(x) => move x,
            err(_) => {{ return 12; }},
        }};
        let z2 = match r.query(&ctx, "zero.test", RecordType::a) {{
            ok(x) => move x,
            err(_) => {{ return 13; }},
        }};
        if (first_a_last_octet(&z1) != 1 || first_a_last_octet(&z2) != 2) {{ return 14; }}

        // 4. LRU eviction with max_entries = 2 (fill a.test, b.test; hit a.test; insert c.test -> evicts b.test)
        r.flush_cache();
        match r.query(&ctx, "a.test", RecordType::a) {{ ok(_) => {{}}, err(_) => {{ return 15; }} }}
        match r.query(&ctx, "b.test", RecordType::a) {{ ok(_) => {{}}, err(_) => {{ return 16; }} }}
        match r.query(&ctx, "a.test", RecordType::a) {{ ok(_) => {{}}, err(_) => {{ return 17; }} }}
        match r.query(&ctx, "c.test", RecordType::a) {{ ok(_) => {{}}, err(_) => {{ return 18; }} }}
        st = r.cache_stats();
        if (st.evictions < 1) {{ return 19; }}
        let hits_before = st.hits;
        match r.query(&ctx, "a.test", RecordType::a) {{ ok(_) => {{}}, err(_) => {{ return 20; }} }}
        if (r.cache_stats().hits != hits_before + 1) {{ return 21; }}

        // 5. NXDOMAIN negative cache (SOA min=3s) + expiry
        r.flush_cache();
        let neg_before = r.cache_stats().negative_hits;
        match r.query(&ctx, "missing.test", RecordType::a) {{
            ok(_) => {{ return 22; }},
            err(e) => {{ if (e.kind != .nxdomain) {{ return 23; }} }},
        }}
        clk.advance(Duration::from_secs(2));
        match r.query(&ctx, "missing.test", RecordType::a) {{
            ok(_) => {{ return 24; }},
            err(e) => {{ if (e.kind != .nxdomain) {{ return 25; }} }},
        }}
        if (r.cache_stats().negative_hits != neg_before + 1) {{ return 26; }}
        clk.advance(Duration::from_secs(2));
        let miss_before = r.cache_stats().misses;
        match r.query(&ctx, "missing.test", RecordType::a) {{
            ok(_) => {{ return 27; }},
            err(e) => {{ if (e.kind != .nxdomain) {{ return 28; }} }},
        }}
        if (r.cache_stats().misses != miss_before + 1) {{ return 29; }}

        // 6. NODATA negative cache (SOA min=4s)
        let neg2 = r.cache_stats().negative_hits;
        match r.query(&ctx, "empty.test", RecordType::a) {{
            ok(resp) => {{ if (!resp.answers.is_empty()) {{ return 30; }} }},
            err(_) => {{ return 31; }},
        }}
        match r.query(&ctx, "empty.test", RecordType::a) {{
            ok(resp) => {{ if (!resp.answers.is_empty()) {{ return 32; }} }},
            err(_) => {{ return 33; }},
        }}
        if (r.cache_stats().negative_hits != neg2 + 1) {{ return 34; }}

        // 7. SERVFAIL never cached (RFC 9520)
        let sf_miss = r.cache_stats().misses;
        match r.query(&ctx, "fail.test", RecordType::a) {{
            ok(_) => {{ return 35; }},
            err(e) => {{ if (e.kind != .servfail) {{ return 36; }} }},
        }}
        match r.query(&ctx, "fail.test", RecordType::a) {{
            ok(_) => {{ return 37; }},
            err(e) => {{ if (e.kind != .servfail) {{ return 38; }} }},
        }}
        if (r.cache_stats().misses != sf_miss + 2) {{ return 39; }}

        // 8. 8 concurrent threads querying slow.test -> coalesced >= 7, all succeed!
        r.flush_cache();
        let coal_before = r.cache_stats().coalesced;
        var hs = ArrayList<thread::JoinHandle<i32>>::new();
        var t: usize = 0;
        while (t < 8) {{
            let rc = r.clone();
            let h = thread::start(fn [move rc](): i32 {{
                let tctx = Context::timeout(Duration::from_secs(3));
                match rc.query(&tctx, "slow.test", RecordType::a) {{
                    ok(resp) => {{
                        if (first_a_last_octet(&resp) == 4) {{ return 0; }}
                        return 2;
                    }},
                    err(_) => {{ return 1; }},
                }}
            }});
            hs.push(move h);
            t += 1;
        }}
        while (hs.len() > 0) {{
            if let h = hs.pop() {{
                let code = (move h).join();
                if (code != 0) {{ return 40 + (hs.len() as i32); }}
            }}
        }}
        if (r.cache_stats().coalesced < coal_before + 7) {{ return 50; }}

        // 9. Cancelling 1 waiter does NOT abort the other 7 waiters!
        let scope = CancelSource::new();
        let cancel_ctx = scope.context();
        let canc = scope.canceller();
        var hs2 = ArrayList<thread::JoinHandle<i32>>::new();
        let rc0 = r.clone();
        let cctx0 = cancel_ctx.clone();
        hs2.push(thread::start(fn [move rc0, move cctx0](): i32 {{
            match rc0.query(&cctx0, "cancel.test", RecordType::a) {{
                ok(_) => {{ return 0; }},
                err(e) => {{
                    if (e.kind == .cancelled) {{ return 0; }}
                    return 9;
                }},
            }}
        }}));
        t = 1;
        while (t < 8) {{
            let rc = r.clone();
            hs2.push(thread::start(fn [move rc](): i32 {{
                let tctx = Context::timeout(Duration::from_secs(3));
                match rc.query(&tctx, "cancel.test", RecordType::a) {{
                    ok(resp) => {{
                        if (first_a_last_octet(&resp) == 4) {{ return 0; }}
                        return 2;
                    }},
                    err(_) => {{ return 1; }},
                }}
            }}));
            t += 1;
        }}
        thread::sleep(Duration::from_millis(25));
        canc.cancel();
        while (hs2.len() > 0) {{
            if let h = hs2.pop() {{
                let code = (move h).join();
                if (code != 0) {{ return 60 + (hs2.len() as i32); }}
            }}
        }}
        return 0;
    }}
    """
            run_agni(agni_exe, "dns_cache", src)
            assert srv.count("zero.test") == 2, f"zero.test count={srv.count('zero.test')}"
            assert srv.count("fail.test") == 2, f"fail.test count={srv.count('fail.test')}"
            assert srv.count("missing.test") == 2, f"missing.test count={srv.count('missing.test')}"
            assert srv.count("empty.test") == 1, f"empty.test count={srv.count('empty.test')}"
            assert srv.count("slow.test") == 1, f"slow.test count={srv.count('slow.test')}"
            assert srv.count("cancel.test") == 1, f"cancel.test count={srv.count('cancel.test')}"
        finally:
            srv.stop()


    def test_happy_eyeballs_and_tcp_opts(agni_exe: str) -> None:
        src = """module s10_dialer_tcp;
import std::context::Context;
import std::io::stream::read_exact;
import std::io::stream::write_all;
import std::net::addr::Ipv6Addr;
import std::net::addr::SocketAddr;
import std::net::async_tcp::AsyncTcpStream;
import std::net::dialer::DialOptions;
import std::net::dialer::Dialer;
import std::net::dialer::interleave_addrs;
import std::net::tcp::TcpKeepalive;
import std::net::tcp::TcpListener;
import std::net::tcp::TcpStream;
import std::thread;
import std::time::duration::Duration;
import std::time::instant::Instant;

fn main(): i32 {
    // 1. interleave_addrs RFC 8305 order check
    let sample = [
        SocketAddr::v4(1, 1, 1, 1, 80),
        SocketAddr::v4(2, 2, 2, 2, 80),
        SocketAddr::v6(Ipv6Addr::localhost(), 80),
        SocketAddr::v6(Ipv6Addr::unspecified(), 80),
        SocketAddr::v4(3, 3, 3, 3, 80),
    ];
    let interleaved = interleave_addrs(&sample[..], true);
    if (interleaved.len() != 5) { return 1; }
    if (!interleaved[0].ip.is_v6()) { return 2; }
    if (interleaved[1].ip.is_v6()) { return 3; }
    if (!interleaved[2].ip.is_v6()) { return 4; }
    if (interleaved[3].ip.is_v6()) { return 5; }
    if (interleaved[4].ip.is_v6()) { return 6; }

    // 2. Bind loopback TCP echo listener
    let listener = match TcpListener::bind(SocketAddr::v4(127, 0, 0, 1, 0)) {
        ok(l) => move l,
        err(_) => { return 10; },
    };
    let port = match listener.local_addr() {
        ok(a) => a.port,
        err(_) => { return 11; },
    };
    let server = thread::start(fn [move listener](): i32 {
        var pair = match listener.accept() {
            ok(p) => move p,
            err(_) => { return 1; },
        };
        var buf: u8[4] = [0; 4];
        match read_exact(&mut pair.0, &mut buf[..]) {
            ok() => {},
            err(_) => { return 2; },
        }
        match write_all(&mut pair.0, &buf[..]) {
            ok() => {},
            err(_) => { return 3; },
        }
        return 0;
    });

    // 3. Happy Eyeballs: stalled blackhole (192.0.2.1 TEST-NET-1) first, fast loopback second.
    var dopts = DialOptions::default();
    dopts.connection_attempt_delay = Duration::from_millis(250);
    dopts.keepalive = TcpKeepalive {
        idle: Duration::from_secs(30),
        interval: Duration::from_secs(5),
        probes: 3,
    };
    let dialer = Dialer::with_options(dopts);
    let targets = [
        SocketAddr::v4(192, 0, 2, 1, 65000),
        SocketAddr::v4(127, 0, 0, 1, port),
    ];
    let t0 = Instant::now();
    let ctx = Context::timeout(Duration::from_secs(5));
    var stream = match dialer.connect_addrs(&ctx, &targets[..]) {
        ok(s) => move s,
        err(_) => { return 12; },
    };
    let elapsed_ms = t0.elapsed().as_millis();
    if (elapsed_ms > 2000) {
        return 13;
    }

    // 4. Verify keepalive + nodelay + buffer size roundtrip on TcpStream
    match stream.keepalive_enabled() {
        ok(on) => { if (!on) { return 14; } },
        err(_) => { return 15; },
    }
    match stream.nodelay() {
        ok(nd) => { if (!nd) { return 16; } },
        err(_) => { return 17; },
    }
    match stream.set_nodelay(false) {
        ok() => {},
        err(_) => { return 18; },
    }
    match stream.nodelay() {
        ok(nd) => { if (nd) { return 19; } },
        err(_) => { return 20; },
    }
    match stream.set_nodelay(true) {
        ok() => {},
        err(_) => { return 21; },
    }
    match stream.set_keepalive(null) {
        ok() => {},
        err(_) => { return 22; },
    }
    match stream.keepalive_enabled() {
        ok(on) => { if (on) { return 23; } },
        err(_) => { return 24; },
    }
    match stream.set_recv_buffer_size(65536) {
        ok() => {},
        err(_) => { return 25; },
    }
    match stream.recv_buffer_size() {
        ok(sz) => { if (sz < 65536) { return 26; } },
        err(_) => { return 27; },
    }
    match stream.set_send_buffer_size(65536) {
        ok() => {},
        err(_) => { return 28; },
    }
    match stream.send_buffer_size() {
        ok(sz) => { if (sz < 65536) { return 29; } },
        err(_) => { return 30; },
    }

    let ping: u8[4] = [80, 73, 78, 71];
    match write_all(&mut stream, &ping[..]) {
        ok() => {},
        err(_) => { return 31; },
    }
    var pong: u8[4] = [0; 4];
    match read_exact(&mut stream, &mut pong[..]) {
        ok() => {},
        err(_) => { return 32; },
    }
    if (pong[0] != 80 || pong[3] != 71) { return 33; }
    if ((move server).join() != 0) { return 34; }

    // 5. Mirror socket opts on AsyncTcpStream
    let l2 = match TcpListener::bind(SocketAddr::v4(127, 0, 0, 1, 0)) {
        ok(l) => move l,
        err(_) => { return 35; },
    };
    let port2 = match l2.local_addr() {
        ok(a) => a.port,
        err(_) => { return 36; },
    };
    let srv2 = thread::start(fn [move l2](): i32 {
        match l2.accept() {
            ok(_) => { return 0; },
            err(_) => { return 1; },
        }
    });
    let s2 = match TcpStream::connect(&ctx, SocketAddr::v4(127, 0, 0, 1, port2)) {
        ok(s) => move s,
        err(_) => { return 37; },
    };
    let as2 = match AsyncTcpStream::from_std(move s2) {
        ok(a) => move a,
        err(_) => { return 38; },
    };
    let ka2 = TcpKeepalive {
        idle: Duration::from_secs(15),
        interval: Duration::from_secs(3),
        probes: 2,
    };
    match as2.set_keepalive(ka2) { ok() => {}, err(_) => { return 39; } }
    match as2.keepalive_enabled() {
        ok(on) => { if (!on) { return 40; } },
        err(_) => { return 41; },
    }
    match as2.nodelay() {
        ok(nd) => { if (!nd) { return 42; } },
        err(_) => { return 43; },
    }
    match as2.set_recv_buffer_size(65536) { ok() => {}, err(_) => { return 44; } }
    match as2.recv_buffer_size() {
        ok(sz) => { if (sz < 65536) { return 45; } },
        err(_) => { return 46; },
    }
    match as2.set_send_buffer_size(65536) { ok() => {}, err(_) => { return 47; } }
    match as2.send_buffer_size() {
        ok(sz) => { if (sz < 65536) { return 48; } },
        err(_) => { return 49; },
    }
    if ((move srv2).join() != 0) { return 50; }
    return 0;
}
"""
        run_agni(agni_exe, "dialer_tcp", src)


    def test_udp_recv_batch_and_multicast(agni_exe: str) -> None:
        src = """module s10_udp;
import std::context::Context;
import std::net::addr::Ipv4Addr;
import std::net::addr::Ipv6Addr;
import std::net::addr::SocketAddr;
import std::net::udp::RecvSlot;
import std::net::udp::UdpOptions;
import std::net::udp::UdpSocket;
import std::thread;
import std::time::duration::Duration;

fn main(): i32 {
    var opts = UdpOptions::default();
    opts.dual_stack = false;
    opts.enable_gro = false;
    let rx = match UdpSocket::bind(SocketAddr::v4(127, 0, 0, 1, 0), opts) {
        ok(s) => move s,
        err(_) => { return 1; },
    };
    let tx = match UdpSocket::bind(SocketAddr::v4(127, 0, 0, 1, 0), opts) {
        ok(s) => move s,
        err(_) => { return 2; },
    };
    let rx_addr = match rx.local_addr() { ok(a) => a, err(_) => { return 3; } };
    let tx_addr = match tx.local_addr() { ok(a) => a, err(_) => { return 4; } };

    // 1. Empty recv_batch returns would_block
    var eb0: u8[64] = [0; 64];
    var empty_slots = [RecvSlot::new(&mut eb0[..])];
    match rx.recv_batch(&mut empty_slots[..]) {
        ok(_) => { return 5; },
        err(e) => {
            match e.kind {
                .would_block => {},
                _ => { return 6; },
            }
        },
    }

    // 2. Send 8 datagrams including 1 zero-length datagram -> recv_batch gets all 8!
    let p0: u8[3] = [1, 2, 3];
    let p1: u8[0] = [];
    let p2: u8[5] = [10, 20, 30, 40, 50];
    let p3: u8[1] = [99];
    let p4: u8[4] = [4, 5, 6, 7];
    let p5: u8[2] = [8, 9];
    let p6: u8[6] = [11, 12, 13, 14, 15, 16];
    let p7: u8[3] = [77, 88, 99];
    match tx.send_to(&p0[..], rx_addr) { ok(_) => {}, err(_) => { return 7; } }
    match tx.send_to(&p1[..], rx_addr) { ok(_) => {}, err(_) => { return 8; } }
    match tx.send_to(&p2[..], rx_addr) { ok(_) => {}, err(_) => { return 9; } }
    match tx.send_to(&p3[..], rx_addr) { ok(_) => {}, err(_) => { return 10; } }
    match tx.send_to(&p4[..], rx_addr) { ok(_) => {}, err(_) => { return 11; } }
    match tx.send_to(&p5[..], rx_addr) { ok(_) => {}, err(_) => { return 12; } }
    match tx.send_to(&p6[..], rx_addr) { ok(_) => {}, err(_) => { return 13; } }
    match tx.send_to(&p7[..], rx_addr) { ok(_) => {}, err(_) => { return 14; } }

    // Wait briefly so all 8 datagrams are queued in the kernel socket buffer.
    let wctx = Context::timeout(Duration::from_secs(1));
    match rx.wait_readable(&wctx) {
        ok(o) => { if (o != .ready) { return 15; } },
        err(_) => { return 16; },
    }
    thread::sleep(Duration::from_millis(10));

    var b0: u8[64] = [0; 64];
    var b1: u8[64] = [0; 64];
    var b2: u8[64] = [0; 64];
    var b3: u8[64] = [0; 64];
    var b4: u8[64] = [0; 64];
    var b5: u8[64] = [0; 64];
    var b6: u8[64] = [0; 64];
    var b7: u8[64] = [0; 64];
    var slots = [
        RecvSlot::new(&mut b0[..]),
        RecvSlot::new(&mut b1[..]),
        RecvSlot::new(&mut b2[..]),
        RecvSlot::new(&mut b3[..]),
        RecvSlot::new(&mut b4[..]),
        RecvSlot::new(&mut b5[..]),
        RecvSlot::new(&mut b6[..]),
        RecvSlot::new(&mut b7[..]),
    ];
    let res = match rx.recv_batch(&mut slots[..]) {
        ok(r) => r,
        err(_) => { return 17; },
    };
    if (res.count != 8) { return 18; }
    if (slots[0].len != 3 || slots[0].buf[0] != 1 || slots[0].buf[2] != 3) { return 19; }
    if (slots[1].len != 0) { return 20; }
    if (slots[2].len != 5 || slots[2].buf[0] != 10 || slots[2].buf[4] != 50) { return 21; }
    if (slots[3].len != 1 || slots[3].buf[0] != 99) { return 22; }
    if (slots[4].len != 4 || slots[4].buf[3] != 7) { return 23; }
    if (slots[5].len != 2 || slots[5].buf[1] != 9) { return 24; }
    if (slots[6].len != 6 || slots[6].buf[5] != 16) { return 25; }
    if (slots[7].len != 3 || slots[7].buf[2] != 99) { return 26; }
    var si: usize = 0;
    while (si < 8) {
        if (slots[si].addr != tx_addr || slots[si].truncated) {
            return 30 + (si as i32);
        }
        si += 1;
    }

    // 3. Deferred error: 1 queued datagram, 4 slots -> returns count=1 (no packet lost!).
    match tx.send_to(&p0[..], rx_addr) { ok(_) => {}, err(_) => { return 40; } }
    match rx.wait_readable(&wctx) { ok(_) => {}, err(_) => { return 41; } }
    var d0: u8[64] = [0; 64];
    var d1: u8[64] = [0; 64];
    var d2: u8[64] = [0; 64];
    var d3: u8[64] = [0; 64];
    var dslots = [
        RecvSlot::new(&mut d0[..]),
        RecvSlot::new(&mut d1[..]),
        RecvSlot::new(&mut d2[..]),
        RecvSlot::new(&mut d3[..]),
    ];
    let dres = match rx.recv_batch(&mut dslots[..]) {
        ok(r) => r,
        err(_) => { return 42; },
    };
    if (dres.count != 1 || dslots[0].len != 3 || dslots[0].buf[0] != 1) { return 43; }

    // 4. Multicast options + TTL validation + loopback join/leave guard
    match rx.set_multicast_loop_v4(true) { ok() => {}, err(_) => { return 50; } }
    match rx.set_multicast_ttl_v4(1) { ok() => {}, err(_) => { return 51; } }
    match rx.set_multicast_ttl_v4(256) {
        ok() => { return 52; },
        err(e) => {
            match e.kind {
                .invalid_input => {},
                _ => { return 53; },
            }
        },
    }
    let grp = Ipv4Addr::new(239, 255, 0, 1);
    let iface = Ipv4Addr::new(127, 0, 0, 1);
    {
        var guard = match rx.join_multicast_v4_guard(grp, iface) {
            ok(g) => move g,
            err(_) => { return 54; },
        };
        match guard.leave() { ok() => {}, err(_) => { return 55; } }
    }
    // Join again and rely on RAII drop to leave cleanly.
    {
        let _g2 = match rx.join_multicast_v4_guard(grp, iface) {
            ok(g) => move g,
            err(_) => { return 56; },
        };
    }
    return 0;
}
"""
        run_agni(agni_exe, "udp_batch_mcast", src)


    def main() -> int:
        if len(sys.argv) < 2:
            print("usage: test_roadmap_m3_s10_net_dns_udp.py <agni_exe>", file=sys.stderr)
            return 2
        agni_exe = sys.argv[1]
        test_dns_cache_and_coalescing(agni_exe)
        test_happy_eyeballs_and_tcp_opts(agni_exe)
        test_udp_recv_batch_and_multicast(agni_exe)
        print("M3-S10 net/dns/udp: ALL PASSED")
        return 0

    class _WrappedScriptTests(unittest.TestCase):
        def test_net_dns_udp(self) -> None:
            _old_argv = sys.argv
            try:
                sys.argv = ['net_dns_udp', str(get_compiler()), str(get_work_dir() / 'net_dns_udp')]
                rc = main()
            finally:
                sys.argv = _old_argv
            if isinstance(rc, int):
                self.assertEqual(rc, 0)

    return [("NetDnsUdpTests", _WrappedScriptTests)]


for _factory in (
    _section_http_core,
    _section_http_async_server,
    _section_pqc_primitives,
    _section_pqc_tls_http,
    _section_pqc_x509_tls_auth,
    _section_protected_secret,
    _section_mtls_revocation,
    _section_keys_pass_aead,
    _section_rsa_ecdsa,
    _section_http_stream,
    _section_net_dns_udp,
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
        selected = ctest_shard.select(all_names, os.environ["AGNI_TEST_SHARD"])
        if not selected:
            return
        args = selected
    unittest.main(argv=[sys.argv[0], *args])


if __name__ == "__main__":
    _run_main()
