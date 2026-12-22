"""Regression tests for HTTP registry caching, keep-alive reuse, TTL revalidation, deterministic DEFLATE, and publish pre-flight."""

from __future__ import annotations

import gzip
import hashlib
import http.server
import io
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile
import tempfile
import threading
import time
import tomllib
import unittest
from urllib.parse import urlparse

HERE = Path(__file__).resolve().parent
REPO = HERE.parent
EXE = ".exe" if os.name == "nt" else ""


def find_bin(name: str) -> Path:
    if build_dir := os.environ.get("AGNI_BUILD_DIR"):
        return (Path(build_dir) / f"{name}{EXE}").resolve()
    for d in ("build-release", "build", "build-debug"):
        cand = REPO / d / f"{name}{EXE}"
        if cand.is_file():
            return cand.resolve()
    raise RuntimeError(f"{name} binary not found")


if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
    AGNI = Path(sys.argv.pop(1)).resolve()
else:
    AGNI = find_bin("agni")


class RegistryState:
    def __init__(self) -> None:
        self.lock = threading.Lock()
        self.base_url = ""
        self.tokens: dict[str, str] = {"agni_test_token_hardening": "tester"}
        self.packages: dict[str, dict[str, dict]] = {}
        self.archives: dict[tuple[str, str, str], bytes] = {}
        self.owners: dict[str, list[dict[str, str]]] = {}
        self.index_etags: dict[str, str] = {}
        self.config_etag = '"cfg-etag-1"'
        self.etag_seq = 0
        self.accepted_connections = 0
        self.requests: list[tuple[str, str, dict[str, str]]] = []
        self.put_bodies: list[bytes] = []

    def reset_counters(self) -> None:
        with self.lock:
            self.accepted_connections = 0
            self.requests.clear()

    def count_path(self, path: str) -> int:
        with self.lock:
            return sum(1 for _, p, _ in self.requests if p == path)

    def count_prefix(self, prefix: str) -> int:
        with self.lock:
            return sum(1 for _, p, _ in self.requests if p.startswith(prefix))

    def total_requests(self) -> int:
        with self.lock:
            return len(self.requests)

    def sparse_prefix(self, name: str) -> str:
        if len(name) == 1:
            return f"1/{name}"
        if len(name) == 2:
            return f"2/{name}"
        if len(name) == 3:
            return f"3/{name[0]}/{name}"
        return f"{name[:2]}/{name[2:4]}/{name}"

    def bump_etag(self, pkg: str) -> None:
        self.etag_seq += 1
        self.index_etags[pkg] = f'"idx-{pkg}-{self.etag_seq}"'


class KeepAliveHTTPServer(http.server.ThreadingHTTPServer):
    allow_reuse_address = True
    daemon_threads = True

    def __init__(self, addr: tuple[str, int], handler_cls: type, state: RegistryState) -> None:
        self.state = state
        super().__init__(addr, handler_cls)

    def get_request(self):  # type: ignore[override]
        conn, client_addr = super().get_request()
        with self.state.lock:
            self.state.accepted_connections += 1
        return conn, client_addr

    def handle_error(self, request, client_address) -> None:  # type: ignore[override]
        # Suppress expected WinError 10054 when WinHTTP closes idle keep-alive sockets on process exit.
        return


class KeepAliveRegistryHandler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    server_version = "AgniHardeningMock/1.0"

    def log_message(self, format: str, *args) -> None:  # noqa: A003
        return

    @property
    def state(self) -> RegistryState:
        return self.server.state  # type: ignore[attr-defined]

    def _record(self, method: str, path: str) -> None:
        hdrs = {k.lower(): v for k, v in self.headers.items()}
        with self.state.lock:
            self.state.requests.append((method, path, hdrs))

    def _send_bytes(
        self,
        code: int,
        data: bytes,
        content_type: str,
        extra_headers: dict[str, str] | None = None,
    ) -> None:
        self.send_response(code)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(data)))
        if extra_headers:
            for k, v in extra_headers.items():
                self.send_header(k, v)
        self.end_headers()
        if data:
            self.wfile.write(data)

    def _send_json(self, code: int, obj: object, extra_headers: dict[str, str] | None = None) -> None:
        self._send_bytes(code, json.dumps(obj).encode("utf-8"), "application/json", extra_headers)

    def _read_body(self) -> bytes:
        n = int(self.headers.get("Content-Length", "0"))
        return self.rfile.read(n) if n > 0 else b""

    def do_GET(self) -> None:  # noqa: N802
        p = urlparse(self.path).path
        self._record("GET", p)

        if p == "/config.json":
            with self.state.lock:
                etag = self.state.config_etag
                base = self.state.base_url
            if self.headers.get("If-None-Match") == etag:
                self.send_response(304)
                self.send_header("ETag", etag)
                self.send_header("Cache-Control", "public, max-age=300")
                self.end_headers()
                return
            self._send_json(
                200,
                {"api": f"{base}/api/v1", "index": f"{base}/index", "dl": f"{base}/archives"},
                {"Cache-Control": "public, max-age=300", "ETag": etag},
            )
            return

        if p.startswith("/index/"):
            pkg = p.rsplit("/", 1)[-1]
            sub = p[len("/index") :]
            with self.state.lock:
                vers = self.state.packages.get(pkg)
                if not vers or sub != f"/{self.state.sparse_prefix(pkg)}":
                    self._send_json(404, {"error": "package not found"})
                    return
                etag = self.state.index_etags[pkg]
                if self.headers.get("If-None-Match") == etag:
                    self.send_response(304)
                    self.send_header("ETag", etag)
                    self.send_header("Cache-Control", "public, max-age=300")
                    self.end_headers()
                    return
                lines = [json.dumps(v) for _, v in sorted(vers.items())]
                raw = ("\n".join(lines) + "\n").encode("utf-8")
            self._send_bytes(
                200,
                raw,
                "application/x-ndjson",
                {"Cache-Control": "public, max-age=300", "ETag": etag},
            )
            return

        if p.startswith("/archives/"):
            parts = p[len("/archives/") :].split("/")
            if len(parts) != 3 or not parts[2].endswith(".tar.gz"):
                self._send_json(404, {"error": "archive not found"})
                return
            name, ver, sha_gz = parts[0], parts[1], parts[2][: -len(".tar.gz")]
            with self.state.lock:
                raw = self.state.archives.get((name, ver, sha_gz))
            if raw is None:
                self._send_json(404, {"error": "archive not found"})
                return
            self._send_bytes(200, raw, "application/gzip")
            return

        self._send_json(404, {"error": f"unknown GET {p}"})

    def do_PUT(self) -> None:  # noqa: N802
        p = urlparse(self.path).path
        self._record("PUT", p)
        if not p.startswith("/api/v1/packages/"):
            self._send_json(404, {"error": "not found"})
            return
        auth = self.headers.get("Authorization", "")
        tok = auth[len("Bearer ") :] if auth.startswith("Bearer ") else ""
        if tok not in self.state.tokens:
            self._send_json(401, {"error": "unauthorized"})
            return
        parts = p[len("/api/v1/packages/") :].split("/")
        if len(parts) != 2:
            self._send_json(404, {"error": "bad route"})
            return
        name, ver = parts
        body = self._read_body()
        sha = hashlib.sha256(body).hexdigest()
        tree_hex = blake3_tree_checksum_from_targz(body)
        with self.state.lock:
            self.state.put_bodies.append(body)
            pkg_vers = self.state.packages.setdefault(name, {})
            if ver in pkg_vers:
                self._send_json(409, {"error": f"{name} {ver} already exists"})
                return
            self.state.archives[(name, ver, sha)] = body
            pkg_vers[ver] = {
                "name": name,
                "vers": ver,
                "deps": [],
                "cksum": sha,
                "tree_blake3": tree_hex,
                "features": {"default": []},
                "yanked": False,
            }
            self.state.bump_etag(name)
        self._send_json(200, {"name": name, "vers": ver, "cksum": sha, "tree_blake3": tree_hex})


# Minimal pure-Python BLAKE3 matching src/base/Hash.cpp tree_checksum().
_BLAKE3_IV = [
    0x6A09E667,
    0xBB67AE85,
    0x3C6EF372,
    0xA54FF53A,
    0x510E527F,
    0x9B05688C,
    0x1F83D9AB,
    0x5BE0CD19,
]
_MSG_PERM = [2, 6, 3, 10, 7, 0, 4, 13, 1, 11, 12, 5, 9, 14, 15, 8]


def _rotr32(x: int, n: int) -> int:
    return ((x >> n) | (x << (32 - n))) & 0xFFFFFFFF


def _g(st: list[int], a: int, b: int, c: int, d: int, mx: int, my: int) -> None:
    st[a] = (st[a] + st[b] + mx) & 0xFFFFFFFF
    st[d] = _rotr32(st[d] ^ st[a], 16)
    st[c] = (st[c] + st[d]) & 0xFFFFFFFF
    st[b] = _rotr32(st[b] ^ st[c], 12)
    st[a] = (st[a] + st[b] + my) & 0xFFFFFFFF
    st[d] = _rotr32(st[d] ^ st[a], 8)
    st[c] = (st[c] + st[d]) & 0xFFFFFFFF
    st[b] = _rotr32(st[b] ^ st[c], 7)


def _compress(cv: list[int], block: bytes, counter: int, block_len: int, flags: int) -> list[int]:
    m = [int.from_bytes(block[i : i + 4], "little") for i in range(0, 64, 4)]
    st = list(cv) + _BLAKE3_IV[:4] + [counter & 0xFFFFFFFF, (counter >> 32) & 0xFFFFFFFF, block_len, flags]
    for _ in range(7):
        _g(st, 0, 4, 8, 12, m[0], m[1])
        _g(st, 1, 5, 9, 13, m[2], m[3])
        _g(st, 2, 6, 10, 14, m[4], m[5])
        _g(st, 3, 7, 11, 15, m[6], m[7])
        _g(st, 0, 5, 10, 15, m[8], m[9])
        _g(st, 1, 6, 11, 12, m[10], m[11])
        _g(st, 2, 7, 8, 13, m[12], m[13])
        _g(st, 3, 4, 9, 14, m[14], m[15])
        m = [m[i] for i in _MSG_PERM]
    for i in range(8):
        st[i] ^= st[i + 8]
        st[i + 8] ^= cv[i]
    return st


def blake3_hex(data: bytes) -> str:
    cv_stack: list[list[int]] = []
    pos = 0
    chunk_counter = 0
    n = len(data)
    while True:
        chunk = data[pos : pos + 1024]
        pos += len(chunk)
        is_last = pos >= n
        cv = list(_BLAKE3_IV)
        blocks = max(1, (len(chunk) + 63) // 64)
        for bi in range(blocks):
            blk = chunk[bi * 64 : (bi + 1) * 64]
            blen = len(blk)
            blk_pad = blk + b"\0" * (64 - blen)
            flags = (1 if bi == 0 else 0) | (2 if bi == blocks - 1 else 0)
            if is_last and chunk_counter == 0 and bi == blocks - 1:
                flags |= 8
                out = _compress(cv, blk_pad, chunk_counter, blen, flags)
                return b"".join(w.to_bytes(4, "little") for w in out[:8]).hex()
            cv = _compress(cv, blk_pad, chunk_counter, blen, flags)[:8]
        chunk_counter += 1
        total_chunks = chunk_counter
        if is_last:
            while cv_stack:
                parent_blk = b"".join(w.to_bytes(4, "little") for w in cv_stack.pop() + cv)
                flags = 4 | (8 if not cv_stack else 0)
                out = _compress(_BLAKE3_IV, parent_blk, 0, 64, flags)
                cv = out[:8]
            return b"".join(w.to_bytes(4, "little") for w in cv).hex()
        cv_stack.append(cv)
        while total_chunks & 1 == 0:
            right = cv_stack.pop()
            left = cv_stack.pop()
            parent_blk = b"".join(w.to_bytes(4, "little") for w in left + right)
            cv_stack.append(_compress(_BLAKE3_IV, parent_blk, 0, 64, 4)[:8])
            total_chunks >>= 1


def blake3_tree_checksum_from_targz(raw_gz: bytes) -> str:
    entries: list[tuple[str, bytes]] = []
    with tarfile.open(fileobj=io.BytesIO(raw_gz), mode="r:gz") as tf:
        for m in tf.getmembers():
            if m.isfile():
                fh = tf.extractfile(m)
                entries.append((m.name, fh.read() if fh else b""))
    entries.sort(key=lambda x: x[0])
    buf = bytearray(b"agni-git-tree-1\n")
    for rel, content in entries:
        buf.extend(rel.encode("utf-8"))
        buf.append(0)
        buf.extend(str(len(content)).encode("ascii"))
        buf.append(0)
        buf.extend(content)
    return blake3_hex(bytes(buf))


class RegistryCachingAndHardeningTest(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = Path(tempfile.mkdtemp(prefix="agni-reg-harden-"))
        self.home = self.tmp / "agni-home"
        self.config_dir = self.tmp / "agni-cfg"
        self.home.mkdir()
        self.config_dir.mkdir()
        self.state = RegistryState()
        self.server = KeepAliveHTTPServer(("127.0.0.1", 0), KeepAliveRegistryHandler, self.state)
        port = self.server.server_address[1]
        self.state.base_url = f"http://127.0.0.1:{port}"
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)
        self.thread.start()
        (self.config_dir / "config.toml").write_text(
            f'[registries]\ndefault = "{self.state.base_url}"\n',
            encoding="utf-8",
        )

    def tearDown(self) -> None:
        self.server.shutdown()
        self.server.server_close()
        self.thread.join(timeout=5)
        shutil.rmtree(self.tmp, ignore_errors=True)

    def _env(self, *, token: str | None = None) -> dict[str, str]:
        env = os.environ.copy()
        env["AGNI_HOME"] = str(self.home)
        env["AGNI_CONFIG_DIR"] = str(self.config_dir)
        env["AGNI_ALLOW_INSECURE_REGISTRY"] = "1"
        env.pop("AGNI_REGISTRY_TOKEN", None)
        env.pop("AGNI_CURL", None)
        if token is not None:
            env["AGNI_REGISTRY_TOKEN"] = token
        return env

    def _run(self, args: list[str], *, token: str | None = None, cwd: Path | None = None) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [str(AGNI), *args],
            env=self._env(token=token),
            cwd=str(cwd) if cwd else None,
            text=True,
            capture_output=True,
            timeout=120,
        )

    def _reg_cache_dir(self) -> Path:
        dir_id = hashlib.sha256(self.state.base_url.encode("utf-8")).hexdigest()[:24]
        return self.home / "registry" / dir_id

    def _make_pkg(self, folder: str, name: str, version: str, code: str, extra_toml: str = "") -> Path:
        root = self.tmp / folder
        (root / "src").mkdir(parents=True, exist_ok=True)
        (root / "agni.toml").write_text(
            f'[package]\nname = "{name}"\nversion = "{version}"\n'
            'description = "hardening test package"\nlicense = "MIT"\n'
            f"{extra_toml}",
            encoding="utf-8",
        )
        (root / "src" / "lib.agni").write_text(code, encoding="utf-8")
        return root

    def _make_four_dep_app(self) -> tuple[Path, list[str]]:
        dep_names = ["dep_alpha", "dep_beta", "dep_gamma", "dep_delta"]
        for idx, dep in enumerate(dep_names):
            pkg = self._make_pkg(
                dep,
                dep,
                "0.1.0",
                f"module {dep};\npub fn val(): i32 {{ return {idx + 1}; }}\n",
            )
            r = self._run(
                ["publish", "--manifest-path", str(pkg / "agni.toml"), "--format", "json"],
                token="agni_test_token_hardening",
            )
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)

        app = self.tmp / "consumer_app"
        (app / "src").mkdir(parents=True)
        dep_lines = "\n".join(f'{d} = "^0.1"' for d in dep_names)
        (app / "agni.toml").write_text(
            '[package]\nname = "consumer_app"\nversion = "0.1.0"\n'
            f"[dependencies]\n{dep_lines}\n",
            encoding="utf-8",
        )
        imports = "\n".join(f"import {d};" for d in dep_names)
        expr = " + ".join(f"{d}::val()" for d in dep_names)
        (app / "src" / "main.agni").write_text(
            f"module main;\n{imports}\nfn main(): i32 {{ return {expr}; }}\n",
            encoding="utf-8",
        )
        r = self._run(["fetch", "--manifest-path", str(app / "agni.toml")])
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertTrue((app / "agni.lock").is_file())
        return app, dep_names

    def test_01_empty_cache_locked_fetch_config_once_and_keepalive(self) -> None:
        app, dep_names = self._make_four_dep_app()
        # Wipe registry cache completely so fetch --locked downloads all 4 archives from cold cache.
        shutil.rmtree(self.home / "registry", ignore_errors=True)
        self.state.reset_counters()

        r = self._run(["fetch", "--locked", "--manifest-path", str(app / "agni.toml")])
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)

        cfg_hits = self.state.count_path("/config.json")
        arch_hits = self.state.count_prefix("/archives/")
        total_reqs = self.state.total_requests()
        conns = self.state.accepted_connections

        self.assertLessEqual(cfg_hits, 1, f"expected <=1 /config.json hit, got {cfg_hits}")
        self.assertEqual(arch_hits, len(dep_names), f"expected {len(dep_names)} archive downloads, got {arch_hits}")
        self.assertGreater(total_reqs, 1)
        self.assertLess(
            conns,
            total_reqs,
            f"expected TCP keep-alive reuse (conns={conns} < total_reqs={total_reqs})",
        )

    def test_02_full_cache_locked_fetch_zero_network(self) -> None:
        app, _ = self._make_four_dep_app()
        self.state.reset_counters()
        for _ in range(2):
            r = self._run(["fetch", "--locked", "--manifest-path", str(app / "agni.toml")])
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual(self.state.total_requests(), 0, f"unexpected HTTP requests: {self.state.requests}")
        self.assertEqual(self.state.accepted_connections, 0)

    def test_03_full_cache_build_and_test_zero_network(self) -> None:
        app, _ = self._make_four_dep_app()
        self.state.reset_counters()

        exe = self.tmp / f"consumer_app_bin{EXE}"
        bld = self._run(["build", "--manifest-path", str(app / "agni.toml"), "-o", str(exe)])
        self.assertEqual(bld.returncode, 0, bld.stdout + bld.stderr)
        tst = self._run(["test", "--manifest-path", str(app / "agni.toml")])
        self.assertEqual(tst.returncode, 0, tst.stdout + tst.stderr)

        self.assertEqual(self.state.total_requests(), 0, f"unexpected HTTP requests: {self.state.requests}")
        self.assertEqual(self.state.accepted_connections, 0)

    def test_04_warm_config_disk_ttl_skips_config_fetch(self) -> None:
        app, _ = self._make_four_dep_app()
        reg_cache = self._reg_cache_dir()
        src_cache = reg_cache / "src"
        # Ensure config.json + config.json.meta are present and fresh.
        cfg_file = reg_cache / "config.json"
        meta_file = reg_cache / "config.json.meta"
        if not cfg_file.is_file() or not meta_file.is_file():
            # Force initial config.json hydration by wiping cache and fetching once.
            shutil.rmtree(reg_cache, ignore_errors=True)
            r0 = self._run(["fetch", "--locked", "--manifest-path", str(app / "agni.toml")])
            self.assertEqual(r0.returncode, 0, r0.stdout + r0.stderr)
        self.assertTrue(cfg_file.is_file())
        self.assertTrue(meta_file.is_file())

        # Remove extracted directory for exactly one dependency.
        alpha_dirs = list(src_cache.glob("dep_alpha-*"))
        self.assertEqual(len(alpha_dirs), 1)
        shutil.rmtree(alpha_dirs[0])

        self.state.reset_counters()
        r = self._run(["fetch", "--locked", "--manifest-path", str(app / "agni.toml")])
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)

        self.assertEqual(self.state.count_path("/config.json"), 0, "expected 0 /config.json hits with warm TTL")
        self.assertEqual(self.state.count_prefix("/archives/"), 1, "expected exactly 1 archive download")

    def test_05_expired_config_disk_ttl_revalidates_with_304(self) -> None:
        app, _ = self._make_four_dep_app()
        reg_cache = self._reg_cache_dir()
        src_cache = reg_cache / "src"
        meta_file = reg_cache / "config.json.meta"
        if not meta_file.is_file():
            shutil.rmtree(reg_cache, ignore_errors=True)
            r0 = self._run(["fetch", "--locked", "--manifest-path", str(app / "agni.toml")])
            self.assertEqual(r0.returncode, 0, r0.stdout + r0.stderr)
        self.assertTrue(meta_file.is_file())

        # Backdate fetched_at in config.json.meta so disk TTL is expired while ETag stays valid.
        meta = json.loads(meta_file.read_text(encoding="utf-8"))
        meta["fetched_at"] = int(time.time()) - 3600
        meta["max_age"] = 300
        meta_file.write_text(json.dumps(meta), encoding="utf-8")

        # Delete 1 package extraction to trigger lazy config revalidation + archive fetch.
        beta_dirs = list(src_cache.glob("dep_beta-*"))
        self.assertEqual(len(beta_dirs), 1)
        shutil.rmtree(beta_dirs[0])

        self.state.reset_counters()
        r = self._run(["fetch", "--locked", "--manifest-path", str(app / "agni.toml")])
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)

        cfg_reqs = [(m, p, h) for m, p, h in self.state.requests if p == "/config.json"]
        self.assertEqual(len(cfg_reqs), 1, f"expected 1 /config.json revalidation, got {len(cfg_reqs)}")
        self.assertEqual(cfg_reqs[0][2].get("if-none-match"), self.state.config_etag)
        self.assertEqual(self.state.count_prefix("/archives/"), 1)

    def test_06_deterministic_deflate_and_publish_preflight(self) -> None:
        # Build a package with repetitive source code so real DEFLATE compresses strongly.
        lines = [f"pub fn f_{i}(x: i32): i32 {{ return x + {i % 7}; }}" for i in range(200)]
        body_code = "module comp_pkg;\n" + "\n".join(lines) + "\n"
        pkg = self._make_pkg("comp_pkg", "comp_pkg", "0.1.0", body_code)

        # 1. Dry-run compresses with zero network requests.
        self.state.reset_counters()
        dr = self._run(["publish", "--dry-run", "--manifest-path", str(pkg / "agni.toml"), "--format", "json"])
        self.assertEqual(dr.returncode, 0, dr.stdout + dr.stderr)
        pub = json.loads(dr.stdout)["publish"]
        self.assertLess(pub["compressed_bytes"], pub["uncompressed_bytes"])
        self.assertEqual(self.state.total_requests(), 0)

        # 2. Missing token on non-dry-run fails before packing or fetching /config.json.
        self.state.reset_counters()
        no_tok = self._run(["publish", "--manifest-path", str(pkg / "agni.toml"), "--format", "json"])
        self.assertNotEqual(no_tok.returncode, 0)
        self.assertEqual(json.loads(no_tok.stdout)["diagnostics"][0]["code"], "PKG0002")
        self.assertEqual(self.state.total_requests(), 0)

        # 3. Real publish produces deterministic RFC 1952 gzip (MTIME=0, OS=255) decodable by Python gzip + tarfile.
        self.state.reset_counters()
        real_pub = self._run(
            ["publish", "--manifest-path", str(pkg / "agni.toml"), "--format", "json"],
            token="agni_test_token_hardening",
        )
        self.assertEqual(real_pub.returncode, 0, real_pub.stdout + real_pub.stderr)
        self.assertEqual(len(self.state.put_bodies), 1)
        gz_bytes = self.state.put_bodies[0]
        self.assertEqual(gz_bytes[:10], bytes([0x1F, 0x8B, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xFF]))
        self.assertEqual(hashlib.sha256(gz_bytes).hexdigest(), pub["archive_sha256"])
        raw_tar = gzip.decompress(gz_bytes)
        self.assertLess(len(gz_bytes), len(raw_tar))
        with tarfile.open(fileobj=io.BytesIO(gz_bytes), mode="r:gz") as tf:
            names = set(tf.getnames())
            self.assertIn("agni.toml", names)
            self.assertIn("src/lib.agni", names)

        # 4. Pre-flight rejects oversized manifest (> 256 KiB), missing entry, and > 64 deps with 0 network.
        big_pkg = self._make_pkg("big_pkg", "big_pkg", "0.1.0", "module big_pkg;\n")
        (big_pkg / "agni.toml").write_text(
            '[package]\nname = "big_pkg"\nversion = "0.1.0"\n'
            'description = "oversized"\nlicense = "MIT"\n'
            + ("# " + ("x" * 100) + "\n") * 2700,
            encoding="utf-8",
        )
        self.state.reset_counters()
        r_big = self._run(["publish", "--dry-run", "--manifest-path", str(big_pkg / "agni.toml"), "--format", "json"])
        self.assertNotEqual(r_big.returncode, 0)
        self.assertEqual(json.loads(r_big.stdout)["diagnostics"][0]["code"], "PKG0001")
        self.assertEqual(self.state.total_requests(), 0)

        miss_pkg = self._make_pkg(
            "miss_pkg",
            "miss_pkg",
            "0.1.0",
            "module miss_pkg;\n",
            extra_toml='entry = "src/does_not_exist.agni"\n',
        )
        self.state.reset_counters()
        r_miss = self._run(["publish", "--dry-run", "--manifest-path", str(miss_pkg / "agni.toml"), "--format", "json"])
        self.assertNotEqual(r_miss.returncode, 0)
        self.assertEqual(json.loads(r_miss.stdout)["diagnostics"][0]["code"], "PKG0001")
        self.assertEqual(self.state.total_requests(), 0)

        many_deps = "\n".join(f'pkg_{i} = "^0.1"' for i in range(65))
        many_pkg = self._make_pkg(
            "many_pkg",
            "many_pkg",
            "0.1.0",
            "module many_pkg;\n",
            extra_toml=f"\n[dependencies]\n{many_deps}\n",
        )
        self.state.reset_counters()
        r_many = self._run(["publish", "--dry-run", "--manifest-path", str(many_pkg / "agni.toml"), "--format", "json"])
        self.assertNotEqual(r_many.returncode, 0)
        self.assertEqual(json.loads(r_many.stdout)["diagnostics"][0]["code"], "PKG0001")
        self.assertEqual(self.state.total_requests(), 0)


if __name__ == "__main__":
    unittest.main()
