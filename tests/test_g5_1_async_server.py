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
import std::http::server as http_server;
import std::http::websocket;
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
    var rev = ArrayList<u8>.new();
    while (len > 0) {
        len -= 1;
        rev.push(buf[len]);
    }
    dst.push_str(String.from_utf8_lossy(rev.as_slice()).view());
}

fn make_url(scheme: StringView, port: u16, path: StringView): String {
    var out = String.from(scheme);
    out.push_str("://127.0.0.1:");
    push_u16(&mut out, port);
    out.push_str(path);
    return move out;
}

fn bind_loopback(): (tcp::TcpListener, u16) {
    match tcp::TcpListener.bind(SocketAddr.v4(127, 0, 0, 1, 0)) {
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
    match tls::Identity.self_signed(&hosts[..], Duration.from_secs(3600)) {
        ok(ident) => {
            let pin = ident.cert_hash();
            match tls::ServerConfig.new(move ident).with_alpn(alpns) {
                ok(scfg) => {
                    match tls::ServerContext.new(move scfg) {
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

struct AppHandler impl http::AsyncHandler {
    req_count: sync::AtomicShared<Atomic<usize>>;
    conn_opened: sync::AtomicShared<Atomic<usize>>;
    conn_closed: sync::AtomicShared<Atomic<usize>>;
    server_limits: http::ServerLimits;
}

async fn AppHandler.handle(self: &Self, ex: &mut http::Exchange): http::Response {
    discard self.req_count.get().fetch_add_wrapping(1);
    let path = (*ex).req.uri.path.view();
    if (path == "/hello") {
        if ((*ex).req.scheme != .http || (*ex).req.is_secure) {
            return http::Response.text(500, "bad-plain-h1-scheme");
        }
        return http::Response.text(200, "hello-async");
    }
    if (path == "/proto") {
        if ((*ex).req.scheme != .https || !(*ex).req.is_secure) {
            return http::Response.text(500, "bad-tls-scheme");
        }
        if ((*ex).req.version_major == 2) {
            return http::Response.text(200, "h2");
        }
        return http::Response.text(200, "h1");
    }
    if (path == "/echo") {
        var reader = match (*ex).async_body() {
            ok(r) => move r,
            err(e) => {
                return http::Response.problem(400, "Bad Request", e.description());
            },
        };
        var out = ArrayList<u8>.new();
        var tmp = ArrayList<u8>.new();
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
                    return http::Response.problem(400, "Bad Request", e.description());
                },
            }
        }
        return http::Response.bytes(200, "application/octet-stream", move out);
    }
    if (path == "/redir") {
        var r = http::Response.text(302, "");
        discard r.headers.set("Location", "/final");
        return move r;
    }
    if (path == "/final") {
        return http::Response.text(200, "final-ok");
    }
    if (path == "/slow") {
        discard await timer::sleep(Duration.from_millis(800));
        return http::Response.text(200, "slow-done");
    }
    return http::Response.text(404, "missing");
}

fn AppHandler.limits(self: &Self): http::ServerLimits {
    return self.server_limits;
}

fn AppHandler.has_server_events(self: &Self): bool {
    return true;
}

fn AppHandler.emit_server_event(self: &Self, event: &http::ServerEvent) {
    match (*event).kind {
        .conn_opened => { discard self.conn_opened.get().fetch_add_wrapping(1); },
        .conn_closed => { discard self.conn_closed.get().fetch_add_wrapping(1); },
        _ => {},
    }
}

@task::local
async fn h1_client_suite(port: u16): bool {
    let cli = match http::AsyncClient.new() {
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
    let cli_shared = sync::AtomicShared.new(move cli);
    var grp = Group<BoxedOp<Result<http::ClientResponse, http::HttpError>>>.new(8);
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
    let cs = CancelSource.new();
    let slow_ctx = cs.context().with_timeout(Duration.from_millis(60));
    let t0 = Instant.now();
    var saw_cancel = false;
    let u_slow = make_url("http", port, "/slow");
    match await cli_shared.get().get_ctx(&slow_ctx, u_slow.view()) {
        ok(_) => {},
        err(e) => {
            saw_cancel = e.kind == .cancelled || e.kind == .timeout;
        },
    }
    return saw_cancel && t0.elapsed() < Duration.from_millis(500);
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
    let count = sync::AtomicShared.new(Atomic<usize>.new(0));
    let opened = sync::AtomicShared.new(Atomic<usize>.new(0));
    let closed = sync::AtomicShared.new(Atomic<usize>.new(0));
    var lim = http::ServerLimits.default();
    lim.workers = 2;
    let app = sync::AtomicShared.new(
        AppHandler {
            req_count: count.clone(),
            conn_opened: opened.clone(),
            conn_closed: closed.clone(),
            server_limits: lim,
        }
    );
    let stop = CancelSource.new();
    let sctx = stop.context();
    let app_srv = app.clone();
    let th = thread::start(
        fn [move app_srv, move lst, move sctx](): bool {
            return http_server::serve_async_with_drain(&app_srv, &lst, &sctx, Duration.from_secs(2));
        }
    );

    var r_opt: OsReactor? = null;
    match OsReactor.new() {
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
    var cfg_h2 = http::ClientConfig.default();
    cfg_h2.allow_http2 = true;
    let tls_h2 = tls::ClientConfig.new(tls::Trust.pinned_one(pin));
    let cli_h2 = match http::AsyncClient.with_tls(cfg_h2, move tls_h2) {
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
    let h2_shared = sync::AtomicShared.new(move cli_h2);
    var h2_grp = Group<BoxedOp<bool>>.new(8);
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
    var cfg_h1 = http::ClientConfig.default();
    cfg_h1.allow_http2 = false;
    let tls_h1 = tls::ClientConfig.new(tls::Trust.pinned_one(pin));
    let cli_h1 = match http::AsyncClient.with_tls(cfg_h1, move tls_h1) {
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
    let sctx = sync::AtomicShared.new(move sctx_raw);
    let count = sync::AtomicShared.new(Atomic<usize>.new(0));
    let opened = sync::AtomicShared.new(Atomic<usize>.new(0));
    let closed = sync::AtomicShared.new(Atomic<usize>.new(0));
    var lim = http::ServerLimits.default();
    lim.workers = 2;
    let app = sync::AtomicShared.new(
        AppHandler {
            req_count: count.clone(),
            conn_opened: opened.clone(),
            conn_closed: closed.clone(),
            server_limits: lim,
        }
    );
    let stop = CancelSource.new();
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
                Duration.from_secs(2)
            );
        }
    );

    var r_opt: OsReactor? = null;
    match OsReactor.new() {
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

struct AsyncWsEchoHandler impl http::AsyncHandler {
    entered: sync::AtomicShared<Atomic<bool>>;
    expect_tls: bool;
    server_limits: http::ServerLimits;
}

async fn AsyncWsEchoHandler.handle(self: &Self, ex: &mut http::Exchange): http::Response {
    if ((*ex).req.uri.path.view() == "/deny") {
        return http::Response.text(403, "origin-denied");
    }
    var ws = match await (*ex).upgrade_ws(websocket::WsServerConfig.new()) {
        ok(w) => move w,
        err(e) => {
            return http::Response.problem(400, "Bad Request", e.description());
        },
    };
    assert((*ex).req.is_secure == self.expect_tls, "ws req.is_secure");
    assert(
        (*ex).req.scheme == if (self.expect_tls) { http::Scheme.wss } else { http::Scheme.ws },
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
                    var reply = String.from("pong:");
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
        Duration.from_secs(2),
        move close_op
    );
    return http::Response.text(200, "");
}

fn AsyncWsEchoHandler.limits(self: &Self): http::ServerLimits {
    return self.server_limits;
}

fn AsyncWsEchoHandler.has_server_events(self: &Self): bool {
    return false;
}

fn AsyncWsEchoHandler.emit_server_event(self: &Self, _event: &http::ServerEvent) {}

fn run_ws_1001_case(use_tls: bool, alpn_mode: websocket::WsAlpnMode) {
    let (lst, port) = bind_loopback();
    let entered = sync::AtomicShared.new(Atomic<bool>.new(false));
    var lim = http::ServerLimits.default();
    lim.workers = 2;
    let app = sync::AtomicShared.new(
        AsyncWsEchoHandler {
            entered: entered.clone(),
            expect_tls: use_tls,
            server_limits: lim,
        }
    );
    let stop = CancelSource.new();
    let tok = stop.context();

    var pin: u8[32] = [0; 32];
    var sctx_opt: sync::AtomicShared<tls::ServerContext>? = null;
    if (use_tls) {
        let alpns: StringView[2] = ["h2", "http/1.1"];
        let (sc, p_hash) = make_tls_pair(&alpns[..]);
        pin = p_hash;
        sctx_opt = sync::AtomicShared.new(move sc);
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
                    Duration.from_secs(3)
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
                    Duration.from_secs(3)
                );
            }
        )
    };

    let cctx = Context.none().with_timeout(Duration.from_secs(5));
    let ccfg = if (use_tls) {
        websocket::WsClientConfig.new()
            .with_alpn(alpn_mode)
            .with_tls_config(tls::ClientConfig.new(tls::Trust.pinned_one(pin)))
    } else {
        websocket::WsClientConfig.new().with_alpn(alpn_mode)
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
        thread::sleep(Duration.from_millis(2));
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
        let deny_cfg = websocket::WsClientConfig.new()
            .with_alpn(alpn_mode)
            .with_tls_config(tls::ClientConfig.new(tls::Trust.pinned_one(pin)));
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

fn main(): i32 {
    test_async_h1_client_redirects_cancel();
    test_async_tls_h1_and_h2_client();
    test_g3_5_async_ws_graceful_1001_h1_tls_h2();
    return 0;
}
'''


class G51AsyncServerTests(unittest.TestCase):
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
                    run = subprocess.run([str(exe)], cwd=root, env=env, capture_output=True, text=True, timeout=45)
                    self.assertEqual(run.returncode, 0, (mode_name, run.stdout, run.stderr))


if __name__ == "__main__":
    unittest.main()
