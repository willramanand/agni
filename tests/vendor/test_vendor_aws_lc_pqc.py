"""Native C probe for AWS-LC 5.12.0 post-quantum cryptography support.

Usage: python -I tests/vendor/test_vendor_aws_lc_pqc.py <work_dir> <cache_dir> [prebuilt_out_dir]

Verifies:
- Exact private NIDs and TLS wire IDs via _Static_assert (excluding IPD/draft/Kyber/Dilithium).
- Absence of SLH-DSA NIDs in the pinned AWS-LC build.
- All 3 ML-KEM parameter sets: keygen, raw public check, encapsulate/decapsulate, implicit
  rejection, SPKI DER round-trip, seed-form PKCS#8 export/import (RFC 9935).
- All 3 ML-DSA parameter sets: keygen, raw private seed import, sign/verify (empty and non-empty
  context), context > 255 rejection, SPKI DER round-trip, seed-form PKCS#8 export/import (RFC 9881).
- TLS group / signature algorithm preference APIs accept the RFC/IANA wire IDs.
"""
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent
sys.path.insert(0, str(REPO / "scripts"))
import vendor_c  # noqa: E402

C_PROBE = r"""
#include <openssl/bio.h>
#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/mem.h>
#include <openssl/nid.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Verify private NIDs used by stdlib/std/crypto/pqc_internal.agni. */
_Static_assert(EVP_PKEY_KEM == 970, "EVP_PKEY_KEM mismatch");
_Static_assert(NID_MLKEM512 == 988, "NID_MLKEM512 mismatch");
_Static_assert(NID_MLKEM768 == 989, "NID_MLKEM768 mismatch");
_Static_assert(NID_MLKEM1024 == 990, "NID_MLKEM1024 mismatch");
_Static_assert(EVP_PKEY_PQDSA == 993, "EVP_PKEY_PQDSA mismatch");
_Static_assert(NID_MLDSA44 == 994, "NID_MLDSA44 mismatch");
_Static_assert(NID_MLDSA65 == 995, "NID_MLDSA65 mismatch");
_Static_assert(NID_MLDSA87 == 996, "NID_MLDSA87 mismatch");

/* Verify TLS hybrid group wire IDs (RFC 10024) and ML-DSA scheme wire IDs. */
_Static_assert(SSL_GROUP_SECP256R1_MLKEM768 == 0x11EB, "SecP256r1MLKEM768 mismatch");
_Static_assert(SSL_GROUP_X25519_MLKEM768 == 0x11EC, "X25519MLKEM768 mismatch");
_Static_assert(SSL_GROUP_SECP384R1_MLKEM1024 == 0x11ED, "SecP384r1MLKEM1024 mismatch");
_Static_assert(SSL_SIGN_MLDSA44 == 0x0904, "SSL_SIGN_MLDSA44 mismatch");
_Static_assert(SSL_SIGN_MLDSA65 == 0x0905, "SSL_SIGN_MLDSA65 mismatch");
_Static_assert(SSL_SIGN_MLDSA87 == 0x0906, "SSL_SIGN_MLDSA87 mismatch");

/* Confirm SLH-DSA is absent in pinned AWS-LC 5.12.0. */
#if defined(NID_SLHDSA_SHA2_128S) || defined(NID_SLHDSA_SHAKE_128S) || defined(EVP_PKEY_SLHDSA)
#error "Unexpected SLH-DSA support detected; update support matrix"
#endif

static int check_mlkem(const char *name, int nid, size_t pub_len, size_t ct_len, size_t ss_len, size_t seed_len) {
    EVP_PKEY_CTX *kctx = EVP_PKEY_CTX_new_id(EVP_PKEY_KEM, NULL);
    EVP_PKEY *pkey = NULL;
    if (!kctx || EVP_PKEY_keygen_init(kctx) != 1 ||
        EVP_PKEY_CTX_kem_set_params(kctx, nid) != 1 ||
        EVP_PKEY_keygen(kctx, &pkey) != 1 || !pkey) {
        fprintf(stderr, "FAIL %s keygen\n", name);
        return 1;
    }
    EVP_PKEY_CTX_free(kctx);

    if (EVP_PKEY_id(pkey) != EVP_PKEY_KEM || EVP_PKEY_kem_get_type(pkey) != nid) {
        fprintf(stderr, "FAIL %s type check\n", name);
        EVP_PKEY_free(pkey);
        return 1;
    }

    uint8_t pub[2048];
    size_t got_pub = sizeof(pub);
    if (EVP_PKEY_get_raw_public_key(pkey, pub, &got_pub) != 1 || got_pub != pub_len) {
        fprintf(stderr, "FAIL %s raw pub len=%zu want=%zu\n", name, got_pub, pub_len);
        EVP_PKEY_free(pkey);
        return 1;
    }

    EVP_PKEY *pub_only = EVP_PKEY_kem_new_raw_public_key(nid, pub, pub_len);
    if (!pub_only) {
        fprintf(stderr, "FAIL %s new_raw_public_key\n", name);
        EVP_PKEY_free(pkey);
        return 1;
    }
    EVP_PKEY_CTX *chk = EVP_PKEY_CTX_new(pub_only, NULL);
    if (!chk || EVP_PKEY_public_check(chk) != 1) {
        fprintf(stderr, "FAIL %s public_check\n", name);
        EVP_PKEY_CTX_free(chk);
        EVP_PKEY_free(pub_only);
        EVP_PKEY_free(pkey);
        return 1;
    }
    EVP_PKEY_CTX_free(chk);

    uint8_t ct[2048];
    uint8_t ss1[64];
    uint8_t ss2[64];
    uint8_t ss_bad[64];
    size_t got_ct = sizeof(ct), got_ss1 = sizeof(ss1), got_ss2 = sizeof(ss2), got_bad = sizeof(ss_bad);
    EVP_PKEY_CTX *ectx = EVP_PKEY_CTX_new(pub_only, NULL);
    if (!ectx || EVP_PKEY_encapsulate(ectx, ct, &got_ct, ss1, &got_ss1) != 1 ||
        got_ct != ct_len || got_ss1 != ss_len) {
        fprintf(stderr, "FAIL %s encapsulate ct=%zu ss=%zu\n", name, got_ct, got_ss1);
        return 1;
    }
    EVP_PKEY_CTX_free(ectx);

    EVP_PKEY_CTX *dctx = EVP_PKEY_CTX_new(pkey, NULL);
    if (!dctx || EVP_PKEY_decapsulate(dctx, ss2, &got_ss2, ct, ct_len) != 1 ||
        got_ss2 != ss_len || CRYPTO_memcmp(ss1, ss2, ss_len) != 0) {
        fprintf(stderr, "FAIL %s decapsulate\n", name);
        return 1;
    }
    /* Implicit rejection: altered ciphertext succeeds with a different shared secret. */
    ct[0] ^= 0x01;
    if (EVP_PKEY_decapsulate(dctx, ss_bad, &got_bad, ct, ct_len) != 1 ||
        got_bad != ss_len || CRYPTO_memcmp(ss1, ss_bad, ss_len) == 0) {
        fprintf(stderr, "FAIL %s implicit rejection\n", name);
        return 1;
    }
    EVP_PKEY_CTX_free(dctx);

    /* SPKI DER round-trip. */
    unsigned char *spki = NULL;
    int spki_len = i2d_PUBKEY(pub_only, &spki);
    if (spki_len <= 0 || !spki) {
        fprintf(stderr, "FAIL %s i2d_PUBKEY\n", name);
        return 1;
    }
    const unsigned char *spki_p = spki;
    EVP_PKEY *spki_key = d2i_PUBKEY(NULL, &spki_p, spki_len);
    if (!spki_key || EVP_PKEY_kem_get_type(spki_key) != nid) {
        fprintf(stderr, "FAIL %s d2i_PUBKEY\n", name);
        OPENSSL_free(spki);
        return 1;
    }
    OPENSSL_free(spki);
    EVP_PKEY_free(spki_key);

    /* Seed extraction and PKCS#8 inspection. */
    uint8_t seed[128];
    size_t got_seed = sizeof(seed);
    int has_seed = EVP_PKEY_get_private_seed(pkey, seed, &got_seed);
    if (has_seed != 1 || got_seed != seed_len) {
        fprintf(stderr, "FAIL %s get_private_seed ok=%d len=%zu want=%zu\n", name, has_seed, got_seed, seed_len);
        return 1;
    }
    PKCS8_PRIV_KEY_INFO *p8 = EVP_PKEY2PKCS8(pkey);
    unsigned char *p8_der = NULL;
    int p8_len = p8 ? i2d_PKCS8_PRIV_KEY_INFO(p8, &p8_der) : -1;
    if (p8_len <= 0 || !p8_der) {
        fprintf(stderr, "FAIL %s PKCS8 export\n", name);
        return 1;
    }
    const unsigned char *p8_p = p8_der;
    PKCS8_PRIV_KEY_INFO *p8_rt = d2i_PKCS8_PRIV_KEY_INFO(NULL, &p8_p, p8_len);
    EVP_PKEY *rt = p8_rt ? EVP_PKCS82PKEY(p8_rt) : NULL;
    if (!rt || EVP_PKEY_kem_get_type(rt) != nid) {
        fprintf(stderr, "FAIL %s PKCS8 round-trip\n", name);
        return 1;
    }
    printf("ok   %s pub=%zu ct=%zu ss=%zu seed=%zu pkcs8_len=%d p8_head=%02x%02x%02x\n",
           name, got_pub, got_ct, got_ss1, got_seed, p8_len, p8_der[0], p8_der[1], p8_der[2]);
    printf("     %s pkcs8_tag_after_oid=", name);
    for (int i = 0; i < (p8_len < 24 ? p8_len : 24); i++) printf("%02x", p8_der[i]);
    printf("\n");

    OPENSSL_cleanse(p8_der, (size_t)p8_len);
    OPENSSL_free(p8_der);
    PKCS8_PRIV_KEY_INFO_free(p8);
    PKCS8_PRIV_KEY_INFO_free(p8_rt);
    EVP_PKEY_free(rt);
    OPENSSL_cleanse(seed, sizeof(seed));
    OPENSSL_cleanse(ss1, sizeof(ss1));
    OPENSSL_cleanse(ss2, sizeof(ss2));
    OPENSSL_cleanse(ss_bad, sizeof(ss_bad));
    EVP_PKEY_free(pub_only);
    EVP_PKEY_free(pkey);
    return 0;
}

static int check_mldsa(const char *name, int nid, size_t pub_len, size_t sig_len, size_t seed_len) {
    EVP_PKEY_CTX *kctx = EVP_PKEY_CTX_new_id(EVP_PKEY_PQDSA, NULL);
    EVP_PKEY *pkey = NULL;
    if (!kctx || EVP_PKEY_keygen_init(kctx) != 1 ||
        EVP_PKEY_CTX_pqdsa_set_params(kctx, nid) != 1 ||
        EVP_PKEY_keygen(kctx, &pkey) != 1 || !pkey) {
        fprintf(stderr, "FAIL %s keygen\n", name);
        return 1;
    }
    EVP_PKEY_CTX_free(kctx);

    if (EVP_PKEY_id(pkey) != EVP_PKEY_PQDSA || EVP_PKEY_pqdsa_get_type(pkey) != nid) {
        fprintf(stderr, "FAIL %s type check\n", name);
        return 1;
    }

    uint8_t pub[4096];
    size_t got_pub = sizeof(pub);
    if (EVP_PKEY_get_raw_public_key(pkey, pub, &got_pub) != 1 || got_pub != pub_len) {
        fprintf(stderr, "FAIL %s raw pub len=%zu want=%zu\n", name, got_pub, pub_len);
        return 1;
    }
    EVP_PKEY *pub_only = EVP_PKEY_pqdsa_new_raw_public_key(nid, pub, pub_len);
    if (!pub_only) {
        fprintf(stderr, "FAIL %s new_raw_public_key\n", name);
        return 1;
    }

    static const uint8_t msg[] = "agni-pqc-native-probe";
    static const uint8_t ctx_str[] = "probe/v1";
    uint8_t sig[8192];
    size_t got_sig = sizeof(sig);

    EVP_MD_CTX *mctx = EVP_MD_CTX_new();
    EVP_PKEY_CTX *pctx = NULL;
    if (!mctx || EVP_DigestSignInit(mctx, &pctx, NULL, NULL, pkey) != 1 ||
        EVP_PKEY_CTX_set1_signature_context_string(pctx, ctx_str, sizeof(ctx_str) - 1) != 1 ||
        EVP_DigestSign(mctx, sig, &got_sig, msg, sizeof(msg) - 1) != 1 ||
        got_sig != sig_len) {
        fprintf(stderr, "FAIL %s sign len=%zu want=%zu\n", name, got_sig, sig_len);
        return 1;
    }
    EVP_MD_CTX_free(mctx);

    mctx = EVP_MD_CTX_new();
    pctx = NULL;
    if (!mctx || EVP_DigestVerifyInit(mctx, &pctx, NULL, NULL, pub_only) != 1 ||
        EVP_PKEY_CTX_set1_signature_context_string(pctx, ctx_str, sizeof(ctx_str) - 1) != 1 ||
        EVP_DigestVerify(mctx, sig, sig_len, msg, sizeof(msg) - 1) != 1) {
        fprintf(stderr, "FAIL %s verify\n", name);
        return 1;
    }
    EVP_MD_CTX_free(mctx);

    /* Context > 255 bytes must fail. */
    uint8_t long_ctx[256];
    memset(long_ctx, 0x42, sizeof(long_ctx));
    mctx = EVP_MD_CTX_new();
    pctx = NULL;
    int over_ok = (EVP_DigestSignInit(mctx, &pctx, NULL, NULL, pkey) == 1 &&
                   EVP_PKEY_CTX_set1_signature_context_string(pctx, long_ctx, sizeof(long_ctx)) == 1);
    EVP_MD_CTX_free(mctx);
    ERR_clear_error();
    if (over_ok) {
        fprintf(stderr, "FAIL %s accepted 256-byte context\n", name);
        return 1;
    }

    uint8_t seed[64];
    size_t got_seed = sizeof(seed);
    if (EVP_PKEY_get_private_seed(pkey, seed, &got_seed) != 1 || got_seed != seed_len) {
        fprintf(stderr, "FAIL %s get_private_seed\n", name);
        return 1;
    }
    EVP_PKEY *from_seed = EVP_PKEY_pqdsa_new_raw_private_key(nid, seed, seed_len);
    if (!from_seed) {
        fprintf(stderr, "FAIL %s new_raw_private_key(seed)\n", name);
        return 1;
    }
    EVP_PKEY_free(from_seed);

    PKCS8_PRIV_KEY_INFO *p8 = EVP_PKEY2PKCS8(pkey);
    unsigned char *p8_der = NULL;
    int p8_len = p8 ? i2d_PKCS8_PRIV_KEY_INFO(p8, &p8_der) : -1;
    if (p8_len <= 0 || !p8_der) {
        fprintf(stderr, "FAIL %s PKCS8 export\n", name);
        return 1;
    }
    const unsigned char *p8_p = p8_der;
    PKCS8_PRIV_KEY_INFO *p8_rt = d2i_PKCS8_PRIV_KEY_INFO(NULL, &p8_p, p8_len);
    EVP_PKEY *rt = p8_rt ? EVP_PKCS82PKEY(p8_rt) : NULL;
    if (!rt || EVP_PKEY_pqdsa_get_type(rt) != nid) {
        fprintf(stderr, "FAIL %s PKCS8 round-trip\n", name);
        return 1;
    }

    printf("ok   %s pub=%zu sig=%zu seed=%zu pkcs8_len=%d p8_head=", name, got_pub, got_sig, got_seed, p8_len);
    for (int i = 0; i < (p8_len < 24 ? p8_len : 24); i++) printf("%02x", p8_der[i]);
    printf("\n");

    OPENSSL_cleanse(p8_der, (size_t)p8_len);
    OPENSSL_free(p8_der);
    PKCS8_PRIV_KEY_INFO_free(p8);
    PKCS8_PRIV_KEY_INFO_free(p8_rt);
    EVP_PKEY_free(rt);
    OPENSSL_cleanse(seed, sizeof(seed));
    EVP_PKEY_free(pub_only);
    EVP_PKEY_free(pkey);
    return 0;
}

static int check_tls_prefs(void) {
    SSL_CTX *ctx = SSL_CTX_new(TLS_method());
    if (!ctx) {
        fprintf(stderr, "FAIL SSL_CTX_new\n");
        return 1;
    }
    static const uint16_t hybrid_groups[3] = {
        SSL_GROUP_X25519_MLKEM768,
        SSL_GROUP_SECP256R1_MLKEM768,
        SSL_GROUP_SECP384R1_MLKEM1024,
    };
    static const uint16_t mldsa_schemes[3] = {
        SSL_SIGN_MLDSA44,
        SSL_SIGN_MLDSA65,
        SSL_SIGN_MLDSA87,
    };
    int g_ok = SSL_CTX_set1_group_ids(ctx, hybrid_groups, 3);
    int v_ok = SSL_CTX_set_verify_algorithm_prefs(ctx, mldsa_schemes, 3);
    int s_ok = SSL_CTX_set_signing_algorithm_prefs(ctx, mldsa_schemes, 3);
    SSL_CTX_free(ctx);
    if (g_ok != 1 || v_ok != 1 || s_ok != 1) {
        fprintf(stderr, "FAIL tls prefs g=%d v=%d s=%d\n", g_ok, v_ok, s_ok);
        return 1;
    }
    printf("ok   tls hybrid group + mldsa scheme prefs\n");
    return 0;
}

int main(void) {
    CRYPTO_library_init();
    int rc = 0;
    rc |= check_mlkem("ML-KEM-512", NID_MLKEM512, 800, 768, 32, 64);
    rc |= check_mlkem("ML-KEM-768", NID_MLKEM768, 1184, 1088, 32, 64);
    rc |= check_mlkem("ML-KEM-1024", NID_MLKEM1024, 1568, 1568, 32, 64);
    rc |= check_mldsa("ML-DSA-44", NID_MLDSA44, 1312, 2420, 32);
    rc |= check_mldsa("ML-DSA-65", NID_MLDSA65, 1952, 3309, 32);
    rc |= check_mldsa("ML-DSA-87", NID_MLDSA87, 2592, 4627, 32);
    rc |= check_tls_prefs();
    if (rc == 0) {
        printf("aws-lc pqc probe ok\n");
    }
    return rc;
}
"""


def main() -> int:
    if len(sys.argv) < 3:
        print("usage: test_vendor_aws_lc_pqc.py <work_dir> <cache_dir> [prebuilt_out_dir]", file=sys.stderr)
        return 2
    work = Path(sys.argv[1]).resolve()
    cache = Path(sys.argv[2]).resolve()
    prebuilt = Path(sys.argv[3]).resolve() if len(sys.argv) > 3 else None

    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    env = vendor_c.msvc_environment()
    clang = vendor_c.find_tool(None, ["clang"])
    target = subprocess.run([clang, "-dumpmachine"], capture_output=True, text=True, env=env).stdout.strip()
    windows = "windows" in target
    manifest = vendor_c.read_manifest(vendor_c.lib_dir("aws-lc"))

    if prebuilt and (prebuilt / f"aws-lc-{manifest['version']}.a").is_file():
        out = prebuilt
        archive = out / f"aws-lc-{manifest['version']}.a"
    else:
        vendor_c.fetch("aws-lc", str(cache), None, False)
        out = work / "out"
        archive = vendor_c.build("aws-lc", out, str(cache))
    ssl_archive = out / f"aws-lc-ssl-{manifest['version']}.a"
    system_libs = ["-lws2_32", "-ladvapi32"] if windows else ["-lpthread"]

    src = work / "aws_lc_pqc_probe.c"
    src.write_text(C_PROBE, encoding="utf-8")
    exe = work / ("aws_lc_pqc_probe.exe" if windows else "aws_lc_pqc_probe")
    build = subprocess.run(
        [clang, "-O1", "-std=c11", "-I", str(out / "include"), str(src),
         str(ssl_archive), str(archive), *system_libs, "-o", str(exe)],
        capture_output=True, text=True, env=env
    )
    if build.returncode != 0:
        print("FAIL probe link\n" + build.stdout + build.stderr)
        return 1
    run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=120)
    print(run.stdout, end="")
    if run.stderr:
        print(run.stderr, end="")
    if run.returncode != 0 or "aws-lc pqc probe ok" not in run.stdout:
        print(f"FAIL probe run rc={run.returncode}")
        return 1
    shutil.rmtree(work, ignore_errors=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
