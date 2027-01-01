#!/usr/bin/env python3
"""Cross-validates wire-v1.json against Agni core/src/lib.agni and Kotlin ServiceError.kt."""
from __future__ import annotations

import json
import re
import sys
from pathlib import Path

AGNI_PKG = Path(r"C:\repos\android-work\agni-packages\packages\android-services")
KOTLIN_ERR = Path(r"C:\repos\android-work\agni\tools\android\services-host\core\src\main\kotlin\com\agni\services\core\ServiceError.kt")


def parse_agni_consts(text: str, prefix: str) -> dict[str, int]:
    pat = re.compile(rf"^pub const {re.escape(prefix)}([A-Z0-9_]+):\s*u\d+\s*=\s*(\d+);", re.MULTILINE)
    return {m.group(1): int(m.group(2)) for m in pat.finditer(text)}


def parse_kt_enum(text: str, enum_name: str) -> dict[str, int]:
    m = re.search(rf"enum class {re.escape(enum_name)}\b[^{{]*\{{(.*?)\}}", text, re.DOTALL)
    if not m:
        return {}
    body = m.group(1).split(";")[0]
    pat = re.compile(r"([A-Z0-9_]+)\((\d+)")
    return {em.group(1): int(em.group(2)) for em in pat.finditer(body)}


def main() -> int:
    schema = json.loads((AGNI_PKG / "schema" / "wire-v1.json").read_text(encoding="utf-8"))
    agni_text = (AGNI_PKG / "src" / "lib.agni").read_text(encoding="utf-8")
    kt_text = KOTLIN_ERR.read_text(encoding="utf-8")

    checks = [
        ("error_codes", "ERR_", "ServiceError"),
        ("capability_states", "CAP_", "CapabilityState"),
        ("terminal_states", "STATE_", "TerminalState"),
        ("cancel_reasons", "CANCEL_", "CancelReason"),
        ("services", "SVC_", "ServiceId"),
        ("ops", "OP_", "WireOp"),
    ]
    errors: list[str] = []
    for json_key, agni_prefix, kt_enum in checks:
        expected = schema[json_key]
        actual_agni = parse_agni_consts(agni_text, agni_prefix)
        actual_kt = parse_kt_enum(kt_text, kt_enum)
        if actual_agni != expected:
            errors.append(f"{json_key}: agni mismatch actual={actual_agni} expected={expected}")
        if actual_kt != expected:
            errors.append(f"{json_key}: kotlin mismatch actual={actual_kt} expected={expected}")

    if errors:
        for e in errors:
            print(f"FAIL: {e}", file=sys.stderr)
        return 1
    print("A8_WIRE_PARITY: OK (6 enums identical across wire-v1.json, Agni, Kotlin)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
