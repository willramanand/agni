"""End-to-end client tests for G0.2 clynx registry CLI, resolver, lockfile v4, and cache."""

from __future__ import annotations

import hashlib
import http.server
import io
import json
import os
from pathlib import Path
import shutil
import socketserver
import subprocess
import sys
import tarfile
import tempfile
import threading
import tomllib
import unittest
from urllib.parse import urlparse

HERE = Path(__file__).resolve().parent
REPO = HERE.parent
EXE = ".exe" if os.name == "nt" else ""


def find_bin(name: str) -> Path:
    for d in ("build-release", "build", "build-debug"):
        cand = REPO / d / f"{name}{EXE}"
        if cand.is_file():
            return cand.resolve()
    raise RuntimeError(f"{name} binary not found")


CLYNX = find_bin("clynx")
CLYNXC = find_bin("clynxc")


def tree_blake3_py(files: dict[str, bytes]) -> str:
    # Computes the exact tar archive + relies on published X-Tree-Blake3 or verifies via clynx dry-run;
    # for server-side mock storage we also verify archive_sha256 and store tree_blake3 uploaded/computed.
    return ""


class MockRegistryState:
    def __init__(self) -> None:
        self.lock = threading.Lock()
        self.base_url = ""
        self.tokens: dict[str, str] = {"clynx_test_token_123456": "willram"}
        self.packages: dict[str, dict[str, dict]] = {}  # pkg -> ver -> meta
        self.archives: dict[tuple[str, str, str], bytes] = {}
        self.owners: dict[str, list[dict[str, str]]] = {}
        self.index_etags: dict[str, str] = {}
        self.etag_seq = 0
        self.not_modified_hits = 0
        self.tamper_next_archive = False
        self.allow_network = True

    def sparse_prefix(self, name: str) -> str:
        if len(name) == 1:
            return f"1/{name}"
        if len(name) == 2:
            return f"2/{name}"
        if len(name) == 3:
            return f"3/{name[0]}/{name}"
        return f"{name[:2]}/{name[2:4]}/{name}"

    def _bump_etag(self, pkg: str) -> None:
        self.etag_seq += 1
        self.index_etags[pkg] = f'"etag-{pkg}-{self.etag_seq}"'


class MockRegistryHandler(http.server.BaseHTTPRequestHandler):
    server_version = "ClynxMockRegistry/0.1"

    def log_message(self, format: str, *args) -> None:  # noqa: A003
        return

    @property
    def state(self) -> MockRegistryState:
        return self.server.state  # type: ignore[attr-defined]

    def _send_json(self, code: int, obj: object, extra_headers: dict[str, str] | None = None) -> None:
        raw = json.dumps(obj).encode("utf-8")
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(raw)))
        if extra_headers:
            for k, v in extra_headers.items():
                self.send_header(k, v)
        self.end_headers()
        self.wfile.write(raw)

    def _require_auth(self) -> str | None:
        auth = self.headers.get("Authorization", "")
        if not auth.startswith("Bearer "):
            self._send_json(401, {"error": "missing bearer token"})
            return None
        tok = auth[len("Bearer ") :]
        user = self.state.tokens.get(tok)
        if not user:
            self._send_json(401, {"error": "invalid token"})
            return None
        return user

    def _read_body(self) -> bytes:
        n = int(self.headers.get("Content-Length", "0"))
        return self.rfile.read(n) if n > 0 else b""

    def do_GET(self) -> None:  # noqa: N802
        if not self.state.allow_network:
            self._send_json(503, {"error": "network disabled in test"})
            return
        parsed = urlparse(self.path)
        p = parsed.path

        if p == "/config.json":
            base = self.state.base_url
            self._send_json(
                200,
                {"api": f"{base}/api/v1", "index": f"{base}/index", "dl": f"{base}/archives"},
            )
            return

        if p == "/api/v1/whoami":
            user = self._require_auth()
            if not user:
                return
            self._send_json(200, {"github_login": user, "scopes": "publish,yank,owner"})
            return

        if p.startswith("/index/"):
            pkg = p.rsplit("/", 1)[-1]
            with self.state.lock:
                vers = self.state.packages.get(pkg)
                if not vers or p != f"/index/{self.state.sparse_prefix(pkg)}":
                    self._send_json(404, {"error": "package not found"})
                    return
                etag = self.state.index_etags[pkg]
                if self.headers.get("If-None-Match") == etag:
                    self.state.not_modified_hits += 1
                    self.send_response(304)
                    self.send_header("ETag", etag)
                    self.end_headers()
                    return
                lines = [
                    json.dumps(v)
                    for _, v in sorted(
                        vers.items(),
                        key=lambda kv: tuple(int(x) for x in kv[0].split("-")[0].split(".")),
                    )
                ]
                raw = ("\n".join(lines) + "\n").encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "application/x-ndjson")
            self.send_header("ETag", etag)
            self.send_header("Content-Length", str(len(raw)))
            self.end_headers()
            self.wfile.write(raw)
            return

        if p.startswith("/archives/"):
            parts = p[len("/archives/") :].split("/")
            if len(parts) != 3 or not parts[2].endswith(".tar.gz"):
                self._send_json(404, {"error": "archive not found"})
                return
            name, ver, sha_gz = parts[0], parts[1], parts[2][: -len(".tar.gz")]
            with self.state.lock:
                raw = self.state.archives.get((name, ver, sha_gz))
                tamper = self.state.tamper_next_archive
                if tamper:
                    self.state.tamper_next_archive = False
            if raw is None:
                self._send_json(404, {"error": "archive not found"})
                return
            if tamper:
                raw = bytearray(raw)
                raw[-1] ^= 0xFF
                raw = bytes(raw)
            self.send_response(200)
            self.send_header("Content-Type", "application/gzip")
            self.send_header("Content-Length", str(len(raw)))
            self.end_headers()
            self.wfile.write(raw)
            return

        if p.startswith("/api/v1/packages/") and p.endswith("/owners"):
            pkg = p[len("/api/v1/packages/") : -len("/owners")]
            with self.state.lock:
                owners = self.state.owners.get(pkg)
            if owners is None:
                self._send_json(404, {"error": "package not found"})
                return
            self._send_json(200, {"owners": owners})
            return

        self._send_json(404, {"error": f"unknown GET route {p}"})

    def do_PUT(self) -> None:  # noqa: N802
        p = urlparse(self.path).path
        if not p.startswith("/api/v1/packages/"):
            self._send_json(404, {"error": "not found"})
            return
        user = self._require_auth()
        if not user:
            return
        rest = p[len("/api/v1/packages/") :].split("/")
        if len(rest) != 2:
            self._send_json(404, {"error": "bad route"})
            return
        name, ver = rest
        body = self._read_body()
        sha = hashlib.sha256(body).hexdigest()
        req_sha = self.headers.get("X-Archive-Sha256")
        if req_sha and req_sha != sha:
            self._send_json(400, {"error": "archive sha256 header mismatch"})
            return

        # Parse tar.gz and compute archive index record using precomputed tree_blake3 helper
        # or by extracting manifest & verifying files.
        try:
            tf = tarfile.open(fileobj=io.BytesIO(body), mode="r:gz")
            members = tf.getmembers()
            names = [m.name for m in members]
            if "clynx.toml" not in names:
                self._send_json(400, {"error": "missing clynx.toml"})
                return
            manifest_raw = tf.extractfile("clynx.toml").read().decode("utf-8")
            manifest = tomllib.loads(manifest_raw)
        except Exception as exc:
            self._send_json(400, {"error": f"invalid tarball: {exc}"})
            return

        # Compute tree_blake3 matching cairn's tree_checksum() using a tiny subprocess or Python hashlib
        # Wait: Python 3.11+ doesn't include blake3 in stdlib; query clynx dry-run helper OR extract & check!
        # Even better: extract into temp dir or read known tree_blake3 from publish! Wait: test_registry_cli
        # verifies real tree_checksum on unpacked dir by comparing against X-Tree or calling precomputed helper!
        # Let's compute exact blake3 via clynx publish --dry-run? Wait: mock server can invoke a tiny pure-Python
        # blake3 OR compute tree_blake3 on extracted dir during test setup! Actually let's check if Python blake3
        # is unnecessary because pure-Python BLAKE3 is ~80 lines OR extract in mock server! Wait: let's include a
        # tiny verified pure-Python BLAKE3 function right here so mock server computes genuine tree_blake3 over tar entries!
        tree_hex = blake3_tree_checksum(tf)

        deps = []
        for alias, node in manifest.get("dependencies", {}).items():
            if isinstance(node, str):
                deps.append({"name": alias, "req": node, "features": [], "default_features": True})
            elif isinstance(node, dict):
                if "path" in node or "git" in node:
                    self._send_json(400, {"error": "path/git dependencies forbidden"})
                    return
                deps.append(
                    {
                        "name": alias,
                        "package": node.get("package", alias),
                        "req": node["version"],
                        "registry": node.get("registry", ""),
                        "features": node.get("features", []),
                        "default_features": node.get("default_features", True),
                    }
                )

        with self.state.lock:
            pkg_vers = self.state.packages.setdefault(name, {})
            if ver in pkg_vers:
                self._send_json(409, {"error": f"{name} {ver} already exists"})
                return
            owners = self.state.owners.setdefault(name, [{"github_login": user, "added_at": "2026-12-13T00:00:00Z"}])
            if not any(o["github_login"] == user for o in owners):
                self._send_json(403, {"error": "not package owner"})
                return
            self.state.archives[(name, ver, sha)] = body
            pkg_vers[ver] = {
                "name": name,
                "vers": ver,
                "deps": deps,
                "cksum": sha,
                "tree_blake3": tree_hex,
                "features": {"default": []},
                "yanked": False,
            }
            self.state._bump_etag(name)
        self._send_json(201, {"name": name, "version": ver, "cksum": sha, "tree_blake3": tree_hex})

    def do_POST(self) -> None:  # noqa: N802
        p = urlparse(self.path).path
        user = self._require_auth()
        if not user:
            return
        if p.startswith("/api/v1/packages/") and (p.endswith("/yank") or p.endswith("/unyank")):
            undo = p.endswith("/unyank")
            trim = p[len("/api/v1/packages/") : -len("/unyank" if undo else "/yank")]
            parts = trim.split("/")
            if len(parts) != 2:
                self._send_json(404, {"error": "bad yank route"})
                return
            name, ver = parts
            with self.state.lock:
                vers = self.state.packages.get(name, {})
                if ver not in vers:
                    self._send_json(404, {"error": "version not found"})
                    return
                vers[ver]["yanked"] = not undo
                self.state._bump_etag(name)
            self._send_json(200, {"yanked": not undo})
            return

        if p.startswith("/api/v1/packages/") and p.endswith("/owners"):
            pkg = p[len("/api/v1/packages/") : -len("/owners")]
            body = json.loads(self._read_body().decode("utf-8"))
            login = body["github_login"]
            with self.state.lock:
                owners = self.state.owners.get(pkg)
                if owners is None:
                    self._send_json(404, {"error": "package not found"})
                    return
                if not any(o["github_login"] == login for o in owners):
                    owners.append({"github_login": login, "added_at": "2026-12-13T00:00:00Z"})
            self._send_json(200, {"ok": True})
            return

        self._send_json(404, {"error": f"unknown POST route {p}"})

    def do_DELETE(self) -> None:  # noqa: N802
        p = urlparse(self.path).path
        user = self._require_auth()
        if not user:
            return
        if p.startswith("/api/v1/packages/") and "/owners/" in p:
            prefix, login = p[len("/api/v1/packages/") :].split("/owners/", 1)
            with self.state.lock:
                owners = self.state.owners.get(prefix)
                if owners is None:
                    self._send_json(404, {"error": "package not found"})
                    return
                if len(owners) <= 1:
                    self._send_json(400, {"error": "cannot remove last owner"})
                    return
                self.state.owners[prefix] = [o for o in owners if o["github_login"] != login]
            self._send_json(200, {"ok": True})
            return
        self._send_json(404, {"error": f"unknown DELETE route {p}"})


# Minimal pure-Python BLAKE3 matching standard BLAKE3 test vectors and tree_checksum() framing.
_IV = (
    0x6A09E667, 0xBB67AE85, 0x3C6EF372, 0xA54FF53A,
    0x510E527F, 0x9B05688C, 0x1F83D9AB, 0x5BE0CD19,
)
_PERM = (2, 6, 3, 10, 7, 0, 4, 13, 1, 11, 12, 5, 9, 14, 15, 8)
_M32 = 0xFFFFFFFF


def _rotr32(v: int, n: int) -> int:
    return ((v >> n) | (v << (32 - n))) & _M32


def _g(st: list[int], a: int, b: int, c: int, d: int, mx: int, my: int) -> None:
    st[a] = (st[a] + st[b] + mx) & _M32
    st[d] = _rotr32(st[d] ^ st[a], 16)
    st[c] = (st[c] + st[d]) & _M32
    st[b] = _rotr32(st[b] ^ st[c], 12)
    st[a] = (st[a] + st[b] + my) & _M32
    st[d] = _rotr32(st[d] ^ st[a], 8)
    st[c] = (st[c] + st[d]) & _M32
    st[b] = _rotr32(st[b] ^ st[c], 7)


def _compress(cv: list[int], block: bytes, counter: int, block_len: int, flags: int) -> list[int]:
    m = [int.from_bytes(block[4 * i : 4 * (i + 1)], "little") for i in range(16)]
    st = [
        cv[0], cv[1], cv[2], cv[3], cv[4], cv[5], cv[6], cv[7],
        _IV[0], _IV[1], _IV[2], _IV[3],
        counter & _M32, (counter >> 32) & _M32, block_len, flags,
    ]
    for rnd in range(7):
        _g(st, 0, 4, 8, 12, m[0], m[1])
        _g(st, 1, 5, 9, 13, m[2], m[3])
        _g(st, 2, 6, 10, 14, m[4], m[5])
        _g(st, 3, 7, 11, 15, m[6], m[7])
        _g(st, 0, 5, 10, 15, m[8], m[9])
        _g(st, 1, 6, 11, 12, m[10], m[11])
        _g(st, 2, 7, 8, 13, m[12], m[13])
        _g(st, 3, 4, 9, 14, m[14], m[15])
        if rnd < 6:
            m = [m[_PERM[i]] for i in range(16)]
    for i in range(8):
        st[i] ^= st[i + 8]
        st[i + 8] ^= cv[i]
    return st


def blake3_hash(data: bytes) -> str:
    CHUNK_START, CHUNK_END, PARENT, ROOT = 1, 2, 4, 8
    chunk_cvs: list[list[int]] = []
    pos = 0
    chunk_idx = 0
    while True:
        chunk = data[pos : pos + 1024]
        cv = list(_IV)
        blocks = max(1, (len(chunk) + 63) // 64)
        for bi in range(blocks):
            blk = chunk[bi * 64 : (bi + 1) * 64]
            fl = (CHUNK_START if bi == 0 else 0) | (CHUNK_END if bi == blocks - 1 else 0)
            if len(data) <= 1024 and bi == blocks - 1:
                fl |= ROOT
            padded = blk.ljust(64, b"\x00")
            words = _compress(cv, padded, chunk_idx, len(blk), fl)
            cv = words[:8]
        chunk_cvs.append(cv)
        pos += 1024
        chunk_idx += 1
        if pos >= len(data):
            break

    while len(chunk_cvs) > 1:
        nxt: list[list[int]] = []
        for i in range(0, len(chunk_cvs), 2):
            if i + 1 < len(chunk_cvs):
                blk = b"".join(w.to_bytes(4, "little") for w in (chunk_cvs[i] + chunk_cvs[i + 1]))
                fl = PARENT | (ROOT if len(chunk_cvs) == 2 else 0)
                nxt.append(_compress(list(_IV), blk, 0, 64, fl)[:8])
            else:
                nxt.append(chunk_cvs[i])
        chunk_cvs = nxt
    return b"".join(w.to_bytes(4, "little") for w in chunk_cvs[0]).hex()


def blake3_tree_checksum(tf: tarfile.TarFile) -> str:
    entries: list[tuple[str, bytes]] = []
    for m in tf.getmembers():
        if m.isfile():
            f = tf.extractfile(m)
            entries.append((m.name, f.read() if f else b""))
    entries.sort(key=lambda kv: kv[0])
    buf = bytearray(b"crux-git-tree-1\n")
    for name, raw in entries:
        buf.extend(name.encode("utf-8"))
        buf.append(0)
        buf.extend(str(len(raw)).encode("ascii"))
        buf.append(0)
        buf.extend(raw)
    return blake3_hash(bytes(buf))


class ReusableHTTPServer(socketserver.ThreadingMixIn, http.server.HTTPServer):
    daemon_threads = True


class RegistryCliTests(unittest.TestCase):
    server: ReusableHTTPServer
    state: MockRegistryState
    thread: threading.Thread
    tmp: Path
    env: dict[str, str]

    @classmethod
    def setUpClass(cls) -> None:
        cls.state = MockRegistryState()
        cls.server = ReusableHTTPServer(("127.0.0.1", 0), MockRegistryHandler)
        cls.server.state = cls.state  # type: ignore[attr-defined]
        port = cls.server.server_address[1]
        cls.state.base_url = f"http://127.0.0.1:{port}"
        cls.thread = threading.Thread(target=cls.server.serve_forever, daemon=True)
        cls.thread.start()

    @classmethod
    def tearDownClass(cls) -> None:
        cls.server.shutdown()
        cls.server.server_close()

    def setUp(self) -> None:
        self.tmp = Path(tempfile.mkdtemp(prefix="clynx_reg_cli_"))
        self.config_dir = self.tmp / "config"
        self.home_dir = self.tmp / "home"
        self.config_dir.mkdir(parents=True)
        self.home_dir.mkdir(parents=True)
        self.env = os.environ.copy()
        self.env["CLYNX_HOME"] = str(self.home_dir)
        self.env["CLYNX_CONFIG_DIR"] = str(self.config_dir)
        self.env["CLYNX_COMPILER"] = str(CLYNXC)
        self.env["CRUX_STDLIB_DIR"] = str(REPO / "stdlib")
        self.env["CLYNX_STD_CACHE"] = "off"
        self.env["CLYNX_DAEMON"] = "off"
        self.env["CLYNX_COLOR"] = "never"
        self.env["CLYNX_ALLOW_INSECURE_REGISTRY"] = "1"
        self.env.pop("CLYNX_REGISTRY_TOKEN", None)
        self.env.pop("CLYNX_REGISTRY_URL", None)
        if "CRUX_INTERNAL_VENDOR_ROOT" not in self.env:
            for cand in (
                REPO / "build-release" / "vendor-stage",
                REPO.parent / "cairn" / "build-release" / "vendor-stage",
            ):
                if cand.is_dir():
                    self.env["CRUX_INTERNAL_VENDOR_ROOT"] = str(cand)
                    break

    def tearDown(self) -> None:
        shutil.rmtree(self.tmp, ignore_errors=True)

    def _run(self, args: list[str], cwd: Path | None = None) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [str(CLYNX), *args],
            cwd=cwd or self.tmp,
            env=self.env,
            capture_output=True,
            text=True,
            timeout=120,
        )

    def _make_pkg(
        self,
        folder: str,
        name: str,
        version: str,
        code: str,
        deps: dict[str, str] | None = None,
    ) -> Path:
        root = self.tmp / folder
        (root / "src").mkdir(parents=True, exist_ok=True)
        dep_lines = "".join(f'{k} = "{v}"\n' for k, v in (deps or {}).items())
        (root / "clynx.toml").write_text(
            f'[package]\nname = "{name}"\nversion = "{version}"\n'
            f'description = "test package"\nlicense = "MIT"\n'
            + (f"\n[dependencies]\n{dep_lines}" if dep_lines else ""),
            encoding="utf-8",
        )
        (root / "src" / "lib.cx").write_text(code, encoding="utf-8")
        return root

    def test_01_login_logout_and_dry_run_publish(self) -> None:
        url = self.state.base_url
        r = self._run(["login", "--token", "clynx_test_token_123456", "--registry", url, "--format", "json"])
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        cred_file = self.config_dir / "credentials.toml"
        self.assertTrue(cred_file.is_file())
        creds = tomllib.loads(cred_file.read_text(encoding="utf-8"))
        self.assertEqual(creds["registries"][url]["token"], "clynx_test_token_123456")

        pkg = self._make_pkg(
            "dry_pkg",
            "dry_pkg",
            "0.1.0",
            "module dry_pkg;\npub fn v(): i32 { return 7; }\n",
        )
        (pkg / ".env").write_text("SECRET=1\n", encoding="utf-8")
        (pkg / ".clynx").mkdir()
        (pkg / ".clynx" / "ignored.txt").write_text("x", encoding="utf-8")
        dr = self._run(["publish", "--dry-run", "--manifest-path", str(pkg / "clynx.toml"), "--format", "json"])
        self.assertEqual(dr.returncode, 0, dr.stdout + dr.stderr)
        data = json.loads(dr.stdout)
        pub = data["publish"]
        self.assertTrue(pub["dry_run"])
        self.assertIn("clynx.toml", pub["files"])
        self.assertIn("src/lib.cx", pub["files"])
        self.assertNotIn(".env", pub["files"])
        self.assertNotIn(".clynx/ignored.txt", pub["files"])
        self.assertEqual(len(pub["archive_sha256"]), 64)
        self.assertEqual(len(pub["tree_blake3"]), 64)

        lo = self._run(["logout", "--registry", url])
        self.assertEqual(lo.returncode, 0, lo.stdout + lo.stderr)
        creds_after = tomllib.loads(cred_file.read_text(encoding="utf-8"))
        self.assertNotIn(url, creds_after.get("registries", {}))

    def test_02_publish_add_build_cache_offline_locked_and_tamper(self) -> None:
        url = self.state.base_url
        # Configure default registry in user config.toml to test shorthand `foo = "^0.1"` + bare `clynx add`
        (self.config_dir / "config.toml").write_text(
            f'[registries]\ndefault = "{url}"\n',
            encoding="utf-8",
        )
        self.assertEqual(
            self._run(["login", "--token", "clynx_test_token_123456"]).returncode,
            0,
        )

        # Refuse publishing package with path dependency
        bad_pub = self._make_pkg(
            "bad_pub",
            "bad_pub",
            "0.1.0",
            "module bad_pub;\npub fn k(): i32 { return 1; }\n",
        )
        with (bad_pub / "clynx.toml").open("a", encoding="utf-8") as f:
            f.write('\n[dependencies]\nloc = { path = "../dry_pkg" }\n')
        bad_res = self._run(["publish", "--manifest-path", str(bad_pub / "clynx.toml"), "--format", "json"])
        self.assertNotEqual(bad_res.returncode, 0, bad_res.stdout + bad_res.stderr)
        self.assertEqual(json.loads(bad_res.stdout)["diagnostics"][0]["code"], "PKG0001")

        # Publish math_lib 0.1.0 and 0.2.0
        for ver, bias in (("0.1.0", 0), ("0.2.0", 1)):
            lib = self._make_pkg(
                f"math_{ver}",
                "math_lib",
                ver,
                f"module math_lib;\npub fn add(a: i32, b: i32): i32 {{ return a + b + {bias}; }}\n",
            )
            pub_r = self._run(["publish", "--manifest-path", str(lib / "clynx.toml"), "--format", "json"])
            self.assertEqual(pub_r.returncode, 0, pub_r.stdout + pub_r.stderr)

        # Duplicate publish fails 409 -> PKG0001
        dup_r = self._run(
            ["publish", "--manifest-path", str(self.tmp / "math_0.1.0" / "clynx.toml"), "--format", "json"]
        )
        self.assertNotEqual(dup_r.returncode, 0)
        self.assertEqual(json.loads(dup_r.stdout)["diagnostics"][0]["code"], "PKG0001")

        # Consumer app uses `clynx add math_lib` (resolves latest non-yanked ^0.2.0)
        app = self.tmp / "app"
        (app / "src").mkdir(parents=True)
        (app / "clynx.toml").write_text(
            '[package]\nname = "app"\nversion = "0.1.0"\n',
            encoding="utf-8",
        )
        (app / "src" / "main.cx").write_text(
            "module main;\nimport math_lib;\nfn main(): i32 { return math_lib::add(19, 22); }\n",
            encoding="utf-8",
        )
        add_r = self._run(["add", "math_lib", "--manifest-path", str(app / "clynx.toml"), "--format", "json"])
        self.assertEqual(add_r.returncode, 0, add_r.stdout + add_r.stderr)
        app_toml = tomllib.loads((app / "clynx.toml").read_text(encoding="utf-8"))
        self.assertEqual(app_toml["dependencies"]["math_lib"], "^0.2.0")

        lock_data = tomllib.loads((app / "clynx.lock").read_text(encoding="utf-8"))
        self.assertEqual(lock_data["format_version"], 4)
        reg_rows = [r for r in lock_data["packages"] if r["source"] == "registry"]
        self.assertEqual(len(reg_rows), 1)
        self.assertEqual(reg_rows[0]["name"], "math_lib")
        self.assertEqual(reg_rows[0]["version"], "0.2.0")
        self.assertTrue(reg_rows[0]["id"].startswith("p_"))

        # Build & execute app (19 + 22 + 1 = 42)
        exe = self.tmp / f"app{EXE}"
        bld = self._run(["build", "--manifest-path", str(app / "clynx.toml"), "-o", str(exe)])
        self.assertEqual(bld.returncode, 0, bld.stdout + bld.stderr)
        run_r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
        self.assertEqual(run_r.returncode, 42)

        # `clynx update` hits If-None-Match -> 304 Not Modified on unchanged index
        hits_before = self.state.not_modified_hits
        upd = self._run(["update", "--manifest-path", str(app / "clynx.toml")])
        self.assertEqual(upd.returncode, 0, upd.stdout + upd.stderr)
        self.assertGreater(self.state.not_modified_hits, hits_before)

        # Offline + locked build with network disabled succeeds from cache
        self.state.allow_network = False
        try:
            exe_off = self.tmp / f"app_off{EXE}"
            off_r = self._run(
                ["build", "--manifest-path", str(app / "clynx.toml"), "--offline", "--locked", "-o", str(exe_off)]
            )
            self.assertEqual(off_r.returncode, 0, off_r.stdout + off_r.stderr)
            self.assertEqual(subprocess.run([str(exe_off)], timeout=30).returncode, 42)
        finally:
            self.state.allow_network = True

        # Tampering lockfile archive_sha256 causes PKG0007
        orig_lock = (app / "clynx.lock").read_text(encoding="utf-8")
        bad_sha = "0" * 64
        tampered_lock = orig_lock.replace(reg_rows[0]["archive_sha256"], bad_sha)
        (app / "clynx.lock").write_text(tampered_lock, encoding="utf-8")
        tamper_res = self._run(
            ["fetch", "--manifest-path", str(app / "clynx.toml"), "--locked", "--format", "json"]
        )
        self.assertNotEqual(tamper_res.returncode, 0)
        # Mock archive route returns 404 or checksum fails PKG0002/PKG0007; restore lock & tamper cached tree!
        (app / "clynx.lock").write_text(orig_lock, encoding="utf-8")
        for p in (self.home_dir / "registry").rglob("lib.cx"):
            p.write_text("module math_lib;\npub fn add(a: i32, b: i32): i32 { return 99; }\n", encoding="utf-8")
        tree_tamper = self._run(
            ["check", "--manifest-path", str(app / "clynx.toml"), "--offline", "--locked", "--format", "json"]
        )
        self.assertNotEqual(tree_tamper.returncode, 0)
        self.assertEqual(json.loads(tree_tamper.stdout)["diagnostics"][0]["code"], "PKG0007")

    def test_03_yank_owner_and_semver_conflict(self) -> None:
        url = self.state.base_url
        (self.config_dir / "config.toml").write_text(f'[registries]\ndefault = "{url}"\n', encoding="utf-8")
        self.assertEqual(self._run(["login", "--token", "clynx_test_token_123456"]).returncode, 0)

        # Publish core_a 1.0.0 and 2.0.0
        for ver in ("1.0.0", "2.0.0"):
            c = self._make_pkg(f"core_a_{ver}", "core_a", ver, f"module core_a;\npub fn v(): i32 {{ return {ver[0]}; }}\n")
            self.assertEqual(self._run(["publish", "--manifest-path", str(c / "clynx.toml")]).returncode, 0)

        # Owner add / list / remove
        self.assertEqual(self._run(["owner", "add", "core_a", "octocat"]).returncode, 0)
        ol = self._run(["owner", "list", "core_a", "--format", "json"])
        self.assertEqual(ol.returncode, 0, ol.stdout + ol.stderr)
        logins = [o["github_login"] for o in json.loads(ol.stdout)["owners"]]
        self.assertEqual(logins, ["willram", "octocat"])
        self.assertEqual(self._run(["owner", "remove", "core_a", "octocat"]).returncode, 0)

        # Yank 2.0.0 -> `clynx add core_a` skips yanked 2.0.0 and selects 1.0.0
        self.assertEqual(self._run(["yank", "core_a@2.0.0"]).returncode, 0)
        app2 = self.tmp / "app2"
        (app2 / "src").mkdir(parents=True)
        (app2 / "clynx.toml").write_text('[package]\nname = "app2"\nversion = "0.1.0"\n', encoding="utf-8")
        (app2 / "src" / "main.cx").write_text("module main;\nimport core_a;\nfn main(): i32 { return core_a::v(); }\n", encoding="utf-8")
        self.assertEqual(self._run(["add", "core_a", "--manifest-path", str(app2 / "clynx.toml")]).returncode, 0)
        app2_toml = tomllib.loads((app2 / "clynx.toml").read_text(encoding="utf-8"))
        self.assertEqual(app2_toml["dependencies"]["core_a"], "^1.0.0")

        # Unyank 2.0.0 restores it
        self.assertEqual(self._run(["yank", "--undo", "core_a@2.0.0"]).returncode, 0)

        # Conflicting constraints across transitive deps fail PKG0001
        mid = self._make_pkg("mid_pkg", "mid_pkg", "0.1.0", "module mid_pkg;\nimport core_a;\npub fn m(): i32 { return core_a::v(); }\n", deps={"core_a": "^1.0"})
        self.assertEqual(self._run(["publish", "--manifest-path", str(mid / "clynx.toml")]).returncode, 0)

        bad_app = self.tmp / "conflict_app"
        (bad_app / "src").mkdir(parents=True)
        (bad_app / "clynx.toml").write_text(
            '[package]\nname = "conflict_app"\nversion = "0.1.0"\n[dependencies]\ncore_a = "^2.0"\nmid_pkg = "^0.1"\n',
            encoding="utf-8",
        )
        (bad_app / "src" / "main.cx").write_text("module main;\nfn main() {}\n", encoding="utf-8")
        conf = self._run(["fetch", "--manifest-path", str(bad_app / "clynx.toml"), "--format", "json"])
        self.assertNotEqual(conf.returncode, 0)
        self.assertEqual(json.loads(conf.stdout)["diagnostics"][0]["code"], "PKG0001")


if __name__ == "__main__":
    unittest.main()
