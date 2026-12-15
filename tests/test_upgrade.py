"""End-to-end tests for `agni upgrade` / `agni self-update` against a local mock GitHub Releases server."""

from __future__ import annotations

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

HERE = Path(__file__).resolve().parent
REPO = HERE.parent
EXE = ".exe" if os.name == "nt" else ""


def find_agni_bin() -> Path:
    if len(sys.argv) > 1 and Path(sys.argv[1]).is_file():
        return Path(sys.argv[1]).resolve()
    for d in ("build-release", "build", "build-debug"):
        cand = REPO / d / f"agni{EXE}"
        if cand.is_file():
            return cand.resolve()
    raise RuntimeError("agni binary not found")


AGNI_BIN = find_agni_bin()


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
        self.latest_tag = "v0.4.1"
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
        self.stdlib_dir = self.install_dir / "stdlib"
        self.bin_dir.mkdir(parents=True)
        (self.stdlib_dir / "std").mkdir(parents=True)

        self.agni_exe = self.bin_dir / f"agni{EXE}"
        self.agnic_exe = self.bin_dir / f"agnic{EXE}"
        shutil.copy2(AGNI_BIN, self.agni_exe)
        self.agnic_exe.write_bytes(b"old-agnic-0.4.1")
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
        if env_extra:
            env.update(env_extra)
        return subprocess.run(
            [str(self.agni_exe), *args],
            capture_output=True,
            text=True,
            env=env,
            timeout=60,
        )

    def test_check_up_to_date_and_update_available(self) -> None:
        archive = build_archive(
            {
                f"bin/agni{EXE}": self.orig_agni_bytes,
                f"bin/agnic{EXE}": b"agnic-0.4.1",
            },
            self.ext,
        )
        self._register_release("v0.4.1", archive)
        with self.state.lock:
            self.state.latest_tag = "v0.4.1"

        res_same = self._run_agni("upgrade", "--check", "--api-url", self.state.base_url, "--format", "json")
        self.assertEqual(res_same.returncode, 0, res_same.stderr)
        payload = json.loads(res_same.stdout)
        self.assertEqual(payload["status"], "success")
        self.assertTrue(payload["upgrade"]["check_only"])
        self.assertFalse(payload["upgrade"]["update_available"])
        self.assertFalse(payload["upgrade"]["upgraded"])
        self.assertEqual(payload["upgrade"]["current_version"], "0.4.1")
        self.assertEqual(payload["upgrade"]["target_version"], "0.4.1")

        # Now publish v0.5.0 as latest and verify --check reports update available without modifying install
        self._register_release("v0.5.0", archive)
        with self.state.lock:
            self.state.latest_tag = "v0.5.0"

        res_new = self._run_agni("upgrade", "--check", "--api-url", self.state.base_url)
        self.assertEqual(res_new.returncode, 0, res_new.stderr)
        self.assertIn("0.4.1 -> 0.5.0", res_new.stdout)
        # Ensure nothing was downloaded or modified during --check
        self.assertEqual(self.agnic_exe.read_bytes(), b"old-agnic-0.4.1")
        with self.state.lock:
            self.assertFalse(any(p.startswith("/download/") for p in self.state.requests))

    def test_bad_sha256_rejected_cleanly(self) -> None:
        archive = build_archive(
            {
                f"bin/agni{EXE}": self.orig_agni_bytes + b"TAMPERED",
                f"bin/agnic{EXE}": b"tampered-agnic",
                "stdlib/std/new.agni": b"module std::new;\n",
            },
            self.ext,
        )
        asset_name = self._register_release(
            "v0.5.0",
            archive,
            sums_override=f"{'0' * 64}  agni-0.5.0-{self.slug}{self.ext}\n",
        )
        with self.state.lock:
            self.state.latest_tag = "v0.5.0"

        res = self._run_agni("upgrade", "--api-url", self.state.base_url)
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("SHA-256 checksum mismatch", res.stderr)
        self.assertIn(asset_name, res.stderr)

        # Original files must remain completely intact
        self.assertEqual(self.agni_exe.read_bytes(), self.orig_agni_bytes)
        self.assertEqual(self.agnic_exe.read_bytes(), b"old-agnic-0.4.1")
        self.assertTrue((self.stdlib_dir / "std" / "old_only.agni").is_file())
        self.assertFalse((self.stdlib_dir / "std" / "new.agni").exists())

    def test_staged_self_upgrade_and_old_cleanup(self) -> None:
        upgraded_marker = b"UPGRADE_TEST_MARKER_050"
        upgraded_agni = self.orig_agni_bytes + upgraded_marker
        upgraded_agnic = b"upgraded-agnic-0.5.0"
        archive = build_archive(
            {
                f"bin/agni{EXE}": upgraded_agni,
                f"bin/agnic{EXE}": upgraded_agnic,
                "stdlib/std/upgraded.agni": b"module std::upgraded;\n",
            },
            self.ext,
        )
        self._register_release("v0.5.0", archive, use_redirect=True)
        with self.state.lock:
            self.state.latest_tag = "v0.5.0"

        res = self._run_agni("upgrade", "--api-url", self.state.base_url)
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("0.4.1 to 0.5.0", res.stdout)

        # Verify binaries and stdlib were replaced atomically
        self.assertTrue(self.agni_exe.read_bytes().endswith(upgraded_marker))
        self.assertEqual(self.agnic_exe.read_bytes(), upgraded_agnic)
        self.assertTrue((self.stdlib_dir / "std" / "upgraded.agni").is_file())
        self.assertFalse((self.stdlib_dir / "std" / "old_only.agni").exists())

        if os.name == "nt":
            self.assertTrue((self.bin_dir / "agni.exe.old").is_file())

        # Running the upgraded binary cleans up *.old files on startup
        ver_res = self._run_agni("--version")
        self.assertEqual(ver_res.returncode, 0, ver_res.stderr)
        self.assertIn("0.4.1-prototype", ver_res.stdout)
        if os.name == "nt":
            self.assertFalse((self.bin_dir / "agni.exe.old").exists())

    def test_self_update_alias_version_force_and_env_api_url(self) -> None:
        archive = build_archive(
            {
                f"bin/agni{EXE}": self.orig_agni_bytes,
                f"bin/agnic{EXE}": b"reinstalled-0.4.1",
                "stdlib/std/core.agni": b"module std::core;\n",
            },
            self.ext,
        )
        with self.state.lock:
            self.state.repo = "custom/agni-fork"
        self._register_release("v0.4.1", archive)

        # Without --force, same version skips upgrade
        skip_res = self._run_agni(
            "self-update",
            "--version",
            "0.4.1",
            "--repo",
            "custom/agni-fork",
            env_extra={"AGNI_UPGRADE_API_URL": self.state.base_url},
        )
        self.assertEqual(skip_res.returncode, 0, skip_res.stderr)
        self.assertIn("already up to date", skip_res.stdout)
        self.assertEqual(self.agnic_exe.read_bytes(), b"old-agnic-0.4.1")

        # With --force, reinstalls same version via AGNI_UPGRADE_API_URL
        force_res = self._run_agni(
            "self-update",
            "--version",
            "v0.4.1",
            "--force",
            "--repo",
            "custom/agni-fork",
            env_extra={"AGNI_UPGRADE_API_URL": self.state.base_url},
        )
        self.assertEqual(force_res.returncode, 0, force_res.stderr)
        self.assertEqual(self.agnic_exe.read_bytes(), b"reinstalled-0.4.1")
        self.assertTrue((self.stdlib_dir / "std" / "core.agni").is_file())


if __name__ == "__main__":
    # Strip optional binary path arg before unittest parses sys.argv
    argv = [sys.argv[0]]
    if len(sys.argv) > 1 and Path(sys.argv[1]).is_file():
        argv.extend(sys.argv[2:])
    else:
        argv.extend(sys.argv[1:])
    unittest.main(argv=argv)
