"""End-to-end and OpenSSL 3.6.0 interop tests for M2-S07 classical asymmetric crypto:
std::crypto::rsa (RSA-PSS, PKCS#1v1.5, OAEP, SPKI/PKCS#8) and std::crypto::ecdsa
(P-256 signing & P-384 sign/verify/interchange).

Usage: python tests/test_roadmap_m2_s07_rsa_ecdsa.py <path/to/agni>
"""
from __future__ import annotations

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
    agni = Path(sys.argv[1]).resolve()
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


if __name__ == "__main__":
    raise SystemExit(main())
