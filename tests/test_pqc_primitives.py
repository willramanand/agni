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
    agni = Path(sys.argv[1]).resolve()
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


if __name__ == "__main__":
    sys.exit(main())
