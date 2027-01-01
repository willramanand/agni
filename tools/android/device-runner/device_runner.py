#!/usr/bin/env python3
"""Strict ADB device discovery, safe install/run, reconciled test runner, and app-scoped log collector."""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import time
import xml.etree.ElementTree as ET
from pathlib import Path
from typing import Any


def resolve_adb(sdk_root: Path | None) -> str | None:
    exe = "adb.exe" if os.name == "nt" else "adb"
    if sdk_root:
        cand = sdk_root / "platform-tools" / exe
        if cand.is_file():
            return str(cand)
    return shutil.which(exe) or shutil.which("adb")


def run_adb(adb: str, args: list[str], timeout: float = 30.0, input_text: str | None = None) -> tuple[int, str, str, bool]:
    try:
        proc = subprocess.run(
            [adb, *args],
            input=input_text,
            capture_output=True,
            text=True,
            timeout=timeout,
            check=False,
        )
        return proc.returncode, proc.stdout, proc.stderr, False
    except subprocess.TimeoutExpired as exc:
        out = exc.stdout.decode("utf-8", errors="replace") if isinstance(exc.stdout, bytes) else (exc.stdout or "")
        err = exc.stderr.decode("utf-8", errors="replace") if isinstance(exc.stderr, bytes) else (exc.stderr or "")
        return -1, out, err + "\ntimed out", True


def parse_devices_output(text: str) -> list[dict[str, Any]]:
    devices: list[dict[str, Any]] = []
    for raw in text.splitlines():
        line = raw.strip()
        if not line or line.startswith("List of devices") or line.startswith("* daemon"):
            continue
        parts = line.split()
        if len(parts) < 2:
            continue
        serial, raw_state = parts[0], parts[1]
        state_map = {"device": "authorized", "offline": "offline", "unauthorized": "unauthorized"}
        entry: dict[str, Any] = {
            "serial": serial,
            "raw_state": raw_state,
            "state": state_map.get(raw_state, raw_state),
            "abis": [],
            "api_level": None,
            "page_size": None,
        }
        for tok in parts[2:]:
            if tok.startswith("model:"):
                entry["model"] = tok[6:]
            elif tok.startswith("product:"):
                entry["product"] = tok[8:]
        devices.append(entry)
    return devices


def probe_device(adb: str, dev: dict[str, Any]) -> dict[str, Any]:
    if dev["state"] != "authorized":
        return dev
    s = dev["serial"]
    rc, out, err, _ = run_adb(adb, ["-s", s, "shell", "getprop", "ro.product.cpu.abilist"], timeout=15.0)
    if rc != 0:
        dev["probe_error"] = err.strip() or "getprop ro.product.cpu.abilist failed"
        return dev
    dev["abis"] = [x.strip() for x in out.strip().split(",") if x.strip()]

    rc, out, err, _ = run_adb(adb, ["-s", s, "shell", "getprop", "ro.build.version.sdk"], timeout=15.0)
    if rc != 0:
        dev["probe_error"] = err.strip() or "getprop ro.build.version.sdk failed"
        return dev
    if out.strip().isdigit():
        dev["api_level"] = int(out.strip())

    rc, out, _, _ = run_adb(adb, ["-s", s, "shell", "getconf", "PAGE_SIZE"], timeout=15.0)
    if rc == 0 and out.strip().isdigit():
        dev["page_size"] = int(out.strip())
    return dev


def select_device(adb: str, serial: str | None, min_sdk: int | None = None, required_abi: str | None = None) -> tuple[dict[str, Any] | None, dict[str, str] | None]:
    rc, out, err, timed_out = run_adb(adb, ["devices", "-l"], timeout=15.0)
    if timed_out or rc != 0:
        return None, {"code": "adb_failed", "message": err.strip() or f"adb devices exited {rc}"}
    devices = parse_devices_output(out)
    if serial:
        match = [d for d in devices if d["serial"] == serial]
        if not match:
            return None, {"code": "device_not_found", "message": f"device not found: {serial}"}
        dev = match[0]
    else:
        auth = [d for d in devices if d["state"] == "authorized"]
        if len(auth) == 0:
            if devices:
                return None, {"code": f"device_{devices[0]['state']}", "message": f"device not authorized: {devices[0]['serial']} ({devices[0]['state']})"}
            return None, {"code": "device_missing", "message": "no Android devices connected"}
        if len(auth) > 1:
            return None, {"code": "device_ambiguous", "message": "multiple authorized devices connected; pass --device <serial>"}
        dev = auth[0]
    if dev["state"] != "authorized":
        return None, {"code": f"device_{dev['state']}", "message": f"device {dev['serial']} is {dev['state']}"}
    probe_device(adb, dev)
    if dev.get("probe_error"):
        return None, {"code": "device_probe_failed", "message": dev["probe_error"]}
    if min_sdk is not None and (dev["api_level"] is None or dev["api_level"] < min_sdk):
        return None, {"code": "device_api_mismatch", "message": f"device API {dev['api_level']} < required {min_sdk}"}
    if required_abi and required_abi not in dev["abis"]:
        return None, {"code": "device_abi_mismatch", "message": f"device ABIs {dev['abis']} lack {required_abi}"}
    return dev, None


def safe_install_and_run(adb: str, serial: str, apk: Path, app_id: str, activity: str, version_code: int) -> dict[str, Any]:
    # Check installed versionCode without ever uninstalling or clearing data.
    rc, out, _, _ = run_adb(adb, ["-s", serial, "shell", "dumpsys", "package", app_id], timeout=15.0)
    if rc == 0:
        m = re.search(r"versionCode=(\d+)", out)
        if m and int(m.group(1)) > version_code:
            return {
                "ok": False,
                "error": {
                    "code": "install_downgrade_refused",
                    "message": f"refusing downgrade from {m.group(1)} to {version_code}; never auto-uninstalls or clears data",
                },
            }
    rc, out, err, timed_out = run_adb(adb, ["-s", serial, "install", "-r", str(apk)], timeout=120.0)
    combined = out + err
    if timed_out or rc != 0 or "INSTALL_FAILED_" in combined:
        return {"ok": False, "error": {"code": "install_failed", "message": combined.strip()}}
    component = f"{app_id}/{activity}"
    rc, out, err, timed_out = run_adb(adb, ["-s", serial, "shell", "am", "start", "-n", component], timeout=30.0)
    combined = out + err
    if timed_out or rc != 0 or "Error:" in combined:
        return {"ok": False, "error": {"code": "launch_failed", "message": combined.strip()}}
    return {"ok": True, "device": serial, "component": component}


def parse_instrumentation(text: str) -> dict[str, Any]:
    cur_class = ""
    cur_test = ""
    finished: set[str] = set()
    executed: list[str] = []
    passed: list[str] = []
    failed: list[str] = []
    skipped: list[str] = []
    duplicates: list[str] = []
    end_record_seen = False
    instr_code: int | None = None
    run_id_echo = ""

    for raw in text.splitlines():
        line = raw.rstrip("\r")
        if line.startswith("INSTRUMENTATION_STATUS: class="):
            cur_class = line[30:]
        elif line.startswith("INSTRUMENTATION_STATUS: test="):
            cur_test = line[29:]
        elif line.startswith("INSTRUMENTATION_STATUS: agni_run_id="):
            run_id_echo = line[36:]
        elif line.startswith("INSTRUMENTATION_STATUS_CODE: "):
            code_str = line[29:].strip()
            try:
                code = int(code_str)
            except ValueError:
                continue
            if code != 1 and cur_class and cur_test:
                tid = f"{cur_class}#{cur_test}"
                if tid in finished:
                    duplicates.append(tid)
                else:
                    finished.add(tid)
                    executed.append(tid)
                    if code == 0:
                        passed.append(tid)
                    elif code in (-3, -4):
                        skipped.append(tid)
                    else:
                        failed.append(tid)
                cur_class = ""
                cur_test = ""
        elif line.startswith("INSTRUMENTATION_CODE: "):
            code_str = line[22:].strip()
            try:
                instr_code = int(code_str)
                end_record_seen = True
            except ValueError:
                pass
    return {
        "executed": executed,
        "passed": passed,
        "failed": failed,
        "skipped": skipped,
        "duplicates": duplicates,
        "end_record_seen": end_record_seen,
        "instrumentation_code": instr_code,
        "run_id_echo": run_id_echo,
    }


def reconcile_xml(xml_path: Path, executed: set[str], failed: set[str]) -> list[dict[str, str]]:
    errs: list[dict[str, str]] = []
    try:
        tree = ET.parse(xml_path)
    except (OSError, ET.ParseError) as exc:
        return [{"code": "xml_unreadable", "message": str(exc)}]
    xml_ids: set[str] = set()
    for tc in tree.iter("testcase"):
        cls = tc.attrib.get("classname", "")
        name = tc.attrib.get("name", "")
        if not cls or not name:
            continue
        tid = f"{cls}#{name}"
        xml_ids.add(tid)
        xml_failed = tc.find("failure") is not None or tc.find("error") is not None
        if tid not in executed:
            errs.append({"code": "xml_mismatch", "message": f"in XML but missing from stream: {tid}"})
        elif xml_failed and tid not in failed:
            errs.append({"code": "xml_mismatch", "message": f"failed in XML but not in stream: {tid}"})
    for tid in sorted(executed - xml_ids):
        errs.append({"code": "xml_mismatch", "message": f"in stream but missing from XML: {tid}"})
    return errs


def run_reconciled_tests(
    adb: str,
    serial: str,
    instrumentation: str,
    expected_tests: list[str],
    timeout_s: float,
    xml_report: Path | None,
) -> dict[str, Any]:
    run_id = hashlib.sha256(f"agni-{time.time_ns()}-{serial}".encode()).hexdigest()[:16]
    errors: list[dict[str, str]] = []
    if len(expected_tests) != len(set(expected_tests)):
        return {"ok": False, "run_id": run_id, "errors": [{"code": "expected_tests_duplicate", "message": "duplicate expected test IDs"}]}

    rc, out, err, timed_out = run_adb(
        adb,
        ["-s", serial, "shell", "am", "instrument", "-w", "-r", "-e", "agni_run_id", run_id, instrumentation],
        timeout=timeout_s,
    )
    if timed_out:
        errors.append({"code": "test_timeout", "message": f"deadline exceeded ({timeout_s}s)"})
    if any(tok in err.lower() for tok in ("device offline", "device not found", "closed")):
        errors.append({"code": "device_disconnected", "message": err.strip()})

    parsed = parse_instrumentation(out)
    if not parsed["end_record_seen"]:
        errors.append({"code": "missing_end_record", "message": "stream truncated before INSTRUMENTATION_CODE"})
    elif parsed["instrumentation_code"] != -1:
        errors.append({"code": "late_nonzero_exit", "message": f"instrumentation code {parsed['instrumentation_code']}"})
    if not timed_out and rc != 0:
        errors.append({"code": "late_nonzero_exit", "message": f"adb exited with {rc}"})
    if parsed["duplicates"]:
        errors.append({"code": "duplicate_tests", "message": f"duplicate test IDs: {parsed['duplicates']}"})

    executed_set = set(parsed["executed"])
    failed_set = set(parsed["failed"])
    missing = [tid for tid in expected_tests if tid not in executed_set]
    if missing:
        errors.append({"code": "missing_tests", "message": f"{len(missing)} expected test(s) missing"})
    if failed_set:
        errors.append({"code": "test_failures", "message": f"{len(failed_set)} test(s) failed"})
    if xml_report:
        errors.extend(reconcile_xml(xml_report, executed_set, failed_set))

    return {
        "schema": 1,
        "ok": len(errors) == 0,
        "run_id": run_id,
        "device": serial,
        "expected_count": len(expected_tests),
        "executed_count": len(parsed["executed"]),
        "passed": parsed["passed"],
        "failed": parsed["failed"],
        "skipped": parsed["skipped"],
        "missing": missing,
        "duplicates": parsed["duplicates"],
        "end_record_seen": parsed["end_record_seen"],
        "instrumentation_code": parsed["instrumentation_code"],
        "process_exit_code": rc,
        "errors": errors,
    }


def collect_logs(
    adb: str,
    serial: str,
    package: str,
    max_lines: int,
    max_bytes: int,
    reacquire_attempts: int,
    ndk_stack: Path | None,
    symbols_dir: Path | None,
) -> dict[str, Any]:
    pid = ""
    acquisitions = 0
    for _ in range(max(1, reacquire_attempts)):
        acquisitions += 1
        rc, out, _, _ = run_adb(adb, ["-s", serial, "shell", "pidof", package], timeout=10.0)
        if rc == 0 and out.strip():
            pid = out.strip().split()[0]
            break
    if not pid:
        return {"ok": False, "pid_acquisitions": acquisitions, "error": {"code": "app_pid_not_found", "message": f"no running PID for {package}"}}

    rc, out, err, timed_out = run_adb(adb, ["-s", serial, "logcat", "-d", "-v", "threadtime", f"--pid={pid}"], timeout=30.0)
    if timed_out or rc != 0:
        return {"ok": False, "pid": pid, "error": {"code": "logcat_failed", "message": err.strip() or f"logcat exited {rc}"}}

    lines = out.splitlines()
    dropped_lines = 0
    dropped_bytes = 0
    if len(lines) > max_lines:
        drop_n = len(lines) - max_lines
        dropped_bytes += sum(len(l) + 1 for l in lines[:drop_n])
        dropped_lines += drop_n
        lines = lines[drop_n:]

    kept: list[str] = []
    used_bytes = 0
    for line in reversed(lines):
        cost = len(line) + 1
        if used_bytes + cost > max_bytes:
            dropped_lines += 1
            dropped_bytes += cost
        else:
            kept.append(line)
            used_bytes += cost
    kept.reverse()
    filtered = "\n".join(kept) + ("\n" if kept else "")
    crash_detected = any(tok in filtered for tok in ("backtrace:", "signal ", "FATAL EXCEPTION"))
    symbolized = ""
    if crash_detected and ndk_stack and ndk_stack.is_file() and symbols_dir and symbols_dir.is_dir():
        proc = subprocess.run(
            [str(ndk_stack), "-sym", str(symbols_dir)],
            input=filtered,
            capture_output=True,
            text=True,
            timeout=30,
            check=False,
        )
        if proc.returncode == 0:
            symbolized = proc.stdout

    return {
        "schema": 1,
        "ok": True,
        "device": serial,
        "package": package,
        "pid": pid,
        "pid_acquisitions": acquisitions,
        "dropped_lines": dropped_lines,
        "dropped_bytes": dropped_bytes,
        "crash_detected": crash_detected,
        "symbolized": bool(symbolized),
        "logs": filtered,
        "symbolized_trace": symbolized,
    }


def main() -> int:
    parser = argparse.ArgumentParser(description="Agni Android device discovery, run, test, and log runner.")
    sub = parser.add_subparsers(dest="cmd", required=True)

    p_dev = sub.add_parser("devices")
    p_dev.add_argument("--sdk", type=Path)
    p_dev.add_argument("--device")
    p_dev.add_argument("--min-sdk", type=int)
    p_dev.add_argument("--abi")

    p_run = sub.add_parser("run")
    p_run.add_argument("--sdk", type=Path)
    p_run.add_argument("--device")
    p_run.add_argument("--apk", type=Path, required=True)
    p_run.add_argument("--app-id", required=True)
    p_run.add_argument("--activity", default=".MainActivity")
    p_run.add_argument("--version-code", type=int, default=1)
    p_run.add_argument("--min-sdk", type=int, default=28)

    p_test = sub.add_parser("test")
    p_test.add_argument("--sdk", type=Path)
    p_test.add_argument("--device")
    p_test.add_argument("--instrumentation", required=True)
    p_test.add_argument("--expected-tests", type=Path)
    p_test.add_argument("--xml-report", type=Path)
    p_test.add_argument("--timeout-s", type=float, default=120.0)
    p_test.add_argument("--min-sdk", type=int, default=28)

    p_logs = sub.add_parser("logs")
    p_logs.add_argument("--sdk", type=Path)
    p_logs.add_argument("--device")
    p_logs.add_argument("--package", required=True)
    p_logs.add_argument("--lines", type=int, default=500)
    p_logs.add_argument("--max-bytes", type=int, default=524288)
    p_logs.add_argument("--reacquire-attempts", type=int, default=3)
    p_logs.add_argument("--ndk-stack", type=Path)
    p_logs.add_argument("--symbols", type=Path)

    args = parser.parse_args()
    sdk_root = args.sdk or (Path(os.environ["ANDROID_HOME"]) if "ANDROID_HOME" in os.environ else None)
    adb = resolve_adb(sdk_root)
    if not adb:
        print(json.dumps({"ok": False, "error": {"code": "adb_missing", "message": "adb not found"}}))
        return 1

    if args.cmd == "devices":
        if args.device or args.min_sdk or args.abi:
            dev, err = select_device(adb, args.device, args.min_sdk, args.abi)
            payload = {"schema": 1, "ok": err is None, "selected": dev, "error": err}
        else:
            rc, out, stderr, _ = run_adb(adb, ["devices", "-l"], timeout=15.0)
            devs = [probe_device(adb, d) for d in parse_devices_output(out)] if rc == 0 else []
            payload = {"schema": 1, "ok": rc == 0, "devices": devs, "error": None if rc == 0 else {"code": "adb_failed", "message": stderr}}
        print(json.dumps(payload, indent=2))
        return 0 if payload["ok"] else 1

    if args.cmd == "run":
        dev, err = select_device(adb, args.device, args.min_sdk, None)
        if err:
            print(json.dumps({"schema": 1, "ok": False, "error": err}, indent=2))
            return 1
        assert dev is not None
        payload = safe_install_and_run(adb, dev["serial"], args.apk, args.app_id, args.activity, args.version_code)
        print(json.dumps(payload, indent=2))
        return 0 if payload["ok"] else 1

    if args.cmd == "test":
        dev, err = select_device(adb, args.device, args.min_sdk, None)
        if err:
            print(json.dumps({"schema": 1, "ok": False, "error": err}, indent=2))
            return 1
        assert dev is not None
        expected: list[str] = []
        if args.expected_tests:
            expected = [
                line.strip()
                for line in args.expected_tests.read_text(encoding="utf-8").splitlines()
                if line.strip() and not line.strip().startswith("#")
            ]
        payload = run_reconciled_tests(adb, dev["serial"], args.instrumentation, expected, args.timeout_s, args.xml_report)
        print(json.dumps(payload, indent=2))
        return 0 if payload["ok"] else 1

    if args.cmd == "logs":
        dev, err = select_device(adb, args.device, None, None)
        if err:
            print(json.dumps({"schema": 1, "ok": False, "error": err}, indent=2))
            return 1
        assert dev is not None
        payload = collect_logs(adb, dev["serial"], args.package, args.lines, args.max_bytes, args.reacquire_attempts, args.ndk_stack, args.symbols)
        print(json.dumps(payload, indent=2))
        return 0 if payload["ok"] else 1

    return 2


if __name__ == "__main__":
    raise SystemExit(main())
