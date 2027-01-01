#!/usr/bin/env python3
"""A4-07 live compiler --deny-panic-from E2E test against candidate agni.exe."""

from __future__ import annotations

import os
import subprocess
import sys
import tempfile
from pathlib import Path

AGNI = Path(os.environ.get("AGNI_BIN", r"C:\repos\android-work\state\build-a1\agni.exe"))
NDK = Path(os.environ.get("AGNI_ANDROID_NDK", r"C:\repos\android-work\state\sdk\ndk\30.0.16248370"))

SAFE_SRC = """module a4_panic_safe;

export C fn a4_safe_xor(a: i64, b: i64): i64 {
    return a ^ b;
}

export C fn a4_safe_wrap_add(a: i64, b: i64): i64 {
    return a +% b;
}
"""

BAD_OVERFLOW_SRC = """module a4_panic_bad_overflow;

export C fn a4_checked_mul_trap(a: i64, b: i64): i64 {
    return a * b;
}
"""

BAD_DIV_SRC = """module a4_panic_bad_div;

export C fn a4_div_trap(a: i64, b: i64): i64 {
    return a / b;
}
"""


def run(args: list[str], env: dict[str, str]) -> subprocess.CompletedProcess:
    return subprocess.run(args, capture_output=True, text=True, env=env, check=False)


def main() -> int:
    if not AGNI.exists():
        print(f"FAIL: missing AGNI_BIN={AGNI}", file=sys.stderr)
        return 1

    env = dict(os.environ)
    env["AGNI_DAEMON"] = "0"
    env["AGNI_ANDROID_NDK"] = str(NDK)

    with tempfile.TemporaryDirectory(prefix="agni_a4_deny_panic_") as td:
        w = Path(td)
        safe = w / "safe.agni"
        bad_ov = w / "bad_overflow.agni"
        bad_ex = w / "bad_div.agni"
        safe.write_text(SAFE_SRC, encoding="utf-8")
        bad_ov.write_text(BAD_OVERFLOW_SRC, encoding="utf-8")
        bad_ex.write_text(BAD_DIV_SRC, encoding="utf-8")

        for tgt in ("android-arm64", "android-x64"):
            r = run([str(AGNI), "check", str(safe), "--target", tgt, "--deny-panic-from=a4_safe_xor,a4_safe_wrap_add"], env)
            assert r.returncode == 0, f"safe {tgt} failed ({r.returncode}):\n{r.stdout}\n{r.stderr}"

            r_ov = run([str(AGNI), "check", str(bad_ov), "--target", tgt, "--deny-panic-from=a4_checked_mul_trap"], env)
            combined_ov = r_ov.stdout + r_ov.stderr
            assert r_ov.returncode != 0 and "E0613" in combined_ov, f"overflow {tgt} expected E0613, got {r_ov.returncode}:\n{combined_ov}"

            r_ex = run([str(AGNI), "check", str(bad_ex), "--target", tgt, "--deny-panic-from=a4_div_trap"], env)
            combined_ex = r_ex.stdout + r_ex.stderr
            assert r_ex.returncode != 0 and "E0613" in combined_ex, f"div {tgt} expected E0613, got {r_ex.returncode}:\n{combined_ex}"

    print("A4_DENY_PANIC_E2E: PASS (android-arm64 + android-x64: safe ok, overflow E0613, div-by-zero E0613)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
