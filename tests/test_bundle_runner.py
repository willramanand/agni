#!/usr/bin/env python3
"""Unit and WSL2 QEMU integration tests for scripts/test_bundle_runner.py."""

from __future__ import annotations

import hashlib
import importlib.util
import json
import os
from pathlib import Path
import shutil
import stat
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def _load_bundle_runner():
    script_path = ROOT / "scripts/test_bundle_runner.py"
    spec = importlib.util.spec_from_file_location("agni_test_bundle_runner", script_path)
    if spec is None or spec.loader is None:
        raise RuntimeError(f"failed to load module spec from {script_path}")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


runner = _load_bundle_runner()


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def write_file(path: Path, data: bytes, mode: int = 0o644) -> str:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(data)
    if os.name != "nt":
        os.chmod(path, mode)
    return sha256_bytes(data)


def wsl_available() -> bool:
    if os.name != "nt" or not shutil.which("wsl"):
        return False
    proc = subprocess.run(
        ["wsl", "bash", "-lc", "command -v aarch64-linux-gnu-gcc >/dev/null && command -v qemu-aarch64 >/dev/null"],
        capture_output=True,
    )
    return proc.returncode == 0


def compile_host_c_helper(out_dir: Path, name: str, source: str) -> Path | None:
    """Compile a small native host C executable if clang/gcc is available."""
    cc = shutil.which("clang") or shutil.which("gcc")
    if not cc:
        return None
    src = out_dir / f"{name}.c"
    exe = out_dir / (name + (".exe" if os.name == "nt" else ""))
    src.write_text(source, encoding="utf-8")
    proc = subprocess.run([cc, "-O0", str(src), "-o", str(exe)], capture_output=True, text=True)
    if proc.returncode != 0:
        return None
    return exe


def write_minimal_manifest(root: Path, tests: list[dict], *, target: str = "linux-x64") -> Path:
    manifest = {
        "schema": 1,
        "format": "agni-test-bundle/1",
        "target": target,
        "triple": "aarch64-unknown-linux-gnu" if "arm64" in target else "x86_64-unknown-linux-gnu",
        "build_id": "build-001",
        "runtime_id": "rt-001",
        "tests": tests,
    }
    path = root / "manifest.json"
    path.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    return path


class BundleRunnerValidationTests(unittest.TestCase):
    def setUp(self) -> None:
        self.td = tempfile.TemporaryDirectory(prefix="agni-bundle-test-")
        self.addCleanup(self.td.cleanup)
        self.root = Path(self.td.name).resolve()

    def _dummy_entry(self, rel: str = "bin/t", payload: bytes = b"#!/bin/sh\nexit 0\n", **extra: object) -> dict:
        digest = write_file(self.root / rel, payload, mode=0o755)
        entry: dict = {"id": "t1", "executable": rel, "sha256": digest, "mode": "0755"}
        entry.update(extra)
        return entry

    def test_rejects_traversal_and_absolute_paths(self) -> None:
        bad_paths = [
            "../evil",
            "bin/../../evil",
            "bin/../bin/ok",
            "/bin/sh",
            "\\windows\\system32\\cmd.exe",
            "C:\\Windows\\System32\\cmd.exe",
            "C:/Windows/cmd.exe",
            "//server/share/bin",
            "\\\\server\\share\\bin",
            "bin//double",
            "bin/./dot",
            "bin/bad\x00name",
            "",
        ]
        for bad in bad_paths:
            with self.subTest(path=bad):
                with self.assertRaises(runner.BundleValidationError):
                    runner.validate_relative_path(bad)

    def test_rejects_zero_tests_duplicate_ids_and_bad_schema(self) -> None:
        manifest = write_minimal_manifest(self.root, [])
        with self.assertRaisesRegex(runner.BundleValidationError, "zero test discovery"):
            runner.run_bundle(manifest)

        e1 = self._dummy_entry("bin/a")
        e2 = self._dummy_entry("bin/b")
        e2["id"] = e1["id"]
        manifest = write_minimal_manifest(self.root, [e1, e2])
        with self.assertRaisesRegex(runner.BundleValidationError, "duplicate test ID"):
            runner.run_bundle(manifest)

        bad_schema = json.loads(manifest.read_text(encoding="utf-8"))
        bad_schema["schema"] = 2
        bad_schema["tests"] = [e1]
        manifest.write_text(json.dumps(bad_schema), encoding="utf-8")
        with self.assertRaisesRegex(runner.BundleValidationError, "unsupported manifest schema"):
            runner.run_bundle(manifest)

    def test_rejects_digest_mismatch_for_exe_and_data(self) -> None:
        entry = self._dummy_entry("bin/ok", b"good-bytes")
        (self.root / "bin/ok").write_bytes(b"tampered-bytes")
        manifest = write_minimal_manifest(self.root, [entry])
        with self.assertRaisesRegex(runner.BundleValidationError, "digest mismatch"):
            runner.run_bundle(manifest)

        entry = self._dummy_entry("bin/ok2", b"good-bytes", id="t2")
        d_sha = write_file(self.root / "data/in.txt", b"original")
        (self.root / "data/in.txt").write_bytes(b"mutated!")
        entry["data"] = [{"path": "data/in.txt", "sha256": d_sha, "mode": "0644"}]
        manifest = write_minimal_manifest(self.root, [entry])
        with self.assertRaisesRegex(runner.BundleValidationError, "digest mismatch for data file"):
            runner.run_bundle(manifest)

    def test_rejects_arbitrary_command_fields_and_dangerous_env(self) -> None:
        for bad_key in ("shell", "command", "cmd", "script", "interpreter"):
            entry = self._dummy_entry("bin/t", b"data", **{bad_key: "echo pwned"})
            manifest = write_minimal_manifest(self.root, [entry])
            with self.subTest(bad_key=bad_key):
                with self.assertRaisesRegex(runner.BundleValidationError, "arbitrary-command"):
                    runner.run_bundle(manifest)

        for bad_env in ("LD_PRELOAD", "LD_LIBRARY_PATH", "PATH", "PYTHONPATH", "DYLD_INSERT_LIBRARIES"):
            entry = self._dummy_entry("bin/t", b"data", env={bad_env: "/tmp/evil"})
            manifest = write_minimal_manifest(self.root, [entry])
            with self.subTest(bad_env=bad_env):
                with self.assertRaisesRegex(runner.BundleValidationError, "forbidden env override"):
                    runner.run_bundle(manifest)

    def test_rejects_privileged_mode_and_case_collision(self) -> None:
        for bad_mode in ("04755", "02755", "06755", "01755"):
            entry = self._dummy_entry("bin/t", b"data", mode=bad_mode)
            manifest = write_minimal_manifest(self.root, [entry])
            with self.subTest(mode=bad_mode):
                with self.assertRaisesRegex(runner.BundleValidationError, "privileged mode bits"):
                    runner.run_bundle(manifest)

        e1 = self._dummy_entry("bin/Foo", b"aaa", id="t1")
        e2 = self._dummy_entry("bin/foo", b"bbb", id="t2")
        # On case-insensitive Windows FS both point to same file; simulate manifest collision directly.
        with self.assertRaises(runner.BundleValidationError):
            runner.validate_manifest(
                {"schema": 1, "format": "agni-test-bundle/1", "target": "linux-x64", "tests": [e1, e2]},
                self.root,
            )

    def test_rejects_producer_digest_tampering(self) -> None:
        e1 = self._dummy_entry("bin/t", b"content")
        manifest = write_minimal_manifest(self.root, [e1])
        sums = self.root / "producer-sha256.txt"
        sums.write_text(
            f"{runner.sha256_file(self.root / 'bin/t')}  ./bin/t\n"
            f"{runner.sha256_file(manifest)}  ./manifest.json\n",
            encoding="utf-8",
        )
        self.assertEqual(runner.verify_producer_digests(sums, self.root), 2)
        (self.root / "bin/t").write_bytes(b"tampered")
        with self.assertRaisesRegex(runner.BundleValidationError, "producer digest mismatch"):
            runner.verify_producer_digests(sums, self.root)

    def test_rejects_symlink_escape(self) -> None:
        outside = self.root.parent / f"{self.root.name}-outside"
        outside.write_bytes(b"outside")
        self.addCleanup(lambda: outside.unlink(missing_ok=True))
        link = self.root / "bin/link"
        link.parent.mkdir(parents=True, exist_ok=True)
        try:
            os.symlink(outside, link)
        except OSError:
            self.skipTest("symlinks unavailable on this host without privileges")
        entry = {"id": "sym", "executable": "bin/link", "sha256": sha256_bytes(b"outside"), "mode": "0755"}
        manifest = write_minimal_manifest(self.root, [entry])
        with self.assertRaisesRegex(runner.BundleValidationError, "symlink rejected"):
            runner.run_bundle(manifest)

    def test_native_execution_exit_timeout_and_data(self) -> None:
        build = self.root / "_build"
        build.mkdir()
        ok_exe = compile_host_c_helper(
            build,
            "ok_app",
            r"""
            #include <stdio.h>
            #include <stdlib.h>
            int main(int argc, char** argv) {
                FILE* f = fopen("data/in.txt", "rb");
                if (!f) return 10;
                char buf[64] = {0};
                size_t n = fread(buf, 1, sizeof(buf) - 1, f);
                fclose(f);
                printf("read:%zu:%s|arg=%s\n", n, buf, argc > 1 ? argv[1] : "");
                const char* flag = getenv("AGNI_TEST_FLAG");
                if (flag) printf("flag=%s\n", flag);
                return 0;
            }
            """,
        )
        panic_exe = compile_host_c_helper(
            build,
            "panic_app",
            '#include <stdio.h>\nint main(void) { fprintf(stderr, "boom\\n"); return 3; }\n',
        )
        sleep_exe = compile_host_c_helper(
            build,
            "sleep_app",
            """
            #ifdef _WIN32
            #include <windows.h>
            int main(void) { Sleep(5000); return 0; }
            #else
            #include <unistd.h>
            int main(void) { sleep(5); return 0; }
            #endif
            """,
        )
        if not (ok_exe and panic_exe and sleep_exe):
            self.skipTest("no native C compiler on PATH for host execution subtest")

        bundle = self.root / "bundle"
        ok_sha = write_file(bundle / "bin/ok", ok_exe.read_bytes(), mode=0o755)
        panic_sha = write_file(bundle / "bin/panic", panic_exe.read_bytes(), mode=0o755)
        sleep_sha = write_file(bundle / "bin/sleep", sleep_exe.read_bytes(), mode=0o755)
        data_sha = write_file(bundle / "data/in.txt", b"hello", mode=0o644)

        manifest = write_minimal_manifest(bundle, [
            {
                "id": "ok-case",
                "executable": "bin/ok",
                "sha256": ok_sha,
                "mode": "0755",
                "args": ["world"],
                "env": {"AGNI_TEST_FLAG": "yes"},
                "timeout_sec": 10,
                "expected_exit": 0,
                "data": [{"path": "data/in.txt", "sha256": data_sha, "mode": "0644"}],
            },
            {
                "id": "panic-case",
                "executable": "bin/panic",
                "sha256": panic_sha,
                "mode": "0755",
                "timeout_sec": 10,
                "expected_exit": 3,
            },
            {
                "id": "timeout-case",
                "executable": "bin/sleep",
                "sha256": sleep_sha,
                "mode": "0755",
                "timeout_sec": 0.4,
                "expected_exit": 0,
            },
        ])
        report = runner.run_bundle(manifest)
        self.assertFalse(report["ok"])
        self.assertEqual(report["summary"]["passed"], 2)
        self.assertEqual(report["summary"]["timeout"], 1)
        by_id = {r["id"]: r for r in report["results"]}
        self.assertIn("read:5:hello|arg=world", by_id["ok-case"]["stdout"])
        self.assertIn("flag=yes", by_id["ok-case"]["stdout"])
        self.assertEqual(by_id["panic-case"]["status"], "passed")
        self.assertEqual(by_id["panic-case"]["exit_code"], 3)
        self.assertIn("boom", by_id["panic-case"]["stderr"])
        self.assertEqual(by_id["timeout-case"]["status"], "timeout")

        # Missing expected ID must fail closed.
        with self.assertRaisesRegex(runner.BundleValidationError, "missing expected test IDs"):
            runner.run_bundle(manifest, expected_ids={"ok-case", "nonexistent-case"})

    @unittest.skipUnless(wsl_available(), "WSL2 with aarch64-linux-gnu-gcc and qemu-aarch64 required")
    def test_wsl2_qemu_arm64_bundle_execution_and_mode_restore(self) -> None:
        script_win = (ROOT / "scripts/test_bundle_runner.py").resolve()
        # Convert Windows path to WSL /mnt/<drive>/... path.
        drive = script_win.drive[0].lower()
        script_wsl = f"/mnt/{drive}{script_win.as_posix()[2:]}"
        wsl_cmd = f"""
set -euo pipefail
work=$(mktemp -d /tmp/agni-bundle-qemu.XXXXXX)
trap 'rm -rf "$work"' EXIT
mkdir -p "$work/bundle/bin" "$work/bundle/data"
cat > "$work/ok.c" <<'EOF'
#include <stdio.h>
#include <stdlib.h>
int main(int argc, char** argv) {{
    FILE* f = fopen("data/msg.txt", "rb");
    if (!f) return 11;
    char buf[32] = {{0}};
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    printf("arm64:%zu:%s:%s\\n", n, buf, argc > 1 ? argv[1] : "");
    return 0;
}}
EOF
cat > "$work/panic.c" <<'EOF'
#include <stdio.h>
int main(void) {{
    fprintf(stderr, "arm64-panic\\n");
    return 3;
}}
EOF
cat > "$work/sig.c" <<'EOF'
#include <signal.h>
int main(void) {{
    raise(SIGABRT);
    return 0;
}}
EOF
aarch64-linux-gnu-gcc -O0 "$work/ok.c" -o "$work/bundle/bin/ok"
aarch64-linux-gnu-gcc -O0 "$work/panic.c" -o "$work/bundle/bin/panic"
aarch64-linux-gnu-gcc -O0 "$work/sig.c" -o "$work/bundle/bin/sig"
printf 'neon' > "$work/bundle/data/msg.txt"
# Strip executable bits to prove runner restores them safely.
chmod 0644 "$work/bundle/bin/ok" "$work/bundle/bin/panic" "$work/bundle/bin/sig"
python3 - "$work/bundle" <<'PY'
import hashlib, json, pathlib, sys
root = pathlib.Path(sys.argv[1])
def h(p): return hashlib.sha256(p.read_bytes()).hexdigest()
manifest = {{
    "schema": 1,
    "format": "agni-test-bundle/1",
    "target": "linux-arm64",
    "triple": "aarch64-unknown-linux-gnu",
    "build_id": "wsl-qemu-build",
    "runtime_id": "wsl-qemu-rt",
    "tests": [
        {{
            "id": "arm64-ok",
            "executable": "bin/ok",
            "sha256": h(root / "bin/ok"),
            "mode": "0755",
            "args": ["v1"],
            "expected_exit": 0,
            "data": [{{"path": "data/msg.txt", "sha256": h(root / "data/msg.txt"), "mode": "0644"}}],
        }},
        {{
            "id": "arm64-panic",
            "executable": "bin/panic",
            "sha256": h(root / "bin/panic"),
            "mode": "0755",
            "expected_exit": 3,
        }},
        {{
            "id": "arm64-sig",
            "executable": "bin/sig",
            "sha256": h(root / "bin/sig"),
            "mode": "0755",
            "expected_exit": 0,
        }},
    ],
}}
(root / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\\n")
(root / "producer-sha256.txt").write_text(
    f"{{h(root / 'bin/ok')}}  ./bin/ok\\n"
    f"{{h(root / 'bin/panic')}}  ./bin/panic\\n"
    f"{{h(root / 'bin/sig')}}  ./bin/sig\\n"
    f"{{h(root / 'data/msg.txt')}}  ./data/msg.txt\\n"
    f"{{h(root / 'manifest.json')}}  ./manifest.json\\n"
)
PY
set +e
python3 -IB "{script_wsl}" "$work/bundle/manifest.json" \
  --runner qemu-user --sysroot /usr/aarch64-linux-gnu \
  --verify-digests "$work/bundle/producer-sha256.txt" \
  --out "$work/results.json"
rc=$?
set -e
test "$rc" -eq 1
test -x "$work/bundle/bin/ok"
cat "$work/results.json"
"""
        proc = subprocess.run(
            ["wsl", "bash", "-s"],
            input=wsl_cmd.replace("\r\n", "\n").encode("utf-8"),
            capture_output=True,
            timeout=120,
        )
        stdout_text = proc.stdout.decode("utf-8", errors="replace")
        stderr_text = proc.stderr.decode("utf-8", errors="replace")
        self.assertEqual(proc.returncode, 0, f"stdout={stdout_text}\nstderr={stderr_text}")
        report = json.loads(stdout_text)
        self.assertEqual(report["runner"], "qemu-user")
        self.assertEqual(report["producer_digests_verified"], 5)
        self.assertEqual(report["summary"]["passed"], 2)
        self.assertEqual(report["summary"]["failed"], 1)
        by_id = {r["id"]: r for r in report["results"]}
        self.assertEqual(by_id["arm64-ok"]["status"], "passed")
        self.assertIn("arm64:4:neon:v1", by_id["arm64-ok"]["stdout"])
        self.assertEqual(by_id["arm64-panic"]["status"], "passed")
        self.assertEqual(by_id["arm64-panic"]["exit_code"], 3)
        self.assertIn("arm64-panic", by_id["arm64-panic"]["stderr"])
        self.assertEqual(by_id["arm64-sig"]["status"], "failed")
        self.assertEqual(by_id["arm64-sig"]["signal_name"], "SIGABRT")


if __name__ == "__main__":
    unittest.main()
