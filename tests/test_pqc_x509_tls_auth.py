"""Stage 4 PQC X.509 & TLS peer authentication tests (V12):
ML-DSA-44/65/87 CSRs, self-signed certs, CA/mixed chains, OpenSSL 3.6.0 cross-verification,
legacy String-key rejection, tls_server_end_point failure, and TLS 1.3
PeerSignaturePolicy::require_ml_dsa (+ combined require_hybrid).
"""

from __future__ import annotations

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


ROOT = Path(__file__).resolve().parents[1]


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


COMPILER = _resolve_compiler()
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


if __name__ == "__main__":
    unittest.main()
