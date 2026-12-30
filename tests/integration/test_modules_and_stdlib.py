"""Modules, import hygiene, export index, decl-only std loading, contract cards, data formats, embed, and ergonomics corpus suite."""

from __future__ import annotations

import os
from pathlib import Path
import sys
import tempfile
import unittest

_AGNI_REPO_ROOT = Path(__file__).resolve().parents[2]
_AGNI_TESTS_DIR = _AGNI_REPO_ROOT / "tests"
_AGNI_SCRIPTS_DIR = _AGNI_REPO_ROOT / "scripts"
REPO_ROOT = _AGNI_REPO_ROOT
TESTS_DIR = _AGNI_TESTS_DIR
SCRIPTS_DIR = _AGNI_SCRIPTS_DIR
for _p in (str(_AGNI_TESTS_DIR), str(_AGNI_SCRIPTS_DIR)):
    if _p not in sys.path:
        sys.path.insert(0, _p)

import ctest_shard  # noqa: E402
from support.agni_harness import find_compiler  # noqa: E402

_COMPILER_OVERRIDE: Path | None = None
_WORK_ROOT: Path | None = None
_TEMP_WORK: tempfile.TemporaryDirectory | None = None


def _init_cli_args() -> list[str]:
    global _COMPILER_OVERRIDE, _WORK_ROOT
    args = list(sys.argv[1:])
    if args and not args[0].startswith("-") and Path(args[0]).is_file():
        _COMPILER_OVERRIDE = Path(args.pop(0)).resolve()
    if args and not args[0].startswith("-") and ("/" in args[0] or "\\" in args[0] or ("." not in args[0] and not args[0][:1].isupper())):
        _WORK_ROOT = Path(args.pop(0)).resolve()
        _WORK_ROOT.mkdir(parents=True, exist_ok=True)
    return args


def get_compiler() -> Path:
    return find_compiler(_COMPILER_OVERRIDE)


def get_work_dir() -> Path:
    global _WORK_ROOT, _TEMP_WORK
    if _WORK_ROOT is not None:
        _WORK_ROOT.mkdir(parents=True, exist_ok=True)
        return _WORK_ROOT
    _TEMP_WORK = tempfile.TemporaryDirectory(prefix="agni-integration-")
    _WORK_ROOT = Path(_TEMP_WORK.name).resolve()
    return _WORK_ROOT


_REMAINING_ARGV = _init_cli_args()
AGNI = COMPILER = TOOL = AGNI_BIN = AGNI_EXE = get_compiler()
WORK = WORK_DIR = WORK_ROOT = OUT = get_work_dir()

def _section_import_hygiene() -> list[tuple[str, type[unittest.TestCase]]]:
    """L5.1a std import hygiene tests: leaf imports, kdf split, uuid closure <= 25, and compiler lint."""

    import json
    import os
    import pathlib
    import re
    import subprocess
    import sys
    import tempfile
    import unittest

    ROOT = _AGNI_REPO_ROOT
    STDLIB_ROOT = ROOT / "stdlib"
    STD_DIR = STDLIB_ROOT / "std"


    def find_agni() -> pathlib.Path:
        exe = "agni.exe" if os.name == "nt" else "agni"
        if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
            arg_path = pathlib.Path(sys.argv[1])
            if arg_path.is_file():
                str(get_compiler())
                return arg_path.resolve()
        if selected := os.environ.get("AGNI_CLI"):
            return pathlib.Path(selected).resolve()
        candidates = [
            ROOT / "build-release" / exe,
            ROOT / "build-debug" / exe,
            ROOT / "build" / exe,
        ]
        for cand in candidates:
            if cand.is_file():
                return cand
        raise RuntimeError(f"cannot locate {exe} under {candidates}")


    CLI = get_compiler()
    MOD_RE = re.compile(r"^module\s+([a-zA-Z0-9_:]+)\s*;", re.M)
    IMP_RE = re.compile(r"^(pub\s+)?import\s+([a-zA-Z0-9_:]+)(?:\s+as\s+[a-zA-Z0-9_]+)?\s*;")


    def scan_stdlib_facades() -> tuple[dict[str, pathlib.Path], set[str], list[tuple[str, str]]]:
        mod_to_file: dict[str, pathlib.Path] = {}
        file_imps: dict[str, tuple[pathlib.Path, list[tuple[bool, str]]]] = {}
        facades: set[str] = set()

        for path in sorted(STD_DIR.rglob("*.agni")):
            txt = path.read_text(encoding="utf-8")
            m = MOD_RE.search(txt)
            if not m:
                continue
            mod = m.group(1)
            mod_to_file[mod] = path
            imps: list[tuple[bool, str]] = []
            non_imp: list[str] = []
            for line in txt.splitlines():
                s = line.strip()
                if (
                    not s
                    or s.startswith("//")
                    or s.startswith("///")
                    or s.startswith("@target::")
                    or s.startswith("module ")
                ):
                    continue
                im = IMP_RE.match(s)
                if im:
                    imps.append((bool(im.group(1)), im.group(2)))
                    continue
                non_imp.append(line)
            if not non_imp and any(pub for pub, _ in imps):
                facades.add(mod)
            file_imps[mod] = (path, imps)

        violations: list[tuple[str, str]] = []
        for mod, (path, imps) in sorted(file_imps.items()):
            if mod in facades:
                continue
            rel = str(path.relative_to(ROOT))
            for _pub, imp_path in imps:
                if imp_path in facades:
                    violations.append((rel, imp_path))
                elif imp_path not in mod_to_file:
                    parent = "::".join(imp_path.split("::")[:-1])
                    if parent in facades:
                        violations.append((rel, imp_path))
        return mod_to_file, facades, violations


    class StdImportHygieneTests(unittest.TestCase):
        def test_zero_internal_facade_imports_in_stdlib(self) -> None:
            _, facades, violations = scan_stdlib_facades()
            self.assertGreaterEqual(len(facades), 24, sorted(facades))
            self.assertIn("std::crypto::kdf", facades)
            self.assertEqual(violations, [], f"internal facade imports found in stdlib: {violations}")

        def test_uuid_transitive_closure_under_25(self) -> None:
            with tempfile.TemporaryDirectory(prefix="l5_1a_uuid_") as td:
                td_path = pathlib.Path(td)
                src = td_path / "uuid_probe.agni"
                src.write_text(
                    "module test_uuid;\n"
                    "import std::uuid::Uuid;\n"
                    "fn main(): i32 { let u = Uuid::nil(); return if u.is_nil() { 0 } else { 1 }; }\n",
                    encoding="utf-8",
                )
                for target in ("windows-x64", "linux-x64", "macos-arm64"):
                    with self.subTest(target=target):
                        timings = td_path / f"timings_{target}.json"
                        res = subprocess.run(
                            [
                                str(CLI),
                                "check",
                                str(src),
                                "--std-root",
                                str(STDLIB_ROOT),
                                "--target",
                                target,
                                "--cache-root",
                                str(td_path / f"cache_{target}"),
                                "--no-incremental",
                                "--no-daemon",
                                "--timings",
                                str(timings),
                            ],
                            capture_output=True,
                            text=True,
                            timeout=60,
                        )
                        self.assertEqual(res.returncode, 0, (target, res.stdout, res.stderr))
                        data = json.loads(timings.read_text(encoding="utf-8"))
                        modules_checked = data["counters"]["modules_checked"]
                        # Budget raised from 25 -> 26 for the +1 `std::meta` leaf imported by
                        # `std::ops` / `std::hash` (`const for` derived op defaults, L-DX.3).
                        self.assertLessEqual(
                            modules_checked,
                            26,
                            f"{target} uuid modules_checked={modules_checked} > 26",
                        )

        def test_kdf_split_leaf_isolation_and_facade_compat(self) -> None:
            with tempfile.TemporaryDirectory(prefix="l5_1a_kdf_") as td:
                td_path = pathlib.Path(td)
                leaf_src = td_path / "pbkdf2_leaf.agni"
                leaf_src.write_text(
                    "module test_pbkdf2_leaf;\n"
                    "import std::crypto::kdf::pbkdf2;\n"
                    "import std::crypto::hmac;\n"
                    "fn main(): i32 {\n"
                    "    var pw: u8[2] = [1, 2];\n"
                    "    var salt: u8[8] = [0; 8];\n"
                    "    var out: u8[32] = [0; 32];\n"
                    "    match pbkdf2::pbkdf2(hmac::Algorithm::sha256, &pw[..], &salt[..], 1, &mut out[..]) {\n"
                    "        ok() => { return 0; },\n"
                    "        err(_) => { return 1; },\n"
                    "    }\n"
                    "}\n",
                    encoding="utf-8",
                )
                leaf_timings = td_path / "leaf_timings.json"
                res_leaf = subprocess.run(
                    [
                        str(CLI),
                        "check",
                        str(leaf_src),
                        "--std-root",
                        str(STDLIB_ROOT),
                        "--cache-root",
                        str(td_path / "cache_leaf"),
                        "--no-incremental",
                        "--no-daemon",
                        "--timings",
                        str(leaf_timings),
                    ],
                    capture_output=True,
                    text=True,
                    timeout=60,
                )
                self.assertEqual(res_leaf.returncode, 0, (res_leaf.stdout, res_leaf.stderr))
                leaf_modules = json.loads(leaf_timings.read_text(encoding="utf-8"))["counters"][
                    "modules_checked"
                ]

                mod_to_file, _, _ = scan_stdlib_facades()
                seen: set[str] = {"std::crypto::kdf::pbkdf2", "std::sql::conn"}
                queue = list(seen)
                while queue:
                    m = queue.pop(0)
                    f = mod_to_file.get(m)
                    if not f:
                        continue
                    for imp in re.findall(r"^(?:pub\s+)?import\s+([a-zA-Z0-9_:]+)", f.read_text(encoding="utf-8"), re.M):
                        target = imp if imp in mod_to_file else "::".join(imp.split("::")[:-1])
                        if target in mod_to_file and target not in seen:
                            seen.add(target)
                            queue.append(target)
                self.assertNotIn("std::crypto::kdf::argon2", seen)
                self.assertNotIn("std::crypto::kdf::scrypt", seen)
                self.assertNotIn("std::sys::vendor::argon2", seen)

                facade_src = td_path / "kdf_facade.agni"
                facade_src.write_text(
                    "module test_kdf_facade;\n"
                    "import std::crypto::kdf;\n"
                    "import std::crypto::hmac;\n"
                    "fn main(): i32 {\n"
                    "    var pw: u8[2] = [1, 2];\n"
                    "    var salt: u8[8] = [0; 8];\n"
                    "    var out: u8[32] = [0; 32];\n"
                    "    let p = kdf::Params::default();\n"
                    "    let sp = kdf::ScryptParams::new(14, 8, 1);\n"
                    "    discard kdf::pbkdf2(hmac::Algorithm::sha256, &pw[..], &salt[..], 1, &mut out[..]);\n"
                    "    discard kdf::argon2(kdf::Argon2::id, &pw[..], &salt[..], &pw[0..0], &pw[0..0], p, &mut out[..]);\n"
                    "    discard kdf::scrypt(&pw[..], &salt[..], sp, &mut out[..]);\n"
                    "    return 0;\n"
                    "}\n",
                    encoding="utf-8",
                )
                facade_timings = td_path / "facade_timings.json"
                res_facade = subprocess.run(
                    [
                        str(CLI),
                        "check",
                        str(facade_src),
                        "--std-root",
                        str(STDLIB_ROOT),
                        "--cache-root",
                        str(td_path / "cache_facade"),
                        "--no-incremental",
                        "--no-daemon",
                        "--timings",
                        str(facade_timings),
                    ],
                    capture_output=True,
                    text=True,
                    timeout=60,
                )
                self.assertEqual(res_facade.returncode, 0, (res_facade.stdout, res_facade.stderr))
                facade_modules = json.loads(facade_timings.read_text(encoding="utf-8"))["counters"][
                    "modules_checked"
                ]
                self.assertLess(leaf_modules, facade_modules)

        def test_lint_rejects_synthetic_std_facade_import_and_passes_leaves(self) -> None:
            for rel in (
                "stdlib/std/crypto/password.agni",
                "stdlib/std/crypto/kdf/pbkdf2.agni",
                "stdlib/std/sql/conn.agni",
                "stdlib/std/uuid.agni",
                "stdlib/std/time/system.agni",
            ):
                res = subprocess.run(
                    [
                        str(CLI),
                        "check",
                        str(ROOT / rel),
                        "--no-daemon",
                        "--lint",
                        "--format",
                        "json",
                    ],
                    capture_output=True,
                    text=True,
                    timeout=60,
                )
                self.assertEqual(res.returncode, 0, (rel, res.stdout, res.stderr))
                diags = json.loads(res.stdout).get("diagnostics", [])
                facade_hits = [
                    d for d in diags if "must import leaf modules directly" in d.get("message", "")
                ]
                self.assertEqual(facade_hits, [], (rel, facade_hits))

            # Synthetic std probe inside STD_DIR (unavoidable: E0116 & lint.cpp:1739 check AGNI_STDLIB_DIR).
            probe_name = f"__l5_1a_lint_probe_{os.getpid()}__"
            probe_path = STD_DIR / f"{probe_name}.agni"
            try:
                # Exercise the facade diagnostic independently of unused-import policy.
                for tag, imp_line, imported_type, expect_hit in (
                    ("whole_memory", "import std::memory;", "memory::AllocRef", True),
                    ("sym_memory", "import std::memory::AllocRef;", "AllocRef", True),
                    ("whole_kdf", "import std::crypto::kdf;", "kdf::Params", True),
                    ("leaf_alloc_ref", "import std::memory::alloc_ref::AllocRef;", "AllocRef", False),
                ):
                    with self.subTest(case=tag):
                        probe_path.write_text(
                            f"module std::{probe_name};\n"
                            f"{imp_line}\n"
                            f"fn probe(value: &{imported_type}): i32 {{ return 0; }}\n",
                            encoding="utf-8",
                        )
                        res = subprocess.run(
                            [
                                str(CLI),
                                "check",
                                str(probe_path),
                                "--no-daemon",
                                "--lint",
                                "--format",
                                "json",
                            ],
                            capture_output=True,
                            text=True,
                            timeout=60,
                        )
                        self.assertEqual(res.returncode, 0, (tag, res.stdout, res.stderr))
                        diags = json.loads(res.stdout).get("diagnostics", [])
                        hits = [
                            d
                            for d in diags
                            if "must import leaf modules directly" in d.get("message", "")
                        ]
                        self.assertEqual(bool(hits), expect_hit, (tag, diags))
                        if expect_hit:
                            self.assertEqual(hits[0]["code"], "W0922", hits)
                            deny = subprocess.run(
                                [
                                    str(CLI),
                                    "check",
                                    str(probe_path),
                                    "--no-daemon",
                                    "--lint",
                                    "--deny-warnings",
                                    "--format",
                                    "json",
                                ],
                                capture_output=True,
                                text=True,
                                timeout=60,
                            )
                            self.assertNotEqual(deny.returncode, 0, tag)
            finally:
                if probe_path.exists():
                    probe_path.unlink()

    return [("StdImportHygieneTests", StdImportHygieneTests)]


def _section_export_index() -> list[tuple[str, type[unittest.TestCase]]]:
    """L5.2 export index tests: sqluuid closure <= uuid + 2, warm snapshot hit, coherence, and tamper refusal."""

    import json
    import os
    import pathlib
    import subprocess
    import sys
    import tempfile
    import unittest

    ROOT = _AGNI_REPO_ROOT
    STDLIB_ROOT = ROOT / "stdlib"
    EXE = ".exe" if os.name == "nt" else ""


    def find_agni() -> pathlib.Path:
        if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
            arg_path = pathlib.Path(sys.argv[1])
            if arg_path.is_file():
                str(get_compiler())
                return arg_path.resolve()
        if selected := os.environ.get("AGNI_CLI"):
            return pathlib.Path(selected).resolve()
        candidates = (
            ROOT / "build-release" / f"agni{EXE}",
            ROOT / "build-debug" / f"agni{EXE}",
            ROOT / "build" / f"agni{EXE}",
        )
        for cand in candidates:
            if cand.is_file():
                return cand
        raise RuntimeError("agni binary not found")


    CLI = get_compiler()


    def run_agni(args, cwd, env_extra=None):
        env = os.environ.copy()
        env.pop("AGNI_STD_CACHE", None)
        env["AGNI_DAEMON"] = "0"
        if env_extra:
            env.update(env_extra)
        return subprocess.run(
            [str(CLI), *args],
            cwd=str(cwd),
            env=env,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=180,
        )


    def measure_modules_checked(td: pathlib.Path, label: str, code: str, target: str) -> int:
        src = td / f"{label}_{target}.agni"
        timings = td / f"{label}_{target}.json"
        src.write_text(code, encoding="utf-8")
        res = run_agni(
            [
                "check",
                str(src),
                "--std-root",
                str(STDLIB_ROOT),
                "--target",
                target,
                "--cache-root",
                str(td / f"cache_{label}_{target}"),
                "--no-incremental",
                "--no-daemon",
                "--timings",
                str(timings),
            ],
            cwd=td,
            env_extra={"AGNI_STD_SNAPSHOT": "off"},
        )
        if res.returncode != 0:
            raise AssertionError((label, target, res.stdout, res.stderr))
        return json.loads(timings.read_text(encoding="utf-8"))["counters"]["modules_checked"]


    class ExportIndexTests(unittest.TestCase):
        def test_sqluuid_closure_matches_uuid_plus_at_most_two(self) -> None:
            with tempfile.TemporaryDirectory(prefix="l5_2_closure_") as td:
                td_path = pathlib.Path(td)
                for target in ("windows-x64", "linux-x64", "macos-arm64"):
                    with self.subTest(target=target):
                        uuid_n = measure_modules_checked(
                            td_path,
                            "uuid",
                            "module app;\nimport std::uuid::Uuid;\n"
                            "fn main(): i32 { let u = Uuid::nil(); return if u.is_nil() { 0 } else { 1 }; }\n",
                            target,
                        )
                        sql_uuid_n = measure_modules_checked(
                            td_path,
                            "sqluuid",
                            "module app;\nimport std::sql::Uuid;\n"
                            "fn main(): i32 { let u = Uuid::nil(); return if u.is_nil() { 0 } else { 1 }; }\n",
                            target,
                        )
                        sqltypes_uuid_n = measure_modules_checked(
                            td_path,
                            "sqltypes_uuid",
                            "module app;\nimport std::sql::types::Uuid;\n"
                            "fn main(): i32 { let u = Uuid::nil(); return if u.is_nil() { 0 } else { 1 }; }\n",
                            target,
                        )
                        self.assertLessEqual(sql_uuid_n, uuid_n + 2, (target, sql_uuid_n, uuid_n))
                        self.assertLessEqual(
                            sqltypes_uuid_n, uuid_n + 2, (target, sqltypes_uuid_n, uuid_n)
                        )

                facade_n = measure_modules_checked(
                    td_path,
                    "sql_facade",
                    "module app;\nimport std::sql;\n"
                    "fn main(): i32 { let u = sql::Uuid::nil(); return if u.is_nil() { 0 } else { 1 }; }\n",
                    "windows-x64",
                )
                # Post-L5.7 decoupling (`std::sql` no longer bundles concrete drivers), `std::sql`
                # drops from >=100 to ~65 modules while remaining much wider than `std::sql::Uuid`.
                self.assertGreaterEqual(facade_n, 50, facade_n)
                self.assertGreater(facade_n, sql_uuid_n + 20, (facade_n, sql_uuid_n))

        def test_sqluuid_warm_snapshot_union_merge_and_corruption_refusal(self) -> None:
            with tempfile.TemporaryDirectory(prefix="l5_2_snap_") as td:
                td_path = pathlib.Path(td)
                std_cache = td_path / "std_cache"
                env_on = {
                    "AGNI_STD_CACHE": str(std_cache),
                    "AGNI_STD_SNAPSHOT": "on",
                    "AGNI_INTERNAL_STD_SNAPSHOT_STRICT": "1",
                }

                uuid_src = td_path / "uuid.agni"
                uuid_src.write_text(
                    "module app;\nimport std::uuid::Uuid;\n"
                    "fn main(): i32 { let u = Uuid::nil(); return if u.is_nil() { 0 } else { 1 }; }\n",
                    encoding="utf-8",
                )
                sql_src = td_path / "sqluuid.agni"
                sql_src.write_text(
                    "module app;\nimport std::sql::Uuid;\n"
                    "fn main(): i32 { let u = Uuid::nil(); return if u.is_nil() { 0 } else { 1 }; }\n",
                    encoding="utf-8",
                )

                # 1. Seed snapshot with uuid, then hydrate + add export route via sqluuid.
                r_u = run_agni(
                    [
                        "build",
                        str(uuid_src),
                        "-o",
                        str(td_path / f"u{EXE}"),
                        "--cache-root",
                        str(td_path / "cu"),
                        "--timings",
                        str(td_path / "tu.json"),
                    ],
                    cwd=td_path,
                    env_extra=env_on,
                )
                self.assertEqual(r_u.returncode, 0, (r_u.stdout, r_u.stderr))

                t_s1 = td_path / "s1.json"
                r_s1 = run_agni(
                    [
                        "build",
                        str(sql_src),
                        "-o",
                        str(td_path / f"s1{EXE}"),
                        "--cache-root",
                        str(td_path / "cs1"),
                        "--timings",
                        str(t_s1),
                    ],
                    cwd=td_path,
                    env_extra=env_on,
                )
                self.assertEqual(r_s1.returncode, 0, (r_s1.stdout, r_s1.stderr))
                c_s1 = json.loads(t_s1.read_text(encoding="utf-8"))["counters"]
                self.assertEqual(c_s1["std_snapshot_hit"], 1, c_s1)

                # 2. Cold sqluuid in fresh cache writes export_routes directly; second warm sqluuid hits.
                std_cache2 = td_path / "std_cache2"
                env_on2 = {**env_on, "AGNI_STD_CACHE": str(std_cache2)}
                t_cold = td_path / "cold.json"
                exe_cold = td_path / f"cold{EXE}"
                r_cold = run_agni(
                    [
                        "build",
                        str(sql_src),
                        "-o",
                        str(exe_cold),
                        "--cache-root",
                        str(td_path / "ccold"),
                        "--timings",
                        str(t_cold),
                    ],
                    cwd=td_path,
                    env_extra=env_on2,
                )
                self.assertEqual(r_cold.returncode, 0, (r_cold.stdout, r_cold.stderr))
                c_cold = json.loads(t_cold.read_text(encoding="utf-8"))["counters"]
                self.assertEqual(c_cold["std_snapshot_hit"], 0, c_cold)
                self.assertLessEqual(c_cold["modules_checked"], 27, c_cold)

                t_warm = td_path / "warm.json"
                exe_warm = td_path / f"warm{EXE}"
                r_warm = run_agni(
                    [
                        "build",
                        str(sql_src),
                        "-o",
                        str(exe_warm),
                        "--cache-root",
                        str(td_path / "cwarm"),
                        "--timings",
                        str(t_warm),
                    ],
                    cwd=td_path,
                    env_extra=env_on2,
                )
                self.assertEqual(r_warm.returncode, 0, (r_warm.stdout, r_warm.stderr))
                c_warm = json.loads(t_warm.read_text(encoding="utf-8"))["counters"]
                self.assertEqual(c_warm["std_snapshot_hit"], 1, c_warm)
                self.assertEqual(c_warm["modules_checked"], 1, c_warm)
                self.assertEqual(c_warm["std_bodies_checked"], 0, c_warm)
                self.assertEqual(subprocess.run([str(exe_warm)], check=False).returncode, 0)

                # 3. Corrupt export index / header bytes in .agnimod -> strict refusal + self-heal.
                snap_files = list((std_cache2 / "snapshot").glob("*.agnimod"))
                self.assertTrue(snap_files)
                for sf in snap_files:
                    raw = bytearray(sf.read_bytes())
                    # Tamper byte near index table (right after 48B header + 64B digests)
                    raw[min(len(raw) - 1, 140)] ^= 0x55
                    sf.write_bytes(bytes(raw))
                t_bad = td_path / "bad.json"
                r_bad = run_agni(
                    [
                        "build",
                        str(sql_src),
                        "-o",
                        str(td_path / f"bad{EXE}"),
                        "--cache-root",
                        str(td_path / "cbad"),
                        "--timings",
                        str(t_bad),
                    ],
                    cwd=td_path,
                    env_extra=env_on2,
                )
                self.assertEqual(r_bad.returncode, 0, (r_bad.stdout, r_bad.stderr))
                self.assertEqual(
                    json.loads(t_bad.read_text(encoding="utf-8"))["counters"]["std_snapshot_hit"], 0
                )
                t_heal = td_path / "heal.json"
                r_heal = run_agni(
                    [
                        "build",
                        str(sql_src),
                        "-o",
                        str(td_path / f"heal{EXE}"),
                        "--cache-root",
                        str(td_path / "cheal"),
                        "--timings",
                        str(t_heal),
                    ],
                    cwd=td_path,
                    env_extra=env_on2,
                )
                self.assertEqual(r_heal.returncode, 0, (r_heal.stdout, r_heal.stderr))
                c_heal = json.loads(t_heal.read_text(encoding="utf-8"))["counters"]
                self.assertEqual(c_heal["std_snapshot_hit"], 1, c_heal)
                self.assertEqual(c_heal["modules_checked"], 1, c_heal)

        def test_reexport_coherence_impls_and_error_parity(self) -> None:
            with tempfile.TemporaryDirectory(prefix="l5_2_coherence_") as td:
                td_path = pathlib.Path(td)

                # 1. std::sql::Uuid retains all impls (Eq, Hash, Parse, Order) and unifies with std::uuid::Uuid.
                coh_src = td_path / "std_coh.agni"
                coh_exe = td_path / f"std_coh{EXE}"
                coh_src.write_text(
                    "module app;\n"
                    "import std::sql::Uuid;\n"
                    "import std::uuid::Uuid as DirectUuid;\n"
                    "import std::hash::SipHash13;\n"
                    "import std::ops::Ordering;\n"
                    "fn same(a: Uuid, b: DirectUuid): bool { return a == b; }\n"
                    "fn main(): i32 {\n"
                    "    let a = Uuid::nil();\n"
                    "    let b = DirectUuid::nil();\n"
                    "    if (!same(a, b)) { return 1; }\n"
                    "    match a.compare(&b) {\n"
                    "        .equal => {},\n"
                    "        _ => { return 2; },\n"
                    "    }\n"
                    "    var h1 = SipHash13::new();\n"
                    "    var h2 = SipHash13::new();\n"
                    "    a.hash(&mut h1);\n"
                    "    b.hash(&mut h2);\n"
                    "    if (h1.finish() != h2.finish()) { return 3; }\n"
                    "    match Uuid::parse(\"00000000-0000-0000-0000-000000000000\") {\n"
                    "        ok(p) => { if (p != a) { return 4; } },\n"
                    "        err(_) => { return 5; },\n"
                    "    }\n"
                    "    return 0;\n"
                    "}\n",
                    encoding="utf-8",
                )
                r_coh = run_agni(["build", str(coh_src), "-o", str(coh_exe)], cwd=td_path)
                self.assertEqual(r_coh.returncode, 0, (r_coh.stdout, r_coh.stderr))
                self.assertEqual(subprocess.run([str(coh_exe)], check=False).returncode, 0)

                # 2. Multi-hop user facade (mid1 -> mid2 -> def) avoids loading unrelated heavy_dep module
                #    while preserving impl Show on Token and catching E0110/E0111/E0415/E0901 cleanly.
                (td_path / "iface.agni").write_text(
                    "module iface;\npub interface Show { fn code(): i32; }\n",
                    encoding="utf-8",
                )
                (td_path / "def.agni").write_text(
                    "module def;\nimport iface::Show;\n"
                    "pub struct Token: Show, Copy { pub val: i32; }\n"
                    "pub fn Token.code(): i32 { return self.val; }\n"
                    "fn secret(): i32 { return 99; }\n",
                    encoding="utf-8",
                )
                (td_path / "broken_heavy.agni").write_text(
                    "module broken_heavy;\n// Intentional unused invalid syntax if loaded!\nfn bad(: { }\n",
                    encoding="utf-8",
                )
                (td_path / "mid2.agni").write_text(
                    "module mid2;\npub import def::Token;\npub import def::secret;\n",
                    encoding="utf-8",
                )
                (td_path / "mid1.agni").write_text(
                    "module mid1;\nimport iface::Show;\n"
                    "pub import mid2::Token;\n"
                    "pub import mid2::secret;\n"
                    "import broken_heavy;\n",
                    encoding="utf-8",
                )
                user_ok = td_path / "user_ok.agni"
                user_exe = td_path / f"user_ok{EXE}"
                user_ok.write_text(
                    "module user_ok;\nimport mid1::Token;\nimport iface::Show;\n"
                    "fn render<ref T: Show>(x: &T): i32 { return x.code(); }\n"
                    "fn main(): i32 { let t = Token { val: 42 }; return render(&t) - 42; }\n",
                    encoding="utf-8",
                )
                r_uok = run_agni(
                    ["build", str(user_ok), "--module-root", str(td_path), "-o", str(user_exe)],
                    cwd=td_path,
                )
                # Notice broken_heavy.agni MUST NOT be loaded when importing mid1::Token!
                self.assertEqual(r_uok.returncode, 0, (r_uok.stdout, r_uok.stderr))
                self.assertEqual(subprocess.run([str(user_exe)], check=False).returncode, 0)

                # Private symbol re-export -> E0111
                user_priv = td_path / "user_priv.agni"
                user_priv.write_text(
                    "module user_priv;\nimport mid1::secret;\nfn main(): i32 { return secret(); }\n",
                    encoding="utf-8",
                )
                r_priv = run_agni(
                    ["check", str(user_priv), "--module-root", str(td_path), "--format", "json"],
                    cwd=td_path,
                )
                self.assertNotEqual(r_priv.returncode, 0)
                self.assertIn(
                    "E0111", {d["code"] for d in json.loads(r_priv.stdout)["diagnostics"]}
                )

                # Non-pub intermediate import -> E0110
                (td_path / "mid_nonpub.agni").write_text(
                    "module mid_nonpub;\nimport def::Token;\n", encoding="utf-8"
                )
                user_np = td_path / "user_np.agni"
                user_np.write_text(
                    "module user_np;\nimport mid_nonpub::Token;\nfn main(): i32 { return 0; }\n",
                    encoding="utf-8",
                )
                r_np = run_agni(
                    ["check", str(user_np), "--module-root", str(td_path), "--format", "json"],
                    cwd=td_path,
                )
                self.assertNotEqual(r_np.returncode, 0)
                self.assertIn("E0110", {d["code"] for d in json.loads(r_np.stdout)["diagnostics"]})

                # Orphan impl rejection in intermediate re-exporting module -> E0415
                (td_path / "mid_orphan.agni").write_text(
                    "module mid_orphan;\npub import def::Token;\nimport iface::Show;\nToken impl Show;\n",
                    encoding="utf-8",
                )
                user_orph = td_path / "user_orph.agni"
                user_orph.write_text(
                    "module user_orph;\nimport mid_orphan::Token;\nfn main(): i32 { return 0; }\n",
                    encoding="utf-8",
                )
                r_orph = run_agni(
                    ["check", str(user_orph), "--module-root", str(td_path), "--format", "json"],
                    cwd=td_path,
                )
                self.assertNotEqual(r_orph.returncode, 0)
                self.assertIn("E0415", {d["code"] for d in json.loads(r_orph.stdout)["diagnostics"]})

                # Cyclic pub import -> E0901
                (td_path / "cyc_a.agni").write_text(
                    "module cyc_a;\npub import cyc_b::X;\n", encoding="utf-8"
                )
                (td_path / "cyc_b.agni").write_text(
                    "module cyc_b;\npub import cyc_a::X;\n", encoding="utf-8"
                )
                user_cyc = td_path / "user_cyc.agni"
                user_cyc.write_text(
                    "module user_cyc;\nimport cyc_a::X;\nfn main(): i32 { return 0; }\n",
                    encoding="utf-8",
                )
                r_cyc = run_agni(
                    ["check", str(user_cyc), "--module-root", str(td_path), "--format", "json"],
                    cwd=td_path,
                )
                self.assertNotEqual(r_cyc.returncode, 0)
                self.assertIn("E0901", {d["code"] for d in json.loads(r_cyc.stdout)["diagnostics"]})

                # Active self-cycle via non-loaded re-export hop: active_a -> active_mid -> active_a::Val
                (td_path / "active_mid.agni").write_text(
                    "module active_mid;\npub import active_a::val;\n", encoding="utf-8"
                )
                active_a = td_path / "active_a.agni"
                active_a.write_text(
                    "module active_a;\nimport active_mid::val as m_val;\n"
                    "pub fn val(): i32 { return 1; }\n"
                    "fn main(): i32 { return m_val(); }\n",
                    encoding="utf-8",
                )
                r_act = run_agni(
                    ["check", str(active_a), "--module-root", str(td_path), "--format", "json"],
                    cwd=td_path,
                )
                self.assertNotEqual(r_act.returncode, 0)
                self.assertIn("E0901", {d["code"] for d in json.loads(r_act.stdout)["diagnostics"]})

                # Uncaught Stop in select_target on intermediate hop must surface E0121 cleanly
                (td_path / "bad_tgt_hop.agni").write_text(
                    "module bad_tgt_hop;\n"
                    "@target::os(\"no_such_os_target\")\n"
                    "pub import def::Token;\n",
                    encoding="utf-8",
                )
                user_bt = td_path / "user_bt.agni"
                user_bt.write_text(
                    "module user_bt;\nimport bad_tgt_hop::Token;\nfn main(): i32 { return 0; }\n",
                    encoding="utf-8",
                )
                r_bt = run_agni(
                    ["check", str(user_bt), "--module-root", str(td_path), "--format", "json"],
                    cwd=td_path,
                )
                self.assertNotEqual(r_bt.returncode, 0)
                self.assertIn("E0121", {d["code"] for d in json.loads(r_bt.stdout)["diagnostics"]})

        def test_bypassed_hops_in_depfile_and_incremental_invalidation(self) -> None:
            with tempfile.TemporaryDirectory(prefix="l5_2_incr_") as td:
                td_path = pathlib.Path(td)
                cache = td_path / "cache"
                dep_path = td_path / "app.d"
                exe = td_path / f"app{EXE}"

                (td_path / "def1.agni").write_text(
                    "module def1;\npub fn answer(): i32 { return 10; }\n", encoding="utf-8"
                )
                (td_path / "def2.agni").write_text(
                    "module def2;\npub fn answer(): i32 { return 20; }\n", encoding="utf-8"
                )
                hop_mid2 = td_path / "hop_mid2.agni"
                hop_mid2.write_text("module hop_mid2;\npub import def1::answer;\n", encoding="utf-8")
                hop_mid1 = td_path / "hop_mid1.agni"
                hop_mid1.write_text(
                    "module hop_mid1;\npub import hop_mid2::answer;\n", encoding="utf-8"
                )
                app = td_path / "app.agni"
                app.write_text(
                    "module app;\nimport hop_mid1::answer;\nfn main(): i32 { return answer(); }\n",
                    encoding="utf-8",
                )

                b1 = run_agni(
                    [
                        "build",
                        str(app),
                        "--module-root",
                        str(td_path),
                        "-o",
                        str(exe),
                        "--cache-root",
                        str(cache),
                        "--emit-deps",
                        str(dep_path),
                    ],
                    cwd=td_path,
                )
                self.assertEqual(b1.returncode, 0, (b1.stdout, b1.stderr))
                self.assertEqual(subprocess.run([str(exe)], check=False).returncode, 10)
                deps_text = dep_path.read_text(encoding="utf-8")
                self.assertIn("hop_mid1.agni", deps_text)
                self.assertIn("hop_mid2.agni", deps_text)
                self.assertIn("def1.agni", deps_text)

                # Mutate bypassed intermediate hop_mid2.agni -> incremental build MUST recompile and exit 20.
                hop_mid2.write_text("module hop_mid2;\npub import def2::answer;\n", encoding="utf-8")
                b2 = run_agni(
                    [
                        "build",
                        str(app),
                        "--module-root",
                        str(td_path),
                        "-o",
                        str(exe),
                        "--cache-root",
                        str(cache),
                        "--emit-deps",
                        str(dep_path),
                    ],
                    cwd=td_path,
                )
                self.assertEqual(b2.returncode, 0, (b2.stdout, b2.stderr))
                self.assertEqual(subprocess.run([str(exe)], check=False).returncode, 20)
                deps_text2 = dep_path.read_text(encoding="utf-8")
                self.assertIn("hop_mid2.agni", deps_text2)
                self.assertIn("def2.agni", deps_text2)

    return [("ExportIndexTests", ExportIndexTests)]


def _section_decl_only_std() -> list[tuple[str, type[unittest.TestCase]]]:
    """L5.3 declaration-only std loading tests (Part 1: frontend/loader parity & snapshot behavior)."""

    import json
    import os
    import pathlib
    import subprocess
    import sys
    import tempfile
    import unittest

    ROOT = _AGNI_REPO_ROOT
    sys.path.insert(0, str(ROOT / "tests"))
    from frontend_probe import stage_probe  # noqa: E402

    STDLIB_ROOT = ROOT / "stdlib"
    DOC_PATH = ROOT / "docs" / "architecture" / "decl-only-std-loading.md"
    EXE = ".exe" if os.name == "nt" else ""


    def find_agni() -> pathlib.Path:
        if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
            arg_path = pathlib.Path(sys.argv[1])
            if arg_path.is_file():
                str(get_compiler())
                return arg_path.resolve()
        if selected := os.environ.get("AGNI_CLI"):
            return pathlib.Path(selected).resolve()
        candidates = (
            ROOT / "build-release" / f"agni{EXE}",
            ROOT / "build-debug" / f"agni{EXE}",
            ROOT / "build" / f"agni{EXE}",
        )
        for cand in candidates:
            if cand.is_file():
                return cand
        raise RuntimeError("agni binary not found")


    CLI = get_compiler()


    def run_agni(args, cwd, env_extra=None):
        env = os.environ.copy()
        env.pop("AGNI_STD_CACHE", None)
        env["AGNI_DAEMON"] = "0"
        if env_extra:
            env.update(env_extra)
        return subprocess.run(
            [str(CLI), *args],
            cwd=str(cwd),
            env=env,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=180,
        )


    class DeclOnlyStdLoadingPart1Tests(unittest.TestCase):
        def test_architecture_doc_present(self) -> None:
            self.assertTrue(DOC_PATH.is_file(), f"missing architecture note: {DOC_PATH}")

        def test_uuid_check_and_build_cold_warm_parity(self) -> None:
            code = (
                "module main;\n"
                "import std::uuid::Uuid;\n"
                "fn main(): i32 {\n"
                "    let u = Uuid::nil();\n"
                "    if (u.is_nil()) { return 0; }\n"
                "    return 1;\n"
                "}\n"
            )
            with tempfile.TemporaryDirectory(prefix="l5_3_uuid_") as td:
                td_path = pathlib.Path(td)
                src = td_path / "uuid_app.agni"
                src.write_text(code, encoding="utf-8")

                check_timings = td_path / "check_cold.json"
                check_res = run_agni(
                    [
                        "check",
                        str(src),
                        "--cache-root",
                        str(td_path / "cache_cold"),
                        "--no-incremental",
                        "--no-daemon",
                        "--timings",
                        str(check_timings),
                    ],
                    cwd=td_path,
                    env_extra={"AGNI_STD_SNAPSHOT": "off"},
                )
                self.assertEqual(check_res.returncode, 0, check_res.stderr or check_res.stdout)
                check_counters = json.loads(check_timings.read_text(encoding="utf-8"))["counters"]
                self.assertEqual(check_counters["modules_checked"], 26)
                self.assertGreaterEqual(check_counters["bodies_unparsed"], 400, check_counters)

                build_timings = td_path / "build_cold.json"
                exe_path = td_path / f"uuid_app{EXE}"
                build_res = run_agni(
                    [
                        "build",
                        str(src),
                        "-o",
                        str(exe_path),
                        "--cache-root",
                        str(td_path / "cache_cold"),
                        "--no-incremental",
                        "--no-daemon",
                        "--timings",
                        str(build_timings),
                    ],
                    cwd=td_path,
                    env_extra={"AGNI_STD_SNAPSHOT": "off"},
                )
                self.assertEqual(build_res.returncode, 0, build_res.stderr or build_res.stdout)
                build_counters = json.loads(build_timings.read_text(encoding="utf-8"))["counters"]
                self.assertEqual(build_counters["modules_checked"], 26)
                self.assertEqual(build_counters["bodies_unparsed"], 0, build_counters)
                self.assertLess(
                    check_counters["std_bodies_checked"],
                    build_counters["std_bodies_checked"] // 2 + 100,
                    (check_counters, build_counters),
                )
                self.assertLess(
                    check_counters["borrow_work"],
                    build_counters["borrow_work"],
                    (check_counters, build_counters),
                )

                # Explicit --std-root, --lint, and --doc-check disable decl_only_std so full std bodies check.
                stdroot_timings = td_path / "check_stdroot.json"
                stdroot_res = run_agni(
                    [
                        "check",
                        str(src),
                        "--std-root",
                        str(STDLIB_ROOT),
                        "--cache-root",
                        str(td_path / "cache_stdroot"),
                        "--no-incremental",
                        "--no-daemon",
                        "--timings",
                        str(stdroot_timings),
                    ],
                    cwd=td_path,
                    env_extra={"AGNI_STD_SNAPSHOT": "off"},
                )
                self.assertEqual(stdroot_res.returncode, 0, stdroot_res.stderr or stdroot_res.stdout)
                stdroot_counters = json.loads(stdroot_timings.read_text(encoding="utf-8"))["counters"]
                self.assertEqual(stdroot_counters["bodies_unparsed"], 0, stdroot_counters)

                # Build seeds complete std.agnimod (decl-only check never corrupts snapshot), and warm
                # build hits std_snapshot cleanly.
                warm_cache = td_path / "cache_warm"
                env_warm = {
                    "AGNI_STD_CACHE": str(warm_cache),
                    "AGNI_STD_SNAPSHOT": "on",
                    "AGNI_INTERNAL_STD_SNAPSHOT_STRICT": "1",
                }
                seed_res = run_agni(
                    [
                        "build",
                        str(src),
                        "-o",
                        str(td_path / f"uuid_seed{EXE}"),
                        "--cache-root",
                        str(td_path / "cache_seed"),
                        "--no-daemon",
                    ],
                    cwd=td_path,
                    env_extra=env_warm,
                )
                self.assertEqual(seed_res.returncode, 0, seed_res.stderr or seed_res.stdout)

                warm_timings = td_path / "build_warm.json"
                warm_res = run_agni(
                    [
                        "build",
                        str(src),
                        "-o",
                        str(td_path / f"uuid_warm{EXE}"),
                        "--cache-root",
                        str(td_path / "cache_warm_build"),
                        "--no-daemon",
                        "--timings",
                        str(warm_timings),
                    ],
                    cwd=td_path,
                    env_extra=env_warm,
                )
                self.assertEqual(warm_res.returncode, 0, warm_res.stderr or warm_res.stdout)
                warm_counters = json.loads(warm_timings.read_text(encoding="utf-8"))["counters"]
                self.assertEqual(warm_counters.get("std_snapshot_hit"), 1)
                self.assertEqual(warm_counters.get("modules_checked"), 1)
                self.assertEqual(warm_counters.get("std_bodies_checked"), 0)

        def test_const_fn_generics_and_diagnostics_parity(self) -> None:
            ok_code = (
                "module main;\n"
                "import std::option;\n"
                "const fn make_len(x: usize): usize { return x + 2; }\n"
                "fn main(): i32 {\n"
                "    let arr: u8[make_len(2)] = [1, 2, 3, 4];\n"
                "    let opt: u8? = arr[0];\n"
                "    return (opt.unwrap_or(0) as i32) - 1;\n"
                "}\n"
            )
            bad_code = (
                "module main;\n"
                "import std::uuid::Uuid;\n"
                "fn main(): i32 {\n"
                "    let u = Uuid::nil(1);\n"
                "    return if u.is_nil() { 0 } else { 1 };\n"
                "}\n"
            )
            with tempfile.TemporaryDirectory(prefix="l5_3_parity_") as td:
                td_path = pathlib.Path(td)
                ok_src = td_path / "ok_generics.agni"
                ok_src.write_text(ok_code, encoding="utf-8")
                for mode, extra in (
                    ("check", []),
                    ("build", ["-o", str(td_path / f"ok_generics{EXE}")]),
                ):
                    res = run_agni(
                        [
                            mode,
                            str(ok_src),
                            *extra,
                            "--cache-root",
                            str(td_path / f"cache_{mode}"),
                            "--no-incremental",
                            "--no-daemon",
                        ],
                        cwd=td_path,
                        env_extra={"AGNI_STD_SNAPSHOT": "off"},
                    )
                    self.assertEqual(res.returncode, 0, (mode, res.stderr, res.stdout))

                bad_src = td_path / "bad_call.agni"
                bad_src.write_text(bad_code, encoding="utf-8")
                outputs = {}
                for mode, extra in (
                    ("check", []),
                    ("build", ["-o", str(td_path / f"bad_call{EXE}")]),
                ):
                    res = run_agni(
                        [
                            mode,
                            str(bad_src),
                            *extra,
                            "--cache-root",
                            str(td_path / f"cache_bad_{mode}"),
                            "--no-incremental",
                            "--no-daemon",
                        ],
                        cwd=td_path,
                        env_extra={"AGNI_STD_SNAPSHOT": "off"},
                    )
                    self.assertNotEqual(res.returncode, 0, f"{mode} unexpectedly passed")
                    outputs[mode] = res.stderr + res.stdout
                    self.assertIn("E0102", outputs[mode])
                self.assertEqual(outputs["check"], outputs["build"])

        def test_range_closure_and_interpolated_string_cli_parity(self) -> None:
            code = (
                "module main;\n"
                "import std::string::StringView;\n"
                "const TAG: StringView = \"sum\";\n"
                "fn run_work(xs: Slice<i32>): i32 {\n"
                "    var sum: i32 = 0;\n"
                "    for (i in 0..3) { sum = sum + i; }\n"
                "    let r = 0..=2;\n"
                "    let sub = xs[0..=1];\n"
                "    let f = fn(n: i32): i32 => n + sub[0] + r.end;\n"
                "    let msg: StringView = $\"{TAG}=ok\";\n"
                "    if (msg == \"bad\") { return -1; }\n"
                "    return f(sum);\n"
                "}\n"
                "fn main(): i32 {\n"
                "    let xs: i32[3] = [1, 2, 3];\n"
                "    return run_work(xs[0..3]) - 6;\n"
                "}\n"
            )
            with tempfile.TemporaryDirectory(prefix="l5_3_features_") as td:
                td_path = pathlib.Path(td)
                src = td_path / "features.agni"
                src.write_text(code, encoding="utf-8")
                for mode, extra in (
                    ("check", []),
                    ("build", ["-o", str(td_path / f"features{EXE}")]),
                ):
                    res = run_agni(
                        [
                            mode,
                            str(src),
                            *extra,
                            "--cache-root",
                            str(td_path / f"cache_{mode}"),
                            "--no-incremental",
                            "--no-daemon",
                        ],
                        cwd=td_path,
                        env_extra={"AGNI_STD_SNAPSHOT": "off"},
                    )
                    self.assertEqual(res.returncode, 0, (mode, res.stderr, res.stdout))

        def test_decl_only_frontend_regression_guards(self) -> None:
            with tempfile.TemporaryDirectory(prefix="l5_3_cpp_regr_") as td:
                probe = stage_probe(pathlib.Path(td), CLI.parent, "agni-decl-only-std-probe")
                res = subprocess.run([str(probe)], capture_output=True, text=True, timeout=120)
                self.assertEqual(res.returncode, 0, (res.stdout, res.stderr))
                self.assertIn("L53_REGR_OK", res.stdout)

    return [("DeclOnlyStdLoadingPart1Tests", DeclOnlyStdLoadingPart1Tests)]


def _section_contract_cards() -> list[tuple[str, type[unittest.TestCase]]]:
    """L5.4 tests: derived contract cards (JSON/HTML/LSP hover) and --check-conventions (LD-040)."""

    import html.parser
    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest


    class HtmlCardParser(html.parser.HTMLParser):
        def __init__(self):
            super().__init__()
            self.stack = []
            self.void = {"meta", "br", "hr", "img", "input", "link"}
            self.in_card = 0
            self.in_item_id = None
            self.cards_by_id = {}

        def handle_starttag(self, tag, attrs):
            values = dict(attrs)
            cls = values.get("class", "").split()
            if tag == "section" and "item" in cls and "id" in values:
                self.in_item_id = values["id"]
            if tag == "div" and "contract-card" in cls and self.in_item_id:
                self.in_card += 1
                self.cards_by_id.setdefault(self.in_item_id, "")
            if tag not in self.void:
                self.stack.append(tag)

        def handle_data(self, data):
            if self.in_card and self.in_item_id:
                self.cards_by_id[self.in_item_id] += data

        def handle_endtag(self, tag):
            assert self.stack and self.stack[-1] == tag, f"</{tag}> closes {self.stack[-1:]}"
            self.stack.pop()
            if tag == "div" and self.in_card:
                self.in_card -= 1
            elif tag == "section" and self.in_item_id:
                self.in_item_id = None


    def send_lsp(proc, payload):
        body = json.dumps(payload).encode("utf-8")
        header = f"Content-Length: {len(body)}\r\n\r\n".encode("ascii")
        proc.stdin.write(header + body)
        proc.stdin.flush()


    def recv_lsp(proc):
        headers = {}
        while True:
            line = proc.stdout.readline()
            if not line:
                raise EOFError("unexpected EOF from LSP")
            if line in (b"\r\n", b"\n"):
                break
            k, _, v = line.decode("ascii").partition(":")
            headers[k.strip().lower()] = v.strip()
        length = int(headers["content-length"])
        raw = proc.stdout.read(length)
        return json.loads(raw.decode("utf-8"))


    def lsp_request(proc, req_id, method, params):
        send_lsp(proc, {"jsonrpc": "2.0", "id": req_id, "method": method, "params": params})
        while True:
            msg = recv_lsp(proc)
            if msg.get("id") == req_id:
                return msg


    def lsp_pos(text, needle):
        idx = text.index(needle)
        before = text[:idx]
        line = before.count("\n")
        col = idx - (before.rfind("\n") + 1)
        return {"line": line, "character": col}


    LOCK_PROBES = """
/// Wait for the mutex.
pub fn lock_read(m: &Mutex<u32>): u32 {
    let g = m.lock();
    return *g.get();
}

/// Try once without waiting.
pub fn probe_free(m: &Mutex<u32>): void {
    discard m.lock_if_free();
}

/// A user's method with the same name.
pub struct Local { pub value: u32; }
/// Read with no synchronization.
pub fn Local.lock(): u32 { return self.value; }
"""


    GOLDEN_SOURCE = """/// Golden fixture for L5.4 derived contract cards.
module golden_cards;

import std::collection::ArrayList;
import std::memory::{AllocRef, Allocator, Layout};
import std::memory::core as mem;
import std::shared::Shared;
import std::string::String;
import std::sync::Mutex;
import std::task;
import std::thread;
import std::time::Duration;

/// 2D point value.
pub struct Point {
    /// X coordinate.
    pub x: i32;
    /// Y coordinate.
    pub y: i32;
}

/// Pure interface.
pub interface PureCheck {
    /// Returns true if valid.
    fn valid(): bool;
}

/// Non-allocating value constructor.
pub fn Point::new(x: i32, y: i32): Point {
    return Point { x: x, y: y };
}

/// Non-allocating empty collection constructor wrapper.
pub fn empty_list(): ArrayList<u8> {
    return ArrayList<u8>::new();
}

/// Non-allocating empty string constructor wrapper.
pub fn empty_string(): String {
    return String::new();
}

/// Explicit heap allocation via `new Point`.
pub fn alloc_point(x: i32, y: i32): own Point {
    return new Point { x: x, y: y };
}

/// Heap-allocated shared local reference (`!Transfer`).
pub fn make_shared(v: u32): Shared<u32> {
    return Shared<u32>::new(v);
}

/// Allocating string constructor wrapper.
pub fn make_text(): String {
    return String::from("agni");
}

/// Pre-allocated list wrapper (`with_capacity`).
pub fn sized_list(n: usize): ArrayList<u8> {
    return ArrayList<u8>::with_capacity(n);
}

/// Allocator-parameterized constructor (`using`).
pub fn in_list(alloc: AllocRef): ArrayList<u8> {
    return ArrayList<u8>::using(move alloc);
}

/// Panic-free wrapping arithmetic.
pub fn wrap_add(a: u32, b: u32): u32 {
    return a +% b;
}

/// Checked arithmetic that may panic on overflow.
pub fn checked_add(a: i32, b: i32): i32 {
    return a + b;
}

""" + LOCK_PROBES + """

/// Blocking OS thread sleep.
pub fn pause_ms(): void {
    thread::sleep(Duration::from_millis(1));
}

/// Panic-free, allocation-free transferable async fn.
pub async fn plain_async(x: u32): u32 {
    return x +% 1;
}

/// Regression test: blocking via non-extern std::task::block_on_spin.
pub fn spin_run(x: u32): u32 {
    return task::block_on_spin(plain_async(x));
}

/// Regression test: mutually recursive allocator partner declared before mut_b.
pub fn mut_a(n: i32): own Point {
    if (n > 0) {
        let prev = mut_b(n - 1);
        discard move prev;
    }
    return new Point { x: n, y: 0 };
}

/// Regression test: calls mut_a while mut_a is still active on first visit.
pub fn mut_b(n: i32): own Point {
    return mut_a(n - 1);
}

/// Local non-Transfer async fn.
@task::local
pub async fn local_async(s: Shared<u32>): u32 {
    return *s.get();
}

fn main(): void {}
"""


    class L54ContractCardsTests(unittest.TestCase):
        def setUp(self):
            work = tempfile.TemporaryDirectory(prefix="l5_4-")
            self.addCleanup(work.cleanup)
            self.root = Path(work.name)
            self.env = dict(
                os.environ,
                AGNI_DAEMON="off",
                AGNI_STD_CACHE=str(self.root / "std-cache"),
                AGNI_INTERNAL_SINK_CHECK="",
                AGNI_INTERNAL_BORROW_SMALL="",
            )
            self.env.pop("AGNI_DAEMON", None)

        def test_wait_contracts_across_targets(self):
            src = self.root / "probe.agni"
            src.write_text("module probe;\nimport std::sync::Mutex;\n" + LOCK_PROBES, encoding="utf-8")
            for target, backend in (("linux-x64", "posix"), ("macos-arm64", "posix"), ("windows-x64", "windows")):
                with self.subTest(target=target):
                    result = subprocess.run(
                        [str(AGNI), "doc", str(src), "--target", target, "--format", "json"],
                        cwd=self.root, env=self.env, capture_output=True, text=True, timeout=120,
                    )
                    self.assertEqual(result.returncode, 0, result.stderr)
                    cards = {
                        item["id"]: item["contract"]["blocks"]
                        for mod in json.loads(result.stdout)["modules"]
                        for item in mod["items"] if "contract" in item
                    }
                    self.assertEqual(cards["probe::lock_read"], "may")
                    self.assertEqual(cards["probe::probe_free"], "no")
                    self.assertEqual(cards["probe::Local.lock"], "no")
                    self.assertEqual(cards[f"std::sys::{backend}::futex_wait"], "may")
                    self.assertEqual(cards[f"std::sys::{backend}::futex_wake"], "no")

        def test_doc_json_and_html_100_percent_pub_fn_contracts(self):
            src = self.root / "main.agni"
            src.write_text(GOLDEN_SOURCE, encoding="utf-8")

            res = subprocess.run(
                [str(AGNI), "doc", str(src), "--format", "json"],
                cwd=self.root,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            data = json.loads(res.stdout)

            pub_fn_count = 0
            golden_seen = {}
            for mod in data["modules"]:
                for item in mod["items"]:
                    if item["visibility"] == "pub" and item["kind"] in ("fn", "method"):
                        pub_fn_count += 1
                        self.assertIn("contract", item, item["id"])
                        c = item["contract"]
                        self.assertEqual(set(c.keys()), {"alloc", "panics", "blocks", "thread"}, item["id"])
                        self.assertIn(c["alloc"], ("no", "may", "yes"), item["id"])
                        self.assertIn(c["panics"], ("no", "may", "yes"), item["id"])
                        self.assertIn(c["blocks"], ("no", "may", "yes"), item["id"])
                        self.assertIn(c["thread"], ("any", "transfer", "local"), item["id"])
                    if item["id"].startswith("golden_cards::"):
                        golden_seen[item["id"]] = item.get("contract")

            std_shared = _AGNI_REPO_ROOT / "stdlib" / "std" / "shared.agni"
            std_res = subprocess.run(
                [str(AGNI), "doc", str(std_shared), "--format", "json"],
                cwd=self.root,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertEqual(std_res.returncode, 0, std_res.stderr)
            std_data = json.loads(std_res.stdout)
            for mod in std_data["modules"]:
                for item in mod["items"]:
                    if item["visibility"] == "pub" and item["kind"] in ("fn", "method"):
                        pub_fn_count += 1
                        self.assertIn("contract", item, item["id"])
                        c = item["contract"]
                        self.assertEqual(set(c.keys()), {"alloc", "panics", "blocks", "thread"}, item["id"])
                        self.assertIn(c["alloc"], ("no", "may", "yes"), item["id"])
                        self.assertIn(c["panics"], ("no", "may", "yes"), item["id"])
                        self.assertIn(c["blocks"], ("no", "may", "yes"), item["id"])
                        self.assertIn(c["thread"], ("any", "transfer", "local"), item["id"])
                    if item["id"] == "std::shared::Shared::new":
                        golden_seen[item["id"]] = item.get("contract")

            std_task = _AGNI_REPO_ROOT / "stdlib" / "std" / "task.agni"
            task_res = subprocess.run(
                [str(AGNI), "doc", str(std_task), "--format", "json"],
                cwd=self.root,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertEqual(task_res.returncode, 0, task_res.stderr)
            task_data = json.loads(task_res.stdout)
            for mod in task_data["modules"]:
                for item in mod["items"]:
                    if item["id"] == "std::task::block_on_spin":
                        golden_seen[item["id"]] = item.get("contract")

            self.assertGreater(pub_fn_count, 50)

            # Golden assertions covering >= 10 representative pub fns (incl. alloc/non-alloc ctors + review regressions).
            expected_golden = {
                "golden_cards::Point::new": {"alloc": "no", "panics": "no", "blocks": "no", "thread": "any"},
                "golden_cards::empty_list": {"alloc": "no", "panics": "no", "blocks": "no", "thread": "any"},
                "golden_cards::empty_string": {"alloc": "no", "panics": "no", "blocks": "no", "thread": "any"},
                "golden_cards::alloc_point": {"alloc": "yes", "panics": "no", "blocks": "no", "thread": "any"},
                "golden_cards::make_shared": {"alloc": "yes", "panics": "may", "blocks": "no", "thread": "local"},
                "golden_cards::make_text": {"alloc": "may", "panics": "may", "blocks": "no", "thread": "any"},
                "golden_cards::sized_list": {"alloc": "may", "panics": "may", "blocks": "no", "thread": "any"},
                "golden_cards::in_list": {"alloc": "no", "panics": "no", "blocks": "no", "thread": "any"},
                "golden_cards::wrap_add": {"alloc": "no", "panics": "no", "blocks": "no", "thread": "any"},
                "golden_cards::checked_add": {"alloc": "no", "panics": "may", "blocks": "no", "thread": "any"},
                "golden_cards::lock_read": {"alloc": "no", "panics": "may", "blocks": "may", "thread": "any"},
                "golden_cards::pause_ms": {"alloc": "no", "panics": "may", "blocks": "may", "thread": "any"},
                "golden_cards::plain_async": {"alloc": "no", "panics": "no", "blocks": "no", "thread": "any"},
                "golden_cards::spin_run": {"alloc": "no", "panics": "no", "blocks": "may", "thread": "any"},
                "golden_cards::mut_a": {"alloc": "yes", "panics": "may", "blocks": "no", "thread": "any"},
                "golden_cards::mut_b": {"alloc": "yes", "panics": "may", "blocks": "no", "thread": "any"},
                "golden_cards::local_async": {"alloc": "no", "panics": "may", "blocks": "no", "thread": "local"},
                "std::shared::Shared::new": {"alloc": "yes", "panics": "may", "blocks": "no", "thread": "local"},
                "std::task::block_on_spin": {"alloc": "no", "panics": "no", "blocks": "may", "thread": "local"},
            }
            for sym_id, want in expected_golden.items():
                with self.subTest(golden=sym_id):
                    self.assertEqual(golden_seen.get(sym_id), want)

            # Render HTML via package mode (`agni doc`) so package modules render even when stdlib is imported.
            pkg_golden = self.root / "pkg_golden"
            (pkg_golden / "src").mkdir(parents=True)
            (pkg_golden / "agni.toml").write_text(
                '[package]\nname = "pkg_golden"\nversion = "0.1.0"\nentry = "src/main.agni"\n',
                encoding="utf-8",
            )
            (pkg_golden / "src" / "main.agni").write_text(GOLDEN_SOURCE, encoding="utf-8")
            site = self.root / "site"
            html_res = subprocess.run(
                [str(AGNI), "doc", "--manifest-path", str(pkg_golden / "agni.toml"), "--out", str(site)],
                cwd=pkg_golden,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertEqual(html_res.returncode, 0, html_res.stderr)
            golden_page = site / "m" / "golden_cards.html"
            self.assertTrue(golden_page.exists(), list(site.rglob("*.html")))
            parser = HtmlCardParser()
            parser.feed(golden_page.read_text(encoding="utf-8"))
            parser.close()
            self.assertEqual(parser.stack, [])
            for fn_name in ("empty_list", "empty_string", "alloc_point", "make_shared", "wrap_add", "checked_add"):
                self.assertIn(fn_name, parser.cards_by_id, parser.cards_by_id)
                card_text = parser.cards_by_id[fn_name]
                self.assertIn("alloc:", card_text)
                self.assertIn("panics:", card_text)
                self.assertIn("blocks:", card_text)
                self.assertIn("thread:", card_text)
            self.assertIn("alloc: yes", parser.cards_by_id["alloc_point"])
            self.assertIn("alloc: no", parser.cards_by_id["empty_list"])
            self.assertIn("blocks: may", parser.cards_by_id["lock_read"])
            self.assertIn("blocks: no", parser.cards_by_id["probe_free"])

            # Also verify type page renders method contract cards (`Point.new`).
            point_page = site / "t" / "golden_cards.Point.html"
            self.assertTrue(point_page.exists())
            point_parser = HtmlCardParser()
            point_parser.feed(point_page.read_text(encoding="utf-8"))
            point_parser.close()
            self.assertIn("new", point_parser.cards_by_id)
            self.assertIn("alloc: no", point_parser.cards_by_id["new"])

        def test_lsp_hover_shows_contract_card_on_pub_fn(self):
            src = self.root / "main.agni"
            text = (
                "module main;\n"
                "import std::sync::Mutex;\n"
                + LOCK_PROBES +
                "pub struct Point { pub x: i32; pub y: i32; }\n"
                "/// Non-allocating ctor.\n"
                "pub fn Point::new(x: i32, y: i32): Point { return Point { x: x, y: y }; }\n"
                "/// Explicit heap alloc.\n"
                "pub fn heap_point(x: i32, y: i32): own Point { return new Point { x: x, y: y }; }\n"
                "/// Checked add.\n"
                "pub fn add_checked(a: i32, b: i32): i32 { return a + b; }\n"
                "fn main(): void {\n"
                "    let p = Point::new(1, 2);\n"
                "    let q = heap_point(p.x, p.y);\n"
                "    discard add_checked(q.x, q.y);\n"
                "    let m = Mutex<u32>::new(0);\n"
                "    discard lock_read(&m);\n"
                "    probe_free(&m);\n"
                "}\n"
            )
            src.write_text(text, encoding="utf-8")
            doc_uri = src.resolve().as_uri()
            proc = subprocess.Popen(
                [str(AGNI), "lsp"],
                cwd=self.root,
                env=self.env,
                stdin=subprocess.PIPE,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
            )
            try:
                init = lsp_request(
                    proc, 1, "initialize", {"processId": None, "rootUri": self.root.resolve().as_uri(), "capabilities": {}}
                )
                self.assertIn("result", init)
                send_lsp(proc, {"jsonrpc": "2.0", "method": "initialized", "params": {}})
                send_lsp(
                    proc,
                    {
                        "jsonrpc": "2.0",
                        "method": "textDocument/didOpen",
                        "params": {"textDocument": {"uri": doc_uri, "languageId": "agni", "version": 1, "text": text}},
                    },
                )

                def hover_at(needle):
                    resp = lsp_request(
                        proc,
                        10,
                        "textDocument/hover",
                        {"textDocument": {"uri": doc_uri}, "position": lsp_pos(text, needle)},
                    )
                    return resp["result"]["contents"]["value"]

                h_ctor = hover_at("new(1, 2)")
                self.assertIn("Contract:", h_ctor)
                self.assertIn("`alloc=no`", h_ctor)
                self.assertIn("`panics=no`", h_ctor)
                self.assertIn("`blocks=no`", h_ctor)
                self.assertIn("`thread=any`", h_ctor)

                h_alloc = hover_at("heap_point(p.x")
                self.assertIn("Contract:", h_alloc)
                self.assertIn("`alloc=yes`", h_alloc)
                self.assertIn("`panics=no`", h_alloc)

                h_panic = hover_at("add_checked(q.x")
                self.assertIn("Contract:", h_panic)
                self.assertIn("`alloc=no`", h_panic)
                self.assertIn("`panics=may`", h_panic)

                self.assertIn("`blocks=may`", hover_at("lock_read(&m)"))
                self.assertIn("`blocks=no`", hover_at("probe_free(&m)"))

                lsp_request(proc, 99, "shutdown", {})
                send_lsp(proc, {"jsonrpc": "2.0", "method": "exit", "params": {}})
                proc.wait(timeout=10)
            finally:
                proc.kill()
                proc.communicate()

        def test_check_conventions_hidden_allocation_ld040(self):
            # 1. Clean package passes `agni doc --check-conventions`.
            clean_dir = self.root / "pkg_clean"
            (clean_dir / "src").mkdir(parents=True)
            (clean_dir / "agni.toml").write_text(
                '[package]\nname = "pkg_clean"\nversion = "0.1.0"\nentry = "src/main.agni"\n',
                encoding="utf-8",
            )
            (clean_dir / "src" / "main.agni").write_text(
                """/// Clean package.
module pkg_clean;

import std::collection::ArrayList;
import std::memory::{AllocRef, Allocator, Layout};

/// Clean value type.
pub struct Pair {
    /// First field.
    pub a: i32;
    /// Second field.
    pub b: i32;
}

/// Non-allocating value constructor.
pub fn Pair::new(a: i32, b: i32): Pair {
    return Pair { a: a, b: b };
}

/// Non-allocating empty buffer wrapper.
pub struct Buffer {
    bytes: ArrayList<u8>;
}

/// Non-allocating constructor.
pub fn Buffer::new(): Buffer {
    return Buffer { bytes: ArrayList<u8>::new() };
}

/// Explicit allocator constructor passes LD-040.
pub fn Buffer::using(alloc: AllocRef): Buffer {
    return Buffer { bytes: ArrayList<u8>::with_capacity_in(16, move alloc) };
}

/// Generic `<A: Allocator>` constructor passes LD-040 without false positive.
pub fn Pair::init<A: Allocator>(alloc: &A, a: i32, b: i32): own Pair {
    let layout = Layout::of<Pair>();
    discard alloc.alloc(layout);
    return new Pair { a: a, b: b };
}

/// Explicit `new Pair` allocation site.
pub fn alloc_pair(a: i32, b: i32): own Pair {
    return new Pair { a: a, b: b };
}

/// Entrypoint.
fn main(): void {
    let p = Pair::new(1, 2);
    let hp = alloc_pair(p.a, p.b);
    let b = Buffer::new();
    let heap = AllocRef::heap();
    let pi = Pair::init(&heap, 3, 4);
    let b2 = Buffer::using(AllocRef::heap());
    discard move hp;
    discard move pi;
    discard move b;
    discard move b2;
}
""",
                encoding="utf-8",
            )
            clean_res = subprocess.run(
                [str(AGNI), "doc", "--manifest-path", str(clean_dir / "agni.toml"), "--check-conventions", "--out", str(clean_dir / "doc-out")],
                cwd=clean_dir,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertEqual(clean_res.returncode, 0, (clean_res.stdout, clean_res.stderr))
            self.assertTrue((clean_dir / "doc-out" / "index.html").exists())

            # 2. Hidden-allocation constructors fail `agni doc --check-conventions` with [LD040].
            bad_dir = self.root / "pkg_bad"
            (bad_dir / "src").mkdir(parents=True)
            (bad_dir / "agni.toml").write_text(
                '[package]\nname = "pkg_bad"\nversion = "0.1.0"\nentry = "src/main.agni"\n',
                encoding="utf-8",
            )
            (bad_dir / "src" / "main.agni").write_text(
                """/// Package with hidden allocations inside constructors.
module pkg_bad;

import std::collection::ArrayList;
import std::shared::Shared;

/// Buffer with hidden pre-allocation in `new`.
pub struct BadCache {
    bytes: ArrayList<u8>;
}

/// Violates LD-040: allocates inside `.new()`.
pub fn BadCache::new(): BadCache {
    return BadCache { bytes: ArrayList<u8>::with_capacity(64) };
}

/// Box hiding `new HiddenHeap` behind `.new()`.
pub struct HiddenHeap {
    /// Payload.
    pub v: i32;
}

/// Violates LD-040: hides `new HiddenHeap` inside `.new()`.
pub fn HiddenHeap::new(v: i32): own HiddenHeap {
    return new HiddenHeap { v: v };
}

/// Wrapper hiding `Shared.new`.
pub struct BadShared {
    inner: Shared<i32>;
}

/// Violates LD-040: hides `Shared.new` allocation inside `.new()`.
pub fn BadShared::new(v: i32): BadShared {
    return BadShared { inner: Shared<i32>::new(v) };
}

/// Generic wrapper hiding `with_capacity` inside `.new()`.
pub struct BadGeneric<T> {
    items: ArrayList<T>;
}

/// Violates LD-040 on generic constructor.
pub fn BadGeneric::new(): BadGeneric<T> {
    return BadGeneric<T> { items: ArrayList<T>::with_capacity(8) };
}

/// Entrypoint.
fn main(): void {
    let a = BadCache::new();
    let b = HiddenHeap::new(3);
    let c = BadShared::new(4);
    let d = BadGeneric<i32>::new();
    discard move a;
    discard move b;
    discard move c;
    discard move d;
}
""",
                encoding="utf-8",
            )
            bad_res = subprocess.run(
                [str(AGNI), "doc", "--manifest-path", str(bad_dir / "agni.toml"), "--check-conventions", "--out", str(bad_dir / "doc-out")],
                cwd=bad_dir,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertNotEqual(bad_res.returncode, 0, (bad_res.stdout, bad_res.stderr))
            combined = bad_res.stdout + bad_res.stderr
            self.assertIn("LD040", combined, combined)
            for bad_ctor in ("BadCache.new", "HiddenHeap.new", "BadShared.new", "BadGeneric.new"):
                self.assertIn(bad_ctor, combined, combined)

            # Also verify `agni check --check-conventions` passes clean_dir and catches bad_dir.
            chk_clean = subprocess.run(
                [str(AGNI), "check", "--manifest-path", str(clean_dir / "agni.toml"), "--check-conventions"],
                cwd=clean_dir,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertEqual(chk_clean.returncode, 0, (chk_clean.stdout, chk_clean.stderr))
            chk_bad = subprocess.run(
                [str(AGNI), "check", "--manifest-path", str(bad_dir / "agni.toml"), "--check-conventions"],
                cwd=bad_dir,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertNotEqual(chk_bad.returncode, 0, (chk_bad.stdout, chk_bad.stderr))
            self.assertIn("LD040", chk_bad.stdout + chk_bad.stderr)

            # Verify direct compiler CLI passthrough: `agni doc --check-conventions` and
            # `agni check --check-conventions` (and build refusal E0005).
            cc_doc_clean = subprocess.run(
                [
                    str(AGNI),
                    "doc",
                    str(clean_dir / "src" / "main.agni"),
                    "--check-conventions",
                    "--out",
                    str(clean_dir / "cc-doc.json"),
                    "--cache-root",
                    str(clean_dir / ".agni" / "cc-cache"),
                ],
                cwd=clean_dir,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertEqual(cc_doc_clean.returncode, 0, (cc_doc_clean.stdout, cc_doc_clean.stderr))
            self.assertTrue((clean_dir / "cc-doc.json").exists())

            cc_doc_bad = subprocess.run(
                [
                    str(AGNI),
                    "doc",
                    str(bad_dir / "src" / "main.agni"),
                    "--check-conventions",
                    "--out",
                    str(bad_dir / "cc-doc.json"),
                    "--cache-root",
                    str(bad_dir / ".agni" / "cc-cache"),
                ],
                cwd=bad_dir,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertNotEqual(cc_doc_bad.returncode, 0, (cc_doc_bad.stdout, cc_doc_bad.stderr))
            cc_doc_out = cc_doc_bad.stdout + cc_doc_bad.stderr
            self.assertIn("LD040", cc_doc_out, cc_doc_out)
            for bad_ctor in ("BadCache.new", "HiddenHeap.new", "BadShared.new", "BadGeneric.new"):
                self.assertIn(bad_ctor, cc_doc_out, cc_doc_out)

            cc_chk_clean = subprocess.run(
                [
                    str(AGNI),
                    "check",
                    str(clean_dir / "src" / "main.agni"),
                    "--check-conventions",
                    "--cache-root",
                    str(clean_dir / ".agni" / "cc-cache"),
                ],
                cwd=clean_dir,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertEqual(cc_chk_clean.returncode, 0, (cc_chk_clean.stdout, cc_chk_clean.stderr))

            cc_chk_bad = subprocess.run(
                [
                    str(AGNI),
                    "check",
                    str(bad_dir / "src" / "main.agni"),
                    "--check-conventions",
                    "--format",
                    "json",
                    "--cache-root",
                    str(bad_dir / ".agni" / "cc-cache"),
                ],
                cwd=bad_dir,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertNotEqual(cc_chk_bad.returncode, 0, (cc_chk_bad.stdout, cc_chk_bad.stderr))
            chk_payload = json.loads(cc_chk_bad.stdout)
            self.assertIn("LD040", [d["code"] for d in chk_payload["diagnostics"]], chk_payload)

            cc_build_bad = subprocess.run(
                [
                    str(AGNI),
                    "build",
                    str(clean_dir / "src" / "main.agni"),
                    "--check-conventions",
                    "--format",
                    "json",
                    "--cache-root",
                    str(clean_dir / ".agni" / "cc-cache"),
                ],
                cwd=clean_dir,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertNotEqual(cc_build_bad.returncode, 0, (cc_build_bad.stdout, cc_build_bad.stderr))
            build_payload = json.loads(cc_build_bad.stdout)
            self.assertEqual([d["code"] for d in build_payload["diagnostics"]], ["E0005"], build_payload)

    return [("ContractCardsTests", L54ContractCardsTests)]


def _section_std_naming() -> list[tuple[str, type[unittest.TestCase]]]:
    """L5.5 stdlib naming sweep tests: rules 1-6 source invariants + runtime behavior verification."""

    import os
    from pathlib import Path
    import re
    import subprocess
    import sys
    import tempfile
    import unittest

    HERE = _AGNI_TESTS_DIR
    REPO = HERE.parent
    STD_DIR = REPO / "stdlib" / "std"
    EXE = ".exe" if os.name == "nt" else ""


    def find_bin(name: str, explicit: str | None = None) -> Path:
        if explicit:
            return Path(explicit).resolve()
        env_key = "AGNI_CLI"
        if env_val := os.environ.get(env_key):
            cand = Path(env_val)
            if cand.is_file():
                return cand.resolve()
        for cand in (
            REPO / "build-release" / f"{name}{EXE}",
            REPO / "build-debug" / f"{name}{EXE}",
            REPO / "build" / f"{name}{EXE}",
            REPO / "build" / "Release" / f"{name}{EXE}",
        ):
            if cand.is_file():
                return cand.resolve()
        raise RuntimeError(f"{name} binary not found")


    AGNI_EXE = get_compiler()


    def strip_comments_and_strings(src: str) -> str:
        """Remove // line comments, /* */ comments, and string literals for token scanning."""
        out = []
        i = 0
        n = len(src)
        while i < n:
            ch = src[i]
            if ch == "/" and i + 1 < n and src[i + 1] == "/":
                nl = src.find("\n", i)
                if nl == -1:
                    break
                out.append("\n")
                i = nl + 1
            elif ch == "/" and i + 1 < n and src[i + 1] == "*":
                end = src.find("*/", i + 2)
                if end == -1:
                    break
                out.append(" ")
                i = end + 2
            elif ch == "'":
                j = i + 1
                while j < n:
                    if src[j] == "\\" and j + 1 < n:
                        j += 2
                        continue
                    if src[j] == "'":
                        j += 1
                        break
                    j += 1
                out.append("''")
                i = j
            elif ch == '"':
                j = i + 1
                while j < n:
                    if src[j] == "\\" and j + 1 < n:
                        j += 2
                        continue
                    if src[j] == '"':
                        j += 1
                        break
                    j += 1
                out.append('""')
                i = j
            else:
                out.append(ch)
                i += 1
        return "".join(out)


    class SourceConventionTests(unittest.TestCase):
        def test_try_prefix_implies_fails_or_result(self):
            bad = []
            sig_re = re.compile(r"^pub\s+fn\s+(?:[A-Za-z0-9_<>,\s]+?\.)?(try_[A-Za-z0-9_]+)\b(.*)")
            for path in sorted(STD_DIR.rglob("*.agni")):
                lines = strip_comments_and_strings(path.read_text(encoding="utf-8")).splitlines()
                for lineno, raw in enumerate(lines, 1):
                    s = raw.strip()
                    m = sig_re.match(s)
                    if not m:
                        continue
                    sig = m.group(2)
                    j = lineno
                    while "{" not in sig and ";" not in sig and j < len(lines):
                        sig += " " + lines[j].strip()
                        j += 1
                    header = sig.split("{", 1)[0]
                    if "fails " not in header and "Result<" not in header:
                        # Non-blocking atomic/semaphore probes return bool or Option rather than a failure error.
                        rel_posix = path.as_posix()
                        if (m.group(1) == "try_reserve" and rel_posix.endswith("stdlib/std/memory/budget.agni")) or (
                            m.group(1) == "try_acquire" and rel_posix.endswith("stdlib/std/task/semaphore.agni")
                        ):
                            continue
                        bad.append(f"{path.relative_to(REPO)}:{lineno}: {m.group(1)}")
            self.assertEqual(bad, [], f"try_* functions without fails/Result: {bad}")

        def test_allocator_and_slot_naming_conventions(self):
            banned_in_std = re.compile(r"(?:\bfn\s+[^\(\{\n]*|\.|::)\b(new_in|empty_in|spawn_in)\b")
            hits = []
            for path in sorted(STD_DIR.rglob("*.agni")):
                code = strip_comments_and_strings(path.read_text(encoding="utf-8"))
                for lineno, line in enumerate(code.splitlines(), 1):
                    if m := banned_in_std.search(line):
                        # L10.4 flow-pinned Task slot API mandates `LocalExecutor.spawn_in(pin slot)` alongside `unsafe spawn_slot`.
                        if m.group(1) == "spawn_in" and path.as_posix().endswith("stdlib/std/task/local.agni") and "LocalExecutor.spawn_in" in line:
                            continue
                        # M1-S02 root-scoped temp builders take a `&Root` directory handle, not an allocator.
                        if m.group(1) == "new_in" and path.as_posix().endswith("stdlib/std/fs/root.agni"):
                            continue
                        hits.append(f"{path.relative_to(REPO)}:{lineno}: {m.group(1)}")
            self.assertEqual(hits, [], f"Legacy allocator/slot names remain: {hits}")

            # Verify heap-default + _in pairs exist on public APIs
            expected_pairs = [
                (STD_DIR / "fs.agni", "read_file", "read_file_in"),
                (STD_DIR / "process" / "command.agni", "Command.output", "Command.output_in"),
                (STD_DIR / "string" / "utf16.agni", "to_wide_nul", "to_wide_nul_in"),
                (STD_DIR / "json" / "file.agni", "load_reader", "load_reader_in"),
                (STD_DIR / "json" / "file.agni", "load_file", "load_file_in"),
                (STD_DIR / "crypto" / "password.agni", "verify", "verify_in"),
                (STD_DIR / "crypto" / "saslprep.agni", "prepare", "prepare_in"),
                (STD_DIR / "string" / "unicode.agni", "try_normalize", "try_normalize_in"),
            ]
            for path, default_fn, alloc_fn in expected_pairs:
                code = strip_comments_and_strings(path.read_text(encoding="utf-8"))
                self.assertIn(f"pub fn {default_fn}", code, f"missing {default_fn} in {path.name}")
                self.assertIn(f"pub fn {alloc_fn}", code, f"missing {alloc_fn} in {path.name}")

        def test_duration_time_fields_and_params(self):
            cookie_src = (STD_DIR / "http" / "cookie.agni").read_text(encoding="utf-8")
            message_src = (STD_DIR / "http" / "message.agni").read_text(encoding="utf-8")
            pool_src = (STD_DIR / "sql" / "pool.agni").read_text(encoding="utf-8")

            self.assertRegex(cookie_src, r"pub move fn SetCookie\.max_age\([^)]*:\s*Duration\)")
            self.assertRegex(message_src, r"pub fn alt_svc_value\([^)]*:\s*Duration\)")
            self.assertRegex(pool_src, r"pub sqlite_busy_timeout:\s*Duration;")
            self.assertNotIn("max_age_secs", message_src)
            self.assertNotIn("sqlite_busy_timeout_ms:", pool_src)

        def test_canonical_iterator_names(self):
            hash_map_src = strip_comments_and_strings((STD_DIR / "collection" / "hash_map.agni").read_text(encoding="utf-8"))
            frozen_src = strip_comments_and_strings((STD_DIR / "collection" / "frozen.agni").read_text(encoding="utf-8"))

            for expected in ("pub ref struct MapKeys<", "pub ref struct MapValues<", "pub ref struct MapValuesMut<"):
                self.assertIn(expected, hash_map_src)
            for old in ("pub ref struct Keys<", "pub ref struct Values<", "pub ref struct ValuesMut<"):
                self.assertNotIn(old, hash_map_src)

            for expected in ("pub ref struct FrozenMapKeys<", "pub ref struct FrozenMapValues<"):
                self.assertIn(expected, frozen_src)
            for old in ("pub ref struct FrozenKeys<", "pub ref struct FrozenValues<"):
                self.assertNotIn(old, frozen_src)

        def test_unique_domain_errors_and_describe(self):
            fmt_src = strip_comments_and_strings((STD_DIR / "fmt.agni").read_text(encoding="utf-8"))
            bare_errs = []
            err_names = {}
            missing_desc = []
            data_format_errors = {
                "stdlib/std/csv.agni",
                "stdlib/std/json/error.agni",
                "stdlib/std/toml/error.agni",
                "stdlib/std/xml/error.agni",
            }
            err_def_re = re.compile(r"^pub\s+(?:struct|enum|linear\s+struct)\s+([A-Za-z0-9_]*Error|FormatOverflow)\b(.*)")

            for path in sorted(STD_DIR.rglob("*.agni")):
                rel = path.relative_to(REPO).as_posix()
                txt = strip_comments_and_strings(path.read_text(encoding="utf-8"))
                lines = txt.splitlines()
                for lineno, raw in enumerate(lines, 1):
                    s = raw.strip()
                    if re.match(r"^pub\s+(?:struct|enum)\s+Error\b", s):
                        if rel not in data_format_errors:
                            bare_errs.append(f"{path.relative_to(REPO)}:{lineno}")
                    m = err_def_re.match(s)
                    if not m:
                        continue
                    name = m.group(1)
                    if name.endswith("Error") and not (name == "Error" and rel in data_format_errors):
                        err_names.setdefault(name, []).append(f"{path.relative_to(REPO)}:{lineno}")
                    hdr = m.group(2)
                    j = lineno
                    while "{" not in hdr and j < len(lines):
                        hdr += " " + lines[j].strip()
                        j += 1
                    hdr = hdr.split("{", 1)[0]
                    if "Describe" not in hdr and f"{name} impl Describe" not in txt and f"{name} impl Describe" not in fmt_src:
                        missing_desc.append(f"{path.relative_to(REPO)}:{lineno}: {name}")

            self.assertEqual(bare_errs, [], f"Bare public Error types remain: {bare_errs}")
            dups = {k: v for k, v in err_names.items() if len(v) > 1}
            self.assertEqual(dups, {}, f"Duplicate public Error names across std: {dups}")
            self.assertEqual(missing_desc, [], f"Error types missing fmt::Describe: {missing_desc}")

        def test_encoder_to_variants_exist(self):
            checks = [
                (STD_DIR / "encoding" / "base64.agni", ("encode_nopad_to", "encode_url_to", "encode_url_nopad_to")),
                (STD_DIR / "encoding" / "pem.agni", ("encode_to",)),
                (STD_DIR / "csv.agni", ("write_records_to",)),
                (STD_DIR / "xml" / "writer.agni", ("write_to",)),
            ]
            for path, names in checks:
                src = strip_comments_and_strings(path.read_text(encoding="utf-8"))
                for fn_name in names:
                    self.assertIn(f"pub fn {fn_name}", src, f"missing pub fn {fn_name} in {path.name}")


    class RuntimeBehaviorTests(unittest.TestCase):
        def setUp(self):
            work = tempfile.TemporaryDirectory(prefix="l5_5-")
            self.addCleanup(work.cleanup)
            self.root = Path(work.name)
            self.env = dict(
                os.environ,
                AGNI_DAEMON="off",
                AGNI_STD_CACHE=str(self.root / "std-cache"),
                AGNI_INTERNAL_SINK_CHECK="",
                AGNI_INTERNAL_BORROW_SMALL="",
            )
            self.env.pop("AGNI_DAEMON", None)

        def test_renamed_apis_and_encoders_compile_and_run(self):
            sample_file = (self.root / "sample.txt").as_posix()
            src_path = self.root / "main.agni"
            exe_path = self.root / f"main{EXE}"
            src_path.write_text(
                f"""module main;

    import std::collection::ArrayList;
    import std::collection::frozen::FrozenList;
    import std::collection::frozen::FrozenMap;
    import std::collection::frozen::FrozenMapKeys;
    import std::collection::frozen::FrozenMapValues;
    import std::collection::frozen::FrozenSet;
    import std::collection::hash_map::Map;
    import std::collection::hash_map::MapKeys;
    import std::collection::hash_map::MapValues;
    import std::collection::hash_map::MapValuesMut;
    import std::collection::small_list::SmallList;
    import std::encoding::base64;
    import std::csv;
    import std::encoding::pem;
    import std::xml::event::Attr;
    import std::xml::event::Event;
    import std::xml::writer as xmlw;
    import std::fmt::Buffer;
    import std::fs;
    import std::http::cookie::SetCookie;
    import std::io::ByteWriter;
    import std::io::error::ErrorKind;
    import std::io::error::IoError;
    import std::math;
    import std::memory::alloc_ref::AllocRef;
    import std::ops;
    import std::random::os as os_rng;
    import std::slice;
    import std::string::String;
    import std::string::utf16;
    import std::sync::Mutex;
    import std::sync::RwLock;
    import std::time::clock::ManualClock;
    import std::time::duration::Duration;
    import std::time::instant::Instant;

    fn main(): i32 {{
        // 1. try_ -> checked_* / *_if_free / ManualClock / os_rng
        let narrow_ok: u8? = (42 as i64).checked_to_u8();
        let narrow_bad: u8? = (300 as i64).checked_to_u8();
        assert((narrow_ok ?? 0) == 42, "checked_to_u8 in range");
        assert(narrow_bad == null, "checked_to_u8 overflow returns null");

        var arr: i32[3] = [10, 20, 30];
        if let pair = (&mut arr[..]).checked_get_two_mut(0, 2) {{
            *pair.first = 11;
            *pair.second = 33;
        }} else {{
            assert(false, "checked_get_two_mut distinct indices");
        }}
        assert(arr[0] == 11 && arr[2] == 33, "checked_get_two_mut updated elements");

        let mtx = Mutex<i32>::new(7);
        if let mg = mtx.lock_if_free() {{
            assert(*mg.get() == 7, "lock_if_free succeeded");
        }} else {{
            assert(false, "lock_if_free expected free lock");
        }}

        let rw = RwLock<i32>::new(99);
        if let rg = rw.read_if_free() {{
            assert(*rg.get() == 99, "read_if_free succeeded");
        }} else {{
            assert(false, "read_if_free expected guard");
        }}
        if let wg0 = rw.write_if_free() {{
            var wg = move wg0;
            *wg.get_mut() = 100;
        }} else {{
            assert(false, "write_if_free expected guard");
        }}

        var clk = ManualClock::zero();
        assert(clk.checked_advance(Duration::from_millis(50)), "ManualClock.checked_advance succeeded");

        var rng_buf: u8[16] = [0; 16];
        match os_rng::try_fill(&mut rng_buf) {{
            ok() => {{}},
            err(e) => {{
                var eb: u8[64] = [0; 64];
                var fbuf = Buffer::over(&mut eb);
                discard fbuf.try_write($"{{e}}");
                assert(fbuf.as_bytes().len() > 0, "RandomError formats via Describe");
            }},
        }}

        // 2. Allocator naming: SmallList.using, Frozen*.using, fs::read_file / read_file_in, utf16::to_wide_nul / _in
        var small = SmallList<i32, 4>::using(AllocRef::heap());
        small.push(1);
        assert(small.len() == 1, "SmallList.using works");

        let fl = FrozenList<i32>::using(AllocRef::heap());
        let fm = FrozenMap<String, i32>::using(AllocRef::heap());
        let fs_empty = FrozenSet<i32>::using(AllocRef::heap());
        assert(fl.len() == 0 && fm.len() == 0 && fs_empty.len() == 0, "Frozen*.using empty");

        match fs::write_file("{sample_file}", "abc".bytes()) {{
            ok() => {{}},
            err(_) => {{ assert(false, "write_file fixture failed"); }},
        }}
        match fs::read_file("{sample_file}") {{
            ok(bytes) => {{ assert(bytes.as_slice().eq("abc".bytes()), "read_file default heap"); }},
            err(_) => {{ assert(false, "read_file default heap failed"); }},
        }}
        match fs::read_file_in("{sample_file}", AllocRef::heap()) {{
            ok(bytes) => {{ assert(bytes.as_slice().eq("abc".bytes()), "read_file_in arena"); }},
            err(_) => {{ assert(false, "read_file_in arena failed"); }},
        }}

        match utf16::to_wide_nul("hi".bytes()) {{
            ok(wide_default) => {{ assert(wide_default.len() == 3, "utf16 to_wide_nul"); }},
            err(_) => {{ assert(false, "utf16 to_wide_nul failed"); }},
        }}
        match utf16::to_wide_nul_in("hi".bytes(), AllocRef::heap()) {{
            ok(wide_in) => {{ assert(wide_in.len() == 3, "utf16 to_wide_nul_in"); }},
            err(_) => {{ assert(false, "utf16 to_wide_nul_in failed"); }},
        }}

        // 3. Duration parameters
        let cookie = SetCookie::new("sid", "xyz").max_age(Duration::from_secs(60));
        match cookie.to_header_value() {{
            ok(hdr) => {{ assert(hdr.view().contains("Max-Age=60"), "SetCookie.max_age(Duration)"); }},
            err(_) => {{ assert(false, "SetCookie.to_header_value failed"); }},
        }}

        // 4. Iterator types
        var map = Map<i32, i32>::new();
        discard map.insert(1, 10);
        var mk: MapKeys<i32, i32> = map.keys();
        if let k = mk.next() {{
            assert(*k == 1, "MapKeys");
        }} else {{
            assert(false, "MapKeys expected entry");
        }}
        var mv: MapValues<i32, i32> = map.values();
        if let v = mv.next() {{
            assert(*v == 10, "MapValues");
        }} else {{
            assert(false, "MapValues expected entry");
        }}
        var mvm: MapValuesMut<i32, i32> = map.values_mut();
        assert(mvm.next() != null, "MapValuesMut");
        var fmk: FrozenMapKeys<String, i32> = fm.keys();
        assert(fmk.next() == null, "FrozenMapKeys");
        var fmv: FrozenMapValues<String, i32> = fm.values();
        assert(fmv.next() == null, "FrozenMapValues");

        // 5. Domain errors + Describe
        let io_e = IoError {{ kind: ErrorKind::not_found, code: 2 }};
        var desc_buf: u8[128] = [0; 128];
        var dbuf = Buffer::over(&mut desc_buf);
        discard dbuf.try_write($"{{io_e}}");
        assert(dbuf.as_bytes().len() > 0, "IoError Describe formatting");

        // 6. _to encoders
        var b64_long: u8[100] = [0xAB; 100];
        var b64_to_long = String::new();
        base64::encode_to(&mut b64_to_long, &b64_long);
        let b64_exp_long = base64::encode(&b64_long);
        assert(b64_to_long.view().bytes().eq(b64_exp_long.view().bytes()), "base64::encode_to >48B parity");

        var b64_np = String::new();
        base64::encode_nopad_to(&mut b64_np, "f".bytes());
        assert(b64_np.view().bytes().eq("Zg".bytes()), "base64::encode_nopad_to");

        var b64_u = String::new();
        base64::encode_url_to(&mut b64_u, "f".bytes());
        assert(b64_u.view().bytes().eq("Zg==".bytes()), "base64::encode_url_to");

        var b64_unp = String::new();
        base64::encode_url_nopad_to(&mut b64_unp, &b64_long);
        let b64_unp_exp = base64::encode_url_nopad(&b64_long);
        assert(b64_unp.view().bytes().eq(b64_unp_exp.view().bytes()), "base64::encode_url_nopad_to >48B parity");

        var pem_out = String::new();
        match pem::encode_to(&mut pem_out, "TEST", &b64_long) {{
            ok() => {{
                match pem::encode("TEST", &b64_long) {{
                    ok(pem_exp) => {{
                        assert(pem_out.view().bytes().eq(pem_exp.view().bytes()), "pem::encode_to >48B parity");
                    }},
                    err(_) => {{ assert(false, "pem::encode failed"); }},
                }}
            }},
            err(_) => {{ assert(false, "pem::encode_to failed"); }},
        }}

        var csv_bw = ByteWriter::new();
        var csv_recs: ArrayList<csv::Record> = ArrayList<csv::Record>::new();
        match csv::write_records_to(csv_recs.as_slice(), &mut csv_bw) {{
            ok() => {{}},
            err(_) => {{ assert(false, "csv::write_records_to failed"); }},
        }}

        var xml_bw = ByteWriter::new();
        var xml_evs: ArrayList<Event> = ArrayList<Event>::new();
        xml_evs.push(Event::start_element {{
            name: String::from("root"),
            attributes: ArrayList<Attr>::new(),
        }});
        xml_evs.push(Event::end_element {{ name: String::from("root") }});
        match xmlw::write_to(xml_evs.as_slice(), &mut xml_bw) {{
            ok() => {{
                let xbytes = (move xml_bw).into_bytes();
                match xmlw::to_string(xml_evs.as_slice()) {{
                    ok(expected) => {{
                        assert(xbytes.as_slice().eq(expected.view().bytes()), "xml::writer::write_to");
                    }},
                    err(_) => {{ assert(false, "xml::writer::to_string failed"); }},
                }}
            }},
            err(_) => {{ assert(false, "xml::writer::write_to failed"); }},
        }}

        return 0;
    }}
    """,
                encoding="utf-8",
            )
            build = subprocess.run(
                [str(AGNI_EXE), "build", str(src_path), "-o", str(exe_path), "--cache-root", str(self.root / "cache")],
                cwd=self.root,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertEqual(build.returncode, 0, (build.stdout, build.stderr))
            run = subprocess.run([str(exe_path)], cwd=self.root, capture_output=True, text=True, timeout=30)
            self.assertEqual(run.returncode, 0, (run.stdout, run.stderr))

        def test_duration_and_sql_options_typecheck(self):
            src_path = self.root / "check_opts.agni"
            src_path.write_text(
                """module main;

import std::http::message::alt_svc_value;
import std::sql::pool::PoolConfig;
import std::time::duration::Duration;

fn main() {
    let alt = alt_svc_value(8443, Duration::from_secs(120));
    discard move alt;

    var pcfg = PoolConfig::default();
    pcfg.sqlite_busy_timeout = Duration::from_secs(3);
    discard move pcfg;
}
""",
                encoding="utf-8",
            )
            res = subprocess.run(
                [str(AGNI_EXE), "check", "-j", "1", str(src_path), "--cache-root", str(self.root / "cache")],
                cwd=self.root,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertEqual(res.returncode, 0, (res.stdout, res.stderr))

    return [("SourceConventionTests", SourceConventionTests), ("RuntimeBehaviorTests", RuntimeBehaviorTests)]


def _section_std_consolidation() -> list[tuple[str, type[unittest.TestCase]]]:
    """L5.6 stdlib consolidation tests: stream BufRead/Flush, deleted wrappers, helper deduplication."""

    import os
    from pathlib import Path
    import re
    import subprocess
    import sys
    import tempfile
    import unittest

    HERE = _AGNI_TESTS_DIR
    REPO = HERE.parent
    STD_DIR = REPO / "stdlib" / "std"
    FIXTURES_DIR = REPO / "tests" / "fixtures"
    EXE = ".exe" if os.name == "nt" else ""


    def find_bin(name: str, explicit: str | None = None) -> Path:
        if explicit:
            return Path(explicit).resolve()
        env_key = "AGNI_CLI"
        if env_val := os.environ.get(env_key):
            cand = Path(env_val)
            if cand.is_file():
                return cand.resolve()
        for cand in (
            REPO / "build-release" / f"{name}{EXE}",
            REPO / "build-debug" / f"{name}{EXE}",
            REPO / "build" / f"{name}{EXE}",
            REPO / "build" / "Release" / f"{name}{EXE}",
        ):
            if cand.is_file():
                return cand.resolve()
        raise RuntimeError(f"{name} binary not found")


    AGNI_EXE = get_compiler()


    def strip_comments_and_strings(src: str) -> str:
        """Remove // line comments, /* */ comments, and "..." literals to scan code tokens."""
        out = []
        i = 0
        n = len(src)
        while i < n:
            ch = src[i]
            if ch == "/" and i + 1 < n and src[i + 1] == "/":
                nl = src.find("\n", i)
                if nl == -1:
                    break
                out.append("\n")
                i = nl + 1
            elif ch == "/" and i + 1 < n and src[i + 1] == "*":
                end = src.find("*/", i + 2)
                if end == -1:
                    break
                out.append(" ")
                i = end + 2
            elif ch == '"':
                j = i + 1
                while j < n:
                    if src[j] == "\\" and j + 1 < n:
                        j += 2
                        continue
                    if src[j] == '"':
                        j += 1
                        break
                    j += 1
                out.append('""')
                i = j
            else:
                out.append(ch)
                i += 1
        return "".join(out)


    class SourceHygieneTests(unittest.TestCase):
        def test_deleted_public_wrappers_absent_from_stdlib_and_fixtures(self):
            forbidden = re.compile(r"\b(SqlCancel|AsyncIoResult|AsyncTlsResult|cancel_handle)\b")
            hits = []
            for root in (STD_DIR, FIXTURES_DIR):
                for path in sorted(root.rglob("*.agni")):
                    code = strip_comments_and_strings(path.read_text(encoding="utf-8"))
                    for lineno, line in enumerate(code.splitlines(), 1):
                        if m := forbidden.search(line):
                            hits.append(f"{path.relative_to(REPO)}:{lineno}: {m.group(1)}")
            self.assertEqual(hits, [], f"Forbidden wrapper symbols remain: {hits}")

        def test_duplicate_private_helpers_eliminated(self):
            banned_defs = re.compile(
                r"^\s*(?:pub\s+)?fn\s+[A-Za-z0-9_]*\b("
                r"hex_val|hex_nibble|nibble_val|hex_lower|hex_digit_lower|"
                r"append_base64_into|base64_encode_bytes"
                r")\b"
            )
            hits = []
            for path in sorted(STD_DIR.rglob("*.agni")):
                rel = path.relative_to(REPO).as_posix()
                for lineno, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
                    if m := banned_defs.search(line):
                        hits.append(f"{rel}:{lineno}: {m.group(0).strip()}")
            self.assertEqual(hits, [], f"Duplicate helper definitions remain: {hits}")

        def test_canonical_stream_surfaces_present(self):
            bufread_files = []
            for path in sorted(STD_DIR.rglob("*.agni")):
                txt = path.read_text(encoding="utf-8")
                if re.search(r"^\s*pub\s+interface\s+BufRead\b", txt, re.M):
                    bufread_files.append(path.relative_to(REPO).as_posix())
            self.assertEqual(bufread_files, ["stdlib/std/io/stream.agni"])

            fs_txt = (STD_DIR / "fs" / "root.agni").read_text(encoding="utf-8")
            self.assertRegex(fs_txt, r"pub\s+struct\s+File\s*:[\s\S]*?\bFlush\b")
            self.assertRegex(fs_txt, r"pub\s+mut\s+fn\s+File\.flush\b")
            self.assertTrue((REPO / "docs" / "architecture" / "std-consolidation.md").is_file())

        def test_sql_query_control_deadline_and_drop_cleanup(self):
            ctl_txt = (STD_DIR / "sql" / "control.agni").read_text(encoding="utf-8")
            self.assertIn("ctl.downgrade()", ctl_txt)
            self.assertIn("weak.upgrade()", ctl_txt)
            self.assertRegex(ctl_txt, r"fn\s+QueryControl\.is_bound_cancelled\b[\s\S]*?c\.reason\(\)\s*!=\s*null")
            self.assertRegex(ctl_txt, r"r\s*==\s*\.deadline_exceeded[\s\S]*?self\.timed_out\.store\(1\)")

            conn_files = [
                STD_DIR / "sql" / "testing.agni",
            ]
            for path in conn_files:
                txt = path.read_text(encoding="utf-8")
                self.assertRegex(
                    txt,
                    r"drop\s+fn\s+FakeDriver\([^)]*\)\s*\{[\s\S]*?QueryControl::clear_context\(",
                    f"{path.relative_to(REPO)} drop fn missing QueryControl.clear_context",
                )


    class RuntimeConsolidationTests(unittest.TestCase):
        def test_buffered_line_utf8_boundaries(self):
            fixture = FIXTURES_DIR / "io_buffered_lines.agni"
            for opt in (0, 2):
                with self.subTest(opt=opt), tempfile.TemporaryDirectory(prefix="io_lines_") as tmp:
                    result = subprocess.run(
                        [AGNI_EXE, "run", fixture, f"--opt-level={opt}", "--no-daemon",
                         "--cache-root", Path(tmp) / "cache"],
                        cwd=tmp,
                        env=dict(os.environ, AGNI_STD_CACHE="off", AGNI_COLOR="never"),
                        capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=120,
                    )
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

        def test_end_to_end_consolidated_io_helpers_and_context_cancel(self):
            crux_src = r'''
module main;

import std::atomic::Atomic;
import std::collection::ArrayList;
import std::context::CancelSource;
import std::encoding::base64;
import std::encoding::hex;
import std::fs;
import std::io;
import std::io::BufRead;
import std::io::BufReader;
import std::io::Flush;
import std::io::SliceReader;
import std::io::Write;
import std::io::read_line;
import std::io::read_until;
import std::memory;
import std::memory::AllocError;
import std::memory::AllocRef;
import std::memory::Allocator;
import std::memory::Heap;
import std::memory::Layout;
import std::net::addr::SocketAddr;
import std::net::async_tcp::AsyncTcpStream;
import std::path::Path;
import std::string::String;
import std::string::StringView;
import std::string::ascii;
import std::sync::AtomicShared;
import std::task::reactor::OsReactor;
import std::thread;
import std::time::Duration;

struct CountingHeap: unsafe Allocator {
    count: Atomic<usize>;
}

fn CountingHeap.alloc(layout: Layout): u8* fails AllocError {
    discard self.count.fetch_add_wrapping(1);
    let h = Heap {};
    return h.alloc(layout);
}

unsafe fn CountingHeap.free(block: u8*, layout: Layout) {
    unsafe {
        let h = Heap {};
        h.free(block, layout);
    }
}

unsafe fn CountingHeap.realloc(block: u8*, old: Layout, new_size: usize): u8* fails AllocError {
    discard self.count.fetch_add_wrapping(1);
    unsafe {
        let h = Heap {};
        return h.realloc(block, old, new_size);
    }
}

fn write_and_flush_generic<ref W: Write + Flush>(w: &mut W, data: Slice<u8>): bool {
    match io::write_all(w, data) {
        ok() => {},
        err(_) => { return false; },
    }
    match w.flush() {
        ok() => { return true; },
        err(_) => { return false; },
    }
}

fn collect_lines_generic<ref R: BufRead>(r: &mut R): ArrayList<String> {
    var lines = ArrayList<String>::new();
    while (true) {
        var line = String::new();
        match read_line(r, &mut line) {
            ok(n) => {
                if (n == 0) {
                    break;
                }
                lines.push(move line);
            },
            err(_) => { break; },
        }
    }
    return move lines;
}

fn test_io_bufread_and_flush(): i32 {
    let payload = "alpha\nbeta\ngamma";
    let tmp_path = Path::from("__TMP_FILE__");
    {
        var f = match fs::File::create(&tmp_path) {
            ok(file) => move file,
            err(_) => { return 11; },
        };
        if (!write_and_flush_generic(&mut f, payload.bytes())) {
            return 12;
        }
        match f.flush() {
            ok() => {},
            err(_) => { return 13; },
        }
    }

    let counter = AtomicShared<CountingHeap>::new(CountingHeap { count: Atomic<usize>::new(0) });
    let alloc = AllocRef::shared(counter.clone());
    var rf = match fs::File::open(&tmp_path) {
        ok(file) => move file,
        err(_) => { return 14; },
    };
    var br = BufReader::with_capacity_in(4, move rf, move alloc);
    if (br.allocator().is_heap()) {
        return 15;
    }
    let file_lines = collect_lines_generic(&mut br);
    var rf2 = match fs::File::open(&tmp_path) {
        ok(file) => move file,
        err(_) => {
            discard fs::remove_file(&tmp_path);
            return 22;
        },
    };
    var br2 = BufReader::using(move rf2, AllocRef::heap());
    if (!br2.allocator().is_heap()) {
        discard fs::remove_file(&tmp_path);
        return 22;
    }
    var bytes2 = ArrayList<u8>::new();
    match br2.read_until(b'\n', &mut bytes2) {
        ok(n) => {
            if (n != 6 || bytes2.as_slice()[0] != b'a' || bytes2.as_slice()[5] != b'\n') {
                discard fs::remove_file(&tmp_path);
                return 23;
            }
        },
        err(_) => {
            discard fs::remove_file(&tmp_path);
            return 24;
        },
    }
    discard fs::remove_file(&tmp_path);
    if (counter.get().count.load() == 0) {
        return 16;
    }
    if (file_lines.len() != 3) {
        return 17;
    }
    if (file_lines[0].view() != "alpha\n" || file_lines[1].view() != "beta\n" || file_lines[2].view() != "gamma") {
        return 18;
    }

    var sr = SliceReader::new("one,two".bytes());
    var part = ArrayList<u8>::new();
    match read_until(&mut sr, b',', &mut part) {
        ok(n) => {
            if (n != 4) {
                return 19;
            }
        },
        err(_) => { return 20; },
    }
    let rem_lines = collect_lines_generic(&mut sr);
    if (rem_lines.len() != 1 || rem_lines[0].view() != "two") {
        return 21;
    }
    return 0;
}

fn test_canonical_ascii_hex_base64(): i32 {
    if (!ascii::is_ows(b' ') || !b'\t'.is_ascii_ows() || ascii::is_ows(b'x')) {
        return 30;
    }
    let ows_trimmed = ascii::trim_ows(" \t hi \t ".bytes());
    if (!ascii::bytes_eq_ignore_ascii_case(ows_trimmed, "HI".bytes())) {
        return 31;
    }
    let sv: StringView = "Content-Encoding: gzip";
    if (!sv.contains_ignore_ascii_case("ENCODING: GZIP") || sv.contains_ignore_ascii_case("deflate")) {
        return 32;
    }
    if let v = b'F'.hex_value() {
        if (v != 15) { return 33; }
    } else {
        return 33;
    }
    if ((0x3A as u8).to_hex_lower() != b'a' || (0x3A as u8).to_hex_upper() != b'A') {
        return 34;
    }
    if let parsed = ascii::parse_u64_strict("42069".bytes()) {
        if (parsed != 42069) { return 35; }
    } else {
        return 35;
    }
    if (ascii::parse_u64_strict("12x".bytes()) != null) {
        return 36;
    }

    var hex_bytes = ArrayList<u8>::new();
    let raw_hex1: u8[2] = [0x0F, 0xA0];
    let raw_hex2: u8[2] = [0xDE, 0xAD];
    hex::append_lower(&mut hex_bytes, raw_hex1[..]);
    var hex_str = String::new();
    hex::encode_to_string(&mut hex_str, raw_hex2[..]);
    if (hex_bytes.as_slice().len() != 4 || hex_bytes.as_slice()[0] != b'0' || hex_bytes.as_slice()[3] != b'0' || hex_str.view() != "dead") {
        return 37;
    }

    var b64_str = String::new();
    base64::encode_to(&mut b64_str, "hi!".bytes());
    var b64_bytes = ArrayList<u8>::new();
    base64::encode_bytes_to(&mut b64_bytes, "hi!".bytes());
    if (b64_str.view() != "aGkh" || b64_bytes.as_slice().len() != 4) {
        return 38;
    }
    return 0;
}

fn test_async_tcp_result_direct(): i32 {
    var rx = match OsReactor::new() {
        ok(r) => move r,
        err(_) => { return 60; },
    };
    let cs = CancelSource::new();
    cs.cancel();
    let ctx = cs.context();
    let addr = SocketAddr::v4(127, 0, 0, 1, 1);
    match rx.block_on(AsyncTcpStream::connect(&ctx, addr)) {
        ok(res) => {
            match move res {
                ok(_) => { return 61; },
                err(e) => {
                    match e.kind {
                        .cancelled => {},
                        _ => { return 62; },
                    }
                },
            }
        },
        err(_) => { return 63; },
    }
    return 0;
}

fn main(): i32 {
    let rc1 = test_io_bufread_and_flush();
    if (rc1 != 0) { return rc1; }
    let rc2 = test_canonical_ascii_hex_base64();
    if (rc2 != 0) { return rc2; }
    let rc4 = test_async_tcp_result_direct();
    if (rc4 != 0) { return rc4; }
    return 0;
}
'''
            with tempfile.TemporaryDirectory(prefix="l5_6_consol_") as tmp:
                tmp_path = Path(tmp)
                data_file = (tmp_path / "l56_data.txt").as_posix()
                src_path = tmp_path / "l5_6_test.agni"
                exe_path = tmp_path / f"l5_6_test{EXE}"
                src_path.write_text(crux_src.replace("__TMP_FILE__", data_file), encoding="utf-8")

                env = dict(os.environ)
                env["AGNI_DAEMON"] = "off"
                env["AGNI_STD_CACHE"] = "off"
                env["AGNI_COLOR"] = "never"

                build = subprocess.run(
                    [str(AGNI_EXE), "build", str(src_path), "-o", str(exe_path)],
                    cwd=str(REPO),
                    env=env,
                    capture_output=True,
                    text=True,
                    encoding="utf-8",
                    errors="replace",
                    timeout=240,
                )
                self.assertEqual(
                    build.returncode,
                    0,
                    f"agni build failed:\nSTDOUT:\n{build.stdout}\nSTDERR:\n{build.stderr}",
                )
                run = subprocess.run(
                    [str(exe_path)],
                    cwd=str(REPO),
                    env=env,
                    capture_output=True,
                    text=True,
                    encoding="utf-8",
                    errors="replace",
                    timeout=60,
                )
                self.assertEqual(
                    run.returncode,
                    0,
                    f"l5_6_test exited {run.returncode}\nSTDOUT:\n{run.stdout}\nSTDERR:\n{run.stderr}",
                )

        def test_sql_context_and_deleted_symbols_typecheck(self):
            pos_src = """
module main;

import std::context::CancelSource;
import std::context::Context;
import std::net::async_tcp::AsyncTcpStream;
import std::net::async_tls::TlsConnectOp;
import std::sql;
import std::sql::testing::FakeServer;
import std::time::Duration;

fn check_api(srv: &FakeServer) fails sql::SqlError {
    var conn = srv.connect();
    let cs = CancelSource::new();
    let ctx = cs.context();
    conn.set_context(&ctx);
    let empty: sql::SqlParam[0] = [];
    discard try conn.scalar<i64>("SELECT 1", &empty);
    conn.clear_context();
    let dl_ctx = Context::timeout(Duration::from_millis(5));
    conn.set_context(&dl_ctx);
    discard try conn.set_query_timeout(Duration::from_millis(10));
    return ok();
}

fn check_tls_type(_op: TlsConnectOp<AsyncTcpStream>?) {}

fn main(): i32 {
    return 0;
}
"""
            neg_cases = {
                "SqlCancel": "module main; import std::sql::SqlCancel; fn main(): i32 { return 0; }\n",
                "AsyncIoResult": "module main; import std::net::async_tcp::AsyncIoResult; fn main(): i32 { return 0; }\n",
                "AsyncTlsResult": "module main; import std::net::async_tls::AsyncTlsResult; fn main(): i32 { return 0; }\n",
                "cancel_handle": (
                    "module main; import std::sql::testing::FakeServer; "
                    "fn f(s: &FakeServer) fails std::sql::SqlError { "
                    "var c = try s.connect(); discard c.cancel_handle(); return ok(); }\n"
                    "fn main(): i32 { return 0; }\n"
                ),
            }
            env = dict(os.environ)
            env["AGNI_DAEMON"] = "off"
            env["AGNI_STD_CACHE"] = "off"
            env["AGNI_COLOR"] = "never"

            with tempfile.TemporaryDirectory(prefix="l5_6_chk_") as tmp:
                tmp_path = Path(tmp)
                pos_path = tmp_path / "pos.agni"
                pos_path.write_text(pos_src, encoding="utf-8")
                res = subprocess.run(
                    [str(AGNI_EXE), "check", str(pos_path)],
                    cwd=str(REPO),
                    env=env,
                    capture_output=True,
                    text=True,
                    encoding="utf-8",
                    errors="replace",
                    timeout=120,
                )
                self.assertEqual(
                    res.returncode,
                    0,
                    f"positive typecheck failed:\nSTDOUT:\n{res.stdout}\nSTDERR:\n{res.stderr}",
                )

                for name, src in neg_cases.items():
                    neg_path = tmp_path / f"neg_{name}.agni"
                    neg_path.write_text(src, encoding="utf-8")
                    nres = subprocess.run(
                        [str(AGNI_EXE), "check", str(neg_path)],
                        cwd=str(REPO),
                        env=env,
                        capture_output=True,
                        text=True,
                        encoding="utf-8",
                        errors="replace",
                        timeout=120,
                    )
                    self.assertNotEqual(
                        nres.returncode,
                        0,
                        f"deleted symbol {name} still accepted by agni check",
                    )

    return [("SourceHygieneTests", SourceHygieneTests), ("RuntimeConsolidationTests", RuntimeConsolidationTests)]


def _section_driver_decoupling() -> list[tuple[str, type[unittest.TestCase]]]:
    """L5.7 Part 2: Verify std::sql/std::http decoupling and extracted package isolation.

Verifies:
1. All extracted driver/policy modules (`sql/{sqlite,odbc,table,pg,mysql,tds,...}`,
   `net/{quic,smtp}`, `http/{h3,conditional}`, `sys/vendor/{sqlite,ngtcp2}`, `validate`,
   `jobs`) are removed from `stdlib/std/`.
2. `import std::sql`, `import std::sql::pool`, `import std::sql::async_sql`,
   `import std::sql::conn`, `import std::http`, and `import std::http::message` check and build
   with ZERO driver or `sqlite`/`ngtcp2` dependencies under an empty vendor root.
3. Extracted packages (`sql-sqlite`, `sql-odbc`, `sql-wire`, `sql-table`, `quic`, `http3`, `smtp`,
   `validate`, `jobs`, `http-conditional`) in `agni-packages` check cleanly and run end-to-end
   (`sql_sqlite::open_memory_pool` + `jobs::scope` S1-S2 borrow + `http_conditional` + `validate`).

Usage:
  python -I tests/test_l5_7_driver_decoupling.py [<agni>] [<work_dir>]
"""
    import json
    import os
    import re
    import shutil
    import subprocess
    import sys
    from pathlib import Path

    HERE = _AGNI_TESTS_DIR
    REPO = HERE.parent
    sys.path.insert(0, str(HERE))
    from package_plan import find_packages_root  # noqa: E402

    EXE = ".exe" if os.name == "nt" else ""

    FORBIDDEN_SQL_DRIVER_FRAGMENTS = (
        "/sql/pg/",
        "/sql/mysql/",
        "/sql/tds/",
        "/sql/sqlite.agni",
        "/sql/odbc.agni",
        "/sql/wire/conn.agni",
        "/sql/async_sql/pg.agni",
        "/sql/async_sql/mysql.agni",
        "/sql/async_sql/tds.agni",
        "/sys/vendor/sqlite.agni",
    )


    def find_agni(explicit=None):
        cands: list[Path] = []
        if explicit:
            cands.append(Path(explicit).resolve())
        if raw := os.environ.get("AGNI_CLI", "").strip():
            cands.append(Path(raw).expanduser().resolve())
        cands.extend((
            REPO / "build-release" / f"agni{EXE}",
            REPO / "build" / f"agni{EXE}",
            REPO / "build" / "Release" / f"agni{EXE}",
        ))
        for cand in cands:
            if cand.is_file():
                return cand
        raise RuntimeError("agni binary not found")


    def find_vendor_stage(agni):
        cands: list[Path] = []
        if raw := os.environ.get("AGNI_INTERNAL_VENDOR_ROOT", "").strip():
            cands.append(Path(raw).expanduser().resolve())
        cands.extend((
            agni.parent / "vendor-stage",
            agni.parent.parent / "vendor-stage",
            REPO / "build-release" / "vendor-stage",
        ))
        if len(REPO.parents) > 1:
            cands.append(REPO.parents[1] / "cairn" / "build-release" / "vendor-stage")
        for cand in cands:
            if (cand / "sqlite" / "DEPS").is_file():
                return cand
        return None


    def run_agni(agni, args, env_extra=None, cwd=None):
        env = dict(os.environ)
        for key in (
            "AGNI_INTERNAL_VENDOR_LINKS",
            "AGNI_INTERNAL_VENDOR_ROOT",
            "AGNI_INTERNAL_LINK_LINE",
        ):
            env.pop(key, None)
        env["AGNI_STD_CACHE"] = "off"
        if env_extra:
            env.update(env_extra)
        return subprocess.run(
            [str(agni), *args],
            capture_output=True,
            text=True,
            timeout=300,
            cwd=str(cwd) if cwd else None,
            env=env,
        )


    def parse_depfile(dep_path: Path) -> list[str]:
        text = dep_path.read_text(encoding="utf-8")
        # Depfile starts with "<target>: \\" followed by indented paths.
        lines = text.splitlines()[1:]
        paths = []
        for line in lines:
            cleaned = line.strip()
            if cleaned.endswith("\\"):
                cleaned = cleaned[:-1].strip()
            if cleaned:
                paths.append(cleaned.replace("\\", "/").lower())
        return paths


    def check_sql_deps(agni: Path, work: Path, label: str, code: str) -> int:
        case_dir = work / label
        case_dir.mkdir(parents=True, exist_ok=True)
        src = case_dir / "main.agni"
        dep = case_dir / f"{label}.d"
        src.write_text(code, encoding="utf-8")
        res = run_agni(
            agni,
            [
                "check",
                str(src),
                "--std-root",
                str(REPO / "stdlib"),
                "--emit-deps",
                str(dep),
                "--no-daemon",
            ],
        )
        assert res.returncode == 0, f"{label} check failed:\n{res.stdout}\n{res.stderr}"
        deps = parse_depfile(dep)
        bad = [
            p
            for p in deps
            if any(frag in p for frag in FORBIDDEN_SQL_DRIVER_FRAGMENTS)
        ]
        assert not bad, f"{label} unexpectedly pulled concrete SQL driver deps:\n{bad}"
        return len(deps)


    def main():
        agni = find_agni(sys.argv[1] if len(sys.argv) > 1 else None)
        work = (
            get_work_dir()
            if len(sys.argv) > 2
            else (REPO / "build-release" / "test-l5-7")
        )
        shutil.rmtree(work, ignore_errors=True)
        work.mkdir(parents=True)

        # 1b. Extracted modules must be absent from stdlib/std.
        removed_paths = (
            "sql/sqlite.agni",
            "sql/odbc.agni",
            "sql/table.agni",
            "sql/pg/conn.agni",
            "sql/mysql/conn.agni",
            "sql/tds/conn.agni",
            "sql/wire/conn.agni",
            "sql/async_sql/pg.agni",
            "sql/async_sql/mysql.agni",
            "sql/async_sql/tds.agni",
            "net/quic.agni",
            "net/smtp.agni",
            "http/h3.agni",
            "http/conditional.agni",
            "sys/vendor/sqlite.agni",
            "sys/vendor/ngtcp2.agni",
            "validate.agni",
            "jobs.agni",
        )
        for rel in removed_paths:
            assert not (REPO / "stdlib" / "std" / rel).exists(), f"extracted file still in std: {rel}"

        # 1. std::sql::{..., pool, async_sql, conn} check with ZERO concrete driver deps.
        sql_n = check_sql_deps(
            agni,
            work,
            "sql_root",
            "module app;\n"
            "import std::sql;\n"
            "fn touch(c: &sql::Connection) { discard c; }\n"
            "fn main(): i32 { return 0; }\n",
        )
        pool_n = check_sql_deps(
            agni,
            work,
            "sql_pool",
            "module app;\n"
            "import std::sql::pool::PoolConfig;\n"
            "fn main(): i32 {\n"
            "    let cfg = PoolConfig::default();\n"
            "    if (cfg.max_size == 0) { return 1; }\n"
            "    return 0;\n"
            "}\n",
        )
        async_n = check_sql_deps(
            agni,
            work,
            "sql_async",
            "module app;\n"
            "import std::sql::async_sql::AsyncConnection;\n"
            "import std::sql::async_sql::driver::AsyncConnector;\n"
            "fn touch(c: &AsyncConnector) { discard c; }\n"
            "fn main(): i32 { return 0; }\n",
        )
        conn_n = check_sql_deps(
            agni,
            work,
            "sql_conn",
            "module app;\n"
            "import std::sql::conn::Connection;\n"
            "import std::sql::conn::SqlExecutor;\n"
            "fn is_broken(c: &Connection): bool { return c.is_broken(); }\n"
            "fn main(): i32 { return 0; }\n",
        )

        # 2. std::http::message::alt_svc_value builds & links cleanly with ZERO vendor root / ngtcp2.
        empty_vendor = work / "empty_vendor"
        empty_vendor.mkdir()
        http_dir = work / "http_altsvc"
        http_dir.mkdir()
        http_src = http_dir / "main.agni"
        http_dep = http_dir / "http_altsvc.d"
        http_exe = http_dir / f"http_altsvc{EXE}"
        http_link = http_dir / "http_altsvc.link"
        http_cache = http_dir / "cache"
        http_src.write_text(
            "module app;\n"
            "import std::http::message::alt_svc_value;\n"
            "import std::time::duration::Duration;\n"
            "fn main(): i32 {\n"
            "    let s = alt_svc_value(443, Duration::from_secs(86400));\n"
            "    if (s == \"h3=\\\":443\\\"; ma=86400\") { return 0; }\n"
            "    return 1;\n"
            "}\n",
            encoding="utf-8",
        )
        chk_http = run_agni(
            agni,
            [
                "check",
                str(http_src),
                "--std-root",
                str(REPO / "stdlib"),
                "--emit-deps",
                str(http_dep),
                "--no-daemon",
            ],
        )
        assert chk_http.returncode == 0, f"http_altsvc check failed:\n{chk_http.stdout}\n{chk_http.stderr}"
        http_deps = parse_depfile(http_dep)
        bad_http = [
            p
            for p in http_deps
            if any(frag in p for frag in ("/http/h3.agni", "/net/quic", "/sys/vendor/ngtcp2.agni"))
        ]
        assert not bad_http, f"http::message unexpectedly pulled QUIC/H3 deps:\n{bad_http}"

        bld_http = run_agni(
            agni,
            [
                "build",
                str(http_src),
                "-o",
                str(http_exe),
                "--std-root",
                str(REPO / "stdlib"),
                "--cache-root",
                str(http_cache),
            ],
            env_extra={
                "AGNI_INTERNAL_VENDOR_ROOT": str(empty_vendor),
                "AGNI_INTERNAL_LINK_LINE": str(http_link),
            },
            cwd=http_dir,
        )
        assert bld_http.returncode == 0, f"http_altsvc build failed:\n{bld_http.stdout}\n{bld_http.stderr}"
        if http_link.is_file():
            link_text = http_link.read_text(encoding="utf-8").lower()
            assert "ngtcp2" not in link_text, f"http_altsvc unexpectedly linked ngtcp2:\n{link_text}"
        ran_http = subprocess.run([str(http_exe)], capture_output=True, text=True, timeout=60)
        assert ran_http.returncode == 0, f"http_altsvc runtime failed: exit={ran_http.returncode}"

        # 3. Retained std::http builds cleanly without ngtcp2/h3/quic/conditional.
        http_root_src = work / "http_root_check.agni"
        http_root_src.write_text(
            "module app;\n"
            "import std::http;\n"
            "import std::http::message::alt_svc_value;\n"
            "import std::time::duration::Duration;\n"
            "fn check_call(s: &http::Server) {\n"
            "    discard s;\n"
            "    let alt = alt_svc_value(443, Duration::from_secs(60));\n"
            "    discard move alt;\n"
            "}\n"
            "fn main(): i32 { return 0; }\n",
            encoding="utf-8",
        )
        http_root_dep = work / "http_root.d"
        chk_h = run_agni(
            agni,
            ["check", str(http_root_src), "--std-root", str(REPO / "stdlib"), "--emit-deps", str(http_root_dep), "--no-daemon"],
        )
        assert chk_h.returncode == 0, f"std::http check failed:\n{chk_h.stdout}\n{chk_h.stderr}"
        http_root_deps = parse_depfile(http_root_dep)
        assert not any(
            frag in p for p in http_root_deps for frag in ("/http/h3.agni", "/net/quic", "/sys/vendor/ngtcp2.agni", "/http/conditional.agni")
        ), f"std::http unexpectedly pulled extracted deps:\n{http_root_deps}"

        # 4. Extracted packages in agni-packages: ALL 10 check on windows-x64 + linux-x64, plus SQLite/jobs/http_conditional/validate runtime.
        EXTRACTED_PACKAGES = (
            "sql-sqlite",
            "sql-odbc",
            "sql-wire",
            "sql-table",
            "quic",
            "http3",
            "smtp",
            "validate",
            "jobs",
            "http-conditional",
        )
        pkgs_root = find_packages_root()
        vendor_stage = find_vendor_stage(agni)
        if pkgs_root is None or vendor_stage is None:
            if os.environ.get("AGNI_ALLOW_MISSING_PACKAGES") != "1":
                raise AssertionError(
                    f"L5.7 requires sibling agni-packages ({pkgs_root}) and vendor-stage ({vendor_stage}); "
                    "set AGNI_ALLOW_MISSING_PACKAGES=1 only outside gate runs"
                )
        if pkgs_root is not None and vendor_stage is not None:
            pkg_cache_dir = work / "pkg_check_cache"
            pkg_env = dict(
                os.environ,
                AGNI_DAEMON="off",
                AGNI_STD_CACHE="off",
                AGNI_INTERNAL_VENDOR_ROOT=str(vendor_stage),
            )
            legacy_pkgs = bool(re.search(
                r"(?m)^\s*(?:pub(?:\(pkg\))?\s+)?fn\s+[A-Z]\w*\.\w+(?:<[^>]*>)?\(\s*self\s*:",
                (pkgs_root / "sql-sqlite" / "src" / "lib.agni").read_text(encoding="utf-8"),
            ))
            lang_flags = ["--language=legacy"] if legacy_pkgs else []
            for pkg_name in EXTRACTED_PACKAGES:
                pkg_toml = pkgs_root / pkg_name / "agni.toml"
                assert pkg_toml.is_file(), f"missing extracted package manifest: {pkg_toml}"
                for target in ("windows-x64", "linux-x64"):
                    chk = subprocess.run(
                        [
                            str(agni),
                            "check",
                            "--manifest-path",
                            str(pkg_toml),
                            "--target",
                            target,
                            "--cache-dir",
                            str(pkg_cache_dir),
                            *lang_flags,
                        ],
                        capture_output=True,
                        text=True,
                        env=pkg_env,
                        timeout=120,
                    )
                    assert chk.returncode == 0, (
                        f"extracted pkg {pkg_name} ({target}) check failed:\n{chk.stdout}\n{chk.stderr}"
                    )
            app_dir = work / "pkg_consumer"
            (app_dir / "src").mkdir(parents=True)
            (app_dir / "agni.toml").write_text(
                "[package]\n"
                "name = 'l57_consumer'\n"
                "version = '0.1.0'\n"
                "entry = 'src/main.agni'\n\n"
                "[dependencies]\n"
                f"sql_sqlite = {{ path = '{(pkgs_root / 'sql-sqlite').as_posix()}' }}\n"
                f"jobs = {{ path = '{(pkgs_root / 'jobs').as_posix()}' }}\n"
                f"http_conditional = {{ path = '{(pkgs_root / 'http-conditional').as_posix()}' }}\n"
                f"validate = {{ path = '{(pkgs_root / 'validate').as_posix()}' }}\n",
                encoding="utf-8",
                newline="\n",
            )
            main_src = (
                "module main;\n"
                "import http_conditional;\n"
                "import jobs;\n"
                "import sql_sqlite;\n"
                "import std::sql::conn::Connection;\n"
                "import std::sql::error::SqlError;\n"
                "import std::sql::pool::PoolConfig;\n"
                "import std::sql::value::SqlParam;\n"
                "import std::string::String;\n"
                "import validate;\n"
                "\n"
                "struct Item { pub id: i64; pub name: String; }\n"
                "\n"
                "fn run_sqlite(): i32 fails SqlError {\n"
                "    var pool = try sql_sqlite::open_memory_pool(PoolConfig::default());\n"
                "    var lease = try pool.acquire();\n"
                "    let empty: SqlParam[0] = [];\n"
                "    discard try lease.exec(\"CREATE TABLE items (id INTEGER PRIMARY KEY, name TEXT NOT NULL)\", &empty);\n"
                "    let name_val = String::from(\"alpha\");\n"
                "    let rows_ins = try lease.exec_args(\"INSERT INTO items (name) VALUES (?)\", &name_val);\n"
                "    if (rows_ins != 1) { return ok(2); }\n"
                "    var st = try lease.conn().prepare(\"SELECT id, name FROM items ORDER BY id\");\n"
                "    var cur = try st.cursor(&empty);\n"
                "    if let r = try cur.next_ref() {\n"
                "        let item = try r.decode<Item>();\n"
                "        if (item.id != 1 || item.name != \"alpha\") { return ok(5); }\n"
                "    } else {\n"
                "        return ok(6);\n"
                "    }\n"
                "    return ok(0);\n"
                "}\n"
                "\n"
                "fn main(): i32 {\n"
                "    let xs: i32[3] = [10, 20, 12];\n"
                "    let s: Slice<i32> = xs[0..3];\n"
                "    let job_sum = jobs::scope(fn(sc: &jobs::Scope): i32 {\n"
                "        let h = sc.start(fn(): i32 { return s[0] + s[1] + s[2]; });\n"
                "        return (move h).join();\n"
                "    });\n"
                "    if (job_sum != 42) { return 7; }\n"
                "    let tag = http_conditional::etag_from_bytes(\"abc\".bytes());\n"
                "    if (tag.is_empty()) { return 8; }\n"
                "    let nl = validate::NonBlank {};\n"
                "    discard nl;\n"
                "    match run_sqlite() {\n"
                "        ok(code) => { return code; },\n"
                "        err(_) => { return 99; },\n"
                "    }\n"
                "}\n"
            )
            if legacy_pkgs:
                main_src = main_src.replace("PoolConfig::default()", "PoolConfig.default()").replace("String::from(", "String.from(")
            (app_dir / "src" / "main.agni").write_text(
                main_src,
                encoding="utf-8",
                newline="\n",
            )
            f_res = subprocess.run(
                [str(agni), "fetch", "--manifest-path", str(app_dir / "agni.toml")],
                capture_output=True,
                text=True,
                env=pkg_env,
                timeout=120,
            )
            assert f_res.returncode == 0, f"pkg consumer fetch failed:\n{f_res.stdout}\n{f_res.stderr}"
            b_res = subprocess.run(
                [str(agni), "build", "--manifest-path", str(app_dir / "agni.toml"), *lang_flags],
                capture_output=True,
                text=True,
                env=pkg_env,
                timeout=180,
            )
            assert b_res.returncode == 0, f"pkg consumer build failed:\n{b_res.stdout}\n{b_res.stderr}"
            found = list(app_dir.rglob(f"l57_consumer{EXE}"))
            assert found, f"consumer exe not found under {app_dir}"
            out_exe = found[0]
            ran_pkg = subprocess.run([str(out_exe)], capture_output=True, text=True, timeout=60)
            assert ran_pkg.returncode == 0, f"pkg consumer run failed: exit={ran_pkg.returncode}\n{ran_pkg.stdout}\n{ran_pkg.stderr}"

        # 5. Security regression checks: vendor crux_* reserve, @runtime::scope UAF/receiver gates, unsafe SPIs.
        sec_env = dict(os.environ, AGNI_DAEMON="off", AGNI_STD_CACHE="off")
        def expect_fail(name: str, code: str, expected_code: str) -> None:
            case_dir = work / f"sec_{name}"
            case_dir.mkdir(parents=True, exist_ok=True)
            src = case_dir / "main.agni"
            src.write_text(code, encoding="utf-8", newline="\n")
            res = run_agni(
                agni,
                [
                    "check",
                    str(src),
                    "--std-root",
                    str(REPO / "stdlib"),
                    "--format",
                    "json",
                    "--no-daemon",
                ],
            )
            assert res.returncode != 0, f"sec_{name} unexpectedly passed check"
            diag = json.loads(res.stdout)["diagnostics"]
            assert any(d["code"] == expected_code for d in diag), (
                f"sec_{name}: expected {expected_code}, got {diag}"
            )

        expect_fail(
            "vendor_agni_panic",
            'module main;\n@link::library("myvendor")\n@link::vendor\n'
            'extern C fn agni_panic(msg: const u8*, len: usize): never;\n'
            "fn main() {}\n",
            "E0611",
        )
        expect_fail(
            "vendor_agni_allocate",
            'module main;\n@link::library("myvendor")\n@link::vendor\n'
            'extern C fn agni_allocate(size: usize, align: usize): u8*;\n'
            "fn main() {}\n",
            "E0611",
        )
        expect_fail(
            "vendor_agni_global_mismatch",
            'module main;\n@link::library("myvendor")\n@link::vendor\n'
            'extern C let agni_other_flag: c_int;\n'
            "fn main() {}\n",
            "E0611",
        )
        expect_fail(
            "safe_runtime_scope_uaf",
            "module main;\nimport std::thread;\n"
            '@runtime::scope("entry")\n'
            "fn trick<F: FnOnce(Slice<i32>)>(f: F) {\n"
            "    let local: i32[2] = [1, 2];\n"
            "    f(local[0..2]);\n"
            "}\n"
            "fn main() {\n"
            "    thread::scope(fn(outer_s: &thread::Scope) {\n"
            "        trick(fn(sl: Slice<i32>) {\n"
            "            let _h = outer_s.start(fn(): i32 { return sl[0]; });\n"
            "        });\n"
            "    });\n"
            "}\n",
            "E0801",
        )
        expect_fail(
            "cross_scope_outer_capture_bypass",
            "module main;\nimport std::thread;\n"
            "fn run_with(s: &thread::Scope, x: &i32) {\n"
            "    let _h = s.start(fn(): i32 { return *x; });\n"
            "}\n"
            "fn main() {\n"
            "    thread::scope(fn(outer_s: &thread::Scope) {\n"
            "        let local = 42;\n"
            "        thread::scope(fn(inner_s: &thread::Scope) {\n"
            "            discard inner_s;\n"
            "            run_with(outer_s, &local);\n"
            "        });\n"
            "    });\n"
            "}\n",
            "E0204",
        )
        expect_fail(
            "cross_scope_direct_outer_start",
            "module main;\nimport std::thread;\n"
            "struct Holder { s: &thread::Scope; }\n"
            "@runtime::scope(\"spawn\")\n"
            "fn Holder.start<F: FnOnce(): i32 + Transfer>(f: F): i32 {\n"
            "    var x = 0;\n"
            "    unsafe { let _p = &raw x; }\n"
            "    discard f;\n"
            "    return 0;\n"
            "}\n"
            "@runtime::scope(\"entry\")\n"
            "fn with_holder<F: FnOnce(&Holder): i32>(s: &thread::Scope, f: F): i32 {\n"
            "    let h = Holder { s: s };\n"
            "    return f(&h);\n"
            "}\n"
            "fn main() {\n"
            "    let outer_val = 99;\n"
            "    thread::scope(fn(outer_s: &thread::Scope) {\n"
            "        with_holder(outer_s, fn(h: &Holder): i32 {\n"
            "            discard h;\n"
            "            let j = outer_s.start(fn(): i32 { return outer_val; });\n"
            "            return (move j).join();\n"
            "        });\n"
            "    });\n"
            "}\n",
            "E0204",
        )
        expect_fail(
            "safe_release_boxed",
            "module main;\nimport std::sql::wire::boxed::box_value;\nimport std::sql::wire::boxed::release_boxed;\n"
            "fn main() { let p = box_value<i32>(1); release_boxed<i32>(p); }\n",
            "E0830",
        )
        expect_fail(
            "safe_async_wire_wake",
            "module main;\nimport std::sql::async_sql::driver::async_wire_wake;\n"
            "fn main() { async_wire_wake(0); }\n",
            "E0830",
        )
        expect_fail(
            "safe_futex_wait",
            "module main;\n"
            "@target::os(\"windows\")\nimport std::sys::windows as sys;\n"
            "@target::family(\"posix\")\nimport std::sys::posix as sys;\n"
            "import std::atomic::Atomic;\n"
            "fn main() { let a = Atomic<u32>::new(0); discard sys::futex_wait(a.as_ptr().cast_const(), 0, 1); }\n",
            "E0830",
        )
        expect_fail(
            "safe_sql_control_set_sqlite_db",
            "module main;\nimport std::sql::control::QueryControl;\n"
            "extern C fn noop_int(p: void*?) {}\n"
            "fn main() { let c = QueryControl::new(); c.get().set_sqlite_db(0, noop_int); }\n",
            "E0830",
        )
        expect_fail(
            "safe_sql_control_begin_odbc_call",
            "module main;\nimport std::sql::control::QueryControl;\n"
            "extern C fn noop_cancel(p: void*?): c_short { return 0; }\n"
            "fn main() { let c = QueryControl::new(); c.get().begin_odbc_call(null, noop_cancel); }\n",
            "E0830",
        )
        expect_fail(
            "safe_sql_control_begin_wire_call",
            "module main;\nimport std::sql::control::QueryControl;\n"
            "extern C fn noop_wake(addr: usize) { discard addr; }\n"
            "fn main() { let c = QueryControl::new(); c.get().begin_wire_call(1, noop_wake); }\n",
            "E0830",
        )
        expect_fail(
            "safe_sql_control_sqlite_progress_cb",
            "module main;\nimport std::sql::control::sqlite_progress_cb;\n"
            "fn main() { discard sqlite_progress_cb(null); }\n",
            "E0830",
        )

        print(f"L5.7 OK (deps: sql={sql_n}, pool={pool_n}, async_sql={async_n}, conn={conn_n}, http={len(http_root_deps)}, http_msg={len(http_deps)})")

    class _WrappedScriptTests(unittest.TestCase):
        def test_driver_decoupling(self) -> None:
            _old_argv = sys.argv
            try:
                sys.argv = ['driver_decoupling', str(get_compiler()), str(get_work_dir() / 'driver_decoupling')]
                rc = main()
            finally:
                sys.argv = _old_argv
            if isinstance(rc, int):
                self.assertEqual(rc, 0)

    return [("DriverDecouplingTests", _WrappedScriptTests)]


def _section_std_core_apis() -> list[tuple[str, type[unittest.TestCase]]]:
    """G0.14 + G0.16 + G2.6 stdlib verification tests (debug + release)."""


    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest

    HERE = _AGNI_TESTS_DIR
    REPO = HERE.parent
    EXE = ".exe" if os.name == "nt" else ""


    def find_agni() -> Path:
        if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
            cand = Path(sys.argv[1])
            if cand.is_file():
                str(get_compiler())
                return cand.resolve()
        if selected := os.environ.get("AGNI_CLI"):
            return Path(selected).resolve()
        for d in ("build-release", "build", "build-debug"):
            cand = REPO / d / f"agni{EXE}"
            if cand.is_file():
                return cand.resolve()
        raise RuntimeError("agni binary not found")


    CLI = get_compiler()


    SRC = r'''module main;

import std::collection::ArrayList;
import std::encoding::escape;
import std::io::ByteWriter;
import std::slice;
import std::string::String;
import std::string::StringView;
import std::string::ascii;
import std::time::duration::Duration;

fn test_g0_14_duration() {
    let max_u64: u64 = 18446744073709551615;
    let d_max = Duration::from_secs(max_u64).saturating_add(Duration::from_nanos(999999999));
    assert(d_max.as_secs() == max_u64 && d_max.subsec_nanos() == 999999999);
    let sat_sum = d_max.saturating_add(Duration::from_nanos(1));
    assert(sat_sum == d_max);

    let a = Duration::from_millis(1750);
    let b = Duration::from_millis(500);
    let sum_sat = a.saturating_add(b);
    assert(sum_sat.as_secs() == 2 && sum_sat.subsec_millis() == 250);
    assert(a.saturating_sub(Duration::from_secs(10)) == Duration::from_secs(0));

    assert(a.min(b) == b);
    assert(a.max(b) == a);
    let c = Duration::from_nanos(1000000001);
    let d = Duration::from_nanos(1000000002);
    assert(c.min(d) == c && d.max(c) == d);

    if let m1 = Duration::from_millis(1500).checked_mul(3) {
        assert(m1.as_secs() == 4 && m1.subsec_millis() == 500);
    } else {
        assert(false, "checked_mul normal");
    }
    assert(Duration::from_secs(max_u64 / 2 + 1).checked_mul(2) == null);
    if let m0 = Duration::from_secs(0).checked_mul(max_u64) {
        assert(m0 == Duration::from_secs(0));
    } else {
        assert(false, "checked_mul zero");
    }
    assert(Duration::from_secs(max_u64 / 2 + 1).saturating_mul(2) == d_max);
    assert(Duration::from_millis(250).mul(5) == Duration::from_millis(1250));

    assert(Duration::from_secs(5).checked_div(0) == null);
    if let q1 = Duration::from_secs(1).checked_div(4) {
        assert(q1.as_secs() == 0 && q1.subsec_millis() == 250);
    } else {
        assert(false, "checked_div subsec");
    }
    if let q_big = d_max.checked_div(max_u64) {
        assert(q_big.as_secs() == 1 && q_big.subsec_nanos() == 0);
    } else {
        assert(false, "checked_div 128-bit remainder");
    }
    assert(Duration::from_secs(5).div(2) == Duration::from_millis(2500));
}

fn test_g0_16_ascii_slice_string_arraylist() {
    assert(b'A'.is_ascii_upper() && b'Z'.is_ascii_upper() && !b'a'.is_ascii_upper() && !b'@'.is_ascii_upper());
    assert(b'a'.is_ascii_lower() && b'z'.is_ascii_lower() && !b'A'.is_ascii_lower() && !b'{'.is_ascii_lower());
    assert(b'M'.is_ascii_uppercase() && b'm'.is_ascii_lowercase());
    assert(ascii::is_upper(b'K') && !ascii::is_upper(b'k'));
    assert(ascii::is_lower(b'k') && !ascii::is_lower(b'K'));
    assert(!ascii::is_upper(0xFF) && !ascii::is_lower(0xFF));

    if let hv = ascii::hex_value(b'f') {
        assert(hv == 15);
    } else {
        assert(false, "hex_value f");
    }
    if let hv2 = ascii::hex_value(b'A') {
        assert(hv2 == 10);
    } else {
        assert(false, "hex_value A");
    }
    assert(ascii::hex_value(b'g') == null);
    assert(ascii::hex_value(0x80) == null);
    if let hv9 = b'9'.hex_value() {
        assert(hv9 == 9);
    } else {
        assert(false, "hex_value 9");
    }

    let h = "Content-Type: Application/JSON".bytes();
    let n = "content-type: application/json".bytes();
    assert(h.eq_ignore_ascii_case(n));
    assert(h.eq_ignore_ascii_case(n));
    assert(h.contains_ignore_ascii_case("APPLICATION/json".bytes()));
    assert(!h.contains_ignore_ascii_case("text/plain".bytes()));
    assert(h.contains_ignore_ascii_case("".bytes()));
    assert(!("ab".bytes()).contains_ignore_ascii_case("abc".bytes()));
    let non_ascii_a: u8[2] = [0xC3, 0x80];
    let non_ascii_b: u8[2] = [0xE3, 0x80];
    assert(!(&non_ascii_a[..]).eq_ignore_ascii_case(&non_ascii_b[..]));

    let nums: i32[4] = [10, 20, 30, 40];
    let nums_slice: Slice<i32> = &nums;
    assert(nums_slice.contains(&30) && !nums_slice.contains(&99));

    var names = ArrayList<String>::new();
    names.push(String::from("alpha"));
    names.push(String::from("beta"));
    let beta = String::from("beta");
    let gamma = String::from("gamma");
    assert(names.contains(&beta));
    assert(!names.contains(&gamma));

    var built = String::new();
    built.push_byte(b'H');
    match built.try_push_byte(b'i') {
        ok() => {},
        // ignore: test aborts on allocation failure
        err(_) => { assert(false, "try_push_byte"); },
    }
    built.push_byte(b'!');
    assert(built.view() == "Hi!");

    let ows_src = " \t\rhello\n\t ";
    assert(ows_src.trim_ows_start() == "\rhello\n\t ");
    assert(ows_src.trim_ows_end() == " \t\rhello\n");
    assert(ows_src.trim_ows() == "\rhello\n");
    assert("  \t x \t ".trim_ows() == "x");
    assert(ows_src.trim_ascii() == "hello");

    // Verify escape.agni numeric hex entity uses u8.hex_value cleanly.
    match escape::unescape("&#x41;&#x1f600;") {
        ok(u) => { assert(u.view() == "A\u{1F600}"); },
        // ignore: valid numeric entity expected to succeed
        err(_) => { assert(false, "escape::unescape"); },
    }
}

fn test_g2_6_escape_js_string() {
    assert(escape::escape_js_string("").view() == "");

    let payload = "</script>&'\"\\\0\n\r\u{001F}\u{007F}\u{2028}\u{2029}café🚀";
    let got = escape::escape_js_string(payload);
    let want = "\\u003C/script\\u003E\\u0026\\u0027\\u0022\\\\\\u0000\\u000A\\u000D\\u001F\\u007F\\u2028\\u2029café🚀";
    assert(got.view() == want);

    var bw = ByteWriter::new();
    match escape::write_escaped_js_string(&mut bw, payload) {
        ok() => {},
        // ignore: ByteWriter memory sink test
        err(_) => { assert(false, "write_escaped_js_string"); },
    }
    let bytes = (move bw).into_bytes();
    assert(bytes.as_slice().eq(want.bytes()));
}

fn main(): i32 {
    test_g0_14_duration();
    test_g0_16_ascii_slice_string_arraylist();
    test_g2_6_escape_js_string();
    return 0;
}
'''


    class StdlibGapTests(unittest.TestCase):
        def test_debug_and_release_modes(self) -> None:
            with tempfile.TemporaryDirectory() as td:
                root = Path(td)
                src = root / "main.agni"
                src.write_text(SRC, encoding="utf-8")

                env = os.environ.copy()
                env["AGNI_DAEMON"] = "off"
                env["AGNI_COLOR"] = "never"

                for mode_name, extra_flags in (("debug", []), ("release", ["--release"])):
                    with self.subTest(mode=mode_name):
                        exe = root / f"main_{mode_name}{EXE}"
                        cache = root / f"cache_{mode_name}"
                        cmd = [
                            str(CLI),
                            "build",
                            str(src),
                            "-o",
                            str(exe),
                            "--cache-root",
                            str(cache),
                            *extra_flags,
                        ]
                        build = subprocess.run(cmd, cwd=root, env=env, capture_output=True, text=True, timeout=120)
                        self.assertEqual(build.returncode, 0, (mode_name, build.stdout, build.stderr))
                        run = subprocess.run([str(exe)], cwd=root, env=env, capture_output=True, text=True, timeout=30)
                        self.assertEqual(run.returncode, 0, (mode_name, run.stdout, run.stderr))

    return [("StdlibGapTests", StdlibGapTests)]


def _section_data_formats() -> list[tuple[str, type[unittest.TestCase]]]:
    """G2.7 Data-Formats End-to-End Integration Tests (docs/architecture/data-formats.md §9)."""


    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest

    sys.path.insert(0, str(_AGNI_TESTS_DIR))
    from agni_tool import unittest_agni

    HERE = _AGNI_TESTS_DIR
    REPO = HERE.parent
    EXE = ".exe" if os.name == "nt" else ""


    AGNI = get_compiler()


    def base_env() -> dict[str, str]:
        env = os.environ.copy()
        if "AGNI_INTERNAL_VENDOR_ROOT" not in env:
            for cand in (
                REPO / "build-release" / "vendor-stage",
                REPO.parent / "cairn" / "build-release" / "vendor-stage",
            ):
                if cand.is_dir():
                    env["AGNI_INTERNAL_VENDOR_ROOT"] = str(cand)
                    break
        env["AGNI_STD_CACHE"] = "off"
        env["AGNI_DAEMON"] = "off"
        env["AGNI_COLOR"] = "never"
        return env


    def run_agni(args: list[str], cwd: Path) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [str(AGNI), *args],
            cwd=cwd,
            env=base_env(),
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=180,
        )


    def build_and_run_cx(code: str, tmp: Path, name: str = "prog") -> int:
        src = tmp / f"{name}.agni"
        exe = tmp / f"{name}{EXE}"
        src.write_text(code, encoding="utf-8")
        res = run_agni(["build", str(src), "-o", str(exe)], tmp)
        if res.returncode != 0:
            raise AssertionError(f"agni build failed for {name}:\n{res.stdout}\n{res.stderr}")
        run = subprocess.run(
            [str(exe)],
            cwd=tmp,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=60,
        )
        if run.returncode != 0:
            raise AssertionError(
                f"{name} exited {run.returncode}:\nstdout={run.stdout}\nstderr={run.stderr}"
            )
        return run.returncode


    class G27DataFormatsTests(unittest.TestCase):
        def test_01_shared_struct_cross_format_roundtrip(self) -> None:
            """One struct using @serial::* + format overrides works across json, toml, xml, and csv."""
            code = r'''module main;

import std::csv;
import std::json;
import std::serial;
import std::string::String;
import std::toml;
import std::xml;

@xml::Root { name: "service" }
@serial::DenyUnknown
struct Service: json::Decode, json::Encode, toml::Decode, toml::Encode, xml::Decode, xml::Encode, csv::Decode, csv::Encode {
    @xml::Attribute
    @csv::Column { name: "svc_id" }
    pub id: i32;

    @serial::Rename { name: "service_name" }
    @json::Rename { name: "jsonName" }
    @toml::Rename { name: "toml-name" }
    pub name: String;

    @serial::Default
    pub retries: i32;

    @serial::Skip
    pub runtime_pid: i32;

    @json::SkipIfNull
    pub note: String?;
}

fn main(): i32 {
    var svc = Service {
        id: 42,
        name: String::from("alpha"),
        retries: 3,
        runtime_pid: 999,
        note: null,
    };

    // JSON: @json::Rename beats @serial::Rename, @json::SkipIfNull omits `note`, @serial::Skip omits `runtime_pid`.
    let jtxt = match json::encode(&svc) { ok(s) => move s, err(_) => { return 10; } };
    if (jtxt.view().contains("runtime_pid") || jtxt.view().contains("note")) { return 11; }
    if (!jtxt.view().contains("\"jsonName\":\"alpha\"")) { return 12; }
    let jrt = match json::decode<Service>("{\"id\":42,\"jsonName\":\"alpha\"}") { ok(v) => move v, err(_) => { return 13; } };
    if (jrt.id != 42 || jrt.name != "alpha" || jrt.retries != 0 || jrt.runtime_pid != 0 || jrt.note != null) { return 14; }

    // TOML: @toml::Rename beats @serial::Rename, Option null omitted.
    let ttxt = match toml::encode(&svc) { ok(s) => move s, err(_) => { return 20; } };
    if (!ttxt.view().contains("toml-name = \"alpha\"") || ttxt.view().contains("runtime_pid")) { return 21; }
    let trt = match toml::decode<Service>("id = 42\ntoml-name = \"alpha\"\n") { ok(v) => move v, err(_) => { return 22; } };
    if (trt.id != 42 || trt.name != "alpha" || trt.retries != 0 || trt.runtime_pid != 0) { return 23; }

    // XML: @xml::Root("service"), @xml::Attribute("id"), @serial::Rename("service_name"), Option null omitted.
    let xtxt = match xml::encode(&svc) { ok(s) => move s, err(_) => { return 30; } };
    if (!xtxt.view().contains("<service id=\"42\">") || !xtxt.view().contains("<service_name>alpha</service_name>")) { return 31; }
    let xrt = match xml::decode<Service>("<service id=\"42\"><service_name>alpha</service_name></service>") { ok(v) => move v, err(_) => { return 32; } };
    if (xrt.id != 42 || xrt.name != "alpha" || xrt.retries != 0 || xrt.runtime_pid != 0 || xrt.note != null) { return 33; }

    // CSV: @csv::Column("svc_id") + @serial::Rename("service_name") + @serial::Default + @serial::Skip.
    var rows: Service[1] = [move svc];
    let ctxt = match csv::encode(&rows) { ok(s) => move s, err(_) => { return 40; } };
    if (!ctxt.view().contains("svc_id,service_name,retries,note")) { return 41; }
    let crt = match csv::decode<Service>("svc_id,service_name,note\r\n42,alpha,\r\n") { ok(v) => move v, err(_) => { return 42; } };
    if (crt.len() != 1 || crt[0].id != 42 || crt[0].name != "alpha" || crt[0].retries != 0 || crt[0].runtime_pid != 0 || crt[0].note != null) { return 43; }

    return 0;
}
'''
            with tempfile.TemporaryDirectory() as tmp:
                self.assertEqual(build_and_run_cx(code, Path(tmp), "cross_format"), 0)

        def test_02_limits_error_class_and_document_identity(self) -> None:
            """Verify serial::Limits defaults, invalid_config on zero limits, ErrorClass totality, Document identity, and table-driven limits."""
            code = r'''module main;

import std::collection::array_list::ArrayList;
import std::csv;
import std::io::buffered::ByteWriter;
import std::io::stream::SliceReader;
import std::json;
import std::serial;
import std::string::String;
import std::toml;
import std::xml;

struct CsvRow: csv::Decode {
    pub a: i32;
}

fn check_class(c: serial::ErrorClass): i32 {
    return match c {
        .syntax => 1,
        .limit => 2,
        .mapping => 3,
        .io => 4,
        .memory => 5,
        .config => 6,
        .write => 7,
    };
}

fn main(): i32 {
    // 1. Default Options + zero-limit invalid_config across all 4 formats.
    var j_opts = json::Options::default();
    if (!j_opts.limits.is_valid()) { return 1; }
    j_opts.limits.max_items = 0;
    match json::parse_with("[1]", &j_opts) {
        ok(_) => { return 2; },
        err(e) => { if (e.kind != .invalid_config || e.kind.class() != .config) { return 3; } },
    }

    var t_opts = toml::Options::default();
    if (!t_opts.limits.is_valid()) { return 4; }
    t_opts.limits.max_number_bytes = 0;
    match toml::parse_with("a = 1", &t_opts) {
        ok(_) => { return 5; },
        err(e) => { if (e.kind != .invalid_config || e.kind.class() != .config) { return 6; } },
    }

    var x_opts = xml::Options::default();
    if (!x_opts.limits.is_valid()) { return 7; }
    x_opts.limits.max_items = 0;
    match xml::parse_with("<a/>", &x_opts) {
        ok(_) => { return 8; },
        err(e) => { if (e.kind != .invalid_config || e.kind.class() != .config) { return 9; } },
    }

    var c_opts = csv::Options::default();
    if (!c_opts.limits.is_valid()) { return 10; }
    c_opts.limits.max_number_bytes = 0;
    match csv::parse_with("a\n1\n", &c_opts) {
        ok(_) => { return 11; },
        err(e) => { if (e.kind != .invalid_config || e.kind.class() != .config) { return 12; } },
    }

    // 2. ErrorClass totality spot-checks across formats.
    if (check_class(json::ErrorKind::unexpected_end.class()) != 1) { return 20; }
    if (check_class(json::ErrorKind::too_many_items.class()) != 2) { return 21; }
    if (check_class(json::ErrorKind::type_mismatch.class()) != 3) { return 22; }
    if (check_class(json::ErrorKind::missing_field.class()) != 3) { return 23; }
    if (check_class(json::ErrorKind::io_error.class()) != 4) { return 24; }
    if (check_class(json::ErrorKind::invalid_config.class()) != 6) { return 25; }
    if (check_class(json::ErrorKind::out_of_memory.class()) != 5) { return 26; }
    if (check_class(json::ErrorKind::non_finite_float.class()) != 7) { return 26; }

    if (check_class(toml::ErrorKind::number_too_long.class()) != 2) { return 27; }
    if (check_class(toml::ErrorKind::missing_field.class()) != 3) { return 28; }
    if (check_class(xml::ErrorKind::root_mismatch.class()) != 3) { return 29; }
    if (check_class(xml::ErrorKind::dtd_forbidden.class()) != 1) { return 30; }
    if (check_class(csv::ErrorKind::non_finite_float.class()) != 7) { return 31; }
    if (check_class(csv::ErrorKind::too_many_items.class()) != 2) { return 32; }

    // 3. Document parse -> to_string / write_document -> parse identity for all 4 formats.
    let jd1 = match json::parse("{\"k\":[1,true,null]}") { ok(d) => move d, err(_) => { return 40; } };
    let js1 = match jd1.to_string() { ok(s) => move s, err(_) => { return 41; } };
    if (js1 != "{\"k\":[1,true,null]}") { return 42; }

    let td1 = match toml::parse("a = 1\n[sec]\nb = \"x\"\n") { ok(d) => move d, err(_) => { return 43; } };
    let ts1 = match td1.to_string() { ok(s) => move s, err(_) => { return 44; } };
    let td2 = match toml::parse(ts1.view()) { ok(d) => move d, err(_) => { return 45; } };
    if let bv = td2.get_path("sec.b") {
        if ((bv.as_str() ?? "") != "x") { return 46; }
    } else { return 46; }

    let xd1 = match xml::parse("<root k=\"1\"><a>hi</a><![CDATA[raw]]></root>") { ok(d) => move d, err(_) => { return 47; } };
    let xs1 = match xd1.to_string() { ok(s) => move s, err(_) => { return 48; } };
    let xd2 = match xml::parse(xs1.view()) { ok(d) => move d, err(_) => { return 49; } };
    if (xd2.root().name() != "root" || (xd2.root().attr("k") ?? "") != "1") { return 50; }
    if let a_el = xd2.root().first_element("a") {
        let txt = match a_el.text() { ok(s) => move s, err(_) => { return 51; } };
        if (txt != "hi") { return 52; }
    } else { return 53; }

    let cd1 = match csv::parse("name,age\r\nAlice,30\r\nBob,25\r\n") { ok(d) => move d, err(_) => { return 54; } };
    if (cd1.headers == null || cd1.records.len() != 2) { return 55; }
    let cs1 = match cd1.to_string() { ok(s) => move s, err(_) => { return 56; } };
    var cbw = ByteWriter::new();
    match csv::write_document(&mut cbw, &cd1) { ok() => {}, err(_) => { return 57; } }
    if (cs1 != "name,age\r\nAlice,30\r\nBob,25\r\n") { return 58; }

    // 4. Table-driven shared Limits checks across JSON / TOML / XML / CSV.
    // 4a. max_items
    var j_mi = json::Options::default();
    j_mi.limits.max_items = 2;
    match json::parse_with("[1,2,3]", &j_mi) {
        ok(_) => { return 60; },
        err(e) => { if (e.kind != .too_many_items) { return 61; } },
    }
    var x_mi = xml::Options::default();
    x_mi.limits.max_items = 2;
    match xml::parse_with("<r><a/><b/></r>", &x_mi) {
        ok(_) => { return 62; },
        err(e) => { if (e.kind != .too_many_items) { return 63; } },
    }
    var c_mi = csv::Options::default();
    c_mi.limits.max_items = 1;
    match csv::parse_with("h\n1\n2\n", &c_mi) {
        ok(_) => { return 64; },
        err(e) => { if (e.kind != .too_many_items) { return 65; } },
    }

    // 4b. max_number_bytes
    var t_mn = toml::Options::default();
    t_mn.limits.max_number_bytes = 3;
    match toml::parse_with("x = 1234", &t_mn) {
        ok(_) => { return 66; },
        err(e) => { if (e.kind != .number_too_long) { return 67; } },
    }

    // 4c. xml::Reader.{skip_element, read_element_text} + Reader constructors
    var xr = xml::Reader<SliceReader>::from_str("<root><skip><a>nested</a></skip><val>hello</val></root>");
    match xr.next_event() {
        ok(k) => { if (k != .start_element) { return 71; } },
        err(_) => { return 70; },
    }
    match xr.next_event() {
        ok(k) => { if (k != .start_element) { return 73; } },
        err(_) => { return 72; },
    }
    match xr.skip_element() { ok() => {}, err(_) => { return 74; } }
    match xr.next_event() {
        ok(k) => { if (k != .start_element) { return 76; } },
        err(_) => { return 75; },
    }
    let vtxt = match xr.read_element_text() { ok(s) => move s, err(_) => { return 77; } };
    if (vtxt != "hello") { return 78; }

    // 4d. json::Reader.from_str / from_bytes + decode_reader + encode non_finite_float
    let jr_src = "{\"n\":7}";
    var jr = json::Reader::from_str(jr_src);
    discard json::Reader::from_bytes(jr_src.bytes());
    match json::decode_reader<json::JsonScalar>(&mut jr) {
        ok(_) => { return 79; },
        err(_) => {},
    }
    let inf: f64 = 1.0 / 0.0;
    match json::encode(&inf) {
        ok(_) => { return 80; },
        err(e) => { if (e.kind != .non_finite_float) { return 81; } },
    }

    // 4e. Regressions: cumulative JSON max_items, CSV max_input_bytes == 0 -> invalid_config,
    // and CSV fast-path unquoted/quoted max_input_bytes -> input_too_large.
    var j_nest = json::Options::default();
    j_nest.limits.max_items = 4;
    match json::decode_with<ArrayList<ArrayList<i32>>>("[[1,2],[3,4]]", &j_nest) {
        ok(_) => { return 82; },
        err(e) => { if (e.kind != .too_many_items) { return 83; } },
    }
    var c_zero = csv::Options::default();
    c_zero.limits.max_input_bytes = 0;
    match csv::parse_with("a\n1\n", &c_zero) {
        ok(_) => { return 84; },
        err(e) => { if (e.kind != .invalid_config) { return 85; } },
    }
    match csv::decode_with<CsvRow>("a\n1\n", &c_zero) {
        ok(_) => { return 86; },
        err(e) => { if (e.kind != .invalid_config) { return 87; } },
    }
    var c_in = csv::Options::default();
    c_in.limits.max_input_bytes = 8;
    match csv::parse_with("a,b\n123456789\n", &c_in) {
        ok(_) => { return 88; },
        err(e) => { if (e.kind != .input_too_large) { return 89; } },
    }
    match csv::parse_with("a\n\"123456789\"\n", &c_in) {
        ok(_) => { return 90; },
        err(e) => { if (e.kind != .input_too_large) { return 91; } },
    }

    return 0;
}
'''
            with tempfile.TemporaryDirectory() as tmp:
                self.assertEqual(build_and_run_cx(code, Path(tmp), "limits_dom"), 0)

        def test_03_xml_typed_features_and_errors(self) -> None:
            """Verify @xml::{Root,Attribute,Text,Wrapper,Rename}, lists, INF/NaN, xmlns, enums, and typed error kinds."""
            code = r'''module main;

import std::collection::array_list::ArrayList;
import std::io::buffered::ByteWriter;
import std::io::stream::WriteRef;
import std::serial;
import std::string::String;
import std::string::StringView;
import std::xml;

@xml::Root { name: "entry" }
struct Entry: xml::Decode, xml::Encode {
    @xml::Attribute
    pub id: i32;
    @xml::Attribute
    pub score: f64;
    pub label: String;
}

@xml::Root { name: "catalog" }
@serial::DenyUnknown
struct Catalog: xml::Decode, xml::Encode {
    @xml::Attribute
    pub version: String;
    @xml::Rename { name: "entry" }
    pub entries: ArrayList<Entry>;
    @xml::Wrapper { name: "tags" }
    @xml::Rename { name: "tag" }
    @serial::Default
    pub tags: ArrayList<String>;
    @xml::Text
    @serial::Default
    pub summary: String;
}

@xml::Root { name: "box" }
struct OptTextBox: xml::Decode {
    @xml::Text
    pub val: i32?;
}

@xml::Root { name: "box" }
struct OptStrBox: xml::Decode {
    @xml::Text
    pub val: String?;
}

@xml::Root { name: "box" }
struct DefTextBox: xml::Decode {
    @xml::Text
    @serial::Default
    pub n: i32;
}

enum Msg: xml::Encode {
    @xml::Rename { name: "ok_unit" }
    ok_val,
    @serial::Rename { name: "detail" }
    with_id {
        @xml::Attribute pub code: i32,
        @xml::Text pub text: String,
    },
}
fn Msg.encode_xml_element(w: &mut xml::Writer<WriteRef>, elem_name: StringView) fails xml::Error {
    return xml::encode_enum(self, w, elem_name);
}

fn main(): i32 {
    let xml_in = "<catalog xmlns=\"urn:x\" xmlns:ns=\"urn:y\" version=\"1.0\">"
        + "<entry id=\"1\" score=\"INF\"><label>one</label></entry>"
        + "<entry id=\"2\" score=\"NaN\"><label>two</label></entry>"
        + "<tags><tag>t1</tag><tag>t2</tag></tags>"
        + "  Summary body  "
        + "</catalog>";
    let cat = match xml::decode<Catalog>(xml_in) { ok(c) => move c, err(_) => { return 10; } };
    if (cat.version != "1.0" || cat.entries.len() != 2 || cat.tags.len() != 2) { return 11; }
    if (cat.entries[0].id != 1 || !(cat.entries[0].score > 1e100)) { return 12; }
    if (cat.entries[1].score == cat.entries[1].score) { return 13; }
    if (cat.tags[0] != "t1" || cat.tags[1] != "t2" || cat.summary != "  Summary body  ") { return 14; }

    let enc = match xml::encode(&cat) { ok(s) => move s, err(_) => { return 15; } };
    if (!enc.view().contains("<tags><tag>t1</tag><tag>t2</tag></tags>")) { return 16; }

    // Error kinds: root_mismatch, duplicate_element, unknown_field, missing_field.
    match xml::decode<Catalog>("<wrong version=\"1.0\"/>") {
        ok(_) => { return 20; },
        err(e) => { if (e.kind != .root_mismatch) { return 21; } },
    }
    match xml::decode<Entry>("<entry id=\"1\" score=\"1.0\"><label>a</label><label>b</label></entry>") {
        ok(_) => { return 22; },
        err(e) => { if (e.kind != .duplicate_element) { return 23; } },
    }
    match xml::decode<Catalog>("<catalog version=\"1.0\" unknown=\"x\"/>") {
        ok(_) => { return 24; },
        err(e) => { if (e.kind != .unknown_field) { return 25; } },
    }
    match xml::decode<Entry>("<entry id=\"1\"><label>a</label></entry>") {
        ok(_) => { return 26; },
        err(e) => { if (e.kind != .missing_field) { return 27; } },
    }

    // Enum encode_enum unit + payload.
    let m1 = Msg::ok_val;
    let m2 = Msg::with_id { code: 7, text: String::from("hi") };
    var bw = ByteWriter::new();
    {
        var wr = xml::writer_to(&mut bw);
        match wr.start_element("msgs") { ok() => {}, err(_) => { return 30; } }
        match m1.encode_xml_element(&mut wr, "m1") { ok() => {}, err(_) => { return 31; } }
        match m2.encode_xml_element(&mut wr, "m2") { ok() => {}, err(_) => { return 32; } }
        match wr.end_element() { ok() => {}, err(_) => { return 33; } }
        match wr.finish() { ok() => {}, err(_) => { return 34; } }
    }
    match String::from_utf8((move bw).into_bytes()) {
        ok(s) => {
            if (!s.view().contains("<m1>ok_unit</m1>") || !s.view().contains("<m2><detail code=\"7\">hi</detail></m2>")) { return 35; }
        },
        err(_) => { return 36; },
    }

    // Empty element with @xml::Text Option<T> / @serial::Default yields null/default (not type_mismatch or Some("")).
    let ob1 = match xml::decode<OptTextBox>("<box/>") { ok(v) => v, err(_) => { return 40; } };
    if (ob1.val != null) { return 41; }
    let ob2 = match xml::decode<OptTextBox>("<box></box>") { ok(v) => v, err(_) => { return 42; } };
    if (ob2.val != null) { return 43; }
    let ob3 = match xml::decode<OptTextBox>("<box>42</box>") { ok(v) => v, err(_) => { return 44; } };
    if ((ob3.val ?? 0) != 42) { return 45; }
    let os1 = match xml::decode<OptStrBox>("<box></box>") { ok(v) => move v, err(_) => { return 46; } };
    if (os1.val != null) { return 47; }
    let db1 = match xml::decode<DefTextBox>("<box/>") { ok(v) => v, err(_) => { return 48; } };
    if (db1.n != 0) { return 49; }

    // Cumulative XML max_items across nested collections (entries=2 + tags=2 > max_items=3).
    var x_lim = xml::Options::default();
    x_lim.limits.max_items = 3;
    let xml_over = "<catalog version=\"1.0\">"
        + "<entry id=\"1\" score=\"1.0\"><label>a</label></entry>"
        + "<entry id=\"2\" score=\"2.0\"><label>b</label></entry>"
        + "<tags><tag>t1</tag><tag>t2</tag></tags>"
        + "</catalog>";
    match xml::decode_with<Catalog>(xml_over, &x_lim) {
        ok(_) => { return 50; },
        err(e) => { if (e.kind != .too_many_items) { return 51; } },
    }

    return 0;
}
'''
            with tempfile.TemporaryDirectory() as tmp:
                self.assertEqual(build_and_run_cx(code, Path(tmp), "xml_typed"), 0)

        def test_04_p1_compile_fail_contracts(self) -> None:
            """Negative compile-time checks (P1 deferred static_assert + removed annotation names + private fields)."""
            bad_cases = [
                (
                    "two_xml_text.agni",
                    "module main;\nimport std::string::String;\nimport std::xml;\n"
                    "struct Bad: xml::Decode {\n"
                    "    @xml::Text pub a: String;\n"
                    "    @xml::Text pub b: String;\n"
                    "}\n"
                    "fn main(): i32 { return 0; }\n",
                    "E0835",
                    "at most one @xml::Text",
                ),
                (
                    "attr_and_text_xml.agni",
                    "module main;\nimport std::string::String;\nimport std::xml;\n"
                    "struct BadCombo: xml::Decode {\n"
                    "    @xml::Attribute @xml::Text pub a: String;\n"
                    "}\n"
                    "fn main(): i32 { return 0; }\n",
                    "E0835",
                    "cannot combine @xml::Attribute, @xml::Text, or @xml::Wrapper",
                ),
                (
                    "private_xml.agni",
                    "module main;\nimport std::xml;\n"
                    "pub struct Hidden: xml::Decode { pub a: i32; secret: i32; }\n"
                    "fn main(): i32 { return 0; }\n",
                    "E0835",
                    "every field pub",
                ),
                (
                    "old_json_member.agni",
                    "module main;\nimport std::json;\n"
                    "struct Old { @json::Member { name: \"x\" } pub a: i32; }\n"
                    "fn main() {}\n",
                    "E0801",
                    "",
                ),
                (
                    "old_toml_skip.agni",
                    "module main;\nimport std::toml;\n"
                    "struct Old { @toml::Skip pub a: i32; }\n"
                    "fn main() {}\n",
                    "E0801",
                    "",
                ),
                (
                    "old_csv_skip.agni",
                    "module main;\nimport std::csv;\n"
                    "struct Old { @csv::Skip pub a: i32; }\n"
                    "fn main() {}\n",
                    "E0801",
                    "",
                ),
            ]
            with tempfile.TemporaryDirectory() as tmp:
                tdir = Path(tmp)
                for fname, code, want_code, want_sub in bad_cases:
                    with self.subTest(case=fname):
                        p = tdir / fname
                        p.write_text(code, encoding="utf-8")
                        res = run_agni(["check", str(p), "--format", "json"], tdir)
                        self.assertNotEqual(res.returncode, 0, f"{fname} unexpectedly compiled")
                        data = json.loads(res.stdout)
                        diags = data.get("diagnostics", [])
                        self.assertTrue(
                            any(d.get("code") == want_code and want_sub in d.get("message", "") for d in diags),
                            f"{fname} expected {want_code} ({want_sub}), got: {diags}",
                        )

        def test_05_fuzz_harnesses_and_scenarios_compile(self) -> None:
            """All 5 data-format fuzz harnesses + s15_network_request check/build cleanly."""
            fuzz_targets = [
                REPO / "tests" / "fuzz" / "json" / "main.agni",
                REPO / "tests" / "fuzz" / "toml_std" / "main.agni",
                REPO / "tests" / "fuzz" / "xml" / "main.agni",
                REPO / "tests" / "fuzz" / "xml_typed" / "main.agni",
                REPO / "tests" / "fuzz" / "csv" / "main.agni",
            ]
            with tempfile.TemporaryDirectory() as tmp:
                tdir = Path(tmp)
                for target in fuzz_targets:
                    with self.subTest(fuzz=target.parent.name):
                        exe = tdir / f"fuzz_{target.parent.name}{EXE}"
                        res = run_agni(["build", str(target), "-o", str(exe)], tdir)
                        self.assertEqual(res.returncode, 0, f"{target} failed:\n{res.stdout}\n{res.stderr}")
                s15 = REPO / "tests" / "ergonomics" / "scenarios" / "s15_network_request" / "main.agni"
                res_s15 = run_agni(["check", str(s15)], tdir)
                self.assertEqual(res_s15.returncode, 0, f"s15 failed:\n{res_s15.stdout}\n{res_s15.stderr}")

        def test_06_p0_4_declared_field_defaults(self) -> None:
            """P0-4: Declared struct field defaults populate missing keys across JSON, TOML, XML, and CSV."""
            common_types = r'''
import std::serial;
import std::string::String;

fn check_defaults(retries: u32, enabled: bool, offset: i32, rate: f64, zeroed: i32, name: &String): bool {
    return *name == "svc" && retries == 3 && enabled && offset == -5 && rate == 2.5 && zeroed == 0;
}

fn check_overrides(retries: u32, enabled: bool, offset: i32, rate: f64, zeroed: i32, name: &String): bool {
    return *name == "ovr" && retries == 7 && !enabled && offset == 12 && rate == 1.25 && zeroed == 99;
}
'''
            json_code = (
                "module main;\nimport std::json;\n" + common_types +
                r'''
struct Cfg: json::Decode {
    pub name: String;
    pub retries: u32 = 3;
    pub enabled: bool = true;
    pub offset: i32 = -5;
    pub rate: f64 = 2.5;
    @serial::Default
    pub zeroed: i32;
}
fn main(): i32 {
    let j_def = match json::decode<Cfg>("{\"name\":\"svc\"}") { ok(v) => move v, err(_) => { return 1; } };
    if (!check_defaults(j_def.retries, j_def.enabled, j_def.offset, j_def.rate, j_def.zeroed, &j_def.name)) { return 2; }
    let j_ovr = match json::decode<Cfg>("{\"name\":\"ovr\",\"retries\":7,\"enabled\":false,\"offset\":12,\"rate\":1.25,\"zeroed\":99}") {
        ok(v) => move v, err(_) => { return 3; }
    };
    if (!check_overrides(j_ovr.retries, j_ovr.enabled, j_ovr.offset, j_ovr.rate, j_ovr.zeroed, &j_ovr.name)) { return 4; }
    match json::decode<Cfg>("{}") {
        ok(_) => { return 5; },
        err(e) => { if (e.kind != .missing_field) { return 6; } },
    }
    return 0;
}
'''
            )
            toml_code = (
                "module main;\nimport std::toml;\n" + common_types +
                r'''
struct Cfg: toml::Decode {
    pub name: String;
    pub retries: u32 = 3;
    pub enabled: bool = true;
    pub offset: i32 = -5;
    pub rate: f64 = 2.5;
    @serial::Default
    pub zeroed: i32;
}
fn main(): i32 {
    let t_def = match toml::decode<Cfg>("name = \"svc\"\n") { ok(v) => move v, err(_) => { return 10; } };
    if (!check_defaults(t_def.retries, t_def.enabled, t_def.offset, t_def.rate, t_def.zeroed, &t_def.name)) { return 11; }
    let t_ovr = match toml::decode<Cfg>("name = \"ovr\"\nretries = 7\nenabled = false\noffset = 12\nrate = 1.25\nzeroed = 99\n") {
        ok(v) => move v, err(_) => { return 12; }
    };
    if (!check_overrides(t_ovr.retries, t_ovr.enabled, t_ovr.offset, t_ovr.rate, t_ovr.zeroed, &t_ovr.name)) { return 13; }
    match toml::decode<Cfg>("") {
        ok(_) => { return 14; },
        err(e) => { if (e.kind != .missing_field) { return 15; } },
    }
    return 0;
}
'''
            )
            xml_code = (
                "module main;\nimport std::xml;\n" + common_types +
                r'''
@xml::Root { name: "cfg" }
struct Cfg: xml::Decode {
    pub name: String;
    pub retries: u32 = 3;
    pub enabled: bool = true;
    pub offset: i32 = -5;
    pub rate: f64 = 2.5;
    @serial::Default
    pub zeroed: i32;
}
@xml::Root { name: "note" }
struct TextCfg: xml::Decode {
    @xml::Attribute
    pub id: i32;
    @xml::Text
    pub count: u32 = 9;
}
fn main(): i32 {
    let x_def = match xml::decode<Cfg>("<cfg><name>svc</name></cfg>") { ok(v) => move v, err(_) => { return 20; } };
    if (!check_defaults(x_def.retries, x_def.enabled, x_def.offset, x_def.rate, x_def.zeroed, &x_def.name)) { return 21; }
    let x_ovr = match xml::decode<Cfg>("<cfg><name>ovr</name><retries>7</retries><enabled>false</enabled><offset>12</offset><rate>1.25</rate><zeroed>99</zeroed></cfg>") {
        ok(v) => move v, err(_) => { return 22; }
    };
    if (!check_overrides(x_ovr.retries, x_ovr.enabled, x_ovr.offset, x_ovr.rate, x_ovr.zeroed, &x_ovr.name)) { return 23; }
    match xml::decode<Cfg>("<cfg/>") {
        ok(_) => { return 24; },
        err(e) => { if (e.kind != .missing_field) { return 25; } },
    }
    let xt_def = match xml::decode<TextCfg>("<note id=\"1\"/>") { ok(v) => v, err(_) => { return 26; } };
    if (xt_def.id != 1 || xt_def.count != 9) { return 27; }
    return 0;
}
'''
            )
            csv_code = (
                "module main;\nimport std::csv;\n" + common_types +
                r'''
struct Cfg: csv::Decode {
    pub name: String;
    pub retries: u32 = 3;
    pub enabled: bool = true;
    pub offset: i32 = -5;
    pub rate: f64 = 2.5;
    @serial::Default
    pub zeroed: i32;
}
fn main(): i32 {
    let c_rows = match csv::decode<Cfg>("name\nsvc\n") { ok(v) => move v, err(_) => { return 30; } };
    if (c_rows.len() != 1 || !check_defaults(c_rows[0].retries, c_rows[0].enabled, c_rows[0].offset, c_rows[0].rate, c_rows[0].zeroed, &c_rows[0].name)) { return 31; }
    let c_ovr = match csv::decode<Cfg>("name,retries,enabled,offset,rate,zeroed\novr,7,false,12,1.25,99\n") {
        ok(v) => move v, err(_) => { return 32; }
    };
    if (c_ovr.len() != 1 || !check_overrides(c_ovr[0].retries, c_ovr[0].enabled, c_ovr[0].offset, c_ovr[0].rate, c_ovr[0].zeroed, &c_ovr[0].name)) { return 33; }
    match csv::decode<Cfg>("retries\n3\n") {
        ok(_) => { return 34; },
        err(e) => { if (e.kind != .missing_field) { return 35; } },
    }
    var pos_opts = csv::Options::no_headers();
    pos_opts.flexible_fields = true;
    let c_pos = match csv::decode_with<Cfg>("svc\n", &pos_opts) { ok(v) => move v, err(_) => { return 36; } };
    if (c_pos.len() != 1 || !check_defaults(c_pos[0].retries, c_pos[0].enabled, c_pos[0].offset, c_pos[0].rate, c_pos[0].zeroed, &c_pos[0].name)) { return 37; }
    return 0;
}
'''
            )
            for fmt_name, src in (("json", json_code), ("toml", toml_code), ("xml", xml_code), ("csv", csv_code)):
                with self.subTest(fmt=fmt_name):
                    with tempfile.TemporaryDirectory() as tmp:
                        self.assertEqual(build_and_run_cx(src, Path(tmp), f"p0_4_{fmt_name}"), 0)

    return [("DataFormatsTests", G27DataFormatsTests)]


def _section_build_embed() -> list[tuple[str, type[unittest.TestCase]]]:
    """L4 `@build::embed` / `@build::embed_text` (history.md#core-ergonomics section 4, D641, D642, D-C231).

Usage: test_embed.py AGNI WORK_DIR

Accepts bytes, text and nested paths (and `..` that stays inside the package); refuses each
package-escape / bad-input class at the trust boundary with its own code (E0890 refused path,
E0891 missing / not a regular file, E0892 over the size bound, E0894 invalid UTF-8 for text); an
edit to an embedded file rebuilds (no stale no-op or CGU hit) while an unchanged rebuild is a
no-op. Project builds (agni.toml, `agni run`) bind each package, dependencies included, to its
own root.
"""
    import json
    import os
    import pathlib
    import shutil
    import subprocess
    import sys
    import unittest

    TOOL = get_compiler()
    WORK = get_work_dir()
    EXE = ".exe" if os.name == "nt" else ""


    def program(body):
        return "module app;\n\nfn main(): i32 {\n" + body + "\n}\n"


    class Embed(unittest.TestCase):
        def package(self, name, files):
            """A fresh tree WORK/name/pkg holding `files` (str -> text, bytes -> bytes); returns its
        main.agni. WORK/name/outside.txt sits just outside the tree for escape attempts."""
            top = WORK / name
            shutil.rmtree(top, ignore_errors=True)
            root = top / "pkg"
            root.mkdir(parents=True)
            (top / "outside.txt").write_text("secret", encoding="utf-8")
            for path, content in files.items():
                target = root / path
                target.parent.mkdir(parents=True, exist_ok=True)
                if isinstance(content, bytes):
                    target.write_bytes(content)
                else:
                    target.write_text(content, encoding="utf-8", newline="\n")
            return root / "main.agni"

        def compile_source(self, *args, cwd=None, env=None):
            return subprocess.run([str(TOOL), *map(str, args)], capture_output=True, text=True,
                                  encoding="utf-8", timeout=120, cwd=cwd, env=env)

        def run_exit(self, main):
            result = self.compile_source("run", main, cwd=main.parent)
            self.assertNotIn("error", result.stderr, result.stderr)
            return result.returncode

        def codes(self, main, env=None):
            result = self.compile_source("check", main, "--format", "json", cwd=main.parent, env=env)
            self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
            report = json.loads(result.stdout)
            return [d["code"] for d in report.get("diagnostics", [])], result.stdout

        def refuse(self, name, call, code, why, files=None, env=None):
            main = self.package(name, {"main.agni": program("    let v = " + call + ";\n    return 0;"),
                                       "ok.txt": "ok", **(files or {})})
            codes, text = self.codes(main, env)
            self.assertIn(code, codes, text)
            self.assertIn(why, text)  # each guard's own message: RED without that guard
            return main

        # Accept.
        def test_bytes_text_nested(self):
            main = self.package("accept", {
                "main.agni": "module app;\n\n"
                           "fn total(bytes: Slice<u8>): i32 {\n    return bytes.len() as i32;\n}\n\n"
                           "fn main(): i32 {\n"
                           "    let bytes = @build::embed(\"assets/deep/blob.bin\");\n"
                           "    let checked = total(@build::embed(\"assets/deep/blob.bin\"));\n"
                           "    let text = @build::embed_text(\"./help.txt\");\n"
                           "    return checked * 10 + (bytes[2] as i32) + (text.byte_len() as i32) * 50;\n}\n",
                "assets/deep/blob.bin": bytes([0, 255, 7, 13]),
                "help.txt": "h\u00e9!"})  # 4 UTF-8 bytes
            self.assertEqual(self.run_exit(main), 4 * 50 + 4 * 10 + 7)  # < 256: POSIX status = 1 byte

        def test_imported_module_relative_to_its_file(self):
            main = self.package("imported", {
                "main.agni": "module app;\n\nimport lib::assets;\n\nfn main(): i32 {\n"
                           "    return assets::size();\n}\n",
                "lib/assets.agni": "module lib::assets;\n\npub fn size(): i32 {\n"
                                 "    return @build::embed(\"blob.bin\").len() as i32;\n}\n",
                "lib/blob.bin": b"12345678"})
            self.assertEqual(self.run_exit(main), 8)
            escape = self.package("imported_escape", {
                "main.agni": "module app;\n\nimport lib::assets;\n\nfn main(): i32 {\n"
                           "    return assets::size();\n}\n",
                "lib/assets.agni": "module lib::assets;\n\npub fn size(): i32 {\n"
                                 "    return @build::embed(\"../../outside.txt\").len() as i32;\n}\n"})
            codes, text = self.codes(escape)
            self.assertIn("E0890", codes, text)

        def test_empty_file(self):
            main = self.package("empty", {"main.agni": program(
                "    return @build::embed(\"e.bin\").len() as i32 + 3;"), "e.bin": b""})
            self.assertEqual(self.run_exit(main), 3)

        # Refusals, one per guard.
        def test_dotdot_inside_accepted(self):
            # `..` is fine while the canonical target stays inside the root (the `src/` + `assets/` layout).
            main = self.package("dotdot_in", {
                "main.agni": "module app;\n\nimport lib::assets;\n\nfn main(): i32 {\n"
                           "    return @build::embed(\"sub/../ok.txt\").len() as i32 * 10 + assets::size();\n}\n",
                "lib/assets.agni": "module lib::assets;\n\npub fn size(): i32 {\n"
                                 "    return @build::embed(\"../data/x.bin\").len() as i32;\n}\n",
                "data/x.bin": b"12345", "sub/x": "x", "ok.txt": "ab"})
            self.assertEqual(self.run_exit(main), 2 * 10 + 5)

        def test_dotdot_escape(self):
            self.refuse("dotdot", '@build::embed("../outside.txt")', "E0890", "outside the package root")
            self.refuse("dotdot2", '@build::embed("sub/../../outside.txt")', "E0890", "outside the package root",
                        {"sub/x": "x"})
            # An escape stays E0890 when the target is missing: no probing outside the root.
            self.refuse("dotdot3", '@build::embed("../nope.txt")', "E0890", "outside the package root")

        def test_absolute(self):
            outside = str((WORK / "absolute" / "outside.txt").as_posix())
            # Windows refuses the drive colon first; POSIX refuses the leading '/'.
            why = "':' (drive" if os.name == "nt" else "absolute path"
            self.refuse("absolute", '@build::embed("' + outside + '")', "E0890", why)
            self.refuse("rooted", '@build::embed("/etc/passwd")', "E0890", "absolute path")

        def test_backslash_and_unc(self):
            self.refuse("backslash", '@build::embed("sub\\\\ok.txt")', "E0890", "use '/' separators")
            self.refuse("unc", '@build::embed("\\\\\\\\?\\\\C:\\\\x")', "E0890", "use '/' separators")
            self.refuse("stream", '@build::embed("ok.txt:secret")', "E0890", "':' (drive")
            self.refuse("control", '@build::embed("ok\\t.txt")', "E0890", "control character")

        def test_device_names(self):
            for name in ("NUL", "con.txt", "COM1", "lpt9.bin", "AUX", "CONIN$", "sub/prn"):
                with self.subTest(name=name):
                    self.refuse("device", '@build::embed("' + name + '")', "E0890", "reserved device name")

        def test_trailing_dot_and_empty_component(self):
            self.refuse("dot", '@build::embed("ok.txt.")', "E0890", "ends with '.' or a space")
            self.refuse("space", '@build::embed("ok.txt ")', "E0890", "ends with '.' or a space")
            self.refuse("double", '@build::embed("sub//ok.txt")', "E0890", "empty path component")
            self.refuse("empty", '@build::embed("")', "E0890", "the path is empty")

        def test_symlink_escape(self):
            main = self.package("symlink", {"main.agni": program(
                '    let v = @build::embed("link.txt");\n    return 0;')})
            try:
                os.symlink(main.parent.parent / "outside.txt", main.parent / "link.txt")
            except (OSError, NotImplementedError) as error:
                self.skipTest(f"symlink creation not permitted on this host: {error}")
            codes, text = self.codes(main)
            self.assertIn("E0890", codes, text)
            self.assertIn("outside the package root", text)

        def test_symlink_inside_accepted(self):
            main = self.package("symlink_in", {"main.agni": program(
                '    return @build::embed("link.txt").len() as i32;'), "real.txt": "abcd"})
            try:
                os.symlink(main.parent / "real.txt", main.parent / "link.txt")
            except (OSError, NotImplementedError) as error:
                self.skipTest(f"symlink creation not permitted on this host: {error}")
            self.assertEqual(self.run_exit(main), 4)

        @unittest.skipUnless(os.name == "nt", "directory junctions are Windows-only")
        def test_junction_escape(self):
            main = self.package("junction", {"main.agni": program(
                '    let v = @build::embed("j/outside.txt");\n    return 0;')})
            made = subprocess.run(["cmd", "/c", "mklink", "/J", str(main.parent / "j"),
                                   str(main.parent.parent)], capture_output=True, text=True)
            self.assertEqual(made.returncode, 0, made.stdout + made.stderr)
            codes, text = self.codes(main)
            self.assertIn("E0890", codes, text)
            self.assertIn("outside the package root", text)

        def test_hard_link_refused(self):
            # HX1.7 (L1348, D-C331): a hard link inside the package naming a file outside has a
            # canonical path inside; a second name is refused whatever it points at.
            main = self.package("hardlink", {"main.agni": program(
                '    let v = @build::embed("hl.txt");\n    return 0;')})
            try:
                os.link(main.parent.parent / "outside.txt", main.parent / "hl.txt")
            except OSError as error:
                self.skipTest(f"hard link creation not permitted on this host: {error}")
            codes, text = self.codes(main)
            self.assertIn("E0890", codes, text)
            self.assertIn("more than one name (hard link)", text)

        def test_link_swapped_in_after_the_check_refused(self):
            # HX1.7 (L1346): the race replayed through the AGNI_INTERNAL_EMBED_RACE seam: `d` passes
            # the canonical-path check, then a junction / symlink to a directory outside takes its
            # name before the read. The opened handle's final path is outside: refused.
            main = self.package("race", {"main.agni": program(
                '    let v = @build::embed("d/data.txt");\n    return 0;'), "d/data.txt": "inside"})
            outside = main.parent.parent / "out"
            outside.mkdir()
            (outside / "data.txt").write_text("secret", encoding="utf-8")
            swap = main.parent / "swap"
            if os.name == "nt":
                made = subprocess.run(["cmd", "/c", "mklink", "/J", str(swap), str(outside)],
                                      capture_output=True, text=True)
                self.assertEqual(made.returncode, 0, made.stdout + made.stderr)
            else:
                os.symlink(outside, swap)
            env = dict(os.environ, AGNI_INTERNAL_EMBED_RACE=str(main.parent / "d") + "|" + str(swap))
            codes, text = self.codes(main, env)
            self.assertIn("E0890", codes, text)
            self.assertIn("a link swapped in after the check", text)

        def test_directory(self):
            self.refuse("directory", '@build::embed("sub")', "E0891", "is not a regular file", {"sub/x.txt": "x"})

        def test_missing(self):
            self.refuse("missing", '@build::embed("nope.bin")', "E0891", "cannot find file")

        def test_over_size(self):
            env = dict(os.environ, AGNI_INTERNAL_EMBED_LIMIT="4")
            self.refuse("size", '@build::embed("big.bin")', "E0892", "exceeds the embed limit", {"big.bin": b"12345"}, env)
            main = self.package("size_ok", {"main.agni": program(
                '    return @build::embed("four.bin").len() as i32;'), "four.bin": b"1234"})
            result = self.compile_source("run", main, cwd=main.parent, env=env)
            self.assertEqual(result.returncode, 4, result.stderr)

        def test_invalid_utf8_text(self):
            self.refuse("utf8", '@build::embed_text("bad.txt")', "E0894", "is not valid UTF-8", {"bad.txt": b"ok\xff"})
            main = self.package("utf8_bytes", {"main.agni": program(
                '    return @build::embed("bad.bin").len() as i32;'), "bad.bin": b"ok\xff"})
            self.assertEqual(self.run_exit(main), 3)

        def test_bad_forms(self):
            self.refuse("unknown", '@build::embedd("ok.txt")', "E0801", "unknown built-in")
            self.refuse("not_literal", '@build::embed(1)', "E0802", "takes one string literal")
            self.refuse("align", '@build::embed("ok.txt", align = 16)', "E0901",
                        "@build::embed does not support options such as `align = N`")

        def test_declaration_position(self):
            main = self.package("declaration", {"main.agni":
                "module app;\n\n@build::embed(\"ok.txt\")\nfn main(): i32 {\n    return 0;\n}\n",
                "ok.txt": "ok"})
            codes, text = self.codes(main)
            self.assertIn("E0801", codes, text)
            self.assertIn("is an expression", text)

        def test_inactive_target_not_read(self):
            # A declaration for another target is dropped before any embed file is read.
            other = "linux" if os.name == "nt" else "windows"
            main = self.package("inactive", {"main.agni":
                "module app;\n\n@target::os(\"" + other + "\")\nfn other(): i32 {\n"
                "    return @build::embed(\"missing.bin\").len() as i32;\n}\n\n"
                "fn main(): i32 {\n    return 5;\n}\n"})
            self.assertEqual(self.run_exit(main), 5)

        # Cache: an edit rebuilds; no edit is a no-op.
        def test_edit_rebuilds(self):
            main = self.package("cache", {"main.agni": program(
                '    return @build::embed("data.bin").len() as i32;'), "data.bin": b"abc"})
            output = main.parent / ("out" + EXE)
            timing = main.parent / "timings.json"

            def build():
                result = self.compile_source("build", main, "-o", output, "--timings", timing, cwd=main.parent)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                return json.loads(timing.read_text())

            def run():
                return subprocess.run([str(output)], timeout=30).returncode

            self.assertFalse(build()["cache_hit"])
            self.assertEqual(run(), 3)
            self.assertTrue(build()["cache_hit"])  # unchanged: the no-op fast path
            (main.parent / "data.bin").write_bytes(b"abcdefg")
            again = build()
            self.assertFalse(again["cache_hit"])
            self.assertEqual(again["counters"]["cgus_reused"], 0)  # the unit's CGU key changed
            self.assertEqual(run(), 7)
            # Same size, new bytes, mtime restored: content decides, not mtimes.
            stat = (main.parent / "data.bin").stat()
            (main.parent / "data.bin").write_bytes(b"ABCDEFG")
            os.utime(main.parent / "data.bin", ns=(stat.st_atime_ns, stat.st_mtime_ns))
            self.assertFalse(build()["cache_hit"])
            self.assertTrue(build()["cache_hit"])

        # Project builds: the bound is the package root (agni.toml directory), per package.
        def tool(self, *args):
            return subprocess.run([str(TOOL), *map(str, args), "--offline"], capture_output=True, text=True,
                                  encoding="utf-8", timeout=180)

        def project(self, name, main_body, files=None, library=None):
            """WORK/name/app (agni.toml + src/main.agni + `files`), plus WORK/name/lib when `library`
        is {"src/lib.agni": text, ...}; returns (app manifest, lib root or None)."""
            top = WORK / name
            shutil.rmtree(top, ignore_errors=True)
            app = top / "app"
            (app / "src").mkdir(parents=True)
            (app / "agni.toml").write_text("[package]\nname = 'app'\nversion = '0.1.0'\nentry = 'src/main.agni'\n")
            (app / "src" / "main.agni").write_text(
                "module main;\n\n" + ("import lib;\n\n" if library else "") + "fn main(): i32 {\n" +
                main_body + "\n}\n")
            (top / "outside.txt").write_text("secret")
            for path, content in (files or {}).items():
                (app / path).parent.mkdir(parents=True, exist_ok=True)
                (app / path).write_bytes(content)
            lib = None
            if library:
                lib = top / "lib"
                (lib / "src").mkdir(parents=True)
                (lib / "agni.toml").write_text(
                    "[package]\nname = 'lib'\nversion = '0.1.0'\nentry = 'src/lib.agni'\n")
                for path, content in library.items():
                    (lib / path).parent.mkdir(parents=True, exist_ok=True)
                    (lib / path).write_bytes(content) if isinstance(content, bytes) else \
                        (lib / path).write_text(content, newline="\n")
                added = self.tool("add", "lib", "--path", lib, "--manifest-path", app / "agni.toml")
                self.assertEqual(added.returncode, 0, added.stdout + added.stderr)
            return app / "agni.toml", lib

        def test_project_package_root(self):
            manifest, _ = self.project("proj", "    return @build::embed(\"../assets/x.bin\").len() as i32;",
                                       {"assets/x.bin": b"abc"})
            self.assertEqual(self.tool("run", "--manifest-path", manifest).returncode, 3)
            self.assertEqual(self.tool("run", "--manifest-path", manifest).returncode, 3)  # no-op
            (manifest.parent / "assets" / "x.bin").write_bytes(b"abcdefg")
            self.assertEqual(self.tool("run", "--manifest-path", manifest).returncode, 7)  # edit rebuilds
            # Past the package root (agni.toml's directory): refused, existing or missing target.
            for target in ("../../outside.txt", "../../nope.txt"):
                with self.subTest(target=target):
                    main = manifest.parent / "src" / "main.agni"
                    main.write_text("module main;\n\nfn main(): i32 {\n    return @build::embed(\"" + target +
                                    "\").len() as i32;\n}\n")
                    result = self.tool("check", "--manifest-path", manifest)
                    self.assertNotEqual(result.returncode, 0, result.stdout)
                    self.assertIn("E0890", result.stdout + result.stderr)

        def test_project_dependency_bound_to_its_own_root(self):
            library = {"src/lib.agni": "module lib;\n\npub fn size(): i32 {\n"
                                     "    return @build::embed(\"../assets/d.bin\").len() as i32;\n}\n",
                       "assets/d.bin": b"1234"}
            manifest, lib = self.project("dep_ok", "    return lib::size();", library=library)
            self.assertEqual(self.tool("run", "--manifest-path", manifest).returncode, 4)
            # `..` out of the dependency into the root package: refused, existing target.
            escapes = {"dotdot": "../../app/shared.txt"}
            # A symlink inside the dependency that lands inside the root package: refused too.
            for name, target in escapes.items():
                with self.subTest(name=name):
                    manifest, lib = self.project("dep_" + name, "    return lib::size();", {"shared.txt": b"s"},
                                                 {"src/lib.agni": library["src/lib.agni"].replace("../assets/d.bin", target)})
                    result = self.tool("check", "--manifest-path", manifest)
                    self.assertNotEqual(result.returncode, 0, result.stdout)
                    self.assertIn("E0890", result.stdout + result.stderr)
            manifest, lib = self.project("dep_symlink", "    return lib::size();", {"shared.txt": b"s"},
                                         {"src/lib.agni": library["src/lib.agni"].replace("../assets/d.bin", "link.txt")})
            try:
                os.symlink(manifest.parent / "shared.txt", lib / "src" / "link.txt")
            except (OSError, NotImplementedError) as error:
                self.skipTest(f"symlink creation not permitted on this host: {error}")
            result = self.tool("check", "--manifest-path", manifest)
            self.assertNotEqual(result.returncode, 0, result.stdout)
            self.assertIn("E0890", result.stdout + result.stderr)
            self.assertIn("outside the package root", result.stdout + result.stderr)

    return [("Embed", Embed)]


def _section_stdlib_audit_remediation():
    import subprocess

    class StdlibAuditRemediation(unittest.TestCase):
        def check_reject(self, name: str, code: str, expected_code: str) -> None:
            agni = get_compiler()
            with tempfile.TemporaryDirectory() as tmp:
                src = Path(tmp) / f"{name}.agni"
                src.write_text(code, encoding="utf-8")
                res = subprocess.run(
                    [str(agni), "check", "--no-daemon", str(src)],
                    capture_output=True,
                    text=True,
                    encoding="utf-8",
                    errors="replace",
                )
                self.assertNotEqual(res.returncode, 0, res.stdout + res.stderr)
                self.assertIn(expected_code, res.stdout + res.stderr)

        def build_and_run(self, name: str, code: str) -> int:
            agni = get_compiler()
            with tempfile.TemporaryDirectory() as tmp:
                src = Path(tmp) / f"{name}.agni"
                out = Path(tmp) / (f"{name}.exe" if os.name == "nt" else name)
                src.write_text(code, encoding="utf-8")
                b = subprocess.run(
                    [str(agni), "build", "--no-daemon", str(src), "-o", str(out)],
                    capture_output=True,
                    text=True,
                    encoding="utf-8",
                    errors="replace",
                )
                self.assertEqual(b.returncode, 0, b.stdout + b.stderr)
                r = subprocess.run([str(out)], capture_output=True, text=True, timeout=30)
                return r.returncode

        def test_01_capability_and_ownership_rejections(self) -> None:
            # C9: ReadRef is !Copy (duplicating a shared ReadRef must fail move/use-after-move).
            self.check_reject(
                "read_ref_not_copy",
                """module main;
import std::io::stream;
import std::io::stream::SliceReader;
import std::io::stream::ReadRef;

fn main(): i32 {
    var data: u8[2] = [1, 2];
    var r = SliceReader::new(data[0..2]);
    let rr = ReadRef<SliceReader>::new(&mut r);
    let a = rr;
    let b = rr;
    discard a;
    discard b;
    return 0;
}
""",
                "E0",
            )
            # H3: ErasedOp is !Transfer (awaiting erased::boxed in a non-@task::local async fn must fail).
            self.check_reject(
                "erased_op_not_transfer",
                """module main;
import std::task;
import std::task::erased;

async fn leaf(): i32 { return 7; }
async fn non_local(): i32 {
    return await erased::boxed(leaf());
}
fn main(): i32 {
    return task::block_on(non_local());
}
""",
                "E0",
            )

            # C8: Arena.create requires T: NoDrop (cannot allocate owning String into bump arena).
            self.check_reject(
                "arena_create_nodrop",
                """module main;
import std::memory::alloc_ref::AllocRef;
import std::memory::arena::Arena;
import std::string::String;

fn main(): i32 {
    let arena = Arena::new(AllocRef::heap());
    let s = arena.create<String>(String::from("leak"));
    discard s;
    return 0;
}
""",
                "E0",
            )

        def test_02_runtime_remediation_invariants(self) -> None:
            code = r'''module main;

import std::archive::path as apath;
import std::collection::fixed_bit_set::FixedBitSet;
import std::collection::hash_map::Map;
import std::memory::alloc_ref::AllocRef;
import std::memory::arena::Arena;
import std::result;
import std::sql::value as sqlv;
import std::string::String;
import std::sync::mpsc;

fn main(): i32 {
    // C8: Arena create/reset for NoDrop allocations.
    var arena = Arena::new(AllocRef::heap());
    {
        let p = arena.create<u64>(42);
        if (*p != 42) { return 12; }
    }
    arena.reset();

    // H7/W27: FixedBitSet tail-bit masking on fill/count_ones/last_zero.
    var bs = FixedBitSet<10>::new();
    bs.fill();
    discard bs.remove(0);
    discard bs.remove(9);
    if (bs.count_ones() != 8) { return 20; }
    if (bs.contains(0) || bs.contains(9) || !bs.contains(1)) { return 21; }

    // H10/W47: Map insert/get/remove/rehash with randomized SipHash.
    var map = Map<i32, i32>::new();
    var i: i32 = 0;
    while (i < 64) {
        discard map.insert(i, i * 3);
        i += 1;
    }
    if (map.len() != 64) { return 30; }
    let probe: i32 = 12;
    if let v = map.get(&probe) {
        if (*v != 36) { return 31; }
    } else {
        return 32;
    }
    var smap = Map<String, i32>::new();
    discard smap.insert(String::from("alpha"), 11);
    discard smap.insert(String::from("beta"), 22);
    let sk = String::from("beta");
    if let sv = smap.get(&sk) {
        if (*sv != 22) { return 33; }
    } else {
        return 34;
    }

    // C5: bounded mpsc channel respects capacity.
    let ch = mpsc::channel<i32>(2);
    let tx = move ch.sender;
    var rx = move ch.receiver;
    if (tx.try_send(10).is_err()) { return 40; }
    if (tx.try_send(20).is_err()) { return 41; }
    if (tx.try_send(30).is_ok()) { return 42; }
    match rx.try_recv() {
        ok(v) => { if (v != 10) { return 43; } },
        err(_) => { return 44; },
    }

    // C7: archive path validation rejects traversal, absolute, drive, and NUL.
    if (apath::validate_archive_path("a/b/c.txt", 256).is_err()) { return 50; }
    if (apath::validate_archive_path("../evil.txt", 256).is_ok()) { return 51; }
    if (apath::validate_archive_path("/etc/passwd", 256).is_ok()) { return 52; }
    if (apath::validate_archive_path("C:/Windows/win.ini", 256).is_ok()) { return 53; }
    if (apath::validate_archive_path("a/C:evil.txt", 256).is_ok()) { return 54; }

    // W93/W94: SQL bind_named skips string literals/comments and rejects unterminated quotes.
    let id_val: i64 = 7;
    let np = match sqlv::NamedParam::of("id", &id_val) { ok(p) => move p, err(_) => { return 59; } };
    var params: sqlv::NamedParam[1] = [move np];
    let st = match sqlv::bind_named("SELECT '@id' /* @id */ FROM t WHERE id = @id", params[0..1]) {
        ok(s) => move s,
        err(_) => { return 60; },
    };
    if (st.params.len() != 1) { return 61; }
    if (st.sql.view() != "SELECT '@id' /* @id */ FROM t WHERE id = ?") { return 62; }
    if (sqlv::bind_named("SELECT 'unterminated @id", params[0..1]).is_ok()) { return 63; }

    return 0;
}
'''
            self.assertEqual(self.build_and_run("audit_remed", code), 0)

    return [("StdlibAuditRemediation", StdlibAuditRemediation)]


for _factory in (
    _section_import_hygiene,
    _section_export_index,
    _section_decl_only_std,
    _section_contract_cards,
    _section_std_naming,
    _section_std_consolidation,
    _section_driver_decoupling,
    _section_std_core_apis,
    _section_data_formats,
    _section_build_embed,
    _section_stdlib_audit_remediation,
):
    for _pub_name, _cls in _factory():
        _cls.__name__ = _pub_name
        _cls.__qualname__ = _pub_name
        globals()[_pub_name] = _cls


def _run_main() -> None:
    args = list(_REMAINING_ARGV)
    if os.environ.get("AGNI_TEST_SHARD") and not args:
        mod = sys.modules[__name__]
        suite = unittest.defaultTestLoader.loadTestsFromModule(mod)
        all_names: list[str] = []
        for group in suite:
            for case in group:
                all_names.append(f"{case.__class__.__name__}.{case._testMethodName}")
        all_names.sort()
        selected = ctest_shard.pick(all_names)
        if not selected:
            return
        args = selected
    unittest.main(argv=[sys.argv[0], *args])


if __name__ == "__main__":
    _run_main()
