#!/usr/bin/env python3
"""A5-06 negative transport, discovery, run-safety, test-reconciliation, and logcat tests."""

from __future__ import annotations

import json
import os
import stat
import subprocess
import sys
import tempfile
import textwrap
import unittest
from pathlib import Path


REPO_ROOT = Path(__file__).resolve().parents[2]
DEVICE_RUNNER = REPO_ROOT / "tools" / "android" / "device-runner" / "device_runner.py"


def make_fake_adb(temp_dir: Path, script_body: str) -> Path:
    py_script = temp_dir / "fake_adb_impl.py"
    py_script.write_text(textwrap.dedent(script_body), encoding="utf-8")
    if os.name == "nt":
        wrapper = temp_dir / "platform-tools" / "adb.exe"
        # Use a .cmd shim? device_runner resolves platform-tools/adb.exe first, then PATH.
        # Put fake_adb.cmd on PATH or write a tiny python-backed cmd wrapper via resolve_adb test seam.
        cmd_wrapper = temp_dir / "adb.cmd"
        cmd_wrapper.write_text(f'@echo off\r\n"{sys.executable}" "{py_script}" %*\r\n', encoding="utf-8")
        return cmd_wrapper
    wrapper = temp_dir / "platform-tools" / "adb"
    wrapper.parent.mkdir(parents=True, exist_ok=True)
    wrapper.write_text(f'#!/usr/bin/env python3\n{textwrap.dedent(script_body)}', encoding="utf-8")
    wrapper.chmod(wrapper.stat().st_mode | stat.S_IEXEC)
    return wrapper


def run_runner(fake_adb: Path, args: list[str], extra_env: dict[str, str] | None = None) -> tuple[int, dict]:
    env = os.environ.copy()
    env["PATH"] = str(fake_adb.parent) + os.pathsep + env.get("PATH", "")
    # Bypass real SDK platform-tools/adb.exe by pointing --sdk to nonexistent dir unless POSIX.
    if extra_env:
        env.update(extra_env)
    cmd = [sys.executable, str(DEVICE_RUNNER), *args]
    proc = subprocess.run(cmd, env=env, capture_output=True, text=True, timeout=30, check=False)
    try:
        payload = json.loads(proc.stdout)
    except json.JSONDecodeError:
        payload = {"raw_stdout": proc.stdout, "raw_stderr": proc.stderr}
    return proc.returncode, payload


class TransportNegativeControlsTest(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory(prefix="agni-a5-adb-")
        self.tmp = Path(self._tmp.name)
        self.log_file = self.tmp / "adb_calls.log"
        self.nosdk = self.tmp / "empty-sdk"
        self.nosdk.mkdir()

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def _create_adb(self, body: str) -> Path:
        # Import device_runner directly for deterministic Windows execution of fake adb .cmd too.
        py = self.tmp / "fake_adb.py"
        py.write_text(
            f"import os, sys, time\nLOG = r'{self.log_file}'\n"
            "with open(LOG, 'a', encoding='utf-8') as f: f.write(' '.join(sys.argv[1:]) + '\\n')\n"
            + textwrap.dedent(body),
            encoding="utf-8",
        )
        return py

    def _call_via_module(self, fake_py: Path, fn):
        sys.path.insert(0, str(DEVICE_RUNNER.parent))
        try:
            import device_runner  # type: ignore

            wrapper = self.tmp / ("fake_adb.cmd" if os.name == "nt" else "fake_adb.sh")
            if os.name == "nt":
                wrapper.write_text(f'@echo off\r\n"{sys.executable}" "{fake_py}" %*\r\n', encoding="utf-8")
            else:
                wrapper.write_text(f'#!/bin/sh\nexec "{sys.executable}" "{fake_py}" "$@"\n', encoding="utf-8")
                wrapper.chmod(wrapper.stat().st_mode | stat.S_IEXEC)
            return fn(device_runner, str(wrapper))
        finally:
            sys.path.pop(0)

    def test_ambiguous_devices_rejected(self) -> None:
        fake = self._create_adb(
            """
            if sys.argv[1:] == ['devices', '-l']:
                print('List of devices attached')
                print('ser-1 device model:Pixel_8')
                print('ser-2 device model:Pixel_9')
            """
        )
        dev, err = self._call_via_module(fake, lambda m, adb: m.select_device(adb, None))
        self.assertIsNone(dev)
        assert err is not None
        self.assertEqual(err["code"], "device_ambiguous")

    def test_unauthorized_and_offline_rejected(self) -> None:
        for state, expected_code in (("unauthorized", "device_unauthorized"), ("offline", "device_offline")):
            fake = self._create_adb(
                f"""
                if sys.argv[1:] == ['devices', '-l']:
                    print('List of devices attached')
                    print('ser-1 {state}')
                """
            )
            dev, err = self._call_via_module(fake, lambda m, adb: m.select_device(adb, None))
            self.assertIsNone(dev)
            assert err is not None
            self.assertEqual(err["code"], expected_code)

    def test_api_and_abi_mismatch_rejected(self) -> None:
        fake = self._create_adb(
            """
            args = sys.argv[1:]
            if args == ['devices', '-l']:
                print('List of devices attached')
                print('ser-1 device model:Test')
            elif 'ro.product.cpu.abilist' in args:
                print('arm64-v8a')
            elif 'ro.build.version.sdk' in args:
                print('26')
            elif 'PAGE_SIZE' in args:
                print('4096')
            """
        )
        dev, err = self._call_via_module(fake, lambda m, adb: m.select_device(adb, "ser-1", min_sdk=28))
        self.assertIsNone(dev)
        assert err is not None
        self.assertEqual(err["code"], "device_api_mismatch")

        dev, err = self._call_via_module(fake, lambda m, adb: m.select_device(adb, "ser-1", min_sdk=24, required_abi="x86_64"))
        self.assertIsNone(dev)
        assert err is not None
        self.assertEqual(err["code"], "device_abi_mismatch")

        dev, err = self._call_via_module(fake, lambda m, adb: m.select_device(adb, "ser-1", min_sdk=24, required_abi="arm64-v8a"))
        self.assertIsNone(err)
        assert dev is not None
        self.assertEqual(dev["page_size"], 4096)

    def test_run_refuses_downgrade_and_never_uninstalls_or_clears(self) -> None:
        fake = self._create_adb(
            """
            args = sys.argv[1:]
            if 'dumpsys' in args:
                print('versionCode=5 minSdk=28 targetSdk=35')
            """
        )
        res = self._call_via_module(
            fake,
            lambda m, adb: m.safe_install_and_run(adb, "ser-1", self.tmp / "app.apk", "dev.agni.sample", ".MainActivity", 2),
        )
        self.assertFalse(res["ok"])
        self.assertEqual(res["error"]["code"], "install_downgrade_refused")
        calls = self.log_file.read_text(encoding="utf-8")
        self.assertNotIn("uninstall", calls)
        self.assertNotIn("pm clear", calls)
        self.assertNotIn(" -d", calls)

    def test_reconciled_tests_clean_and_all_failure_modes(self) -> None:
        # 1. Clean pass with matching XML
        xml_ok = self.tmp / "ok.xml"
        xml_ok.write_text(
            '<testsuite><testcase classname="dev.agni.T" name="a"/><testcase classname="dev.agni.T" name="b"/></testsuite>',
            encoding="utf-8",
        )
        fake_ok = self._create_adb(
            """
            print('INSTRUMENTATION_STATUS: class=dev.agni.T')
            print('INSTRUMENTATION_STATUS: test=a')
            print('INSTRUMENTATION_STATUS_CODE: 0')
            print('INSTRUMENTATION_STATUS: class=dev.agni.T')
            print('INSTRUMENTATION_STATUS: test=b')
            print('INSTRUMENTATION_STATUS_CODE: 0')
            print('INSTRUMENTATION_CODE: -1')
            """
        )
        res = self._call_via_module(
            fake_ok,
            lambda m, adb: m.run_reconciled_tests(adb, "ser-1", "t/.R", ["dev.agni.T#a", "dev.agni.T#b"], 10.0, xml_ok),
        )
        self.assertTrue(res["ok"], res)

        # 2. Missing expected test ID
        res_miss = self._call_via_module(
            fake_ok,
            lambda m, adb: m.run_reconciled_tests(adb, "ser-1", "t/.R", ["dev.agni.T#a", "dev.agni.T#b", "dev.agni.T#c"], 10.0, None),
        )
        self.assertFalse(res_miss["ok"])
        self.assertIn("missing_tests", {e["code"] for e in res_miss["errors"]})

        # 3. Truncated stream (missing INSTRUMENTATION_CODE end record)
        fake_trunc = self._create_adb(
            """
            print('INSTRUMENTATION_STATUS: class=dev.agni.T')
            print('INSTRUMENTATION_STATUS: test=a')
            print('INSTRUMENTATION_STATUS_CODE: 0')
            """
        )
        res_trunc = self._call_via_module(
            fake_trunc,
            lambda m, adb: m.run_reconciled_tests(adb, "ser-1", "t/.R", ["dev.agni.T#a"], 10.0, None),
        )
        self.assertFalse(res_trunc["ok"])
        self.assertIn("missing_end_record", {e["code"] for e in res_trunc["errors"]})

        # 4. Duplicate test ID & late nonzero exit
        fake_dup_late = self._create_adb(
            """
            print('INSTRUMENTATION_STATUS: class=dev.agni.T')
            print('INSTRUMENTATION_STATUS: test=a')
            print('INSTRUMENTATION_STATUS_CODE: 0')
            print('INSTRUMENTATION_STATUS: class=dev.agni.T')
            print('INSTRUMENTATION_STATUS: test=a')
            print('INSTRUMENTATION_STATUS_CODE: 0')
            print('INSTRUMENTATION_CODE: 0')
            sys.exit(2)
            """
        )
        res_dup = self._call_via_module(
            fake_dup_late,
            lambda m, adb: m.run_reconciled_tests(adb, "ser-1", "t/.R", ["dev.agni.T#a"], 10.0, None),
        )
        codes = {e["code"] for e in res_dup["errors"]}
        self.assertIn("duplicate_tests", codes)
        self.assertIn("late_nonzero_exit", codes)

        # 5. Device disconnect
        fake_disc = self._create_adb(
            """
            sys.stderr.write('error: device offline\\n')
            sys.exit(1)
            """
        )
        res_disc = self._call_via_module(
            fake_disc,
            lambda m, adb: m.run_reconciled_tests(adb, "ser-1", "t/.R", ["dev.agni.T#a"], 10.0, None),
        )
        self.assertIn("device_disconnected", {e["code"] for e in res_disc["errors"]})

        # 6. Timeout deadline
        fake_slow = self._create_adb(
            """
            time.sleep(3.0)
            """
        )
        res_to = self._call_via_module(
            fake_slow,
            lambda m, adb: m.run_reconciled_tests(adb, "ser-1", "t/.R", ["dev.agni.T#a"], 0.4, None),
        )
        self.assertIn("test_timeout", {e["code"] for e in res_to["errors"]})

    def test_logs_pid_reacquisition_and_backpressure(self) -> None:
        state_file = self.tmp / "pid_count"
        fake = self._create_adb(
            f"""
            sf = r'{state_file}'
            args = sys.argv[1:]
            if 'pidof' in args:
                n = int(open(sf).read()) if os.path.exists(sf) else 0
                open(sf, 'w').write(str(n + 1))
                if n >= 1:
                    print('4321')
            elif 'logcat' in args:
                for i in range(50):
                    print(f'01-01 00:00:00.000  4321  4321 I Agni: line {{i}} ' + 'x' * 40)
            """
        )
        res = self._call_via_module(
            fake,
            lambda m, adb: m.collect_logs(adb, "ser-1", "dev.agni.sample", max_lines=10, max_bytes=300, reacquire_attempts=3, ndk_stack=None, symbols_dir=None),
        )
        self.assertTrue(res["ok"], res)
        self.assertEqual(res["pid"], "4321")
        self.assertGreaterEqual(res["pid_acquisitions"], 2)
        self.assertGreater(res["dropped_lines"], 0)
        self.assertLessEqual(len(res["logs"]), 300)


if __name__ == "__main__":
    unittest.main()
