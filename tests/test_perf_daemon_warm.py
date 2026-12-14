"""Perf Track 3 tests: resident daemon in-memory snapshot cache (`std.cxmod` & `.cxpkgmod`),
invalidation soundness, idle-timeout/directory-lock hygiene, and warm latency measurement."""

import json
import os
from pathlib import Path
import shutil
import statistics
import subprocess
import sys
import tempfile
import time
import unittest


def find_build_dir() -> Path:
    if len(sys.argv) > 1 and Path(sys.argv[1]).is_dir():
        return Path(sys.argv[1]).resolve()
    repo_root = Path(__file__).resolve().parent.parent
    for cand in (repo_root / "build-release", repo_root / "build"):
        if (cand / "clynxc.exe").is_file() or (cand / "clynxc").is_file():
            return cand.resolve()
    raise RuntimeError("Could not locate build directory containing clynxc/clynx")


BUILD_DIR = find_build_dir()
EXE_SUFFIX = ".exe" if os.name == "nt" else ""
CLYNXC_BIN = (BUILD_DIR / f"clynxc{EXE_SUFFIX}").resolve(strict=True)
CLYNX_BIN = (BUILD_DIR / f"clynx{EXE_SUFFIX}").resolve(strict=True)


def make_daemon_env(std_cache: Path, tag: str, idle_secs: int = 30) -> dict:
    env = dict(os.environ)
    env.pop("CRUX_DAEMON", None)
    env["CLYNX_DAEMON"] = "1"
    env["CLYNX_DAEMON_ID"] = f"t3-{tag}-{os.getpid()}-{time.monotonic_ns()}"
    env["CLYNX_DAEMON_IDLE_SECS"] = str(idle_secs)
    env["CLYNX_STD_CACHE"] = str(std_cache)
    return env


def daemon_status_json(env: dict) -> dict:
    res = subprocess.run(
        [str(CLYNXC_BIN), "--daemon-status", "--json"],
        env=env,
        capture_output=True,
        text=True,
        timeout=30,
    )
    if res.returncode != 0:
        raise AssertionError(f"--daemon-status failed: {res.stdout}\n{res.stderr}")
    return json.loads(res.stdout)


class DaemonWarmSnapshotCacheTests(unittest.TestCase):
    def test_pkg_snapshot_warm_mem_hit_and_invalidation(self):
        work = Path(tempfile.mkdtemp(prefix="t3_pkg_snap_"))
        env = make_daemon_env(work / "std-cache", "pkg")
        trace_env = dict(env, CLYNX_DAEMON_SNAPSHOT_TRACE="1")
        try:
            ws = work / "ws"
            (ws / "dep" / "src").mkdir(parents=True)
            (ws / "app1" / "src").mkdir(parents=True)
            (ws / "app2" / "src").mkdir(parents=True)

            (ws / "dep" / "clynx.toml").write_text(
                '[package]\nname = "dep"\nversion = "0.1.0"\n', encoding="utf-8"
            )
            dep_lines = ["module dep;"]
            for k in range(1, 61):
                dep_lines.append(f"pub struct Box_{k} {{ pub a: i32; pub b: i32; }}")
                dep_lines.append(f"pub fn calc_{k}(x: i32): i32 {{ return x + {k}; }}")
            (ws / "dep" / "src" / "lib.cx").write_text(
                "\n".join(dep_lines) + "\n", encoding="utf-8"
            )

            for app_name, arg in (("app1", 10), ("app2", 20)):
                (ws / app_name / "clynx.toml").write_text(
                    f'[package]\nname = "{app_name}"\nversion = "0.1.0"\n\n'
                    '[dependencies]\ndep = { path = "../dep" }\n',
                    encoding="utf-8",
                )
                (ws / app_name / "src" / "main.cx").write_text(
                    f"module main;\nimport dep;\n"
                    f"fn main(): i32 {{ return dep::calc_1({arg}) + dep::calc_60(5); }}\n",
                    encoding="utf-8",
                )
                rf = subprocess.run(
                    [str(CLYNX_BIN), "fetch"],
                    cwd=ws / app_name,
                    env=env,
                    capture_output=True,
                    text=True,
                    timeout=60,
                )
                self.assertEqual(rf.returncode, 0, rf.stdout + rf.stderr)

            # Cold check on app1 populates `.cxpkgmod` on disk and in daemon RAM cache.
            r1 = subprocess.run(
                [str(CLYNX_BIN), "check", "--daemon"],
                cwd=ws / "app1",
                env=trace_env,
                capture_output=True,
                text=True,
                timeout=60,
            )
            self.assertEqual(r1.returncode, 0, r1.stdout + r1.stderr)
            pkg_snaps = list((ws / "app1").rglob("*.cxpkgmod"))
            self.assertTrue(pkg_snaps, "Expected `.cxpkgmod` snapshot to be published")

            # Warm check on app1 with a different root edit (forcing WarmProgramCache miss or
            # fresh load via `--no-incremental`? No, edit a second entry file or switch roots!).
            # Specifically, add a second check pass after editing app1/src/main.cx to add a new
            # import/change that triggers package snapshot lookup; also check repeated checks via
            # app1 after clearing WarmProgramCache by checking app2 and then editing app1.
            warm_ms = []
            for k in range(1, 6):
                # Force WarmProgramCache miss by adding/removing a sibling module probe.
                probe_file = ws / "app1" / "src" / f"extra_{k}.cx"
                probe_file.write_text(f"module extra_{k};\npub fn v(): i32 {{ return {k}; }}\n",
                                      encoding="utf-8")
                (ws / "app1" / "src" / "main.cx").write_text(
                    f"module main;\nimport dep;\nimport extra_{k};\n"
                    f"fn main(): i32 {{ return dep::calc_1({k}) + extra_{k}::v(); }}\n",
                    encoding="utf-8",
                )
                t0 = time.perf_counter()
                rw = subprocess.run(
                    [str(CLYNX_BIN), "check", "--daemon"],
                    cwd=ws / "app1",
                    env=trace_env,
                    capture_output=True,
                    text=True,
                    timeout=60,
                )
                warm_ms.append((time.perf_counter() - t0) * 1000.0)
                self.assertEqual(rw.returncode, 0, rw.stdout + rw.stderr)

            status = daemon_status_json(env)
            self.assertEqual(status.get("status"), "running")
            hits_before_edit = int(status.get("daemon_snapshot_mem_hit", 0))
            self.assertGreater(
                hits_before_edit,
                0,
                f"Expected daemon_snapshot_mem_hit > 0, got status={status}",
            )

            # Invalidation check 1: corrupting `.cxpkgmod` on disk must invalidate RAM cache and
            # still succeed via clean fallback + republish (no stale RAM hit!).
            for snap in (ws / "app1").rglob("*.cxpkgmod"):
                raw = bytearray(snap.read_bytes())
                self.assertGreater(len(raw), 64)
                raw[48] ^= 0xFF
                snap.write_bytes(bytes(raw))

            probe_corrupt = ws / "app1" / "src" / "extra_corrupt.cx"
            probe_corrupt.write_text("module extra_corrupt;\npub fn v(): i32 { return 77; }\n",
                                     encoding="utf-8")
            (ws / "app1" / "src" / "main.cx").write_text(
                "module main;\nimport dep;\nimport extra_corrupt;\n"
                "fn main(): i32 { return dep::calc_1(1) + extra_corrupt::v(); }\n",
                encoding="utf-8",
            )
            rc = subprocess.run(
                [str(CLYNX_BIN), "check", "--daemon"],
                cwd=ws / "app1",
                env=trace_env,
                capture_output=True,
                text=True,
                timeout=60,
            )
            self.assertEqual(rc.returncode, 0, rc.stdout + rc.stderr)
            self.assertIn("daemon-snapshot miss kind=pkg", rc.stderr)
            self.assertIn("reason=content_changed", rc.stderr)

            # Invalidation check 2: editing dep/src/lib.cx to add a new public function must be
            # immediately visible on the next warm daemon check.
            (ws / "dep" / "src" / "lib.cx").write_text(
                "\n".join(dep_lines) + "\npub fn newly_added(x: i32): i32 { return x + 999; }\n",
                encoding="utf-8",
            )
            (ws / "app1" / "src" / "main.cx").write_text(
                "module main;\nimport dep;\nfn main(): i32 { return dep::newly_added(1); }\n",
                encoding="utf-8",
            )
            re = subprocess.run(
                [str(CLYNX_BIN), "check", "--daemon"],
                cwd=ws / "app1",
                env=env,
                capture_output=True,
                text=True,
                timeout=60,
            )
            self.assertEqual(re.returncode, 0, re.stdout + re.stderr)
            print(
                f"PERF_PKG_WARM_CHECK: hits={hits_before_edit} "
                f"wall_ms={[round(x, 2) for x in warm_ms]} "
                f"median={statistics.median(warm_ms):.2f}ms"
            )
        finally:
            subprocess.run([str(CLYNXC_BIN), "--daemon-stop"], env=env, capture_output=True)
            shutil.rmtree(work, ignore_errors=True)

    def test_std_snapshot_warm_mem_hit_and_invalidation(self):
        work = Path(tempfile.mkdtemp(prefix="t3_std_snap_"))
        env = make_daemon_env(work / "std-cache", "std")
        trace_env = dict(env, CLYNX_DAEMON_SNAPSHOT_TRACE="1")
        try:
            files = []
            for i in range(6):
                p = work / f"app_{i}.cx"
                p.write_text(
                    f"module app_{i};\n"
                    "import std::json;\n"
                    "import std::string;\n"
                    f'fn main(): i32 {{ let s = std::string::String.from("hello"); '
                    f"return (s.len() as i32) + {i}; }}\n",
                    encoding="utf-8",
                )
                files.append(p)

            # Cold build publishes `std.cxmod`.
            r0 = subprocess.run(
                [str(CLYNXC_BIN), "build", "--daemon", str(files[0]), "-o", str(work / "a0.exe")],
                cwd=work,
                env=env,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertEqual(r0.returncode, 0, r0.stdout + r0.stderr)
            snaps = list((work / "std-cache").rglob("*.cxmod"))
            self.assertTrue(snaps, "Expected std.cxmod to be published")

            # Warm builds on distinct roots hit in-memory `std.cxmod` cache after first load.
            load_ms = []
            wall_ms = []
            for i in range(1, 6):
                tp = work / f"t{i}.json"
                t0 = time.perf_counter()
                r = subprocess.run(
                    [
                        str(CLYNXC_BIN),
                        "build",
                        "--daemon",
                        str(files[i]),
                        "-o",
                        str(work / f"a{i}.exe"),
                        "--timings",
                        str(tp),
                    ],
                    cwd=work,
                    env=trace_env,
                    capture_output=True,
                    text=True,
                    timeout=120,
                )
                wall_ms.append((time.perf_counter() - t0) * 1000.0)
                self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                tjson = json.loads(tp.read_text(encoding="utf-8"))
                load_ms.append(tjson["milliseconds"].get("load_modules.std_snapshot", 0.0))

            status = daemon_status_json(env)
            hits = int(status.get("daemon_snapshot_mem_hit", 0))
            self.assertGreaterEqual(
                hits, 4, f"Expected >= 4 std.cxmod in-memory hits, got status={status}"
            )

            # Corrupt `std.cxmod` on disk -> MAC fails -> in-memory cache is NOT reused -> clean
            # fallback & self-heal!
            for s in snaps:
                raw = bytearray(s.read_bytes())
                raw[48] ^= 0xAA
                s.write_bytes(bytes(raw))

            p_heal = work / "app_heal.cx"
            p_heal.write_text(
                "module app_heal;\nimport std::string;\n"
                'fn main(): i32 { let s = std::string::String.from("ok"); return s.len() as i32; }\n',
                encoding="utf-8",
            )
            rh = subprocess.run(
                [str(CLYNXC_BIN), "build", "--daemon", str(p_heal), "-o", str(work / "heal.exe")],
                cwd=work,
                env=trace_env,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertEqual(rh.returncode, 0, rh.stdout + rh.stderr)
            self.assertNotIn("daemon-snapshot hit kind=std", rh.stderr)

            print(
                f"PERF_STD_WARM_BUILD: hits={hits} "
                f"std_snapshot_load_ms={[round(x, 2) for x in load_ms]} "
                f"median_load={statistics.median(load_ms[1:]):.2f}ms "
                f"median_wall={statistics.median(wall_ms[1:]):.2f}ms"
            )
        finally:
            subprocess.run([str(CLYNXC_BIN), "--daemon-stop"], env=env, capture_output=True)
            shutil.rmtree(work, ignore_errors=True)

    def test_daemon_idle_timeout_and_no_directory_lock(self):
        work = Path(tempfile.mkdtemp(prefix="t3_hygiene_"))
        locked_dir = work / "ephemeral_project"
        locked_dir.mkdir(parents=True)
        env = make_daemon_env(work / "std-cache", "hygiene", idle_secs=2)
        try:
            proc = subprocess.Popen(
                [str(CLYNXC_BIN), "--daemon-serve", "--idle-timeout=2"],
                cwd=locked_dir,
                env=env,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
            )
            try:
                ready = False
                deadline = time.monotonic() + 10.0
                while time.monotonic() < deadline:
                    st = subprocess.run(
                        [str(CLYNXC_BIN), "--daemon-status", "--json"],
                        env=env,
                        capture_output=True,
                        text=True,
                        timeout=10,
                    )
                    if st.returncode == 0 and json.loads(st.stdout).get("status") == "running":
                        ready = True
                        break
                    time.sleep(0.05)
                self.assertTrue(ready, "Daemon did not become ready")

                # Because the daemon switched to a neutral working directory, `locked_dir` must be
                # removable EVEN WHILE THE DAEMON IS STILL RUNNING!
                shutil.rmtree(locked_dir)
                self.assertFalse(locked_dir.exists(), "Daemon locked caller working directory!")

                # Daemon must auto-exit cleanly with code 0 after idle timeout (2s).
                rc = proc.wait(timeout=15)
                stderr_text = proc.stderr.read() if proc.stderr else ""
                self.assertEqual(rc, 0, f"Daemon exited with {rc}: {stderr_text}")
            finally:
                if proc.poll() is None:
                    proc.kill()
                    proc.wait(timeout=5)
                if proc.stdout:
                    proc.stdout.close()
                if proc.stderr:
                    proc.stderr.close()
        finally:
            subprocess.run([str(CLYNXC_BIN), "--daemon-stop"], env=env, capture_output=True)
            shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0]])
