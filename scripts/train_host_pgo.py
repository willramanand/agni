#!/usr/bin/env python3
"""Host PGO training corpus runner, profdata merger, and provenance validator (P01.3-P01.5).

Frozen weighted training mix (exact percentages on multiples of 20 invocations):
  25% checks
  25% builds
  20% incremental_edits
  15% generic_async_mixed (scripts/gen_mixed_project.py + small vortex/generic cases)
  10% invalid
   5% interactive_daemon (private daemon explicitly stopped so .profraw flushes)

Subcommands (mutually exclusive):
  --dry-run   Emit deterministic training plan & corpus digest JSON without executing agni.
  --train     Run instrumented agni with isolated LLVM_PROFILE_FILE, merge .profraw into
              <out>/agni-host.profdata, inspect top functions, and emit
              <out>/pgo-provenance.json (schema agni-host-pgo-provenance/1).
  --validate  Validate a merged .profdata and pgo-provenance.json against integrity,
              schema, digest, optional commit/clang staleness, and optional llvm-profdata check.
"""
from __future__ import annotations

import argparse
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import shutil
import subprocess
import sys
import tempfile
import time
import uuid

ROOT = Path(__file__).resolve().parent.parent
PROVENANCE_SCHEMA = "agni-host-pgo-provenance/1"
PROFILE_FILENAME = "agni-host.profdata"
PROVENANCE_FILENAME = "pgo-provenance.json"
INDEXED_PROFDATA_MAGIC = b"\xfflprofi\x81"
DEFAULT_TOTAL_INVOCATIONS = 20

FROZEN_WEIGHTS: tuple[tuple[str, int], ...] = (
    ("checks", 25),
    ("builds", 25),
    ("incremental_edits", 20),
    ("generic_async_mixed", 15),
    ("invalid", 10),
    ("interactive_daemon", 5),
)

REQUIRED_PROVENANCE_KEYS: tuple[str, ...] = (
    "schema",
    "created_at_utc",
    "source_commit",
    "clang_version",
    "llvm_profdata_version",
    "host",
    "cmake_options",
    "training_corpus_digest",
    "invocation_mix",
    "raw_profile_count",
    "profile",
    "coverage_summary",
)

_INVALID_SNIPPETS: tuple[tuple[str, str], ...] = (
    (
        "invalid_syntax.agni",
        "module main;\nfn main(: i32 {\n    let x = 1 +\n    return x;\n}\n",
    ),
    (
        "invalid_type.agni",
        'module main;\nfn main(): i32 {\n    let x: i32 = "not_an_int";\n    return x;\n}\n',
    ),
    (
        "invalid_borrow.agni",
        "module main;\nfn take(v: &mut i64) { *v = 2; }\n"
        "fn main(): i32 {\n    var a: i64 = 1;\n    let r1 = &mut a;\n    let r2 = &mut a;\n"
        "    take(r1);\n    take(r2);\n    return a as i32;\n}\n",
    ),
)

_VERSION_RE = re.compile(r"(?:clang|LLVM)\s+version\s+([0-9]+\.[0-9]+\.[0-9]+)", re.IGNORECASE)
_TOP_FUNC_RE = re.compile(r"^\s+(.+?),\s*max count\s*=\s*(\d+)\s*$")


def allocate_mix(total_invocations: int) -> dict[str, int]:
    """Allocate exact frozen 25/25/20/15/10/5 invocation counts."""
    if total_invocations <= 0 or total_invocations % 20 != 0:
        raise ValueError(
            f"total_invocations must be a positive multiple of 20 for exact "
            f"25/25/20/15/10/5 split, got {total_invocations}"
        )
    counts = {name: (total_invocations * pct) // 100 for name, pct in FROZEN_WEIGHTS}
    assert sum(counts.values()) == total_invocations
    return counts


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        while chunk := fh.read(1024 * 1024):
            h.update(chunk)
    return h.hexdigest()


def sha256_json(obj: object) -> str:
    payload = json.dumps(obj, sort_keys=True, separators=(",", ":")).encode("utf-8")
    return hashlib.sha256(payload).hexdigest()


def _generator_digests() -> dict[str, str]:
    digests: dict[str, str] = {}
    for rel in (
        "scripts/gen_project.py",
        "scripts/gen_mixed_project.py",
        "scripts/gen_vortex.py",
    ):
        p = ROOT / rel
        if p.is_file():
            digests[rel] = sha256_file(p)
    return digests


def build_training_plan(
    total_invocations: int = DEFAULT_TOTAL_INVOCATIONS,
    seed: int = 1,
    classic_size: str = "10k",
    vortex_modules: int = 6,
    vortex_packages: int = 2,
    vortex_lines: int = 1200,
) -> dict:
    """Build deterministic weighted P01 training plan and corpus digest."""
    counts = allocate_mix(total_invocations)
    invocations: list[dict] = []

    check_specs = [
        {"fixture": "classic", "flags": []},
        {"fixture": "mixed", "flags": ["--format", "json"]},
        {"fixture": "classic_generic", "flags": ["--lint"]},
        {"fixture": "classic", "flags": ["--release"]},
        {"fixture": "mixed", "flags": ["--lint"]},
    ]
    for i in range(counts["checks"]):
        spec = check_specs[i % len(check_specs)]
        invocations.append(
            {
                "category": "checks",
                "index": i,
                "action": "check",
                "fixture": spec["fixture"],
                "flags": list(spec["flags"]),
                "expect_zero": True,
                "daemon": False,
            }
        )

    build_specs = [
        {"fixture": "classic", "flags": []},
        {"fixture": "mixed", "flags": []},
        {"fixture": "classic_generic", "flags": []},
        {"fixture": "classic", "flags": ["--release"]},
        {"fixture": "mixed", "flags": ["--release"]},
    ]
    for i in range(counts["builds"]):
        spec = build_specs[i % len(build_specs)]
        invocations.append(
            {
                "category": "builds",
                "index": i,
                "action": "build",
                "fixture": spec["fixture"],
                "flags": list(spec["flags"]),
                "expect_zero": True,
                "daemon": False,
            }
        )

    edit_specs = [
        {"fixture": "edit_classic", "edit": "body", "action": "check"},
        {"fixture": "edit_classic", "edit": "public", "action": "build"},
        {"fixture": "edit_mixed", "edit": "private-body", "action": "check"},
        {"fixture": "edit_mixed", "edit": "public", "action": "build"},
        {"fixture": "edit_classic", "edit": "layout", "action": "check"},
        {"fixture": "edit_classic", "edit": "leaf", "action": "build"},
        {"fixture": "edit_mixed", "edit": "warning", "action": "check"},
    ]
    for i in range(counts["incremental_edits"]):
        spec = edit_specs[i % len(edit_specs)]
        invocations.append(
            {
                "category": "incremental_edits",
                "index": i,
                "action": spec["action"],
                "fixture": spec["fixture"],
                "edit": spec["edit"],
                "salt": seed * 100 + i + 1,
                "flags": [],
                "expect_zero": True,
                "daemon": False,
            }
        )

    mixed_specs = [
        {"fixture": "mixed_new_instance", "action": "build", "flags": []},
        {"fixture": "vortex_small", "action": "check", "flags": []},
        {"fixture": "vortex_small", "action": "build", "flags": []},
        {"fixture": "classic_generic", "action": "check", "flags": []},
    ]
    for i in range(counts["generic_async_mixed"]):
        spec = mixed_specs[i % len(mixed_specs)]
        invocations.append(
            {
                "category": "generic_async_mixed",
                "index": i,
                "action": spec["action"],
                "fixture": spec["fixture"],
                "flags": list(spec["flags"]),
                "expect_zero": True,
                "daemon": False,
            }
        )

    invalid_specs = [
        {"fixture": "invalid_mixed", "kind": "project"},
        {"fixture": "invalid_syntax.agni", "kind": "file"},
        {"fixture": "invalid_type.agni", "kind": "file"},
        {"fixture": "invalid_borrow.agni", "kind": "file"},
    ]
    for i in range(counts["invalid"]):
        spec = invalid_specs[i % len(invalid_specs)]
        invocations.append(
            {
                "category": "invalid",
                "index": i,
                "action": "check",
                "fixture": spec["fixture"],
                "kind": spec["kind"],
                "flags": ["--format", "json"] if spec["kind"] == "project" else [],
                "expect_zero": False,
                "daemon": False,
            }
        )

    for i in range(counts["interactive_daemon"]):
        invocations.append(
            {
                "category": "interactive_daemon",
                "index": i,
                "action": "daemon_query",
                "fixture": "mixed" if i % 2 == 0 else "classic",
                "flags": [],
                "expect_zero": True,
                "daemon": True,
            }
        )

    plan_core = {
        "schema": "agni-host-pgo-plan/1",
        "seed": seed,
        "classic_size": classic_size,
        "vortex_small": {
            "modules": vortex_modules,
            "packages": vortex_packages,
            "lines": vortex_lines,
        },
        "weights_pct": {name: pct for name, pct in FROZEN_WEIGHTS},
        "total_invocations": total_invocations,
        "counts": counts,
        "invocations": invocations,
        "generators": _generator_digests(),
    }
    plan_core["training_corpus_digest"] = sha256_json(plan_core)
    return plan_core


def _first_line(text: str) -> str:
    for line in text.splitlines():
        s = line.strip()
        if s:
            return s
    return ""


def parse_tool_version(output: str) -> str | None:
    m = _VERSION_RE.search(output)
    return m.group(1) if m else None


def find_clang(explicit: Path | str | None = None) -> Path | None:
    if explicit:
        p = Path(explicit)
        return p if p.is_file() else None
    found = shutil.which("clang")
    if found:
        return Path(found)
    if os.name == "nt":
        win_default = Path(r"C:\Program Files\LLVM\bin\clang.exe")
        if win_default.is_file():
            return win_default
    return None


def find_llvm_profdata(
    explicit: Path | str | None = None,
    clang: Path | str | None = None,
) -> Path | None:
    if explicit:
        p = Path(explicit)
        return p if p.is_file() else None
    exe = "llvm-profdata.exe" if os.name == "nt" else "llvm-profdata"
    if clang:
        sibling = Path(clang).resolve().parent / exe
        if sibling.is_file():
            return sibling
    if os.name == "nt":
        win_default = Path(r"C:\Program Files\LLVM\bin") / exe
        if win_default.is_file():
            return win_default
    found = shutil.which("llvm-profdata")
    return Path(found) if found else None


def query_tool_version(tool: Path) -> tuple[str | None, str]:
    proc = subprocess.run(
        [str(tool), "--version"],
        capture_output=True,
        text=True,
        timeout=15,
        check=False,
    )
    combined = (proc.stdout or "") + "\n" + (proc.stderr or "")
    parsed = parse_tool_version(combined)
    version_line = ""
    for line in combined.splitlines():
        if _VERSION_RE.search(line):
            version_line = line.strip()
            break
    if not version_line:
        version_line = _first_line(combined)
    return parsed, version_line


def git_head(repo: Path = ROOT) -> str:
    try:
        proc = subprocess.run(
            ["git", "-C", str(repo), "rev-parse", "HEAD"],
            capture_output=True,
            text=True,
            timeout=10,
            check=False,
        )
        if proc.returncode == 0 and proc.stdout.strip():
            return proc.stdout.strip()
    except OSError:
        pass
    return "unknown"


def read_cmake_options(build_dir: Path | None, overrides: list[str] | None = None) -> dict[str, str]:
    opts: dict[str, str] = {}
    if build_dir:
        cache = build_dir / "CMakeCache.txt"
        if cache.is_file():
            keep_prefixes = (
                "AGNI_HOST_PGO_",
                "AGNI_HOST_LTO",
                "CMAKE_BUILD_TYPE",
                "CMAKE_CXX_COMPILER",
                "CMAKE_C_COMPILER",
                "CMAKE_INTERPROCEDURAL_OPTIMIZATION",
            )
            for line in cache.read_text(encoding="utf-8", errors="replace").splitlines():
                if not line or line.startswith(("#", "//")):
                    continue
                if "=" not in line or ":" not in line.split("=", 1)[0]:
                    continue
                left, value = line.split("=", 1)
                key = left.split(":", 1)[0].strip()
                if key.startswith(keep_prefixes):
                    opts[key] = value.strip()
    for item in overrides or []:
        if "=" not in item:
            raise ValueError(f"invalid --cmake-option {item!r}; expected KEY=VALUE")
        k, v = item.split("=", 1)
        opts[k.strip()] = v.strip()
    return dict(sorted(opts.items()))


def parse_profdata_show(text: str) -> dict:
    """Parse `llvm-profdata show --counts --topn=20` output into structured summary."""
    summary: dict = {
        "instrumentation_level": None,
        "total_functions": 0,
        "max_function_count": 0,
        "max_internal_block_count": 0,
        "total_blocks": 0,
        "total_count": 0,
        "top_functions": [],
    }
    in_top = False
    for line in text.splitlines():
        stripped = line.strip()
        if not stripped:
            continue
        if stripped.startswith("Instrumentation level:"):
            summary["instrumentation_level"] = stripped.split(":", 1)[1].strip()
        elif stripped.startswith("Total functions:"):
            summary["total_functions"] = int(stripped.split(":", 1)[1].strip())
        elif stripped.startswith("Maximum function count:"):
            summary["max_function_count"] = int(stripped.split(":", 1)[1].strip())
        elif stripped.startswith("Maximum internal block count:"):
            summary["max_internal_block_count"] = int(stripped.split(":", 1)[1].strip())
        elif stripped.startswith("Total number of blocks:"):
            summary["total_blocks"] = int(stripped.split(":", 1)[1].strip())
        elif stripped.startswith("Total count:"):
            summary["total_count"] = int(stripped.split(":", 1)[1].strip())
        elif stripped.startswith("Top ") and "functions" in stripped:
            in_top = True
        elif in_top:
            m = _TOP_FUNC_RE.match(line)
            if m:
                summary["top_functions"].append(
                    {"name": m.group(1).strip(), "max_count": int(m.group(2))}
                )
    return summary


def build_provenance(
    *,
    source_commit: str,
    clang_version: str | None,
    clang_version_full: str,
    llvm_profdata_version: str | None,
    llvm_profdata_version_full: str,
    cmake_options: dict[str, str],
    training_corpus_digest: str,
    invocation_mix: dict,
    raw_profile_count: int,
    raw_profile_bytes: int,
    profile_path: Path,
    coverage_summary: dict,
    host_info: dict | None = None,
) -> dict:
    size_bytes = profile_path.stat().st_size
    digest = sha256_file(profile_path)
    if host_info is None:
        host_info = {
            "os": platform.system().lower(),
            "release": platform.release(),
            "arch": platform.machine(),
            "platform": platform.platform(),
        }
    return {
        "schema": PROVENANCE_SCHEMA,
        "created_at_utc": datetime.now(timezone.utc).isoformat(),
        "source_commit": source_commit,
        "clang_version": clang_version or "unknown",
        "clang_version_full": clang_version_full,
        "llvm_profdata_version": llvm_profdata_version or "unknown",
        "llvm_profdata_version_full": llvm_profdata_version_full,
        "host": host_info,
        "cmake_options": dict(sorted(cmake_options.items())),
        "training_corpus_digest": training_corpus_digest,
        "invocation_mix": invocation_mix,
        "raw_profile_count": raw_profile_count,
        "raw_profile_bytes": raw_profile_bytes,
        "profile": {
            "filename": profile_path.name,
            "sha256": digest,
            "size_bytes": size_bytes,
        },
        "coverage_summary": coverage_summary,
    }


def _versions_match(a: str, b: str) -> bool:
    pa = parse_tool_version(a) or a.strip()
    pb = parse_tool_version(b) or b.strip()
    return pa == pb


def validate_provenance(
    provenance_path: Path,
    profile_path: Path,
    expected_commit: str | None = None,
    expected_clang: str | None = None,
    llvm_profdata: Path | None = None,
) -> tuple[bool, list[str]]:
    """Validate provenance metadata and merged .profdata file; returns (ok, errors)."""
    errors: list[str] = []

    if not provenance_path.is_file():
        return False, [f"missing provenance file: {provenance_path}"]
    try:
        prov = json.loads(provenance_path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError, UnicodeDecodeError) as exc:
        return False, [f"corrupted provenance JSON: {exc}"]

    if not isinstance(prov, dict):
        return False, ["provenance JSON root must be an object"]

    if prov.get("schema") != PROVENANCE_SCHEMA:
        errors.append(
            f"invalid provenance schema: expected {PROVENANCE_SCHEMA!r}, got {prov.get('schema')!r}"
        )

    for key in REQUIRED_PROVENANCE_KEYS:
        if key not in prov or prov[key] is None:
            errors.append(f"missing required provenance field: {key}")

    raw_count = prov.get("raw_profile_count")
    if not isinstance(raw_count, int) or raw_count <= 0:
        errors.append(f"invalid raw_profile_count: {raw_count!r}")

    cov = prov.get("coverage_summary")
    if isinstance(cov, dict):
        tf = cov.get("total_functions", 0)
        if not isinstance(tf, int) or tf <= 0:
            errors.append(f"coverage_summary.total_functions must be > 0, got {tf!r}")
    elif "coverage_summary" in prov:
        errors.append("coverage_summary must be an object")

    # Staleness checks
    if expected_commit:
        actual_commit = str(prov.get("source_commit") or "")
        if not actual_commit or actual_commit == "unknown" or actual_commit != expected_commit:
            errors.append(
                f"stale source_commit: expected {expected_commit!r}, got {actual_commit!r}"
            )
    if expected_clang:
        actual_clang = str(prov.get("clang_version") or "")
        if not actual_clang or actual_clang == "unknown" or not _versions_match(actual_clang, expected_clang):
            errors.append(
                f"stale clang_version: expected {expected_clang!r}, got {actual_clang!r}"
            )

    # Profile file checks
    if not profile_path.is_file():
        errors.append(f"missing profile file: {profile_path}")
        return False, errors

    actual_size = profile_path.stat().st_size
    if actual_size == 0:
        errors.append(f"empty profile file: {profile_path}")
        return False, errors

    prof_meta = prov.get("profile")
    if not isinstance(prof_meta, dict):
        errors.append("profile metadata must be an object")
        return False, errors

    expected_size = prof_meta.get("size_bytes")
    if not isinstance(expected_size, int) or expected_size <= 0:
        errors.append(f"invalid profile.size_bytes: {expected_size!r}")
    elif actual_size != expected_size:
        errors.append(
            f"profile size mismatch (truncated or modified): expected {expected_size}, got {actual_size}"
        )

    expected_sha = prof_meta.get("sha256")
    if not isinstance(expected_sha, str) or len(expected_sha) != 64:
        errors.append(f"invalid profile.sha256: {expected_sha!r}")
    else:
        actual_sha = sha256_file(profile_path)
        if actual_sha.lower() != expected_sha.lower():
            errors.append(
                f"profile digest mismatch: expected {expected_sha}, got {actual_sha}"
            )

    # Verify LLVM indexed profdata header magic
    if actual_size < len(INDEXED_PROFDATA_MAGIC):
        errors.append(f"truncated profile header: {actual_size} bytes")
    else:
        with profile_path.open("rb") as fh:
            magic = fh.read(len(INDEXED_PROFDATA_MAGIC))
        if magic != INDEXED_PROFDATA_MAGIC:
            errors.append(
                f"corrupted profile magic header: expected {INDEXED_PROFDATA_MAGIC.hex()}, got {magic.hex()}"
            )

    if llvm_profdata is not None and not errors:
        proc = subprocess.run(
            [str(llvm_profdata), "show", "--counts", "--topn=1", str(profile_path)],
            capture_output=True,
            text=True,
            timeout=30,
            check=False,
        )
        if proc.returncode != 0:
            detail = (proc.stderr or proc.stdout).strip()[:300]
            errors.append(f"llvm-profdata show failed: {detail}")

    return len(errors) == 0, errors


def _run_gen(script: str, args: list[str], timeout: int) -> dict:
    cmd = [sys.executable, "-I", str(ROOT / "scripts" / script)] + args
    proc = subprocess.run(
        cmd,
        capture_output=True,
        text=True,
        timeout=timeout,
        check=False,
    )
    if proc.returncode != 0:
        raise RuntimeError(f"{script} failed ({proc.returncode}): {(proc.stderr or proc.stdout).strip()}")
    return json.loads(proc.stdout)


def _prepare_fixtures(work_dir: Path, plan: dict, timeout: int) -> dict[str, Path]:
    fx_root = work_dir / "fixtures"
    fx_root.mkdir(parents=True, exist_ok=True)
    classic_size = plan["classic_size"]
    seed = str(plan["seed"])
    vx = plan["vortex_small"]

    paths: dict[str, Path] = {}
    classic_dir = fx_root / "classic"
    _run_gen("gen_project.py", ["--size", classic_size, "--seed", seed, "--out", str(classic_dir)], timeout)
    paths["classic"] = classic_dir / "agni" / "app" / "agni.toml"

    classic_gen_dir = fx_root / "classic_generic"
    _run_gen(
        "gen_project.py",
        ["--size", classic_size, "--seed", seed, "--generics", "generic", "--out", str(classic_gen_dir)],
        timeout,
    )
    paths["classic_generic"] = classic_gen_dir / "agni" / "app" / "agni.toml"

    mixed_dir = fx_root / "mixed"
    _run_gen("gen_mixed_project.py", ["--out", str(mixed_dir), "--edit", "none", "--salt", seed], timeout)
    paths["mixed"] = mixed_dir / "agni.toml"

    mixed_new_dir = fx_root / "mixed_new_instance"
    _run_gen(
        "gen_mixed_project.py",
        ["--out", str(mixed_new_dir), "--edit", "new-instance", "--salt", seed],
        timeout,
    )
    paths["mixed_new_instance"] = mixed_new_dir / "agni.toml"

    vortex_dir = fx_root / "vortex_small"
    _run_gen(
        "gen_project.py",
        [
            "--shape", "vortex",
            "--modules", str(vx["modules"]),
            "--packages", str(vx["packages"]),
            "--lines", str(vx["lines"]),
            "--seed", seed,
            "--out", str(vortex_dir),
        ],
        timeout,
    )
    paths["vortex_small"] = vortex_dir / "agni" / "app" / "agni.toml"

    edit_classic_dir = fx_root / "edit_classic"
    _run_gen("gen_project.py", ["--size", classic_size, "--seed", seed, "--out", str(edit_classic_dir)], timeout)
    paths["edit_classic"] = edit_classic_dir / "agni" / "app" / "agni.toml"
    paths["edit_classic_root"] = edit_classic_dir

    edit_mixed_dir = fx_root / "edit_mixed"
    _run_gen("gen_mixed_project.py", ["--out", str(edit_mixed_dir), "--edit", "none", "--salt", seed], timeout)
    paths["edit_mixed"] = edit_mixed_dir / "agni.toml"
    paths["edit_mixed_root"] = edit_mixed_dir

    inv_mixed_dir = fx_root / "invalid_mixed"
    _run_gen("gen_mixed_project.py", ["--out", str(inv_mixed_dir), "--edit", "invalid", "--salt", seed], timeout)
    paths["invalid_mixed"] = inv_mixed_dir / "agni.toml"

    inv_files_dir = fx_root / "invalid_files"
    inv_files_dir.mkdir(parents=True, exist_ok=True)
    for name, content in _INVALID_SNIPPETS:
        p = inv_files_dir / name
        p.write_text(content, encoding="utf-8")
        paths[name] = p

    return paths


def _daemon_socket_for(run_id: str) -> tuple[str, Path | None]:
    if os.name == "nt":
        return rf"\\.\pipe\agni-pgo-{run_id}", None
    sock_dir = Path(tempfile.gettempdir()) / f"apgo-{run_id[:8]}"
    sock_dir.mkdir(parents=True, exist_ok=True)
    try:
        os.chmod(sock_dir, 0o700)
    except OSError:
        pass
    return str(sock_dir / "d.sock"), sock_dir


def _isolated_env(
    profraw_dir: Path,
    cache_dir: Path,
    *,
    daemon: bool,
    daemon_id: str,
    daemon_socket: str,
) -> dict[str, str]:
    env = dict(os.environ)
    env["LLVM_PROFILE_FILE"] = str((profraw_dir / "agni-%p-%m.profraw").resolve())
    env["AGNI_CACHE_DIR"] = str(cache_dir.resolve())
    env["AGNI_STD_CACHE"] = "off"
    env["AGNI_DAEMON"] = "on" if daemon else "off"
    env["AGNI_DAEMON_ID"] = daemon_id
    env["AGNI_DAEMON_SOCKET"] = daemon_socket
    return env


def _stop_private_daemon(agni: Path, env: dict[str, str]) -> None:
    try:
        subprocess.run(
            [str(agni), "daemon", "stop"],
            env=env,
            capture_output=True,
            text=True,
            timeout=20,
            check=False,
        )
    except (OSError, subprocess.TimeoutExpired):
        return
    # Wait briefly for daemon process exit so compiler-rt finishes flushing .profraw.
    deadline = time.monotonic() + 5.0
    while time.monotonic() < deadline:
        try:
            proc = subprocess.run(
                [str(agni), "daemon", "status", "--format", "json"],
                env=env,
                capture_output=True,
                text=True,
                timeout=5,
                check=False,
            )
            if proc.returncode != 0:
                break
            try:
                parsed = json.loads(proc.stdout or "{}")
            except json.JSONDecodeError:
                break
            workers = parsed.get("workers") if isinstance(parsed, dict) else None
            if isinstance(workers, list) and len(workers) == 0:
                break
        except (OSError, subprocess.TimeoutExpired):
            break
        time.sleep(0.1)


def _execute_training(
    agni: Path,
    plan: dict,
    work_dir: Path,
    profraw_dir: Path,
    timeout: int,
) -> dict:
    run_id = uuid.uuid4().hex[:12]
    daemon_id = f"agni-pgo-{run_id}"
    daemon_socket, sock_dir = _daemon_socket_for(run_id)
    cache_root = work_dir / "caches"
    build_out_root = work_dir / "bin"
    cache_root.mkdir(parents=True, exist_ok=True)
    build_out_root.mkdir(parents=True, exist_ok=True)
    profraw_dir.mkdir(parents=True, exist_ok=True)

    fixtures = _prepare_fixtures(work_dir, plan, timeout)
    # Multi-package vortex_small needs offline path-dep preparation before check/build.
    vx_cache = cache_root / "generic_async_mixed-vortex_small"
    vx_cache.mkdir(parents=True, exist_ok=True)
    vx_env = _isolated_env(
        profraw_dir,
        vx_cache,
        daemon=False,
        daemon_id=daemon_id,
        daemon_socket=daemon_socket,
    )
    vx_fetch = subprocess.run(
        [str(agni), "fetch", "--manifest-path", str(fixtures["vortex_small"]), "--offline"],
        env=vx_env,
        capture_output=True,
        text=True,
        timeout=timeout,
        check=False,
    )
    if vx_fetch.returncode != 0:
        raise RuntimeError(
            f"vortex_small fetch failed ({vx_fetch.returncode}): "
            f"{(vx_fetch.stderr or vx_fetch.stdout).strip()[:300]}"
        )
    executed: dict[str, int] = {name: 0 for name, _ in FROZEN_WEIGHTS}
    failures: list[dict] = []

    try:
        for inv in plan["invocations"]:
            cat = inv["category"]
            idx = inv["index"]
            action = inv["action"]
            fixture_key = inv["fixture"]
            expect_zero = inv["expect_zero"]

            if cat == "incremental_edits":
                cache_dir = cache_root / f"inc-{fixture_key}"
                if fixture_key == "edit_classic":
                    _run_gen(
                        "gen_project.py",
                        [
                            "--size", plan["classic_size"],
                            "--seed", str(plan["seed"]),
                            "--edit", inv["edit"],
                            "--salt", str(inv["salt"]),
                            "--out", str(fixtures["edit_classic_root"]),
                        ],
                        timeout,
                    )
                else:
                    _run_gen(
                        "gen_mixed_project.py",
                        [
                            "--edit", inv["edit"],
                            "--salt", str(inv["salt"]),
                            "--out", str(fixtures["edit_mixed_root"]),
                        ],
                        timeout,
                    )
            else:
                cache_dir = cache_root / f"{cat}-{fixture_key}"
            cache_dir.mkdir(parents=True, exist_ok=True)

            if action == "daemon_query":
                d_env = _isolated_env(
                    profraw_dir,
                    cache_dir,
                    daemon=True,
                    daemon_id=daemon_id,
                    daemon_socket=daemon_socket,
                )
                try:
                    start = subprocess.run(
                        [str(agni), "daemon", "start"],
                        env=d_env,
                        capture_output=True,
                        text=True,
                        timeout=min(timeout, 30),
                        check=False,
                    )
                    if start.returncode != 0:
                        failures.append(
                            {
                                "category": cat,
                                "index": idx,
                                "step": "daemon start",
                                "exit_code": start.returncode,
                                "detail": (start.stderr or start.stdout).strip()[:300],
                            }
                        )
                    else:
                        q_cmd = [
                            str(agni),
                            "check",
                            "--manifest-path",
                            str(fixtures[fixture_key]),
                            "--offline",
                            "--daemon",
                            "--cache-dir",
                            str(cache_dir),
                        ]
                        q_proc = subprocess.run(
                            q_cmd,
                            env=d_env,
                            capture_output=True,
                            text=True,
                            timeout=timeout,
                            check=False,
                        )
                        s_proc = subprocess.run(
                            [str(agni), "daemon", "status", "--format", "json"],
                            env=d_env,
                            capture_output=True,
                            text=True,
                            timeout=min(timeout, 15),
                            check=False,
                        )
                        if q_proc.returncode != 0 or s_proc.returncode != 0:
                            failures.append(
                                {
                                    "category": cat,
                                    "index": idx,
                                    "step": "daemon query",
                                    "exit_code": q_proc.returncode or s_proc.returncode,
                                    "detail": (q_proc.stderr or s_proc.stderr or q_proc.stdout).strip()[:300],
                                }
                            )
                finally:
                    _stop_private_daemon(agni, d_env)
                executed[cat] += 1
                continue

            env = _isolated_env(
                profraw_dir,
                cache_dir,
                daemon=False,
                daemon_id=daemon_id,
                daemon_socket=daemon_socket,
            )
            if inv.get("kind") == "file":
                cmd = [str(agni), "check", str(fixtures[fixture_key])] + list(inv["flags"])
            elif action == "check":
                cmd = [
                    str(agni),
                    "check",
                    "--manifest-path",
                    str(fixtures[fixture_key]),
                    "--offline",
                    "--no-daemon",
                    "--cache-dir",
                    str(cache_dir),
                ] + list(inv["flags"])
            elif action == "build":
                out_ext = ".exe" if os.name == "nt" else ""
                out_bin = build_out_root / f"{cat}-{idx}-{fixture_key}{out_ext}"
                cmd = [
                    str(agni),
                    "build",
                    "--manifest-path",
                    str(fixtures[fixture_key]),
                    "--offline",
                    "--no-daemon",
                    "--cache-dir",
                    str(cache_dir),
                    "-o",
                    str(out_bin),
                ] + list(inv["flags"])
            else:
                raise ValueError(f"unknown plan action: {action!r}")

            proc = subprocess.run(
                cmd,
                env=env,
                capture_output=True,
                text=True,
                timeout=timeout,
                check=False,
            )
            ok = (proc.returncode == 0) if expect_zero else (proc.returncode != 0)
            if not ok:
                failures.append(
                    {
                        "category": cat,
                        "index": idx,
                        "action": action,
                        "fixture": fixture_key,
                        "expected_zero": expect_zero,
                        "exit_code": proc.returncode,
                        "detail": (proc.stderr or proc.stdout).strip()[:300],
                    }
                )
            executed[cat] += 1
    finally:
        if sock_dir and sock_dir.exists():
            shutil.rmtree(sock_dir, ignore_errors=True)

    return {
        "total": plan["total_invocations"],
        "weights_pct": plan["weights_pct"],
        "counts": plan["counts"],
        "executed": executed,
        "failure_count": len(failures),
        "failures": failures,
    }


def _merge_and_inspect(
    llvm_profdata: Path,
    profraw_dir: Path,
    out_profile: Path,
    timeout: int,
) -> tuple[int, int, dict]:
    profraws = sorted(p for p in profraw_dir.glob("*.profraw") if p.is_file() and p.stat().st_size > 0)
    if not profraws:
        raise RuntimeError(f"no non-empty .profraw files produced in {profraw_dir}")
    raw_bytes = sum(p.stat().st_size for p in profraws)

    out_profile.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile("w", encoding="utf-8", suffix=".list", delete=False) as list_fh:
        list_path = Path(list_fh.name)
        for p in profraws:
            list_fh.write(f"{p.resolve()}\n")
    try:
        merge_proc = subprocess.run(
            [str(llvm_profdata), "merge", "-sparse", "-o", str(out_profile), "-f", str(list_path)],
            capture_output=True,
            text=True,
            timeout=timeout,
            check=False,
        )
        if merge_proc.returncode != 0:
            raise RuntimeError(
                f"llvm-profdata merge failed ({merge_proc.returncode}): "
                f"{(merge_proc.stderr or merge_proc.stdout).strip()}"
            )
    finally:
        list_path.unlink(missing_ok=True)

    show_proc = subprocess.run(
        [str(llvm_profdata), "show", "--counts", "--topn=20", str(out_profile)],
        capture_output=True,
        text=True,
        timeout=min(timeout, 60),
        check=False,
    )
    if show_proc.returncode != 0:
        raise RuntimeError(
            f"llvm-profdata show failed ({show_proc.returncode}): "
            f"{(show_proc.stderr or show_proc.stdout).strip()}"
        )
    coverage = parse_profdata_show(show_proc.stdout)
    coverage["raw_excerpt"] = show_proc.stdout.strip()[:4000]
    return len(profraws), raw_bytes, coverage


def _positive_int(text: str) -> int:
    val = int(text)
    if val < 1:
        raise argparse.ArgumentTypeError(f"must be >= 1, got {val}")
    return val


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--dry-run", action="store_true", help="Print deterministic plan JSON without running agni.")
    mode.add_argument("--train", action="store_true", help="Run instrumented agni, merge .profraw, write provenance.")
    mode.add_argument("--validate", action="store_true", help="Validate provenance JSON and merged .profdata.")

    parser.add_argument("--agni", type=Path, help="Path to instrumented agni executable (required for --train).")
    parser.add_argument("--out", type=Path, help="Output directory for agni-host.profdata and pgo-provenance.json.")
    parser.add_argument("--work-dir", type=Path, help="Disposable working directory for fixtures and caches.")
    parser.add_argument("--profraw-dir", type=Path, help="Isolated directory for raw .profraw files.")
    parser.add_argument(
        "--total-invocations",
        type=_positive_int,
        default=DEFAULT_TOTAL_INVOCATIONS,
        help="Total weighted invocations (positive multiple of 20; default 20).",
    )
    parser.add_argument("--seed", type=_positive_int, default=1, help="Deterministic fixture seed.")
    parser.add_argument("--classic-size", choices=("10k", "100k"), default="10k", help="Classic fixture size.")
    parser.add_argument("--clang", type=Path, help="Path to clang executable for version provenance.")
    parser.add_argument("--llvm-profdata", type=Path, help="Path to matching llvm-profdata executable.")
    parser.add_argument("--source-commit", help="Override git HEAD commit recorded in provenance.")
    parser.add_argument("--build-dir", type=Path, help="Optional CMake build dir to record options from CMakeCache.txt.")
    parser.add_argument("--cmake-option", action="append", default=[], help="Extra KEY=VALUE option for provenance.")
    parser.add_argument("--timeout", type=_positive_int, default=180, help="Per-invocation timeout seconds.")

    parser.add_argument("--provenance", type=Path, help="Provenance JSON path (for --validate).")
    parser.add_argument("--profile", type=Path, help="Merged .profdata path (for --validate).")
    parser.add_argument("--expected-commit", help="Expected source commit (staleness check for --validate).")
    parser.add_argument("--expected-clang", help="Expected clang version (staleness check for --validate).")
    args = parser.parse_args(argv)

    if args.dry_run:
        try:
            plan = build_training_plan(
                total_invocations=args.total_invocations,
                seed=args.seed,
                classic_size=args.classic_size,
            )
        except ValueError as exc:
            parser.error(str(exc))
        print(json.dumps(plan, indent=2))
        return 0

    if args.validate:
        out_dir = args.out
        prov_path = args.provenance or (out_dir / PROVENANCE_FILENAME if out_dir else None)
        prof_path = args.profile or (out_dir / PROFILE_FILENAME if out_dir else None)
        if not prov_path or not prof_path:
            parser.error("--validate requires --out or both --provenance and --profile")
        profdata_tool = find_llvm_profdata(args.llvm_profdata, args.clang) if args.llvm_profdata else None
        ok, errors = validate_provenance(
            prov_path,
            prof_path,
            expected_commit=args.expected_commit,
            expected_clang=args.expected_clang,
            llvm_profdata=profdata_tool,
        )
        print(json.dumps({"valid": ok, "errors": errors}, indent=2))
        return 0 if ok else 1

    # --train
    if not args.agni or not args.agni.is_file():
        parser.error("--train requires --agni pointing to an existing instrumented executable")
    if not args.out:
        parser.error("--train requires --out directory")

    try:
        plan = build_training_plan(
            total_invocations=args.total_invocations,
            seed=args.seed,
            classic_size=args.classic_size,
        )
        cmake_opts = read_cmake_options(args.build_dir, args.cmake_option)
    except ValueError as exc:
        parser.error(str(exc))

    clang_path = find_clang(args.clang)
    profdata_path = find_llvm_profdata(args.llvm_profdata, clang_path)
    if profdata_path is None:
        print(
            json.dumps({"ok": False, "error": "llvm-profdata not found; pass --llvm-profdata"}),
            file=sys.stderr,
        )
        return 1

    clang_ver, clang_full = query_tool_version(clang_path) if clang_path else (None, "unknown")
    profdata_ver, profdata_full = query_tool_version(profdata_path)
    if clang_ver and profdata_ver and clang_ver != profdata_ver:
        print(
            json.dumps(
                {
                    "ok": False,
                    "error": f"toolchain version mismatch: clang {clang_ver} vs llvm-profdata {profdata_ver}",
                }
            ),
            file=sys.stderr,
        )
        return 1

    out_dir = args.out.resolve()
    out_dir.mkdir(parents=True, exist_ok=True)
    owns_work = args.work_dir is None
    work_dir = Path(tempfile.mkdtemp(prefix="agni-pgo-work-")) if owns_work else args.work_dir.resolve()
    work_dir.mkdir(parents=True, exist_ok=True)
    profraw_dir = (args.profraw_dir.resolve() if args.profraw_dir else (work_dir / "profraw"))
    profraw_dir.mkdir(parents=True, exist_ok=True)

    try:
        invocation_mix = _execute_training(args.agni.resolve(), plan, work_dir, profraw_dir, args.timeout)
        if invocation_mix["failure_count"] > 0:
            print(json.dumps({"ok": False, "invocation_mix": invocation_mix}, indent=2), file=sys.stderr)
            return 1
        out_profile = out_dir / PROFILE_FILENAME
        raw_count, raw_bytes, coverage = _merge_and_inspect(profdata_path, profraw_dir, out_profile, args.timeout)
        commit = args.source_commit or git_head(ROOT)
        provenance = build_provenance(
            source_commit=commit,
            clang_version=clang_ver,
            clang_version_full=clang_full,
            llvm_profdata_version=profdata_ver,
            llvm_profdata_version_full=profdata_full,
            cmake_options=cmake_opts,
            training_corpus_digest=plan["training_corpus_digest"],
            invocation_mix=invocation_mix,
            raw_profile_count=raw_count,
            raw_profile_bytes=raw_bytes,
            profile_path=out_profile,
            coverage_summary=coverage,
        )
        out_prov = out_dir / PROVENANCE_FILENAME
        out_prov.write_text(json.dumps(provenance, indent=2) + "\n", encoding="utf-8")
        ok, errors = validate_provenance(
            out_prov,
            out_profile,
            expected_commit=commit,
            expected_clang=clang_ver,
            llvm_profdata=profdata_path,
        )
        if not ok:
            print(json.dumps({"ok": False, "errors": errors}, indent=2), file=sys.stderr)
            return 1
        print(
            json.dumps(
                {
                    "ok": True,
                    "profile": str(out_profile),
                    "provenance": str(out_prov),
                    "raw_profile_count": raw_count,
                    "profile_sha256": provenance["profile"]["sha256"],
                    "total_functions": coverage["total_functions"],
                },
                indent=2,
            )
        )
        return 0
    except Exception as exc:  # noqa: BLE001
        print(json.dumps({"ok": False, "error": str(exc)}), file=sys.stderr)
        return 1
    finally:
        if owns_work:
            shutil.rmtree(work_dir, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
