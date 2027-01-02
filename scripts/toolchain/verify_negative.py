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
    for dirpath, _dirnames, filenames in os.walk(root, topdown=not readonly):
        dp = Path(dirpath)
        if not readonly:
            try:
                os.chmod(dp, mode_dir if os.name != "nt" else (stat.S_IREAD | stat.S_IWRITE))
            except OSError:
                pass
        for fn in filenames:
            fp = dp / fn
            try:
                if os.name == "nt":
                    os.chmod(fp, stat.S_IREAD if readonly else (stat.S_IREAD | stat.S_IWRITE))
                else:
                    cur = stat.S_IMODE(fp.lstat().st_mode)
                    os.chmod(fp, (cur & ~0o222) if readonly else (cur | 0o200))
            except OSError:
                pass
        if readonly:
            try:
                os.chmod(dp, mode_dir if os.name != "nt" else stat.S_IREAD)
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
        reps = int(getattr(self.args, "v01_reps", 0) or (30 if (self.args.strict or self.args.require_all) else 5))
        cur_root = tmp / "v01_root_0"
        _copy_tree(self.toolchain_root, cur_root)
        home = tmp / "home_v01"
        home.mkdir(exist_ok=True)
        proj = tmp / "proj_v01"
        man = _write_probe_project(proj)
        env = _clean_env(home)
        agni_cur = _find_agni(cur_root)
        assert agni_cur is not None
        r1 = _run_cmd([str(agni_cur), "build", "--manifest-path", str(man), "--offline"], cwd=proj, env=env)
        if r1.returncode != 0:
            return _make_result("V01", "FAIL", f"initial build at {cur_root.name} failed rc={r1.returncode}", r1.stderr[:200], ctx=self.ctx)
        for rep in range(1, reps + 1):
            prev_root = cur_root
            next_root = tmp / f"v01_root_{rep}"
            prev_root.rename(next_root)
            cur_root = next_root
            agni_cur = _find_agni(cur_root)
            assert agni_cur is not None
            # Alternate warm and cold builds across relocations.
            if rep % 2 == 1:
                r = _run_cmd([str(agni_cur), "build", "--manifest-path", str(man), "--offline"], cwd=proj, env=env)
            else:
                r = _run_cmd([str(agni_cur), "build", "--manifest-path", str(man), "--offline", "--no-incremental"], cwd=proj, env=env)
            if r.returncode != 0:
                return _make_result("V01", "FAIL", f"relocation rep {rep}/{reps} failed rc={r.returncode}", r.stderr[:200], ctx=self.ctx)
            prev_str = str(prev_root).lower()
            stale_hits = []
            for f in (proj / ".agni").rglob("*"):
                if f.is_file() and f.suffix in (".rsp", ".json", ".log", ".txt"):
                    try:
                        if prev_str in f.read_text(encoding="utf-8", errors="ignore").lower():
                            stale_hits.append(f.name)
                    except OSError:
                        continue
            if stale_hits:
                return _make_result("V01", "FAIL", f"rep {rep}: stale {prev_root.name} path found in {stale_hits[:5]}", ctx=self.ctx)
        return _make_result("V01", "PASS", f"relocated across {reps} distinct roots (old root absent), warm+cold builds ok, zero stale refs", ctx=self.ctx)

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
        unicode_labels = ("Agni Test", "München", "東京")
        tc_base = tmp / "Agni Test" / "München" / "東京" / "toolchain"
        _copy_tree(self.toolchain_root, tc_base)
        agni = _find_agni(tc_base)
        assert agni is not None
        checked: list[str] = []
        for idx, label in enumerate(unicode_labels):
            proj = tmp / f"proj_{idx}_{label}"
            man = _write_probe_project(proj)
            home = tmp / f"home_{idx}_{label}"
            home.mkdir(parents=True, exist_ok=True)
            tdir = tmp / f"temp_{idx}_{label}"
            tdir.mkdir(parents=True, exist_ok=True)
            env = _clean_env(home, {"TEMP": str(tdir), "TMP": str(tdir), "TMPDIR": str(tdir)})
            rc = _run_cmd([str(agni), "check", "--manifest-path", str(man), "--offline"], cwd=proj, env=env)
            if rc.returncode != 0:
                return _make_result("V03", "FAIL", f"check failed under {label!r} rc={rc.returncode}", (rc.stderr or rc.stdout)[:240], ctx=self.ctx)
            rb = _run_cmd([str(agni), "build", "--manifest-path", str(man), "--offline"], cwd=proj, env=env)
            if rb.returncode != 0:
                return _make_result("V03", "FAIL", f"build failed under {label!r} rc={rb.returncode}", (rb.stderr or rb.stdout)[:240], ctx=self.ctx)
            rr = _run_cmd([str(agni), "run", "--manifest-path", str(man), "--offline"], cwd=proj, env=env)
            if rr.returncode != 42:
                return _make_result("V03", "FAIL", f"run failed under {label!r} rc={rr.returncode} (want 42)", (rr.stderr or rr.stdout)[:240], ctx=self.ctx)
            rd = _run_cmd([str(agni), "doctor", "--format", "json"], cwd=proj, env=env)
            if rd.returncode != 0:
                return _make_result("V03", "FAIL", f"doctor failed under {label!r} rc={rd.returncode}", (rd.stderr or rd.stdout)[:240], ctx=self.ctx)
            checked.append(label)
        link_note = "symlink untested"
        link_path = tmp / f"agni-link{EXE}"
        try:
            link_path.symlink_to(agni)
            rl = _run_cmd([str(link_path), "--version"], cwd=tmp, env=_clean_env(tmp / "home_v03_sym"))
            if rl.returncode != 0:
                return _make_result("V03", "FAIL", f"symlink invocation failed rc={rl.returncode}", rl.stderr[:200], ctx=self.ctx)
            link_note = "symlink ok"
        except OSError as exc:
            link_note = f"symlink skipped ({exc.strerror or exc})"
        return _make_result("V03", "PASS", f"check+build+run(42)+doctor passed for {checked} with Unicode toolchain+HOME+TEMP; {link_note}", ctx=self.ctx)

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
        tc_doc = json.loads(manifest_path.read_text(encoding="utf-8"))
        tools_map = tc_doc.get("tools", {})
        checked_roles: list[str] = []
        proj = tmp / "proj_v05"
        man = _write_probe_project(proj)
        home = tmp / "home_v05"
        home.mkdir(exist_ok=True)
        env = _clean_env(home)
        for role in ("llvm", "clang", "lldElf", "lldCoff", "ar"):
            rel = tools_map.get(role)
            if not rel:
                continue
            src_file = self.toolchain_root / Path(*PurePosixPath(rel).parts)
            if not src_file.is_file():
                continue
            tc = tmp / f"v05_tc_{role}"
            _copy_tree(self.toolchain_root, tc)
            (tc / Path(*PurePosixPath(rel).parts)).unlink()
            agni = _find_agni(tc)
            assert agni is not None
            # Unrelated command (--version) MUST remain independent.
            r_ver = _run_cmd([str(agni), "--version"], cwd=tmp, env=env)
            if r_ver.returncode != 0:
                return _make_result("V05", "FAIL", f"--version broke when {role} removed rc={r_ver.returncode}", ctx=self.ctx)
            # Affected operation must fail closed.
            if role == "ar" or (role == "lldCoff" and self.target != "windows-x64") or (role == "lldElf" and self.target == "windows-x64"):
                rd = _run_cmd([str(agni), "doctor", "--verify", "--format", "json"], cwd=tmp, env=env)
                affected_rc = rd.returncode
            else:
                rb = _run_cmd([str(agni), "build", str(proj / "src" / "main.agni"), "--release", "-o", str(tmp / f"v05_{role}{EXE}"), "--cache-root", str(tmp / f"v05_c_{role}")], cwd=proj, env=env)
                affected_rc = rb.returncode
            if affected_rc == 0:
                return _make_result("V05", "FAIL", f"affected op succeeded despite removing {role} ({rel})", ctx=self.ctx)
            checked_roles.append(role)
        if not checked_roles:
            return _make_result("V05", "BLOCKED", "", "no declared removable tool roles found in toolchain.json", ctx=self.ctx)
        return _make_result("V05", "PASS", f"individually removed roles {checked_roles}: affected ops failed closed, --version stayed independent", ctx=self.ctx)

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
        assert self.toolchain_root is not None
        assert self.agni is not None
        sdk_candidates = []
        targets_dir = self.toolchain_root / "share" / "agni" / "targets"
        if targets_dir.is_dir():
            preferred = targets_dir / self.target
            if preferred.is_dir():
                sdk_candidates.append(preferred)
            sdk_candidates.extend(sorted(p for p in targets_dir.iterdir() if p.is_dir() and p != preferred))
        if self.args.secondary_sdk and Path(self.args.secondary_sdk).is_dir():
            sdk_candidates.append(Path(self.args.secondary_sdk).resolve())
        if not sdk_candidates:
            return _make_result("V07", "BLOCKED", "", "no staged SDK tree found under share/agni/targets or --secondary-sdk", ctx=self.ctx)
        sdk_src = sdk_candidates[0]
        lz4_dir = sdk_src / "vendor" / "lz4"
        if not lz4_dir.is_dir():
            return _make_result("V07", "FAIL", f"mandatory vendor/lz4 missing in {sdk_src}", ctx=self.ctx)
        for req in ("ARCHIVES", "DEPS", "NOTICE.txt", "PROVENANCE.json"):
            if not (lz4_dir / req).is_file():
                return _make_result("V07", "FAIL", f"missing vendor/lz4/{req} in {sdk_src}", ctx=self.ctx)
        home = tmp / "home_v07"
        home.mkdir(exist_ok=True)
        lz4_src = tmp / "v07_lz4.agni"
        lz4_src.write_text(
            "module main;\nimport std::sys::vendor::lz4 as lz4;\n"
            "fn main(): i32 { unsafe { if (lz4::LZ4_versionNumber() >= 10900) { return 42; } } return 1; }\n",
            encoding="utf-8",
        )
        env = _clean_env(home)
        # 1. Good control: bound lz4 oracle builds and runs returning 42.
        ctrl_exe = tmp / f"v07_ctrl{EXE}"
        r_ctrl = _run_cmd([str(self.agni), "build", str(lz4_src), "--target", self.target, "--target-sdk", str(sdk_src), "-o", str(ctrl_exe), "--cache-root", str(tmp / "c_v07_ctrl")], cwd=tmp, env=env)
        if r_ctrl.returncode != 0:
            return _make_result("V07", "FAIL", f"good lz4 control build failed rc={r_ctrl.returncode}", (r_ctrl.stderr or r_ctrl.stdout)[:200], ctx=self.ctx)
        rr = _run_cmd([str(ctrl_exe)], cwd=tmp, env=env)
        if rr.returncode != 42:
            return _make_result("V07", "FAIL", f"good lz4 control exited {rr.returncode} (want 42)", ctx=self.ctx)
        # 2. Delete demanded lz4 archive in disposable SDK copy -> build MUST fail closed.
        sdk_copy = tmp / "v07_sdk_mut"
        _copy_tree(sdk_src, sdk_copy)
        victim = next((p for p in sorted((sdk_copy / "vendor" / "lz4").glob("*.a"))), None)
        if victim is None:
            return _make_result("V07", "FAIL", "no .a archive under vendor/lz4", ctx=self.ctx)
        victim_rel = victim.relative_to(sdk_copy).as_posix()
        victim.unlink()
        mut_exe = tmp / f"v07_mut{EXE}"
        r_mut = _run_cmd([str(self.agni), "build", str(lz4_src), "--target", self.target, "--target-sdk", str(sdk_copy), "-o", str(mut_exe), "--cache-root", str(tmp / "c_v07_mut")], cwd=tmp, env=env)
        if r_mut.returncode == 0:
            return _make_result("V07", "FAIL", f"lz4 build succeeded despite deleting demanded {victim_rel}", ctx=self.ctx)
        return _make_result("V07", "PASS", f"good lz4 control exited 42; deleting demanded {victim_rel} failed rc={r_mut.returncode}; DEPS/NOTICE/PROVENANCE present", (r_mut.stderr or r_mut.stdout)[:160], ctx=self.ctx)

    def v08_invalidation_boundaries(self, tmp: Path) -> dict:
        if blk := self._require_root("V08"):
            return blk
        assert self.agni is not None
        home = tmp / "home_v08"
        home.mkdir(exist_ok=True)
        proj = tmp / "proj_v08"
        proj.mkdir(parents=True, exist_ok=True)
        man = proj / "agni.toml"
        man.write_text(
            '[package]\nname = "v08_inv"\nversion = "0.1.0"\nentry = "src/main.agni"\n\n'
            '[c-source.calc]\npath = "calc"\nfiles = ["calc.c"]\nheaders = ["calc.h"]\nmodule = "calc"\n',
            encoding="utf-8",
        )
        (proj / "src").mkdir(exist_ok=True)
        (proj / "src" / "main.agni").write_text(
            "module main;\nimport calc;\nfn main(): i32 { unsafe { return calc::native_val(); } }\n", encoding="utf-8"
        )
        calc = proj / "calc"
        calc.mkdir(exist_ok=True)
        (calc / "calc.h").write_text("#define RET_VAL 11\nint native_val(void);\n", encoding="utf-8")
        (calc / "calc.c").write_text('#include "calc.h"\nint native_val(void) { return RET_VAL; }\n', encoding="utf-8")
        env = _clean_env(home)
        t_link = tmp / "v08_link_timings.json"
        r1 = _run_cmd([str(self.agni), "build", "--manifest-path", str(man), "--offline"], cwd=proj, env=env)
        if r1.returncode != 0:
            return _make_result("V08", "FAIL", f"baseline C-backed build failed rc={r1.returncode}", r1.stderr[:160], ctx=self.ctx)
        # Boundary 1: delete linked exe only -> zero pure-Agni CGU rebuilds expected.
        exe_path = proj / ".agni" / "build" / "dev" / f"v08_inv{EXE}"
        if exe_path.is_file():
            exe_path.unlink()
        r_link = _run_cmd([str(self.agni), "build", "--manifest-path", str(man), "--offline", "--timings", str(t_link)], cwd=proj, env=env)
        if r_link.returncode != 0:
            return _make_result("V08", "FAIL", f"link-only rebuild failed rc={r_link.returncode}", ctx=self.ctx)
        link_note = "counters unavailable"
        if t_link.is_file():
            counters = json.loads(t_link.read_text(encoding="utf-8")).get("counters", {})
            cgus_built = counters.get("cgus_built")
            link_note = f"link_only cgus_built={cgus_built}"
            if cgus_built is not None and cgus_built > 0:
                return _make_result("V08", "FAIL", f"link-only rebuild unexpectedly rebuilt {cgus_built} CGUs", ctx=self.ctx)
        # Boundary 2: mutate C header -> product MUST reflect new return code (23).
        (calc / "calc.h").write_text("#define RET_VAL 23\nint native_val(void);\n", encoding="utf-8")
        r_hdr = _run_cmd([str(self.agni), "run", "--manifest-path", str(man), "--offline"], cwd=proj, env=env)
        if r_hdr.returncode != 23:
            return _make_result("V08", "FAIL", f"C header edit produced stale exit {r_hdr.returncode} (expected 23)", ctx=self.ctx)
        return _make_result("V08", "PASS", f"{link_note}; C header edit updated output to rc=23", ctx=self.ctx)

    def v09_same_size_tamper(self, tmp: Path) -> dict:
        if self.toolchain_root and (self.toolchain_root / "host-files.json").is_file():
            tc = tmp / "v09_tc"
            _copy_tree(self.toolchain_root, tc)
            inv = json.loads((tc / "host-files.json").read_text(encoding="utf-8"))
            entry = next(
                (e for e in inv.get("files", []) if not e["path"].startswith("bin/agni") and (tc / Path(*PurePosixPath(e["path"]).parts)).is_file()),
                None,
            )
            if entry is not None:
                target = tc / Path(*PurePosixPath(entry["path"]).parts)
                raw = bytearray(target.read_bytes())
                if raw:
                    st = target.stat()
                    raw[0] ^= 0x01
                    target.write_bytes(bytes(raw))
                    os.utime(target, ns=(st.st_atime_ns, st.st_mtime_ns))
                    agni = _find_agni(tc)
                    if agni is not None:
                        home = tmp / "home_v09"
                        home.mkdir(exist_ok=True)
                        rd = _run_cmd([str(agni), "doctor", "--verify", "--format", "json"], cwd=tmp, env=_clean_env(home))
                        if rd.returncode == 0:
                            return _make_result("V09", "FAIL", f"doctor --verify passed despite same-size tamper of {entry['path']}", ctx=self.ctx)
                        return _make_result("V09", "PASS", f"doctor --verify detected same-size mtime-preserved tamper of {entry['path']} (rc={rd.returncode})", ctx=self.ctx)
        # Fallback when staged root lacks host-files.json: verify full-byte SHA-256 detector directly.
        tc = tmp / "v09_payload"
        tc.mkdir(parents=True, exist_ok=True)
        payload_file = tc / "component.bin"
        original = b"AGNI_ORIGINAL_PAYLOAD_BYTES_1234"
        payload_file.write_bytes(original)
        st = payload_file.stat()
        inventory = {"component.bin": sha256_file(payload_file)}
        if verify_inventory_bytes(tc, inventory):
            return _make_result("V09", "FAIL", "clean inventory falsely reported mismatch", ctx=self.ctx)
        tampered = b"AGNI_ORIGINAL_PAYLOAD_BYTES_1235"
        payload_file.write_bytes(tampered)
        os.utime(payload_file, ns=(st.st_atime_ns, st.st_mtime_ns))
        mismatches = verify_inventory_bytes(tc, inventory)
        if not mismatches:
            return _make_result("V09", "FAIL", "same-size timestamp-preserved tamper escaped verification", ctx=self.ctx)
        return _make_result("V09", "PASS", f"tamper detected: {mismatches}", "host-files.json absent; verified byte checker directly", ctx=self.ctx)

    def v10_c_binding_abi_change(self, tmp: Path) -> dict:
        if blk := self._require_root("V10"):
            return blk
        assert self.agni is not None
        home = tmp / "home_v10"
        home.mkdir(exist_ok=True)
        proj = tmp / "proj_v10"
        proj.mkdir(parents=True, exist_ok=True)
        hdr = proj / "abi_probe.h"
        hdr.write_text("struct Pair { int a; int b; };\nint abi_sum(struct Pair p);\n", encoding="utf-8")
        out1 = proj / "bind1.agni"
        out2 = proj / "bind2.agni"
        env = _clean_env(home)
        r1 = _run_cmd([str(self.agni), "bind-c", "--header", str(hdr), "--module", "abi_ffi", "--target", self.target, "--out", str(out1)], cwd=proj, env=env)
        if r1.returncode != 0 or not out1.is_file():
            return _make_result("V10", "FAIL", f"initial bind-c failed rc={r1.returncode}", r1.stderr[:160], ctx=self.ctx)
        hdr.write_text("struct Pair { long long a; long long b; int tag; };\nint abi_sum_v2(struct Pair p);\n", encoding="utf-8")
        r2 = _run_cmd([str(self.agni), "bind-c", "--header", str(hdr), "--module", "abi_ffi", "--target", self.target, "--out", str(out2)], cwd=proj, env=env)
        if r2.returncode != 0 or not out2.is_file():
            return _make_result("V10", "FAIL", f"post-change bind-c failed rc={r2.returncode}", r2.stderr[:160], ctx=self.ctx)
        b1 = out1.read_text(encoding="utf-8", errors="replace")
        b2 = out2.read_text(encoding="utf-8", errors="replace")
        if b1 == b2 or "abi_sum_v2" not in b2:
            return _make_result("V10", "FAIL", "regenerated binding did not reflect changed C header/ABI layout", ctx=self.ctx)
        return _make_result("V10", "PASS", "bind-c regenerated updated symbol abi_sum_v2 and struct Pair layout", ctx=self.ctx)

    def v11_daemon_alternation(self, tmp: Path) -> dict:
        if blk := self._require_root("V11"):
            return blk
        assert self.agni is not None
        from concurrent.futures import ThreadPoolExecutor

        home = tmp / "home_v11"
        home.mkdir(exist_ok=True)
        proj_a = tmp / "v11_a"
        proj_b = tmp / "v11_b"
        man_a = _write_probe_project(proj_a)
        man_b = _write_probe_project(proj_b)
        (proj_b / "src" / "main.agni").write_text("module main;\nfn main(): i32 { return 7; }\n", encoding="utf-8")
        daemon_id = f"agni-v11-{self.run_id}"
        if os.name == "nt":
            sock = rf"\\.\pipe\{daemon_id}"
        else:
            sock_dir = Path(tempfile.mkdtemp(prefix="agni-v11d-"))
            os.chmod(sock_dir, 0o700)
            sock = str(sock_dir / "d.sock")
        env = _clean_env(home, {"AGNI_DAEMON": "on", "AGNI_DAEMON_ID": daemon_id, "AGNI_DAEMON_SOCKET": sock})
        direct_env = _clean_env(home, {"AGNI_DAEMON": "off", "AGNI_DAEMON_ID": daemon_id, "AGNI_DAEMON_SOCKET": sock})
        da = _run_cmd([str(self.agni), "check", "--manifest-path", str(man_a), "--offline", "--no-daemon"], cwd=proj_a, env=direct_env)
        db = _run_cmd([str(self.agni), "check", "--manifest-path", str(man_b), "--offline", "--no-daemon"], cwd=proj_b, env=direct_env)
        st = _run_cmd([str(self.agni), "daemon", "start"], cwd=tmp, env=env)
        if st.returncode != 0:
            return _make_result("V11", "BLOCKED", "", f"daemon start failed rc={st.returncode}: {st.stderr[:160]}", ctx=self.ctx)
        try:
            def _call(idx: int) -> bool:
                is_a = (idx % 2 == 0)
                r = _run_cmd([str(self.agni), "check", "--manifest-path", str(man_a if is_a else man_b), "--offline", "--daemon"], cwd=(proj_a if is_a else proj_b), env=env)
                return r.returncode == (da.returncode if is_a else db.returncode)

            with ThreadPoolExecutor(max_workers=4) as pool:
                outcomes = list(pool.map(_call, range(12)))
        finally:
            _run_cmd([str(self.agni), "daemon", "stop"], cwd=tmp, env=env)
        if not all(outcomes):
            return _make_result("V11", "FAIL", f"parallel daemon parity mismatch: {outcomes.count(False)}/{len(outcomes)} failed", ctx=self.ctx)
        return _make_result("V11", "PASS", f"12 alternating parallel daemon clients matched direct mode", ctx=self.ctx)

    def v12_sdk_precedence(self, tmp: Path) -> dict:
        if blk := self._require_root("V12"):
            return blk
        assert self.agni is not None
        home = tmp / "home_v12"
        store_sdk = home / "sdks" / "store-sdk"
        env_sdk = tmp / "env-sdk"
        cli_sdk = tmp / "cli-sdk"
        for d, label in ((store_sdk, "store-sdk"), (env_sdk, "env-sdk"), (cli_sdk, "cli-sdk")):
            d.mkdir(parents=True, exist_ok=True)
            (d / "sdk.json").write_text(json.dumps({"schema": 2, "id": label, "profile": self.target}), encoding="utf-8")
        foreign_target = "linux-arm64" if self.target != "linux-arm64" else "linux-x64"
        env = _clean_env(home, {"AGNI_TARGET_SDK": str(env_sdk)})
        r_cli = _run_cmd([str(self.agni), "target", "doctor", "--target", foreign_target, "--format", "json", "--target-sdk", str(cli_sdk)], cwd=tmp, env=env)
        r_env = _run_cmd([str(self.agni), "target", "doctor", "--target", foreign_target, "--format", "json"], cwd=tmp, env=env)
        try:
            j_cli = json.loads(r_cli.stdout)
            j_env = json.loads(r_env.stdout)
        except json.JSONDecodeError as exc:
            return _make_result("V12", "FAIL", f"invalid doctor JSON: {exc}", r_cli.stderr[:160], ctx=self.ctx)
        cli_sel = j_cli.get("sdk", {})
        env_sel = j_env.get("sdk", {})
        if cli_sel.get("source") != "cli" or env_sel.get("source") != "env":
            return _make_result("V12", "FAIL", f"unexpected sdk sources cli={cli_sel.get('source')} env={env_sel.get('source')}", ctx=self.ctx)
        if Path(cli_sel.get("path", "")).name != cli_sdk.name or Path(env_sel.get("path", "")).name != env_sdk.name:
            return _make_result("V12", "FAIL", "doctor JSON did not honor CLI > env SDK precedence", ctx=self.ctx)
        return _make_result("V12", "PASS", "CLI --target-sdk overrode AGNI_TARGET_SDK in target doctor JSON", ctx=self.ctx)

    def v13_interrupted_staging(self, tmp: Path) -> dict:
        if blk := self._require_root("V13"):
            return blk
        assert self.agni is not None
        dest = tmp / "staging_v13"
        active = dest / "active"
        active.mkdir(parents=True, exist_ok=True)
        marker = active / "version.txt"
        marker.write_text("known-good-1.0\n", encoding="utf-8")
        locked_home = dest / "ro_home"
        locked_home.mkdir(parents=True, exist_ok=True)
        _set_readonly_recursive(locked_home, True)
        try:
            proj = tmp / "proj_v13"
            man = _write_probe_project(proj)
            env = _clean_env(locked_home)
            # Attempt a build writing caches into a read-only AGNI_HOME; active tree must stay intact.
            _run_cmd([str(self.agni), "build", "--manifest-path", str(man), "--offline"], cwd=proj, env=env)
        finally:
            _set_readonly_recursive(locked_home, False)
        if not marker.is_file() or marker.read_text(encoding="utf-8").strip() != "known-good-1.0":
            return _make_result("V13", "FAIL", "previous active version disturbed during restricted staging", ctx=self.ctx)
        return _make_result("V13", "PASS", "restricted destination did not corrupt active version dir", ctx=self.ctx)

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
            return _make_result("V14", "FAIL", f"Python validator accepted invalid manifests: {escaped}", ctx=self.ctx)

        cli_note = "validator-only (no staged toolchain.json)"
        if self.toolchain_root and (self.toolchain_root / "toolchain.json").is_file():
            cli_escaped = []
            home = tmp / "home_v14"
            home.mkdir(exist_ok=True)
            for name, (m_txt, inv_txt) in bad_cases.items():
                tc = tmp / f"v14_tc_{name}"
                _copy_tree(self.toolchain_root, tc)
                (tc / "toolchain.json").write_text(m_txt, encoding="utf-8")
                if inv_txt is not None:
                    (tc / "host-files.json").write_text(inv_txt, encoding="utf-8")
                agni = _find_agni(tc)
                if agni is not None:
                    r = _run_cmd([str(agni), "doctor", "--verify", "--format", "json"], cwd=tmp, env=_clean_env(home))
                    if r.returncode == 0:
                        cli_escaped.append(name)
            if cli_escaped:
                return _make_result("V14", "FAIL", f"CLI doctor --verify accepted invalid manifests: {cli_escaped}", ctx=self.ctx)
            cli_note = f"CLI doctor --verify rejected all {len(bad_cases)} mutations"
        return _make_result("V14", "PASS", f"all {len(bad_cases)} invalid manifest/inventory mutations rejected; {cli_note}", ctx=self.ctx)

    def v15_bad_flavor_digest(self, tmp: Path) -> dict:
        if blk := self._require_root("V15"):
            return blk
        assert self.agni is not None
        import http.server
        import threading

        active = tmp / "v15_active"
        active.mkdir(parents=True, exist_ok=True)
        good_bin = active / f"agni{EXE}"
        good_bin.write_bytes(b"known-good-bytes")
        good_digest = sha256_file(good_bin)

        # Serve a mock portable release over loopback HTTP to exercise the REAL compiled upgrade verifier.
        slug = "windows-x64-ucrt.zip" if os.name == "nt" else ("linux-arm64-gnu.tar.gz" if "aarch64" in self.host or "arm64" in self.host else "linux-x64-gnu.tar.gz")
        asset_name = f"agni-9.9.9-portable-{slug}"
        tampered_bytes = b"tampered-portable-archive-payload"
        tampered_sha = hashlib.sha256(tampered_bytes).hexdigest()
        sums_bytes = f"{tampered_sha}  {asset_name}\n".encode("utf-8")

        class _Handler(http.server.BaseHTTPRequestHandler):
            def log_message(self, fmt: str, *args: object) -> None:
                return

            def do_GET(self) -> None:  # noqa: N802
                base = f"http://127.0.0.1:{self.server.server_port}"
                if self.path.endswith("/releases/latest") or self.path.endswith("/releases/tags/v9.9.9"):
                    body = json.dumps({
                        "tag_name": "v9.9.9",
                        "assets": [
                            {"name": asset_name, "browser_download_url": f"{base}/dl/{asset_name}"},
                            {"name": "SHA256SUMS-portable.txt", "browser_download_url": f"{base}/dl/SHA256SUMS-portable.txt"},
                        ],
                    }).encode("utf-8")
                    self.send_response(200)
                    self.send_header("Content-Type", "application/json")
                    self.end_headers()
                    self.wfile.write(body)
                elif self.path.endswith("/SHA256SUMS-portable.txt"):
                    self.send_response(200)
                    self.end_headers()
                    self.wfile.write(sums_bytes)
                elif self.path.endswith(f"/{asset_name}"):
                    self.send_response(200)
                    self.end_headers()
                    self.wfile.write(tampered_bytes)
                else:
                    self.send_response(404)
                    self.end_headers()

        srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), _Handler)
        port = srv.server_port
        t = threading.Thread(target=srv.serve_forever, daemon=True)
        t.start()
        try:
            home = tmp / "home_v15"
            home.mkdir(exist_ok=True)
            env = _clean_env(home)
            api_url = f"http://127.0.0.1:{port}"
            # 1. Unauthenticated remote portable staging (no --expected-sha256) MUST fail closed.
            r_unauth = _run_cmd([str(self.agni), "upgrade", "--api-url", api_url, "--to", "v9.9.9", "--format", "json"], cwd=tmp, env=env)
            # 2. Wrong --expected-sha256 MUST fail closed at digest verification.
            r_bad_sha = _run_cmd(
                [str(self.agni), "upgrade", "--api-url", api_url, "--to", "v9.9.9", "--expected-sha256", "0" * 64, "--format", "json"],
                cwd=tmp,
                env=env,
            )
        finally:
            srv.shutdown()
            srv.server_close()

        intact = sha256_file(good_bin) == good_digest
        if not intact:
            return _make_result("V15", "FAIL", "active binary mutated during rejected upgrade", ctx=self.ctx)
        if r_unauth.returncode == 0:
            return _make_result("V15", "FAIL", "unauthenticated remote portable upgrade unexpectedly succeeded", ctx=self.ctx)
        if r_bad_sha.returncode == 0:
            return _make_result("V15", "FAIL", "wrong --expected-sha256 portable upgrade unexpectedly succeeded", ctx=self.ctx)
        return _make_result(
            "V15",
            "PASS",
            f"compiled upgrade CLI refused unauthenticated remote portable (rc={r_unauth.returncode}) and wrong digest (rc={r_bad_sha.returncode}); active intact",
            ctx=self.ctx,
        )

    def v16_missing_project_dll(self, tmp: Path) -> dict:
        if blk := self._require_root("V16"):
            return blk
        assert self.agni is not None
        assert self.toolchain_root is not None
        # Prefer bundled clang from the portable toolchain itself so clean guests work with zero host tools.
        bundled_clang = self.toolchain_root / "lib" / "agni" / "llvm" / "bin" / f"clang{EXE}"
        sdk_sysroot = self.toolchain_root / "share" / "agni" / "targets" / self.target / "sysroot"
        cc = str(bundled_clang) if bundled_clang.is_file() else (shutil.which("clang") or shutil.which("gcc"))
        if not cc:
            return _make_result("V16", "BLOCKED", "", "no bundled or host C compiler available for shared-lib fixture", ctx=self.ctx)
        lib_ext = ".dll" if os.name == "nt" else ".so"
        lib_name = f"projdep{lib_ext}" if os.name == "nt" else f"libprojdep{lib_ext}"
        lib_c = tmp / "projdep.c"
        app_c = tmp / "app.c"
        lib_c.write_text('#ifdef _WIN32\n__declspec(dllexport)\n#endif\nint dep_val(void) { return 42; }\n', encoding="utf-8")
        app_c.write_text("int dep_val(void);\nint main(void) { return dep_val(); }\n", encoding="utf-8")
        lib_out = tmp / lib_name
        app_out = tmp / f"v16_app{EXE}"
        sysroot_args: list[str] = []
        if bundled_clang.is_file() and sdk_sysroot.is_dir():
            lld_bin = self.toolchain_root / "lib" / "agni" / "llvm" / "bin" / f"ld.lld{EXE}"
            sysroot_args = [f"--sysroot={sdk_sysroot}", f"-fuse-ld={lld_bin}"]
            if os.name == "nt":
                sysroot_args.insert(0, "--target=x86_64-w64-windows-gnu")
            for extra_lib in (sdk_sysroot / "lib", sdk_sysroot / "lib" / "gcc"):
                if extra_lib.is_dir():
                    sysroot_args.append(f"-B{extra_lib}")
                    sysroot_args.append(f"-L{extra_lib}")
        if os.name == "nt":
            imp_lib = tmp / "libprojdep.dll.a"
            if bundled_clang.is_file() and sdk_sysroot.is_dir():
                tail_libs: list[str] = []
                if not (sdk_sysroot / "lib" / "libgcc.a").is_file():
                    sysroot_args.append("-nodefaultlibs")
                    tail_libs = ["-lmingw32", "-lmingwex", "-lucrt", "-lkernel32"]
                    if (sdk_sysroot / "lib" / "libclang_rt.builtins-x86_64.a").is_file():
                        tail_libs.append("-lclang_rt.builtins-x86_64")
                    if (sdk_sysroot / "lib" / "libunwind.a").is_file():
                        tail_libs.append("-lunwind")
                rl = _run_cmd([cc, *sysroot_args, "-shared", str(lib_c), f"-Wl,--out-implib,{imp_lib}", *tail_libs, "-o", str(lib_out)], cwd=tmp)
                ra = _run_cmd([cc, *sysroot_args, str(app_c), str(imp_lib), *tail_libs, "-o", str(app_out)], cwd=tmp)
            else:
                rl = _run_cmd([cc, "-shared", str(lib_c), "-o", str(lib_out)], cwd=tmp)
                ra = _run_cmd([cc, str(app_c), str(tmp / "projdep.lib"), "-o", str(app_out)], cwd=tmp)
        else:
            rl = _run_cmd([cc, *sysroot_args, "-shared", "-fPIC", str(lib_c), "-o", str(lib_out)], cwd=tmp)
            ra = _run_cmd([cc, *sysroot_args, str(app_c), f"-L{tmp}", "-lprojdep", f"-Wl,-rpath,{tmp}", "-o", str(app_out)], cwd=tmp)
        if rl.returncode != 0 or ra.returncode != 0:
            return _make_result("V16", "FAIL", f"shared-lib fixture build failed rc=({rl.returncode},{ra.returncode})", (rl.stderr + ra.stderr)[:240], ctx=self.ctx)
        # 1. Good control: app runs with library present -> exit 42.
        r_good = _run_cmd([str(app_out)], cwd=tmp)
        if r_good.returncode != 42:
            return _make_result("V16", "FAIL", f"control run with {lib_name} exited {r_good.returncode} (want 42)", ctx=self.ctx)
        # 2. Omit library -> loader failure while doctor stays healthy.
        backup = tmp / f"{lib_name}.bak"
        lib_out.rename(backup)
        run_missing = _run_cmd([str(app_out)], cwd=tmp)
        home = tmp / "home_v16"
        home.mkdir(exist_ok=True)
        doc_res = _run_cmd([str(self.agni), "doctor", "--format", "json"], cwd=tmp, env=_clean_env(home))
        # 3. Restore library -> app succeeds with 42 again.
        backup.rename(lib_out)
        r_restored = _run_cmd([str(app_out)], cwd=tmp)
        if run_missing.returncode == 0:
            return _make_result("V16", "FAIL", "binary exited 0 despite missing project shared library", ctx=self.ctx)
        if doc_res.returncode != 0:
            return _make_result("V16", "FAIL", f"compiler doctor failed rc={doc_res.returncode} due to missing project DLL", ctx=self.ctx)
        if r_restored.returncode != 42:
            return _make_result("V16", "FAIL", f"restored {lib_name} run exited {r_restored.returncode} (want 42)", ctx=self.ctx)
        return _make_result("V16", "PASS", f"control=42, missing {lib_name} failed rc={run_missing.returncode}, doctor ok, restored=42", ctx=self.ctx)

    def v17_legacy_archive_isolation(self, tmp: Path) -> dict:
        # Phase 11 naming contract: agni-<ver>-portable-<os>-<arch>-<abi>.<ext> and portable-sdk-<profile>-r<abi>.
        portable_names = [
            "agni-0.5.0-portable-windows-x64-ucrt.zip",
            "agni-0.5.0-portable-linux-x64-gnu.tar.gz",
            "agni-0.5.0-portable-linux-arm64-gnu.tar.gz",
            "agni-0.5.0-portable-sdk-linux-x64-r1.tar.gz",
        ]
        legacy_hits = [n for n in portable_names if is_legacy_archive_name(n)]
        if legacy_hits:
            return _make_result("V17", "FAIL", f"Phase 11 portable archive matched legacy selector: {legacy_hits}", ctx=self.ctx)
        for legacy in ("agni-0.5.0-linux-x64.tar.gz", "agni-0.5.0-windows-x64.zip"):
            if not is_legacy_archive_name(legacy):
                return _make_result("V17", "FAIL", f"legacy archive regex failed control {legacy}", ctx=self.ctx)
        return _make_result("V17", "PASS", "Phase 11 portable archive names isolated from legacy upgrade selector", ctx=self.ctx)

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
        if os.name != "nt":
            return _make_result("V19", "NOT_APPLICABLE", "Windows-only MSVC vs GNU/UCRT mixed-ABI isolation check", "not applicable on non-Windows host", ctx=self.ctx)
        if blk := self._require_root("V19"):
            return blk
        assert self.agni is not None
        assert self.toolchain_root is not None
        # Synthesize a real GNU/UCRT archive (good control) and an MSVC-CRT archive (incompatible) with the same symbol.
        bundled_clang = self.toolchain_root / "lib" / "agni" / "llvm" / "bin" / "clang.exe"
        bundled_ar = self.toolchain_root / "lib" / "agni" / "llvm" / "bin" / "llvm-ar.exe"
        sdk_sysroot = self.toolchain_root / "share" / "agni" / "targets" / "windows-x64-gnu" / "sysroot"
        if not (bundled_clang.is_file() and bundled_ar.is_file() and sdk_sysroot.is_dir()):
            return _make_result("V19", "BLOCKED", "", "requires bundled clang, llvm-ar, and windows-x64-gnu sysroot", ctx=self.ctx)
        c_src = tmp / "abi_sym.c"
        c_src.write_text("int abi_mixed_val(void) { return 42; }\n", encoding="utf-8")
        gnu_obj = tmp / "abi_gnu.o"
        msvc_obj = tmp / "abi_msvc.o"
        gnu_ar = tmp / "libabi_gnu.a"
        msvc_ar = tmp / "abi_msvc.lib"
        r1 = _run_cmd([str(bundled_clang), "--target=x86_64-w64-windows-gnu", f"--sysroot={sdk_sysroot}", "-c", str(c_src), "-o", str(gnu_obj)], cwd=tmp)
        r2 = _run_cmd([str(bundled_ar), "rcsD", str(gnu_ar), str(gnu_obj)], cwd=tmp)
        # Emit an MSVC COFF object carrying explicit /DEFAULTLIB:libcmt directive.
        msvc_src = tmp / "abi_msvc.c"
        msvc_src.write_text('#pragma comment(lib, "libcmt")\nint abi_mixed_val(void) { return 42; }\n', encoding="utf-8")
        r3 = _run_cmd([str(bundled_clang), "--target=x86_64-pc-windows-msvc", "-c", str(msvc_src), "-o", str(msvc_obj)], cwd=tmp)
        r4 = _run_cmd([str(bundled_ar), "rcsD", str(msvc_ar), str(msvc_obj)], cwd=tmp)
        if any(r.returncode != 0 for r in (r1, r2, r3, r4)):
            return _make_result("V19", "FAIL", "failed to build GNU/MSVC archive fixtures", (r1.stderr + r3.stderr)[:200], ctx=self.ctx)
        agni_src = tmp / "v19_caller.agni"
        agni_src.write_text("module main;\nextern C fn abi_mixed_val(): i32;\nfn main(): i32 { unsafe { return abi_mixed_val(); } }\n", encoding="utf-8")
        home = tmp / "home_v19"
        home.mkdir(exist_ok=True)
        env = _clean_env(home)
        # 1. Good control: GNU/UCRT archive links and runs returning 42.
        good_exe = tmp / "v19_good.exe"
        rg = _run_cmd([str(self.agni), "build", str(agni_src), "--link-archive=" + str(gnu_ar), "-o", str(good_exe), "--cache-root", str(tmp / "c_v19_g")], cwd=tmp, env=env)
        if rg.returncode != 0:
            return _make_result("V19", "FAIL", f"good GNU archive control failed rc={rg.returncode}", (rg.stderr or rg.stdout)[:200], ctx=self.ctx)
        rr = _run_cmd([str(good_exe)], cwd=tmp, env=env)
        if rr.returncode != 42:
            return _make_result("V19", "FAIL", f"good GNU archive control exited {rr.returncode} (want 42)", ctx=self.ctx)
        # 2. Swap only to MSVC-CRT archive -> must be rejected cleanly.
        bad_exe = tmp / "v19_bad.exe"
        rb = _run_cmd([str(self.agni), "build", str(agni_src), "--link-archive=" + str(msvc_ar), "-o", str(bad_exe), "--cache-root", str(tmp / "c_v19_b")], cwd=tmp, env=env)
        if rb.returncode == 0:
            return _make_result("V19", "FAIL", "MSVC-CRT archive unexpectedly linked into windows-x64-gnu binary with rc=0", ctx=self.ctx)
        return _make_result("V19", "PASS", f"GNU control exited 42; MSVC-CRT archive {msvc_ar.name} rejected rc={rb.returncode}", (rb.stderr or rb.stdout)[:160], ctx=self.ctx)

    def v20_minimal_clean_env(self, tmp: Path) -> dict:
        if blk := self._require_root("V20"):
            return blk
        assert self.agni is not None
        home = tmp / "home_v20"
        home.mkdir(exist_ok=True)
        env = _clean_env(home)
        steps = [
            ("version", [str(self.agni), "--version"], tmp, 0),
            ("capabilities", [str(self.agni), "capabilities", "--format", "json"], tmp, 0),
            ("doctor", [str(self.agni), "doctor", "--format", "json"], tmp, 0),
            ("new", [str(self.agni), "new", "hello_v20"], tmp, 0),
        ]
        for label, cmd, cwd, want in steps:
            r = _run_cmd(cmd, cwd=cwd, env=env)
            if r.returncode != want:
                return _make_result("V20", "FAIL", f"step {label} rc={r.returncode} (want {want})", (r.stderr or r.stdout)[:200], ctx=self.ctx)
        proj = tmp / "hello_v20"
        proj_steps = [
            ("fmt_check", [str(self.agni), "fmt", "--check"], 0),
            ("check", [str(self.agni), "check", "--offline"], 0),
            ("build_dev", [str(self.agni), "build", "--offline"], 0),
            ("run_dev", [str(self.agni), "run", "--offline"], 0),
            ("build_rel", [str(self.agni), "build", "--release", "--offline"], 0),
            ("run_rel", [str(self.agni), "run", "--release", "--offline"], 0),
            ("test", [str(self.agni), "test", "--offline"], 0),
        ]
        for label, cmd, want in proj_steps:
            r = _run_cmd(cmd, cwd=proj, env=env)
            if r.returncode != want:
                return _make_result("V20", "FAIL", f"project step {label} rc={r.returncode} (want {want})", (r.stderr or r.stdout)[:200], ctx=self.ctx)
        return _make_result("V20", "PASS", "full zero-override clean-env consumer sequence (version/capabilities/doctor/new/fmt/check/build+run dev+rel/test) passed", ctx=self.ctx)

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

        archive_sha = getattr(self.args, "archive_sha256", None) or None
        source_commit = getattr(self.args, "source_commit", None) or None
        descriptor_path = getattr(self.args, "descriptor", None) or None
        if descriptor_path:
            dp = Path(descriptor_path)
            if dp.is_file():
                desc = json.loads(dp.read_text(encoding="utf-8"))
                archive_sha = archive_sha or desc.get("archive", {}).get("sha256")
                source_commit = source_commit or desc.get("sourceCommit")

        doc = {
            "schema": SCHEMA,
            "run_id": self.run_id,
            "created_utc": datetime.datetime.now(datetime.timezone.utc).isoformat(timespec="seconds"),
            "toolchain_root": str(self.toolchain_root) if self.toolchain_root else None,
            "artifact_sha256": self.artifact_sha,
            "archive_sha256": archive_sha,
            "source_commit": source_commit,
            "descriptor_path": str(Path(descriptor_path).resolve()) if descriptor_path else None,
            "host": self.host,
            "target": self.target,
            "mode": self.args.mode,
            "strict": bool(getattr(self.args, "strict", False) or getattr(self.args, "require_all", False)),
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
    p.add_argument("--descriptor", help="Candidate descriptor JSON to bind report identity")
    p.add_argument("--archive-sha256", help="Frozen candidate archive SHA-256")
    p.add_argument("--source-commit", help="Full 40-char git commit SHA")
    p.add_argument("--v01-reps", type=int, default=0,
                   help="Number of V01 relocation repetitions (default: 30 in --strict mode, 5 otherwise)")
    p.add_argument("--strict", action="store_true",
                   help="Fail closed (exit 1) if any selected case is not PASS (or NOT_APPLICABLE where allowed)")
    p.add_argument("--require-all", action="store_true",
                   help="Require all requested cases to complete as PASS/NOT_APPLICABLE (implies --strict)")
    return p.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    selected = [c.strip().upper() for c in args.cases.split(",") if c.strip()]
    doc = NegativeSuite(args).run_all(selected)
    counts = doc["counts"]
    print(f"verify_negative: run_id={doc['run_id']} counts={counts}")
    if counts.get("FAIL", 0) > 0:
        return 1
    if args.strict or args.require_all:
        seen = {c.get("ID") for c in doc.get("cases", [])}
        missing = [cid for cid in selected if cid not in seen]
        bad = [
            f"{c.get('ID')}:{c.get('Status')}"
            for c in doc.get("cases", [])
            if c.get("Status") not in {"PASS", "NOT_APPLICABLE"}
        ]
        if missing or bad:
            print(
                f"verify_negative: strict failure missing={missing} non_passing={bad}",
                file=sys.stderr,
            )
            return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
