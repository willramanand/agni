"""Test-Perf P07: Content-addressed local deterministic test verdict cache."""

from __future__ import annotations

from dataclasses import dataclass
import hashlib
import json
import os
from pathlib import Path
import time
from typing import Any, Mapping

SCHEMA_VERDICT = "agni-test-verdict/1"
DEFAULT_MAX_BYTES = 1024 * 1024 * 1024  # 1 GiB
DEFAULT_MAX_AGE_SECONDS = 14 * 24 * 3600  # 14 days

# Strict eligibility allowlist (Test-Perf P07.1). Everything outside defaults to fresh execution.
ELIGIBLE_FAMILIES = frozenset({
    "fmt-lexer-case",
    "fmt-layout-case",
    "fmt-render-case",
    "semantic-diagnostic-fixture",
})

# Permanently ineligible classes that must NEVER be satisfied from a stored pass.
INELIGIBLE_CLASSES = frozenset({
    "codegen",
    "native-runtime",
    "user-application-default",
    "time-dependent",
    "network",
    "fuzz",
    "concurrency",
    "sanitizer",
    "debugger",
    "cache-transition",
    "performance",
    "installation",
})


@dataclass(frozen=True)
class VerdictKeyInputs:
    # Group 1: logical identity, variant, test/harness/oracle digests, options
    case_id: str
    family: str
    variant: str
    test_impl_digest: str
    oracle_digest: str
    options: Mapping[str, str]
    # Group 2: effective compiler, runtime, stdlib, toolchain, target, profile, sanitizer
    toolchain_digest: str
    stdlib_digest: str
    target: str
    profile: str
    sanitizer: str
    # Group 3: source closure, fixtures, directory membership, absences, locale/env
    source_closure_digests: Mapping[str, str]
    fixture_digest: str
    absent_paths: tuple[str, ...]
    relevant_env: Mapping[str, str]
    # Group 4: execution mode, isolation, policy/schema, proof generation
    execution_mode: str
    isolation_mode: str
    policy_version: str = "1"
    namespace: str = "default"

    def compute_key(self) -> str:
        """Canonical length-delimited SHA-256 over all four key groups."""
        h = hashlib.sha256()

        def feed(tag: str, val: str) -> None:
            raw = f"{tag}={val}".encode("utf-8")
            h.update(f"{len(raw)}:".encode("ascii"))
            h.update(raw)

        def feed_map(tag: str, mapping: Mapping[str, str]) -> None:
            feed(tag, str(len(mapping)))
            for k in sorted(mapping):
                feed(f"{tag}.k", k)
                feed(f"{tag}.v", mapping[k])

        feed("schema", SCHEMA_VERDICT)
        feed("namespace", self.namespace)
        # Group 1
        feed("g1.case_id", self.case_id)
        feed("g1.family", self.family)
        feed("g1.variant", self.variant)
        feed("g1.test_impl", self.test_impl_digest)
        feed("g1.oracle", self.oracle_digest)
        feed_map("g1.options", self.options)
        # Group 2
        feed("g2.toolchain", self.toolchain_digest)
        feed("g2.stdlib", self.stdlib_digest)
        feed("g2.target", self.target)
        feed("g2.profile", self.profile)
        feed("g2.sanitizer", self.sanitizer)
        # Group 3
        feed_map("g3.sources", self.source_closure_digests)
        feed("g3.fixture", self.fixture_digest)
        feed("g3.absent", "\x00".join(sorted(self.absent_paths)))
        feed_map("g3.env", self.relevant_env)
        # Group 4
        feed("g4.exec_mode", self.execution_mode)
        feed("g4.isolation", self.isolation_mode)
        feed("g4.policy", self.policy_version)
        return h.hexdigest()


@dataclass(frozen=True)
class CacheLookupResult:
    status: str  # "hit" | "audit_reexec" | "miss" | "ineligible" | "disabled" | "corrupt"
    key: str
    verdict: dict[str, Any] | None = None
    reason: str = ""


def is_eligible(family: str, classification: str | None = None) -> bool:
    if classification and classification in INELIGIBLE_CLASSES:
        return False
    return family in ELIGIBLE_FAMILIES


def should_audit_hit(case_id: str, epoch: int, *, rate: float = 0.05) -> bool:
    """Deterministic rotating-epoch audit sampler (default 5%) so every case rotates."""
    if rate <= 0.0:
        return False
    if rate >= 1.0:
        return True
    raw = f"{epoch}:{case_id}".encode("utf-8")
    bucket = int(hashlib.sha256(raw).hexdigest()[:8], 16) / 0x100000000
    return bucket < rate


class LocalVerdictCache:
    """Local private content-addressed verdict store with atomic writes and bounded retention."""

    def __init__(
        self,
        root: Path,
        *,
        mode: str = "off",  # off | observe | verify | use
        namespace: str = "default",
        max_bytes: int = DEFAULT_MAX_BYTES,
        max_age_seconds: float = DEFAULT_MAX_AGE_SECONDS,
        audit_rate: float = 0.05,
        audit_epoch: int = 1,
    ) -> None:
        if mode not in ("off", "observe", "verify", "use"):
            raise ValueError(f"unsupported verdict cache mode: {mode}")
        self.root = Path(root).resolve()
        self.mode = mode
        self.namespace = namespace
        self.max_bytes = max_bytes
        self.max_age_seconds = max_age_seconds
        self.audit_rate = audit_rate
        self.audit_epoch = audit_epoch
        self.ns_dir = self.root / namespace
        self.ns_dir.mkdir(parents=True, exist_ok=True)
        self.stats = {
            "lookups": 0,
            "hits": 0,
            "misses": 0,
            "audits": 0,
            "ineligible": 0,
            "corrupt": 0,
            "publishes": 0,
            "evictions": 0,
        }

    def _entry_path(self, key: str) -> Path:
        return self.ns_dir / key[:2] / f"{key}.json"

    def lookup(
        self,
        inputs: VerdictKeyInputs,
        *,
        classification: str | None = None,
        now: float | None = None,
    ) -> CacheLookupResult:
        self.stats["lookups"] += 1
        key = inputs.compute_key()
        if self.mode == "off":
            return CacheLookupResult(status="disabled", key=key, reason="mode_off")
        if not is_eligible(inputs.family, classification):
            self.stats["ineligible"] += 1
            return CacheLookupResult(status="ineligible", key=key, reason=f"family={inputs.family}")

        path = self._entry_path(key)
        if not path.is_file():
            self.stats["misses"] += 1
            return CacheLookupResult(status="miss", key=key, reason="not_found")

        try:
            data = json.loads(path.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError):
            self.stats["corrupt"] += 1
            return CacheLookupResult(status="corrupt", key=key, reason="unreadable_json")

        if (
            not isinstance(data, dict)
            or data.get("schema") != SCHEMA_VERDICT
            or data.get("key") != key
            or data.get("case_id") != inputs.case_id
            or data.get("namespace") != self.namespace
            or data.get("outcome") != "fresh_pass"
            or "recorded_at" not in data
        ):
            self.stats["corrupt"] += 1
            return CacheLookupResult(status="corrupt", key=key, reason="schema_or_key_mismatch")

        ts = now if now is not None else time.time()
        if (ts - float(data["recorded_at"])) > self.max_age_seconds:
            self.stats["misses"] += 1
            return CacheLookupResult(status="miss", key=key, reason="expired")

        if self.mode in ("observe", "verify"):
            self.stats["audits"] += 1
            return CacheLookupResult(status="audit_reexec", key=key, verdict=data, reason=f"mode_{self.mode}")

        if should_audit_hit(inputs.case_id, self.audit_epoch, rate=self.audit_rate):
            self.stats["audits"] += 1
            return CacheLookupResult(status="audit_reexec", key=key, verdict=data, reason="rotating_audit_sample")

        self.stats["hits"] += 1
        return CacheLookupResult(status="hit", key=key, verdict=data, reason="certified_hit")

    def publish(
        self,
        inputs: VerdictKeyInputs,
        *,
        outcome: str,
        elapsed_ms: float,
        output_digest: str,
        classification: str | None = None,
        now: float | None = None,
    ) -> bool:
        """Atomically publish ONLY certified fresh_pass verdicts for eligible families (V19)."""
        if self.mode == "off":
            return False
        if outcome != "fresh_pass":
            return False
        if not is_eligible(inputs.family, classification):
            return False

        key = inputs.compute_key()
        target = self._entry_path(key)
        target.parent.mkdir(parents=True, exist_ok=True)
        record = {
            "schema": SCHEMA_VERDICT,
            "namespace": self.namespace,
            "key": key,
            "case_id": inputs.case_id,
            "family": inputs.family,
            "variant": inputs.variant,
            "outcome": outcome,
            "elapsed_ms": round(float(elapsed_ms), 3),
            "output_digest": output_digest,
            "recorded_at": float(now if now is not None else time.time()),
        }
        tmp = target.parent / f".tmp-{key}-{os.getpid()}-{time.monotonic_ns()}"
        try:
            tmp.write_text(json.dumps(record, indent=2, sort_keys=True) + "\n", encoding="utf-8")
            os.replace(tmp, target)
            self.stats["publishes"] += 1
            return True
        except OSError:
            try:
                tmp.unlink(missing_ok=True)
            except OSError:
                pass
            return False

    def evict(self, *, now: float | None = None) -> int:
        """Evict expired entries first, then oldest entries until total size <= max_bytes."""
        ts = now if now is not None else time.time()
        entries: list[tuple[float, int, Path]] = []
        removed = 0
        for p in self.ns_dir.rglob("*.json"):
            try:
                st = p.stat()
                data = json.loads(p.read_text(encoding="utf-8"))
                rec_at = float(data.get("recorded_at", 0.0))
                if (ts - rec_at) > self.max_age_seconds:
                    p.unlink(missing_ok=True)
                    removed += 1
                else:
                    entries.append((rec_at, st.st_size, p))
            except (OSError, json.JSONDecodeError, ValueError):
                try:
                    p.unlink(missing_ok=True)
                    removed += 1
                except OSError:
                    pass

        total_bytes = sum(sz for _, sz, _ in entries)
        if total_bytes > self.max_bytes:
            entries.sort(key=lambda item: item[0])  # oldest first
            for _, sz, p in entries:
                if total_bytes <= self.max_bytes:
                    break
                try:
                    p.unlink(missing_ok=True)
                    total_bytes -= sz
                    removed += 1
                except OSError:
                    pass
        self.stats["evictions"] += removed
        return removed
