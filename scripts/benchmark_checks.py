"""Check-only benchmark and differential oracle runner (Appendix A4 & P00.2).

Reuses subprocess execution, CPU accounting, hashing, removal, and host helpers
from scripts/benchmark_builds.py without modifying that file.

Scenarios:
  cold            clean isolated cache, daemon off
  warm-disk       reused isolated cache, daemon off
  resident        isolated private daemon (AGNI_DAEMON=on, isolated socket/ID/cache)
  private-edit    salted edit to a private function body (reversible)
  public-edit     salted edit to a public signature/constant (reversible)
  invalid         deliberate compile failure (expects nonzero exit / matching diags)
  repair          invalid -> restore valid base (checks recovery + oracle parity)
  undo            A -> B -> C -> A edit/undo sequence verifying digest restoration
  warning-policy  warning edit checked under default vs --deny-warnings

Outputs Appendix B `agni-performance-evidence/1` JSON with raw paired samples.
"""

from __future__ import annotations

import argparse
import datetime
import hashlib
import json
import os
from pathlib import Path
import random
import re
import shutil
import statistics
import subprocess
import sys
import tempfile
import uuid

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import benchmark_builds as bb  # noqa: E402
import gen_project  # noqa: E402

SCHEMA = "agni-performance-evidence/1"
ALL_SCENARIOS = (
    "cold",
    "warm-disk",
    "resident",
    "private-edit",
    "resident-private-edit",
    "public-edit",
    "invalid",
    "repair",
    "undo",
    "warning-policy",
)
EDIT_SCENARIOS = {"private-edit", "resident-private-edit", "public-edit", "invalid", "repair", "undo", "warning-policy"}
RESIDENT_SCENARIOS = {"resident", "resident-private-edit"}
EXCLUDE_DIRS = {".agni", ".git", "target", "build", "__pycache__"}
EXCLUDE_FILE_PREFIXES = ("agni-timings",)


class CheckFailure(Exception):
    def __init__(self, kind: str, message: str) -> None:
        super().__init__(message)
        self.kind = kind


# ---------------------------------------------------------------------------------------------
# Tree snapshot, digest, copy, restore (never mutates original project).


def _is_excluded(rel: Path) -> bool:
    for part in rel.parts:
        if part in EXCLUDE_DIRS:
            return True
    name = rel.name
    if any(name.startswith(prefix) for prefix in EXCLUDE_FILE_PREFIXES) and name.endswith(".json"):
        return True
    return False


def snapshot_tree(root: Path) -> dict[str, bytes]:
    """Reads all non-excluded project files as {posix_relpath: bytes}."""
    root = Path(root)
    files: dict[str, bytes] = {}
    if not root.is_dir():
        raise CheckFailure("missing-project", f"project directory does not exist: {root}")
    for path in sorted(root.rglob("*")):
        if not path.is_file():
            continue
        rel = path.relative_to(root)
        if _is_excluded(rel):
            continue
        files[rel.as_posix()] = path.read_bytes()
    return files


def digest_snapshot(files: dict[str, bytes]) -> str:
    """Deterministic SHA-256 over sorted {posix_relpath: bytes}."""
    hasher = hashlib.sha256()
    for rel in sorted(files):
        data = files[rel]
        encoded = rel.encode("utf-8")
        hasher.update(len(encoded).to_bytes(8, "big"))
        hasher.update(encoded)
        hasher.update(len(data).to_bytes(8, "big"))
        hasher.update(data)
    return hasher.hexdigest()


def tree_digest(root: Path) -> str:
    return digest_snapshot(snapshot_tree(root))


def write_snapshot(root: Path, target_files: dict[str, bytes], prune: bool = True) -> list[str]:
    """Synchronizes `root` to match `target_files` exactly, preserving unchanged mtimes."""
    root = Path(root)
    root.mkdir(parents=True, exist_ok=True)
    changed: list[str] = []
    current = snapshot_tree(root)
    if prune:
        for rel in sorted(set(current) - set(target_files)):
            bb.remove(root / rel)
            changed.append(rel)
    for rel, data in sorted(target_files.items()):
        if current.get(rel) == data:
            continue
        dst = root / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        dst.write_bytes(data)
        changed.append(rel)
    return changed


def copy_project_clean(src: Path, dst: Path) -> dict[str, bytes]:
    """Copies non-excluded files from `src` into a fresh disposable root `dst`."""
    if dst.exists():
        bb.remove(dst)
    dst.mkdir(parents=True, exist_ok=True)
    files = snapshot_tree(src)
    write_snapshot(dst, files, prune=False)
    return files


def verify_tree_digest(root: Path, expected_digest: str, label: str) -> str:
    actual = tree_digest(root)
    if actual != expected_digest:
        raise CheckFailure(
            "digest-mismatch",
            f"{label}: source digest mismatch (expected {expected_digest[:12]}, got {actual[:12]})",
        )
    return actual


def find_manifest(project_root: Path) -> Path:
    root = Path(project_root)
    for candidate in (root / "agni.toml", root / "agni" / "app" / "agni.toml"):
        if candidate.is_file():
            return candidate
    found = sorted(
        (p for p in root.rglob("agni.toml") if not _is_excluded(p.relative_to(root))),
        key=lambda p: (len(p.relative_to(root).parts), p.as_posix()),
    )
    if not found:
        raise CheckFailure("missing-manifest", f"no agni.toml found under {root}")
    return found[0]


# ---------------------------------------------------------------------------------------------
# Deterministic fixture loading and reversible edit synthesis.


def _pick_editable_agni_files(files: dict[str, bytes], manifest_rel: str | None = None) -> tuple[str, str]:
    """Selects (private_target, public_target) .agni files deterministically."""
    agni_files = sorted(p for p in files if p.endswith(".agni"))
    if not agni_files:
        raise CheckFailure("no-source", "project has no .agni source files to edit")
    if manifest_rel:
        pkg_dir = Path(manifest_rel).parent.as_posix()
        if pkg_dir and pkg_dir != ".":
            scoped = [p for p in agni_files if p.startswith(pkg_dir + "/")]
            if scoped:
                agni_files = scoped
    private_target = agni_files[0]
    public_target = agni_files[1] if len(agni_files) > 1 else agni_files[0]
    return private_target, public_target


def _inject_private_edit(text: str, salt: int) -> str:
    marker = f"/* agni-bench-private-salt-{salt} */\n"
    fn_match = re.search(r"(?m)^(?!\s*pub\b)\s*fn\s+\w+\s*\([^)]*\)[^{]*\{", text)
    if fn_match:
        idx = fn_match.end()
        return text[:idx] + f"\n    let _bench_priv_{salt}: i32 = {salt};" + text[idx:]
    return text + f"\nfn __agni_bench_private_{salt}() -> i32 {{\n    return {salt};\n}}\n" + marker


def _inject_public_edit(text: str, salt: int) -> str:
    return text + f"\npub fn __agni_bench_public_{salt}(x: i32) -> i32 {{\n    return x + {salt};\n}}\n"


def _inject_invalid_edit(text: str, salt: int) -> str:
    return text + f"\npub fn __agni_bench_invalid_{salt}() -> i32 {{\n    let bad: i32 = \"invalid_{salt}\";\n    return bad;\n}}\n"


def _inject_warning_edit(text: str, salt: int) -> str:
    return text + f"\nfn __agni_bench_warning_{salt}() -> i32 {{\n    let unused_bench_var: i32 = {salt};\n    return 0;\n}}\n"


def _generate_mixed_variant(edit_mode: str, salt: int, tmp_parent: Path) -> tuple[dict[str, bytes], dict]:
    script = ROOT / "scripts" / "gen_mixed_project.py"
    if not script.is_file():
        raise CheckFailure("missing-fixture-generator", f"missing {script}")
    out_dir = tmp_parent / f"mixed-{edit_mode}-{salt}-{uuid.uuid4().hex[:8]}"
    try:
        proc = subprocess.run(
            [sys.executable, "-I", str(script), "--out", str(out_dir), "--edit", edit_mode, "--salt", str(salt)],
            capture_output=True,
            text=True,
            timeout=120,
        )
        if proc.returncode != 0:
            raise CheckFailure(
                "fixture-error",
                f"gen_mixed_project.py ({edit_mode}) failed rc={proc.returncode}: {proc.stderr or proc.stdout}",
            )
        meta = json.loads(proc.stdout) if proc.stdout.strip() else {}
        return snapshot_tree(out_dir), meta
    finally:
        if out_dir.exists():
            bb.remove(out_dir)


def _generate_classic_variant(seed: int, edit_kind: str, salt: int) -> tuple[dict[str, bytes], dict]:
    gen_edit = {"none": "none", "private-edit": "body", "resident-private-edit": "body", "public-edit": "public"}.get(edit_kind, "none")
    gen_salt = salt if gen_edit in ("body", "public", "leaf") else 1
    raw_files, info = gen_project.generate(seed, "10k", edit=gen_edit, salt=gen_salt)
    files = {k: v for k, v in raw_files.items() if k == "project.json" or k.startswith("agni/")}
    if edit_kind in ("invalid", "warning"):
        main_candidates = sorted(p for p in files if p.startswith("agni/app/") and p.endswith(".agni"))
        if not main_candidates:
            main_candidates = sorted(p for p in files if p.endswith(".agni"))
        target = main_candidates[0]
        src = files[target].decode("utf-8")
        if edit_kind == "invalid":
            src = _inject_invalid_edit(src, salt)
        else:
            src = _inject_warning_edit(src, salt)
        files[target] = src.encode("utf-8")
    return files, info


class FixtureProvider:
    """Provides immutable base snapshot A and deterministic reversible edits."""

    def __init__(
        self,
        project: Path | None,
        fixture: str | None,
        seed: int,
        work: Path,
    ) -> None:
        self.project = Path(project).resolve() if project else None
        self.fixture = fixture
        self.seed = seed
        self.work = work
        self.kind = fixture if fixture else "project"
        self.source_id = fixture if fixture else (self.project.name if self.project else "unknown")
        self.original_digest: str | None = None
        self._cache: dict[tuple[str, int], dict[str, bytes]] = {}
        self.meta: dict = {}

        if self.project is not None:
            src_root = self.project.parent if self.project.is_file() else self.project
            self.source_root = src_root
            self.base_files = snapshot_tree(src_root)
            self.original_digest = digest_snapshot(self.base_files)
            self.manifest_rel = find_manifest(src_root).relative_to(src_root).as_posix()
        elif self.fixture == "classic-10k":
            self.source_root = None
            self.base_files, self.meta = _generate_classic_variant(seed, "none", 1)
            self.manifest_rel = "agni/app/agni.toml"
        elif self.fixture == "mixed":
            self.source_root = None
            tmp_root = self.work / "_fixture_gen"
            tmp_root.mkdir(parents=True, exist_ok=True)
            self.base_files, self.meta = _generate_mixed_variant("none", 1, tmp_root)
            # Locate manifest inside generated snapshot.
            manifests = sorted(p for p in self.base_files if p.endswith("agni.toml"))
            if not manifests:
                raise CheckFailure("missing-manifest", "generated mixed fixture has no agni.toml")
            self.manifest_rel = manifests[0]
        else:
            raise CheckFailure("invalid-fixture", f"unsupported fixture: {fixture!r}")

        self.base_digest = digest_snapshot(self.base_files)
        self._cache[("none", 0)] = self.base_files

    def verify_original_untouched(self) -> None:
        if self.source_root is None or self.original_digest is None:
            return
        actual = tree_digest(self.source_root)
        if actual != self.original_digest:
            raise CheckFailure(
                "original-modified",
                f"original project checkout was modified! expected {self.original_digest[:12]}, got {actual[:12]}",
            )

    def variant(self, kind: str, salt: int) -> tuple[dict[str, bytes], str]:
        if kind == "none":
            return self.base_files, self.base_digest
        key = (kind, salt)
        if key in self._cache:
            files = self._cache[key]
            return files, digest_snapshot(files)

        if self.fixture == "classic-10k":
            files, _ = _generate_classic_variant(self.seed, kind, salt)
        elif self.fixture == "mixed":
            mode_map = {
                "private-edit": "private-body",
                "resident-private-edit": "private-body",
                "public-edit": "public",
                "invalid": "invalid",
                "warning": "warning",
            }
            tmp_root = self.work / "_fixture_gen"
            tmp_root.mkdir(parents=True, exist_ok=True)
            files, _ = _generate_mixed_variant(mode_map[kind], salt, tmp_root)
        else:
            files = dict(self.base_files)
            priv_rel, pub_rel = _pick_editable_agni_files(files, self.manifest_rel)
            if kind in ("private-edit", "resident-private-edit"):
                src = files[priv_rel].decode("utf-8")
                files[priv_rel] = _inject_private_edit(src, salt).encode("utf-8")
            elif kind == "public-edit":
                src = files[pub_rel].decode("utf-8")
                files[pub_rel] = _inject_public_edit(src, salt).encode("utf-8")
            elif kind == "invalid":
                src = files[priv_rel].decode("utf-8")
                files[priv_rel] = _inject_invalid_edit(src, salt).encode("utf-8")
            elif kind == "warning":
                src = files[priv_rel].decode("utf-8")
                files[priv_rel] = _inject_warning_edit(src, salt).encode("utf-8")
            else:
                raise CheckFailure("unknown-edit", f"unknown edit kind: {kind!r}")

        digest = digest_snapshot(files)
        if digest == self.base_digest:
            raise CheckFailure("noop-edit", f"edit {kind} salt={salt} produced identical tree digest")
        self._cache[key] = files
        return files, digest


# ---------------------------------------------------------------------------------------------
# Path & diagnostic normalization and exact differential comparison (never count-only).


def _root_variants(root: Path | str) -> list[str]:
    """Exact prefix forms for a disposable root (no basename stripping)."""
    raw = str(root).rstrip("/\\")
    variants = {
        raw.replace("\\", "/"),
        raw,
    }
    try:
        resolved = str(Path(root).resolve()).rstrip("/\\")
        variants.add(resolved.replace("\\", "/"))
        variants.add(resolved)
    except OSError:
        pass
    return sorted((v for v in variants if v), key=len, reverse=True)


def strip_root_prefix(value: str, root: Path | str) -> str:
    """Strips ONLY the exact root prefix from a path string; preserves relative path."""
    if not isinstance(value, str) or not value:
        return value
    norm_val = value.replace("\\", "/")
    for prefix in _root_variants(root):
        norm_prefix = prefix.replace("\\", "/")
        cmp_val = norm_val.lower() if os.name == "nt" else norm_val
        cmp_prefix = norm_prefix.lower() if os.name == "nt" else norm_prefix
        if cmp_val == cmp_prefix:
            return "."
        if cmp_val.startswith(cmp_prefix + "/"):
            return norm_val[len(norm_prefix) + 1 :]
    return norm_val


def normalize_text(text: str, root: Path | str) -> str:
    """Normalizes CRLF and strips ONLY exact root prefixes inside free text."""
    out = (text or "").replace("\r\n", "\n").replace("\r", "\n")
    for prefix in _root_variants(root):
        norm_prefix = prefix.replace("\\", "/")
        if os.name == "nt":
            pattern = re.compile(re.escape(prefix) + r"[\\/]+", re.IGNORECASE)
            out = pattern.sub("", out)
            pattern_norm = re.compile(re.escape(norm_prefix) + r"[\\/]+", re.IGNORECASE)
            out = pattern_norm.sub("", out)
            out = re.sub(re.escape(prefix), "<ROOT>", out, flags=re.IGNORECASE)
            out = re.sub(re.escape(norm_prefix), "<ROOT>", out, flags=re.IGNORECASE)
        else:
            out = out.replace(prefix + "/", "").replace(norm_prefix + "/", "")
            out = out.replace(prefix, "<ROOT>").replace(norm_prefix, "<ROOT>")
    return out


def _normalize_span(span: object, root: Path | str) -> dict | None:
    if not isinstance(span, dict):
        return None
    file_val = span.get("file")
    start_val = span.get("start")
    end_val = span.get("end")
    out = {
        "file": strip_root_prefix(file_val, root) if isinstance(file_val, str) else file_val,
        "start_byte": span.get("start_byte"),
        "end_byte": span.get("end_byte"),
        "start_line": span.get("start_line"),
        "start_column": span.get("start_column"),
        "end_line": span.get("end_line"),
        "end_column": span.get("end_column"),
    }
    if start_val is not None:
        out["start"] = start_val
    if end_val is not None:
        out["end"] = end_val
    return out


def _normalize_fix_or_suggestion(item: object, root: Path | str) -> object:
    if isinstance(item, str):
        return normalize_text(item, root)
    if not isinstance(item, dict):
        return item
    out = {}
    for key in sorted(item):
        val = item[key]
        if key == "file" and isinstance(val, str):
            out[key] = strip_root_prefix(val, root)
        elif key in ("title", "message", "suggestion", "text") and isinstance(val, str):
            out[key] = normalize_text(val, root)
        elif key == "edits" and isinstance(val, list):
            out[key] = [_normalize_fix_or_suggestion(edit, root) for edit in val]
        elif key == "span":
            out[key] = _normalize_span(val, root)
        else:
            out[key] = val
    return out


def _normalize_diagnostic(diag: dict, root: Path | str) -> dict:
    primary = diag.get("primary_span") if "primary_span" in diag else diag.get("span")
    notes_raw = diag.get("notes") or []
    suggestions_raw = diag.get("suggestions") if "suggestions" in diag else diag.get("fixes") or []
    related_raw = diag.get("related") or []
    notes = [
        normalize_text(n, root) if isinstance(n, str) else _normalize_fix_or_suggestion(n, root)
        for n in notes_raw
    ]
    suggestions = [_normalize_fix_or_suggestion(s, root) for s in suggestions_raw]
    related = []
    for rel in related_raw:
        if isinstance(rel, dict):
            related.append(
                {
                    "message": normalize_text(str(rel.get("message", "")), root),
                    "span": _normalize_span(rel.get("span"), root),
                }
            )
        else:
            related.append(rel)
    return {
        "code": diag.get("code"),
        "severity": diag.get("severity"),
        "message": normalize_text(str(diag.get("message", "")), root),
        "span": _normalize_span(primary, root),
        "notes": notes,
        "suggestions": suggestions,
        "related": related,
    }


def parse_json_report(stdout: str, root: Path | str) -> dict:
    """Parses Agni project JSON wrapper (schema 1.0) or direct compiler JSON report (1.1/1.2)."""
    text = (stdout or "").strip()
    if not text:
        raise ValueError("omitted JSON output (empty stdout)")
    outer = json.loads(text)
    if not isinstance(outer, dict):
        raise ValueError("top-level JSON output is not an object")

    project_diags = [_normalize_diagnostic(d, root) for d in (outer.get("diagnostics") or []) if isinstance(d, dict)]
    compiler_raw = outer.get("compiler_report_json")
    inner: dict | None = None
    if isinstance(compiler_raw, str) and compiler_raw.strip():
        parsed = json.loads(compiler_raw)
        if not isinstance(parsed, dict):
            raise ValueError("compiler_report_json is not a JSON object")
        inner = parsed
    elif isinstance(compiler_raw, dict):
        inner = compiler_raw

    if inner is not None:
        compiler_diags = [
            _normalize_diagnostic(d, root) for d in (inner.get("diagnostics") or []) if isinstance(d, dict)
        ]
        return {
            "status": outer.get("status", inner.get("status")),
            "compiler_status": inner.get("status"),
            "exit_code": outer.get("exit_code"),
            "diagnostics": compiler_diags,
            "project_diagnostics": project_diags,
        }
    return {
        "status": outer.get("status"),
        "compiler_status": outer.get("status"),
        "exit_code": outer.get("exit_code"),
        "diagnostics": project_diags,
        "project_diagnostics": [],
    }


def compare_json_outputs(
    oracle_rc: int,
    oracle_stdout: str,
    oracle_root: Path | str,
    cand_rc: int,
    cand_stdout: str,
    cand_root: Path | str,
) -> list[str]:
    """Compares exit code, status, and full ordered diagnostics (never count-only)."""
    diffs: list[str] = []
    if cand_rc != oracle_rc:
        diffs.append(f"exit-code-mismatch: oracle={oracle_rc} cand={cand_rc}")
    if not (cand_stdout or "").strip():
        diffs.append("omitted-output: candidate produced empty JSON stdout")
        return diffs
    try:
        o_rep = parse_json_report(oracle_stdout, oracle_root)
    except (ValueError, json.JSONDecodeError) as exc:
        diffs.append(f"oracle-invalid-json: {exc}")
        return diffs
    try:
        c_rep = parse_json_report(cand_stdout, cand_root)
    except (ValueError, json.JSONDecodeError) as exc:
        diffs.append(f"cand-invalid-json: {exc}")
        return diffs

    if o_rep["status"] != c_rep["status"]:
        diffs.append(f"status-mismatch: oracle={o_rep['status']!r} cand={c_rep['status']!r}")
    if o_rep["compiler_status"] != c_rep["compiler_status"]:
        diffs.append(
            f"compiler-status-mismatch: oracle={o_rep['compiler_status']!r} cand={c_rep['compiler_status']!r}"
        )

    for bucket in ("diagnostics", "project_diagnostics"):
        o_list = o_rep[bucket]
        c_list = c_rep[bucket]
        if len(o_list) != len(c_list):
            diffs.append(f"{bucket}-count-mismatch: oracle={len(o_list)} cand={len(c_list)}")
        for idx, (od, cd) in enumerate(zip(o_list, c_list)):
            for field in ("code", "severity", "message", "span", "notes", "suggestions", "related"):
                if od[field] != cd[field]:
                    diffs.append(
                        f"{bucket}[{idx}].{field}-mismatch: oracle={od[field]!r} cand={cd[field]!r}"
                    )
    return diffs


def compare_text_outputs(
    oracle_rc: int,
    oracle_stdout: str,
    oracle_stderr: str,
    oracle_root: Path | str,
    cand_rc: int,
    cand_stdout: str,
    cand_stderr: str,
    cand_root: Path | str,
) -> list[str]:
    """Compares plain-text exit code and normalized stdout/stderr line-by-line order."""
    diffs: list[str] = []
    if cand_rc != oracle_rc:
        diffs.append(f"text-exit-code-mismatch: oracle={oracle_rc} cand={cand_rc}")
    o_out = normalize_text(oracle_stdout, oracle_root)
    c_out = normalize_text(cand_stdout, cand_root)
    o_err = normalize_text(oracle_stderr, oracle_root)
    c_err = normalize_text(cand_stderr, cand_root)
    if (o_out.strip() or o_err.strip()) and not (c_out.strip() or c_err.strip()):
        diffs.append("omitted-output: candidate produced empty plain-text stdout/stderr")
        return diffs
    if o_out != c_out:
        diffs.append(f"text-stdout-mismatch: oracle={o_out[:200]!r} cand={c_out[:200]!r}")
    if o_err != c_err:
        diffs.append(f"text-stderr-mismatch: oracle={o_err[:200]!r} cand={c_err[:200]!r}")
    return diffs


# ---------------------------------------------------------------------------------------------
# Isolated arm configuration (cache root, daemon ID, socket, env).


class Arm:
    def __init__(
        self,
        name: str,
        binary: Path,
        root: Path,
        cache_dir: Path,
        run_id: str,
        extra_args: list[str] | None = None,
    ) -> None:
        self.name = name
        self.binary = Path(binary).resolve()
        self.root = Path(root).resolve()
        self.cache_dir = Path(cache_dir).resolve()
        self.daemon_id = f"agni-bench-{run_id}-{name}"
        if os.name == "nt":
            self.daemon_socket = rf"\\.\pipe\agni-bench-{run_id}-{name}"
        else:
            # Unix domain sockets have a ~104 byte path limit; keep it short and private.
            sock_dir = Path(tempfile.gettempdir()) / f"ab-{run_id[:8]}-{name}"
            sock_dir.mkdir(parents=True, exist_ok=True)
            try:
                os.chmod(sock_dir, 0o700)
            except OSError:
                pass
            self.daemon_socket = str(sock_dir / "d.sock")
        self.extra_args = list(extra_args or [])
        self.version = bb.first_line([str(self.binary), "--version"]) if self.binary.is_file() else "missing"
        self.binary_digest = bb.sha256(self.binary) if self.binary.is_file() else None
        self.daemon_started = False

    def env(self, *, daemon: bool, no_incremental: bool = False) -> dict[str, str]:
        env = dict(os.environ)
        env["AGNI_DAEMON"] = "on" if daemon else "off"
        env["AGNI_DAEMON_ID"] = self.daemon_id
        env["AGNI_DAEMON_SOCKET"] = self.daemon_socket
        env["AGNI_CACHE_DIR"] = str(self.cache_dir)
        env["AGNI_STD_CACHE"] = "off"
        if no_incremental:
            env["AGNI_NO_INCREMENTAL"] = "1"
        else:
            env.pop("AGNI_NO_INCREMENTAL", None)
        return env

    def check_command(
        self,
        manifest_path: Path,
        *,
        daemon: bool,
        no_incremental: bool = False,
        fmt: str | None = None,
        diagnostics_version: str | None = None,
        timings_path: Path | None = None,
        explain_cache: bool = False,
        deny_warnings: bool = False,
        offline: bool = True,
        locked: bool = False,
        color_never: bool = False,
    ) -> list[str]:
        cmd = [str(self.binary), "check", "--manifest-path", str(manifest_path)]
        if offline:
            cmd.append("--offline")
        if locked:
            cmd.append("--locked")
        cmd.append("--daemon" if daemon else "--no-daemon")
        cmd.extend(["--cache-dir", str(self.cache_dir)])
        if no_incremental:
            cmd.append("--no-incremental")
        if fmt:
            cmd.extend(["--format", fmt])
        if fmt == "json" and diagnostics_version:
            cmd.extend(["--diagnostics-version", diagnostics_version])
        if timings_path is not None:
            cmd.extend(["--timings", str(timings_path)])
        if explain_cache:
            cmd.append("--explain-cache")
        if deny_warnings:
            cmd.append("--deny-warnings")
        if color_never:
            cmd.append("--color=never")
        cmd.extend(self.extra_args)
        return cmd

    def clean_cache(self) -> None:
        if self.cache_dir.exists():
            bb.remove(self.cache_dir)
        dot_agni = self.root / ".agni"
        if dot_agni.exists():
            bb.remove(dot_agni)
        for p in self.root.rglob(".agni"):
            if p.is_dir():
                bb.remove(p)

    def start_daemon(self, timeout: int) -> tuple[bool, str]:
        env = self.env(daemon=True)
        try:
            proc = subprocess.run(
                [str(self.binary), "daemon", "start"],
                env=env,
                capture_output=True,
                text=True,
                timeout=min(timeout, 30),
            )
            if proc.returncode == 0:
                self.daemon_started = True
                return True, (proc.stdout or proc.stderr).strip()
            return False, (proc.stderr or proc.stdout).strip() or f"exit {proc.returncode}"
        except (OSError, subprocess.TimeoutExpired) as exc:
            return False, str(exc)

    def daemon_status(self, timeout: int) -> dict:
        env = self.env(daemon=True)
        try:
            proc = subprocess.run(
                [str(self.binary), "daemon", "status", "--format", "json"],
                env=env,
                capture_output=True,
                text=True,
                timeout=min(timeout, 15),
            )
            raw = (proc.stdout or "").strip()
            parsed = None
            if raw:
                try:
                    parsed = json.loads(raw)
                except json.JSONDecodeError:
                    parsed = None
            running = proc.returncode == 0
            if isinstance(parsed, dict):
                workers = parsed.get("workers")
                if isinstance(workers, list):
                    running = running and len(workers) > 0
                elif "running" in parsed:
                    running = bool(parsed["running"])
            return {
                "running": running,
                "exit_code": proc.returncode,
                "status_json": parsed,
                "raw": raw[:500] if parsed is None else None,
            }
        except (OSError, subprocess.TimeoutExpired) as exc:
            return {"running": False, "error": str(exc)}

    def stop_daemon(self) -> None:
        if not self.daemon_started:
            return
        try:
            subprocess.run(
                [str(self.binary), "daemon", "stop"],
                env=self.env(daemon=True),
                capture_output=True,
                text=True,
                timeout=15,
            )
        except (OSError, subprocess.TimeoutExpired):
            pass
        finally:
            self.daemon_started = False


# ---------------------------------------------------------------------------------------------
# Separate diagnostic batch (--timings and --explain-cache) and hit/edit evidence checks.


def _parse_explain_cache(stderr: str) -> dict:
    text = (stderr or "").lower()
    has_hit = bool(re.search(r"\b(cache[_ ]hit|noop hit|daemon[_ ]program[_ ]hit|hit)\b", text))
    has_miss = bool(re.search(r"\b(miss|cold|recheck|rebuild)\b", text))
    has_bypass = bool(re.search(r"\b(bypass|skipped|no-incremental|disabled)\b", text))
    has_edited = bool(re.search(r"\b(edit(?:ed)?|changed|tainted|invalidated|stale)\b", text))
    return {
        "hit": has_hit,
        "miss": has_miss,
        "bypass": has_bypass,
        "edited": has_edited,
        "lines": [ln for ln in (stderr or "").splitlines() if ln.strip()][:40],
    }


def evaluate_cache_evidence(
    expectation: str,
    timings: dict | None,
    explain: dict | None,
    daemon_info: dict | None = None,
) -> list[str]:
    """Verifies cache/hit/bypass/edited evidence.

    expectation:
      "cold"     - should NOT claim full cache hit
      "warm"     - expects reuse/hit evidence
      "resident" - expects running isolated daemon + hit/reuse evidence
      "edited"   - MUST NOT claim cache_hit or daemon_program_hit (catches fake always-hit!)
      "bypass"   - expects bypass / non-hit
    """
    issues: list[str] = []
    cache_hit = bool(timings.get("cache_hit")) if isinstance(timings, dict) else False
    counters = (timings.get("counters") or {}) if isinstance(timings, dict) else {}
    daemon_hit = int(counters.get("daemon_program_hit", 0) or 0)
    std_hit = int(counters.get("std_snapshot_hit", 0) or 0)
    pkg_hits = int(counters.get("pkg_snapshot_hits", 0) or 0)
    verdict_hits = int(counters.get("instance_verdict_hits", 0) or 0)
    reuse_any = cache_hit or daemon_hit > 0 or std_hit > 0 or pkg_hits > 0 or verdict_hits > 0
    explain_supported = bool(explain and explain.get("supported"))
    explain_parsed = (explain.get("parsed") or {}) if explain_supported else {}

    if expectation in ("edited", "edited-resident"):
        if cache_hit:
            issues.append("stale-cache-hit: timings reported cache_hit=true on edited input")
        if expectation == "edited" and daemon_hit > 0:
            issues.append(f"stale-cache-hit: daemon_program_hit={daemon_hit} on edited input")
        if expectation == "edited-resident" and (not daemon_info or not daemon_info.get("running")):
            issues.append("daemon-not-running: resident-private-edit did not confirm active isolated daemon")
        if explain_supported and explain_parsed.get("hit") and not (
            explain_parsed.get("miss") or explain_parsed.get("edited") or explain_parsed.get("bypass")
        ):
            issues.append("stale-cache-hit: --explain-cache reported hit on edited input")
        # If compiler reported full check-work counters explicitly and all zero -> suspicious hit.
        if isinstance(timings, dict) and counters:
            has_work_fields = any(
                k in counters for k in ("modules_checked", "bodies_checked", "units_tainted", "fns_tainted")
            )
            if has_work_fields:
                work_sum = sum(
                    int(counters.get(k, 0) or 0)
                    for k in ("modules_checked", "bodies_checked", "units_tainted", "fns_tainted")
                )
                if work_sum == 0 and reuse_any:
                    issues.append("stale-cache-hit: edited input reported zero checked work with reuse counters")
    elif expectation == "cold":
        if cache_hit or daemon_hit > 0:
            issues.append("unexpected-cache-hit: cold run reported cache_hit/daemon_program_hit")
    elif expectation == "bypass":
        if cache_hit or daemon_hit > 0:
            issues.append("bypass-failed: --no-incremental run reported cache_hit/daemon_program_hit")
    elif expectation == "resident":
        if not daemon_info or not daemon_info.get("running"):
            issues.append("daemon-not-running: resident mode did not confirm active isolated daemon")
        if not reuse_any and not (explain_supported and explain_parsed.get("hit")):
            issues.append("missing-resident-hit-evidence: no daemon/cache hit counter on resident warm check")
    elif expectation == "warm":
        if timings is not None and not reuse_any and not (explain_supported and explain_parsed.get("hit")):
            issues.append("missing-warm-hit-evidence: warm-disk run showed no cache/snapshot reuse counters")
    elif expectation == "restore":
        # Restoring an earlier state (repair / undo A->B->C->A) may legitimately hit or miss
        # depending on whether the cache is content-keyed or single-slot.
        pass
    return issues


def run_diagnostic_batch(
    arm: Arm,
    manifest_path: Path,
    *,
    daemon: bool,
    no_incremental: bool,
    deny_warnings: bool,
    offline: bool,
    locked: bool,
    timeout: int,
    label: str,
    timings_dir: Path,
    prepare_explain=None,
) -> dict:
    """Runs --timings and (if supported) --explain-cache separately from timed samples."""
    timings_dir.mkdir(parents=True, exist_ok=True)
    safe_label = re.sub(r"[^A-Za-z0-9_.-]+", "_", label)
    timings_path = timings_dir / f"{safe_label}-timings.json"
    timings_path.unlink(missing_ok=True)
    env = arm.env(daemon=daemon, no_incremental=no_incremental)
    cmd = arm.check_command(
        manifest_path,
        daemon=daemon,
        no_incremental=no_incremental,
        timings_path=timings_path,
        deny_warnings=deny_warnings,
        offline=offline,
        locked=locked,
    )
    record: dict = {"label": label, "arm": arm.name, "timings": None, "timings_error": None, "explain_cache": None}
    try:
        run = bb.execute(cmd, arm.root, env, timeout)
        record["timings_exit_code"] = run.returncode
        if timings_path.is_file():
            try:
                parsed = json.loads(timings_path.read_text(encoding="utf-8"))
                record["timings"] = {
                    "schema_version": parsed.get("schema_version"),
                    "cache_hit": parsed.get("cache_hit"),
                    "total_ms": parsed.get("total_ms"),
                    "counters": parsed.get("counters"),
                    "memory": parsed.get("memory"),
                }
            except (OSError, json.JSONDecodeError) as exc:
                record["timings_error"] = f"invalid timings json: {exc}"
        else:
            record["timings_error"] = "timings file not produced"
    except subprocess.TimeoutExpired:
        record["timings_error"] = f"timeout after {timeout}s"

    # Separate --explain-cache invocation (unsupported on HEAD `agni check` per ProjectOptions.cpp:1068).
    if prepare_explain is not None:
        prepare_explain()
    explain_cmd = arm.check_command(
        manifest_path,
        daemon=daemon,
        no_incremental=no_incremental,
        explain_cache=True,
        deny_warnings=deny_warnings,
        offline=offline,
        locked=locked,
    )
    try:
        exp_run = bb.execute(explain_cmd, arm.root, env, timeout)
        combined = (exp_run.stdout or "") + "\n" + (exp_run.stderr or "")
        if exp_run.returncode != 0 and (
            "option does not apply to the requested command" in combined or "unknown option: --explain-cache" in combined
        ):
            record["explain_cache"] = {
                "supported": False,
                "status": "unsupported",
                "reason": "CLI rejects --explain-cache on `check` (ProjectOptions.cpp)",
            }
        else:
            record["explain_cache"] = {
                "supported": True,
                "status": "ok" if exp_run.returncode == 0 else "nonzero",
                "exit_code": exp_run.returncode,
                "parsed": _parse_explain_cache(exp_run.stderr),
            }
    except subprocess.TimeoutExpired:
        record["explain_cache"] = {"supported": False, "status": "timeout", "reason": f"timeout after {timeout}s"}
    return record


# ---------------------------------------------------------------------------------------------
# Oracle runner (3rd isolated root, --no-daemon --no-incremental, JSON + plain text).


def run_oracle_and_compare(
    oracle_arm: Arm,
    target_arm: Arm,
    manifest_rel: str,
    *,
    daemon: bool,
    deny_warnings: bool,
    diagnostics_version: str,
    offline: bool,
    locked: bool,
    timeout: int,
    label: str,
    expected_exit_ok: bool | None = None,
) -> dict:
    """Runs independent clean oracle (JSON + text) and compares full diagnostics against `target_arm`."""
    o_manifest = oracle_arm.root / manifest_rel
    t_manifest = target_arm.root / manifest_rel
    o_env = oracle_arm.env(daemon=False, no_incremental=True)
    t_env = target_arm.env(daemon=daemon, no_incremental=False)
    oracle_arm.clean_cache()

    diffs: list[str] = []
    # 1. JSON mode comparison
    o_json_cmd = oracle_arm.check_command(
        o_manifest,
        daemon=False,
        no_incremental=True,
        fmt="json",
        diagnostics_version=diagnostics_version,
        deny_warnings=deny_warnings,
        offline=offline,
        locked=locked,
    )
    t_json_cmd = target_arm.check_command(
        t_manifest,
        daemon=daemon,
        no_incremental=False,
        fmt="json",
        diagnostics_version=diagnostics_version,
        deny_warnings=deny_warnings,
        offline=offline,
        locked=locked,
    )
    o_json_rc = None
    t_json_rc = None
    try:
        o_json = bb.execute(o_json_cmd, oracle_arm.root, o_env, timeout)
        o_json_rc = o_json.returncode
    except subprocess.TimeoutExpired:
        diffs.append(f"oracle-json-timeout: exceeded {timeout}s")
        o_json = None
    try:
        t_json = bb.execute(t_json_cmd, target_arm.root, t_env, timeout)
        t_json_rc = t_json.returncode
    except subprocess.TimeoutExpired:
        diffs.append(f"cand-json-timeout: exceeded {timeout}s")
        t_json = None
    if o_json is not None and t_json is not None:
        diffs.extend(
            compare_json_outputs(
                o_json.returncode,
                o_json.stdout,
                oracle_arm.root,
                t_json.returncode,
                t_json.stdout,
                target_arm.root,
            )
        )
        if expected_exit_ok is True and o_json.returncode != 0:
            diffs.append(f"oracle-unexpected-exit: expected 0, got {o_json.returncode}")
        if expected_exit_ok is True and t_json.returncode != 0:
            diffs.append(f"cand-unexpected-exit: expected 0, got {t_json.returncode}")
        if expected_exit_ok is False and o_json.returncode == 0:
            diffs.append("oracle-unexpected-exit: expected nonzero, got 0")
        if expected_exit_ok is False and t_json.returncode == 0:
            diffs.append("cand-unexpected-exit: expected nonzero, got 0")

    # 2. Plain text mode comparison
    o_txt_cmd = oracle_arm.check_command(
        o_manifest,
        daemon=False,
        no_incremental=True,
        fmt="human",
        deny_warnings=deny_warnings,
        offline=offline,
        locked=locked,
        color_never=True,
    )
    t_txt_cmd = target_arm.check_command(
        t_manifest,
        daemon=daemon,
        no_incremental=False,
        fmt="human",
        deny_warnings=deny_warnings,
        offline=offline,
        locked=locked,
        color_never=True,
    )
    o_txt_rc = None
    t_txt_rc = None
    try:
        o_txt = bb.execute(o_txt_cmd, oracle_arm.root, o_env, timeout)
        o_txt_rc = o_txt.returncode
    except subprocess.TimeoutExpired:
        diffs.append(f"oracle-text-timeout: exceeded {timeout}s")
        o_txt = None
    try:
        t_txt = bb.execute(t_txt_cmd, target_arm.root, t_env, timeout)
        t_txt_rc = t_txt.returncode
    except subprocess.TimeoutExpired:
        diffs.append(f"cand-text-timeout: exceeded {timeout}s")
        t_txt = None
    if o_txt is not None and t_txt is not None:
        diffs.extend(
            compare_text_outputs(
                o_txt.returncode,
                o_txt.stdout,
                o_txt.stderr,
                oracle_arm.root,
                t_txt.returncode,
                t_txt.stdout,
                t_txt.stderr,
                target_arm.root,
            )
        )

    return {
        "label": label,
        "arm": target_arm.name,
        "ok": len(diffs) == 0,
        "oracle_json_exit": o_json_rc,
        "cand_json_exit": t_json_rc,
        "oracle_text_exit": o_txt_rc,
        "cand_text_exit": t_txt_rc,
        "diffs": diffs,
    }


# ---------------------------------------------------------------------------------------------
# Stats & git helpers.


def _git_head(path: Path) -> str:
    for candidate_dir in (path.parent, ROOT):
        try:
            proc = subprocess.run(
                ["git", "-C", str(candidate_dir), "rev-parse", "HEAD"],
                capture_output=True,
                text=True,
                timeout=15,
            )
            if proc.returncode == 0 and proc.stdout.strip():
                return proc.stdout.strip()
        except (OSError, subprocess.TimeoutExpired):
            continue
    return "unknown"


def _percentile(values: list[float], pct: float) -> float | None:
    if not values:
        return None
    s = sorted(values)
    idx = max(0, min(len(s) - 1, int(round((pct / 100.0) * (len(s) - 1)))))
    return s[idx]


def _iqr(values: list[float]) -> dict | None:
    if not values:
        return None
    q1 = _percentile(values, 25.0)
    med = statistics.median(values)
    q3 = _percentile(values, 75.0)
    return {
        "median": round(med, 3),
        "q1": round(q1, 3) if q1 is not None else None,
        "q3": round(q3, 3) if q3 is not None else None,
        "iqr": round(q3 - q1, 3) if (q1 is not None and q3 is not None) else None,
        "min": round(min(values), 3),
        "max": round(max(values), 3),
    }


def _summarize(samples: list[dict], excluded: list[dict], scenarios: list[str]) -> dict:
    by_scenario: dict[str, dict] = {}
    for scen in scenarios:
        rows = [s for s in samples if s["scenario"] == scen]
        excl = [e for e in excluded if e["scenario"] == scen]
        c_walls = [r["candidate"]["wall_ms"] for r in rows if r.get("candidate") and r["candidate"]["wall_ms"] is not None]
        c_cpus = [r["candidate"]["cpu_ms"] for r in rows if r.get("candidate") and r["candidate"]["cpu_ms"] is not None]
        b_walls = [r["baseline"]["wall_ms"] for r in rows if r.get("baseline") and r["baseline"]["wall_ms"] is not None]
        b_cpus = [r["baseline"]["cpu_ms"] for r in rows if r.get("baseline") and r["baseline"]["cpu_ms"] is not None]
        wall_ratios = [
            r["candidate"]["wall_ms"] / r["baseline"]["wall_ms"]
            for r in rows
            if r.get("baseline")
            and r.get("candidate")
            and r["baseline"]["wall_ms"]
            and r["candidate"]["wall_ms"]
            and r["baseline"]["wall_ms"] > 0
        ]
        cpu_ratios = [
            r["candidate"]["cpu_ms"] / r["baseline"]["cpu_ms"]
            for r in rows
            if r.get("baseline")
            and r.get("candidate")
            and r["baseline"]["cpu_ms"]
            and r["candidate"]["cpu_ms"]
            and r["baseline"]["cpu_ms"] > 0
        ]
        by_scenario[scen] = {
            "pairs": len(rows),
            "excluded": len(excl),
            "candidate_wall_ms": _iqr(c_walls),
            "candidate_cpu_ms": _iqr(c_cpus),
            "baseline_wall_ms": _iqr(b_walls),
            "baseline_cpu_ms": _iqr(b_cpus),
            "wall_ratio_median": round(statistics.median(wall_ratios), 4) if wall_ratios else None,
            "cpu_ratio_median": round(statistics.median(cpu_ratios), 4) if cpu_ratios else None,
        }
    return {
        "total_pairs": len(samples),
        "excluded_count": len(excluded),
        "by_scenario": by_scenario,
    }


def _arm_metadata(arm: Arm | None, label: str, extra_flags: list[str]) -> dict:
    if arm is None:
        return {
            "label": label,
            "binary": None,
            "commit": None,
            "binary_digest": None,
            "version": None,
            "flags": [],
        }
    return {
        "label": label,
        "binary": str(arm.binary),
        "commit": _git_head(arm.binary),
        "binary_digest": arm.binary_digest,
        "version": arm.version,
        "flags": ["check", *extra_flags],
    }


# ---------------------------------------------------------------------------------------------
# Main execution engine.


def _run_timed_check(
    arm: Arm,
    manifest_rel: str,
    *,
    daemon: bool,
    deny_warnings: bool,
    offline: bool,
    locked: bool,
    timeout: int,
) -> tuple[dict, str | None]:
    """Executes ONE timed check invocation (no oracle, no restore, no --timings)."""
    cmd = arm.check_command(
        arm.root / manifest_rel,
        daemon=daemon,
        no_incremental=False,
        deny_warnings=deny_warnings,
        offline=offline,
        locked=locked,
    )
    env = arm.env(daemon=daemon, no_incremental=False)
    try:
        run = bb.execute(cmd, arm.root, env, timeout)
    except subprocess.TimeoutExpired:
        return (
            {
                "wall_ms": None,
                "cpu_ms": None,
                "exit_code": None,
                "status": "timeout",
                "cache_mode": "resident" if daemon else "disk",
                "memory_bytes": None,
            },
            f"timeout after {timeout}s",
        )
    if not run.wall_ms or run.wall_ms <= 0:
        wall = max(0.001, float(run.wall_ms or 0.0))
    else:
        wall = round(float(run.wall_ms), 3)
    cpu = round(float(run.cpu_ms), 3) if run.cpu_ms is not None else None
    return (
        {
            "wall_ms": wall,
            "cpu_ms": cpu,
            "exit_code": run.returncode,
            "status": "ok",
            "cache_mode": "resident" if daemon else "disk",
            "memory_bytes": None,
        },
        None,
    )


def _sync_arms(arms: list[Arm], files: dict[str, bytes], expected_digest: str, label: str) -> None:
    for arm in arms:
        write_snapshot(arm.root, files, prune=True)
        verify_tree_digest(arm.root, expected_digest, f"{label}:{arm.name}")


def _verify_expected_exit(actual: int | None, expected_ok: bool, label: str) -> str | None:
    if actual is None:
        return f"{label}: missing exit code"
    if expected_ok and actual != 0:
        return f"{label}: unexpected nonzero exit {actual}"
    if not expected_ok and actual == 0:
        return f"{label}: unexpected zero exit (expected failure)"
    return None


def _run_scenario(
    scenario: str,
    args: argparse.Namespace,
    fixture: FixtureProvider,
    cand_arm: Arm,
    base_arm: Arm | None,
    oracle_arm: Arm | None,
    rng: random.Random,
    samples_out: list[dict],
    excluded_out: list[dict],
    oracle_checks: list[dict],
    digest_checks: list[dict],
    diagnostic_batches: list[dict],
    cache_evidence: list[dict],
    errors: list[str],
    timings_dir: Path,
) -> None:
    timed_arms = [a for a in (base_arm, cand_arm) if a is not None]
    all_arms = timed_arms + ([oracle_arm] if oracle_arm is not None else [])
    use_daemon = scenario in RESIDENT_SCENARIOS
    manifest_rel = fixture.manifest_rel
    daemon_info_by_arm: dict[str, dict] = {}

    if use_daemon:
        for arm in timed_arms:
            ok, msg = arm.start_daemon(args.timeout)
            status = arm.daemon_status(args.timeout) if ok else {"running": False, "error": msg}
            daemon_info_by_arm[arm.name] = status
            if not status.get("running"):
                errors.append(f"{scenario}:{arm.name}: isolated daemon unavailable ({msg})")

    def do_step(
        step_label: str,
        step_files: dict[str, bytes],
        step_digest: str,
        *,
        sample_idx: int,
        salt: int | None,
        clean_before: bool,
        deny_warnings: bool,
        expected_ok: bool,
        cache_expectation: str,
        cluster_id: str | None = None,
        diag_edit_kind: str | None = None,
    ) -> None:
        # Sync & digest-verify outside timed window.
        _sync_arms(all_arms, step_files, step_digest, step_label)
        if clean_before:
            for arm in timed_arms:
                arm.clean_cache()

        # Untimed warmup (on first sample for cold/warm-disk/resident).
        if sample_idx == 0 and args.warmup > 0 and scenario in ("warm-disk", "resident"):
            for _ in range(args.warmup):
                for arm in timed_arms:
                    _run_timed_check(
                        arm,
                        manifest_rel,
                        daemon=use_daemon,
                        deny_warnings=deny_warnings,
                        offline=args.offline,
                        locked=args.locked,
                        timeout=args.timeout,
                    )

        # Randomized AB / BA paired ordering.
        if base_arm is not None:
            order_str = "AB" if rng.random() < 0.5 else "BA"
            ordered = [base_arm, cand_arm] if order_str == "AB" else [cand_arm, base_arm]
        else:
            order_str = "B"
            ordered = [cand_arm]

        pair_id = f"{scenario}-{step_label}-{sample_idx}"
        pair_results: dict[str, dict] = {}
        pair_errors: list[str] = []

        for arm in ordered:
            res, err = _run_timed_check(
                arm,
                manifest_rel,
                daemon=use_daemon,
                deny_warnings=deny_warnings,
                offline=args.offline,
                locked=args.locked,
                timeout=args.timeout,
            )
            pair_results[arm.name] = res
            if err:
                pair_errors.append(f"{arm.name}: {err}")
            else:
                exit_err = _verify_expected_exit(res["exit_code"], expected_ok, f"{pair_id}:{arm.name}")
                if exit_err:
                    pair_errors.append(exit_err)
                    res["status"] = "failed"

        if pair_errors:
            reason = "; ".join(pair_errors)
            errors.append(f"{pair_id}: {reason}")
            excluded_out.append({"pair_id": pair_id, "scenario": scenario, "reason": reason})
        else:
            samples_out.append(
                {
                    "pair_id": pair_id,
                    "scenario": scenario,
                    "session": scenario,
                    "order": order_str if base_arm is not None else "AB",
                    "cluster_id": cluster_id,
                    "salt": salt,
                    "input_digest": step_digest,
                    "baseline": pair_results[base_arm.name] if base_arm is not None else None,
                    "candidate": pair_results[cand_arm.name],
                }
            )

        # Independent clean oracle verification + separate diagnostic batch (outside timed window).
        if sample_idx == 0:
            if oracle_arm is not None:
                oracle_res = run_oracle_and_compare(
                    oracle_arm,
                    cand_arm,
                    manifest_rel,
                    daemon=use_daemon,
                    deny_warnings=deny_warnings,
                    diagnostics_version=args.diagnostics_version,
                    offline=args.offline,
                    locked=args.locked,
                    timeout=args.timeout,
                    label=pair_id,
                    expected_exit_ok=expected_ok,
                )
                oracle_checks.append(oracle_res)
                if not oracle_res["ok"]:
                    errors.append(f"{pair_id}: oracle mismatch: {'; '.join(oracle_res['diffs'])}")

            # Prepare diagnostic batch state so cold is truly cold and edited uses unseen salts
            # (distinct salts for --timings vs --explain-cache so --timings cannot pre-warm it).
            if clean_before:
                cand_arm.clean_cache()
            diag_restored = False
            if cache_expectation in ("edited", "edited-resident") and diag_edit_kind is not None:
                diag_salt = 10000 + sample_idx + (1000 if deny_warnings else 0)
                diag_files, diag_digest = fixture.variant(diag_edit_kind, diag_salt)
                _sync_arms([cand_arm], diag_files, diag_digest, f"{pair_id}:diag-edit")
                diag_restored = True

            def _prepare_explain() -> None:
                if clean_before:
                    cand_arm.clean_cache()
                if cache_expectation in ("edited", "edited-resident") and diag_edit_kind is not None:
                    explain_salt = 20000 + sample_idx + (1000 if deny_warnings else 0)
                    explain_files, explain_digest = fixture.variant(diag_edit_kind, explain_salt)
                    _sync_arms([cand_arm], explain_files, explain_digest, f"{pair_id}:diag-explain-edit")

            try:
                diag = run_diagnostic_batch(
                    cand_arm,
                    cand_arm.root / manifest_rel,
                    daemon=use_daemon,
                    no_incremental=False,
                    deny_warnings=deny_warnings,
                    offline=args.offline,
                    locked=args.locked,
                    timeout=args.timeout,
                    label=pair_id,
                    timings_dir=timings_dir,
                    prepare_explain=_prepare_explain,
                )
            finally:
                if diag_restored:
                    _sync_arms([cand_arm], step_files, step_digest, f"{pair_id}:diag-restore")
            diagnostic_batches.append(diag)
            if diag.get("timings_error"):
                errors.append(f"{pair_id}: timings-error: {diag['timings_error']}")
            if use_daemon:
                # Re-query daemon status after warm check.
                daemon_info_by_arm[cand_arm.name] = cand_arm.daemon_status(args.timeout)
            ev_issues = evaluate_cache_evidence(
                cache_expectation,
                diag.get("timings"),
                diag.get("explain_cache"),
                daemon_info_by_arm.get(cand_arm.name),
            )
            cache_evidence.append(
                {
                    "label": pair_id,
                    "scenario": scenario,
                    "expectation": cache_expectation,
                    "ok": len(ev_issues) == 0,
                    "issues": ev_issues,
                }
            )
            for issue in ev_issues:
                errors.append(f"{pair_id}: {issue}")

    def restore_and_verify(step_label: str) -> None:
        _sync_arms(all_arms, fixture.base_files, fixture.base_digest, f"{step_label}:restore")
        digest_checks.append(
            {
                "label": f"{step_label}:restore",
                "expected_digest": fixture.base_digest,
                "actual_digest": fixture.base_digest,
                "ok": True,
            }
        )

    try:
        if scenario in ("cold", "warm-disk", "resident"):
            cluster = f"daemon-{cand_arm.daemon_id}" if use_daemon else None
            for i in range(args.samples):
                expectation = "cold" if scenario == "cold" else ("resident" if use_daemon else "warm")
                do_step(
                    scenario,
                    fixture.base_files,
                    fixture.base_digest,
                    sample_idx=i,
                    salt=None,
                    clean_before=(scenario == "cold"),
                    deny_warnings=args.deny_warnings,
                    expected_ok=True,
                    cache_expectation=expectation,
                    cluster_id=cluster,
                )
        elif scenario in ("private-edit", "resident-private-edit", "public-edit"):
            for i in range(args.samples):
                salt = i + 1
                files, digest = fixture.variant(scenario, salt)
                try:
                    do_step(
                        scenario,
                        files,
                        digest,
                        sample_idx=i,
                        salt=salt,
                        clean_before=False,
                        deny_warnings=args.deny_warnings,
                        expected_ok=True,
                        cache_expectation="edited-resident" if scenario == "resident-private-edit" else "edited",
                        diag_edit_kind="private-edit" if scenario == "resident-private-edit" else scenario,
                    )
                finally:
                    restore_and_verify(f"{scenario}-{i}")
        elif scenario == "invalid":
            for i in range(args.samples):
                salt = i + 1
                files, digest = fixture.variant("invalid", salt)
                try:
                    do_step(
                        "invalid",
                        files,
                        digest,
                        sample_idx=i,
                        salt=salt,
                        clean_before=False,
                        deny_warnings=args.deny_warnings,
                        expected_ok=False,
                        cache_expectation="edited",
                        diag_edit_kind="invalid",
                    )
                finally:
                    restore_and_verify(f"invalid-{i}")
        elif scenario == "repair":
            for i in range(args.samples):
                salt = i + 1
                bad_files, bad_digest = fixture.variant("invalid", salt)
                _sync_arms(all_arms, bad_files, bad_digest, f"repair-break-{i}")
                for arm in timed_arms:
                    _run_timed_check(
                        arm,
                        manifest_rel,
                        daemon=False,
                        deny_warnings=args.deny_warnings,
                        offline=args.offline,
                        locked=args.locked,
                        timeout=args.timeout,
                    )
                do_step(
                    "repair",
                    fixture.base_files,
                    fixture.base_digest,
                    sample_idx=i,
                    salt=salt,
                    clean_before=False,
                    deny_warnings=args.deny_warnings,
                    expected_ok=True,
                    cache_expectation="restore",
                )
                restore_and_verify(f"repair-{i}")
        elif scenario == "undo":
            for i in range(args.samples):
                salt = i + 1
                b_files, b_digest = fixture.variant("private-edit", salt)
                c_files, c_digest = fixture.variant("public-edit", salt)
                try:
                    # A -> B -> C -> A
                    _sync_arms(all_arms, fixture.base_files, fixture.base_digest, f"undo-A0-{i}")
                    _sync_arms(all_arms, b_files, b_digest, f"undo-B-{i}")
                    for arm in timed_arms:
                        _run_timed_check(
                            arm,
                            manifest_rel,
                            daemon=False,
                            deny_warnings=args.deny_warnings,
                            offline=args.offline,
                            locked=args.locked,
                            timeout=args.timeout,
                        )
                    _sync_arms(all_arms, c_files, c_digest, f"undo-C-{i}")
                    for arm in timed_arms:
                        _run_timed_check(
                            arm,
                            manifest_rel,
                            daemon=False,
                            deny_warnings=args.deny_warnings,
                            offline=args.offline,
                            locked=args.locked,
                            timeout=args.timeout,
                        )
                    do_step(
                        "undo-A1",
                        fixture.base_files,
                        fixture.base_digest,
                        sample_idx=i,
                        salt=salt,
                        clean_before=False,
                        deny_warnings=args.deny_warnings,
                        expected_ok=True,
                        cache_expectation="restore",
                    )
                finally:
                    restore_and_verify(f"undo-{i}")
                digest_checks.append(
                    {
                        "label": f"undo-sequence-{i}",
                        "sequence": ["A", "B", "C", "A"],
                        "digests": [fixture.base_digest, b_digest, c_digest, fixture.base_digest],
                        "ok": (
                            b_digest != fixture.base_digest
                            and c_digest != fixture.base_digest
                            and c_digest != b_digest
                        ),
                    }
                )
        elif scenario == "warning-policy":
            for i in range(args.samples):
                salt = i + 1
                w_files, w_digest = fixture.variant("warning", salt)
                try:
                    # Default (warnings allowed)
                    do_step(
                        "warning-allow",
                        w_files,
                        w_digest,
                        sample_idx=i,
                        salt=salt,
                        clean_before=False,
                        deny_warnings=False,
                        expected_ok=True,
                        cache_expectation="edited",
                        diag_edit_kind="warning",
                    )
                    # --deny-warnings (warnings promoted to error)
                    do_step(
                        "warning-deny",
                        w_files,
                        w_digest,
                        sample_idx=i,
                        salt=salt,
                        clean_before=False,
                        deny_warnings=True,
                        expected_ok=False,
                        cache_expectation="edited",
                        diag_edit_kind="warning",
                    )
                finally:
                    restore_and_verify(f"warning-policy-{i}")
        else:
            raise CheckFailure("unknown-scenario", f"unknown scenario: {scenario!r}")
    finally:
        if use_daemon:
            for arm in timed_arms:
                arm.stop_daemon()


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description="Check-only benchmark and differential oracle runner")
    parser.add_argument("--agni", required=True, type=Path, help="Candidate agni executable")
    parser.add_argument("--baseline-agni", type=Path, default=None, help="Optional baseline agni executable")
    group = parser.add_mutually_exclusive_group(required=True)
    group.add_argument("--project", type=Path, help="Existing project directory or agni.toml")
    group.add_argument("--fixture", choices=("classic-10k", "mixed"), help="Synthetic fixture to generate")
    parser.add_argument("--work", required=True, type=Path, help="Disposable working directory")
    parser.add_argument("--out", type=Path, default=None, help="Output evidence JSON path")
    parser.add_argument("--label", default="checks", help="Run label for default output filename")
    parser.add_argument(
        "--scenarios",
        default=",".join(ALL_SCENARIOS),
        help=f"Comma-separated scenarios ({','.join(ALL_SCENARIOS)})",
    )
    parser.add_argument("--samples", type=int, default=5, help="Timed samples per scenario")
    parser.add_argument("--warmup", type=int, default=1, help="Untimed warmup runs before warm/resident")
    parser.add_argument("--seed", type=int, default=1, help="Fixture seed")
    parser.add_argument("--order-seed", type=int, default=None, help="AB/BA order RNG seed")
    parser.add_argument("--timeout", type=int, default=120, help="Per-invocation timeout in seconds")
    parser.add_argument("--verify-oracle", action="store_true", help="Run independent clean oracle comparison")
    parser.add_argument("--diagnostics-version", choices=("1.1", "1.2"), default="1.2")
    parser.add_argument("--offline", action=argparse.BooleanOptionalAction, default=True)
    parser.add_argument("--locked", action="store_true")
    parser.add_argument("--deny-warnings", action="store_true")
    parser.add_argument("--extra-arg", action="append", default=[])
    parser.add_argument("--baseline-extra-arg", action="append", default=[])
    parser.add_argument("--phase", default="P00")
    parser.add_argument("--experiment", default="check-baseline")
    parser.add_argument("--keep-work", action="store_true")
    parser.add_argument("--check", action="store_true", help="Exit nonzero on any failure or mismatch")
    args = parser.parse_args(argv)
    args.scenarios = [s.strip() for s in args.scenarios.split(",") if s.strip()]
    unknown = [s for s in args.scenarios if s not in ALL_SCENARIOS]
    if unknown:
        parser.error(f"unknown scenario(s): {', '.join(unknown)}")
    if args.samples < 1:
        parser.error("--samples must be >= 1")
    if args.warmup < 0:
        parser.error("--warmup must be >= 0")
    if args.order_seed is None:
        args.order_seed = args.seed
    return args


def run(args: argparse.Namespace) -> tuple[dict, Path]:
    started = datetime.datetime.now(datetime.timezone.utc)
    run_id = uuid.uuid4().hex[:12]
    args.work = Path(args.work).resolve()
    args.work.mkdir(parents=True, exist_ok=True)
    host = bb.host_info()
    host["cpu"] = host.get("cpu_model") or host.get("machine") or "unknown"
    host["cpu_method"] = bb.CPU_METHOD
    harness_sha = bb.sha256(Path(__file__).resolve())

    samples_out: list[dict] = []
    excluded_out: list[dict] = []
    oracle_checks: list[dict] = []
    digest_checks: list[dict] = []
    diagnostic_batches: list[dict] = []
    cache_evidence: list[dict] = []
    errors: list[str] = []

    cand_arm: Arm | None = None
    base_arm: Arm | None = None
    oracle_arm: Arm | None = None
    fixture: FixtureProvider | None = None
    status = "ok"

    try:
        fixture = FixtureProvider(args.project, args.fixture, args.seed, args.work)
        roots_dir = args.work / "roots"
        cache_dir = args.work / "cache"
        timings_dir = args.work / "timings"

        cand_arm = Arm("cand", args.agni, roots_dir / "cand", cache_dir / "cand", run_id, args.extra_arg)
        if not cand_arm.binary.is_file():
            raise CheckFailure("missing-binary", f"candidate agni binary not found: {cand_arm.binary}")
        copy_project_clean(fixture.source_root, cand_arm.root) if fixture.source_root else write_snapshot(
            cand_arm.root, fixture.base_files, prune=False
        )
        verify_tree_digest(cand_arm.root, fixture.base_digest, "init:cand")

        if args.baseline_agni is not None:
            base_arm = Arm(
                "base",
                args.baseline_agni,
                roots_dir / "base",
                cache_dir / "base",
                run_id,
                args.baseline_extra_arg,
            )
            if not base_arm.binary.is_file():
                raise CheckFailure("missing-binary", f"baseline agni binary not found: {base_arm.binary}")
            copy_project_clean(fixture.source_root, base_arm.root) if fixture.source_root else write_snapshot(
                base_arm.root, fixture.base_files, prune=False
            )
            verify_tree_digest(base_arm.root, fixture.base_digest, "init:base")

        if args.verify_oracle:
            oracle_arm = Arm(
                "oracle",
                args.baseline_agni or args.agni,
                roots_dir / "oracle",
                cache_dir / "oracle",
                run_id,
                args.baseline_extra_arg if args.baseline_agni else args.extra_arg,
            )
            copy_project_clean(fixture.source_root, oracle_arm.root) if fixture.source_root else write_snapshot(
                oracle_arm.root, fixture.base_files, prune=False
            )
            verify_tree_digest(oracle_arm.root, fixture.base_digest, "init:oracle")

        rng = random.Random(args.order_seed)
        for scenario in args.scenarios:
            _run_scenario(
                scenario,
                args,
                fixture,
                cand_arm,
                base_arm,
                oracle_arm,
                rng,
                samples_out,
                excluded_out,
                oracle_checks,
                digest_checks,
                diagnostic_batches,
                cache_evidence,
                errors,
                timings_dir,
            )

        fixture.verify_original_untouched()
    except CheckFailure as exc:
        status = "failed"
        errors.append(f"{exc.kind}: {exc}")
    finally:
        if not args.keep_work:
            for sub in ("roots", "cache", "_fixture_gen"):
                target = args.work / sub
                if target.exists():
                    bb.remove(target)

    if errors:
        status = "failed"

    clean_ref: bool | None
    if args.verify_oracle:
        clean_ref = bool(oracle_checks) and all(c["ok"] for c in oracle_checks)
    else:
        clean_ref = None

    finished = datetime.datetime.now(datetime.timezone.utc)
    document = {
        "schema": SCHEMA,
        "phase": args.phase,
        "experiment": args.experiment,
        "status": status,
        "baseline": _arm_metadata(base_arm, "baseline", args.baseline_extra_arg),
        "candidate": _arm_metadata(cand_arm, "candidate", args.extra_arg),
        "host": host,
        "fixture": {
            "id": fixture.source_id if fixture else None,
            "kind": fixture.kind if fixture else None,
            "input_digest": fixture.base_digest if fixture else None,
            "original_digest": fixture.original_digest if fixture else None,
            "restored_digest": fixture.base_digest if fixture else None,
            "scenarios": args.scenarios,
            "seed": args.seed,
        },
        "configuration": {
            "samples": args.samples,
            "warmup": args.warmup,
            "seed": args.seed,
            "order_seed": args.order_seed,
            "timeout_s": args.timeout,
            "diagnostics_version": args.diagnostics_version,
            "offline": args.offline,
            "locked": args.locked,
            "deny_warnings": args.deny_warnings,
            "verify_oracle": args.verify_oracle,
            "single_arm": base_arm is None,
            "isolation": {
                "run_id": run_id,
                "candidate_daemon_id": cand_arm.daemon_id if cand_arm else None,
                "baseline_daemon_id": base_arm.daemon_id if base_arm else None,
                "oracle_daemon_id": oracle_arm.daemon_id if oracle_arm else None,
            },
        },
        "samples": samples_out,
        "excluded_pairs": excluded_out,
        "verification": {
            "clean_reference": clean_ref,
            "oracle_checks": oracle_checks,
            "digest_checks": digest_checks,
            "diagnostic_batches": diagnostic_batches,
            "cache_evidence": cache_evidence,
            "errors": errors,
        },
        "summary": _summarize(samples_out, excluded_out, args.scenarios),
        "evidence": {
            "scenarios": args.scenarios,
            "harness_sha256": harness_sha,
            "started_utc": started.isoformat(timespec="seconds"),
            "finished_utc": finished.isoformat(timespec="seconds"),
            "invocation": sys.argv,
        },
        "decision": {
            "status": "pass" if status == "ok" else "fail",
            "reasons": errors[:20],
        },
    }

    out = args.out or (
        ROOT / "benchmarks" / "performance" / started.strftime("%Y-%m-%d") / f"{host['os']}-checks-{args.label}.json"
    )
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(json.dumps(document, indent=2) + "\n", encoding="utf-8")
    return document, out


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    doc, out = run(args)
    print(f"wrote {out} (status={doc['status']}, pairs={doc['summary']['total_pairs']}, excluded={doc['summary']['excluded_count']})")
    if doc["verification"]["errors"]:
        for err in doc["verification"]["errors"][:10]:
            print(f"ERROR: {err}", file=sys.stderr)
    if args.check and doc["status"] != "ok":
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
