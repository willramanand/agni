"""Test-Perf P04: Coordinator-owned persistent isolated worker pool.

Speaks the binary length-prefixed protocol implemented by `agni-test-worker`:
  Frame: <u32 LE byte_length><payload> (max 16 MiB ordinary frame)
  Worker -> Coordinator: JSON objects (`Ready`, `Began`, `Completed`, `ResetAck`, `Retired`, `Error`)
  Coordinator -> Worker: `key=value\\n...\\n<raw source bytes>`

Lifecycle state machine per worker:
  starting -> ready -> busy -> resetting -> ready -> retired
"""

from __future__ import annotations

from dataclasses import dataclass, field
import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess
import time
from typing import Any

MAX_FRAME_BYTES = 16 * 1024 * 1024
DEFAULT_MAX_CASES = 500
DEFAULT_MAX_AGE_SECONDS = 15 * 60


class WorkerProtocolError(RuntimeError):
    """Raised on framing violations, stale generations, duplicate terminals, or worker crash."""


@dataclass(frozen=True)
class WorkerRequest:
    request_id: str
    case_id: str
    source: bytes
    path: str = "fixture.agni"
    target: str = ""
    stage: str = "borrow"
    language: str = ""
    deny_warnings: bool = False
    strict_build: bool = False
    crash_after_began: bool = False


@dataclass(frozen=True)
class WorkerResult:
    request_id: str
    case_id: str
    outcome: str
    succeeded: bool
    cancelled: bool
    stage: str
    target: str
    borrow_work: int
    elapsed_us: int
    epoch: int
    audit_clean: bool
    diagnostics: tuple[dict[str, Any], ...]
    worker_generation: int


def encode_frame(payload: bytes, *, max_bytes: int = MAX_FRAME_BYTES) -> bytes:
    if len(payload) > max_bytes:
        raise WorkerProtocolError(f"outbound frame {len(payload)} exceeds limit {max_bytes}")
    return struct.pack("<I", len(payload)) + payload


def encode_run_payload(req: WorkerRequest, generation: int) -> bytes:
    lines = [
        "type=Run",
        f"generation={generation}",
        f"request_id={req.request_id}",
        f"case_id={req.case_id}",
        f"path={req.path}",
        f"target={req.target}",
        f"stage={req.stage}",
        f"source_len={len(req.source)}",
    ]
    if req.language:
        lines.append(f"language={req.language}")
    if req.deny_warnings:
        lines.append("deny_warnings=1")
    if req.strict_build:
        lines.append("strict_build=1")
    if req.crash_after_began:
        lines.append("crash_after_began=1")
    header = ("\n".join(lines) + "\n\n").encode("utf-8")
    return header + req.source


def encode_control_payload(msg_type: str, generation: int) -> bytes:
    return f"type={msg_type}\ngeneration={generation}\n\n".encode("utf-8")


def _read_exact(stream, count: int) -> bytes:
    buf = bytearray()
    while len(buf) < count:
        chunk = stream.read(count - len(buf))
        if not chunk:
            raise WorkerProtocolError(f"unexpected EOF reading frame ({len(buf)}/{count} bytes)")
        buf.extend(chunk)
    return bytes(buf)


def read_json_frame(stream, *, max_bytes: int = MAX_FRAME_BYTES) -> dict[str, Any]:
    hdr = _read_exact(stream, 4)
    (length,) = struct.unpack("<I", hdr)
    if length > max_bytes:
        raise WorkerProtocolError(f"inbound frame length {length} exceeds limit {max_bytes}")
    raw = _read_exact(stream, length)
    try:
        obj = json.loads(raw.decode("utf-8"))
    except (UnicodeDecodeError, json.JSONDecodeError) as exc:
        raise WorkerProtocolError(f"malformed JSON frame: {exc}") from exc
    if not isinstance(obj, dict):
        raise WorkerProtocolError("expected JSON object frame")
    return obj


@dataclass
class WorkerHandle:
    binary: Path
    generation: int
    context_key: str
    max_cases: int = DEFAULT_MAX_CASES
    max_age_sec: float = DEFAULT_MAX_AGE_SECONDS
    state: str = "starting"
    cases_run: int = 0
    started_at: float = field(default_factory=time.monotonic)
    capabilities: tuple[str, ...] = ()
    proc: subprocess.Popen | None = None
    completed_request_ids: set[str] = field(default_factory=set)

    def start(self, *, cwd: Path | None = None) -> None:
        env = {
            k: v
            for k, v in os.environ.items()
            if k in ("PATH", "PATHEXT", "SYSTEMROOT", "TEMP", "TMP", "HOME", "USERPROFILE", "AGNI_STD_CACHE")
        }
        env["AGNI_STD_CACHE"] = "off"
        self.proc = subprocess.Popen(
            [str(self.binary), str(self.generation)],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            cwd=str(cwd) if cwd else None,
            env=env,
        )
        try:
            ready = read_json_frame(self.proc.stdout)
        except Exception:
            self.force_retire()
            raise
        if ready.get("type") != "Ready" or ready.get("schema") != "agni-test-worker/1":
            self.force_retire()
            raise WorkerProtocolError(f"invalid Ready handshake: {ready}")
        if int(ready.get("generation", -1)) != self.generation:
            self.force_retire()
            raise WorkerProtocolError(
                f"handshake generation mismatch: expected {self.generation}, got {ready.get('generation')}"
            )
        self.capabilities = tuple(ready.get("capabilities", ()))
        self.state = "ready"

    def needs_recycle(self) -> bool:
        if self.state != "ready":
            return True
        if self.cases_run >= self.max_cases:
            return True
        if (time.monotonic() - self.started_at) >= self.max_age_sec:
            return True
        if self.proc is None or self.proc.poll() is not None:
            return True
        return False

    def execute(self, req: WorkerRequest) -> WorkerResult:
        if self.state != "ready" or self.proc is None or self.proc.stdin is None or self.proc.stdout is None:
            raise WorkerProtocolError(f"worker gen={self.generation} not ready (state={self.state})")
        if req.request_id in self.completed_request_ids:
            raise WorkerProtocolError(f"duplicate request_id dispatched: {req.request_id}")

        self.state = "busy"
        try:
            frame = encode_frame(encode_run_payload(req, self.generation))
            self.proc.stdin.write(frame)
            self.proc.stdin.flush()

            began = read_json_frame(self.proc.stdout)
            if began.get("type") != "Began":
                raise WorkerProtocolError(f"expected Began, got {began}")
            if int(began.get("generation", -1)) != self.generation:
                raise WorkerProtocolError("stale generation on Began frame")
            if began.get("request_id") != req.request_id or began.get("case_id") != req.case_id:
                raise WorkerProtocolError(f"Began identity mismatch: {began}")

            completed = read_json_frame(self.proc.stdout)
            if completed.get("type") != "Completed":
                raise WorkerProtocolError(f"expected Completed, got {completed}")
            if int(completed.get("generation", -1)) != self.generation:
                raise WorkerProtocolError("stale generation on Completed frame")
            if completed.get("request_id") != req.request_id or completed.get("case_id") != req.case_id:
                raise WorkerProtocolError(f"Completed identity mismatch: {completed}")

            self.completed_request_ids.add(req.request_id)
            self.cases_run += 1

            # Explicit Reset transition after every case (busy -> resetting -> ready).
            self.state = "resetting"
            self.proc.stdin.write(encode_frame(encode_control_payload("Reset", self.generation)))
            self.proc.stdin.flush()
            ack = read_json_frame(self.proc.stdout)
            if (
                ack.get("type") != "ResetAck"
                or int(ack.get("generation", -1)) != self.generation
                or not bool(ack.get("clean"))
            ):
                raise WorkerProtocolError(f"worker reset failed: {ack}")

            self.state = "ready"
            return WorkerResult(
                request_id=req.request_id,
                case_id=req.case_id,
                outcome=str(completed["outcome"]),
                succeeded=bool(completed["succeeded"]),
                cancelled=bool(completed["cancelled"]),
                stage=str(completed["stage"]),
                target=str(completed["target"]),
                borrow_work=int(completed["borrow_work"]),
                elapsed_us=int(completed["elapsed_us"]),
                epoch=int(completed["epoch"]),
                audit_clean=bool(completed["audit_clean"]),
                diagnostics=tuple(completed.get("diagnostics", ())),
                worker_generation=self.generation,
            )
        except Exception:
            self.force_retire()
            raise

    def retire_gracefully(self) -> None:
        if self.state == "retired":
            return
        if self.proc is not None and self.proc.poll() is None and self.proc.stdin is not None:
            try:
                self.proc.stdin.write(encode_frame(encode_control_payload("Retire", self.generation)))
                self.proc.stdin.flush()
                if self.proc.stdout is not None:
                    _ = read_json_frame(self.proc.stdout)
                self.proc.wait(timeout=5)
            except Exception:
                self.force_retire()
                return
        self.force_retire()

    def force_retire(self) -> None:
        self.state = "retired"
        if self.proc is not None:
            try:
                if self.proc.poll() is None:
                    self.proc.terminate()
                    try:
                        self.proc.wait(timeout=2)
                    except subprocess.TimeoutExpired:
                        self.proc.kill()
                        self.proc.wait(timeout=2)
            finally:
                for stream in (self.proc.stdin, self.proc.stdout, self.proc.stderr):
                    if stream is not None:
                        try:
                            stream.close()
                        except OSError:
                            pass
                self.proc = None


class WorkerPool:
    """Coordinator-owned pool keyed by (binary_digest, context_key) with recycling & crash recovery."""

    def __init__(
        self,
        binary: Path,
        *,
        max_cases_per_worker: int = DEFAULT_MAX_CASES,
        max_age_sec: float = DEFAULT_MAX_AGE_SECONDS,
    ) -> None:
        self.binary = Path(binary).resolve()
        self.binary_digest = hashlib.sha256(self.binary.read_bytes()).hexdigest()[:16]
        self.max_cases_per_worker = max_cases_per_worker
        self.max_age_sec = max_age_sec
        self._next_generation = 1
        self._workers: dict[str, WorkerHandle] = {}
        self.total_spawns = 0
        self.total_recycles = 0
        self.total_crashes = 0

    def _acquire(self, context_key: str) -> WorkerHandle:
        key = f"{self.binary_digest}:{context_key}"
        worker = self._workers.get(key)
        if worker is not None and worker.needs_recycle():
            worker.retire_gracefully()
            self.total_recycles += 1
            worker = None
            self._workers.pop(key, None)
        if worker is None:
            gen = self._next_generation
            self._next_generation += 1
            worker = WorkerHandle(
                binary=self.binary,
                generation=gen,
                context_key=key,
                max_cases=self.max_cases_per_worker,
                max_age_sec=self.max_age_sec,
            )
            worker.start()
            self.total_spawns += 1
            self._workers[key] = worker
        return worker

    def run_case(self, req: WorkerRequest, *, context_key: str = "default") -> WorkerResult:
        worker = self._acquire(context_key)
        try:
            return worker.execute(req)
        except WorkerProtocolError:
            self.total_crashes += 1
            self._workers.pop(f"{self.binary_digest}:{context_key}", None)
            raise

    def close(self) -> None:
        for worker in list(self._workers.values()):
            worker.retire_gracefully()
        self._workers.clear()

    def __enter__(self) -> WorkerPool:
        return self

    def __exit__(self, exc_type, exc, tb) -> None:
        self.close()
