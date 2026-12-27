"""Versioned binary batch transport (AGFB / AGFR) for compile-once corpus runners (Test-Perf P02).

Request format (AGFB v1):
  magic:        4 bytes = b"AGFB"
  version:      u32 LE  = 1
  mode:         u32 LE  (1 = lexer, 2 = layout)
  record_count: u32 LE
  repeated record_count times:
    case_id:     u32 LE
    flags:       u32 LE
    payload_len: u32 LE
    payload:     payload_len raw bytes (preserves NUL, BOM, invalid UTF-8, CRLF, empty)

Response format (AGFR v1):
  magic:        4 bytes = b"AGFR"
  version:      u32 LE  = 1
  mode:         u32 LE  (1 = lexer, 2 = layout)
  record_count: u32 LE
  For mode == 1 (lexer):
    case_id:     u32 LE
    status:      u32 LE (0 = ok, 1 = lex/utf8 error)
    error_code:  u32 LE
    err_start:   u32 LE
    err_end:     u32 LE
    piece_count: u32 LE
    pieces:      piece_count * (u32 kind, u32 start, u32 end)
  For mode == 2 (layout):
    case_id:     u32 LE
    failed:      u32 LE (0 = ok, nonzero = layout failure code)
    mark_count:  u32 LE
    split_count: u32 LE
    end_count:   u32 LE
    marks:       mark_count * (u32 at, u32 role)
    splits:      split_count * u32
    ends:        end_count * u32
"""

from __future__ import annotations

from dataclasses import dataclass
import hashlib
import struct
from typing import Iterable, Sequence

REQ_MAGIC = b"AGFB"
RESP_MAGIC = b"AGFR"
VERSION = 1

MODE_LEXER = 1
MODE_LAYOUT = 2

DEFAULT_MAX_CASES = 64
DEFAULT_MAX_BYTES = 8 * 1024 * 1024
MAX_SINGLE_RECORD_BYTES = 64 * 1024 * 1024
MAX_RESPONSE_ITEMS = 8_000_000


class BatchProtocolError(ValueError):
    """Raised when a batch request or response violates framing, bounds, or case accounting."""


@dataclass(frozen=True)
class BatchInputRecord:
    case_id: int
    payload: bytes
    flags: int = 0

    @property
    def digest(self) -> str:
        return hashlib.sha256(self.payload).hexdigest()


@dataclass(frozen=True)
class LexerBatchResult:
    case_id: int
    status: int
    error_code: int
    err_start: int
    err_end: int
    triples: tuple[int, ...]


@dataclass(frozen=True)
class LayoutBatchResult:
    case_id: int
    failed: int
    roles: tuple[int, ...]
    splits: tuple[int, ...]
    ends: tuple[int, ...]


def chunk_records(
    records: Sequence[BatchInputRecord],
    *,
    max_cases: int = DEFAULT_MAX_CASES,
    max_bytes: int = DEFAULT_MAX_BYTES,
) -> tuple[list[list[BatchInputRecord]], list[BatchInputRecord]]:
    """Split records into bounded batches plus oversized single-case records.

    Returns (batches, oversized_records). Every input record appears in exactly one output slot.
    """
    if max_cases < 1 or max_bytes < 1:
        raise ValueError("max_cases and max_bytes must be >= 1")
    batches: list[list[BatchInputRecord]] = []
    oversized: list[BatchInputRecord] = []
    current: list[BatchInputRecord] = []
    current_bytes = 0

    for rec in records:
        size = len(rec.payload)
        if size > max_bytes:
            oversized.append(rec)
            continue
        if current and (len(current) >= max_cases or current_bytes + size > max_bytes):
            batches.append(current)
            current = []
            current_bytes = 0
        current.append(rec)
        current_bytes += size

    if current:
        batches.append(current)
    return batches, oversized


def encode_request(mode: int, records: Sequence[BatchInputRecord]) -> bytes:
    """Serialize a batch request with overflow-safe length headers."""
    if mode not in (MODE_LEXER, MODE_LAYOUT):
        raise BatchProtocolError(f"unsupported batch mode {mode}")
    seen_ids: set[int] = set()
    parts: list[bytes] = [struct.pack("<4sIII", REQ_MAGIC, VERSION, mode, len(records))]
    for rec in records:
        if rec.case_id < 0 or rec.case_id > 0xFFFFFFFF:
            raise BatchProtocolError(f"case_id out of u32 range: {rec.case_id}")
        if rec.case_id in seen_ids:
            raise BatchProtocolError(f"duplicate case_id in request: {rec.case_id}")
        seen_ids.add(rec.case_id)
        if len(rec.payload) > MAX_SINGLE_RECORD_BYTES:
            raise BatchProtocolError(
                f"record {rec.case_id} payload {len(rec.payload)} exceeds limit {MAX_SINGLE_RECORD_BYTES}"
            )
        parts.append(struct.pack("<III", rec.case_id, rec.flags & 0xFFFFFFFF, len(rec.payload)))
        parts.append(rec.payload)
    return b"".join(parts)


def _read_u32s(buf: memoryview, offset: int, count: int, *, label: str) -> tuple[tuple[int, ...], int]:
    if count < 0 or count > MAX_RESPONSE_ITEMS:
        raise BatchProtocolError(f"invalid {label} count {count}")
    byte_len = count * 4
    if offset + byte_len > len(buf):
        raise BatchProtocolError(
            f"truncated {label}: need {byte_len} bytes at {offset}, have {len(buf) - offset}"
        )
    if count == 0:
        return (), offset
    values = struct.unpack_from(f"<{count}I", buf, offset)
    return values, offset + byte_len


def decode_lexer_response(
    raw: bytes,
    *,
    expected_ids: Iterable[int] | None = None,
) -> dict[int, LexerBatchResult]:
    """Decode and validate an AGFR v1 lexer response."""
    buf = memoryview(raw)
    if len(buf) < 16:
        raise BatchProtocolError(f"truncated response header ({len(buf)} bytes)")
    magic, version, mode, count = struct.unpack_from("<4sIII", buf, 0)
    if magic != RESP_MAGIC:
        raise BatchProtocolError(f"bad response magic: {magic!r}")
    if version != VERSION:
        raise BatchProtocolError(f"unsupported response version: {version}")
    if mode != MODE_LEXER:
        raise BatchProtocolError(f"expected lexer mode {MODE_LEXER}, got {mode}")

    offset = 16
    results: dict[int, LexerBatchResult] = {}
    for _ in range(count):
        if offset + 24 > len(buf):
            raise BatchProtocolError(f"truncated lexer record header at offset {offset}")
        case_id, status, err_code, err_start, err_end, piece_count = struct.unpack_from("<6I", buf, offset)
        offset += 24
        if case_id in results:
            raise BatchProtocolError(f"duplicate case_id {case_id} in lexer response")
        if status not in (0, 1):
            raise BatchProtocolError(f"invalid lexer status {status} for case {case_id}")
        triples, offset = _read_u32s(buf, offset, piece_count * 3, label=f"lexer pieces[{case_id}]")
        results[case_id] = LexerBatchResult(
            case_id=case_id,
            status=status,
            error_code=err_code,
            err_start=err_start,
            err_end=err_end,
            triples=triples,
        )

    if offset != len(buf):
        raise BatchProtocolError(f"trailing {len(buf) - offset} bytes in lexer response")

    if expected_ids is not None:
        exp = set(expected_ids)
        got = set(results)
        unknown = sorted(got - exp)
        missing = sorted(exp - got)
        if unknown or missing:
            raise BatchProtocolError(
                f"lexer response id mismatch: unknown={unknown}, missing={missing}"
            )
    return results


def decode_layout_response(
    raw: bytes,
    *,
    expected_ids: Iterable[int] | None = None,
) -> dict[int, LayoutBatchResult]:
    """Decode and validate an AGFR v1 layout response."""
    buf = memoryview(raw)
    if len(buf) < 16:
        raise BatchProtocolError(f"truncated response header ({len(buf)} bytes)")
    magic, version, mode, count = struct.unpack_from("<4sIII", buf, 0)
    if magic != RESP_MAGIC:
        raise BatchProtocolError(f"bad response magic: {magic!r}")
    if version != VERSION:
        raise BatchProtocolError(f"unsupported response version: {version}")
    if mode != MODE_LAYOUT:
        raise BatchProtocolError(f"expected layout mode {MODE_LAYOUT}, got {mode}")

    offset = 16
    results: dict[int, LayoutBatchResult] = {}
    for _ in range(count):
        if offset + 20 > len(buf):
            raise BatchProtocolError(f"truncated layout record header at offset {offset}")
        case_id, failed, mark_count, split_count, end_count = struct.unpack_from("<5I", buf, offset)
        offset += 20
        if case_id in results:
            raise BatchProtocolError(f"duplicate case_id {case_id} in layout response")
        roles, offset = _read_u32s(buf, offset, mark_count * 2, label=f"layout marks[{case_id}]")
        splits, offset = _read_u32s(buf, offset, split_count, label=f"layout splits[{case_id}]")
        ends, offset = _read_u32s(buf, offset, end_count, label=f"layout ends[{case_id}]")
        results[case_id] = LayoutBatchResult(
            case_id=case_id,
            failed=failed,
            roles=roles,
            splits=splits,
            ends=ends,
        )

    if offset != len(buf):
        raise BatchProtocolError(f"trailing {len(buf) - offset} bytes in layout response")

    if expected_ids is not None:
        exp = set(expected_ids)
        got = set(results)
        unknown = sorted(got - exp)
        missing = sorted(exp - got)
        if unknown or missing:
            raise BatchProtocolError(
                f"layout response id mismatch: unknown={unknown}, missing={missing}"
            )
    return results
