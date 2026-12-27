"""Test-Perf P02 verification: binary batch transport, compile-once equivalence, and rollback."""

from __future__ import annotations

import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
SCRIPTS = ROOT / "scripts"
if str(SCRIPTS) not in sys.path:
    sys.path.insert(0, str(SCRIPTS))

from test_perf.batch_codec import (
    BatchInputRecord,
    BatchProtocolError,
    MODE_LAYOUT,
    MODE_LEXER,
    RESP_MAGIC,
    chunk_records,
    decode_layout_response,
    decode_lexer_response,
    encode_request,
)


class TestTP02CorpusRunners(unittest.TestCase):
    def test_01_batch_codec_raw_bytes_and_chunking_v06(self):
        tricky = [
            BatchInputRecord(0, b""),
            BatchInputRecord(1, b"\xef\xbb\xbfmodule m;\r\nfn main(): i32 { return 0; }\r\n"),
            BatchInputRecord(2, b"let s = \"a\x00b\";\xff\n"),
            BatchInputRecord(3, b"x" * 2048),
        ]
        raw = encode_request(MODE_LEXER, tricky)
        self.assertTrue(raw.startswith(b"AGFB"))
        batches, oversized = chunk_records(tricky, max_cases=2, max_bytes=1024)
        self.assertEqual(len(oversized), 1)
        self.assertEqual(oversized[0].case_id, 3)
        flattened = [r.case_id for b in batches for r in b] + [r.case_id for r in oversized]
        self.assertEqual(sorted(flattened), [0, 1, 2, 3])

    def test_02_batch_codec_rejects_corrupt_truncated_duplicate_unknown_v06(self):
        # Truncated header
        with self.assertRaises(BatchProtocolError):
            decode_lexer_response(b"AGFR")
        # Wrong magic
        with self.assertRaises(BatchProtocolError):
            decode_lexer_response(struct.pack("<4sIII", b"NOPE", 1, MODE_LEXER, 0))
        # Wrong mode
        with self.assertRaises(BatchProtocolError):
            decode_lexer_response(struct.pack("<4sIII", RESP_MAGIC, 1, MODE_LAYOUT, 0))
        # Duplicate case_id
        dup = (
            struct.pack("<4sIII", RESP_MAGIC, 1, MODE_LEXER, 2)
            + struct.pack("<6I", 7, 0, 0, 0, 0, 0)
            + struct.pack("<6I", 7, 0, 0, 0, 0, 0)
        )
        with self.assertRaises(BatchProtocolError):
            decode_lexer_response(dup, expected_ids=[7])
        # Missing / unknown expected id
        one = struct.pack("<4sIII", RESP_MAGIC, 1, MODE_LEXER, 1) + struct.pack("<6I", 9, 0, 0, 0, 0, 0)
        with self.assertRaises(BatchProtocolError):
            decode_lexer_response(one, expected_ids=[1])
        # Truncated layout payload
        bad_layout = struct.pack("<4sIII", RESP_MAGIC, 1, MODE_LAYOUT, 1) + struct.pack("<5I", 0, 0, 5, 0, 0)
        with self.assertRaises(BatchProtocolError):
            decode_layout_response(bad_layout, expected_ids=[0])

    def test_03_batch_vs_legacy_equivalence_and_rollback_v07_v08(self):
        build_dir = Path(os.environ.get("AGNI_BUILD_DIR") or (ROOT / "build-release"))
        agni = build_dir / ("agni.exe" if os.name == "nt" else "agni")
        probe = build_dir / ("agni-lex-probe.exe" if os.name == "nt" else "agni-lex-probe")
        if not (agni.exists() and probe.exists()):
            self.skipTest("build-release agni / agni-lex-probe not present")

        sample_files = [
            ROOT / "tools" / "fmt" / "lex.agni",
            ROOT / "examples" / "hello.agni",
        ]
        sample_files = [p for p in sample_files if p.exists()]
        self.assertGreaterEqual(len(sample_files), 1)

        with tempfile.TemporaryDirectory(prefix="tp02-equiv-") as td:
            td_path = Path(td)
            # Also include a malformed UTF-8 + NUL file and a valid CRLF+BOM file.
            edge_bad = td_path / "err-utf8-nul.agni"
            edge_bad.write_bytes(b"let a = 1;\x00\xff\n")
            edge_bom = td_path / "ok-bom-crlf.agni"
            edge_bom.write_bytes(b"\xef\xbb\xbfmodule m;\r\nfn main(): i32 { return 0; }\r\n")
            inputs = [str(p) for p in [*sample_files, edge_bad, edge_bom]]

            # Lexer: batched vs AGNI_FMT_LEGACY=1
            batch_lex = subprocess.run(
                [sys.executable, str(ROOT / "tests" / "test_fmt.py"), str(agni), str(probe), str(td_path / "b-lex"), *inputs],
                cwd=ROOT,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertEqual(batch_lex.returncode, 0, batch_lex.stdout + batch_lex.stderr)
            legacy_lex = subprocess.run(
                [sys.executable, str(ROOT / "tests" / "test_fmt.py"), "--legacy", str(agni), str(probe), str(td_path / "l-lex"), *inputs],
                cwd=ROOT,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertEqual(legacy_lex.returncode, 0, legacy_lex.stdout + legacy_lex.stderr)
            self.assertEqual(batch_lex.stdout.splitlines(), legacy_lex.stdout.splitlines())

            # Layout: batched vs AGNI_FMT_LEGACY=1 on valid inputs
            valid_inputs = [str(p) for p in [*sample_files, edge_bom]]
            batch_lay = subprocess.run(
                [sys.executable, str(ROOT / "tests" / "test_fmt.py"), "--layout", str(agni), str(probe), str(td_path / "b-lay"), *valid_inputs],
                cwd=ROOT,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertEqual(batch_lay.returncode, 0, batch_lay.stdout + batch_lay.stderr)
            legacy_lay = subprocess.run(
                [sys.executable, str(ROOT / "tests" / "test_fmt.py"), "--legacy", "--layout", str(agni), str(probe), str(td_path / "l-lay"), *valid_inputs],
                cwd=ROOT,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertEqual(legacy_lay.returncode, 0, legacy_lay.stdout + legacy_lay.stderr)
            self.assertEqual(batch_lay.stdout.splitlines(), legacy_lay.stdout.splitlines())


if __name__ == "__main__":
    unittest.main()
