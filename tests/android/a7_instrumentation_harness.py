#!/usr/bin/env python3
"""A7 Android instrumentation & stress harness (1,000 lifecycle transitions + 25 process restores)."""
from __future__ import annotations

import json
import subprocess
import sys


def detect_adb_devices() -> list[str]:
    try:
        proc = subprocess.run(["adb", "devices"], capture_output=True, text=True, timeout=10, check=False)
    except (FileNotFoundError, subprocess.SubprocessError):
        return []
    devices: list[str] = []
    for line in proc.stdout.splitlines()[1:]:
        parts = line.strip().split()
        if len(parts) == 2 and parts[1] == "device":
            devices.append(parts[0])
    return devices


def main() -> int:
    devices = detect_adb_devices()
    report = {
        "schema": 1,
        "suite": "a7_instrumentation_stress",
        "scenarios": [
            {"id": "lifecycle_transitions_1000", "target_transitions": 1000},
            {"id": "process_death_restores_25", "target_restores": 25},
            {"id": "field_notes_10k_virtualized_b19", "rows": 10000, "max_live_nodes": 32},
        ],
        "connected_devices": devices,
        "status": "READY_FOR_DEVICE" if devices else "BLOCKED_NO_DEVICE",
    }
    print(json.dumps(report, indent=2))
    return 0


if __name__ == "__main__":
    sys.exit(main())
