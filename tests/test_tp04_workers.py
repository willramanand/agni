"""Test-Perf P04 verification: persistent isolated workers, recycling, crash recovery, protocol guards."""

from __future__ import annotations

import io
import os
from pathlib import Path
import random
import struct
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]
SCRIPTS = ROOT / "scripts"
if str(SCRIPTS) not in sys.path:
    sys.path.insert(0, str(SCRIPTS))

from test_perf.worker_pool import (
    MAX_FRAME_BYTES,
    WorkerPool,
    WorkerProtocolError,
    WorkerRequest,
    encode_frame,
    read_json_frame,
)

BUILD_DIR = Path(os.environ.get("AGNI_BUILD_DIR") or (ROOT / "build-release"))
EXT = ".exe" if os.name == "nt" else ""


class TestTP04Workers(unittest.TestCase):
    def _worker_bin(self) -> Path:
        exe = BUILD_DIR / f"agni-test-worker{EXT}"
        if not exe.exists():
            self.skipTest(f"{exe} not built")
        return exe

    def test_01_frame_protocol_bounds_and_truncation_v29(self):
        # Oversized outbound frame rejected before writing.
        with self.assertRaises(WorkerProtocolError):
            encode_frame(b"x" * 32, max_bytes=16)
        # Oversized inbound header rejected before reading payload.
        oversized = struct.pack("<I", MAX_FRAME_BYTES + 1)
        with self.assertRaises(WorkerProtocolError):
            read_json_frame(io.BytesIO(oversized))
        # Truncated payload rejected cleanly.
        truncated = struct.pack("<I", 20) + b'{"type":"Ready"'
        with self.assertRaises(WorkerProtocolError):
            read_json_frame(io.BytesIO(truncated))
        # Malformed JSON rejected cleanly.
        bad_json = struct.pack("<I", 4) + b"{bad"
        with self.assertRaises(WorkerProtocolError):
            read_json_frame(io.BytesIO(bad_json))

    def test_02_randomized_stress_and_order_independence_v11(self):
        exe = self._worker_bin()
        corpus = [
            ("ok-add", b"module m;\nfn add(a: i32, b: i32): i32 { return a + b; }\n", "linux-x64", True),
            ("ok-win", b"module m;\nfn f(): i32 { return 42; }\n", "windows-x64", True),
            ("ok-mac", b"module m;\nfn g(x: i32): i32 { return x * 2; }\n", "macos-arm64", True),
            ("err-type", b"module m;\nfn bad(): i32 { return false; }\n", "linux-x64", False),
            ("err-utf8", b"module m;\nlet x = 1;\xff\n", "linux-x64", False),
        ]
        rng = random.Random(20261227)
        baseline_sigs: dict[str, tuple[bool, str, tuple[str, ...]]] = {}
        with WorkerPool(exe, max_cases_per_worker=100) as pool:
            for i in range(260):
                name, src, target, expect_ok = corpus[i % len(corpus)] if i < len(corpus) else rng.choice(corpus)
                res = pool.run_case(
                    WorkerRequest(
                        request_id=f"req-{i}",
                        case_id=name,
                        source=src,
                        target=target,
                        stage="borrow",
                    )
                )
                self.assertTrue(res.audit_clean)
                self.assertEqual(res.succeeded, expect_ok)
                sig = (res.succeeded, res.outcome, tuple(d["code"] for d in res.diagnostics))
                if name not in baseline_sigs:
                    baseline_sigs[name] = sig
                else:
                    self.assertEqual(sig, baseline_sigs[name], f"order-dependent drift on {name}")
            # 260 cases with max_cases=100 must recycle cleanly (>= 3 spawns, >= 2 recycles).
            self.assertGreaterEqual(pool.total_spawns, 3)
            self.assertGreaterEqual(pool.total_recycles, 2)

    def test_03_crash_mid_batch_recovery_and_epoch_fencing_v12(self):
        exe = self._worker_bin()
        with WorkerPool(exe, max_cases_per_worker=50) as pool:
            ok1 = pool.run_case(
                WorkerRequest(request_id="c1", case_id="ok1", source=b"module m;\nfn f(): i32 { return 1; }\n")
            )
            self.assertTrue(ok1.succeeded)
            gen1 = ok1.worker_generation

            # Inject deterministic worker crash right after Began.
            with self.assertRaises(WorkerProtocolError):
                pool.run_case(
                    WorkerRequest(
                        request_id="c2-crash",
                        case_id="crash-case",
                        source=b"module m;\n",
                        crash_after_began=True,
                    )
                )
            self.assertEqual(pool.total_crashes, 1)

            # Next case must spawn a fresh generation cleanly with zero contamination.
            ok3 = pool.run_case(
                WorkerRequest(request_id="c3", case_id="ok3", source=b"module m;\nfn f(): i32 { return 2; }\n")
            )
            self.assertTrue(ok3.succeeded)
            self.assertTrue(ok3.audit_clean)
            self.assertGreater(ok3.worker_generation, gen1)


if __name__ == "__main__":
    unittest.main()
