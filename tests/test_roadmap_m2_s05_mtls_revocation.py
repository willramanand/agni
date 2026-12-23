"""M2-S05 tests: TLS ClientAuth (mTLS), VerifiedPeer, X.509 Purpose/CRL/OCSP revocation,
OCSP stapling, and TLS 1.3 Exporters / RFC 9266 `tls-exporter` channel binding.
"""

from __future__ import annotations

import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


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


if __name__ == "__main__":
    if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
        os.environ["AGNI_CLI"] = str(Path(sys.argv.pop(1)).resolve(strict=True))
    unittest.main()
