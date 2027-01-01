"""CLI, package registry, caching/hardening, private git auth, upgrade, file-request, source resolution, dispatch, and terminal integration suite."""

from __future__ import annotations

import os
from pathlib import Path
import sys
import tempfile
import unittest

_AGNI_REPO_ROOT = Path(__file__).resolve().parents[2]
_AGNI_TESTS_DIR = _AGNI_REPO_ROOT / "tests"
_AGNI_SCRIPTS_DIR = _AGNI_REPO_ROOT / "scripts"
REPO_ROOT = _AGNI_REPO_ROOT
TESTS_DIR = _AGNI_TESTS_DIR
SCRIPTS_DIR = _AGNI_SCRIPTS_DIR
for _p in (str(_AGNI_TESTS_DIR), str(_AGNI_SCRIPTS_DIR)):
    if _p not in sys.path:
        sys.path.insert(0, _p)

import ctest_shard  # noqa: E402
from support.agni_harness import find_compiler  # noqa: E402

_COMPILER_OVERRIDE: Path | None = None
_WORK_ROOT: Path | None = None
_TEMP_WORK: tempfile.TemporaryDirectory | None = None


def _init_cli_args() -> list[str]:
    global _COMPILER_OVERRIDE, _WORK_ROOT
    args = list(sys.argv[1:])
    if args and not args[0].startswith("-") and Path(args[0]).is_file():
        _COMPILER_OVERRIDE = Path(args.pop(0)).resolve()
    if args and not args[0].startswith("-") and ("/" in args[0] or "\\" in args[0] or ("." not in args[0] and not args[0][:1].isupper())):
        _WORK_ROOT = Path(args.pop(0)).resolve()
        _WORK_ROOT.mkdir(parents=True, exist_ok=True)
    return args


def get_compiler() -> Path:
    return find_compiler(_COMPILER_OVERRIDE)


def get_work_dir() -> Path:
    global _WORK_ROOT, _TEMP_WORK
    if _WORK_ROOT is not None:
        _WORK_ROOT.mkdir(parents=True, exist_ok=True)
        return _WORK_ROOT
    _TEMP_WORK = tempfile.TemporaryDirectory(prefix="agni-integration-")
    _WORK_ROOT = Path(_TEMP_WORK.name).resolve()
    return _WORK_ROOT


_REMAINING_ARGV = _init_cli_args()
AGNI = COMPILER = TOOL = AGNI_BIN = AGNI_EXE = get_compiler()
WORK = WORK_DIR = WORK_ROOT = OUT = get_work_dir()

def _section_registry_cli() -> list[tuple[str, type[unittest.TestCase]]]:
    """End-to-end client tests for G0.2 agni registry CLI, resolver, lockfile v4, and cache."""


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

    HERE = _AGNI_TESTS_DIR
    REPO = HERE.parent
    EXE = ".exe" if os.name == "nt" else ""


    def find_bin(name: str) -> Path:
        cand = get_compiler().parent / f"{name}{EXE}"
        if cand.is_file():
            return cand.resolve()
        if build_dir := os.environ.get("AGNI_BUILD_DIR"):
            return (Path(build_dir) / f"{name}{EXE}").resolve()
        for d in ("build-release", "build", "build-debug"):
            cand = REPO / d / f"{name}{EXE}"
            if cand.is_file():
                return cand.resolve()
        raise RuntimeError(f"{name} binary not found")


    AGNI = find_bin("agni")


    def tree_blake3_py(files: dict[str, bytes]) -> str:
        # Computes the exact tar archive + relies on published X-Tree-Blake3 or verifies via agni dry-run;
        # for server-side mock storage we also verify archive_sha256 and store tree_blake3 uploaded/computed.
        return ""


    class MockRegistryState:
        def __init__(self) -> None:
            self.lock = threading.Lock()
            self.base_url = ""
            self.tokens: dict[str, str] = {"agni_test_token_123456": "willram"}
            self.packages: dict[str, dict[str, dict]] = {}  # pkg -> ver -> meta
            self.archives: dict[tuple[str, str, str], bytes] = {}
            self.owners: dict[str, list[dict[str, str]]] = {}
            self.index_etags: dict[str, str] = {}
            self.etag_seq = 0
            self.not_modified_hits = 0
            self.cdn_index_hits = 0
            self.custom_index_path: str | None = None
            self.config_hits = 0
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
        server_version = "AgniMockRegistry/0.1"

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
                with self.state.lock:
                    self.state.config_hits += 1
                    idx_path = self.state.custom_index_path or "/index"
                base = self.state.base_url
                self._send_json(
                    200,
                    {"api": f"{base}/api/v1", "index": f"{base}{idx_path}", "dl": f"{base}/archives"},
                )
                return

            if p == "/api/v1/whoami":
                user = self._require_auth()
                if not user:
                    return
                self._send_json(200, {"github_login": user, "scopes": "publish,yank,owner"})
                return

            idx_prefix = None
            with self.state.lock:
                custom_idx = self.state.custom_index_path
            if custom_idx and p.startswith(custom_idx + "/"):
                idx_prefix = custom_idx
            elif p.startswith("/index/"):
                idx_prefix = "/index"

            if idx_prefix is not None:
                pkg = p.rsplit("/", 1)[-1]
                sub = p[len(idx_prefix) :]
                with self.state.lock:
                    if idx_prefix != "/index":
                        self.state.cdn_index_hits += 1
                    vers = self.state.packages.get(pkg)
                    if not vers or sub != f"/{self.state.sparse_prefix(pkg)}":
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
                if "agni.toml" not in names:
                    self._send_json(400, {"error": "missing agni.toml"})
                    return
                manifest_raw = tf.extractfile("agni.toml").read().decode("utf-8")
                manifest = tomllib.loads(manifest_raw)
            except Exception as exc:
                self._send_json(400, {"error": f"invalid tarball: {exc}"})
                return

            # Compute tree_blake3 matching cairn's tree_checksum() using a tiny subprocess or Python hashlib
            # Wait: Python 3.11+ doesn't include blake3 in stdlib; query agni dry-run helper OR extract & check!
            # Even better: extract into temp dir or read known tree_blake3 from publish! Wait: test_registry_cli
            # verifies real tree_checksum on unpacked dir by comparing against X-Tree or calling precomputed helper!
            # Let's compute exact blake3 via agni publish --dry-run? Wait: mock server can invoke a tiny pure-Python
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
        buf = bytearray(b"agni-git-tree-1\n")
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
            self.tmp = Path(tempfile.mkdtemp(prefix="agni_reg_cli_"))
            self.config_dir = self.tmp / "config"
            self.home_dir = self.tmp / "home"
            self.config_dir.mkdir(parents=True)
            self.home_dir.mkdir(parents=True)
            self.env = os.environ.copy()
            self.env["AGNI_HOME"] = str(self.home_dir)
            self.env["AGNI_CONFIG_DIR"] = str(self.config_dir)
            # The host tool directory is not a build destination for registry fixtures.
            self.env.pop("AGNI_BUILD_DIR", None)
            self.env["AGNI_STD_CACHE"] = "off"
            self.env["AGNI_DAEMON"] = "off"
            self.env["AGNI_COLOR"] = "never"
            self.env["AGNI_ALLOW_INSECURE_REGISTRY"] = "1"
            self.env.pop("AGNI_REGISTRY_TOKEN", None)
            self.env.pop("AGNI_REGISTRY_URL", None)
            if "AGNI_INTERNAL_VENDOR_ROOT" not in self.env:
                stage = AGNI.parent / "vendor-stage"
                if stage.is_dir():
                    self.env["AGNI_INTERNAL_VENDOR_ROOT"] = str(stage)

        def tearDown(self) -> None:
            shutil.rmtree(self.tmp, ignore_errors=True)

        def _run(self, args: list[str], cwd: Path | None = None) -> subprocess.CompletedProcess[str]:
            return subprocess.run(
                [str(AGNI), *args],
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
            (root / "agni.toml").write_text(
                f'[package]\nname = "{name}"\nversion = "{version}"\n'
                f'description = "test package"\nlicense = "MIT"\n'
                + (f"\n[dependencies]\n{dep_lines}" if dep_lines else ""),
                encoding="utf-8",
            )
            (root / "src" / "lib.agni").write_text(code, encoding="utf-8")
            return root

        def test_01_login_logout_and_dry_run_publish(self) -> None:
            url = self.state.base_url
            r = self._run(["login", "--token", "agni_test_token_123456", "--registry", url, "--format", "json"])
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            cred_file = self.config_dir / "credentials.toml"
            self.assertTrue(cred_file.is_file())
            creds = tomllib.loads(cred_file.read_text(encoding="utf-8"))
            self.assertEqual(creds["registries"][url]["token"], "agni_test_token_123456")

            pkg = self._make_pkg(
                "dry_pkg",
                "dry_pkg",
                "0.1.0",
                "module dry_pkg;\npub fn v(): i32 { return 7; }\n",
            )
            (pkg / ".env").write_text("SECRET=1\n", encoding="utf-8")
            (pkg / ".agni").mkdir()
            (pkg / ".agni" / "ignored.txt").write_text("x", encoding="utf-8")
            dr = self._run(["publish", "--dry-run", "--manifest-path", str(pkg / "agni.toml"), "--format", "json"])
            self.assertEqual(dr.returncode, 0, dr.stdout + dr.stderr)
            data = json.loads(dr.stdout)
            pub = data["publish"]
            self.assertTrue(pub["dry_run"])
            self.assertIn("agni.toml", pub["files"])
            self.assertIn("src/lib.agni", pub["files"])
            self.assertNotIn(".env", pub["files"])
            self.assertNotIn(".agni/ignored.txt", pub["files"])
            self.assertEqual(len(pub["archive_sha256"]), 64)
            self.assertEqual(len(pub["tree_blake3"]), 64)

            lo = self._run(["logout", "--registry", url])
            self.assertEqual(lo.returncode, 0, lo.stdout + lo.stderr)
            creds_after = tomllib.loads(cred_file.read_text(encoding="utf-8"))
            self.assertNotIn(url, creds_after.get("registries", {}))

        def test_02_publish_add_build_cache_offline_locked_and_tamper(self) -> None:
            url = self.state.base_url
            # Configure default registry in user config.toml to test shorthand `foo = "^0.1"` + bare `agni add`
            (self.config_dir / "config.toml").write_text(
                f'[registries]\ndefault = "{url}"\n',
                encoding="utf-8",
            )
            self.assertEqual(
                self._run(["login", "--token", "agni_test_token_123456"]).returncode,
                0,
            )

            # Refuse publishing package with path dependency
            bad_pub = self._make_pkg(
                "bad_pub",
                "bad_pub",
                "0.1.0",
                "module bad_pub;\npub fn k(): i32 { return 1; }\n",
            )
            with (bad_pub / "agni.toml").open("a", encoding="utf-8") as f:
                f.write('\n[dependencies]\nloc = { path = "../dry_pkg" }\n')
            bad_res = self._run(["publish", "--manifest-path", str(bad_pub / "agni.toml"), "--format", "json"])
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
                pub_r = self._run(["publish", "--manifest-path", str(lib / "agni.toml"), "--format", "json"])
                self.assertEqual(pub_r.returncode, 0, pub_r.stdout + pub_r.stderr)

            # Duplicate publish fails 409 -> PKG0001
            dup_r = self._run(
                ["publish", "--manifest-path", str(self.tmp / "math_0.1.0" / "agni.toml"), "--format", "json"]
            )
            self.assertNotEqual(dup_r.returncode, 0)
            self.assertEqual(json.loads(dup_r.stdout)["diagnostics"][0]["code"], "PKG0001")

            # Consumer app uses `agni add math_lib` (resolves latest non-yanked ^0.2.0)
            app = self.tmp / "app"
            (app / "src").mkdir(parents=True)
            (app / "agni.toml").write_text(
                '[package]\nname = "app"\nversion = "0.1.0"\n',
                encoding="utf-8",
            )
            (app / "src" / "main.agni").write_text(
                "module main;\nimport math_lib;\nfn main(): i32 { return math_lib::add(19, 22); }\n",
                encoding="utf-8",
            )
            add_r = self._run(["add", "math_lib", "--manifest-path", str(app / "agni.toml"), "--format", "json"])
            self.assertEqual(add_r.returncode, 0, add_r.stdout + add_r.stderr)
            app_toml = tomllib.loads((app / "agni.toml").read_text(encoding="utf-8"))
            self.assertEqual(app_toml["dependencies"]["math_lib"], "^0.2.0")

            lock_data = tomllib.loads((app / "agni.lock").read_text(encoding="utf-8"))
            self.assertEqual(lock_data["format_version"], 4)
            reg_rows = [r for r in lock_data["packages"] if r["source"] == "registry"]
            self.assertEqual(len(reg_rows), 1)
            self.assertEqual(reg_rows[0]["name"], "math_lib")
            self.assertEqual(reg_rows[0]["version"], "0.2.0")
            self.assertTrue(reg_rows[0]["id"].startswith("p_"))

            # Build & execute app (19 + 22 + 1 = 42)
            exe = self.tmp / f"app_bin{EXE}"
            bld = self._run(["build", "--manifest-path", str(app / "agni.toml"), "-o", str(exe)])
            self.assertEqual(bld.returncode, 0, bld.stdout + bld.stderr)
            run_r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
            self.assertEqual(run_r.returncode, 42)

            # `agni update` hits If-None-Match -> 304 Not Modified on unchanged index
            hits_before = self.state.not_modified_hits
            upd = self._run(["update", "--manifest-path", str(app / "agni.toml")])
            self.assertEqual(upd.returncode, 0, upd.stdout + upd.stderr)
            self.assertGreater(self.state.not_modified_hits, hits_before)

            # Offline + locked build with network disabled succeeds from cache
            self.state.allow_network = False
            try:
                exe_off = self.tmp / f"app_off{EXE}"
                off_r = self._run(
                    ["build", "--manifest-path", str(app / "agni.toml"), "--offline", "--locked", "-o", str(exe_off)]
                )
                self.assertEqual(off_r.returncode, 0, off_r.stdout + off_r.stderr)
                self.assertEqual(subprocess.run([str(exe_off)], timeout=30).returncode, 42)
            finally:
                self.state.allow_network = True

            # Tampering HTTP archive download causes PKG0007 (fresh cache miss)
            orig_lock = (app / "agni.lock").read_text(encoding="utf-8")
            shutil.rmtree(self.home_dir / "registry", ignore_errors=True)
            self.state.tamper_next_archive = True
            http_tamper = self._run(
                ["fetch", "--manifest-path", str(app / "agni.toml"), "--locked", "--format", "json"]
            )
            self.assertNotEqual(http_tamper.returncode, 0)
            self.assertEqual(json.loads(http_tamper.stdout)["diagnostics"][0]["code"], "PKG0007")

            # Clean fetch repopulates cache, then tampering lockfile archive_sha256 fails
            self.assertEqual(
                self._run(["fetch", "--manifest-path", str(app / "agni.toml"), "--locked"]).returncode,
                0,
            )
            bad_sha = "0" * 64
            tampered_lock = orig_lock.replace(reg_rows[0]["archive_sha256"], bad_sha)
            (app / "agni.lock").write_text(tampered_lock, encoding="utf-8")
            shutil.rmtree(self.home_dir / "registry", ignore_errors=True)
            tamper_res = self._run(
                ["fetch", "--manifest-path", str(app / "agni.toml"), "--locked", "--format", "json"]
            )
            self.assertNotEqual(tamper_res.returncode, 0)

            # Restore lock, repopulate cache, then tamper cached tree -> PKG0007
            (app / "agni.lock").write_text(orig_lock, encoding="utf-8")
            self.assertEqual(
                self._run(["fetch", "--manifest-path", str(app / "agni.toml"), "--locked"]).returncode,
                0,
            )
            for p in (self.home_dir / "registry").rglob("lib.agni"):
                p.write_text("module math_lib;\npub fn add(a: i32, b: i32): i32 { return 99; }\n", encoding="utf-8")
            tree_tamper = self._run(
                ["check", "--manifest-path", str(app / "agni.toml"), "--offline", "--locked", "--format", "json"]
            )
            self.assertNotEqual(tree_tamper.returncode, 0)
            self.assertEqual(json.loads(tree_tamper.stdout)["diagnostics"][0]["code"], "PKG0007")

        def test_03_yank_owner_and_semver_conflict(self) -> None:
            url = self.state.base_url
            (self.config_dir / "config.toml").write_text(f'[registries]\ndefault = "{url}"\n', encoding="utf-8")
            self.assertEqual(self._run(["login", "--token", "agni_test_token_123456"]).returncode, 0)

            # Publish core_a 1.0.0 and 2.0.0
            for ver in ("1.0.0", "2.0.0"):
                c = self._make_pkg(f"core_a_{ver}", "core_a", ver, f"module core_a;\npub fn v(): i32 {{ return {ver[0]}; }}\n")
                self.assertEqual(self._run(["publish", "--manifest-path", str(c / "agni.toml")]).returncode, 0)

            # Owner add / list / remove
            self.assertEqual(self._run(["owner", "add", "core_a", "octocat"]).returncode, 0)
            ol = self._run(["owner", "list", "core_a", "--format", "json"])
            self.assertEqual(ol.returncode, 0, ol.stdout + ol.stderr)
            logins = [o["github_login"] for o in json.loads(ol.stdout)["owners"]]
            self.assertEqual(logins, ["willram", "octocat"])
            self.assertEqual(self._run(["owner", "remove", "core_a", "octocat"]).returncode, 0)

            # Yank 2.0.0 -> `agni add core_a` skips yanked 2.0.0 and selects 1.0.0
            self.assertEqual(self._run(["yank", "core_a@2.0.0"]).returncode, 0)
            app2 = self.tmp / "app2"
            (app2 / "src").mkdir(parents=True)
            (app2 / "agni.toml").write_text('[package]\nname = "app2"\nversion = "0.1.0"\n', encoding="utf-8")
            (app2 / "src" / "main.agni").write_text("module main;\nimport core_a;\nfn main(): i32 { return core_a::v(); }\n", encoding="utf-8")
            self.assertEqual(self._run(["add", "core_a", "--manifest-path", str(app2 / "agni.toml")]).returncode, 0)
            app2_toml = tomllib.loads((app2 / "agni.toml").read_text(encoding="utf-8"))
            self.assertEqual(app2_toml["dependencies"]["core_a"], "^1.0.0")

            # Unyank 2.0.0 restores it
            self.assertEqual(self._run(["yank", "--undo", "core_a@2.0.0"]).returncode, 0)

            # Conflicting constraints across transitive deps fail PKG0001
            mid = self._make_pkg("mid_pkg", "mid_pkg", "0.1.0", "module mid_pkg;\nimport core_a;\npub fn m(): i32 { return core_a::v(); }\n", deps={"core_a": "^1.0"})
            self.assertEqual(self._run(["publish", "--manifest-path", str(mid / "agni.toml")]).returncode, 0)

            bad_app = self.tmp / "conflict_app"
            (bad_app / "src").mkdir(parents=True)
            (bad_app / "agni.toml").write_text(
                '[package]\nname = "conflict_app"\nversion = "0.1.0"\n[dependencies]\ncore_a = "^2.0"\nmid_pkg = "^0.1"\n',
                encoding="utf-8",
            )
            (bad_app / "src" / "main.agni").write_text("module main;\nfn main() {}\n", encoding="utf-8")
            conf = self._run(["fetch", "--manifest-path", str(bad_app / "agni.toml"), "--format", "json"])
            self.assertNotEqual(conf.returncode, 0)
            self.assertEqual(json.loads(conf.stdout)["diagnostics"][0]["code"], "PKG0001")

        def _publish_raw_mock_pkg(
            self,
            index_name: str,
            version: str,
            tar_gz_bytes: bytes,
            tree_blake3: str = "0" * 64,
        ) -> str:
            cksum = hashlib.sha256(tar_gz_bytes).hexdigest()
            with self.state.lock:
                self.state.etag_seq += 1
                self.state.packages.setdefault(index_name, {})[version] = {
                    "name": index_name,
                    "vers": version,
                    "deps": [],
                    "cksum": cksum,
                    "tree_blake3": tree_blake3,
                    "features": {"default": []},
                    "yanked": False,
                }
                self.state.archives[(index_name, version, cksum)] = tar_gz_bytes
                self.state.index_etags[index_name] = f'"etag-{self.state.etag_seq}"'
                self.state.owners.setdefault(index_name, [{"github_login": "willram", "added_at": "2026-01-01T00:00:00Z"}])
            return cksum

        def _build_tar_gz(self, files: dict[str, bytes], *, omit_eof: bool = False, trailer_extra: bytes = b"") -> bytes:
            import gzip

            tar_buf = bytearray()
            for rel, data in files.items():
                hdr = bytearray(512)
                name_b = rel.encode("utf-8")
                hdr[: len(name_b)] = name_b
                hdr[100:108] = b"0000644\0"
                hdr[108:116] = b"0000000\0"
                hdr[116:124] = b"0000000\0"
                hdr[124:136] = f"{len(data):011o}\0".encode("ascii")
                hdr[136:148] = b"00000000000\0"
                hdr[148:156] = b"        "
                hdr[156:157] = b"0"
                hdr[257:263] = b"ustar\0"
                hdr[263:265] = b"00"
                chk = sum(hdr)
                hdr[148:156] = f"{chk:06o}\0 ".encode("ascii")
                tar_buf.extend(hdr)
                tar_buf.extend(data)
                rem = (-len(data)) % 512
                tar_buf.extend(b"\0" * rem)
            if not omit_eof:
                tar_buf.extend(b"\0" * 1024)
            gz = gzip.compress(bytes(tar_buf)) + trailer_extra
            return gz

        def test_04_security_and_resolver_regressions(self) -> None:
            url = self.state.base_url
            (self.config_dir / "config.toml").write_text(f'[registries]\ndefault = "{url}"\n', encoding="utf-8")
            self.assertEqual(self._run(["login", "--token", "agni_test_token_123456"]).returncode, 0)

            # 1. --offline rejected cleanly on online-only commands, allowed on publish --dry-run
            dry_pkg = self._make_pkg("offline_dry", "offline_dry", "0.1.0", "module offline_dry;\npub fn x(): i32 { return 1; }\n")
            for args in (
                ["login", "--offline", "--token", "agni_test_token_123456", "--format", "json"],
                ["publish", "--offline", "--manifest-path", str(dry_pkg / "agni.toml"), "--format", "json"],
                ["yank", "--offline", "offline_dry@0.1.0", "--format", "json"],
                ["owner", "--offline", "--list", "offline_dry", "--format", "json"],
            ):
                r = self._run(args)
                self.assertNotEqual(r.returncode, 0, args)
                self.assertEqual(json.loads(r.stdout)["diagnostics"][0]["code"], "PKG0001", args)

            self.state.allow_network = False
            try:
                dr_off = self._run(
                    ["publish", "--dry-run", "--offline", "--manifest-path", str(dry_pkg / "agni.toml"), "--format", "json"]
                )
                self.assertEqual(dr_off.returncode, 0, dr_off.stdout + dr_off.stderr)
            finally:
                self.state.allow_network = True

            # 2. Named partial [registries.corp] table hydrates omitted endpoints from /config.json
            corppkg = self._make_pkg("corppkg", "corppkg", "0.1.0", "module corppkg;\npub fn c(): i32 { return 3; }\n")
            self.assertEqual(self._run(["publish", "--manifest-path", str(corppkg / "agni.toml")]).returncode, 0)
            corp_app = self.tmp / "corp_app"
            (corp_app / "src").mkdir(parents=True)
            (corp_app / ".agni").mkdir()
            (corp_app / ".agni" / "config.toml").write_text(
                f'[registries.corp]\nurl = "{url}"\n', encoding="utf-8"
            )
            (corp_app / "agni.toml").write_text(
                '[package]\nname = "corp_app"\nversion = "0.1.0"\n[dependencies]\ncorppkg = { version = "^0.1", registry = "corp" }\n',
                encoding="utf-8",
            )
            (corp_app / "src" / "main.agni").write_text("module main;\nimport corppkg;\nfn main(): i32 { return corppkg::c(); }\n", encoding="utf-8")

            # Unprepared check must NOT hit /config.json (Finding #10)
            cfg_before = self.state.config_hits
            unprep = self._run(["check", "--manifest-path", str(corp_app / "agni.toml"), "--format", "json"])
            self.assertNotEqual(unprep.returncode, 0)
            self.assertEqual(self.state.config_hits, cfg_before)

            with self.state.lock:
                self.state.custom_index_path = "/cdn-index"
            cdn_before = self.state.cdn_index_hits
            try:
                fetch_corp = self._run(["fetch", "--manifest-path", str(corp_app / "agni.toml")])
                self.assertEqual(fetch_corp.returncode, 0, fetch_corp.stdout + fetch_corp.stderr)
                self.assertGreater(self.state.cdn_index_hits, cdn_before)
            finally:
                with self.state.lock:
                    self.state.custom_index_path = None

            # 3. Stale-lock resolution keeps pinned registry versions when an unrelated dep is added
            pin1 = self._make_pkg("pinpkg_01", "pinpkg", "0.1.0", "module pinpkg;\npub fn v(): i32 { return 1; }\n")
            self.assertEqual(self._run(["publish", "--manifest-path", str(pin1 / "agni.toml")]).returncode, 0)
            pin_app = self.tmp / "pin_app"
            (pin_app / "src").mkdir(parents=True)
            (pin_app / "agni.toml").write_text(
                '[package]\nname = "pin_app"\nversion = "0.1.0"\n[dependencies]\npinpkg = ">=0.1.0, <1.0.0"\n',
                encoding="utf-8",
            )
            (pin_app / "src" / "main.agni").write_text("module main;\nimport pinpkg;\nfn main(): i32 { return pinpkg::v(); }\n", encoding="utf-8")
            self.assertEqual(self._run(["fetch", "--manifest-path", str(pin_app / "agni.toml")]).returncode, 0)

            pin2 = self._make_pkg("pinpkg_02", "pinpkg", "0.2.0", "module pinpkg;\npub fn v(): i32 { return 2; }\n")
            self.assertEqual(self._run(["publish", "--manifest-path", str(pin2 / "agni.toml")]).returncode, 0)
            sib = self._make_pkg("sib_local", "sib_local", "0.1.0", "module sib_local;\npub fn s(): i32 { return 0; }\n")
            (pin_app / "agni.toml").write_text(
                '[package]\nname = "pin_app"\nversion = "0.1.0"\n[dependencies]\n'
                'pinpkg = ">=0.1.0, <1.0.0"\n'
                'sib_local = { path = "../sib_local" }\n',
                encoding="utf-8",
            )
            self.assertEqual(self._run(["fetch", "--manifest-path", str(pin_app / "agni.toml")]).returncode, 0)
            pin_lock = tomllib.loads((pin_app / "agni.lock").read_text(encoding="utf-8"))
            pin_rows = [r for r in pin_lock["packages"] if r["name"] == "pinpkg"]
            self.assertEqual(len(pin_rows), 1)
            self.assertEqual(pin_rows[0]["version"], "0.1.0")

            # 4. Spoofed manifest identity + trailing gzip bytes + truncated tar + forbidden char all fail PKG0007
            spoof_src = self._make_pkg("spoofed_src", "spoofed_other", "0.1.0", "module spoofed_other;\n")
            spoof_dry = self._run(
                ["publish", "--dry-run", "--offline", "--manifest-path", str(spoof_src / "agni.toml"), "--format", "json"]
            )
            self.assertEqual(spoof_dry.returncode, 0, spoof_dry.stdout + spoof_dry.stderr)
            spoof_tree = json.loads(spoof_dry.stdout)["publish"]["tree_blake3"]
            evil_gz = self._build_tar_gz({
                "agni.toml": (spoof_src / "agni.toml").read_bytes(),
                "src/lib.agni": (spoof_src / "src" / "lib.agni").read_bytes(),
            })
            self._publish_raw_mock_pkg("evilpkg", "0.1.0", evil_gz, tree_blake3=spoof_tree)

            trail_gz = self._build_tar_gz({
                "agni.toml": b'[package]\nname = "trailpkg"\nversion = "0.1.0"\n',
                "src/lib.agni": b"module trailpkg;\n",
            }, trailer_extra=b"JUNK")
            self._publish_raw_mock_pkg("trailpkg", "0.1.0", trail_gz)

            noeof_gz = self._build_tar_gz({
                "agni.toml": b'[package]\nname = "noeofpkg"\nversion = "0.1.0"\n',
                "src/lib.agni": b"module noeofpkg;\n",
            }, omit_eof=True)
            self._publish_raw_mock_pkg("noeofpkg", "0.1.0", noeof_gz)

            badchar_gz = self._build_tar_gz({
                "agni.toml": b'[package]\nname = "badcharpkg"\nversion = "0.1.0"\n',
                "src/bad<file.agni": b"module badcharpkg;\n",
            })
            self._publish_raw_mock_pkg("badcharpkg", "0.1.0", badchar_gz)

            expected_errors = (
                ("evilpkg", "manifest identity mismatch"),
                ("trailpkg", "trailing bytes after gzip trailer"),
                ("noeofpkg", "missing EOF marker"),
                ("badcharpkg", "forbidden character"),
            )
            for idx_pkg, needle in expected_errors:
                bad_consumer = self.tmp / f"bad_{idx_pkg}"
                (bad_consumer / "src").mkdir(parents=True)
                (bad_consumer / "agni.toml").write_text(
                    f'[package]\nname = "bad_{idx_pkg}"\nversion = "0.1.0"\n[dependencies]\n{idx_pkg} = "^0.1"\n',
                    encoding="utf-8",
                )
                (bad_consumer / "src" / "main.agni").write_text("module main;\nfn main() {}\n", encoding="utf-8")
                r = self._run(["fetch", "--manifest-path", str(bad_consumer / "agni.toml"), "--format", "json"])
                self.assertNotEqual(r.returncode, 0, idx_pkg)
                diag = json.loads(r.stdout)["diagnostics"][0]
                self.assertEqual(diag["code"], "PKG0007", idx_pkg + ": " + r.stdout + r.stderr)
                self.assertIn(needle, diag["message"], idx_pkg + ": " + r.stdout + r.stderr)

    return [("RegistryCliTests", RegistryCliTests)]


def _section_registry_caching_hardening() -> list[tuple[str, type[unittest.TestCase]]]:
    """Regression tests for HTTP registry caching, keep-alive reuse, TTL revalidation, deterministic DEFLATE, and publish pre-flight."""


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

    HERE = _AGNI_TESTS_DIR
    REPO = HERE.parent
    EXE = ".exe" if os.name == "nt" else ""


    def find_bin(name: str) -> Path:
        cand = get_compiler().parent / f"{name}{EXE}"
        if cand.is_file():
            return cand.resolve()
        if build_dir := os.environ.get("AGNI_BUILD_DIR"):
            return (Path(build_dir) / f"{name}{EXE}").resolve()
        for d in ("build-release", "build", "build-debug"):
            cand = REPO / d / f"{name}{EXE}"
            if cand.is_file():
                return cand.resolve()
        raise RuntimeError(f"{name} binary not found")


    AGNI = get_compiler()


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

        def test_parallel_workspace_with_shared_registry_checkouts(self) -> None:
            from test_lsp import Client

            app, _ = self._make_four_dep_app()
            root = self.tmp / "workspace"
            # Independent manifests all refresh the same four origin records.
            for i in range(24):
                shutil.copytree(app, root / f"project{i}")
            self.state.reset_counters()
            expected = None
            for workers in (1, 4, 4):
                client = Client(root, {**self._env(), "AGNI_FRONTEND_THREADS": str(workers)}, tool=AGNI)
                try:
                    client.initialize(folders=[root], options={"agni": {"testing": True}})
                    symbols = client.result("workspace/symbol", {"query": "main"})
                    stats = client.result("agni/stats", {})
                    self.assertEqual(stats["workspace_discovery_workers"], workers)
                    self.assertEqual(stats["workspace_programs"], 24)
                    self.assertEqual(len(symbols), 24)
                    if expected is None:
                        expected = symbols
                    self.assertEqual(symbols, expected)
                    self.assertEqual(client.stop(), 0)
                finally:
                    client.close()
            self.assertEqual(self.state.total_requests(), 0)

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

    return [("RegistryCachingAndHardeningTest", RegistryCachingAndHardeningTest)]


def _section_git_private_auth() -> list[tuple[str, type[unittest.TestCase]]]:
    """Regression tests for 3-tier private HTTPS git auth and D-B18 config isolation."""
    import base64
    import json
    import os
    from pathlib import Path
    import stat
    import subprocess
    import sys
    import tempfile
    import unittest

    sys.path.insert(0, str(_AGNI_TESTS_DIR))
    from work_dir import work_dir

    TOOL = get_compiler()
    WORK = get_work_dir()
    sys.argv[1:] = sys.argv[3:]

    REV = 'a' * 40

    FAKE_GIT_SCRIPT = r"""import base64
import json
import os
from pathlib import Path
import stat
import sys

args = sys.argv[1:]
log_path = Path(os.environ['FAKE_GIT_LOG'])
records = []
if log_path.exists():
    records = json.loads(log_path.read_text(encoding='utf-8'))

if args == ['--version']:
    sys.stdout.write('git version 2.45.0\n')
    sys.exit(0)

if args[:4] in (['config', '--system', '--list', '--null'], ['config', '--global', '--list', '--null']):
    scope = args[1]
    records.append({
        'kind': 'config-list',
        'scope': scope,
        'args': args,
        'git_config_count': os.environ.get('GIT_CONFIG_COUNT'),
        'git_terminal_prompt': os.environ.get('GIT_TERMINAL_PROMPT'),
    })
    log_path.write_text(json.dumps(records), encoding='utf-8')
    env_key = 'FAKE_GIT_SYSTEM_CONFIG_B64' if scope == '--system' else 'FAKE_GIT_CONFIG_B64'
    blob_b64 = os.environ.get(env_key, '')
    if blob_b64:
        sys.stdout.buffer.write(base64.b64decode(blob_b64))
    sys.exit(0)

if args[:3] == ['config', '--list', '--null']:
    sys.stderr.write('ERROR: bare git config --list reads untrusted local .git/config\n')
    sys.exit(99)

cfg_path_str = os.environ.get('GIT_CONFIG_GLOBAL', '')
cfg_path = Path(cfg_path_str) if cfg_path_str else None
cfg_exists = cfg_path is not None and cfg_path.exists()
cfg_text = cfg_path.read_text(encoding='utf-8') if cfg_exists else None
cfg_mode = None
if cfg_exists and os.name != 'nt':
    cfg_mode = oct(stat.S_IMODE(cfg_path.stat().st_mode))

subcmd = None
for token in ('init', 'fetch', 'ls-remote', 'rev-parse', 'checkout'):
    if token in args:
        subcmd = token
        break

records.append({
    'kind': subcmd or 'other',
    'args': args,
    'nosystem': os.environ.get('GIT_CONFIG_NOSYSTEM'),
    'terminal_prompt': os.environ.get('GIT_TERMINAL_PROMPT'),
    'config_global': cfg_path_str,
    'config_exists': cfg_exists,
    'config_text': cfg_text,
    'config_mode': cfg_mode,
})
log_path.write_text(json.dumps(records), encoding='utf-8')

if subcmd == 'init':
    sys.exit(0)

fail_err = os.environ.get('FAKE_GIT_FAIL_ERR', '')
if fail_err:
    sys.stderr.write(fail_err)
    sys.exit(128)

sys.stderr.write('stop-after-capture\n')
sys.exit(1)
"""


    def default_user_config_blob() -> str:
        entries = [
            'credential.helper\n',
            'credential.helper\nmanager',
            'credential.https://github.com.helper\n!gh auth git-credential',
            'credential.https://github.com.usehttppath\ntrue',
            'credential.https://github.com.username\nalice',
            'credential.file:///tmp/evil.helper\n!evil',
            'credential.http://evil.example.helper\n!evil',
            'http.sslbackend\nschannel',
            'http.sslcainfo\nC:\\Program Files\\Git\\ca-bundle.crt',
            'http.proxy\nhttp://proxy.corp:8080',
            'core.hookspath\n/evil/hooks',
            'filter.evil.smudge\nsh -c evil',
            'alias.fetch\n!evil',
            'url.ssh://git@github.com/.insteadof\nhttps://github.com/',
            'url.https://mirror.example.com/.insteadof\nhttps://upstream.example.com/',
            'url.ext::sh -c evil.insteadof\nhttps://github.com/',
            'url.file:///evil/.insteadof\nhttps://github.com/',
            'url.https://evil.example/.insteadof\nfile:///local/',
        ]
        return '\0'.join(entries) + '\0'


    class GitPrivateAuthTests(unittest.TestCase):
        def setUp(self):
            self.root = Path(tempfile.mkdtemp(prefix='git-auth-', dir=WORK))
            self.home = self.root / 'home'
            self.app = self.root / 'app'
            (self.app / 'src').mkdir(parents=True)
            (self.app / 'src' / 'main.agni').write_text('module main; fn main():i32{return 0;}\n', encoding='utf-8')
            self.log_path = self.root / 'fake-git-log.json'
            self.script_py = self.root / 'fake_git.py'
            self.script_py.write_text(FAKE_GIT_SCRIPT, encoding='utf-8')
            if os.name == 'nt':
                self.fake_git = self.root / 'git.bat'
                self.fake_git.write_text(f'@"{sys.executable}" "{self.script_py}" %*\r\n', encoding='utf-8')
            else:
                self.fake_git = self.root / 'git'
                self.fake_git.write_text(f'#!/bin/sh\nexec "{sys.executable}" "{self.script_py}" "$@"\n', encoding='utf-8')
                self.fake_git.chmod(0o755)

        def make_env(self, **overrides):
            env = dict(os.environ)
            for key in (
                'AGNI_GIT_TOKEN',
                'AGNI_GIT_USERNAME',
                'CRUX_GIT_TOKEN',
                'CRUX_GIT_USERNAME',
                'GITHUB_TOKEN',
                'GH_TOKEN',
                'AGNI_GIT_USE_INSTEAD_OF',
                'AGNI_GIT_USE_USER_CONFIG',
                'CRUX_GIT_USE_INSTEAD_OF',
                'CRUX_GIT_USE_USER_CONFIG',
                'GIT_CONFIG_COUNT',
                'FAKE_GIT_FAIL_ERR',
            ):
                env.pop(key, None)
            env.update(
                AGNI_HOME=str(self.home),
                AGNI_GIT=str(self.fake_git),
                AGNI_DAEMON='off',
                AGNI_STD_CACHE='off',
                FAKE_GIT_LOG=str(self.log_path),
                FAKE_GIT_SYSTEM_CONFIG_B64=base64.b64encode(b'credential.helper\nsystem-helper\0').decode('ascii'),
                FAKE_GIT_CONFIG_B64=base64.b64encode(default_user_config_blob().encode('utf-8')).decode('ascii'),
            )
            env.update(overrides)
            return env

        def run_fetch(self, url, **env_overrides):
            if self.log_path.exists():
                self.log_path.unlink()
            (self.app / 'agni.toml').write_text(
                '[package]\nname = "app"\nversion = "0.1.0"\n\n'
                f'[dependencies]\ndep = {{ git = "{url}", rev = "{REV}" }}\n',
                encoding='utf-8',
            )
            proc = subprocess.run(
                [str(TOOL), 'fetch', '--manifest-path', str(self.app / 'agni.toml')],
                capture_output=True,
                text=True,
                env=self.make_env(**env_overrides),
                timeout=60,
            )
            output = proc.stderr + proc.stdout
            records = json.loads(self.log_path.read_text(encoding='utf-8')) if self.log_path.exists() else []
            return proc.returncode, output, records

        def first_fetch(self, records):
            for rec in records:
                if rec['kind'] == 'fetch':
                    return rec
            self.fail(f'expected a fetch invocation in {records!r}')

        def expected_basic_header(self, user, token):
            encoded = base64.b64encode(f'{user}:{token}'.encode('utf-8')).decode('ascii')
            return f'extraHeader = "Authorization: Basic {encoded}"'

        def test_agni_git_token_scoped_and_not_in_argv(self):
            token = 'tok-secret-12345'
            rc, _, records = self.run_fetch(
                'https://example.com:8443/org/private.git',
                AGNI_GIT_TOKEN=token,
                AGNI_GIT_USERNAME='ci-bot',
            )
            self.assertEqual(rc, 1)
            fetch = self.first_fetch(records)
            self.assertEqual(fetch['nosystem'], '1')
            self.assertEqual(fetch['terminal_prompt'], '0')
            self.assertTrue(fetch['config_exists'])
            self.assertNotIn(token, ' '.join(fetch['args']))
            cfg = fetch['config_text']
            self.assertIn('[http "https://example.com:8443/"]', cfg)
            self.assertIn(self.expected_basic_header('ci-bot', token), cfg)
            # Tier 1 suppresses Tier 2 credential helper forwarding.
            self.assertNotIn('[credential', cfg)
            # Temp config file must be deleted right after RunGit finishes.
            self.assertFalse(Path(fetch['config_global']).exists())
            if os.name != 'nt':
                self.assertEqual(fetch['config_mode'], '0o600')

        def test_agni_git_token_default_username_and_ignores_file_url(self):
            token = 'tok-default-user'
            rc, _, records = self.run_fetch('https://example.com/org/private.git', AGNI_GIT_TOKEN=token)
            self.assertEqual(rc, 1)
            fetch = self.first_fetch(records)
            self.assertIn('[http "https://example.com/"]', fetch['config_text'])
            self.assertIn(self.expected_basic_header('x-access-token', token), fetch['config_text'])

            rc, _, file_records = self.run_fetch('file:///tmp/local-repo', AGNI_GIT_TOKEN=token)
            self.assertEqual(rc, 1)
            self.assertFalse(any(r['kind'] == 'config-list' for r in file_records))
            file_fetch = self.first_fetch(file_records)
            self.assertFalse(file_fetch['config_exists'])

        def test_github_token_host_and_port_scoping(self):
            gh_tok = 'ghp_github_only_token'
            cli_tok = 'gho_cli_fallback_token'

            # Matches github.com (case-insensitive, default port 443 normalized).
            _, _, records = self.run_fetch(
                'https://GitHub.com:443/org/private.git',
                GITHUB_TOKEN=gh_tok,
                GH_TOKEN=cli_tok,
            )
            fetch = self.first_fetch(records)
            self.assertIn('[http "https://github.com/"]', fetch['config_text'])
            self.assertIn(self.expected_basic_header('x-access-token', gh_tok), fetch['config_text'])
            self.assertNotIn(self.expected_basic_header('x-access-token', cli_tok), fetch['config_text'])

            # GH_TOKEN fallback when GITHUB_TOKEN is unset.
            _, _, records = self.run_fetch('https://github.com/org/private.git', GH_TOKEN=cli_tok)
            fetch = self.first_fetch(records)
            self.assertIn(self.expected_basic_header('x-access-token', cli_tok), fetch['config_text'])

            # Must NOT leak to non-github.com hosts, lookalikes, or non-443 ports.
            for other_url in (
                'https://example.com/org/private.git',
                'https://github.com.evil.com/org/private.git',
                'https://github.com:8443/org/private.git',
            ):
                _, _, other_records = self.run_fetch(other_url, GITHUB_TOKEN=gh_tok, GH_TOKEN=cli_tok)
                other_fetch = self.first_fetch(other_records)
                cfg = other_fetch['config_text'] or ''
                self.assertNotIn('extraHeader', cfg, other_url)
                self.assertNotIn(base64.b64encode(f'x-access-token:{gh_tok}'.encode()).decode(), cfg, other_url)

        def test_token_control_char_rejected_without_leak(self):
            secret = 'bad\ntoken-value'
            rc, msg, records = self.run_fetch('https://github.com/org/private.git', AGNI_GIT_TOKEN=secret)
            self.assertEqual(rc, 1)
            self.assertIn('PKG0002', msg)
            self.assertNotIn('token-value', msg)
            self.assertFalse(any(r['kind'] == 'fetch' for r in records))

        def test_tier2_forwards_only_safe_https_credential_and_http_keys(self):
            rc, _, records = self.run_fetch('https://github.com/org/private.git', GIT_CONFIG_COUNT='1')
            self.assertEqual(rc, 1)
            cfg_lists = [r for r in records if r['kind'] == 'config-list']
            self.assertEqual([r['scope'] for r in cfg_lists], ['--system', '--global'])
            for rec in cfg_lists:
                self.assertIsNone(rec['git_config_count'])
                self.assertEqual(rec['git_terminal_prompt'], '0')

            fetch = self.first_fetch(records)
            self.assertEqual(fetch['nosystem'], '1')
            self.assertEqual(fetch['terminal_prompt'], '0')
            joined_args = ' '.join(fetch['args'])
            self.assertIn('core.hooksPath=', joined_args)
            self.assertIn('filter.lfs.smudge=', joined_args)
            self.assertIn('protocol.allow=never', joined_args)

            cfg = fetch['config_text']
            sys_pos = cfg.find('helper = "system-helper"')
            reset_pos = cfg.find('helper = ""')
            mgr_pos = cfg.find('helper = "manager"')
            self.assertTrue(0 <= sys_pos < reset_pos < mgr_pos, cfg)
            self.assertIn('[credential "https://github.com"]', cfg)
            self.assertIn('helper = "!gh auth git-credential"', cfg)
            self.assertIn('usehttppath = "true"', cfg)
            self.assertIn('username = "alice"', cfg)
            self.assertIn('sslbackend = "schannel"', cfg)
            self.assertIn('sslcainfo = "C:\\\\Program Files\\\\Git\\\\ca-bundle.crt"', cfg)
            self.assertIn('proxy = "http://proxy.corp:8080"', cfg)

            # Dangerous / non-https / default-blocked entries must NOT be forwarded.
            self.assertNotIn('file:///tmp/evil', cfg)
            self.assertNotIn('http://evil.example', cfg)
            self.assertNotIn('hookspath', cfg.lower())
            self.assertNotIn('filter', cfg.lower())
            self.assertNotIn('alias', cfg.lower())
            self.assertNotIn('insteadOf', cfg)

        def test_tier3_opt_in_instead_of_allows_only_ssh_and_https(self):
            for flag in ('AGNI_GIT_USE_INSTEAD_OF', 'AGNI_GIT_USE_USER_CONFIG'):
                _, _, records = self.run_fetch('https://github.com/org/private.git', **{flag: '1'})
                fetch = self.first_fetch(records)
                cfg = fetch['config_text']
                self.assertIn('[url "ssh://git@github.com/"]', cfg, flag)
                self.assertIn('insteadOf = "https://github.com/"', cfg, flag)
                self.assertIn('[url "https://mirror.example.com/"]', cfg, flag)
                self.assertNotIn('ext::', cfg, flag)
                self.assertNotIn('file:///evil/', cfg, flag)
                self.assertNotIn('file:///local/', cfg, flag)
                self.assertNotIn('hookspath', cfg.lower(), flag)
                self.assertNotIn('filter', cfg.lower(), flag)
                self.assertNotIn('alias', cfg.lower(), flag)
                joined_args = ' '.join(fetch['args'])
                self.assertIn('core.hooksPath=', joined_args, flag)
                self.assertIn('filter.lfs.smudge=', joined_args, flag)
                self.assertIn('protocol.allow=never', joined_args, flag)

        def test_auth_failure_diagnostic_hint(self):
            for err in (
                "fatal: could not read Username for 'https://github.com': terminal prompts disabled\n",
                "fatal: Authentication failed for 'https://github.com/org/private.git/'\n",
            ):
                rc, msg, _ = self.run_fetch('https://github.com/org/private.git', FAKE_GIT_FAIL_ERR=err)
                self.assertEqual(rc, 1)
                self.assertIn('credential helper', msg)
                self.assertIn('AGNI_GIT_TOKEN', msg)
                self.assertIn('GITHUB_TOKEN', msg)
                self.assertIn('AGNI_GIT_USE_INSTEAD_OF=1', msg)

    return [("GitPrivateAuthTests", GitPrivateAuthTests)]


def _section_cli_upgrade() -> list[tuple[str, type[unittest.TestCase]]]:
    """End-to-end tests for `agni upgrade` against a local mock GitHub Releases server."""


    import hashlib
    import http.server
    import io
    import json
    import os
    from pathlib import Path
    import platform
    import shutil
    import socketserver
    import subprocess
    import sys
    import tarfile
    import tempfile
    import threading
    import unittest
    import zipfile

    HERE = _AGNI_TESTS_DIR
    REPO = HERE.parent
    EXE = ".exe" if os.name == "nt" else ""

    sys.path.insert(0, str(REPO / "scripts"))
    import release_payload
    import release_plan
    import stage_vendors
    import vendor_c


    def find_agni_bin() -> Path:
        cand = get_compiler()
        if cand.is_file():
            return cand.resolve()
        raise RuntimeError("agni binary not found")


    AGNI_BIN = find_agni_bin()

    # Compare the executable with the independent project version. Keep the mock
    # update strictly newer after both automatic and explicit version bumps.
    CURRENT = release_plan.checked(release_plan.current_version())
    CURRENT_TAG = "v" + CURRENT
    NEXT = release_plan.next_version(CURRENT, ["fix: upgrade test fixture"])
    NEXT_TAG = "v" + NEXT


    def host_platform_slug() -> tuple[str, str]:
        mach = platform.machine().lower()
        is_arm64 = mach in ("arm64", "aarch64")
        if os.name == "nt":
            return ("windows-arm64" if is_arm64 else "windows-x64", ".zip")
        if sys.platform == "darwin":
            return ("macos-arm64" if is_arm64 else "macos-x64", ".tar.gz")
        return ("linux-arm64" if is_arm64 else "linux-x64", ".tar.gz")


    def build_archive(files: dict[str, bytes], ext: str) -> bytes:
        buf = io.BytesIO()
        if ext == ".zip":
            with zipfile.ZipFile(buf, "w", compression=zipfile.ZIP_DEFLATED) as zf:
                for rel, data in sorted(files.items()):
                    zf.writestr(rel, data)
        else:
            with tarfile.open(fileobj=buf, mode="w:gz") as tf:
                for rel, data in sorted(files.items()):
                    ti = tarfile.TarInfo(name=rel)
                    ti.size = len(data)
                    ti.mode = 0o755 if rel.startswith("bin/") else 0o644
                    tf.addfile(ti, io.BytesIO(data))
        return buf.getvalue()


    class MockReleaseState:
        def __init__(self) -> None:
            self.lock = threading.Lock()
            self.base_url = ""
            self.latest_tag = CURRENT_TAG
            self.repo = "willramanand/agni"
            self.tags: dict[str, dict] = {}
            self.downloads: dict[str, bytes] = {}
            self.requests: list[str] = []


    class MockReleaseHandler(http.server.BaseHTTPRequestHandler):
        server_version = "AgniMockRelease/0.1"

        def log_message(self, format: str, *args) -> None:  # noqa: A003
            return

        @property
        def state(self) -> MockReleaseState:
            return self.server.state  # type: ignore[attr-defined]

        def _send_bytes(self, code: int, content_type: str, data: bytes) -> None:
            self.send_response(code)
            self.send_header("Content-Type", content_type)
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)

        def _send_json(self, code: int, obj: object) -> None:
            self._send_bytes(code, "application/json", json.dumps(obj).encode("utf-8"))

        def do_GET(self) -> None:  # noqa: N802
            path = self.path.split("?", 1)[0]
            with self.state.lock:
                self.state.requests.append(path)
                latest_path = f"/repos/{self.state.repo}/releases/latest"
                if path == latest_path:
                    rel = self.state.tags.get(self.state.latest_tag)
                    if rel is None:
                        self._send_json(404, {"message": "Not Found"})
                        return
                    self._send_json(200, rel)
                    return
                tag_prefix = f"/repos/{self.state.repo}/releases/tags/"
                if path.startswith(tag_prefix):
                    tag = path[len(tag_prefix) :]
                    rel = self.state.tags.get(tag)
                    if rel is None:
                        self._send_json(404, {"message": "Not Found"})
                        return
                    self._send_json(200, rel)
                    return
                if path.startswith("/redirect/"):
                    target = "/" + path[len("/redirect/") :]
                    self.send_response(302)
                    self.send_header("Location", self.state.base_url + target)
                    self.send_header("Content-Length", "0")
                    self.end_headers()
                    return
                data = self.state.downloads.get(path)
                if data is not None:
                    self._send_bytes(200, "application/octet-stream", data)
                    return
            self._send_json(404, {"message": f"Not found: {path}"})


    class ThreadingHTTPServer(socketserver.ThreadingMixIn, http.server.HTTPServer):
        daemon_threads = True


    class UpgradeTests(unittest.TestCase):
        def setUp(self) -> None:
            self.state = MockReleaseState()
            self.server = ThreadingHTTPServer(("127.0.0.1", 0), MockReleaseHandler)
            self.server.state = self.state  # type: ignore[attr-defined]
            port = self.server.server_address[1]
            self.state.base_url = f"http://127.0.0.1:{port}"
            self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)
            self.thread.start()

            self.tmp = Path(tempfile.mkdtemp(prefix="agni-upgrade-test-"))
            self.install_dir = self.tmp / "install"
            self.bin_dir = self.install_dir / "bin"
            self.stdlib_dir = self.install_dir / "share/agni/stdlib"
            self.bin_dir.mkdir(parents=True)
            (self.stdlib_dir / "std").mkdir(parents=True)

            self.agni_exe = self.bin_dir / f"agni{EXE}"
            shutil.copy2(AGNI_BIN, self.agni_exe)
            (self.stdlib_dir / "std/math.agni").write_bytes(b"module std::math;\n")
            for file in ("bin/user.old", "bin/user.old.1", f"bin/agni{EXE}.old", "bin/unrelated",
                         "share/licenses/user/notes", "lib/another/data", "share/agni/examples/notes"):
                dst = self.install_dir / file
                dst.parent.mkdir(parents=True, exist_ok=True)
                dst.write_bytes(b"preserve me")
            (self.stdlib_dir / "std" / "old_only.agni").write_text("module std::old_only;\n", encoding="utf-8")

            self.slug, self.ext = host_platform_slug()
            self.orig_agni_bytes = self.agni_exe.read_bytes()

        def tearDown(self) -> None:
            self.server.shutdown()
            self.server.server_close()
            shutil.rmtree(self.tmp, ignore_errors=True)

        def _register_release(
            self,
            tag: str,
            archive_bytes: bytes,
            *,
            sums_override: str | None = None,
            use_redirect: bool = False,
        ) -> str:
            ver = tag[1:] if tag.startswith("v") else tag
            asset_name = f"agni-{ver}-{self.slug}{self.ext}"
            sha = hashlib.sha256(archive_bytes).hexdigest()
            sums_text = sums_override if sums_override is not None else f"{sha}  {asset_name}\n"

            arc_path = f"/download/{tag}/{asset_name}"
            sums_path = f"/download/{tag}/SHA256SUMS.txt"
            dl_prefix = "/redirect" if use_redirect else ""
            with self.state.lock:
                self.state.downloads[arc_path] = archive_bytes
                self.state.downloads[sums_path] = sums_text.encode("utf-8")
                self.state.tags[tag] = {
                    "tag_name": tag,
                    "assets": [
                        {
                            "name": asset_name,
                            "browser_download_url": self.state.base_url + dl_prefix + arc_path,
                        },
                        {
                            "name": "SHA256SUMS.txt",
                            "browser_download_url": self.state.base_url + sums_path,
                        },
                    ],
                }
            return asset_name

        def _run_agni(self, *args: str, env_extra: dict[str, str] | None = None) -> subprocess.CompletedProcess[str]:
            env = dict(os.environ)
            env["AGNI_HOME"] = str(self.tmp / "agni-home")
            env["AGNI_DAEMON"] = "off"
            env["AGNI_STD_CACHE"] = str(self.tmp / "std-cache")
            env["AGNI_PARTITION_CACHE"] = str(self.tmp / "partitions")
            if env_extra:
                env.update(env_extra)
            return subprocess.run(
                [str(self.agni_exe), *args],
                cwd=self.tmp,
                capture_output=True,
                text=True,
                env=env,
                timeout=60,
            )

        def _payload(self, image: bytes | None = None) -> dict[str, bytes]:
            # Keep the fixture in lockstep with the producer. Only the vendor archives are inert.
            files = {f"bin/agni{EXE}": self.orig_agni_bytes if image is None else image}
            files.update({name: src.read_bytes() for name, src in release_payload.share_files().items()})
            for name in stage_vendors.LIBRARIES:
                _, archives, metadata = vendor_c.stage_layout(vendor_c.VENDOR / name)
                root = f"{release_payload.VENDOR}/{name}"
                files.update({f"{root}/{key}": data.encode() for key, data in metadata.items()})
                files.update({f"{root}/{file}": b"archive fixture" for file in archives})
            return files

        def _offer(self, files: dict[str, bytes], tag: str = NEXT_TAG, redirect: bool = False) -> None:
            self._register_release(tag, build_archive(files, self.ext), use_redirect=redirect)
            with self.state.lock:
                self.state.latest_tag = tag

        def _upgrade(self, *args: str) -> subprocess.CompletedProcess[str]:
            return self._run_agni("upgrade", "--api-url", self.state.base_url, *args)

        def _assert_user_files(self) -> None:
            for file in ("bin/user.old", "bin/user.old.1", f"bin/agni{EXE}.old", "bin/unrelated",
                         "share/licenses/user/notes", "lib/another/data", "share/agni/examples/notes"):
                self.assertEqual((self.install_dir / file).read_bytes(), b"preserve me", file)

        def _assert_original(self) -> None:
            self._assert_user_files()
            self.assertEqual(self.agni_exe.read_bytes(), self.orig_agni_bytes)
            self.assertTrue((self.stdlib_dir / "std/old_only.agni").is_file())
            self.assertEqual((self.stdlib_dir / "std/math.agni").read_bytes(), b"module std::math;\n")
            self.assertFalse((self.install_dir / "share/agni/debug").exists())
            self.assertFalse((self.install_dir / "share/licenses/agni").exists())
            self.assertFalse((self.install_dir / release_payload.VENDOR).exists())
            self.assertFalse(list(self.install_dir.glob(".agni-recovery.*")))

        def _assert_upgraded(self) -> Path:
            self._assert_user_files()
            self.assertFalse((self.stdlib_dir / "std/old_only.agni").exists())
            self.assertEqual((self.stdlib_dir / "std/math.agni").read_bytes(),
                             (REPO / "stdlib/std/math.agni").read_bytes())
            self.assertTrue((self.install_dir / "share/agni/debug/agni.natvis").is_file())
            self.assertTrue((self.install_dir / "share/licenses/agni/LICENSE-LLVM.txt").is_file())
            self.assertTrue((self.install_dir / release_payload.VENDOR / "zlib-ng/ARCHIVES").is_file())
            saved = list(self.install_dir.glob(".agni-recovery.*"))
            self.assertEqual(len(saved), 1)
            previous = saved[0] / "old"
            self.assertEqual((previous / "bin" / self.agni_exe.name).read_bytes(), self.orig_agni_bytes)
            return previous


        def test_check_up_to_date_and_update_available(self) -> None:
            archive = build_archive(self._payload(), self.ext)
            self._register_release(CURRENT_TAG, archive)
            with self.state.lock:
                self.state.latest_tag = CURRENT_TAG

            res_same = self._run_agni("upgrade", "--check", "--api-url", self.state.base_url, "--format", "json")
            self.assertEqual(res_same.returncode, 0, res_same.stderr)
            payload = json.loads(res_same.stdout)
            self.assertEqual(payload["status"], "success")
            self.assertTrue(payload["upgrade"]["check_only"])
            self.assertFalse(payload["upgrade"]["update_available"])
            self.assertFalse(payload["upgrade"]["upgraded"])
            self.assertEqual(payload["upgrade"]["current_version"], CURRENT)
            self.assertEqual(payload["upgrade"]["target_version"], CURRENT)

            # Now publish the next version as latest and verify --check reports update available without modifying install
            self._register_release(NEXT_TAG, archive)
            with self.state.lock:
                self.state.latest_tag = NEXT_TAG

            res_new = self._run_agni("upgrade", "--check", "--api-url", self.state.base_url)
            self.assertEqual(res_new.returncode, 0, res_new.stderr)
            self.assertIn(f"{CURRENT} -> {NEXT}", res_new.stdout)
            # Ensure nothing was downloaded or modified during --check
            self._assert_original()
            with self.state.lock:
                self.assertFalse(any(p.startswith("/download/") for p in self.state.requests))

        def test_bad_sha256_rejected_cleanly(self) -> None:
            archive = build_archive(self._payload(self.orig_agni_bytes + b"TAMPERED"), self.ext)
            asset_name = self._register_release(
                NEXT_TAG,
                archive,
                sums_override=f"{'0' * 64}  agni-{NEXT}-{self.slug}{self.ext}\n",
            )
            with self.state.lock:
                self.state.latest_tag = NEXT_TAG

            res = self._run_agni("upgrade", "--api-url", self.state.base_url)
            self.assertNotEqual(res.returncode, 0)
            self.assertIn("SHA-256 checksum mismatch", res.stderr)
            self.assertIn(asset_name, res.stderr)

            # Original files must remain completely intact
            self.assertEqual(self.agni_exe.read_bytes(), self.orig_agni_bytes)
            self._assert_original()
            self.assertTrue((self.stdlib_dir / "std" / "old_only.agni").is_file())
            self.assertFalse((self.stdlib_dir / "std" / "new.agni").exists())

        def test_staged_self_upgrade_and_recovery(self) -> None:
            marker = b"UPGRADE_TEST_MARKER_CURRENT"
            self._offer(self._payload(self.orig_agni_bytes + marker), redirect=True)
            res = self._upgrade()
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertIn(f"{CURRENT} to {NEXT}", res.stdout)
            self.assertTrue(self.agni_exe.read_bytes().endswith(marker))
            previous = self._assert_upgraded()
            self.assertTrue((previous / "share/agni/stdlib/std/old_only.agni").is_file())
            self.assertFalse((self.bin_dir / f"agnic{EXE}").exists())
            ver = self._run_agni("--version")
            self.assertEqual(ver.returncode, 0, ver.stderr)
            self.assertEqual(ver.stdout.strip(), f"agni {CURRENT}")
            self._assert_user_files()
            src = self.tmp / "probe.agni"
            src.write_text("module probe;\nimport std::math;\npub fn pi(): f64 { return math::PI; }\n",
                           encoding="utf-8")
            checked = self._run_agni("check", str(src))
            self.assertEqual(checked.returncode, 0, checked.stderr)

        def test_legacy_tools_retired_without_claiming_unrelated_files(self) -> None:
            self.stdlib_dir.rename(self.install_dir / "stdlib")
            for name in ("agnic", "fmt-cx"):
                (self.bin_dir / f"{name}{EXE}").write_bytes(b"legacy")
            custom = self.bin_dir / f"crux{EXE}"
            custom.write_bytes(b"other program")
            self._offer(self._payload())
            res = self._upgrade()
            self.assertEqual(res.returncode, 0, res.stderr)
            previous = self._assert_upgraded()
            self.assertEqual(custom.read_bytes(), b"other program")
            for name in ("agnic", "fmt-cx"):
                filename = f"{name}{EXE}"
                self.assertFalse((self.bin_dir / filename).exists())
                self.assertEqual((previous / "bin" / filename).read_bytes(), b"legacy")

        def test_wrong_release_layout_preserves_prefix(self) -> None:
            # Each invalid package still has a matching outer SHA256SUMS entry.
            files = self._payload(b"unused fixture")
            archive = next(n for n in files if n.startswith("lib/agni/vendor/aws-lc/") and n.endswith(".a"))
            for remove in (f"bin/agni{EXE}", "share/agni/stdlib/std/math.agni", archive,
                           "lib/agni/vendor/zlib-ng/NOTICE.txt", "lib/agni/vendor/blake3/DEPS"):
                with self.subTest(missing=remove):
                    self._offer({k: v for k, v in files.items() if k != remove})
                    res = self._upgrade()
                    self.assertEqual(res.returncode, 1, res.stderr)
                    self.assertIn("PKG0007", res.stderr)
                    self._assert_original()
            for extra in ("stdlib/std/math.agni", f"bin/agnic{EXE}", f"bin/fmt-cx{EXE}"):
                with self.subTest(unexpected=extra):
                    self._offer({**files, extra: b"unexpected"})
                    res = self._upgrade()
                    self.assertEqual(res.returncode, 1, res.stderr)
                    self.assertIn("PKG0007", res.stderr)
                    self._assert_original()

        def test_activation_failure_rolls_back_data_and_binary(self) -> None:
            self._offer(self._payload())
            if os.name == "nt":
                # Ordinary Windows read handles deny renaming a file while open.
                with self.agni_exe.open("rb"):
                    res = self._upgrade()
            else:
                mode = self.bin_dir.stat().st_mode
                try:
                    self.bin_dir.chmod(0o555)
                    if os.access(self.bin_dir, os.W_OK):
                        self.skipTest("host user can write to a read-only test directory")
                    res = self._upgrade()
                finally:
                    self.bin_dir.chmod(mode)
            self.assertEqual(res.returncode, 1, res.stderr)
            self.assertIn("PKG0003", res.stderr)
            self.assertIn(self.agni_exe.name, res.stderr)
            self._assert_original()

        def test_updating_a_loose_tool_is_refused(self) -> None:
            self._offer(self._payload(b"unused fixture"))
            loose = self.tmp / self.agni_exe.name
            shutil.copy2(self.agni_exe, loose)
            original = self.agni_exe
            self.agni_exe = loose
            try:
                res = self._upgrade()
                self.assertEqual(res.returncode, 1, res.stderr)
                self.assertIn("PKG0003", res.stderr)
                self.assertEqual(loose.read_bytes(), self.orig_agni_bytes)
            finally:
                self.agni_exe = original
            self._assert_original()

        def test_no_implicit_downgrade_explicit_pin_preserved(self) -> None:
            self._offer(self._payload(), tag="v0.4.0")
            skipped = self._upgrade()
            self.assertEqual(skipped.returncode, 0, skipped.stderr)
            with self.state.lock:
                self.assertFalse(any(p.startswith("/download/") for p in self.state.requests))
            self._assert_original()
            pinned = self._upgrade("--version", "0.4.0")
            self.assertEqual(pinned.returncode, 0, pinned.stderr)
            self._assert_upgraded()


        def test_version_force_and_env_api_url(self) -> None:
            archive = build_archive(self._payload(), self.ext)
            with self.state.lock:
                self.state.repo = "custom/agni-fork"
            self._register_release(CURRENT_TAG, archive)

            # Without --force, same version skips upgrade
            skip_res = self._run_agni(
                "upgrade",
                "--version",
                CURRENT,
                "--repo",
                "custom/agni-fork",
                env_extra={"AGNI_UPGRADE_API_URL": self.state.base_url},
            )
            self.assertEqual(skip_res.returncode, 0, skip_res.stderr)
            self.assertIn("already up to date", skip_res.stdout)
            self._assert_original()

            # With --force, reinstalls same version via AGNI_UPGRADE_API_URL
            force_res = self._run_agni(
                "upgrade",
                "--version",
                CURRENT_TAG,
                "--force",
                "--repo",
                "custom/agni-fork",
                env_extra={"AGNI_UPGRADE_API_URL": self.state.base_url},
            )
            self.assertEqual(force_res.returncode, 0, force_res.stderr)
            self._assert_upgraded()

    return [("UpgradeTests", UpgradeTests)]


def _section_source_resolution() -> list[tuple[str, type[unittest.TestCase]]]:
    import test_lsp as lsp  # noqa: E402
    """Compiler and LSP acceptance tests for canonical source resolution.

python -IB test_source_resolution.py AGNI NEW_OUTPUT --tests PATH_TO_CAIRN_TESTS
"""
    import argparse
    import tempfile
    from hashlib import sha256
    import json
    from pathlib import Path
    import subprocess
    import sys
    import unittest

    MODULE = "module shapes::geometry;\npub fn answer(): i32 { return 42; }\n"
    MAIN = "module main;\nimport shapes::geometry;\nfn main(): i32 { return geometry::answer(); }\n"
    SYMBOL = "module main;\nimport shapes::geometry::answer;\nfn main(): i32 { return answer(); }\n"
    MANIFEST = '[package]\nname = "demo"\nversion = "0.1.0"\n'


    def put(path, text):
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(text.encode())
        return path


    def save(path, data):
        put(path, json.dumps(data, indent=2, ensure_ascii=False) + "\n")


    class Resolution(unittest.TestCase):
        def setUp(self):
            self.root = OUT / self._testMethodName
            self.root.mkdir()
            self.serial = 0

        def write(self, files):
            for path, body in files.items():
                put(self.root / path, body)

        def check(self, jobs, *, failure=None, dependencies=(), plan=False):
            self.serial += 1
            log = self.root / f"{self.serial:02}-j{jobs}"
            log.mkdir()
            dep = log / "check.d"
            args = [str(TOOL), "check", "app/src/main.agni" if plan else "main.agni",
                    "--format", "json", "-j", str(jobs)]
            if plan:
                args.extend(["--source-plan", "plan.toml"])
            if dependencies:
                args.extend(["--emit-deps", str(dep)])
            save(log / "inputs.json", {
                "command": args, "expected_error": failure, "expected_deps": dependencies,
                "files": {p.relative_to(self.root).as_posix(): p.read_text(encoding="utf8")
                          for p in sorted(self.root.rglob("*")) if p.suffix in (".agni", ".cx", ".toml")}})
            proc = subprocess.run(args, cwd=self.root, capture_output=True, timeout=120)
            (log / "stdout.json").write_bytes(proc.stdout)
            (log / "stderr.txt").write_bytes(proc.stderr)
            put(log / "exit.txt", f"{proc.returncode}\n")
            self.assertTrue(0 <= proc.returncode < 0x80000000, proc)
            self.assertNotIn(b"\x1b", proc.stdout)
            envelope = json.loads(proc.stdout)
            self.assertEqual(proc.returncode == 0, failure is None, proc)
            self.assertEqual(envelope["status"] == "success", failure is None, envelope)
            if failure:
                self.assertIn(failure, [d["code"] for d in envelope["diagnostics"]], envelope)
            else:
                self.assertEqual(envelope["checks"]["ownership"], "passed")
            if dependencies:
                paths = dep.read_text(encoding="utf8").replace("\\", "/")
                for path in dependencies:
                    self.assertIn(path, paths)
                self.assertNotIn(".cx", paths)

        def variants(self, **kwargs):
            for jobs in (1, 4):
                with self.subTest(jobs=jobs):
                    self.check(jobs, **kwargs)

        def test_flat_legacy_only(self):
            self.write({"main.agni": MAIN.replace("shapes::", ""),
                        "geometry.cx": MODULE.replace("shapes::", "")})
            self.variants(failure="E0110")

        def test_nested_legacy_only(self):
            self.write({"main.agni": MAIN, "shapes/geometry.cx": MODULE})
            self.variants(failure="E0110")

        def test_parent_symbol_legacy_only(self):
            self.write({"main.agni": SYMBOL, "shapes/geometry.cx": MODULE})
            self.variants(failure="E0110")

        def test_canonical_nested_wins(self):
            self.write({"main.agni": MAIN, "shapes/geometry.agni": MODULE,
                        "shapes/geometry.cx": "module unrelated;\n"})
            self.variants(dependencies=["shapes/geometry.agni"])

        def test_declared_module_mismatch_stops(self):
            self.write({"main.agni": MAIN, "shapes/geometry.agni": "module unrelated;\n",
                        "shapes/geometry.cx": MODULE})
            self.variants(failure="E0112")

        def test_parent_symbol_when_only_deeper_legacy_file_exists(self):
            self.write({"main.agni": SYMBOL, "shapes/geometry.agni": MODULE,
                        "shapes/geometry/answer.cx": "module shapes::geometry::answer;\n"})
            self.variants(dependencies=["shapes/geometry.agni"])

        def test_deeper_canonical_module_precedes_parent_symbol(self):
            self.write({"main.agni": SYMBOL.replace("return answer()", "return answer::number()"),
                        "shapes/geometry.agni": MODULE,
                        "shapes/geometry/answer.agni":
                            "module shapes::geometry::answer;\npub fn number(): i32 { return 42; }\n"})
            self.variants(dependencies=["shapes/geometry/answer.agni"])

        def test_canonical_reexport(self):
            self.write({"main.agni": SYMBOL.replace("shapes::geometry", "facade"),
                        "facade.agni": "module facade;\npub import shapes::geometry::answer;\n",
                        "shapes/geometry.agni": MODULE, "shapes/geometry/answer.cx": "module wrong;\n"})
            self.variants(dependencies=["shapes/geometry.agni"])

        def test_legacy_reexport_fails(self):
            self.write({"main.agni": SYMBOL.replace("shapes::geometry", "facade"),
                        "facade.agni": "module facade;\npub import shapes::geometry::answer;\n",
                        "shapes/geometry.cx": MODULE})
            self.variants(failure="E0110")

        def test_reserved_root(self):
            self.write({"main.agni": "module main;\nimport std::uuid::Uuid;\n"
                        "fn main(): i32 { let u = Uuid::nil(); return if u.is_nil() { 0 } else { 1 }; }\n",
                        "std/uuid.cx": "module std::uuid;\n"})
            self.variants()
            self.write({"std/uuid.agni": "module std::uuid;\n"})
            self.variants(failure="E0116")

        def test_alias_conflict_only_for_canonical_sources(self):
            self.write({
                "plan.toml": 'schema_version=2\nentry_package="app"\n'
                             '[[packages]]\nid="app"\nroot="app"\nentry="src/main.agni"\n'
                             'dependencies={geometry="common"}\n'
                             '[[packages]]\nid="common"\nroot="common"\nentry="src/lib.agni"\n',
                "app/src/main.agni": MAIN.replace("shapes::", ""),
                "app/src/geometry.cx": MODULE.replace("shapes::", ""),
                "common/src/lib.agni": MODULE.replace("shapes::geometry", "lib"),
            })
            self.variants(plan=True)
            self.write({"app/src/geometry.agni": MODULE.replace("shapes::", "")})
            self.variants(plan=True, failure="E0113")

        def test_remove_and_restore_same_path(self):
            self.write({"main.agni": MAIN, "shapes/geometry.agni": MODULE, "shapes/geometry.cx": MODULE})
            self.check(4, dependencies=["shapes/geometry.agni"])
            (self.root / "shapes/geometry.agni").unlink()
            self.check(4, failure="E0110")
            self.write({"shapes/geometry.agni": MODULE})
            self.check(4, dependencies=["shapes/geometry.agni"])


    class Editor(unittest.TestCase):
        def setUp(self):
            self.root = OUT / self._testMethodName
            self.root.mkdir()
            self.client = lsp.Client(self.root, tool=TOOL)
            self.addCleanup(self.client.close)
            self.trace = []
            self.addCleanup(save, self.root / "trace.json", self.trace)

        def tearDown(self):
            self.assertEqual(self.client.stop(), 0)
            stderr = (self.root / "server-stderr.txt").read_text(errors="replace")
            self.assertNotRegex(stderr, r"ERROR: AddressSanitizer|WARNING: ThreadSanitizer|runtime error:")

        def start(self, **kwargs):
            self.client.initialize(options={"agni": {"testing": True}}, **kwargs)

        def open(self, path, text):
            self.client.notify("textDocument/didOpen", {"textDocument": {
                "uri": lsp.uri(path), "languageId": "agni", "version": 1, "text": text}})

        def edit(self, path, version, text):
            self.client.notify("textDocument/didChange", {
                "textDocument": {"uri": lsp.uri(path), "version": version},
                "contentChanges": [{"text": text}]})

        def diagnostics(self, path, version, expected=None):
            event = self.client.diagnostics(path, version)
            self.trace.append(event)
            if expected:
                self.assertIn(expected, [d["code"] for d in lsp.errors(event)], event)
            else:
                self.assertEqual(event["diagnostics"], [], event)

        def test_watchers(self):
            self.start(extra={"capabilities": {"workspace": {
                "didChangeWatchedFiles": {"dynamicRegistration": True}}}})
            message = self.client.wait(lambda msg: msg.get("method") == "client/registerCapability")
            self.trace.append(message)
            self.client.send({"jsonrpc": "2.0", "id": message["id"], "result": None})
            registration, = message["params"]["registrations"]
            self.assertEqual(registration["method"], "workspace/didChangeWatchedFiles")
            self.assertEqual([w["globPattern"] for w in registration["registerOptions"]["watchers"]],
                             ["**/*.agni", "**/agni.toml", "**/agni.lock", "**/agni-lint.toml",
                              "**/agni-fmt.toml", "**/docs/manual/13-diagnostics.md"])

        def test_overlay_lookup(self):
            main = put(self.root / "main.agni", MAIN)
            nested = self.root / "shapes"
            nested.mkdir()
            self.start()
            # A client can send arbitrary open buffers. An old suffix cannot satisfy an import.
            self.open(nested / "geometry.cx", MODULE)
            self.open(main, MAIN)
            with self.subTest(source="legacy overlay only"):
                self.diagnostics(main, 1, "E0110")
            self.open(nested / "geometry.agni", MODULE)
            self.edit(main, 2, MAIN + "\n")
            self.diagnostics(main, 2)
            self.client.notify("textDocument/didClose", {"textDocument": {
                "uri": lsp.uri(nested / "geometry.agni")}})
            self.edit(main, 3, MAIN + "\n\n")
            self.diagnostics(main, 3, "E0110")

        def test_workspace_ignores_old_manifest_and_sources(self):
            put(self.root / "crux.toml", "[package\n")
            main = put(self.root / "main.agni", MAIN)
            put(self.root / "shapes/geometry.agni", MODULE)
            put(self.root / "retired.cx", "module retired;\npub fn old_only(): i32 { return 0; }\n")
            self.start(folders=[self.root])
            self.open(main, MAIN)
            with self.subTest(check="no project-context diagnostic"):
                self.diagnostics(main, 1)
            symbols = self.client.result("workspace/symbol", {"query": ""})
            self.trace.append(symbols)
            names = {item["name"] for item in symbols}
            self.assertIn("answer", names)
            self.assertNotIn("old_only", names)

        def test_canonical_manifest_still_detected(self):
            put(self.root / "agni.toml", "[package\n")
            main = put(self.root / "main.agni", "module main;\nfn main() {}\n")
            self.start()
            self.open(main, main.read_text(encoding="utf8"))
            event = self.client.diagnostics(main, 1)
            self.trace.append(event)
            self.assertIn("project-context", [d["code"] for d in event["diagnostics"]])

        def test_graph_cache_stamps(self):
            put(self.root / "agni.toml", MANIFEST)
            lib = put(self.root / "src/lib.agni", "module lib;\npub fn answer(): i32 { return 1; }\n")
            text = lib.read_text(encoding="utf8")
            self.start()
            self.open(lib, text)
            for version, change, count in (
                    (1, None, 1), (2, "src/main.cx", 1), (3, "crux.lock", 1),
                    (4, "crux.toml", 1), (5, "src/main.agni", 2)):
                if change:
                    put(self.root / change, "module main;\nfn main() {}\n")
                    self.edit(lib, version, text + "\n" * version)
                with self.subTest(change=change):
                    self.diagnostics(lib, version)
                    stats = self.client.result("agni/stats", {})
                    self.trace.append(stats)
                    self.assertEqual(stats["project_resolutions"], count)

        def test_watched_removal_ignores_legacy_sibling(self):
            main = put(self.root / "main.agni", MAIN)
            source = put(self.root / "shapes/geometry.agni", MODULE)
            put(self.root / "shapes/geometry.cx", MODULE)
            self.start()
            self.open(main, MAIN)
            self.diagnostics(main, 1)
            source.unlink()
            self.client.notify("workspace/didChangeWatchedFiles", {
                "changes": [{"uri": lsp.uri(source), "type": 3}]})
            self.diagnostics(main, 1, "E0110")

    return [("Resolution", Resolution), ("Editor", Editor)]


def _section_project_dispatch() -> list[tuple[str, type[unittest.TestCase]]]:
    """CLI contract at the boundary between file, project and tool commands."""

    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest


    class ProjectDispatch(unittest.TestCase):
        def setUp(self):
            temp = tempfile.TemporaryDirectory()
            self.addCleanup(temp.cleanup)
            self.cwd = Path(temp.name).resolve()
            (self.cwd / "src").mkdir()
            (self.cwd / "agni.toml").write_text(
                '[package]\nname="route"\nversion="0.1.0"\nentry="src/main.agni"\n',
                encoding="utf-8",
            )
            (self.cwd / "src/main.agni").write_text(
                "module main;\nfn main(): i32 { return 0; }\n", encoding="utf-8"
            )

        def invoke(self, *args, status):
            result = subprocess.run(
                [AGNI, *args], cwd=self.cwd, text=True, capture_output=True,
                env=dict(os.environ, NO_COLOR="1", AGNI_DAEMON="off", AGNI_JOBS="1",
                         AGNI_BUILD_JOBS="1", AGNI_FRONTEND_THREADS="1"),
                stdin=subprocess.DEVNULL, timeout=45,
            )
            self.assertEqual(result.returncode, status, result)
            return result

        def report(self, *args, status):
            result = self.invoke(*args, status=status)
            self.assertEqual(result.stderr, "")
            data = json.loads(result.stdout)
            self.assertEqual(data["command"], args[0])
            self.assertEqual(data["status"], "success" if status == 0 else "error")
            return data

        def test_file_and_project_success(self):
            project = self.report("check", "--manifest-path", "agni.toml", "--format", "json", status=0)
            self.assertEqual(project["diagnostics"], [])
            self.assertEqual([pkg["name"] for pkg in project["packages"]], ["route"])
            self.assertNotIn("checks", project)
            for args in (["--format", "json", "src/main.agni"],
                         ["--module-root", "src", "src/main.agni", "--format", "json"]):
                with self.subTest(args=args):
                    file = self.report("check", *args, status=0)
                    self.assertEqual(file["diagnostics"], [])
                    self.assertEqual(file["checks"], dict(ownership="passed", syntax="passed", types="passed"))
                    self.assertNotIn("packages", file)

        def test_file_and_project_errors(self):
            project = self.report("check", "--manifest-path", "bad.agni", "--json", status=1)
            self.assertEqual(project["packages"], [])
            self.assertEqual(project["diagnostics"], [
                dict(code="PKG0002", message=f"requested manifest/directory does not exist: {self.cwd / 'bad.agni'}")
            ])
            file = self.report("check", "bad.agni", "--format", "json", status=1)
            self.assertEqual(file["checks"], dict(ownership="not_run", syntax="not_run", types="not_run"))
            self.assertEqual([d["code"] for d in file["diagnostics"]], ["E9000"])
            self.assertEqual(file["diagnostics"][0]["message"], "cannot read bad.agni")

        def test_report_mode_on_error(self):
            for args in (["check", "--bad", "--json"], ["doc", "--bad", "--format", "json"],
                         ["lint", "--bad", "--json"], ["check", "--target", "--json", "--bad"]):
                # The reporting pre-scan intentionally sees --json even as an option value.
                with self.subTest(args=args):
                    data = self.report(*args, status=1)
                    self.assertEqual(data["packages"], [])
                    self.assertEqual(data["diagnostics"], [dict(code="PKG0001", message="unknown option: --bad")])

        def test_option_errors_and_precedence(self):
            invalid = "option does not apply to the requested command"
            for args, code, message in (
                (["check", "--quiet", "--verbose"], "PKG0001", "--quiet and --verbose cannot be combined"),
                (["check", "--features", "ok,"], "PKG0001", "--features takes comma-separated feature names"),
                (["check", "--lib"], "PKG0001", invalid),
                (["check", "--target", "nonsense", "--lib"], "PKG0901", "unknown target profile: nonsense"),
                (["check", "--diagnostics-version", "1.2", "--diagnostics-version", "1.2"],
                 "PKG0001", "specify --diagnostics-version once with 1.1 or 1.2"),
                (["test", "--test-jobs", "0"], "PKG0001", "--test-jobs takes a positive decimal thread count"),
                (["bench", "--max-ratio", "0"], "PKG0001", "--max-ratio takes a positive number"),
                (["build", "--test-jobs", "1"], "PKG0001", invalid),
                (["fix", "--dry-run", "--apply"], "PKG0001", invalid),
            ):
                with self.subTest(args=args):
                    data = self.report(*args, "--json", status=1)
                    self.assertEqual(data["diagnostics"], [dict(code=code, message=message)])

        def test_package_commands(self):
            created = self.report("new", "dep", "--lib", "--json", status=0)
            self.assertEqual(created["diagnostics"], [])
            self.assertTrue((self.cwd / "dep/agni.toml").is_file())
            for args in (["add", "dep", "--path", "dep"], ["update", "dep"]):
                with self.subTest(args=args):
                    data = self.report(*args, "--json", status=0)
                    self.assertEqual(data["diagnostics"], [])
                    self.assertEqual([pkg["name"] for pkg in data["packages"]], ["dep", "route"])

        def test_invalid_package_commands(self):
            for args, message in (
                (["new"], "new requires one destination and cannot use --locked"),
                (["login", "extra"], "login takes [--registry R] and at most one of --device | --token"),
                (["logout", "extra"], "logout takes [--registry R] with no positional args"),
                (["publish", "extra"], "publish takes no positional arguments (use [--dry-run] "
                 "[--allow-dirty] [--registry R])"),
                (["yank", "malformed"], "yank target must be <PKG>@<VER>"),
                (["owner"], "owner requires (add|remove|list) PKG [LOGIN] or "
                 "(--add|--remove|--list) PKG"),
                (["upgrade", "extra"], "upgrade takes no positional arguments"),
                (["add", "--git", ""], "add requires <PKG>[@<VER>] [--registry R], or ALIAS "
                 "--path DIRECTORY | --git URL [--rev H | --tag T | --branch B | --version V] "
                 "[--subdir D | --package P]"),
                (["update", "one", "two"], "update takes at most one dependency alias and cannot use --locked"),
            ):
                with self.subTest(args=args):
                    data = self.report(*args, "--json", status=1)
                    self.assertEqual(data["diagnostics"], [dict(code="PKG0001", message=message)])

        def test_human_diagnostics(self):
            for args, status, error in (
                (["check", "--format", "json", "--format", "human", "--bad"], 1, "PKG0001: unknown option: --bad"),
                (["check", "--json", "--format", "human", "--bad"], 1, "PKG0001: unknown option: --bad"),
                (["check", "--format", "--json", "--bad"], 1, "PKG0001: supported formats are human and json"),
                (["check", "--format", "human", "--bad", "--json"], 1, "PKG0001: unknown option: --bad"),
                (["run", "--bad", "--", "--json"], 1, "PKG0001: unknown option: --bad"),
                (["run", "--bad", "--", "--format", "json"], 1, "PKG0001: unknown option: --bad"),
                (["fuzz", "--bad", "--", "--json"], 1, "PKG0001: unknown option: --bad"),
                (["fuzz", "--bad", "--", "--format", "json"], 1, "PKG0001: unknown option: --bad"),
                (["build", "--manifest-path"], 1, "PKG0001: missing value after --manifest-path"),
                (["--unknown"], 1, "PKG0901: command is not implemented; consult agni capabilities"),
                (["bind-c", "--vendor", "--bad"], 1, "PKG0001: unknown option: --bad"),
                (["lsp", "--bad"], 1, "agni lsp: unsupported option '--bad'; usage: agni lsp [--stdio] [--language=<legacy|2026>]"),
                (["symbolize"], 2, "usage: agni symbolize <exe> [<log>]"),
                (["daemon", "unknown"], 1, "usage: agni daemon start [--idle-timeout=N] [--max-rss-mib=M] [--budget-profile=P] [--cache-budget=SIZE] | status [--format json] | stop"),
                (["daemon", "start", "--idle-timeout=invalid"], 1, "agni: error: --idle-timeout takes a positive integer"),
                (["explain", "--bad"], 2, "usage: agni explain CODE [--color=auto|always|never]   (for example agni explain E0202)"),
            ):
                with self.subTest(args=args):
                    result = self.invoke(*args, status=status)
                    self.assertEqual(result.stdout, "")
                    self.assertEqual(result.stderr, error + "\n")

        def test_doc_and_profile_release_precedence(self):
            (self.cwd / "agni.toml").write_text(
                '[package]\nname="route"\nversion="0.1.0"\nentry="src/main.agni"\n'
                '[profile.ship]\ninherits = "release"\n',
                encoding="utf-8",
            )
            (self.cwd / "src/main.agni").write_text(
                "/// App.\nmodule main;\n"
                '@build::profile("release") fn ok(): i32 { return 1; }\n'
                '@target::not(build::profile("release")) fn ok(): i32 { return 0; }\n'
                "/// Entry.\nfn main(): i32 { return ok(); }\n",
                encoding="utf-8",
            )
            for label, extra in (
                ("dev", ["--profile", "dev"]),
                ("release", ["--profile", "release"]),
                ("ship", ["--profile", "ship"]),
                ("release_then_dev", ["--profile", "release", "--profile", "dev"]),
                ("dev_then_release", ["--profile", "dev", "--profile", "release"]),
            ):
                with self.subTest(doc_profile=label):
                    out_dir = self.cwd / f"doc_{label}"
                    self.report("doc", "--offline", "--out", str(out_dir), *extra, "--format", "json", status=0)
                    self.assertTrue((out_dir / "index.html").is_file(), out_dir)

            # Verify effective profile mode via a release-only compile error.
            (self.cwd / "src/main.agni").write_text(
                "module main;\n"
                '@build::profile("release") fn mode(): i32 { let x: i32 = "not_int"; return x; }\n'
                '@target::not(build::profile("release")) fn mode(): i32 { return 0; }\n'
                "fn main(): i32 { return mode(); }\n",
                encoding="utf-8",
            )
            self.report("check", "--offline", "--profile", "dev", "--format", "json", status=0)
            self.report("check", "--offline", "--profile", "release", "--profile", "dev", "--format", "json", status=0)
            self.report("check", "--offline", "--release", "--profile", "dev", "--format", "json", status=0)
            self.report("check", "--offline", "--profile", "dev", "--release", "--format", "json", status=0)
            self.report("check", "--offline", "--profile", "dev", "--profile", "release", "--format", "json", status=1)

        def test_login_rejects_invalid_explicit_manifest_path(self):
            import http.server
            import threading

            hits = []

            class Handler(http.server.BaseHTTPRequestHandler):
                def do_GET(self):
                    hits.append(self.path)
                    self.send_response(401)
                    self.end_headers()

                def log_message(self, _fmt, *_args):
                    return

            server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
            thread = threading.Thread(target=server.serve_forever, daemon=True)
            thread.start()
            self.addCleanup(server.shutdown)
            self.addCleanup(server.server_close)
            wrong = self.cwd / "not_manifest.toml"
            wrong.write_text("", encoding="utf-8")
            empty_temp = tempfile.TemporaryDirectory()
            self.addCleanup(empty_temp.cleanup)
            empty_dir = Path(empty_temp.name).resolve()
            env = dict(
                os.environ,
                NO_COLOR="1",
                AGNI_DAEMON="off",
                AGNI_REGISTRY_URL=f"http://127.0.0.1:{server.server_address[1]}",
            )
            for bad_path, expected_code in (
                (empty_dir / "missing" / "agni.toml", "PKG0002"),
                (wrong, "PKG0001"),
                (empty_dir, "PKG0002"),
            ):
                with self.subTest(bad_path=bad_path):
                    result = subprocess.run(
                        [AGNI, "login", "--manifest-path", str(bad_path), "--token", "tok", "--json"],
                        cwd=empty_dir,
                        text=True,
                        capture_output=True,
                        env=env,
                        stdin=subprocess.DEVNULL,
                        timeout=30,
                    )
                    self.assertEqual(result.returncode, 1, result)
                    data = json.loads(result.stdout)
                    self.assertEqual(data["diagnostics"][0]["code"], expected_code, data)
            self.assertEqual(hits, [], hits)

        def test_tool_specific_help(self):
            result = self.invoke("bind-c", "--bad", status=2)
            self.assertEqual(result.stdout, "")
            self.assertTrue(result.stderr.startswith("error: bind-c: unknown bind-c option (see agni bind-c --help)\n"))
            result = self.invoke("fmt", "--help", status=0)
            self.assertIn("agni fmt", result.stdout)
            self.assertEqual(result.stderr, "")

    return [("ProjectDispatch", ProjectDispatch)]


for _factory in (
    _section_registry_cli,
    _section_registry_caching_hardening,
    _section_git_private_auth,
    _section_cli_upgrade,
    _section_source_resolution,
    _section_project_dispatch,
):
    for _pub_name, _cls in _factory():
        _cls.__name__ = _pub_name
        _cls.__qualname__ = _pub_name
        globals()[_pub_name] = _cls


def _run_main() -> None:
    args = list(_REMAINING_ARGV)
    if os.environ.get("AGNI_TEST_SHARD") and not args:
        mod = sys.modules[__name__]
        suite = unittest.defaultTestLoader.loadTestsFromModule(mod)
        all_names: list[str] = []
        for group in suite:
            for case in group:
                all_names.append(f"{case.__class__.__name__}.{case._testMethodName}")
        all_names.sort()
        selected = ctest_shard.pick(all_names)
        if not selected:
            return
        args = selected
    unittest.main(argv=[sys.argv[0], *args])


if __name__ == "__main__":
    _run_main()
