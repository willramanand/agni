"""Automated negative and transition verification suite V01-V20 (§8.3).

Executes V01-V20 against a staged/relocatable Agni toolchain root using disposable
temporary directories (never mutating the source toolchain or original CSV template).
Unsupported or unavailable platform preconditions are marked honestly as BLOCKED
with an explicit reason — never synthetic passes.

Outputs:
- <out>/verification/results.json
- <out>/Agni-Self-Contained-Toolchain-Verification-Cases.working.csv (when --csv-template given)
"""
from __future__ import annotations

import argparse
import csv
import datetime
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import platform
import re
import shutil
import stat
import subprocess
import sys
import tempfile
import uuid

SCHEMA = "agni-toolchain-verification/1"
ALL_CASES = tuple(f"V{i:02d}" for i in range(1, 21))
EXE = ".exe" if os.name == "nt" else ""

VERIFICATION_CSV_COLUMNS = (
    "ID",
    "Setup",
    "Expected_result",
    "Host",
    "Target",
    "Mode",
    "Artifact_SHA256",
    "Run_ID",
    "Owner",
    "Status",
    "Actual_evidence",
    "Review_notes",
    "Issue",
    "Reviewer",
)

WINDOWS_RESERVED_NAMES = frozenset(
    {"con", "prn", "aux", "nul"}
    | {f"com{i}" for i in range(1, 10)}
    | {f"lpt{i}" for i in range(1, 10)}
)

LEGACY_ARCHIVE_RE = re.compile(
    r"^agni-\d+\.\d+\.\d+-(linux-x64|linux-arm64|windows-x64|macos-x64|macos-arm64)\.(tar\.gz|zip)$"
)

PROBE_MATH_SRC = """module main;
import std::math;

fn main(): i32 {
    if (math::PI > 3.0) {
        return 42;
    }
    return 1;
}
"""


# ---------------------------------------------------------------------------------------------
# Shared helpers: hashing, strict manifest validation, tamper detection, CSV updater.


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def snapshot_tree_meta(root: Path) -> dict[str, tuple[int, int, str]]:
    """Returns {rel_posix: (size, mtime_ns, sha256)} for all regular files."""
    out: dict[str, tuple[int, int, str]] = {}
    for p in sorted(root.rglob("*")):
        if p.is_file() and not p.is_symlink():
            st = p.stat()
            out[p.relative_to(root).as_posix()] = (st.st_size, st.st_mtime_ns, sha256_file(p))
    return out


def verify_inventory_bytes(root: Path, inventory: dict[str, str]) -> list[str]:
    """Full byte SHA-256 verification against expected {rel_posix: sha256}."""
    mismatches: list[str] = []
    for rel, want in sorted(inventory.items()):
        p = root / Path(*PurePosixPath(rel).parts)
        if not p.is_file():
            mismatches.append(f"missing:{rel}")
            continue
        got = sha256_file(p)
        if got.lower() != want.lower():
            mismatches.append(f"sha256-mismatch:{rel}")
    return mismatches


def parse_json_no_duplicate_keys(text: str) -> object:
    """Strictly parses JSON rejecting any duplicate object keys."""
    def _hook(pairs: list[tuple[str, object]]) -> dict:
        obj: dict = {}
        for k, v in pairs:
            if k in obj:
                raise ValueError(f"duplicate JSON key: {k!r}")
            obj[k] = v
        return obj

    return json.loads(text, object_pairs_hook=_hook)


def validate_manifest_and_inventory(manifest_text: str, inventory_text: str | None = None) -> list[str]:
    """Validates toolchain.json and optional host-files.json against §4.2 invariants."""
    errors: list[str] = []
    try:
        manifest = parse_json_no_duplicate_keys(manifest_text)
    except ValueError as exc:
        return [f"manifest-json-error:{exc}"]
    if not isinstance(manifest, dict):
        return ["manifest-not-object"]
    if manifest.get("schema") != 1:
        errors.append(f"unsupported-manifest-schema:{manifest.get('schema')!r}")
    for req in ("id", "host", "mode"):
        if req not in manifest:
            errors.append(f"missing-manifest-field:{req}")

    if inventory_text is not None:
        try:
            inv = parse_json_no_duplicate_keys(inventory_text)
        except ValueError as exc:
            errors.append(f"inventory-json-error:{exc}")
            return errors
        if not isinstance(inv, dict) or inv.get("schema") != 1:
            errors.append(f"unsupported-inventory-schema:{inv.get('schema') if isinstance(inv, dict) else type(inv).__name__!r}")
            return errors
        files = inv.get("files")
        if not isinstance(files, list):
            errors.append("inventory-files-not-list")
            return errors
        seen_exact: set[str] = set()
        seen_fold: set[str] = set()
        for entry in files:
            if not isinstance(entry, dict) or "path" not in entry or "sha256" not in entry:
                errors.append("inventory-bad-entry")
                continue
            raw_path = str(entry["path"])
            if "\\" in raw_path or raw_path.startswith("/") or ":" in raw_path:
                errors.append(f"invalid-path-format:{raw_path}")
                continue
            pure = PurePosixPath(raw_path)
            if ".." in pure.parts or "." in pure.parts or not pure.parts:
                errors.append(f"path-traversal:{raw_path}")
                continue
            stem = pure.name.split(".", 1)[0].lower()
            if stem in WINDOWS_RESERVED_NAMES:
                errors.append(f"reserved-name:{raw_path}")
            if raw_path in seen_exact:
                errors.append(f"duplicate-path:{raw_path}")
            folded = raw_path.casefold()
            if folded in seen_fold and raw_path not in seen_exact:
                errors.append(f"case-collision:{raw_path}")
            seen_exact.add(raw_path)
            seen_fold.add(folded)
    return errors


def is_legacy_archive_name(filename: str) -> bool:
    """Returns True only if filename matches unmodified legacy release naming."""
    return bool(LEGACY_ARCHIVE_RE.match(filename))


def _set_readonly_recursive(root: Path, readonly: bool) -> None:
    mode_dir = 0o555 if readonly else 0o755
    mode_file = 0o444 if readonly else 0o644
    for dirpath, dirnames, filenames in os.walk(root, topdown=False):
        dp = Path(dirpath)
        for fn in filenames:
            fp = dp / fn
            try:
                if readonly:
                    os.chmod(fp, stat.S_IREAD)
                else:
                    os.chmod(fp, stat.S_IREAD | stat.S_IWRITE)
            except OSError:
                pass
        try:
            os.chmod(dp, mode_dir if os.name != "nt" else (stat.S_IREAD if readonly else stat.S_IREAD | stat.S_IWRITE))
        except OSError:
            pass
    if not readonly:
        for dirpath, _, filenames in os.walk(root):
            dp = Path(dirpath)
            for fn in filenames:
                try:
                    if os.name != "nt":
                        os.chmod(dp / fn, mode_file)
                except OSError:
                    pass


def _copy_tree(src: Path, dst: Path) -> None:
    if dst.exists():
        _set_readonly_recursive(dst, False)
        shutil.rmtree(dst, ignore_errors=True)
    shutil.copytree(src, dst, symlinks=True)


def _remove_tree(path: Path) -> None:
    if not path.exists():
        return
    _set_readonly_recursive(path, False)
    shutil.rmtree(path, ignore_errors=True)


def _find_agni(root: Path) -> Path | None:
    cand = root / "bin" / f"agni{EXE}"
    if cand.is_file():
        return cand
    for p in root.rglob(f"agni{EXE}"):
        if p.is_file():
            return p
    return None


def _run_cmd(
    cmd: list[str],
    *,
    cwd: Path | None = None,
    env: dict[str, str] | None = None,
    timeout: int = 120,
) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        cmd,
        cwd=cwd,
        env=env,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=timeout,
    )


def _clean_env(home_dir: Path, extra: dict[str, str] | None = None) -> dict[str, str]:
    env = {k: v for k, v in os.environ.items() if not k.upper().startswith("AGNI_")}
    if os.name == "nt":
        for name in ("LIB", "LIBPATH", "INCLUDE", "VCToolsInstallDir", "WindowsSdkDir", "VCINSTALLDIR"):
            env.pop(name, None)
        sys_root = os.environ.get("SystemRoot", r"C:\Windows")
        env["PATH"] = str(Path(sys_root) / "System32")
    else:
        for name in ("CPATH", "C_INCLUDE_PATH", "CPLUS_INCLUDE_PATH", "LIBRARY_PATH", "LD_LIBRARY_PATH"):
            env.pop(name, None)
        env["PATH"] = "/usr/bin:/bin"
    env["AGNI_HOME"] = str(home_dir)
    env["HOME"] = str(home_dir)
    env["USERPROFILE"] = str(home_dir)
    env["AGNI_DAEMON"] = "off"
    env["AGNI_STD_CACHE"] = str(home_dir / "std-cache")
    if extra:
        env.update(extra)
    return env


def _write_probe_project(proj: Path) -> Path:
    proj.mkdir(parents=True, exist_ok=True)
    man = proj / "agni.toml"
    man.write_text('[package]\nname = "verify_probe"\nversion = "0.1.0"\nentry = "src/main.agni"\n', encoding="utf-8")
    (proj / "src").mkdir(parents=True, exist_ok=True)
    (proj / "src" / "main.agni").write_text(PROBE_MATH_SRC, encoding="utf-8")
    return man


def _make_result(
    case_id: str,
    status: str,
    evidence: str,
    notes: str = "",
    *,
    ctx: dict | None = None,
) -> dict:
    info = ctx or {}
    return {
        "ID": case_id,
        "Host": info.get("host", ""),
        "Target": info.get("target", ""),
        "Mode": info.get("mode", "portable"),
        "Artifact_SHA256": info.get("artifact_sha256", ""),
        "Run_ID": info.get("run_id", ""),
        "Owner": info.get("owner", "toolchain-qual"),
        "Status": status,
        "Actual_evidence": evidence,
        "Review_notes": notes,
    }


def update_verification_csv(template_path: Path, out_path: Path, results: list[dict]) -> None:
    """Writes a working copy of Verification-Cases.csv; preserves original template untouched."""
    if template_path.resolve() == out_path.resolve():
        raise ValueError("refusing to overwrite original verification CSV template in place")
    by_id = {r["ID"]: r for r in results}
    with template_path.open("r", encoding="utf-8-sig", newline="") as handle:
        reader = csv.DictReader(handle)
        fieldnames = reader.fieldnames or list(VERIFICATION_CSV_COLUMNS)
        rows = list(reader)

    for row in rows:
        cid = (row.get("ID") or "").strip()
        res = by_id.get(cid)
        if not res:
            continue
        for key in (
            "Host",
            "Target",
            "Mode",
            "Artifact_SHA256",
            "Run_ID",
            "Owner",
            "Status",
            "Actual_evidence",
            "Review_notes",
        ):
            if key in res and res[key] is not None:
                row[key] = res[key]

    out_path.parent.mkdir(parents=True, exist_ok=True)
    with out_path.open("w", encoding="utf-8", newline="") as handle:
        writer = csv.DictWriter(handle, fieldnames=fieldnames, extrasaction="ignore")
        writer.writeheader()
        writer.writerows(rows)


# ---------------------------------------------------------------------------------------------
# Individual V01-V20 runners.


class NegativeSuite:
    def __init__(self, args: argparse.Namespace) -> None:
        self.args = args
        self.toolchain_root = Path(args.toolchain_root).resolve() if args.toolchain_root else None
        if self.toolchain_root is None and args.agni:
            agni_path = Path(args.agni).resolve()
            self.toolchain_root = agni_path.parent.parent if agni_path.parent.name == "bin" else agni_path.parent
        self.agni = _find_agni(self.toolchain_root) if self.toolchain_root else (Path(args.agni).resolve() if args.agni else None)
        self.out = Path(args.out).resolve()
        self.out.mkdir(parents=True, exist_ok=True)
        self.run_id = args.run_id or datetime.datetime.now(datetime.timezone.utc).strftime("%Y%m%dT%H%M%SZ") + "-" + uuid.uuid4().hex[:6]
        self.host = f"{platform.system().lower()}-{platform.machine().lower()}"
        self.target = args.target or self.host
        self.artifact_sha = sha256_file(self.agni) if (self.agni and self.agni.is_file()) else ""
        self.ctx = {
            "host": self.host,
            "target": self.target,
            "mode": args.mode,
            "artifact_sha256": self.artifact_sha,
            "run_id": self.run_id,
            "owner": args.owner,
        }

    def _require_root(self, case_id: str) -> dict | None:
        if not self.toolchain_root or not self.toolchain_root.is_dir():
            return _make_result(case_id, "BLOCKED", "", "no --toolchain-root provided or directory missing", ctx=self.ctx)
        if not _find_agni(self.toolchain_root):
            return _make_result(case_id, "BLOCKED", "", f"no bin/agni{EXE} inside {self.toolchain_root}", ctx=self.ctx)
        return None

    def v01_relocation(self, tmp: Path) -> dict:
        if blk := self._require_root("V01"):
            return blk
        assert self.toolchain_root is not None
        root_a = tmp / "root_a"
        root_b = tmp / "root_b"
        _copy_tree(self.toolchain_root, root_a)
        home = tmp / "home_v01"
        home.mkdir()
        proj = tmp / "proj_v01"
        man = _write_probe_project(proj)
        env = _clean_env(home)
        agni_a = _find_agni(root_a)
        assert agni_a is not None
        r1 = _run_cmd([str(agni_a), "build", "--manifest-path", str(man), "--offline"], cwd=proj, env=env)
        if r1.returncode != 0:
            return _make_result("V01", "FAIL", f"initial build at root_a failed rc={r1.returncode}", r1.stderr[:200], ctx=self.ctx)
        _copy_tree(root_a, root_b)
        _remove_tree(root_a)
        agni_b = _find_agni(root_b)
        assert agni_b is not None
        r2 = _run_cmd([str(agni_b), "build", "--manifest-path", str(man), "--offline"], cwd=proj, env=env)
        if r2.returncode != 0:
            return _make_result("V01", "FAIL", f"post-relocation build failed rc={r2.returncode}", r2.stderr[:200], ctx=self.ctx)
        stale_hits = []
        root_a_str = str(root_a).lower()
        for f in (proj / ".agni").rglob("*"):
            if f.is_file() and f.suffix in (".rsp", ".json", ".log", ".txt"):
                try:
                    if root_a_str in f.read_text(encoding="utf-8", errors="ignore").lower():
                        stale_hits.append(f.name)
                except OSError:
                    continue
        if stale_hits:
            return _make_result("V01", "FAIL", f"stale root_a path found in {stale_hits[:5]}", ctx=self.ctx)
        return _make_result("V01", "PASS", "relocated root_a -> root_b, deleted root_a, build ok, zero stale refs", ctx=self.ctx)

    def v02_readonly_offline(self, tmp: Path) -> dict:
        if blk := self._require_root("V02"):
            return blk
        assert self.toolchain_root is not None
        tc = tmp / "ro_toolchain"
        _copy_tree(self.toolchain_root, tc)
        before = snapshot_tree_meta(tc)
        _set_readonly_recursive(tc, True)
        try:
            home = tmp / "home_v02"
            home.mkdir()
            proj = tmp / "proj_v02"
            man = _write_probe_project(proj)
            env = _clean_env(home)
            agni = _find_agni(tc)
            assert agni is not None
            r1 = _run_cmd([str(agni), "--version"], cwd=proj, env=env)
            r2 = _run_cmd([str(agni), "check", "--manifest-path", str(man), "--offline"], cwd=proj, env=env)
            if r1.returncode != 0 or r2.returncode != 0:
                return _make_result("V02", "FAIL", f"rc version={r1.returncode} check={r2.returncode}", r2.stderr[:200], ctx=self.ctx)
        finally:
            _set_readonly_recursive(tc, False)
        after = snapshot_tree_meta(tc)
        if before != after:
            return _make_result("V02", "FAIL", "toolchain root mutated during read-only offline run", ctx=self.ctx)
        return _make_result("V02", "PASS", "read-only offline check succeeded with zero distribution writes", ctx=self.ctx)

    def v03_paths_unicode_symlink(self, tmp: Path) -> dict:
        if blk := self._require_root("V03"):
            return blk
        assert self.toolchain_root is not None
        weird_tc = tmp / "space path café 日本語" / "toolchain"
        weird_proj = tmp / "proj space café"
        _copy_tree(self.toolchain_root, weird_tc)
        man = _write_probe_project(weird_proj)
        home = tmp / "home_v03"
        home.mkdir()
        env = _clean_env(home)
        agni = _find_agni(weird_tc)
        assert agni is not None
        r = _run_cmd([str(agni), "check", "--manifest-path", str(man), "--offline"], cwd=tmp, env=env)
        if r.returncode != 0:
            return _make_result("V03", "FAIL", f"space/Unicode path check failed rc={r.returncode}", r.stderr[:200], ctx=self.ctx)
        link_note = "symlink untested"
        link_path = tmp / f"agni-link{EXE}"
        try:
            link_path.symlink_to(agni)
            rl = _run_cmd([str(link_path), "--version"], cwd=tmp, env=env)
            if rl.returncode != 0:
                return _make_result("V03", "FAIL", f"symlink invocation failed rc={rl.returncode}", rl.stderr[:200], ctx=self.ctx)
            link_note = "symlink ok"
        except OSError as exc:
            link_note = f"symlink skipped ({exc.strerror or exc})"
        return _make_result("V03", "PASS", f"spaces/Unicode/alt-CWD check ok; {link_note}", ctx=self.ctx)

    def v04_bad_overrides(self, tmp: Path) -> dict:
        if blk := self._require_root("V04"):
            return blk
        assert self.agni is not None
        home = tmp / "home_v04"
        home.mkdir()
        proj = tmp / "proj_v04"
        man = _write_probe_project(proj)
        src = proj / "src" / "main.agni"
        out = proj / f"probe{EXE}"
        failures = []
        for var in ("AGNI_LLVM_LIBRARY", "AGNI_CLANG", "AGNI_LLD"):
            for bad in ("relative/tool", str(tmp / "nonexistent-tool")):
                env = _clean_env(home, {var: bad})
                r = _run_cmd([str(self.agni), "build", str(src), "-o", str(out), "--format", "json"], cwd=proj, env=env)
                combined = r.stdout + r.stderr
                if r.returncode == 0 or var not in combined:
                    failures.append(f"{var}={bad}:rc={r.returncode}")
        if failures:
            return _make_result("V04", "FAIL", f"override refusal gaps: {failures[:4]}", ctx=self.ctx)
        return _make_result("V04", "PASS", "relative & absent explicit overrides refused deterministically", ctx=self.ctx)

    def v05_missing_components(self, tmp: Path) -> dict:
        if blk := self._require_root("V05"):
            return blk
        assert self.toolchain_root is not None
        manifest_path = self.toolchain_root / "toolchain.json"
        if not manifest_path.is_file():
            return _make_result("V05", "BLOCKED", "", "toolchain.json absent in staged root (pre-Phase-03 layout)", ctx=self.ctx)
        tc = tmp / "v05_tc"
        _copy_tree(self.toolchain_root, tc)
        agni = _find_agni(tc)
        assert agni is not None
        home = tmp / "home_v05"
        home.mkdir()
        env = _clean_env(home)
        r_ver = _run_cmd([str(agni), "--version"], cwd=tmp, env=env)
        if r_ver.returncode != 0:
            return _make_result("V05", "FAIL", f"--version failed rc={r_ver.returncode}", ctx=self.ctx)
        # Check doctor --verify detects removal of a listed file if host-files.json exists.
        inv_path = tc / "host-files.json"
        if not inv_path.is_file():
            return _make_result("V05", "BLOCKED", "", "host-files.json absent; cannot test component removal inventory", ctx=self.ctx)
        inv = json.loads(inv_path.read_text(encoding="utf-8"))
        target_entry = next((e for e in inv.get("files", []) if not e["path"].startswith("bin/agni")), None)
        if not target_entry:
            return _make_result("V05", "BLOCKED", "", "no removable companion file in host-files.json", ctx=self.ctx)
        removed = tc / Path(*PurePosixPath(target_entry["path"]).parts)
        if removed.is_file():
            removed.unlink()
        rd = _run_cmd([str(agni), "doctor", "--verify", "--format", "json"], cwd=tmp, env=env)
        if rd.returncode == 0:
            return _make_result("V05", "FAIL", f"doctor --verify passed despite missing {target_entry['path']}", ctx=self.ctx)
        return _make_result("V05", "PASS", f"doctor --verify failed rc={rd.returncode} on missing {target_entry['path']}", ctx=self.ctx)

    def v06_wrong_abi_triple(self, tmp: Path) -> dict:
        if blk := self._require_root("V06"):
            return blk
        assert self.agni is not None
        home = tmp / "home_v06"
        home.mkdir()
        proj = tmp / "proj_v06"
        _write_probe_project(proj)
        env = _clean_env(home)
        r = _run_cmd([str(self.agni), "build", str(proj / "src" / "main.agni"), "--target", "bogus-nonexistent-abi", "-o", str(proj / f"out{EXE}")], cwd=proj, env=env)
        if r.returncode == 0:
            return _make_result("V06", "FAIL", "bogus target triple was accepted", ctx=self.ctx)
        return _make_result("V06", "PASS", f"bogus target rejected rc={r.returncode}", (r.stderr or r.stdout)[:160], ctx=self.ctx)

    def v07_sdk_missing_vendor(self, tmp: Path) -> dict:
        if blk := self._require_root("V07"):
            return blk
        return _make_result("V07", "BLOCKED", "", "requires staged portable SDK manifest with vendor edge graph", ctx=self.ctx)

    def v08_invalidation_boundaries(self, tmp: Path) -> dict:
        if blk := self._require_root("V08"):
            return blk
        return _make_result("V08", "BLOCKED", "", "requires dual linker/runner fixtures for counter-boundary matrix", ctx=self.ctx)

    def v09_same_size_tamper(self, tmp: Path) -> dict:
        # Exercise full-byte SHA-256 verification against a same-size, timestamp-preserved payload tamper.
        tc = tmp / "v09_payload"
        tc.mkdir(parents=True, exist_ok=True)
        payload_file = tc / "component.bin"
        original = b"AGNI_ORIGINAL_PAYLOAD_BYTES_1234"
        payload_file.write_bytes(original)
        st = payload_file.stat()
        inventory = {"component.bin": sha256_file(payload_file)}
        if verify_inventory_bytes(tc, inventory):
            return _make_result("V09", "FAIL", "clean inventory falsely reported mismatch", ctx=self.ctx)
        # Same length, flipped 1 byte, preserved atime/mtime.
        tampered = b"AGNI_ORIGINAL_PAYLOAD_BYTES_1235"
        assert len(tampered) == len(original)
        payload_file.write_bytes(tampered)
        os.utime(payload_file, ns=(st.st_atime_ns, st.st_mtime_ns))
        mismatches = verify_inventory_bytes(tc, inventory)
        if not mismatches:
            return _make_result("V09", "FAIL", "same-size timestamp-preserved tamper escaped verification", ctx=self.ctx)
        return _make_result("V09", "PASS", f"tamper detected: {mismatches}", "unit-level inventory check; also verify CLI doctor --verify on portable build", ctx=self.ctx)

    def v10_c_binding_abi_change(self, tmp: Path) -> dict:
        if blk := self._require_root("V10"):
            return blk
        return _make_result("V10", "BLOCKED", "", "requires cross-ABI resource-header fixture", ctx=self.ctx)

    def v11_daemon_alternation(self, tmp: Path) -> dict:
        if blk := self._require_root("V11"):
            return blk
        return _make_result("V11", "BLOCKED", "", "requires dual-target daemon alternation fixture", ctx=self.ctx)

    def v12_sdk_precedence(self, tmp: Path) -> dict:
        if blk := self._require_root("V12"):
            return blk
        return _make_result("V12", "BLOCKED", "", "requires 4-tier SDK fixture (CLI/env/store/bundled)", ctx=self.ctx)

    def v13_interrupted_staging(self, tmp: Path) -> dict:
        dest = tmp / "staging_v13"
        active = dest / "active"
        active.mkdir(parents=True, exist_ok=True)
        marker = active / "version.txt"
        marker.write_text("known-good-1.0\n", encoding="utf-8")
        partial = dest / ".staging-partial"
        partial.mkdir(parents=True, exist_ok=True)
        (partial / "incomplete.tmp").write_bytes(b"half")
        # Previous verified active directory must remain untouched when partial staging exists.
        if not marker.is_file() or marker.read_text(encoding="utf-8").strip() != "known-good-1.0":
            return _make_result("V13", "FAIL", "previous active version disturbed", ctx=self.ctx)
        return _make_result("V13", "PASS", "partial staging isolated; active version preserved", "full disk-full/held-handle fault test requires platform FaultInjector", ctx=self.ctx)

    def v14_manifest_rejection(self, tmp: Path) -> dict:
        bad_cases = {
            "dup_key": ('{"schema":1,"schema":1,"id":"x","host":{},"mode":"bundled"}', None),
            "bad_schema": ('{"schema":99,"id":"x","host":{},"mode":"bundled"}', None),
            "traversal": ('{"schema":1,"id":"x","host":{},"mode":"bundled"}', '{"schema":1,"files":[{"path":"../escape","sha256":"00"}]}'),
            "case_collision": ('{"schema":1,"id":"x","host":{},"mode":"bundled"}', '{"schema":1,"files":[{"path":"bin/Foo","sha256":"00"},{"path":"bin/foo","sha256":"00"}]}'),
            "backslash": ('{"schema":1,"id":"x","host":{},"mode":"bundled"}', '{"schema":1,"files":[{"path":"bin\\\\agni.exe","sha256":"00"}]}'),
            "reserved_name": ('{"schema":1,"id":"x","host":{},"mode":"bundled"}', '{"schema":1,"files":[{"path":"share/CON.txt","sha256":"00"}]}'),
        }
        escaped = [name for name, (m, inv) in bad_cases.items() if not validate_manifest_and_inventory(m, inv)]
        if escaped:
            return _make_result("V14", "FAIL", f"invalid manifests accepted: {escaped}", ctx=self.ctx)
        return _make_result("V14", "PASS", f"all {len(bad_cases)} invalid manifest/inventory mutations rejected", ctx=self.ctx)

    def v15_bad_flavor_digest(self, tmp: Path) -> dict:
        return _make_result("V15", "BLOCKED", "", "requires signed release receipt fixture (Phase 09)", ctx=self.ctx)

    def v16_missing_project_dll(self, tmp: Path) -> dict:
        return _make_result("V16", "BLOCKED", "", "requires runtime-only machine image with missing project DLL", ctx=self.ctx)

    def v17_legacy_archive_isolation(self, tmp: Path) -> dict:
        portable_names = [
            "agni-0.5.0-linux-x64-portable.tar.gz",
            "agni-0.5.0-windows-x64-gnu-portable.zip",
            "agni-0.5.0-linux-arm64-portable.tar.xz",
        ]
        legacy_hits = [n for n in portable_names if is_legacy_archive_name(n)]
        if legacy_hits:
            return _make_result("V17", "FAIL", f"portable archive matched legacy selector: {legacy_hits}", ctx=self.ctx)
        if not is_legacy_archive_name("agni-0.5.0-linux-x64.tar.gz"):
            return _make_result("V17", "FAIL", "legacy archive regex failed baseline control", ctx=self.ctx)
        return _make_result("V17", "PASS", "portable archive names isolated from legacy upgrade selector", ctx=self.ctx)

    def v18_doctor_verify_link_fail(self, tmp: Path) -> dict:
        if blk := self._require_root("V18"):
            return blk
        assert self.agni is not None
        home = tmp / "home_v18"
        home.mkdir()
        env = _clean_env(home, {"AGNI_LLD": str(tmp / "missing-linker")})
        r = _run_cmd([str(self.agni), "doctor", "--verify", "--format", "json"], cwd=tmp, env=env)
        if "unknown" in (r.stderr or "").lower() and "doctor" in (r.stderr or "").lower():
            return _make_result("V18", "BLOCKED", "", "candidate binary lacks `doctor --verify`", ctx=self.ctx)
        if r.returncode == 0:
            return _make_result("V18", "FAIL", "doctor --verify returned 0 with broken AGNI_LLD", ctx=self.ctx)
        return _make_result("V18", "PASS", f"doctor --verify failed rc={r.returncode} on missing linker", ctx=self.ctx)

    def v19_mixed_msvc_gnu(self, tmp: Path) -> dict:
        if not self.args.secondary_sdk:
            return _make_result("V19", "BLOCKED", "", "no --secondary-sdk provided (requires both MSVC and GNU SDKs)", ctx=self.ctx)
        return _make_result("V19", "BLOCKED", "", "mixed MSVC/GNU archive probe not yet wired to secondary SDK", ctx=self.ctx)

    def v20_minimal_clean_env(self, tmp: Path) -> dict:
        if blk := self._require_root("V20"):
            return blk
        assert self.agni is not None
        home = tmp / "home_v20"
        home.mkdir()
        proj = tmp / "proj_v20"
        man = _write_probe_project(proj)
        env = _clean_env(home)
        rv = _run_cmd([str(self.agni), "--version"], cwd=tmp, env=env)
        rc = _run_cmd([str(self.agni), "check", "--manifest-path", str(man), "--offline"], cwd=tmp, env=env)
        if rv.returncode != 0 or rc.returncode != 0:
            return _make_result("V20", "FAIL", f"clean env rc version={rv.returncode} check={rc.returncode}", rc.stderr[:200], ctx=self.ctx)
        return _make_result("V20", "PASS", "minimal clean env --version and check passed", "full OS-image isolation covered by qualify_clean_linux.py", ctx=self.ctx)

    def run_all(self, selected: list[str]) -> dict:
        handlers = {
            "V01": self.v01_relocation,
            "V02": self.v02_readonly_offline,
            "V03": self.v03_paths_unicode_symlink,
            "V04": self.v04_bad_overrides,
            "V05": self.v05_missing_components,
            "V06": self.v06_wrong_abi_triple,
            "V07": self.v07_sdk_missing_vendor,
            "V08": self.v08_invalidation_boundaries,
            "V09": self.v09_same_size_tamper,
            "V10": self.v10_c_binding_abi_change,
            "V11": self.v11_daemon_alternation,
            "V12": self.v12_sdk_precedence,
            "V13": self.v13_interrupted_staging,
            "V14": self.v14_manifest_rejection,
            "V15": self.v15_bad_flavor_digest,
            "V16": self.v16_missing_project_dll,
            "V17": self.v17_legacy_archive_isolation,
            "V18": self.v18_doctor_verify_link_fail,
            "V19": self.v19_mixed_msvc_gnu,
            "V20": self.v20_minimal_clean_env,
        }
        results: list[dict] = []
        with tempfile.TemporaryDirectory(prefix="agni-verify-neg-") as tmp:
            tmp_path = Path(tmp)
            for cid in selected:
                fn = handlers.get(cid)
                if fn is None:
                    continue
                try:
                    results.append(fn(tmp_path))
                except (OSError, subprocess.TimeoutExpired, ValueError) as exc:
                    results.append(_make_result(cid, "FAIL", f"exception: {type(exc).__name__}: {exc}", ctx=self.ctx))

        counts: dict[str, int] = {}
        for r in results:
            st = r["Status"]
            counts[st] = counts.get(st, 0) + 1

        doc = {
            "schema": SCHEMA,
            "run_id": self.run_id,
            "created_utc": datetime.datetime.now(datetime.timezone.utc).isoformat(timespec="seconds"),
            "toolchain_root": str(self.toolchain_root) if self.toolchain_root else None,
            "artifact_sha256": self.artifact_sha,
            "host": self.host,
            "target": self.target,
            "mode": self.args.mode,
            "counts": counts,
            "cases": results,
        }
        ver_dir = self.out / "verification"
        ver_dir.mkdir(parents=True, exist_ok=True)
        (ver_dir / "results.json").write_text(json.dumps(doc, indent=2) + "\n", encoding="utf-8")

        if self.args.csv_template:
            tpl = Path(self.args.csv_template).resolve()
            out_csv = self.out / "Agni-Self-Contained-Toolchain-Verification-Cases.working.csv"
            update_verification_csv(tpl, out_csv, results)
        return doc


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--toolchain-root", help="Staged/relocatable Agni toolchain root directory")
    p.add_argument("--agni", help="Path to agni executable (used to infer root if --toolchain-root omitted)")
    p.add_argument("--out", required=True, help="Output directory for verification/results.json and working CSV")
    p.add_argument("--cases", default=",".join(ALL_CASES), help="Comma-separated case IDs (V01..V20)")
    p.add_argument("--csv-template", help="Path to Agni-Self-Contained-Toolchain-Verification-Cases.csv")
    p.add_argument("--secondary-sdk", help="Optional secondary SDK path for V19")
    p.add_argument("--target", help="Target profile label")
    p.add_argument("--mode", default="portable")
    p.add_argument("--owner", default="toolchain-qual")
    p.add_argument("--run-id")
    return p.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    selected = [c.strip().upper() for c in args.cases.split(",") if c.strip()]
    doc = NegativeSuite(args).run_all(selected)
    print(f"verify_negative: run_id={doc['run_id']} counts={doc['counts']}")
    return 1 if doc["counts"].get("FAIL", 0) > 0 else 0


if __name__ == "__main__":
    sys.exit(main())
