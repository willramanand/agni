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


if __name__ == "__main__":
    raise SystemExit(main())
