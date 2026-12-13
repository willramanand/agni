"""G5.1 Phase 1 + G3.5 verification tests (debug + release):
1. G3.5 cancel-safe async read (`async_tcp::read` + `shield_for`) & sync H1 plain/TLS WS close(1001) preserving write half.
2. Sans-IO HTTP/1.1 (`std::http::core::h1`: incremental feed, chunked, pipelining, client/server encoders).
3. Sans-IO HTTP/2 (`std::http::core::h2`: loopback nghttp2 client<->server request/streaming/GOAWAY/anti-spoof).
4. Sans-IO WebSocket (`std::http::core::ws`: fragmented UTF-8 split across frames, masking, Close(1001)).
5. `task::spawn_local` on `LocalExecutor` + `OsReactor` (borrow-safe local child + inline fallback + drop cancel).
"""

from __future__ import annotations

import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
REPO = HERE.parent
EXE = ".exe" if os.name == "nt" else ""


def find_clynxc() -> Path:
    if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
        cand = Path(sys.argv[1])
        if cand.is_file():
            sys.argv.pop(1)
            return cand.resolve()
    env_val = os.environ.get("CRUX_BIN", "").strip()
    if env_val and Path(env_val).is_file():
        return Path(env_val).resolve()
    for d in ("build-release", "build", "build-debug"):
        cand = REPO / d / f"clynxc{EXE}"
        if cand.is_file():
            return cand.resolve()
    raise RuntimeError("clynxc binary not found")


CLYNXC = find_clynxc()


def find_vendor_stage() -> Path | None:
    cands = [
        CLYNXC.parent / "vendor-stage",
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
    var out = ArrayList<u8>.new();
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
    let limits = http::ServerLimits.default();
    var srv = http_core::H1ServerCore.new(limits);

    var req_hdrs = http::Headers.new();
    match req_hdrs.append("X-Trace", "abc-123") {
        ok() => {},
        err(_) => { assert(false, "append req header"); },
    }

    var wire_req = ArrayList<u8>.new();
    match http_core::encode_request_head(
        &mut wire_req,
        .post,
        "/submit?k=1",
        "example.test",
        &req_hdrs,
        null,
        true,
        true
    ) {
        ok() => {},
        err(_) => { assert(false, "encode_request_head"); },
    }
    http_core::encode_chunk_frame(&mut wire_req, "hello ".bytes());
    http_core::encode_chunk_frame(&mut wire_req, "world!".bytes());
    http_core::encode_chunk_end(&mut wire_req);

    // Append a second pipelined GET request immediately behind the first body.
    var get_hdrs = http::Headers.new();
    match http_core::encode_request_head(
        &mut wire_req,
        .get,
        "/next",
        "example.test",
        &get_hdrs,
        null,
        false,
        false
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

    var body = ArrayList<u8>.new();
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
    assert(slice::eq<u8>(body.as_slice(), "hello world!".bytes()), "h1 chunked body mismatch");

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
    var resp_hdrs = http::Headers.new();
    match resp_hdrs.append("Content-Type", "text/plain") {
        ok() => {},
        err(_) => { assert(false, "append resp hdr"); },
    }
    var wire_resp = ArrayList<u8>.new();
    match http_core::encode_response_head(
        &mut wire_resp,
        http::Status.created(),
        &resp_hdrs,
        null,
        true,
        true
    ) {
        ok() => {},
        err(_) => { assert(false, "encode_response_head"); },
    }
    http_core::encode_chunk_frame(&mut wire_resp, "ok-chunk".bytes());
    http_core::encode_chunk_end(&mut wire_resp);

    var cli = http_core::H1ClientCore.new(limits.max_header_bytes, limits.max_header_count, limits.max_body_bytes);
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
    var rbody = ArrayList<u8>.new();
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
    assert(slice::eq<u8>(rbody.as_slice(), "ok-chunk".bytes()), "client chunk body mismatch");

    // Verify encode_request_head rejects CRLF / space request splitting in target & host.
    let empty_hdrs = http::Headers.new();
    var bad_req = ArrayList<u8>.new();
    match http_core::encode_request_head(&mut bad_req, .get, "/bad path", "example.com", &empty_hdrs, null, false, true) {
        ok() => { assert(false, "target space must fail"); },
        err(_) => {},
    }
    match http_core::encode_request_head(&mut bad_req, .get, "/x\r\nInjected: 1", "example.com", &empty_hdrs, null, false, true) {
        ok() => { assert(false, "target CRLF must fail"); },
        err(_) => {},
    }
    match http_core::encode_request_head(&mut bad_req, .get, "/", "bad host", &empty_hdrs, null, false, true) {
        ok() => { assert(false, "host space must fail"); },
        err(_) => {},
    }
    match http_core::encode_request_head(&mut bad_req, .get, "/", "bad\r\nhost", &empty_hdrs, null, false, true) {
        ok() => { assert(false, "host CRLF must fail"); },
        err(_) => {},
    }

    // Verify HEAD response with Content-Length completes with has_body=false and clean finish_eof().
    var head_cli = http_core::H1ClientCore.new(16384, 64, 65536);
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
    var upg_cli = http_core::H1ClientCore.new(16384, 64, 65536);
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
    var srv = match http_core::H2SessionCore.server(http_core::H2Config.default(true)) {
        ok(s) => move s,
        err(_) => { assert(false, "H2SessionCore.server"); return; },
    };
    var cli = match http_core::H2SessionCore.client(http_core::H2Config.default(true)) {
        ok(c) => move c,
        err(_) => { assert(false, "H2SessionCore.client"); return; },
    };

    // Exchange connection prefaces & SETTINGS.
    discard pump_h2_wire(&mut cli, &mut srv);
    discard pump_h2_wire(&mut srv, &mut cli);
    discard pump_h2_wire(&mut cli, &mut srv);

    // Submit a streaming POST request from client -> server.
    var req_h = http::Headers.new();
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

    var rx_body = ArrayList<u8>.new();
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
    assert(slice::eq<u8>(rx_body.as_slice(), "hello-h2".bytes()), "h2 body mismatch");

    // Server streams response back.
    var resp_h = http::Headers.new();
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
    var cbody = ArrayList<u8>.new();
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
    assert(cend && slice::eq<u8>(cbody.as_slice(), "ok-done".bytes()), "h2 resp body mismatch");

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
    var h2c_srv = match http_core::H2SessionCore.server(http_core::H2Config.default(false)) {
        ok(s) => move s,
        err(_) => { assert(false, "h2c server"); return; },
    };
    var h2c_cli = match http_core::H2SessionCore.client(http_core::H2Config.default(false)) {
        ok(c) => move c,
        err(_) => { assert(false, "h2c client"); return; },
    };
    discard pump_h2_wire(&mut h2c_cli, &mut h2c_srv);
    discard pump_h2_wire(&mut h2c_srv, &mut h2c_cli);
    discard pump_h2_wire(&mut h2c_cli, &mut h2c_srv);
    let empty_h = http::Headers.new();
    discard h2c_cli.submit_request("GET", "https", "example.test", "/", &empty_h, "".bytes(), true);
    discard pump_h2_wire(&mut h2c_cli, &mut h2c_srv);
    if let bad_h = h2c_srv.pop_head() {
        assert(bad_h.err_status == 400, "cleartext h2c rejects https :scheme");
    } else {
        assert(false, "expected invalid scheme event");
    }

    // Large streaming StreamTx (> 80 KiB queued) exercises StreamTx.buf compaction across chunks.
    var big_srv = match http_core::H2SessionCore.server(http_core::H2Config.default(true)) {
        ok(s) => move s,
        err(_) => { assert(false, "big h2 server"); return; },
    };
    var big_cli = match http_core::H2SessionCore.client(http_core::H2Config.default(true)) {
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
    var chunk = ArrayList<u8>.new();
    var ci: usize = 0;
    while (ci < 24576) {
        chunk.push((ci & 0x7f) as u8);
        ci += 1;
    }
    var big_ok_hdr = http::Headers.new();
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
    var srv_no_frag = http_core::WsConnCore.with_limits(.server, 65536, 16, 0);
    var nf_wire = ArrayList<u8>.new();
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
    var srv_small = http_core::WsConnCore.with_limits(.server, 65536, 4, 4);
    var ov_wire = ArrayList<u8>.new();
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

    var cli = http_core::WsConnCore.new(.client);
    var srv = http_core::WsConnCore.new(.server);
    let mask: u8[4] = [0x12, 0x34, 0x56, 0x78];

    // Manually build a masked fragmented UTF-8 text message splitting 4-byte '🚀' (F0 9F 9A 80) across two frames.
    var wire = ArrayList<u8>.new();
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
                                assert(slice::eq<u8>(payload.as_slice(), "p".bytes()), "ws ping");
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
    discard await timer::sleep(Duration.from_millis(500));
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
    var g = Group<erased::BoxedOp<i32>>.new(2);
    assert(await g.spawn(erased::boxed(bump_borrowed(&mut local_val, 32))), "Group.spawn");
    let v2 = (await g.next()) ?? 0;
    let _u = await (move g).close();
    return v1 + v2;
}

fn test_spawn_local() {
    // Runs on LocalExecutor (linked via Cx.spawner).
    let early_flag = sync::AtomicShared.new(Atomic<bool>.new(false));
    var reactor = match OsReactor.new() {
        ok(r) => move r,
        err(_) => { assert(false, "OsReactor.new"); return; },
    };
    var exec = LocalExecutor.new(16);
    var slot = Task.new(run_spawn_local_check(early_flag.clone()));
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
    let early2 = sync::AtomicShared.new(Atomic<bool>.new(false));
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
    match await task::timeout(Duration.from_millis(20), read_into_cancel_flag(&mut srv)) {
        ok(inner_cancelled) => {
            saw_cancel = inner_cancelled;
        },
        err(e) => {
            saw_cancel = io_is_timed_out_or_cancelled(e.kind);
        },
    }
    assert(saw_cancel, "async read stopped on timeout/cancel");
    match await task::shield_for(
        Duration.from_secs(2),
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
    var out = ArrayList<u8>.new();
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
    var listener = match async_tcp::AsyncTcpListener.bind(SocketAddr.v4(127, 0, 0, 1, 0)) {
        ok(l) => move l,
        err(_) => { assert(false, "AsyncTcpListener.bind"); return false; },
    };
    let addr = match listener.local_addr() {
        ok(a) => a,
        err(_) => { assert(false, "local_addr"); return false; },
    };
    let ctx = Context.timeout(Duration.from_secs(5));
    let cli_task = await task::spawn_local(async_tcp::AsyncTcpStream.connect(&ctx, addr));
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
    assert(slice::eq<u8>(peer_bytes.as_slice(), "CLOSE1001".bytes()), "peer read Close1001 after cancel");
    return wrote_ok;
}

fn test_g3_5_async_read_cancel_preserves_write_half() {
    var reactor = match OsReactor.new() {
        ok(r) => move r,
        err(_) => { assert(false, "OsReactor.new g3_5"); return; },
    };
    var exec = LocalExecutor.new(16);
    var slot = Task.new(drive_async_read_cancel_half_close());
    assert(exec.spawn_in(&mut slot), "spawn_in g3_5");
    match reactor.run_local(&mut exec) {
        ok() => {},
        err(_) => { assert(false, "run_local g3_5"); },
    }
    assert((slot.take() ?? false), "drive_async_read_cancel_half_close completed");
}

fn test_g3_5_sync_h1_ws_close_1001() {
    let lst = match tcp::TcpListener.bind(SocketAddr.v4(127, 0, 0, 1, 0)) {
        ok(l) => move l,
        err(_) => { assert(false, "sync ws bind"); return; },
    };
    let addr = match lst.local_addr() {
        ok(a) => a,
        err(_) => { assert(false, "sync ws local_addr"); return; },
    };

    let entered = sync::AtomicShared.new(Atomic<bool>.new(false));
    let en = entered.clone();
    let srv = http::Server.new(
        fn [move en](ex: &mut http::Exchange): http::Response {
            let e_i = en.clone();
            return websocket::upgrade_or_reject(
                &(*ex).req,
                websocket::WsServerConfig.new(),
                fn [move e_i](ws: &mut websocket::WebSocket, sc: &Context) {
                    e_i.get().store_explicit(true, .release);
                    match (*ws).read_message(sc) {
                        ok(_) => {},
                        err(e) => {
                            if (e.kind == .cancelled) {
                                // G3.5: H1 write half must remain open to send Close(1001).
                                let c_ctx = Context.timeout(Duration.from_secs(2));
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
    let sa = sync::AtomicShared.new(move srv);
    let stop = CancelSource.new();
    let tok = stop.context();
    let th = thread::start(
        fn [move sa, move lst, move tok](): bool {
            return http::Server.serve_with_drain(&sa, &lst, &tok, Duration.from_secs(3));
        }
    );

    var url = String.from("ws://127.0.0.1:");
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

    let cctx = Context.timeout(Duration.from_secs(5));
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
        thread::sleep(Duration.from_millis(2));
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
    let lst = match tcp::TcpListener.bind(SocketAddr.v4(127, 0, 0, 1, 0)) {
        ok(l) => move l,
        err(_) => { assert(false, "tls ws bind"); return; },
    };
    let addr = match lst.local_addr() {
        ok(a) => a,
        err(_) => { assert(false, "tls ws local_addr"); return; },
    };
    let hosts: StringView[2] = ["127.0.0.1", "localhost"];
    let ident = match tls::Identity.self_signed(&hosts[..], Duration.from_secs(3600)) {
        ok(i) => move i,
        err(_) => { assert(false, "tls self_signed"); return; },
    };
    let pin = ident.cert_hash();
    let alpns: StringView[1] = ["http/1.1"];
    let scfg = match tls::ServerConfig.new(move ident).with_alpn(&alpns[..]) {
        ok(c) => move c,
        err(_) => { assert(false, "tls ServerConfig"); return; },
    };
    let sctx = match tls::ServerContext.new(move scfg) {
        ok(s) => sync::AtomicShared.new(move s),
        err(_) => { assert(false, "tls ServerContext"); return; },
    };

    let entered = sync::AtomicShared.new(Atomic<bool>.new(false));
    let en = entered.clone();
    let srv = http::Server.new(
        fn [move en](ex: &mut http::Exchange): http::Response {
            let e_i = en.clone();
            return websocket::upgrade_or_reject(
                &(*ex).req,
                websocket::WsServerConfig.new(),
                fn [move e_i](ws: &mut websocket::WebSocket, sc: &Context) {
                    e_i.get().store_explicit(true, .release);
                    match (*ws).read_message(sc) {
                        ok(_) => {},
                        err(e) => {
                            if (e.kind == .cancelled) {
                                // G3.5: H1 TLS write half remains intact to encrypt Close(1001).
                                let c_ctx = Context.timeout(Duration.from_secs(2));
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
    let sa = sync::AtomicShared.new(move srv);
    let stop = CancelSource.new();
    let tok = stop.context();
    let th = thread::start(
        fn [move sa, move lst, move sctx, move tok](): bool {
            return http::Server.serve_tls_with_drain(&sa, &lst, &sctx, &tok, Duration.from_secs(3));
        }
    );

    var url = String.from("wss://127.0.0.1:");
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

    let cctx = Context.timeout(Duration.from_secs(5));
    let ccfg = websocket::WsClientConfig.new()
        .with_alpn(.http1_only)
        .with_tls_config(tls::ClientConfig.new(tls::Trust.pinned_one(pin)));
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
        thread::sleep(Duration.from_millis(2));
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
            src = root / "main.cx"
            src.write_text(SRC, encoding="utf-8")

            env = os.environ.copy()
            env["CRUX_STDLIB_DIR"] = str(REPO / "stdlib")
            env["CLYNX_STD_CACHE"] = str(root / "std-cache")
            env["CLYNX_DAEMON"] = "off"
            env["CLYNX_COLOR"] = "never"
            if vs := find_vendor_stage():
                env.setdefault("CRUX_INTERNAL_VENDOR_ROOT", str(vs))

            for mode_name, extra_flags in (("debug", []), ("release", ["--release"])):
                with self.subTest(mode=mode_name):
                    exe = root / f"main_{mode_name}{EXE}"
                    cache = root / f"cache_{mode_name}"
                    cmd = [
                        str(CLYNXC),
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


if __name__ == "__main__":
    unittest.main()
