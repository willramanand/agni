"""End-to-end and OpenSSL 3.6.0 interop tests for M2-S06:
- Uniform key interchange (SPKI + PKCS#8 + PBES2 ENCRYPTED PRIVATE KEY + spki_sha256)
  across Ed25519, X25519, ML-KEM-768, and ML-DSA-65
- std::crypto::password PasswordPolicy / needs_rehash / verify_with_policy / verify_with_policy_in
- std::crypto::aead Key::seal_random / Key::open_prefixed

Usage: python tests/test_roadmap_m2_s06_keys_pass_aead.py <path/to/agni>
"""
from __future__ import annotations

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
    agni = Path(sys.argv[1]).resolve()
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


if __name__ == "__main__":
    raise SystemExit(main())
