# Networking, cryptography, and compression (experimental)

> **Stability: `experimental`.** `std::compress`, `std::crypto`, and `std::net` are newly shipped for initial Vortex and CLI workloads. APIs, error variants, and performance tuning may still evolve before `stable`. (`std::net::quic` has moved out of `std` into the ecosystem `quic` package.)

Agni wraps vetted C implementations (`lz4`, `zstd`, `zlib-ng`, `AWS-LC`, `libargon2`, and `blake3`) behind safe, length-checked Agni modules:

- **`std::compress`** (`gzip`, `lz4`, `zstd`): bounded frame/block encoders and decoders that require explicit decompression `Limits` so untrusted headers cannot trigger unbounded allocations.
- **`std::crypto`** (`sha2`, `sha3`, `blake2`, `blake3`, `hmac`, `hkdf`, `aead`, `ecdsa`, `ed25519`, `x25519`, `mlkem`, `mldsa`, `kdf`, `password`, `x509`): FIPS-off AWS-LC primitives (including FIPS 203 ML-KEM and FIPS 204 pure ML-DSA) and Argon2id password hashing with redacted debug descriptions, zeroization on drop/failure, OS CSPRNG entropy via `std::random::os`, and constant-time equality checks.
- **`std::net`** (`addr`, `url`, `tcp`, `udp`, `unix`, `dns`, `tls_policy`, `tls`, `async_tcp`, `async_tls`, `wait`): pure-Agni address/URL parsing, shared TLS/QUIC post-quantum handshake policy (`tls_policy`), blocking and non-blocking TCP/UDP/Unix sockets integrated with `&std::context::Context` and `OsReactor` (`std::task::reactor`), plus standalone/async TLS 1.2/1.3 over AWS-LC with hybrid ML-KEM key exchange and ML-DSA peer authentication.
- **`quic` (ecosystem package)**: QUIC v1 (RFC 9000 / 9001 / 9221) moved out of `std` into `agni-packages/packages/quic`, exposed both as a sans-IO state machine (`quic::Engine`) and an async UDP driver (`quic::Endpoint`).

## Mental model: layers, boundaries, and threat models

Each of these three domains separates **pure state/parsing** from **OS/wire boundaries**:

1. **Networking (`std::net`) — addresses -> sockets -> TLS -> async I/O:**
   - **Core (`addr`, `url`)** has zero OS imports: `SocketAddr`, `IpAddr`, and `Url` parse and format
     addresses and RFC 3986 URLs deterministically.
   - **OS sockets (`tcp`, `udp`, `unix`)** carry `&std::context::Context` on blocking connects and
     waits so deadlines and cancellation work uniformly across platforms.
   - **TLS (`tls::TlsSession`, `tls::TlsStream<S>`, `async_tls::AsyncTlsStream<S>`)** separates the
     cryptographic handshake/record state machine (`TlsSession`, sans-IO) from blocking or async
     sockets (`TcpStream` / `AsyncTcpStream`), verifying peer certificates and hostnames by default.
2. **Cryptography (`std::crypto`) — primitives with explicit roles:**
   - **Digests (`sha2`, `sha3`, `blake2`, `blake3`)** implement `std::io::Write` as well as one-shot
     functions (`sha2::sha256`), so you can stream large inputs directly.
   - **AEAD (`aead::Key`, `aead::Sealer`)** provides confidentiality + integrity + Associated Data
     (AAD) in a single operation; **never** encrypt without authentication, and **never** reuse a
     `(key, nonce)` pair.
   - **KDFs (`hkdf`, `blake3::derive_key`, `kdf::argon2`, `password`)** stretch shared secrets or
     passwords; password verification uses constant-time comparison and Argon2id PHC strings.
   - **Secrets (`std::memory::secret::{SecretBytes, SecretString}`)** hold keys/tokens in move-only
     wrappers that redact `$"{s}"` output and scrub memory on drop.
3. **Compression (`std::compress`) — untrusted input is hostile:**
   - A tiny compressed frame can declare an enormous uncompressed size or sliding window (a
     "compression bomb"). Every untrusted decoder accepts `compress::Limits { max_output, window_log_max }`
     to cap memory and output growth *before* allocating.

## Why this design

- **Leaf-level imports (`std::crypto::sha2`, `std::compress::zstd`).** Importing only the leaf you
  use avoids linking unrelated C vendor archives (for instance, a CLI that computes SHA-256 or
  parses a `Url` never links `zstd`, `libargon2`, or `libssl`).
- **Mandatory `Limits` and opaque `CryptoError`.** `Limits` prevents decompression OOM bombs
  against servers and parsers. `CryptoError` collapses secret-dependent failures (like bad AEAD tag
  or invalid padding) into single variants (`authentication_failed`, `bad_signature`) while wiping
  destination buffers on `Key.open` failure so callers never leak timing or padding oracles or
  process unauthenticated plaintext.
- **Sans-IO `TlsSession` + secure-by-default `ClientConfig`.** Separating `TlsSession` from
  `TcpStream` and `AsyncTcpStream` lets deterministic simulations and custom transports share the
  exact AWS-LC handshake/verification engine. Verification against OS roots (`Trust.system()`) and
  hostname checking are on by default; disabling them requires explicit `.without_hostname_check()`
  or `.without_cert_verify()` opt-outs.
- **Move-only, volatile-scrubbed secrets.** `SecretBytes` and `SecretString` cannot be copied
  silently, print `<redacted>` in interpolation holes, compare in constant time, and zeroize heap
  storage with `memory::secure_zero` on drop.

## Coming from C / C++ / Rust

| Domain / Task | C / C++ | Rust | Agni (`std::net` / `crypto` / `compress`) |
|---|---|---|---|
| TCP / UDP sockets | POSIX sockets / Winsock / Boost.Asio | `std::net` / `tokio::net` | `std::net::{tcp, udp, unix, async_tcp}` + `&Context` |
| TLS stream | OpenSSL `SSL*` / libtls | `rustls` / `native-tls` | `std::net::tls` / `async_tls` (AWS-LC, sans-IO `TlsSession`) |
| AEAD encryption | `EVP_AEAD_CTX_*` (manual wipe) | `ring` / `aws-lc-rs` / `chacha20poly1305` | `std::crypto::aead::{Key, Sealer}` (wipes dst on fail) |
| Secret storage | `OPENSSL_cleanse` (manual) | `secrecy` + `zeroize` crates | `std::memory::secret::{SecretBytes, SecretString}` |
| Password hashing | `libargon2` (manual salt/mem) | `argon2` crate | `std::crypto::password` (PHC Argon2id + OS CSPRNG) |
| Bounded decompression | `ZSTD_DCtx_setParameter` (manual) | `zstd` / `flate2` (manual `take`) | `std::compress::{zstd, lz4, gzip}` + `compress::Limits` |

## Bounded compression (`std::compress`)

Pass `compress::Limits` whenever decoding untrusted compressed data. Both `zstd` and `lz4` enforce `max_output` and `window_log_max` before growing output buffers.

```agni run vendor=lz4,zstd
module compress_demo;

import std::collection::ArrayList;
import std::compress::lz4;
import std::compress::zstd;
import std::compress::Limits;

fn main(): i32 {
    let payload = "vortex frame state snapshot -- repeated data repeated data repeated data".bytes();

    var z_out = ArrayList<u8>::new();
    let z_ok = match zstd::compress_to(payload, &mut z_out, 3) {
        ok() => true,
        err(_) => false,
    };
    if (!z_ok) { return 1; }

    var z_plain = ArrayList<u8>::new();
    let z_dec_ok = match zstd::decompress_to(z_out.as_slice(), &mut z_plain, Limits::new()) {
        ok() => true,
        err(_) => false,
    };
    if (!z_dec_ok || z_plain.len() != payload.len()) { return 2; }

    var l_out = ArrayList<u8>::new();
    let l_ok = match lz4::compress_to(payload, &mut l_out, lz4::Level::fast_default()) {
        ok() => true,
        err(_) => false,
    };
    if (!l_ok) { return 3; }

    var l_plain: u8[256] = [0; 256];
    let n = match lz4::decompress(l_out.as_slice(), &mut l_plain[..]) {
        ok(v) => v,
        err(_) => { return 4; },
    };
    if (n != payload.len()) { return 5; }
    return 0;
}
```

## Cryptography (`std::crypto`)

Symmetric authenticated encryption (`std::crypto::aead`), digests (`sha2`, `blake3`), KDFs (`hkdf`), and signatures (`ed25519`) live in focused submodules so binaries link only what they import. On any decryption authentication failure, `Key.open` wipes the destination buffer via `crypto::cleanse`.

```agni run vendor=aws-lc
module crypto_demo;

import std::crypto::aead;
import std::crypto::ed25519;
import std::crypto::hkdf;
import std::crypto::sha2;
import std::random::os;

fn main(): i32 {
    let ikm = "shared-ikm-material".bytes();
    var okm: u8[32] = [0; 32];
    match hkdf::derive(.sha256, "salt".bytes(), ikm, "aead-key".bytes(), &mut okm[..]) {
        ok() => {},
        err(_) => { return 1; },
    }

    let key = match aead::Key::new(.aes_256_gcm, &okm[..]) {
        ok(k) => move k,
        err(_) => { return 2; },
    };
    var nonce: u8[12] = [0; 12];
    os::fill(&mut nonce[..]);

    let msg = "authenticated telemetry packet".bytes();
    let aad = "hdr-v1".bytes();
    var sealed: u8[64] = [0; 64];
    let sealed_len = match key.seal(&nonce[..], aad, msg, &mut sealed[..]) {
        ok(n) => n,
        err(_) => { return 4; },
    };

    var opened: u8[64] = [0; 64];
    let open_len = match key.open(&nonce[..], aad, &sealed[0..sealed_len], &mut opened[..]) {
        ok(n) => n,
        err(_) => { return 5; },
    };
    if (open_len != msg.len()) { return 6; }

    sealed[0] = sealed[0] ^ 0xFF;
    match key.open(&nonce[..], aad, &sealed[0..sealed_len], &mut opened[..]) {
        ok(_) => { return 7; },
        err(_) => {},
    }

    let sk = match ed25519::SigningKey::generate() {
        ok(k) => move k,
        err(_) => { return 8; },
    };
    let digest = sha2::sha256(msg);
    let sig = sk.sign(&digest[..]);
    let vk = sk.verifying_key();
    match vk.verify(&digest[..], &sig) {
        ok() => {},
        err(_) => { return 9; },
    }
    return 0;
}
```

### Holding secrets: `std::memory::secret`

Passwords, API tokens and key bytes that a program keeps around belong in `SecretBytes` or
`SecretString` (`import std::memory::secret::{SecretBytes, SecretString};`). Build one by move
(`SecretBytes.from_list(list)`, `SecretString.from_string(text)`: no copy) or by copy
(`from_slice` / `from_view`: wipe the source yourself). The value is move-only, prints
`SecretBytes(redacted)` / `SecretString(redacted)` in `$"{s}"` holes, compares with `==` in time
independent of the contents (lengths are public), and on drop or `wipe()` zeroes its whole heap
block with `memory::secure_zero` (volatile stores). Reach the bytes only through `expose()`, for
the one call that needs them; copies made from it are yours to wipe.

### Post-quantum cryptography (`std::crypto::mlkem`, `std::crypto::mldsa`)

Agni exposes FIPS 203 **ML-KEM** (`ml_kem_512`, `ml_kem_768`, `ml_kem_1024`) and FIPS 204 pure
**ML-DSA** (`ml_dsa_44`, `ml_dsa_65`, `ml_dsa_87`) as independent leaf modules backed by AWS-LC:

- **Move-only secret custody:** `mlkem::DecapsulationKey`, `mlkem::SharedSecret`, and
  `mldsa::SigningKey` are non-copyable, redact descriptions, omit `ops::Eq` on secret key types,
  and zeroize secret material on drop.
- **RFC 9935 / RFC 9881 seed-only serialization:** Private keys export (`export_pkcs8_der` /
  `export_pkcs8_pem`) and import strictly in seed-form PKCS#8 DER and PEM wrapped in `SecretBytes`.
  Expanded-only or combined private-key encodings are rejected with `CryptoError::unsupported`.
- **ML-KEM implicit rejection:** Per FIPS 203, `DecapsulationKey.decapsulate` does **not** return
  an error on a tampered ciphertext of valid length; it returns a deterministic pseudorandom 32-byte
  `SharedSecret`. Always derive session keys with a KDF bound to the protocol transcript and
  authenticate traffic with an AEAD.
- **ML-DSA pure signing + context:** `SigningKey.sign` / `VerifyingKey.verify` implement pure
  ML-DSA with empty context; `sign_with_context` / `verify_with_context` accept an explicit
  domain-separation context string of `0..=255` bytes (lengths `> 255` fail with `invalid_input`).

```agni run vendor=aws-lc
module pqc_demo;

import std::crypto::hkdf;
import std::crypto::mldsa;
import std::crypto::mlkem;

fn main(): i32 {
    let dk = match mlkem::DecapsulationKey::generate(.ml_kem_768) {
        ok(k) => move k,
        err(_) => { return 1; },
    };
    let ek = dk.encapsulation_key();
    let enc = match ek.encapsulate() {
        ok(e) => move e,
        err(_) => { return 2; },
    };
    let ss_recv = match dk.decapsulate(&enc.ciphertext) {
        ok(s) => move s,
        err(_) => { return 3; },
    };
    if (!enc.shared_secret.matches(ss_recv.expose())) { return 4; }

    var aead_key: u8[32] = [0; 32];
    match hkdf::derive(.sha256, "".bytes(), ss_recv.expose(), "demo-kex".bytes(), &mut aead_key[..]) {
        ok() => {},
        err(_) => { return 5; },
    }

    let sk = match mldsa::SigningKey::generate(.ml_dsa_65) {
        ok(k) => move k,
        err(_) => { return 6; },
    };
    let pkcs8 = match sk.export_pkcs8_der() {
        ok(b) => move b,
        err(_) => { return 7; },
    };
    let sk_rt = match mldsa::SigningKey::from_pkcs8_der(pkcs8.expose()) {
        ok(k) => move k,
        err(_) => { return 8; },
    };
    let sig = match sk_rt.sign_with_context("hello pqc".bytes(), "agni-doc-v1".bytes()) {
        ok(s) => move s,
        err(_) => { return 9; },
    };
    let vk = sk_rt.verifying_key();
    match vk.verify_with_context("hello pqc".bytes(), &sig, "agni-doc-v1".bytes()) {
        ok() => {},
        err(_) => { return 10; },
    }
    return 0;
}
```

### Hybrid post-quantum TLS & ML-DSA authentication (`std::net::tls_policy`, `std::net::tls`, `std::crypto::x509`)

Key exchange and authentication have separate migration timelines and are controlled by independent
policy enums in `std::net::tls_policy` (re-exported by `std::net::tls` and shared by `quic`,
`http`, `http3`, `weft`, `redis`, `smtp`, `sql-wire`, `sql-odbc`, `s3`, and `tally`):

- **`KeyExchangePolicy`:**
  - `.provider_default` — keeps existing default behavior unchanged.
  - `.prefer_hybrid` — offers RFC 10024 hybrid PQ/T groups (`X25519MLKEM768` `0x11EC`,
    `SecP256r1MLKEM768` `0x11EB`, `SecP384r1MLKEM1024` `0x11ED`) ahead of classical ECDHE groups
    and allows classical fallback for legacy peers.
  - `.require_hybrid` — enforces TLS 1.3 minimum, restricts key exchange to the three hybrid groups,
    disables session tickets/resumption/0-RTT so every handshake establishes fresh hybrid key
    exchange, and rejects non-hybrid handshakes with `TlsErrorKind::policy_mismatch` before any
    application data is exchanged.
- **`PeerSignaturePolicy`:**
  - `.provider_default` — keeps the TLS provider's default signature verification preferences.
  - `.require_ml_dsa` — enforces TLS 1.3 minimum, disables resumption/tickets/0-RTT, advertises
    `mldsa44` (`0x0904`), `mldsa65` (`0x0905`), and `mldsa87` (`0x0906`), and requires the peer's
    TLS 1.3 `CertificateVerify` signature scheme to be ML-DSA.
- **Handshake inspection & downgrade protection:** Call `handshake_info()` on `TlsSession`,
  `TlsStream`, or `AsyncTlsStream` to read the negotiated protocol version, group wire ID/class,
  peer signature scheme, and `resumed` flag. Strict policies on HTTP/WebSocket clients also reject
  plaintext `http://` / `ws://` targets and HTTPS-to-HTTP redirects before opening a socket.
- **ML-DSA X.509 & TLS identities:** Use `x509::generate_mldsa_self_signed`,
  `x509::self_signed_with_mldsa`, `x509::Csr::create_with_mldsa`, and `x509::sign_csr_with_mldsa`,
  then pass `cert.to_der()` and `key.export_pkcs8_der()?.expose()` into `tls::Identity::from_der`
  (or `from_pem` with `export_pkcs8_pem()?.expose()`) so ML-DSA private keys stay inside
  `mldsa::SigningKey` and `SecretBytes` rather than ordinary `String`.

**Migration guide:** Deploy `KeyExchangePolicy::prefer_hybrid` first across services to protect
against harvest-now-decrypt-later without breaking classical peers, then tighten internal links to
`KeyExchangePolicy::require_hybrid`. Adopt ML-DSA certificates (`PeerSignaturePolicy::require_ml_dsa`)
and RFC 9964 AKP tokens (`knot::JwsAlg::ml_dsa_65`) on a separate schedule once peers and proxies
accept larger ML-DSA signatures and certificates (~2–5 KiB).

## Non-blocking UDP (`std::net`)

`UdpSocket.bind` binds a non-blocking socket with `UdpOptions.default()` (DF enabled for path MTU, ECN enabled where supported, dual-stack configurable).

TCP and UDP use native IPv4 and IPv6 addresses. Bind port zero to let the OS
choose a free port, then call `local_addr` to retrieve it.

On macOS, `send_batch` sends each segment separately and `gso_enabled()` and
`gro_enabled()` return false. Check `ecn_enabled()` for receive-side ECN support.

`recv_from` accepts empty datagrams. If the payload exceeds the receive buffer
or the OS truncates the ancillary data, it consumes the datagram and returns
`message_too_long`. Discard the partial result. Incomplete control data can
hide the boundaries between coalesced datagrams.
The next receive reads the following datagram. On POSIX this replaces the
previous behavior of returning a truncated prefix as a successful read.

`recv_buf_bytes` and `send_buf_bytes` request kernel buffer sizes. Zero keeps
the OS default. Values above 2,147,483,647 return `invalid_input` before the
socket is created. The OS can adjust a requested size.

```agni run
module udp_demo;

import std::net::addr as net;
import std::net::udp;
import std::time::Duration;
import std::thread;

fn main(): i32 {
    let srv = match udp::UdpSocket::bind(net::SocketAddr::v4(127, 0, 0, 1, 0), udp::UdpOptions::default()) {
        ok(s) => move s,
        err(_) => { return 1; },
    };
    let srv_addr = match srv.local_addr() {
        ok(a) => a,
        err(_) => { return 2; },
    };
    let cli = match udp::UdpSocket::bind(net::SocketAddr::v4(127, 0, 0, 1, 0), udp::UdpOptions::default()) {
        ok(s) => move s,
        err(_) => { return 3; },
    };
    match cli.send_to("ping".bytes(), srv_addr) {
        ok(_) => {},
        err(_) => { return 4; },
    }

    var buf: u8[64] = [0; 64];
    var tries: usize = 0;
    while (tries < 50) {
        match srv.recv_from(&mut buf[..]) {
            ok(pkt) => {
                if (pkt.len == 4) { return 0; }
                return 5;
            },
            err(e) => {
                match e.kind {
                    .would_block => {},
                    .interrupted => {},
                    _ => { return 6; },
                }
            },
        }
        thread::sleep(Duration::from_millis(1));
        tries += 1;
    }
    return 7;
}
```

## QUIC streams and datagrams (`std::net::quic`)

> **Moved to ecosystem package:** `std::net::quic` has moved out of `std` into the ecosystem `quic` package (`agni-packages/packages/quic`).

`quic::Engine` runs the QUIC state machine purely in memory (useful for deterministic simulation, fuzzing, and custom transports), while `quic::Endpoint` attaches it to a non-blocking `UdpSocket` and exposes `endpoint.next()` for `OsReactor`.

```agni ignore
module quic_demo;

import std::net::addr as net;
import std::net::quic;
import std::string::StringView;
import std::time::Duration;
import std::time::Instant;

fn pump(
    cli: &mut quic::Engine,
    srv: &mut quic::Engine,
    cli_addr: net::SocketAddr,
    srv_addr: net::SocketAddr,
    now: Instant
) {
    var tx = quic::Transmit.new();
    var round: usize = 0;
    while (round < 64) {
        var moved = false;
        while (cli.poll_transmit(now, &mut tx)) {
            moved = true;
            srv.handle_datagram(now, cli_addr, tx.payload.as_slice(), tx.ecn.as_u8());
        }
        while (srv.poll_transmit(now, &mut tx)) {
            moved = true;
            cli.handle_datagram(now, srv_addr, tx.payload.as_slice(), tx.ecn.as_u8());
        }
        if (!moved) { break; }
        round += 1;
    }
}

fn main(): i32 {
    let names: StringView[1] = ["localhost"];
    let id = match quic::Identity.self_signed(&names[..], Duration.from_secs(3600)) {
        ok(v) => move v,
        err(_) => { return 1; },
    };
    let pin = id.cert_hash();
    let alpns: StringView[1] = ["demo"];

    let scfg = match quic::ServerConfig.new(move id, &alpns[..]) {
        ok(c) => move c,
        err(_) => { return 2; },
    };
    let ccfg = match quic::ClientConfig.new(quic::Trust.pinned_one(pin), &alpns[..]) {
        ok(c) => move c,
        err(_) => { return 3; },
    };

    var srv = match quic::Engine.server(move scfg) {
        ok(e) => move e,
        err(_) => { return 4; },
    };
    var cli = match quic::Engine.client(move ccfg) {
        ok(e) => move e,
        err(_) => { return 5; },
    };

    let cli_addr = net::SocketAddr.v4(127, 0, 0, 1, 41001);
    let srv_addr = net::SocketAddr.v4(127, 0, 0, 1, 41002);
    cli.set_local_addr(cli_addr);
    srv.set_local_addr(srv_addr);

    let t0 = Instant.now();
    let cid = match cli.connect(t0, srv_addr, "localhost") {
        ok(c) => c,
        err(_) => { return 6; },
    };
    pump(&mut cli, &mut srv, cli_addr, srv_addr, t0);

    var scid: quic::ConnId? = null;
    while (true) {
        if let ev = srv.poll_event() {
            if let .incoming { conn, remote: _ } = ev { scid = conn; }
        } else { break; }
    }
    if let srv_conn = scid {
        let sid = match cli.open_bidi_stream(cid) {
            ok(s) => s,
            err(_) => { return 8; },
        };
        match cli.write(cid, sid, "hello quic".bytes(), true) {
            ok(_) => {},
            err(_) => { return 9; },
        }
        pump(&mut cli, &mut srv, cli_addr, srv_addr, t0);

        var rbuf: u8[32] = [0; 32];
        let n = match srv.read(srv_conn, sid, &mut rbuf[..]) {
            ok(v) => v,
            err(_) => { return 10; },
        };
        if (n != 10) { return 11; }
        return 0;
    }
    return 7;
}
```

## Common tasks in Agni, Rust and Go

The comparisons below track ergonomic parity for everyday compression, AEAD encryption, and QUIC tasks.

### Zstd compress and bounded decompress

```agni ignore
import std::collection::ArrayList;
import std::compress::zstd;
import std::compress::Limits;

var compressed = ArrayList<u8>.new();
try zstd::compress_to(input, &mut compressed, 3);
var plain = ArrayList<u8>.new();
var limits = Limits.new();
limits.max_output = 16 * 1024 * 1024;
try zstd::decompress_to(compressed.as_slice(), &mut plain, limits);
```

- **Rust (`zstd` crate):**
  ```text
  let compressed = zstd::bulk::compress(input, 3)?;
  let plain = zstd::bulk::decompress(&compressed, 16 * 1024 * 1024)?;
  ```
- **Go (`github.com/klauspost/compress/zstd`):**
  ```text
  enc, _ := zstd.NewWriter(nil, zstd.WithEncoderLevel(zstd.SpeedDefault))
  compressed := enc.EncodeAll(input, nil)
  dec, _ := zstd.NewReader(nil, zstd.WithDecoderMaxMemory(16<<20))
  plain, err := dec.DecodeAll(compressed, nil)
  ```

### AEAD seal and open (AES-256-GCM)

```agni ignore
import std::crypto::aead;

let key = try aead::Key.new(.aes_256_gcm, key_bytes);
let sealed_len = try key.seal(nonce, aad, plain, &mut out[..]);
let plain_len = try key.open(nonce, aad, &out[0..sealed_len], &mut opened[..]);
```

- **Rust (`ring` / `aws-lc-rs`):**
  ```text
  let key = LessSafeKey::new(UnboundKey::new(&AES_256_GCM, key_bytes)?);
  let mut buf = plain.to_vec();
  key.seal_in_place_append_tag(nonce, Aad::from(aad), &mut buf)?;
  let out = key.open_in_place(nonce, Aad::from(aad), &mut buf)?;
  ```
- **Go (`crypto/cipher` + `crypto/aes`):**
  ```text
  block, _ := aes.NewCipher(keyBytes)
  gcm, _ := cipher.NewGCM(block)
  sealed := gcm.Seal(nil, nonce, plain, aad)
  opened, err := gcm.Open(nil, nonce, sealed, aad)
  ```

### QUIC client stream and datagram (`Endpoint` + `OsReactor`)

```agni ignore
import std::net::addr as net;
import std::net::quic;
import std::task::reactor::OsReactor;
import std::time::{Duration, Instant};

let cfg = try quic::ClientConfig.new(quic::Trust.pinned_one(cert_sha256), &["app"][..]);
var ep = try quic::Endpoint.client(net::SocketAddr.v4(127, 0, 0, 1, 0), move cfg);
let conn = try ep.engine().connect(Instant.now(), server_addr, "localhost");
var rx = try OsReactor.new();
let ev = match try rx.block_on(ep.next()) {
    .event { event } => move event,
    .error { error } => { return err(error); },
};
```

- **Rust (`quinn` + `tokio`):**
  ```text
  let endpoint = Endpoint::client(addr)?;
  let conn = endpoint.connect(server_addr, "localhost")?.await?;
  let (mut send, mut recv) = conn.open_bi().await?;
  send.write_all(b"ping").await?;
  ```
- **Go (`quic-go`):**
  ```text
  conn, err := quic.DialAddr(ctx, serverAddr, tlsCfg, quicCfg)
  stream, err := conn.OpenStreamSync(ctx)
  _, err = stream.Write([]byte("ping"))
  ```

## Synchronous TCP and URL parsing (`std::net::tcp`, `std::net::url`)

`Url.parse` preserves literal dot segments in the path. `base.join` removes them
during reference resolution, including when the reference has its own scheme.
For example, joining `https://other.test/a/../b` now yields `https://other.test/b`.
Percent-encoded segments, queries and fragments keep their original bytes.

The blocking and asynchronous HTTP clients use the same redirect policy.
They accept HTTP and HTTPS authorities without userinfo and require an explicit
port to be nonempty and nonzero. The request target excludes the fragment.
An absolute redirect with dot segments now reaches the resolved path. For
example, a redirect to `https://other.test/a/../b#part` requests `/b`.

An origin consists of the scheme, normalized host and effective port.
`follow_same_origin` rejects a change of origin. `follow_strip_auth` removes
Authorization, Proxy-Authorization, Cookie, Set-Cookie, X-Api-Key and
X-Amz-Security-Token when crossing origins. The last three names are newly
covered. These fields stay removed even on a hop back to the first origin. The total timeout includes
all hops. A 301 or 302 changes POST to GET. A 303 changes methods other than
GET and HEAD to GET. A 307 or 308 preserves the method and body.

`ClientRequest.bearer_auth` borrows the token for the call and creates the
retained Authorization value directly. `Headers` wipes its owned values for the
six names above on removal, replacement and drop. These comparisons ignore
ASCII case. Descriptions of requests, header collections and individual headers
omit their contents. Explicit field access still exposes the wire value.
`Headers.get` borrows a value. The caller owns the original token, standalone
headers and copies such as those from `get_all`. Arbitrary custom header names,
application logs, vendor storage, TLS and operating system buffers are outside
the collection's wipe guarantee.

For requests containing one of these six fields, both clients wipe the
serialized HTTP/1.1 request buffer and outgoing HTTP/2 frame buffers on
drop, including after errors or cancellation. A separate request or response
body and buffers supplied to low-level encoders remain the caller's
responsibility.

HTTP/2 borrows the field values through submission and requests no indexing
of sensitive fields. The HTTP/2 library takes its own copy. Its internal
allocations remain outside the wipe guarantee.

Blocking TCP sockets use `TcpListener.bind` and `TcpStream.connect(&ctx, addr)` (passing
`&Context.none()` when no timeout or cancellation scope is needed), and implement `std::io::{Read,
Write, Flush}`:

```agni run expect-exit=0
module net::tcp_loopback;

import std::context::Context;
import std::io;
import std::net::addr::SocketAddr;
import std::net::tcp::TcpListener;
import std::net::tcp::TcpStream;
import std::net::url::Url;

fn main() fails io::IoError {
    let parsed = match Url::parse("https://example.com:8443/api?v=1") {
        ok(u) => move u,
        err(_) => { return err(io::IoError { kind: .invalid_input, code: 0 }); },
    };
    if ((parsed.port_or_known_default() ?? 0) != 8443) {
        return err(io::IoError { kind: .other, code: 0 });
    }

    let listener = try TcpListener::bind(SocketAddr::v4(127, 0, 0, 1, 0));
    let addr = try listener.local_addr();
    var client = try TcpStream::connect(&Context::none(), addr);
    let accepted = try listener.accept();
    var server = move accepted.0;

    try io::write_all(&mut client, "ping".bytes());
    var buf: u8[4] = [0; 4];
    try io::read_exact(&mut server, &mut buf);
    if (buf[0] != b'p' || buf[3] != b'g') {
        return err(io::IoError { kind: .other, code: 0 });
    }
    return ok();
}
```

## Protected secrets, uniform key interchange, mTLS, and streaming HTTP

- **Page-protected secrets (`std::memory::protected`, S04):** `ProtectedBytes` allocates dedicated OS
  pages (`VirtualAlloc` on Windows, anonymous private `mmap` on POSIX), establishes requested
  protections (`Protection` with `LockMode` and `DumpExclusion`) before writing secret bytes,
  exposes `protection(): ProtectionReport`, redacts `fmt::Describe` output, and runs
  `memory::secure_zero` across the entire mapped region before unlocking and unmapping on drop.
  Use `zeroed`, `from_slice`, `init_with`, or `try_init_with`, and read via `expose()` or
  constant-time `matches()`.
- **Mutual TLS, verified peer identity, channel binding, and revocation (`std::net::tls`,
  `std::crypto::x509::revocation`, S05 — Anchor #2):** Enable mTLS on servers with
  `ServerConfig.with_client_auth(ClientAuth::required(ca_pem))` (or `.optional(ca_pem)` /
  `.disabled()`) and on clients with `ClientConfig.with_identity(identity)`. After handshake
  completion, `verified_peer()` returns `VerifiedPeer?` containing `cert_sha256`, `spki_sha256`,
  `subject_cn`, `san_dns_names`, and `peer_sig_scheme`. Export session binding secrets via RFC 9266
  `tls_exporter_channel_binding()` (returning the distinct `TlsExporterChannelBinding` wrapper) or
  `export_keying_material(label, context, out_len)` (which rejects the reserved channel-binding
  label). Validate CRL/OCSP evidence using `Crl`, `OcspResponse`, `RevocationStatus`, and
  `RevocationPolicy`.
- **Password policies, prefixed random-nonce AEAD, and uniform SPKI/PKCS#8 (`std::crypto`, S06):**
  `password::PasswordPolicy` (`new`, `with_verify_caps`, `with_minimums`, `with_require_variant`,
  `with_min_lengths`) governs `verify_with_policy` / `verify_with_policy_in` (returning
  `VerificationStatus`) and `needs_rehash`. `aead::Key.seal_random` prepends a fresh OS CSPRNG nonce
  and `Key.open_prefixed` splits, verifies, and wipes `dst` on failure (prefer `xchacha20_poly1305`
  or `aes_256_gcm_siv` for random nonces, or `Sealer` for high-volume 96-bit streams). Public and
  private keys across `ed25519`, `x25519`, `ecdsa`, `rsa`, `mlkem`, and `mldsa` share uniform
  `from_spki_der` / `to_spki_der` / `from_spki_pem` / `to_spki_pem` / `spki_sha256` and
  `from_pkcs8_der` / `from_pkcs8_pem` / `export_pkcs8_der` / `export_pkcs8_pem` methods.
- **RSA PSS/OAEP and ECDSA P-256/P-384 (`std::crypto::rsa`, `std::crypto::ecdsa`, S07):**
  `RsaPrivateKey` / `RsaPublicKey` provide `sign_pss`, `verify_pss`, `verify_pss_with_saltlen`
  (`PssSaltLen`, `RsaSigHash`), `encrypt_oaep` / `decrypt_oaep` (`OaepHash`), and PKCS#1 v1.5
  compatibility. `P256SigningKey` / `P256PublicKey` and `P384SigningKey` / `P384PublicKey` provide
  ASN.1 DER signatures plus fixed-width `sign_es256` / `verify_es256` and `sign_es384` /
  `verify_es384`.
- **Streaming HTTP (`std::http::client`, `std::http::async_client`, S08 — Anchor #3):**
  `Client.send_stream` / `Client.send_reader_stream` return `StreamingResponse` (and
  `AsyncClient.send_stream` returns `AsyncStreamingResponse`) as soon as response headers arrive.
  Read incrementally with `read_chunk(dst)` (or `copy_to`), inspect `trailers()`, and call
  `(move resp).finish()` (or `await resp.finish(ctx)`) to drain and close cleanly.
- **DNS cache, Happy Eyeballs dialer, TCP keepalive, UDP multicast/batch (`std::net`, S10):**
  `dns::resolver::{CacheOptions, CacheStats}` add bounded positive/negative caching (wire TTL `0`
  is never cached). `dialer::{Dialer, DialOptions}` implement RFC 8305 address interleaving and
  raced connects (`interleave_addrs`, `connect_addrs`, `connect_host`, and `*_async` operations).
  `TcpKeepalive` configures `TcpStream.set_keepalive` / `keepalive_enabled`. `UdpSocket` adds
  IPv4/IPv6 multicast join/leave, RAII `join_multicast_*_guard`, TTL/hop/loop controls, and
  `recv_batch(slots)` returning `RecvBatchResult { count, error }`.

### Platform support summary (S01–S16)

| Slice | Area | Linux | macOS | Windows |
|---|---|---|---|---|
| S01 | `std::io::bounded` | Portable | Portable | Portable |
| S02 | `fs::Root`, `TempDir`, `TempFile` | `openat2` (`ENOSYS` -> `openat` + `O_NOFOLLOW`) | Component `openat` + `O_NOFOLLOW` | Handle-relative `NtCreateFile` + `FILE_OPEN_REPARSE_POINT` |
| S03 | `memory::Budget`, `GuardedAllocator` | `mmap` + `PROT_NONE` guard pages | `mmap` + `PROT_NONE` guard pages | `VirtualAlloc` + `PAGE_NOACCESS` guard pages |
| S04 | `memory::ProtectedBytes` | `mmap` + `mlock` + `MADV_DONTDUMP` | `mmap` + `mlock`; dump exclusion reports `unsupported` | `VirtualAlloc` + `VirtualLock`; dump exclusion reports `unsupported` |
| S05–S07 | mTLS, revocation, `PasswordPolicy`, AEAD, SPKI/PKCS#8, RSA, ECDSA | AWS-LC / libargon2 | AWS-LC / libargon2 | AWS-LC / libargon2 |
| S08 | HTTP streaming (`send_stream`, `StreamingResponse`) | Portable | Portable | Portable |
| S09 | Vectored I/O, `File.copy_range_to` | `readv`/`writev`, `copy_file_range` fallback | `readv`/`writev`, loop fallback | Scatter/gather fallback, loop fallback |
| S10 | DNS cache, `Dialer`, keepalive, UDP multicast/`recv_batch` | `SO_KEEPALIVE` + idle/intvl/cnt, `recvmmsg` | `SO_KEEPALIVE` + idle/intvl/cnt, recv loop | `SIO_KEEPALIVE_VALS`, recv loop |
| S11 | `sync::wait`, `task::semaphore` | Portable | Portable | Portable |
| S12 | `CaptureLimits`, `ResourceLimits`, `AsyncFile` | `kill_on_drop`; other rlimits fail `unsupported`; `pread`/`pwrite` | `kill_on_drop`; other rlimits fail `unsupported`; `pread`/`pwrite` | Job Object (`kill_on_drop`, mem, procs); CPU/FDs fail `unsupported` |
| S13–S16 | Streaming JSON, archives, collections, text, tzdb, path, diag, test | Portable | Portable | Portable |

```agni run vendor=aws-lc
module net_crypto_cookbook;

import std::crypto::aead;
import std::crypto::ecdsa;
import std::crypto::password;
import std::memory::protected::DumpExclusion;
import std::memory::protected::LockMode;
import std::memory::protected::ProtectedBytes;
import std::memory::protected::Protection;
import std::string::String;

fn main(): i32 {
    // S04: Dedicated OS-page secret storage and runtime protection report.
    let prot = Protection::new()
        .with_locking(LockMode::best_effort)
        .with_dump_exclusion(DumpExclusion::best_effort);
    let key_seed = "0123456789abcdef0123456789abcdef".bytes();
    var secret_key = match ProtectedBytes::from_slice(key_seed, prot) {
        ok(s) => move s,
        err(_) => { return 1; },
    };
    let _report = secret_key.protection();
    if (!secret_key.matches(key_seed)) { return 2; }

    // S06: Random-nonce prefixed AEAD using XChaCha20-Poly1305 (192-bit nonce).
    let key = match aead::Key::new(.xchacha20_poly1305, secret_key.expose()) {
        ok(k) => move k,
        err(_) => { return 3; },
    };
    let msg = "secret-framed-event".bytes();
    let aad = "evt-v1".bytes();
    var sealed: u8[128] = [0; 128];
    let sealed_len = match key.seal_random(aad, msg, &mut sealed[..]) {
        ok(n) => n,
        err(_) => { return 4; },
    };
    var opened: u8[128] = [0; 128];
    let opened_len = match key.open_prefixed(aad, &sealed[0..sealed_len], &mut opened[..]) {
        ok(n) => n,
        err(_) => { return 5; },
    };
    if (opened_len != msg.len()) { return 6; }

    // S06: PasswordPolicy verification and upgrade detection (small params for fast doc-test).
    let weak = password::Params::single_threaded(8192, 1, 1);
    var phc = String::new();
    match password::hash("correct horse battery staple".bytes(), weak, &mut phc) {
        ok() => {},
        err(_) => { return 7; },
    }
    let policy = password::PasswordPolicy::new(weak);
    let status = match password::verify_with_policy("correct horse battery staple".bytes(), phc.view(), &policy) {
        ok(s) => s,
        err(_) => { return 8; },
    };
    if (status != .current) { return 9; }

    // S07: ECDSA P-256 PKCS#8 + SPKI round-trip and ES256 sign/verify.
    let sk = match ecdsa::P256SigningKey::generate() {
        ok(k) => move k,
        err(_) => { return 10; },
    };
    let pkcs8 = match sk.export_pkcs8_der() {
        ok(b) => move b,
        err(_) => { return 11; },
    };
    let sk_rt = match ecdsa::P256SigningKey::from_pkcs8_der(pkcs8.expose()) {
        ok(k) => move k,
        err(_) => { return 12; },
    };
    let vk = match sk_rt.public_key() {
        ok(v) => move v,
        err(_) => { return 13; },
    };
    let spki = match vk.to_spki_der() {
        ok(b) => move b,
        err(_) => { return 14; },
    };
    let vk_rt = match ecdsa::P256PublicKey::from_spki_der(spki.as_slice()) {
        ok(v) => move v,
        err(_) => { return 15; },
    };
    let sig = match sk_rt.sign_es256(msg) {
        ok(s) => s,
        err(_) => { return 16; },
    };
    match vk_rt.verify_es256(msg, &sig[..]) {
        ok(valid) => {
            if (!valid) { return 17; }
        },
        err(_) => { return 18; },
    }
    secret_key.wipe();
    return 0;
}
```

## Counter-intuitive behavior and watch-outs

1. **`UdpSocket.bind` is always non-blocking, whereas `TcpListener.bind` is blocking by default.**
   `UdpSocket.recv_from` on a quiet socket returns `err(IoError { kind: .would_block, .. })`
   immediately (which is why `udp_demo` polls or waits via `wait_readable` / `OsReactor`). By
   contrast, `TcpOptions.default()` sets `nonblocking: false`, so `TcpListener.accept()` and
   `TcpStream.read()` block unless you pass `nonblocking: true`, call `.set_nonblocking(true)`, or
   use `AsyncTcpListener` / `AsyncTcpStream`.

2. **Never reuse an AEAD `(key, nonce)` pair — prefer `aead::Sealer` over manual nonces.**
   Reusing a nonce under AES-256-GCM or ChaCha20-Poly1305 catastrophically leaks XORed plaintexts
   and allows forging authentication tags. Use `aead::Sealer.new(move key, prefix)` to generate
   unique monotonic 96-bit nonces automatically (`prefix || counter`), and remember that when
   `Key.open` fails authentication, it wipes the caller's destination slice with `crypto::cleanse`.

3. **`crypto::constant_time_eq` checks content in constant time, NOT length.** If `a.len() != b.len()`,
   `constant_time_eq` returns `false` immediately; secret lengths are assumed public (always compare
   fixed-size digests or MAC tags).

4. **`SecretBytes.expose()` returns a plain `Slice<u8>` whose copies are NOT auto-zeroed.**
   `SecretBytes` and `SecretString` scrub their own heap block on drop or `.wipe()`, and print
   `SecretBytes(redacted)` / `SecretString(redacted)` in `$"{...}"` holes. Any slice copied *out* of
   `.expose()` into an ordinary `ArrayList` or `String` stays in memory until you call
   `crypto::cleanse` on it yourself.

5. **Zstd `--long` frames exceeding `window_log_max` (default `27`, 128 MiB) fail `limit_exceeded`.**
   Both `zstd::decompress_to` and `lz4` frame decoders enforce `Limits.new()` (`max_output = 1 GiB`,
   `window_log_max = 27`). When decompressing untrusted inputs, tighten `max_output` to your
   protocol's real cap; when decoding legitimate large-window zstd streams, raise `window_log_max`
   explicitly. Note also that `lz4::compress` is a single-block call bounded by `LZ4_MAX_INPUT_SIZE`;
   streaming multi-block compression uses `lz4::FrameWriter` (whose default `FrameOptions.new()`
   enables content checksums and linked blocks).

6. **TLS `ClientConfig` verifies both certificate chain and hostname by default.** Connecting to a
   raw IP or self-signed server without configuring `Trust.from_ca_pem` / `Trust.pinned_one` fails
   with `TlsErrorKind.certificate_invalid` or `.hostname_mismatch`. For async TLS streams, pair
   creation with `defer discard await stream.close_notify();` so cancellation sends the TLS shutdown
   alert within `DEFAULT_CLOSE_NOTIFY_GRACE_MS` (2000 ms) without hanging forever on a silent peer.

7. **ML-KEM implicit rejection returns `ok(SharedSecret)`, not `err(...)`, on a modified ciphertext.**
   Per FIPS 203, tampering with a valid-length ML-KEM ciphertext yields a deterministic pseudorandom
   32-byte shared secret rather than a decapsulation error. Never assume decapsulation success proves
   peer authenticity; always feed the shared secret into a KDF bound to the protocol transcript and
   authenticate messages with AEAD or ML-DSA signatures. Likewise, `KeyExchangePolicy::require_hybrid`
   and `PeerSignaturePolicy::require_ml_dsa` disable TLS session resumption and reject cleartext
   `http://`/`ws://` URLs and downgrades by design.
