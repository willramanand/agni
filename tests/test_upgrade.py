"""End-to-end tests for `agni upgrade` against a local mock GitHub Releases server."""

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

sys.path.insert(0, str(REPO / "scripts"))
import release_payload
import release_plan
import stage_vendors
import vendor_c


def find_agni_bin() -> Path:
    if len(sys.argv) > 1 and Path(sys.argv[1]).is_file():
        return Path(sys.argv[1]).resolve()
    for d in ("build-release", "build", "build-debug"):
        cand = REPO / d / f"agni{EXE}"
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
        self.assertTrue((self.install_dir / "share/agni/debug/crux.natvis").is_file())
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
        for name in ("agnic", "cruxc", "fmt-cx"):
            (self.bin_dir / f"{name}{EXE}").write_bytes(b"legacy")
        custom = self.bin_dir / f"crux{EXE}"
        custom.write_bytes(b"other program")
        self._offer(self._payload())
        res = self._upgrade()
        self.assertEqual(res.returncode, 0, res.stderr)
        previous = self._assert_upgraded()
        self.assertEqual(custom.read_bytes(), b"other program")
        for name in ("agnic", "cruxc", "fmt-cx"):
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


if __name__ == "__main__":
    # Strip optional binary path arg before unittest parses sys.argv
    argv = [sys.argv[0]]
    if len(sys.argv) > 1 and Path(sys.argv[1]).is_file():
        argv.extend(sys.argv[2:])
    else:
        argv.extend(sys.argv[1:])
    unittest.main(argv=argv)
