"""Stage 3 PQC TLS tests: policy decision table, sync/async loopback, OpenSSL 3.6.0 interop, HTTP/WS strict checks."""

from __future__ import annotations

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


ROOT = Path(__file__).resolve().parents[1]
STD_ROOT = ROOT / "stdlib"


def _resolve_compiler() -> Path:
    if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
        candidate = Path(sys.argv.pop(1)).resolve(strict=True)
        if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
            sys.argv.pop(1)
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


COMPILER = _resolve_compiler()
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


if __name__ == "__main__":
    unittest.main()
