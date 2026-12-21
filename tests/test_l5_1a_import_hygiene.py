"""L5.1a std import hygiene tests: leaf imports, kdf split, uuid closure <= 25, and compiler lint."""

import json
import os
import pathlib
import re
import subprocess
import sys
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parent.parent
STDLIB_ROOT = ROOT / "stdlib"
STD_DIR = STDLIB_ROOT / "std"


def find_agni() -> pathlib.Path:
    exe = "agni.exe" if os.name == "nt" else "agni"
    if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
        arg_path = pathlib.Path(sys.argv[1])
        if arg_path.is_file():
            sys.argv.pop(1)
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


CLI = find_agni()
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


if __name__ == "__main__":
    unittest.main()
