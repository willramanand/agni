"""Lint, safety annotations, quick-fix, policy, and first-party audit integration suite."""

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

def _section_safety_lint() -> list[tuple[str, type[unittest.TestCase]]]:
    """LC4 Part 1 tests: `/// SAFETY(<class>)` lint (W0932) for unsafe blocks and impl unsafe opt-ins."""

    from concurrent.futures import ThreadPoolExecutor
    import json
    import os
    from pathlib import Path
    import re
    import subprocess
    import sys
    import tempfile
    import threading
    import unittest


    ROOT = _AGNI_REPO_ROOT


    def _default_compiler() -> Path:
        exe = "agni.exe" if os.name == "nt" else "agni"
        for build_dir in ("build-release", "build", "build-debug"):
            candidate = ROOT / build_dir / exe
            if candidate.is_file():
                return candidate.resolve()
        return (ROOT / "build-release" / exe).resolve()


    COMPILER = get_compiler()


    class Lc4SafetyLintTests(unittest.TestCase):
        def setUp(self):
            work = tempfile.TemporaryDirectory(prefix="lc4-")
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
            self.env.pop("AGNI_STD_SAFETY_LINT", None)
            self.env.pop("CRUX_STD_SAFETY_LINT", None)

        def check_source(self, name: str, source: str, extra_args=(), extra_env=None):
            src = self.root / f"{name}.agni"
            src.write_text(source, encoding="utf-8", newline="\n")
            env = dict(self.env)
            if extra_env:
                env.update(extra_env)
            res = subprocess.run(
                [
                    str(COMPILER),
                    "check",
                    str(src),
                    "--no-daemon",
                    "--lint",
                    "--format",
                    "json",
                    "--diagnostics-version",
                    "1.2",
                    *extra_args,
                ],
                cwd=self.root,
                env=env,
                capture_output=True,
                text=True,
                timeout=120,
            )
            return src, res, json.loads(res.stdout)

        def test_untagged_unsafe_block_emits_warning_and_denies_with_flag(self):
            code = """module lc4_untagged_block;

pub fn peek_ptr(p: i32*): i32 {
    var out: i32 = 0;
    unsafe {
        out = *p;
    }
    return out;
}

fn main(): i32 {
    return 0;
}
"""
            _, res, data = self.check_source("untagged_block", code)
            self.assertEqual(res.returncode, 0, data)
            w932 = [d for d in data.get("diagnostics", []) if d["code"] == "W0932"]
            self.assertEqual(len(w932), 1, data)
            self.assertEqual(w932[0].get("rule"), "safety.missing-tag", w932)

            _, deny_res, deny_data = self.check_source(
                "untagged_block", code, extra_args=("--deny-warnings",)
            )
            self.assertNotEqual(deny_res.returncode, 0, deny_data)
            self.assertTrue(any(d["code"] == "W0932" for d in deny_data.get("diagnostics", [])), deny_data)

        def test_doc_check_recognizes_safety_comments_only_on_unsafe_blocks(self):
            code = """module lc4_block_docs;
fn main() {
    var x: i32 = 0;
    let p = &raw mut x;
    /// SAFETY(raw-rw): p points at the live local x.
    unsafe { *p = 1; }
    /// An ordinary orphan comment.
    unsafe { *p = 2; }
    /// SAFETY(bad_class): still checked by the safety lint.
    unsafe { *p = 3; }
    /// SAFETY(raw-rw): this does not document an unsafe block.
    discard x;
}
"""
            _, res, data = self.check_source("block_docs", code, extra_args=("--doc-check",))
            self.assertEqual(res.returncode, 0, data)
            warnings = data["diagnostics"]
            self.assertEqual([d["primary_span"]["start_line"] for d in warnings if d["code"] == "W0701"],
                             [7, 11], data)
            self.assertCountEqual([d["rule"] for d in warnings if d["code"] == "W0932"],
                                  ["safety.missing-tag", "safety.invalid-tag"], data)

        def test_non_doc_or_invalid_safety_class_rejected(self):
            # Plain // comment without /// is rejected.
            non_doc = """module lc4_non_doc;

pub fn peek_ptr(p: i32*): i32 {
    var out: i32 = 0;
    // SAFETY(raw-rw): caller passes valid pointer
    unsafe {
        out = *p;
    }
    return out;
}

fn main(): i32 {
    return 0;
}
"""
            _, _, data_nd = self.check_source("non_doc", non_doc)
            w932_nd = [d for d in data_nd.get("diagnostics", []) if d["code"] == "W0932"]
            self.assertEqual(len(w932_nd), 1, data_nd)
            self.assertEqual(w932_nd[0].get("rule"), "safety.missing-tag", w932_nd)

            # Invalid class tag name.
            bad_cls = """module lc4_bad_class;

pub fn peek_ptr(p: i32*): i32 {
    var out: i32 = 0;
    /// SAFETY(not_a_real_class): bogus class
    unsafe {
        out = *p;
    }
    return out;
}

fn main(): i32 {
    return 0;
}
"""
            _, _, data_bc = self.check_source("bad_class", bad_cls)
            w932_bc = [d for d in data_bc.get("diagnostics", []) if d["code"] == "W0932"]
            self.assertEqual(len(w932_bc), 1, data_bc)
            self.assertEqual(w932_bc[0].get("rule"), "safety.invalid-tag", w932_bc)

            # Unparenthesized /// SAFETY: without (<class>).
            untagged = """module lc4_unparenthesized;

pub fn peek_ptr(p: i32*): i32 {
    var out: i32 = 0;
    /// SAFETY: missing class parens
    unsafe {
        out = *p;
    }
    return out;
}

fn main(): i32 {
    return 0;
}
"""
            _, _, data_up = self.check_source("unparenthesized", untagged)
            w932_up = [d for d in data_up.get("diagnostics", []) if d["code"] == "W0932"]
            self.assertEqual(len(w932_up), 1, data_up)
            self.assertEqual(w932_up[0].get("rule"), "safety.invalid-tag", w932_up)

        def test_impl_unsafe_optin_requires_valid_safety_tag(self):
            bad_optin = """module lc4_bad_optin;

pub struct RawHandle {
    ptr: u8*;
}

/// Unchecked doc comment without required tag
RawHandle impl unsafe Transfer;

pub struct TaggedOwner {
    ptr: u8*;
}

/// SAFETY(M1): owns unique buffer; never aliased
TaggedOwner impl unsafe Transfer;

pub struct InvalidTagHandle {
    ptr: u8*;
}

/// SAFETY(madeup): invalid tag on impl unsafe
InvalidTagHandle impl unsafe Transfer;

fn main(): i32 { return 0; }
"""
            _, res, data = self.check_source("bad_optin", bad_optin)
            self.assertEqual(res.returncode, 0, data)
            w932 = [d for d in data.get("diagnostics", []) if d["code"] == "W0932"]
            self.assertEqual(len(w932), 2, data)
            rules = sorted(d.get("rule", "") for d in w932)
            self.assertEqual(rules, ["safety.invalid-tag", "safety.missing-tag"], w932)

        def test_valid_safety_classes_and_m1_m7_pass_cleanly(self):
            blocks = []
            valid_tags = (
                "owner", "immutable", "sync", "handle", "confined", "carried",
                "ffi", "init", "pun", "raw-rw", "parts", "alloc",
                "M1", "M2", "M3", "M4", "M5", "M6", "M7",
            )
            for idx, tag in enumerate(valid_tags):
                blocks.append(
                    f"pub fn f_{idx}(p: i32*): i32 {{\n"
                    f"    var out: i32 = 0;\n"
                    f"    /// SAFETY({tag}): verified precondition\n"
                    f"    unsafe {{\n"
                    f"        out = *p;\n"
                    f"    }}\n"
                    f"    return out;\n"
                    f"}}"
                )
            code = (
                "module lc4_all_valid;\n"
                "/// SAFETY(owner): uniquely owned backing pointer\n"
                "pub struct Buf: unsafe Transfer {\n"
                "    raw: u8*;\n"
                "}\n"
                "/// SAFETY(sync): thread-safe shared guard\n"
                "Buf impl unsafe Share;\n"
                + "\n".join(blocks)
                + "\nfn main(): i32 {\n    return 0;\n}\n"
            )
            _, res, data = self.check_source("all_valid", code, extra_args=("--deny-warnings",))
            w932 = [d for d in data.get("diagnostics", []) if d["code"] == "W0932"]
            self.assertEqual(w932, [], data)
            self.assertEqual(res.returncode, 0, data)

        def test_std_safety_lint_opt_in_enforcement_mode(self):
            std_file = ROOT / "stdlib" / "std" / "atomic.agni"
            env_default = dict(self.env)
            res_default = subprocess.run(
                [
                    str(COMPILER),
                    "check",
                    str(std_file),
                    "--no-daemon",
                    "--lint",
                    "--format",
                    "json",
                    "--diagnostics-version",
                    "1.2",
                ],
                cwd=ROOT,
                env=env_default,
                capture_output=True,
                text=True,
                timeout=120,
            )
            data_default = json.loads(res_default.stdout)
            w932_default = [d for d in data_default.get("diagnostics", []) if d["code"] == "W0932"]
            self.assertEqual(w932_default, [], data_default)

            env_optin = dict(self.env, AGNI_STD_SAFETY_LINT="1")
            res_optin = subprocess.run(
                [
                    str(COMPILER),
                    "check",
                    str(std_file),
                    "--no-daemon",
                    "--lint",
                    "--deny-warnings",
                    "--format",
                    "json",
                    "--diagnostics-version",
                    "1.2",
                ],
                cwd=ROOT,
                env=env_optin,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertEqual(res_optin.returncode, 0, res_optin.stdout + res_optin.stderr)
            data_optin = json.loads(res_optin.stdout)
            w932_optin = [d for d in data_optin.get("diagnostics", []) if d["code"] == "W0932"]
            self.assertEqual(w932_optin, [], data_optin)

        def test_std_zero_untagged_safety_gate(self):
            std_dir = ROOT / "stdlib" / "std"
            valid_classes = {
                "owner", "immutable", "sync", "handle", "confined", "carried",
                "ffi", "init", "pun", "raw-rw", "parts", "alloc",
                "M1", "M2", "M3", "M4", "M5", "M6", "M7",
            }
            tag_re = re.compile(r"///\s*SAFETY\(([A-Za-z0-9_-]+)\):")

            # 1. Source gate (catches uninstantiated generic bodies too).
            check_files = set()
            for path in sorted(std_dir.rglob("*.agni")):
                rel = path.relative_to(std_dir).as_posix()
                if rel == "result.agni":
                    continue
                text = path.read_text(encoding="utf-8")
                if path.parent == std_dir or "unsafe" in text:
                    check_files.add(path)
                lines = text.splitlines()
                for idx, line in enumerate(lines):
                    for m in tag_re.finditer(line):
                        self.assertIn(
                            m.group(1),
                            valid_classes,
                            f"invalid SAFETY class in {rel}:{idx + 1}",
                        )
                    code = line.split("//")[0].strip()
                    if not code:
                        continue
                    if re.search(r"\bimpl\b[^;\n]*\bunsafe\b", code) or re.search(
                        r"\bunsafe\s*\{", code
                    ):
                        j = idx - 1
                        found = False
                        while j >= 0:
                            prev = lines[j].strip()
                            if tag_re.search(prev):
                                found = True
                                break
                            if prev.startswith("///") or prev.startswith("@"):
                                j -= 1
                                continue
                            break
                        self.assertTrue(found, f"missing /// SAFETY(<class>) above {rel}:{idx + 1}: {code}")

            # 2. Compiler lint gate under AGNI_STD_SAFETY_LINT=1 across all 3 targets.
            targets = ("windows-x64", "linux-x64", "macos-arm64")
            tls = threading.local()

            def run_one(args):
                path, target = args
                cache_dir = getattr(tls, "cache_dir", None)
                if cache_dir is None:
                    cache_dir = str(self.root / f"std-gate-{target}")
                    tls.cache_dir = cache_dir
                env = dict(self.env, AGNI_STD_SAFETY_LINT="1", AGNI_STD_CACHE=cache_dir, AGNI_STD_SNAPSHOT="on")
                res = subprocess.run(
                    [
                        str(COMPILER),
                        "check",
                        str(path),
                        "--no-daemon",
                        "--lint",
                        "--target",
                        target,
                        "--format",
                        "json",
                        "--diagnostics-version",
                        "1.2",
                    ],
                    cwd=ROOT,
                    env=env,
                    capture_output=True,
                    text=True,
                    timeout=120,
                )
                data = json.loads(res.stdout)
                w932 = [d for d in data.get("diagnostics", []) if d["code"] == "W0932"]
                errs = [d for d in data.get("diagnostics", []) if d["severity"] == "error"]
                return (path.relative_to(std_dir).as_posix(), target, res.returncode, w932, errs)

            jobs = [(p, t) for p in sorted(check_files) for t in targets]
            with ThreadPoolExecutor(max_workers=min(8, os.cpu_count() or 4)) as ex:
                for rel, target, rc, w932, errs in ex.map(run_one, jobs):
                    self.assertEqual(w932, [], f"W0932 in {rel} [{target}]: {w932}")
                    self.assertEqual(errs, [], f"errors in {rel} [{target}]: {errs}")
                    self.assertEqual(rc, 0, f"non-zero exit for {rel} [{target}]")


    def list_safety_lint_cases():
        """Enumerate logical unittest cases and stdlib safety-lint (file, target) matrix (Test-Perf P00)."""
        std_dir = ROOT / "stdlib" / "std"
        targets = ("windows-x64", "linux-x64", "macos-arm64")
        check_files = []
        for path in sorted(std_dir.rglob("*.agni")):
            rel = path.relative_to(std_dir).as_posix()
            if rel == "result.agni":
                continue
            text = path.read_text(encoding="utf-8")
            if path.parent == std_dir or "unsafe" in text:
                check_files.append(rel)

        methods = sorted(
            name for name in dir(Lc4SafetyLintTests)
            if name.startswith("test_") and callable(getattr(Lc4SafetyLintTests, name))
        )
        cases = []
        for method in methods:
            cases.append({
                "id": f"lc4-safety-lint::Lc4SafetyLintTests::{method}",
                "kind": "unittest",
                "method": method,
            })
        for rel in check_files:
            for target in targets:
                cases.append({
                    "id": f"lc4-safety-lint::std-gate::{rel}::{target}",
                    "kind": "std_target_check",
                    "file": f"stdlib/std/{rel}",
                    "target": target,
                })
        return {
            "schema": "agni-case-inventory/1",
            "suite": "lc4-safety-lint",
            "targets": list(targets),
            "std_file_count": len(check_files),
            "cases": cases,
        }

    return [("Lc4SafetyLintTests", Lc4SafetyLintTests)]


def _section_lint_and_fix() -> list[tuple[str, type[unittest.TestCase]]]:
    """AS-04 tests: W0928/W0938 split, W0939 redundant return move, and `agni fix --code` / `--test`.

Usage:
  python -I tests/test_as04_lint_and_fix.py [<agni>] [<work_dir>]
"""
    import json
    import os
    from pathlib import Path
    import shutil
    import subprocess
    import sys

    HERE = _AGNI_TESTS_DIR
    REPO = HERE.parent
    EXE = ".exe" if os.name == "nt" else ""


    def find_bin(name, explicit=None):
        if explicit:
            return Path(explicit).resolve()
        for cand in (
            REPO / "build-release" / f"{name}{EXE}",
            REPO / "build" / f"{name}{EXE}",
            REPO / "build" / "Release" / f"{name}{EXE}",
        ):
            if cand.is_file():
                return cand
        raise RuntimeError(f"{name} binary not found")


    def run_source(agni, args, cwd=None):
        env = os.environ.copy()
        env.setdefault("AGNI_STD_CACHE", "off")
        return subprocess.run(
            [str(agni), *args],
            cwd=cwd,
            env=env,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
        )


    def run_agni(agni, args, cwd=None):
        env = os.environ.copy()
        env.setdefault("AGNI_STD_CACHE", "off")
        return subprocess.run(
            [str(agni), *args],
            cwd=cwd,
            env=env,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
        )


    def apply_byte_fixes(raw_bytes, diagnostics):
        edits = []
        for d in diagnostics:
            for fx in d.get("fixes", []):
                for ed in fx.get("edits", []):
                    edits.append((ed["start_byte"], ed["end_byte"], ed["replacement"]))
        for start, end, repl in sorted(edits, reverse=True):
            raw_bytes = raw_bytes[:start] + repl.encode("utf-8") + raw_bytes[end:]
        return raw_bytes


    def test_w0939_redundant_return_move(agni, work):
        src = work / "w0939_cases.agni"
        src.write_text(
            "module main;\n"
            "\n"
            "struct Owned { tag: i32; }\n"
            "drop fn Owned(self: &mut Owned) {}\n"
            "\n"
            "struct Pair { a: Owned; b: Owned; }\n"
            "enum Pick { First, Second }\n"
            "\n"
            "struct ErrBox { code: i32; }\n"
            "drop fn ErrBox(self: &mut ErrBox) {}\n"
            "\n"
            "interface Marker {\n"
            "    fn id(): i32;\n"
            "}\n"
            "struct ImplMarker: Marker { v: i32; }\n"
            "fn ImplMarker.id(): i32 { return self.v; }\n"
            "drop fn ImplMarker(self: &mut ImplMarker) {}\n"
            "\n"
            "fn ret_direct(): Owned {\n"
            "    let x = Owned { tag: 1 };\n"
            "    return move x;\n"
            "}\n"
            "\n"
            "fn ret_ok(): Owned fails ErrBox {\n"
            "    let x = Owned { tag: 2 };\n"
            "    return ok(move x);\n"
            "}\n"
            "\n"
            "fn ret_err(): i32 fails ErrBox {\n"
            "    let e = ErrBox { code: 3 };\n"
            "    return err(move e);\n"
            "}\n"
            "\n"
            "fn ret_match(flag: Pick): Owned {\n"
            "    let a = Owned { tag: 4 };\n"
            "    let b = Owned { tag: 5 };\n"
            "    return match (flag) {\n"
            "        .First => move a,\n"
            "        .Second => move b,\n"
            "    };\n"
            "}\n"
            "\n"
            "fn ret_field(): Owned {\n"
            "    let p = Pair { a: Owned { tag: 6 }, b: Owned { tag: 7 } };\n"
            "    return move p.a;\n"
            "}\n"
            "\n"
            "fn ret_opt(): Owned? {\n"
            "    let x = Owned { tag: 8 };\n"
            "    return move x;\n"
            "}\n"
            "\n"
            "fn ret_iface(): own Marker {\n"
            "    let m: own ImplMarker = new ImplMarker { v: 9 };\n"
            "    return move m;\n"
            "}\n"
            "\n"
            "// Must NOT flag: closure captures ($env roots), including inferred-move FnOnce closures\n"
            "fn ret_capture(): Owned {\n"
            "    let x = Owned { tag: 10 };\n"
            "    let f = fn [move x](): Owned { return move x; };\n"
            "    return f();\n"
            "}\n"
            "\n"
            "fn ret_inferred_capture(): Owned {\n"
            "    let x = Owned { tag: 16 };\n"
            "    let f = fn (): Owned { return move x; };\n"
            "    return f();\n"
            "}\n"
            "\n"
            "// Must NOT flag: shadowed ok function\n"
            "fn ok(v: Owned): Owned { return v; }\n"
            "fn ret_shadowed(): Owned {\n"
            "    let x = Owned { tag: 11 };\n"
            "    return ok(move x);\n"
            "}\n"
            "\n"
            "// Must NOT flag: early drop & loan ending\n"
            "fn early_drop_and_loan(): i32 {\n"
            "    let x = Owned { tag: 12 };\n"
            "    discard move x;\n"
            "    var n: i32 = 1;\n"
            "    let r = &n;\n"
            "    discard r;\n"
            "    n = 2;\n"
            "    return n;\n"
            "}\n"
            "\n"
            "// Must NOT flag: suppressed by allow(w0939)\n"
            "fn ret_suppressed(): Owned {\n"
            "    let x = Owned { tag: 13 };\n"
            "    // allow(w0939)\n"
            "    return move x;\n"
            "}\n"
            "\n"
            "// Must NOT flag: borrowed/owned projections and Copy places (excluded from return_move_place)\n"
            "fn ret_ref_field_copy(): i32 {\n"
            "    let x = Owned { tag: 14 };\n"
            "    let r = &x;\n"
            "    return move r.tag;\n"
            "}\n"
            "\n"
            "fn ret_own_field_copy(): i32 {\n"
            "    let p = new Owned { tag: 15 };\n"
            "    return move p.tag;\n"
            "}\n"
            "\n"
            "fn main(): i32 {\n"
            "    let _a = ret_direct();\n"
            "    discard ret_ok();\n"
            "    discard ret_err();\n"
            "    let _m = ret_match(.First);\n"
            "    let _f = ret_field();\n"
            "    let _o = ret_opt();\n"
            "    let _i = ret_iface();\n"
            "    let _c = ret_capture();\n"
            "    let _ic = ret_inferred_capture();\n"
            "    let _s = ret_shadowed();\n"
            "    let _sup = ret_suppressed();\n"
            "    if (ret_ref_field_copy() != 14 || ret_own_field_copy() != 15) { return 1; }\n"
            "    return early_drop_and_loan() - 2;\n"
            "}\n",
            encoding="utf-8",
        )

        res = run_source(agni, ["check", str(src), "--lint", "--format", "json"])
        assert res.returncode == 0, f"check failed:\n{res.stdout}\n{res.stderr}"
        data = json.loads(res.stdout)
        w939 = [d for d in data["diagnostics"] if d["code"] == "W0939"]
        lines = src.read_text(encoding="utf-8").splitlines()
        flagged = [lines[d["primary_span"]["start_line"] - 1].strip() for d in w939]
        expected = [
            "return move x;",
            "return ok(move x);",
            "return err(move e);",
            ".First => move a,",
            ".Second => move b,",
            "return move p.a;",
            "return move x;",
            "return move m;",
        ]
        assert flagged == expected, f"expected {expected}, got {flagged}\nall diags: {data['diagnostics']}"
        for d in w939:
            assert d.get("fixes"), f"expected mechanical fix on {d}"

        fixed = work / "w0939_fixed.agni"
        fixed.write_bytes(apply_byte_fixes(src.read_bytes(), w939))
        res_fixed = run_source(agni, ["check", str(fixed), "--lint", "--deny-warnings", "--format", "json"])
        assert res_fixed.returncode == 0, f"fixed check failed:\n{res_fixed.stdout}\n{res_fixed.stderr}"
        print("ok   1. W0939 redundant return move detection, exclusions, and autofix")


    def test_agni_fix_code_and_test(agni, work):
        pkg = work / "fix_pkg"
        dep = pkg / "deps" / "subpkg"
        (pkg / "src").mkdir(parents=True)
        (pkg / "tests").mkdir(parents=True)
        (dep / "src").mkdir(parents=True)
        (dep / "agni.toml").write_text(
            '[package]\nname = "subpkg"\nversion = "0.1.0"\n',
            encoding="utf-8",
        )
        dep_orig = (
            "module subpkg;\n"
            "pub fn dep_val(): i32 {\n"
            "    discard 99;\n"
            "    return 7;\n"
            "}\n"
        )
        (dep / "src" / "lib.agni").write_text(dep_orig, encoding="utf-8")
        (pkg / "agni.toml").write_text(
            '[package]\nname = "fix_pkg"\nversion = "0.1.0"\n\n'
            '[dependencies]\nsubpkg = { path = "deps/subpkg" }\n',
            encoding="utf-8",
        )
        lib_src = (
            "module fix_pkg;\n"
            "import subpkg;\n"
            "\n"
            "pub struct Boxed { pub v: i32; }\n"
            "drop fn Boxed(self: &mut Boxed) {}\n"
            "\n"
            "pub fn make_boxed(v: i32): Boxed {\n"
            "    let b = Boxed { v: v + subpkg::dep_val() };\n"
            "    return move b;\n"
            "}\n"
            "\n"
            "pub fn helper(): i32 {\n"
            "    discard 42;\n"
            "    return 1;\n"
            "}\n"
            "\n"
            "test \"unit_lints\" {\n"
            "    discard helper();\n"
            "}\n"
        )
        test_src = (
            "module main;\n"
            "import fix_pkg;\n"
            "\n"
            "fn build_one(): fix_pkg::Boxed {\n"
            "    let b = fix_pkg::make_boxed(7);\n"
            "    return move b;\n"
            "}\n"
            "\n"
            "fn main(): i32 {\n"
            "    discard fix_pkg::helper();\n"
            "    let _b = build_one();\n"
            "    return 0;\n"
            "}\n"
        )
        (pkg / "src" / "lib.agni").write_text(lib_src, encoding="utf-8")
        (pkg / "tests" / "integ.agni").write_text(test_src, encoding="utf-8")

        r_fetch = run_agni(agni, ["fetch"], cwd=pkg)
        assert r_fetch.returncode == 0, f"fetch failed:\n{r_fetch.stdout}\n{r_fetch.stderr}"

        # 2a. Unknown --code is rejected.
        bad = run_agni(agni, ["fix", "--code", "W9999"], cwd=pkg)
        assert bad.returncode != 0, f"expected unknown --code to fail: {bad.stdout}\n{bad.stderr}"

        # 2b. --code W0938 fixes only W0938 in src/lib.agni, leaving W0939 and tests untouched.
        r_code = run_agni(agni, ["fix", "--code", "W0938"], cwd=pkg)
        assert r_code.returncode == 0, f"fix --code W0938 failed:\n{r_code.stdout}\n{r_code.stderr}"
        lib_after = (pkg / "src" / "lib.agni").read_text(encoding="utf-8")
        assert "discard 42;" not in lib_after, lib_after
        assert "return move b;" in lib_after, "W0939 should remain untouched"
        assert "discard fix_pkg::helper();" in (pkg / "tests" / "integ.agni").read_text(encoding="utf-8")
        assert "return move b;" in (pkg / "tests" / "integ.agni").read_text(encoding="utf-8")

        # 2c. --test --dry-run reports fixes without mutating files.
        lib_snap = (pkg / "src" / "lib.agni").read_text(encoding="utf-8")
        test_snap = (pkg / "tests" / "integ.agni").read_text(encoding="utf-8")
        r_dry = run_agni(agni, ["fix", "--test", "--dry-run", "--code", "W0938", "--code", "W0939"], cwd=pkg)
        assert r_dry.returncode == 0, f"fix --test --dry-run failed:\n{r_dry.stdout}\n{r_dry.stderr}"
        assert (pkg / "src" / "lib.agni").read_text(encoding="utf-8") == lib_snap
        assert (pkg / "tests" / "integ.agni").read_text(encoding="utf-8") == test_snap

        # 2d. --test --code W0938,W0939 fixes unit test in src/ and standalone tests/integ.agni.
        r_test = run_agni(agni, ["fix", "--test", "--code", "W0938,W0939"], cwd=pkg)
        assert r_test.returncode == 0, f"fix --test failed:\n{r_test.stdout}\n{r_test.stderr}"
        lib_final = (pkg / "src" / "lib.agni").read_text(encoding="utf-8")
        test_final = (pkg / "tests" / "integ.agni").read_text(encoding="utf-8")
        assert "return move b;" not in lib_final, lib_final
        assert "discard helper();" not in lib_final, lib_final
        assert "return move b;" not in test_final, test_final
        assert "discard fix_pkg::helper();" not in test_final, test_final

        # 2e. Nested dependency under deps/subpkg/ MUST remain completely untouched.
        assert (dep / "src" / "lib.agni").read_text(encoding="utf-8") == dep_orig, (
            "nested dependency was modified by root `agni fix`"
        )

        # 2f. Idempotent second run makes 0 edits and passes `agni check --lint --test --deny-warnings`.
        r_idem = run_agni(agni, ["fix", "--test", "--code", "W0938,W0939"], cwd=pkg)
        assert r_idem.returncode == 0, f"second fix --test failed:\n{r_idem.stdout}\n{r_idem.stderr}"
        assert "No fixable issues found" in r_idem.stderr, r_idem.stderr
        r_chk = run_agni(agni, ["check", "--lint", "--test", "--deny-warnings"], cwd=pkg)
        assert r_chk.returncode == 0, f"final check --lint --test failed:\n{r_chk.stdout}\n{r_chk.stderr}"

        # 2g. Conflicting edits and stale file checks via --migrate --diagnostics-json -> PKG0011.
        target_file = pkg / "src" / "lib.agni"
        target_bytes = target_file.read_bytes()
        import hashlib
        good_sha = hashlib.sha256(target_bytes).hexdigest()
        diag_stale = work / "stale.json"
        diag_stale.write_text(
            json.dumps({
                "schema_version": "1.2",
                "diagnostics": [{
                    "code": "W0938",
                    "severity": "warning",
                    "rule": "discard.needless",
                    "migration_id": "L7.12",
                    "message": "needless discard",
                    "primary_span": {"file": str(target_file), "start_byte": 0, "end_byte": 1, "start_line": 1, "start_column": 1, "end_line": 1, "end_column": 2},
                    "fixes": [{
                        "title": "stale edit",
                        "applicability": "machine_applicable",
                        "edits": [{"file": str(target_file), "original_sha256": "0" * 64, "start_byte": 0, "end_byte": 0, "replacement": "// "}],
                    }],
                }],
            }),
            encoding="utf-8",
        )
        r_stale = run_agni(agni, ["fix", "--migrate", "L7.12", "--apply", "--diagnostics-json", str(diag_stale)], cwd=pkg)
        assert r_stale.returncode != 0 and "PKG0011" in (r_stale.stdout + r_stale.stderr), (r_stale.stdout, r_stale.stderr)
        assert target_file.read_bytes() == target_bytes

        diag_conflict = work / "conflict.json"
        diag_conflict.write_text(
            json.dumps({
                "schema_version": "1.2",
                "diagnostics": [
                    {
                        "code": "W0938",
                        "severity": "warning",
                        "rule": "discard.needless",
                        "migration_id": "L7.12",
                        "message": "insert a",
                        "primary_span": {"file": str(target_file), "start_byte": 0, "end_byte": 1, "start_line": 1, "start_column": 1, "end_line": 1, "end_column": 2},
                        "fixes": [{
                            "title": "edit a",
                            "applicability": "machine_applicable",
                            "edits": [{"file": str(target_file), "original_sha256": good_sha, "start_byte": 0, "end_byte": 0, "replacement": "// a\n"}],
                        }],
                    },
                    {
                        "code": "W0938",
                        "severity": "warning",
                        "rule": "discard.needless",
                        "migration_id": "L7.12",
                        "message": "insert b",
                        "primary_span": {"file": str(target_file), "start_byte": 0, "end_byte": 1, "start_line": 1, "start_column": 1, "end_line": 1, "end_column": 2},
                        "fixes": [{
                            "title": "edit b",
                            "applicability": "machine_applicable",
                            "edits": [{"file": str(target_file), "original_sha256": good_sha, "start_byte": 0, "end_byte": 0, "replacement": "// b\n"}],
                        }],
                    },
                ],
            }),
            encoding="utf-8",
        )
        r_conflict = run_agni(agni, ["fix", "--migrate", "L7.12", "--apply", "--diagnostics-json", str(diag_conflict)], cwd=pkg)
        assert r_conflict.returncode != 0 and "PKG0011" in (r_conflict.stdout + r_conflict.stderr), (r_conflict.stdout, r_conflict.stderr)
        assert target_file.read_bytes() == target_bytes
        print("ok   2. agni fix --code (repeatable/comma/unknown) and --test (dry-run, nested-dep isolation, stale/conflict, idempotent)")


    def main(argv=None):
        argv = sys.argv[1:] if argv is None else argv
        agni = find_bin("agni", argv[0] if len(argv) >= 1 else None)
        work = Path(argv[1]).resolve() if len(argv) >= 2 else (REPO / "build-release" / "test-as04-work")
        shutil.rmtree(work, ignore_errors=True)
        work.mkdir(parents=True, exist_ok=True)
        try:
            test_w0939_redundant_return_move(agni, work)
            test_agni_fix_code_and_test(agni, work)
        finally:
            shutil.rmtree(work, ignore_errors=True)

    class _WrappedScriptTests(unittest.TestCase):
        def test_lint_and_fix(self) -> None:
            rc = main([str(get_compiler()), str(get_work_dir() / 'lint_and_fix')])
            if isinstance(rc, int):
                self.assertEqual(rc, 0)

    return [("LintAndFixTests", _WrappedScriptTests)]


def _section_discard_lint() -> list[tuple[str, type[unittest.TestCase]]]:
    """L8.2 tests: needless `discard` lint (W0938, transitional W0928 allow), required Result discards, `_` silencing, and E0301 preservation.

Usage:
  python -I tests/test_l8_2_discard_lint.py [<agni>] [<work_dir>]
"""
    import json
    import os
    from pathlib import Path
    import shutil
    import subprocess
    import sys

    HERE = _AGNI_TESTS_DIR
    REPO = HERE.parent
    EXE = ".exe" if os.name == "nt" else ""


    def find_agni(explicit=None):
        if explicit:
            return Path(explicit).resolve()
        for cand in (
            REPO / "build-release" / f"agni{EXE}",
            REPO / "build" / f"agni{EXE}",
            REPO / "build" / "Release" / f"agni{EXE}",
        ):
            if cand.is_file():
                return cand
        raise RuntimeError("agni binary not found")


    def run_check(agni, source_path, extra_args=()):
        env = os.environ.copy()
        env.setdefault("AGNI_STD_CACHE", "off")
        cmd = [str(agni), "check", str(source_path), "--format", "json", *extra_args]
        return subprocess.run(cmd, env=env, capture_output=True, text=True, encoding="utf-8", errors="replace")


    def parse_diagnostics(proc):
        return json.loads(proc.stdout)


    def apply_byte_fixes(raw_bytes, diagnostics):
        edits = []
        for d in diagnostics:
            for fx in d.get("fixes", []):
                for ed in fx.get("edits", []):
                    edits.append((ed["start_byte"], ed["end_byte"], ed["replacement"]))
        for start, end, repl in sorted(edits, reverse=True):
            raw_bytes = raw_bytes[:start] + repl.encode("utf-8") + raw_bytes[end:]
        return raw_bytes


    def main(argv=None):
        argv = sys.argv[1:] if argv is None else argv
        agni = find_agni(argv[0] if len(argv) >= 1 else None)
        work = Path(argv[1]).resolve() if len(argv) >= 2 else (REPO / "build-release" / "test-l8-2-work")
        shutil.rmtree(work, ignore_errors=True)
        work.mkdir(parents=True, exist_ok=True)

        try:
            # 1. Needless discards flagged (i32, void, Option, try-unwrapped, literal) while required discards
            #    (`fails` Result, composite Result holder, `discard move` early drop, borrow release) & `_` stay clean.
            lint_src = work / "lint_cases.agni"
            lint_src.write_text(
                "module main;\n"
                "\n"
                "struct DropBox { tag: i32; }\n"
                "drop fn DropBox(self: &mut DropBox) {}\n"
                "\n"
                "struct WrappedRes { res: Result<i32, i32>; }\n"
                "\n"
                "fn plain_i32(): i32 { return 7; }\n"
                "fn side_effect() {}\n"
                "fn opt_val(): i32? { return 3; }\n"
                "fn fallible(flag: bool): i32 fails i32 {\n"
                "    if (!flag) { return err(1); }\n"
                "    return ok(9);\n"
                "}\n"
                "fn make_wrapped(): WrappedRes { return WrappedRes { res: ok(1) }; }\n"
                "fn cb(_silenced_param: i32): i32 { return 0; }\n"
                "\n"
                "fn main(): i32 fails i32 {\n"
                "    // Flagged cases (5 W0928 hits):\n"
                "    discard plain_i32();\n"
                "    discard side_effect();\n"
                "    discard opt_val();\n"
                "    discard try fallible(true);\n"
                "    discard 42;\n"
                "\n"
                "    // Required discards (must emit 0 W0928 hits):\n"
                "    discard fallible(false);\n"
                "    discard make_wrapped();\n"
                "    let early = DropBox { tag: 1 };\n"
                "    discard move early;\n"
                "    var cell: i32 = 1;\n"
                "    let borrow = &cell;\n"
                "    discard borrow;\n"
                "    cell = 2;\n"
                "\n"
                "    // `_`-silenced non-result bindings (must emit 0 warnings):\n"
                "    let _unused_i32 = plain_i32();\n"
                "    let _unused_opt = opt_val();\n"
                "\n"
                "    // Comment-suppressed needless discards (must emit 0 W0938 hits; both W0938 and transitional W0928 accepted):\n"
                "    // allow(w0938)\n"
                "    discard plain_i32();\n"
                "    // allow(w0928)\n"
                "    discard plain_i32();\n"
                "    // allow(needless_discard)\n"
                "    discard side_effect();\n"
                "    discard opt_val(); // intentional: keep discard marker\n"
                "\n"
                "    // Statement-form expression-if requires `discard` syntactically (no broken autofix):\n"
                "    discard if (cell == 2) { plain_i32() } else { 0 };\n"
                "\n"
                "    return ok(cb(cell));\n"
                "}\n",
                encoding="utf-8",
            )

            # Plain check without --lint reports 0 diagnostics.
            plain_res = run_check(agni, lint_src)
            assert plain_res.returncode == 0, f"plain check failed: {plain_res.stdout}\n{plain_res.stderr}"
            plain_data = parse_diagnostics(plain_res)
            assert plain_data["diagnostics"] == [], f"expected no plain diagnostics: {plain_data}"

            # With --lint: exactly the 5 needless discards are flagged with W0938 and mechanical fixes.
            lint_res = run_check(agni, lint_src, ("--lint",))
            assert lint_res.returncode == 0, f"lint check failed: {lint_res.stdout}\n{lint_res.stderr}"
            lint_data = parse_diagnostics(lint_res)
            text = lint_src.read_text(encoding="utf-8")
            lines = text.splitlines()
            w938 = [d for d in lint_data["diagnostics"] if d["code"] == "W0938"]
            w928 = [d for d in lint_data["diagnostics"] if d["code"] == "W0928"]
            assert w928 == [], f"expected 0 W0928 diagnostics on needless discards, got {w928}"
            assert len(w938) == 5, f"expected 5 W0938 diagnostics, got {len(w938)}: {lint_data}"
            flagged_lines = [lines[d["primary_span"]["start_line"] - 1].strip() for d in w938]
            assert flagged_lines == [
                "discard plain_i32();",
                "discard side_effect();",
                "discard opt_val();",
                "discard try fallible(true);",
                "discard 42;",
            ], flagged_lines
            for d in w938:
                assert d.get("fixes"), f"expected mechanical fix on {d}"
                assert "needless `discard`" in d["message"], d

            # --deny-warnings fails when needless discards exist.
            deny_res = run_check(agni, lint_src, ("--lint", "--deny-warnings"))
            assert deny_res.returncode != 0, "expected --lint --deny-warnings to reject W0938"

            # Applying fixes yields clean `--lint --deny-warnings`.
            fixed_src = work / "lint_fixed.agni"
            fixed_src.write_bytes(apply_byte_fixes(lint_src.read_bytes(), w938))
            fixed_res = run_check(agni, fixed_src, ("--lint", "--deny-warnings"))
            assert fixed_res.returncode == 0, f"fixed check failed: {fixed_res.stdout}\n{fixed_res.stderr}"
            fixed_data = parse_diagnostics(fixed_res)
            assert fixed_data["diagnostics"] == [], f"expected clean fixed output: {fixed_data}"
            print("ok   1. needless discard flagged & fixed; required/move/borrow/_/suppressed discards allowed")

            # 2. E0301 preserved strictly on unhandled results (both statement expression and `_`-prefixed binding).
            unhandled_stmt = work / "unhandled_stmt.agni"
            unhandled_stmt.write_text(
                "module main;\n"
                "fn fallible(): i32 fails i32 { return err(1); }\n"
                "fn main(): i32 { fallible(); return 0; }\n",
                encoding="utf-8",
            )
            r_stmt = run_check(agni, unhandled_stmt, ("--lint",))
            assert r_stmt.returncode != 0, "unhandled Result call must fail"
            d_stmt = parse_diagnostics(r_stmt)
            assert any(d["code"] == "E0301" for d in d_stmt["diagnostics"]), d_stmt

            unhandled_wild = work / "unhandled_wild.agni"
            unhandled_wild.write_text(
                "module main;\n"
                "fn fallible(): i32 fails i32 { return err(1); }\n"
                "fn main(): i32 { let _res = fallible(); return 0; }\n",
                encoding="utf-8",
            )
            r_wild = run_check(agni, unhandled_wild, ("--lint",))
            assert r_wild.returncode != 0, "`let _res = fallible()` must fail with E0301"
            d_wild = parse_diagnostics(r_wild)
            assert any(d["code"] == "E0301" for d in d_wild["diagnostics"]), d_wild
            print("ok   2. E0301 preserved on unhandled Result statement and `let _res = fallible()`")

            # 3. The type parameter (including a projection) may carry a Result at a
            # caller. A phantom argument and a callback signature do not store it.
            generic = work / "generic.agni"
            source = """module main;
interface Read { type Output; fn get(): Self::Output; }
struct Reader: Read {}
type Reader::Output = Result<i32, i32>;
fn Reader.get(): Result<i32, i32> { return ok(1); }
struct Slot<T> { value: T; }
struct Phantom<T> { tag: i32; }
struct Callback<T> { invoke: fn(): T; }
fn read(): Result<i32, i32> { return ok(1); }
fn project<O: Read>(x: &O) { discard x.get(); }
fn apply_cases<T>(f: fn(): T) {
    discard f();
    discard Slot<T>{value: f()};
    discard Phantom<T>{tag: 1};
    discard Callback<T>{invoke: f};
    discard Slot<i32>{value: 1};
}
fn main() {
    let x = Reader {};
    project(&x);
    apply_cases(read);
}
"""
            generic.write_bytes(source.encode())
            result = run_check(agni, generic, ("--lint",))
            assert result.returncode == 0, result.stdout
            warnings = [d for d in parse_diagnostics(result)["diagnostics"] if d["code"] == "W0938"]
            assert len(warnings) == 3, warnings
            fixed = apply_byte_fixes(generic.read_bytes(), warnings)
            expected = source
            for name in ("Phantom<T>", "Callback<T>", "Slot<i32>"):
                expected = expected.replace(f"discard {name}", name)
            assert fixed == expected.encode(), fixed
            generic.write_bytes(fixed)
            checked = run_check(agni, generic, ("--lint",))
            assert checked.returncode == 0, checked.stdout
            assert not any(d["code"] == "W0938" for d in parse_diagnostics(checked)["diagnostics"])
            for expr in ("x.get()", "f()", "Slot<T>"):
                generic.write_bytes(expected.replace(f"discard {expr}", expr).encode())
                bad = run_check(agni, generic, ("--lint",))
                assert bad.returncode != 0, expr
                assert any(d["code"] == "E0301" for d in parse_diagnostics(bad)["diagnostics"]), bad.stdout
            print("ok   3. generic and projected Result duties survive W0938 fixes")

            print("test_l8_2_discard_lint: ok")
            return 0
        finally:
            shutil.rmtree(work, ignore_errors=True)

    class _WrappedScriptTests(unittest.TestCase):
        def test_discard_lint(self) -> None:
            rc = main([str(get_compiler()), str(get_work_dir() / 'discard_lint')])
            if isinstance(rc, int):
                self.assertEqual(rc, 0)

    return [("DiscardLintTests", _WrappedScriptTests)]


def _section_from_lint() -> list[tuple[str, type[unittest.TestCase]]]:
    """Tests for L-OWN.7 Part 1: redundant `from` lint (W0933), fix-its, and ch6 manual examples."""

    import json
    import os
    from pathlib import Path
    import shutil
    import subprocess
    import sys
    import tempfile
    import unittest

    TESTS = _AGNI_TESTS_DIR
    ROOT = TESTS.parent
    sys.path.insert(0, str(TESTS))  # CTest runs with isolated Python (-I).
    from schema_check import validate

    SCHEMA_1_2 = json.loads((ROOT / "docs/diagnostics-1.2.schema.json").read_text(encoding="utf-8"))
    EXE = ".exe" if os.name == "nt" else ""


    def find_bin(name: str, explicit: str | None = None, env_var: str | None = None) -> Path:
        if explicit:
            return Path(explicit).resolve()
        if env_var and os.environ.get(env_var):
            return Path(os.environ[env_var]).resolve()
        for cand in (
            ROOT / "build-release" / f"{name}{EXE}",
            ROOT / "build" / f"{name}{EXE}",
            ROOT / "build" / "Release" / f"{name}{EXE}",
        ):
            if cand.is_file():
                return cand.resolve()
        raise RuntimeError(f"{name} binary not found")


    AGNI_EXE = get_compiler()
    WORK_ROOT = get_work_dir()


    def run_cmd(exe: Path, *args, cwd=None, env=None, expected=0, timeout=180):
        merged = dict(os.environ)
        merged["AGNI_DAEMON"] = "off"
        merged["AGNI_COLOR"] = "never"
        merged.setdefault("AGNI_STD_CACHE", str((cwd or ROOT) / ".std-cache"))
        if env:
            merged.update(env)
        proc = subprocess.run(
            [str(exe), *(str(a) for a in args)],
            cwd=str(cwd) if cwd else None,
            env=merged,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=timeout,
        )
        if expected is not None and proc.returncode != expected:
            raise AssertionError(
                f"{exe.name} {' '.join(str(a) for a in args)} exited {proc.returncode} (expected {expected})\n"
                f"STDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}"
            )
        return proc


    class LOwn7FromLintTests(unittest.TestCase):
        def setUp(self):
            if WORK_ROOT is not None:
                WORK_ROOT.mkdir(parents=True, exist_ok=True)
            self._tmp = tempfile.TemporaryDirectory(
                prefix="l-own-7-", dir=str(WORK_ROOT) if WORK_ROOT else None
            )
            self.addCleanup(self._tmp.cleanup)
            self.tmp = Path(self._tmp.name)

        def test_redundant_from_diagnostics_and_preserves_narrow_origins(self):
            src_path = self.tmp / "redundant_from.agni"
            src_path.write_text(
                "module main;\n"
                "enum MyErr { Fail }\n"
                "struct Holder { value: i32; }\n"
                "ref struct RefField { inner: &i32; }\n"
                "interface Viewable {\n"
                "    fn view(): &i32 from self;\n"
                "}\n"
                "struct Pair<T> { first: T; }\n"
                "fn Holder.get(): &i32 from self {\n"
                "    return &self.value;\n"
                "}\n"
                "fn Holder.pick_self(other: &i32): &i32 from self {\n"
                "    return &self.value;\n"
                "}\n"
                "fn Holder.pick_other(other: &i32): &i32 from other {\n"
                "    return other;\n"
                "}\n"
                "fn RefField.field_ref(): &i32 from self.inner {\n"
                "    return self.inner;\n"
                "}\n"
                "fn single_id(p: &i32): &i32 from p {\n"
                "    return p;\n"
                "}\n"
                "fn mixed_single(n: i32, p: &i32): &i32 from p {\n"
                "    discard n;\n"
                "    return p;\n"
                "}\n"
                "fn gid<T>(p: &T): &T from p {\n"
                "    return p;\n"
                "}\n"
                "fn pick_second(a: &i32, b: &i32): &i32 from b {\n"
                "    return b;\n"
                "}\n"
                "fn pick_union(a: &i32, b: &i32): &i32 from a, b {\n"
                "    if (*a > *b) { return a; }\n"
                "    return b;\n"
                "}\n"
                "fn pick_subset(a: &i32, b: &i32, c: &i32): &i32 from a, b {\n"
                "    discard c;\n"
                "    if (*a > *b) { return a; }\n"
                "    return b;\n"
                "}\n"
                "fn main(): i32 {\n"
                "    let h = Holder { value: 7 };\n"
                "    let x = 1;\n"
                "    let y = 2;\n"
                "    let z = 3;\n"
                "    let rf = RefField { inner: &x };\n"
                "    return *h.get() + *h.pick_self(&x) + *h.pick_other(&y) + *rf.field_ref()\n"
                "        + *single_id(&x) + *mixed_single(1, &x) + *gid<i32>(&x) + *gid<i32>(&y)\n"
                "        + *pick_second(&x, &y) + *pick_union(&x, &y) + *pick_subset(&x, &y, &z);\n"
                "}\n",
                encoding="utf-8",
            )
            res = run_cmd(
                AGNI_EXE,
                "check",
                src_path,
                "--lint",
                "--format",
                "json",
                "--diagnostics-version",
                "1.2",
                cwd=self.tmp,
            )
            report = json.loads(res.stdout)
            validate(report, SCHEMA_1_2)
            diags = [d for d in report["diagnostics"] if d["code"] == "W0933"]
            # Expect exactly 7 redundant `from` clauses (including union-default `from a, b`,
            # while preserving narrower subset `from a, b` on 3-arg `pick_subset`):
            # 1. Viewable.view (`from self`)
            # 2. Holder.get (`from self`)
            # 3. Holder.pick_self (`from self`)
            # 4. single_id (`from p`)
            # 5. mixed_single (`from p`)
            # 6. gid (`from p`) - emitted once on template, never duplicated per instance.
            # 7. pick_union (`from a, b`) - equals L-OWN.7 default union of all borrowed inputs.
            self.assertEqual(len(diags), 7, msg=json.dumps(diags, indent=2))
            lines = sorted(d["primary_span"]["start_line"] for d in diags)
            self.assertEqual(lines, [6, 9, 12, 21, 24, 28, 34])
            for d in diags:
                self.assertEqual(d["severity"], "warning")
                self.assertEqual(d["kind"], "proven")
                self.assertEqual(d["rule"], "borrow.redundant-from")
                self.assertEqual(d["migration_id"], "L-OWN.7")
                self.assertEqual(len(d["fixes"]), 1)
                fix = d["fixes"][0]
                self.assertEqual(fix["applicability"], "machine_applicable")
                self.assertEqual(len(fix["edits"]), 1)
                self.assertEqual(fix["edits"][0]["replacement"], "")

        def test_agni_fix_removes_only_redundant_clauses(self):
            app = self.tmp / "from_fix_app"
            run_cmd(AGNI_EXE, "new", app, "--offline", cwd=self.tmp)
            manifest = app / "agni.toml"
            main_cx = app / "src" / "main.agni"
            initial = (
                "module main;\n"
                "struct Holder: Viewable {\n"
                "    value: i32;\n"
                "}\n"
                "ref struct RefField { inner: &i32; }\n"
                "interface Viewable {\n"
                "    fn view(): &i32 from self;\n"
                "}\n"
                "fn Holder.view(): &i32 from self {\n"
                "    return &self.value;\n"
                "}\n"
                "fn Holder.get(): &i32 from self {\n"
                "    return &self.value;\n"
                "}\n"
                "fn Holder.pick_other(other: &i32): &i32 from other {\n"
                "    if (self.value < 0) { return other; }\n"
                "    return other;\n"
                "}\n"
                "fn RefField.field_ref(): &i32 from self.inner {\n"
                "    return self.inner;\n"
                "}\n"
                "fn single_id(p: &i32): &i32 from p {\n"
                "    return p;\n"
                "}\n"
                "fn pick_second(a: &i32, b: &i32): &i32 from b {\n"
                "    if (*a > *b) { return b; }\n"
                "    return b;\n"
                "}\n"
                "fn pick_union(a: &i32, b: &i32): &i32 from a, b {\n"
                "    if (*a > *b) { return a; }\n"
                "    return b;\n"
                "}\n"
                "fn pick_subset(a: &i32, b: &i32, c: &i32): &i32 from a, b {\n"
                "    discard c;\n"
                "    if (*a > *b) { return a; }\n"
                "    return b;\n"
                "}\n"
                "fn main(): i32 {\n"
                "    let h = Holder { value: 7 };\n"
                "    let x = 1;\n"
                "    let y = 2;\n"
                "    let z = 3;\n"
                "    let rf = RefField { inner: &x };\n"
                "    return *h.view() + *h.get() + *h.pick_other(&y) + *rf.field_ref()\n"
                "        + *single_id(&x) + *pick_second(&x, &y) + *pick_union(&x, &y) + *pick_subset(&x, &y, &z);\n"
                "}\n"
            )
            main_cx.write_text(initial, encoding="utf-8")

            preview = json.loads(
                run_cmd(
                    AGNI_EXE,
                    "fix",
                    "--migrate",
                    "all",
                    "--manifest-path",
                    manifest,
                    "--offline",
                    "--format",
                    "json",
                    cwd=self.tmp,
                ).stdout
            )
            self.assertTrue(preview["dry_run"])
            self.assertEqual(preview["applied_fixes"], 5, msg=preview.get("diff", ""))
            self.assertEqual(main_cx.read_text(encoding="utf-8"), initial)

            applied = json.loads(
                run_cmd(
                    AGNI_EXE,
                    "fix",
                    "--migrate",
                    "all",
                    "--apply",
                    "--manifest-path",
                    manifest,
                    "--offline",
                    "--format",
                    "json",
                    cwd=self.tmp,
                ).stdout
            )
            self.assertFalse(applied["dry_run"])
            self.assertTrue(applied["verified_empty_second_diff"])
            self.assertEqual(applied["applied_fixes"], 5)

            expected_after = (
                "module main;\n"
                "struct Holder: Viewable {\n"
                "    value: i32;\n"
                "}\n"
                "ref struct RefField { inner: &i32; }\n"
                "interface Viewable {\n"
                "    fn view(): &i32;\n"
                "}\n"
                "fn Holder.view(): &i32 {\n"
                "    return &self.value;\n"
                "}\n"
                "fn Holder.get(): &i32 {\n"
                "    return &self.value;\n"
                "}\n"
                "fn Holder.pick_other(other: &i32): &i32 from other {\n"
                "    if (self.value < 0) { return other; }\n"
                "    return other;\n"
                "}\n"
                "fn RefField.field_ref(): &i32 from self.inner {\n"
                "    return self.inner;\n"
                "}\n"
                "fn single_id(p: &i32): &i32 {\n"
                "    return p;\n"
                "}\n"
                "fn pick_second(a: &i32, b: &i32): &i32 from b {\n"
                "    if (*a > *b) { return b; }\n"
                "    return b;\n"
                "}\n"
                "fn pick_union(a: &i32, b: &i32): &i32 {\n"
                "    if (*a > *b) { return a; }\n"
                "    return b;\n"
                "}\n"
                "fn pick_subset(a: &i32, b: &i32, c: &i32): &i32 from a, b {\n"
                "    discard c;\n"
                "    if (*a > *b) { return a; }\n"
                "    return b;\n"
                "}\n"
                "fn main(): i32 {\n"
                "    let h = Holder { value: 7 };\n"
                "    let x = 1;\n"
                "    let y = 2;\n"
                "    let z = 3;\n"
                "    let rf = RefField { inner: &x };\n"
                "    return *h.view() + *h.get() + *h.pick_other(&y) + *rf.field_ref()\n"
                "        + *single_id(&x) + *pick_second(&x, &y) + *pick_union(&x, &y) + *pick_subset(&x, &y, &z);\n"
                "}\n"
            )
            self.assertEqual(main_cx.read_text(encoding="utf-8"), expected_after)

            recheck = json.loads(
                run_cmd(
                    AGNI_EXE,
                    "check",
                    main_cx,
                    "--lint",
                    "--deny-warnings",
                    "--format",
                    "json",
                    "--diagnostics-version",
                    "1.2",
                    cwd=self.tmp,
                ).stdout
            )
            self.assertEqual(recheck["diagnostics"], [])

        def test_manual_chapter_6_doctests_pass(self):
            docs_copy = self.tmp / "manual_ch6"
            docs_copy.mkdir(parents=True, exist_ok=True)
            shutil.copy2(ROOT / "docs/manual/06-borrowing.md", docs_copy / "06-borrowing.md")
            work_dir = self.tmp / "manual_work"
            run_cmd(
                Path(sys.executable),
                "-I",
                TESTS / "test_manual.py",
                AGNI_EXE,
                work_dir,
                "--docs",
                docs_copy,
                cwd=self.tmp,
            )

    return [("FromLintTests", LOwn7FromLintTests)]


def _section_lint_idioms() -> list[tuple[str, type[unittest.TestCase]]]:
    """Typed idiom diagnostics. Every replacement is compiled as ordinary user code."""
    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest

    TOOL = get_compiler()
    # Code, rule, positive, near miss, preferred form, machine applicability.
    A = [
        ("W0943", "len_zero",
         "import std::slice;\npub fn empty(xs: Slice<u8>): bool { return xs.is_empty(); }\npub fn f(xs: Slice<u8>): bool { return xs.len() == 0; }",
         "import std::slice;\npub fn empty(xs: Slice<u8>): bool { return xs.is_empty(); }\npub fn f(xs: Slice<u8>): bool { return xs.len() == 1; }",
         "import std::slice;\npub fn empty(xs: Slice<u8>): bool { return xs.is_empty(); }\npub fn f(xs: Slice<u8>): bool { return xs.is_empty(); }", True),
        ("W0944", "manual_null_default",
         "pub fn f(x: bool?): bool { if let b = x { return b; } return true; }",
         "pub fn f(x: bool?): bool { if let b = x { return !b; } return true; }",
         "pub fn f(x: bool?): bool { return x ?? true; }", False),
        ("W0945", "collapsible_if",
         "pub fn f(a: bool, b: bool): i32 { if (a) { if (b) { return 1; } } return 2; }",
         "pub fn f(a: bool, b: bool): i32 { if (a) { if (b) { return 1; } else { return 3; } } return 2; }",
         "pub fn f(a: bool, b: bool): i32 { if (a && b) { return 1; } return 2; }", False),
        ("W0946", "needless_bool_return",
         "pub fn f(a: bool): bool { if (a) { return true; } return false; }",
         "pub fn f(a: bool): bool { if (a) { return true; } return a; }",
         "pub fn f(a: bool): bool { return a; }", True),
        ("W0947", "duplicate_guard_body",
         "pub fn f(a: bool, b: bool): i32 { if (a) { return 1; } if (b) { return 1; } return 2; }",
         "pub fn f(a: bool, b: bool): i32 { if (a) { return 1; } if (b) { return 3; } return 2; }",
         "pub fn f(a: bool, b: bool): i32 { if (a || b) { return 1; } return 2; }", False),
        ("W0948", "branch_assignment",
         "pub fn f(a: bool): i32 { var n: i32 = 0; if (a) { n = 1; } else { n = 2; } return n; }",
         "pub fn f(a: bool): i32 { var n: i32 = 0; if (a) { n = 1; } return n; }",
         "pub fn f(a: bool): i32 { var n: i32 = 0; n = if (a) { 1 } else { 2 }; return n; }", False),
        ("W0949", "else_after_exit",
         "pub fn f(a: bool): i32 { if (a) { return 1; } else { return 2; } }",
         "pub fn f(a: bool): i32 { var n: i32 = 0; if (a) { n = 1; } else { return 2; } return n; }",
         "pub fn f(a: bool): i32 { if (a) { return 1; } return 2; }", False),
    ]

    READ = "enum Err { bad, other }\nfn read(x: i32): i32 fails Err { if (x < 0) { return err(.bad); } return ok(x); }\n"
    F = READ + "pub fn f(x: i32): i32 fails Err { "
    OPT = "import std::option;\nenum Err { bad, other }\npub fn required(x: i32?): i32 fails Err { return x.ok_or(Err::bad); }\npub fn f(x: i32?): i32 fails Err { "
    NEST = "enum Inner { a, b }\nenum Outer { some { item: Inner }, none }\npub fn f(x: Outer): i32 { "
    B = [
        ("W0950", "manual_try",
         F + "let n = match read(x) { ok(v) => v, err(e) => { return err(e); }, }; return ok(n+1); }",
         F + "let n = match read(x) { ok(v) => v, err(_) => { return err(.other); }, }; return ok(n+1); }",
         F + "let n = try read(x); return ok(n+1); }", False),
        ("W0951", "redundant_result_rewrap",
         F + "return ok(try read(x)); }",
         F + "return ok((try read(x)) + 1); }",
         F + "return read(x); }", False),
        ("W0952", "manual_ok_or",
         OPT + "if let v = x { return ok(v); } return err(Err::bad); }",
         OPT + "if let v = x { return ok(v+1); } return err(Err::bad); }",
         OPT + "return x.ok_or(Err::bad); }", False),
        ("W0953", "nested_success_path",
         F + "match read(x) { ok(v) => { let y = v + 1; return ok(y); }, err(_) => { return err(.other); }, } }",
         F + "match read(x) { ok(v) => { return ok(v); }, err(_) => { return err(.other); }, } }",
         F + "let v = match read(x) { ok(n) => n, err(_) => { return err(.other); }, }; let y = v + 1; return ok(y); }", False),
        ("W0954", "collapsible_match",
         NEST + "return match x { .some { item } => match item { .a => 1, .b => 2, }, .none => 3, }; }",
         NEST + "return match x { .some { item } => match item { .a => 1, _ => 2, }, .none => 3, }; }",
         NEST + "return match x { .some { item: .a } => 1, .some { item: .b } => 2, .none => 3, }; }", False),
    ]

    INDEX = "pub fn f(xs: Slice<i32>): i32 { var sum = 0; "
    COUNT = "pub fn f(n: usize): usize { var sum: usize = 0; "
    ITER = "import std::iter;\npub fn f(n: usize): usize { var it = iter::range(0,n); var sum: usize = 0; "
    LIST = "import std::collection::ArrayList;\npub fn f(n: usize): usize { "
    C = [
        ("W0955","manual_index_loop",
         INDEX+"for (i in 0..xs.len()) { sum += xs[i]; } return sum; }",
         INDEX+"for (i in 1..xs.len()) { sum += xs[i-1]; } return sum; }",
         INDEX+"for (x in xs) { sum += *x; } return sum; }",False),
        ("W0956","manual_while_range",
         COUNT+"var i: usize = 0; while (i < n) { sum += i; i += 1; } return sum; }",
         COUNT+"var i: usize = 0; while (i < n) { sum += i; i += 1; } return sum+i; }",
         COUNT+"for (i in 0..n) { sum += i; } return sum; }",False),
        ("W0957","manual_iterator_loop",
         ITER+"while (true) { let step = it.next(); if (step == null) { break; } sum += step ?? 0; } return sum; }",
         ITER+"while (true) { let step = it.next(); if (step == null) { break; } sum += (step ?? 0) + (step ?? 0); } return sum; }",
         ITER+"while let value = it.next() { sum += value; } return sum; }",False),
        ("W0958","reserve_after_new",
         LIST+"var xs = ArrayList<u8>::new(); xs.reserve(n); return xs.len(); }",
         LIST+"var xs = ArrayList<u8>::new(); xs.push(1); xs.reserve(n); return xs.len(); }",
         LIST+"var xs = ArrayList<u8>::with_capacity(n); return xs.len(); }",False),
    ]
    FLAGS = "fn record(has_parse_or_missing: bool, has_validation: bool): bool { return has_parse_or_missing || has_validation; }\n"
    D = [
        ("W0959", "adjacent_boolean_arguments",
         FLAGS+"pub fn f(): bool { return record(true, false); }",
         FLAGS+"pub fn f(x: bool): bool { return record(true, x); }",
         FLAGS+"pub fn f(): bool { let missing = true; let validation = false; return record(missing, validation); }",False),
    ]
    CASES = A + B + C + D


    EXPECTED_RANGES = {
        "W0943": "xs.len() == 0",
        "W0944": "if let b = x { return b; }",
        "W0945": "if (a) { if (b) { return 1; } }",
        "W0946": "if (a) { return true; } return false;",
        "W0947": "if (a) { return 1; }",
        "W0948": "if (a) { n = 1; } else { n = 2; }",
        "W0949": "{ return 2; }",
        "W0950": "match read(x) { ok(v) => v, err(e) => { return err(e); }, }",
        "W0951": "return ok(try read(x));",
        "W0952": "if let v = x { return ok(v); }",
        "W0953": "ok(v) => { let y = v + 1; return ok(y); },",
        "W0954": "match item { .a => 1, .b => 2, }",
        "W0955": "for (i in 0..xs.len()) { sum += xs[i]; }",
        "W0956": "while (i < n) { sum += i; i += 1; }",
        "W0957": "while (true) { let step = it.next(); if (step == null) { break; } sum += step ?? 0; }",
        "W0958": "ArrayList<u8>::new()",
        "W0959": "true, false"
    }


    class Idioms(unittest.TestCase):
        def setUp(self):
            tmp = tempfile.TemporaryDirectory()
            self.addCleanup(tmp.cleanup)
            self.root = Path(tmp.name)
            self.source = self.root / "main.agni"

        def check(self, body, settings=None, expected=0, extra=()):
            raw = ("module main;\n// Unicode π\n" + body + "\nfn main(): i32 { return 0; }\n").encode()
            self.source.write_bytes(raw)
            config = self.root / "agni-lint.toml"
            if settings is None:
                if config.exists():
                    config.unlink()
            else:
                config.write_text("[rules]\n" + "".join(f'"{n}" = "{s}"\n' for n,s in settings.items()), encoding="utf8")
            result = subprocess.run([TOOL, "check", self.source, "--lint", "--format", "json",
                                     "--diagnostics-version", "1.2", *extra],
                                    capture_output=True, cwd=self.root, timeout=90, env={**os.environ, "AGNI_DAEMON":"off"})
            self.assertEqual(result.returncode, expected, (body, result.stdout[:1400], result.stderr[:300]))
            self.assertEqual(self.source.read_bytes(), raw)
            return json.loads(result.stdout)["diagnostics"]

        def test_forms(self):
            for code, name, positive, negative, preferred, fix in CASES:
                with self.subTest(rule=name):
                    for form in (negative, preferred):
                        self.assertFalse([d for d in self.check(form, {name:"warn"}) if d["code"] == code], form)
                    got = [d for d in self.check(positive, {name:"warn"}) if d["code"] == code]
                    self.assertEqual(len(got), 1, positive)
                    d = got[0]
                    self.assertEqual(d["severity"], "warning")
                    span = d["primary_span"]
                    raw = self.source.read_bytes()
                    expected = EXPECTED_RANGES[code].encode()
                    self.assertEqual(raw[span["start_byte"]:span["end_byte"]], expected)
                    self.assertEqual(span["start_byte"], raw.index(expected))
                    self.assertIn(name, json.dumps(d))
                    self.assertEqual(bool(d["fixes"]), fix)
                    if fix:
                        raw = self.source.read_bytes()
                        for change in reversed(d["fixes"][0]["edits"]):
                            raw = raw[:change["start_byte"]] + change["replacement"].encode() + raw[change["end_byte"]:]
                        self.assertIn(preferred.encode(),raw)

        def test_length_proof_and_precedence(self):
            src = A[0][2]
            for expr in ("0 == xs.len()", "0 != xs.len()", "0 < xs.len()", "xs.len() > 0"):
                rows = self.check(src.replace("xs.len() == 0", expr))
                hits = [d for d in rows if d["code"] == "W0943"]
                self.assertEqual(len(hits), 1, expr)
                self.assertEqual(hits[0]["fixes"][0]["edits"][0]["replacement"],
                                 "xs.is_empty()" if expr.startswith("0 ==") else "!xs.is_empty()")
            no_method = "pub fn f(xs: Slice<u8>): bool { return xs.len() == 0; }"
            fake = ("pub struct Other { n: i32; }\n"
                    "pub fn Other.len(): i32 { return self.n; }\n"
                    "pub fn Other.is_empty(): bool { return self.n < 0; }\n"
                    "pub fn f(x: &Other): bool { return x.len() == 0; }")
            for text in (fake, no_method, src.replace("Slice<u8>): bool { return xs.len", "Slice<Slice<u8>>): bool { return xs.len")):
                self.assertFalse([d for d in self.check(text) if d["code"]=="W0943"])
            comment = src.replace("== 0", "== /* keep */ 0")
            rows = self.check(comment)
            self.assertEqual([d["fixes"] for d in rows if d["code"]=="W0943"], [[]])
            expr = "pub fn f(x: i32): bool { if (x > 2) { return false; } return true; }"
            rows = self.check(expr)
            self.assertEqual(next(d for d in rows if d["code"]=="W0946")["fixes"][0]["edits"][0]["replacement"],
                             "return !(x > 2);")

        def test_review_and_apply(self):
            write = self.source.write_bytes
            (self.root/"agni.toml").write_text('[package]\nname="demo"\nversion="0.1.0"\nentry="main.agni"\n')
            raw = ("module main;\r\n" + A[0][2].replace("\n","\r\n") +
                   "\r\n// π untouched\r\n" + A[3][2].replace("fn f(", "fn g(") +
                   "\r\nfn main(): i32 { return 0; }\r\n").encode()
            write(raw)
            def invoke(*args):
                result = subprocess.run([TOOL,*args],cwd=self.root,capture_output=True,timeout=90)
                self.assertEqual(result.returncode,0,(args,result.stdout[:700],result.stderr[:700]))
                return result
            invoke("fetch","--offline")
            args=("fix","--code","W0943,W0946")
            invoke(*args,"--dry-run")
            self.assertEqual(raw,self.source.read_bytes())
            invoke(*args)
            self.assertEqual(self.source.read_bytes(),raw.replace(b"xs.len() == 0",b"xs.is_empty()")
                             .replace(b"if (a) { return true; } return false;",b"return a;"))
            invoke("check")
            invoke("fmt")
            after=self.source.read_bytes()
            invoke(*args)
            self.assertEqual(self.source.read_bytes(),after)

        def test_result_boundaries(self):
            src = B[0][2]
            def has(body, name="manual_try", code="W0950"):
                return any(d["code"]==code for d in self.check(body, {name:"warn"}))
            wrapper = src.replace("pub fn f(x: i32): i32 fails Err",
                                  "enum Outer { cause wraps Err, other }\npub fn f(x: i32): i32 fails Outer")
            wrapper = wrapper.replace("err(e);", "err(Outer::cause { cause: e });")
            self.assertTrue(has(wrapper))
            self.assertFalse(has(wrapper.replace("cause wraps Err", "cause { cause: Err }")))
            chain = wrapper.replace("enum Outer { cause wraps Err", "enum Mid { cause wraps Err }\nenum Outer { cause wraps Mid")
            self.assertFalse(has(chain.replace("cause: e", "cause: Mid::cause { cause: e }")))
            self.assertFalse(has(src.replace("return err(e);", "let logged = x + 1; return err(e);")))
            self.assertFalse(has(B[1][2].replace("fn f(x: i32): i32 fails","fn f(x: i32): i32? fails"),
                                 "redundant_result_rewrap","W0951"))
            for body in ("let n = try read(x); return ok(n);", "return ok(try read(x));"):
                self.assertTrue(has(F+body+" }","redundant_result_rewrap","W0951"))
            self.assertFalse(has(OPT+"if let v = x { return ok(v); } let e = Err::bad; return err(e); }",
                "manual_ok_or","W0952"))

        def test_traversal_boundaries(self):
            def codes(body, settings=None):
                return [d["code"] for d in self.check(body,settings)]
            counting = INDEX+"for (var i: usize = 0; i < xs.len(); i += 1) { sum += xs[i]; } return sum; }"
            self.assertIn("W0955", codes(counting))
            self.assertNotIn("W0920", codes(counting))
            self.assertIn("W0920", codes(counting, {"manual_index_loop":"off"}))
            self.assertNotIn("W0955",codes(counting.replace("xs[i]", "xs[i+1]")))
            self.assertNotIn("W0956",codes(C[1][2].replace("sum += i;", "if (i == 2) { break; } sum += i;")))
            self.assertNotIn("W0956",codes(C[1][2].replace("i += 1;", "i += 2;")))
            self.assertNotIn("W0958",codes(C[3][2].replace("reserve(n)", "reserve(xs.len())")))
            reserve = C[3][2].replace("n: usize", "values: Slice<u8>").replace("reserve(n)", "reserve(values.len())")
            self.assertIn("W0958",codes(reserve))
            self.assertNotIn("W0958",codes(reserve.replace("new(); xs.reserve(", "with_capacity(")))
            header = ('import std::string;\nimport std::string::StringView;\n'
                      'pub fn f(xs: StringView): bool { var it = xs.split(","); ')
            work = 'let t = tok.trim_ascii(); if (t == "*") { return true; }'
            loop = 'while (true) { let step = it.next(); if (step == null) { break; } if let tok = step { '
            self.assertIn("W0957",codes(header+loop+work+' } } return false; }'))
            self.assertNotIn("W0957",codes(header+loop+'let second = it.next(); '+work+' } } return false; }'))
            self.assertNotIn("W0957",codes(header+'while let tok = it.next() { '+work+' } return false; }'))
            fallible = ("enum E { bad }\nstruct Reader { n: usize; }\n"
                        "mut fn Reader.next(): usize? fails E { return ok(self.n); }\n"
                        "pub fn f(n: usize): usize fails E { var it = Reader { n: n }; var sum: usize = 0; "
                        "while (true) { let step = try it.next(); if (step == null) { break; } sum += step ?? 0; } return ok(sum); }")
            self.assertNotIn("W0957",codes(fallible))

        def test_flag_runs(self):
            def runs(body):
                return [d for d in self.check(body) if d["code"]=="W0959"]
            rows=runs(D[0][2])
            self.assertIn("has_parse_or_missing is true, has_validation is false",rows[0]["message"])
            grouped=("fn flags(a: bool, b: bool, c: bool, n: i32, d: bool, e: bool): bool { return a || b || c || n > 0 || d || e; }\n"
                     "pub fn f(): bool { return flags(true, false, true, 1, false, true); }")
            rows=runs(grouped)
            self.assertEqual(len(rows),2)
            raw=self.source.read_bytes()
            self.assertEqual([raw[s["start_byte"]:s["end_byte"]] for s in (d["primary_span"] for d in rows)],
                             [b"true, false, true", b"false, true"])
            wrapper=("fn flags(n: i32, a: bool, b: bool): bool { return n > 0 || a || b; }\n"
                     "pub fn f(n: i32): bool { return flags(n, true, false); }")
            self.assertFalse(runs(wrapper))
            foreign=("extern C fn flags(a: c_bool, b: c_bool): c_bool;\n"
                     "pub fn f(): bool { unsafe { return flags(true, false); } }")
            self.assertFalse(runs(foreign))

        def test_generic_is_reported_once(self):
            text = ("pub fn select<T>(v: T, a: bool): bool { if (a) { return true; } return false; }\n"
                    "pub fn f(a: bool): bool { return select<i32>(42, a) && select<bool>(true, a); }")
            self.assertEqual([d["code"] for d in self.check(text) if d["code"]=="W0946"], ["W0946"])

        def test_priority_and_warnings(self):
            body = "pub fn f(x: bool): bool { if (x) { return true; } else { return false; } }"
            self.assertEqual([d["code"] for d in self.check(body,extra=("--deny-warnings",))],["W0946"])
            self.assertEqual([d["code"] for d in self.check(body,{"needless_bool_return":"off"})],["W0949"])
            self.assertIn("W0943",[d["code"] for d in self.check(A[0][2],expected=1,extra=("--deny-warnings",))])
            src = A[0][2].splitlines()
            codes=[d["code"] for d in self.check(src[0]+"\n"+src[2])]
            self.assertIn("W0922",codes)
            self.assertNotIn("W0943",codes)
            comment = body.replace("return true;", "return true; /* keep */")
            self.assertEqual(next(d for d in self.check(comment) if d["code"]=="W0946")["fixes"],[])

        def test_levels_and_exceptions(self):
            for code, name, source, _, _, _ in CASES:
                with self.subTest(rule=name):
                    for level, severity, rc in [("off",None,0),("info","note",0),("warn","warning",0),
                                                ("error","error",1),("forbid","error",1)]:
                        selected = [d for d in self.check(source, {name:level}, rc) if d["code"] == code]
                        self.assertEqual([d["severity"] for d in selected], [severity] if severity else [])
                    marker = "// agni:allow(" + name + ") - explicit teaching example\n"
                    annotated = source.replace("pub fn f(", marker + "pub fn f(",1)
                    self.assertFalse([d for d in self.check(annotated,{name:"error"}) if d["code"] == code])
                    self.assertIn("W0942", [d["code"] for d in self.check(annotated,{name:"forbid"},1)])

    return [("Idioms", Idioms)]


def _section_lint_restrictions() -> list[tuple[str, type[unittest.TestCase]]]:
    """Exercise the checked AST lint rules via agni check FILE --lint, one clean project per case."""
    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest


    AGNI = get_compiler()
    RECURSION = '''module main;
pub fn countdown(n: i32): i32 {
    if (n == 0) { return 0; }
    return countdown(n - 1);
}
pub fn generic<T>(n: i32, item: T): T {
    if (n == 0) { return item; }
    return generic<T>(n - 1, move item);
}
pub struct Count { value: i32; }
pub fn Count.down(n: i32): i32 {
    if (n == 0) { return self.value; }
    return self.down(n - 1);
}
pub fn qualified(n: i32): i32 {
    if (n == 0) { return n; }
    return main::qualified(n - 1);
}
pub fn even(n: i32): bool { if (n == 0) { return true; } return odd(n - 1); }
pub fn odd(n: i32): bool { if (n == 0) { return false; } return even(n - 1); }
pub fn indirect(n: i32): i32 {
    let f: fn(i32): i32 = indirect;
    return f(n);
}
pub fn shadow(n: i32): i32 {
    let shadow: fn(i32): i32 = countdown;
    return shadow(n);
}
fn main(): i32 { return countdown(0); }
'''
    UNSAFE = '''module main;
unsafe fn raw() {}
pub fn f() {
    /// SAFETY(raw-rw): no operation touches memory.
    unsafe { raw(); }
}
fn main(): i32 { return 0; }
'''
    MIXED = '''module main;
import std::math;
struct Owned { tag: i32; }
drop fn Owned(self: &mut Owned) {}
fn example(): Owned {
    let x = Owned { tag: 1 };
    // expected
    discard 3;
    // intentional
    return move x;
}
fn main(): i32 { let x = example(); return x.tag; }
'''


    FIRST_PARTY_CODES = {f"W09{n}" for n in range(69, 78)}
    FIRST_PARTY_VIOLATIONS = '''module main;
/// Sample error.
pub enum SampleErr { fail }
/// Fallible helper.
fn maybe_value(flag: bool): i32 fails SampleErr {
    if (flag) {
        return ok(1);
    }
    return err(SampleErr::fail);
}
/// Bad type name.
pub struct bad_type {
    /// Good field.
    pub value: i32;
}
/// Bad function and parameter names.
pub fn badFunc(BadParam: i32): i32 {
    return BadParam;
}
/// Bad constant name.
pub const bad_const: i32 = 1;
pub fn no_doc(): i32 {
    return 1;
}
/// Underscore-prefixed public function.
pub fn _internal_api(): i32 {
    return 1;
}
/// Placeholder parameter name.
pub fn copy_pair(data2: i32): i32 {
    return data2;
}
/// Empty error arm without comment.
pub fn swallow(flag: bool): i32 {
    match maybe_value(flag) {
        ok(v) => { return v; },
        err(_) => {},
    }
    return 0;
}
/// Too many parameters.
pub fn many(a: i32, b: i32, c: i32, d: i32, e: i32, f: i32, g: i32): i32 {
    return a + b + c + d + e + f + g;
}
/// Raw integer discriminant parameter.
pub fn dispatch(kind: i32): i32 {
    return kind;
}
fn main(): i32 {
    return bad_type { value: 0 }.value + badFunc(bad_const) + no_doc() +
        _internal_api() + copy_pair(1) + swallow(true) + many(1, 2, 3, 4, 5, 6, 7) + dispatch(1);
}
'''
    FIRST_PARTY_VALID = '''module main;
/// Sample error.
pub enum SampleErr { fail }
/// Fallible helper.
fn maybe_value(flag: bool): i32 fails SampleErr {
    if (flag) {
        return ok(1);
    }
    return err(SampleErr::fail);
}
/// SHA3-256 digest state.
pub struct Sha3_256 {
    /// Digest seed.
    pub value: i32;
}
/// Foreign C layout struct.
pub c struct foreign_layout {
    /// Raw value.
    pub raw_field: i32;
}
extern C fn ForeignCall(RawArg: i32): i32;
pub(pkg) struct pkg_only_type {
    pkg_field: i32;
}
pub(pkg) fn PkgHelper(PkgArg: i32): i32 {
    return PkgArg;
}
pub(pkg) const pkg_const: i32 = 3;
pub(pkg) fn _pkg_internal(): i32 {
    return 0;
}
/// Max limit.
pub const MAX_LIMIT: i32 = 8;
/// Shared count.
pub static SHARED_COUNT: i32 = 0;
/// Documented public API with commented fallback.
pub fn valid_fn(value: i32): i32 {
    match maybe_value(value > 0) {
        ok(v) => { return v; },
        err(_) => { /* intentionally ignored on fallback */ },
    }
    return 0;
}
/// Suppressed public API.
// agni:allow(public_excessive_parameters) - matches fixed legacy signature
pub fn allowed_many(a: i32, b: i32, c: i32, d: i32, e: i32, f: i32, g: i32): i32 {
    return a + b + c + d + e + f + g;
}
fn main(): i32 {
    let s = Sha3_256 { value: 1 };
    let f = foreign_layout { raw_field: 1 };
    let p = pkg_only_type { pkg_field: 1 };
    return s.value + f.raw_field + p.pkg_field + valid_fn(PkgHelper(pkg_const) + _pkg_internal() +
        MAX_LIMIT + SHARED_COUNT + allowed_many(1, 2, 3, 4, 5, 6, 7));
}
'''


    class ProjectRestrictions(unittest.TestCase):
        def setUp(self):
            temp = tempfile.TemporaryDirectory(prefix="agni lint restrictions ")
            self.addCleanup(temp.cleanup)
            self.path = Path(temp.name)
            (self.path / "agni.toml").write_text(
                '[package]\nname = "main"\nversion = "0.1.0"\n', encoding="utf-8")
            (self.path / "src").mkdir()

        def check(self, text, policy=None, *, status=0, lint=True, deny=False):
            file = self.path / "src/main.agni"
            file.write_bytes(text.encode())
            config = self.path / "agni-lint.toml"
            if policy is not None:
                config.write_bytes(policy.encode())
            else:
                config.unlink(missing_ok=True)
            args = [AGNI, "check", file, "--format", "json", "--diagnostics-version", "1.2"]
            if lint:
                args.append("--lint")
            if deny:
                args.append("--deny-warnings")
            out = subprocess.run(args, cwd=self.path, capture_output=True, timeout=60,
                                 env=dict(os.environ, AGNI_DAEMON="off", AGNI_HOME=str(self.path / "home"),
                                          AGNI_BUILD_JOBS="1", AGNI_STD_CACHE="off"))
            self.assertEqual(out.returncode, status, (text, out.stdout, out.stderr))
            return json.loads(out.stdout)["diagnostics"]

        def test_recursive_identity(self):
            policy = '[rules]\n"recursion.direct" = "error"\n'
            self.assertFalse(self.check(RECURSION))
            self.assertFalse(self.check(RECURSION, 'profile = "strict"'))
            self.assertFalse(self.check(RECURSION, policy, lint=False))
            hits = self.check(RECURSION, policy, status=1)
            self.assertEqual([d["code"] for d in hits], ["W0940"] * 4, hits)
            calls = []
            for d in hits:
                self.assertEqual(d["severity"], "error")
                self.assertEqual(d["rule"], "recursion.direct")
                span = d["primary_span"]
                calls.append(RECURSION[span["start_byte"]:span["end_byte"]])
                self.assertFalse(d["fixes"])
            self.assertCountEqual(calls, ["countdown(n - 1)", "generic<T>(n - 1, move item)",
                                          "self.down(n - 1)", "main::qualified(n - 1)"])

        def test_explicit_block_only(self):
            policy = '[rules]\n"unsafe.explicit-block" = "warn"'
            self.assertFalse(self.check(UNSAFE))
            hits = self.check(UNSAFE, policy)
            self.assertEqual([d["code"] for d in hits], ["W0941"])
            span = hits[0]["primary_span"]
            self.assertEqual((span["start_line"], span["start_column"]), (5, 5))
            self.assertEqual(UNSAFE[span["start_byte"]:span["end_byte"]], "unsafe")
            self.assertEqual(hits[0]["rule"], "unsafe.explicit-block")
            self.assertEqual(hits[0]["severity"], "warning")
            self.check(UNSAFE, policy, deny=True, status=1)
            self.assertFalse(self.check(UNSAFE, policy.replace('"warn"', '"off"')))

        def test_existing_rules_and_fixes(self):
            for config in [None, 'profile = "recommended"']:
                self.assertEqual([d["code"] for d in self.check(MIXED, config)], ["W0922"])
            policy = 'profile = "strict"\n'
            rows = self.check(MIXED, policy, status=1)
            self.assertCountEqual([d["code"] for d in rows], ["W0922", "W0938", "W0939"])
            for d in rows:
                self.assertEqual(d["severity"], "error")
                self.assertTrue(d["fixes"], d)
            off = ('[rules]\n"import.unused" = "off"\n"discard.needless" = "off"\n'
                   '"move.redundant-return" = "off"\n')
            self.assertFalse(self.check(MIXED.replace("expected", "").replace("intentional", ""), off))
            bad = MIXED.replace("discard 3;", "let y = move x;")
            self.assertIn("E0201", [d["code"] for d in self.check(bad, off, status=1)])

        def test_exact_exceptions(self):
            policy = 'profile = "strict"'
            text = MIXED.replace("import std::math;", "// agni:allow(import.unused) - visible example\nimport std::math;")
            text = text.replace("expected", "agni:allow(discard.needless) - record the evaluation")
            text = text.replace("intentional", "agni:allow(move.redundant-return) - show the transfer")
            self.assertFalse(self.check(text, policy))
            text = text.replace("discard 3;", "discard 3;\n    discard 4; // nolint")
            hits = self.check(text, policy, status=1)
            self.assertEqual([d["code"] for d in hits], ["W0938"])
            self.assertEqual(hits[0]["primary_span"]["start_byte"], text.index("discard 4"))
            # Adjacent different rules apply to one declaration. No reason is required at warn.
            source = """module main;
// agni:allow(recursion.direct)
// agni:allow(discard.needless)
pub fn count(n: i32): i32 {
    discard 1;
    return count(n);
}
fn main(): i32 { return 0; }
"""
            self.assertFalse(self.check(source, '[rules]\n"recursion.direct" = "warn"'))

        def test_invalid_even_without_finding(self):
            policy = 'profile = "strict"\n[rules]\n"recursion.direct" = "forbid"\n'
            for marker, message in [
                    ("agni:allow(", "malformed"),
                    ("agni:allow(discard.needless) -    ", "malformed"),
                    ("agni:allow(discard.needless) extra", "malformed"),
                    ("agni:allow(all)", "unknown"),
                    ("agni:allow(W0922)", "unknown"),
                    ("agni:allow(bogus.rule)", "unknown"),
                    ("agni:allow(discard.needless)", "reason"),
                    ("agni:allow(unsafe.explicit-block)", "stale"),
                    ("agni:allow(discard.needless) - explain", "unused"),
                    ("agni:allow(discard.needless) - explain\n", "stale"),
                    ("agni:allow(recursion.direct) - bounded", "forbidden")]:
                with self.subTest(marker=marker):
                    source = "module main;\n// " + marker + "\nfn main(): i32 { return 0; }\n"
                    hits = self.check(source, policy, status=1)
                    self.assertEqual([d["code"] for d in hits], ["W0942"], hits)
                    self.assertEqual(hits[0]["primary_span"]["start_line"], 2)
                    self.assertEqual(hits[0]["severity"], "error")
                    self.assertIn(message, hits[0]["message"])
                    if message == "forbidden":
                        self.assertIn("agni-lint.toml", hits[0]["message"])

        def test_migration_previews_do_not_grant_exceptions(self):
            policy = 'profile = "strict"'
            text = MIXED.replace("import std::math;\n", "")
            for code, rule, marker in [("W0938", "discard.needless", "expected"),
                                       ("W0939", "move.redundant-return", "intentional")]:
                with self.subTest(code=code):
                    tagged = text.replace(marker, f"agni:allow({code}) - explain the operation")
                    preview = f"// agni:allow({rule}) - explain the operation"
                    self.assertFalse(self.check(tagged))
                    rows = self.check(tagged, policy, status=1)
                    self.assertCountEqual([d["code"] for d in rows], ["W0942", "W0938", "W0939"])
                    directive = next(d for d in rows if d["code"] == "W0942")
                    self.assertIn(preview, directive["message"])
                    self.assertFalse(directive["fixes"])
                    self.assertEqual((self.path / "src/main.agni").read_bytes(), tagged.encode())

                    bare = tagged.replace("agni:allow", "allow")
                    rows = self.check(bare, policy, status=1)
                    self.assertCountEqual([d["code"] for d in rows], ["W0938", "W0939"])
                    self.assertIn(preview, json.dumps(next(d for d in rows if d["code"] == code)))
                    # An unsupplied reason must never be invented, even in a preview.
                    rows = self.check(bare.replace(" - explain the operation", ""), policy, status=1)
                    self.assertNotIn("// agni:allow(", json.dumps(rows))
                    forbidden = policy + f'\n[rules]\n"{rule}" = "forbid"'
                    rows = self.check(tagged, forbidden, status=1)
                    self.assertNotIn(preview, json.dumps(rows))
                    self.assertIn("forbidden", json.dumps(rows))

        def test_forbidden_prose_and_neighboring_statement(self):
            policy = '[rules]\n"recursion.direct" = "forbid"'
            text = """module main;
pub fn count(n: i32): i32 {
    // agni:allow(recursion.direct) - bounded
    return count(n); // expected, nolint
}
fn main(): i32 { return 0; }
"""
            hits = self.check(text, policy, status=1)
            self.assertCountEqual([d["code"] for d in hits], ["W0940", "W0942"])
            for d in hits:
                self.assertIn("agni-lint.toml", d["message"])
            policy = policy.replace('"forbid"', '"error"')
            self.assertFalse(self.check(text, policy))
            wrong = text.replace("return count(n);", "let v = n;\n    return count(v);")
            self.assertCountEqual([d["code"] for d in self.check(wrong, policy, status=1)], ["W0940", "W0942"])

        def test_quoted_and_comment_text(self):
            text = '''module main;
import std::string::StringView;
pub fn sample(): StringView {
    let _a: StringView = "// agni:allow(fake.rule)";
    // Example only: agni:allow(missing.rule)
    /* // agni:allow(missing.rule) */
    return """
        quoted " inside a raw block
        // agni:allow(missing.rule)
        """;
}
fn main(): i32 { return 0; }
'''
            self.assertFalse(self.check(text, 'profile = "strict"'))

        def test_unreachable_suffix(self):
            text = """module main;
pub fn call(n: i32): i32 {
    return 0;
    return call(n);
    unsafe {}
}
fn main(): i32 { return 0; }
"""
            policy = '[rules]\n"recursion.direct" = "error"\n"unsafe.explicit-block" = "error"'
            hits = self.check(text, policy, status=1)
            self.assertCountEqual([d["code"] for d in hits], ["W0926", "W0940", "W0941"])

        def test_first_party_rules_off_in_recommended_and_strict(self):
            for config in (None, 'profile = "recommended"\n', 'profile = "strict"\n'):
                with self.subTest(config=config):
                    hits = self.check(FIRST_PARTY_VIOLATIONS, config)
                    codes = {d["code"] for d in hits}
                    self.assertFalse(codes & FIRST_PARTY_CODES, hits)

        def test_first_party_rules_fire_with_expected_severities_and_exceptions(self):
            policy = 'profile = "first-party"\n'
            hits = self.check(FIRST_PARTY_VIOLATIONS, policy, status=1)
            by_code = {}
            for d in hits:
                if d["code"] in FIRST_PARTY_CODES:
                    by_code.setdefault(d["code"], set()).add(d["severity"])
            expected = {
                "W0969": {"error"},
                "W0970": {"error"},
                "W0971": {"error"},
                "W0972": {"error"},
                "W0973": {"error"},
                "W0974": {"error"},
                "W0975": {"error"},
                "W0976": {"warning"},
                "W0977": {"warning"},
            }
            self.assertEqual(by_code, expected, hits)
            self.assertFalse(self.check(FIRST_PARTY_VALID, policy))

        def test_first_party_rule_toggles_and_overrides(self):
            enable_doc = 'profile = "recommended"\n[rules]\nmissing_public_doc = "error"\n'
            hits = self.check(FIRST_PARTY_VIOLATIONS, enable_doc, status=1)
            fp_hits = [d for d in hits if d["code"] in FIRST_PARTY_CODES]
            self.assertEqual({d["code"] for d in fp_hits}, {"W0972"}, hits)
            self.assertTrue(all(d["severity"] == "error" for d in fp_hits), fp_hits)

            disable_params = 'profile = "first-party"\n[rules]\npublic_excessive_parameters = "off"\n'
            hits = self.check(FIRST_PARTY_VIOLATIONS, disable_params, status=1)
            self.assertNotIn("W0976", {d["code"] for d in hits}, hits)
            self.assertIn("W0977", {d["code"] for d in hits}, hits)

            override_policy = (
                'profile = "recommended"\n'
                '[[overrides]]\n'
                'files = ["src/main.agni"]\n'
                '[overrides.rules]\n'
                'raw_integer_discriminant = "error"\n'
            )
            hits = self.check(FIRST_PARTY_VIOLATIONS, override_policy, status=1)
            fp_hits = [d for d in hits if d["code"] in FIRST_PARTY_CODES]
            self.assertEqual({d["code"] for d in fp_hits}, {"W0977"}, hits)
            self.assertTrue(all(d["severity"] == "error" for d in fp_hits), fp_hits)

            forbid_policy = 'profile = "recommended"\n[rules]\nmissing_public_doc = "forbid"\n'
            suppressed = (
                "module main;\n"
                "// agni:allow(missing_public_doc) - legacy export\n"
                "pub fn undocumented(): i32 { return 1; }\n"
                "fn main(): i32 { return undocumented(); }\n"
            )
            hits = self.check(suppressed, forbid_policy, status=1)
            self.assertCountEqual([d["code"] for d in hits], ["W0942", "W0972"], hits)
            for d in hits:
                self.assertIn("agni-lint.toml", d["message"])

    return [("ProjectRestrictions", ProjectRestrictions)]


def _section_project_policy() -> list[tuple[str, type[unittest.TestCase]]]:
    """End-to-end checks for package policies, workspace ownership, formatting and cache hits."""
    from pathlib import Path
    import hashlib
    import json
    import os
    import subprocess
    import sys
    import tempfile
    import unittest


    AGNI = get_compiler()
    STRICT = 'profile = "strict"\n'
    DEFAULT = 'profile = "recommended"\n'
    SOURCE = 'module main;\nfn main(): i32 { return 0; }\n'
    RECURSIVE = """module main;
fn down(n: i32): i32 {
    if (n == 0) { return 0; }
    return down(n - 1);
}
fn main(): i32 { return down(1); }
"""


    def write(path, text):
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8", newline="\n")


    def package(folder, name="demo", source=SOURCE):
        write(folder / "agni.toml", f'[package]\nname = "{name}"\nversion = "0.1.0"\nentry = "src/main.agni"\n')
        file = folder / "src/main.agni"
        write(file, source)
        return file


    class ProjectPolicy(unittest.TestCase):
        def setUp(self):
            tmp = tempfile.TemporaryDirectory()
            self.addCleanup(tmp.cleanup)
            self.root = Path(tmp.name).resolve()
            self.app = self.root / "app"
            self.source = package(self.app)
            self.policy = self.app / "agni-lint.toml"

        def cli(self, *args, cwd=None, fail=False):
            proc = subprocess.run([AGNI, *args], cwd=cwd or self.app, text=True,
                                  encoding="utf-8", errors="replace", capture_output=True,
                                  env={**os.environ, "AGNI_DAEMON": "off"}, timeout=100)
            output = proc.stdout + proc.stderr
            self.assertEqual(proc.returncode, int(fail), (args, proc.returncode, output[:3000]))
            return output

        def inspect(self, *args, cwd=None):
            return json.loads(self.cli("lint", "--policy", *args, "--json", cwd=cwd))

        def test_generated_integration_tree_has_exact_component_boundaries(self):
            for directory, generated in (
                    (".agni/veyl/dev/1/src", True),
                    ("member/.agni/veyl/release/2/src", True),
                    (".agni/veyl-other/dev", False),
                    ("custom.agni/veyl/dev", False),
                    (".agni/other/dev", False),
                    ("src/veyl", False)):
                with self.subTest(directory=directory):
                    file = self.app / directory / "module.agni"
                    write(file, SOURCE)
                    self.assertIs(self.inspect(file)["generated"], generated)

        def test_defaults_and_strict_read_only(self):
            before = self.inspect()
            write(self.policy, DEFAULT)
            self.assertFalse(self.inspect()["build_checks"])
            self.assertEqual(before["profile"], "recommended")
            bad = "module main;\nfn main():i32{return 0;}\n"
            write(self.source, bad)
            self.cli("build")
            write(self.policy, STRICT)
            self.assertTrue(self.inspect()["build_checks"])
            self.assertIn("F0002", self.cli("build", fail=True))
            self.assertEqual(self.source.read_text(), bad)
            self.cli("check")
            self.cli("fmt")
            self.cli("build", "--locked")
            self.cli("fmt", "--check")

        def test_strict_rechecks_the_cached_product(self):
            write(self.source, RECURSIVE)
            self.cli("fmt")
            self.cli("build")
            product = self.app / ".agni/build/dev" / ("demo.exe" if os.name == "nt" else "demo")
            lock = self.app / "agni.lock"
            def identity():
                return [(hashlib.sha256(p.read_bytes()).hexdigest(), p.stat().st_mtime_ns)
                        for p in (product, self.source, lock)]
            baseline = identity()
            write(self.policy, STRICT)
            self.cli("build", "--locked")
            self.assertEqual(identity(), baseline)
            write(self.policy, STRICT + '[rules]\n"recursion.direct" = "forbid"\n')
            self.assertIn("W0940", self.cli("build", "--locked", fail=True))
            self.assertEqual(identity(), baseline)
            write(self.policy, STRICT + '[rules]\n"recursion.direct" = "info"\n')
            self.cli("lint", "--deny-warnings")
            write(self.app / "agni-fmt.toml", "indent_width = 2\n")
            self.assertIn("F0002", self.cli("build", "--locked", fail=True))
            self.assertEqual(identity(), baseline)

        def test_workspace_lock_and_paths(self):
            sibling = self.root / "lib"
            package(sibling, "sibling")
            write(self.root / "agni.toml", '[workspace]\nmembers = ["app", "lib"]\n')
            write(self.root / "agni-lint.toml", STRICT + '[rules]\n"recursion.direct" = "forbid"\n')
            for member in (self.app, sibling):
                rules = self.inspect(cwd=member)["rules"]
                self.assertTrue(rules["recursion.direct"]["locked"])
            self.assertEqual(self.inspect("src/main.agni"), self.inspect("main.agni", cwd=self.app/"src"))
            write(self.policy, '[rules]\n"recursion.direct" = "off"\n')
            msg = self.cli("lint", "--policy", fail=True)
            self.assertIn("forbidden at", msg)
            write(self.policy, '[[overrides]]\nfiles = ["tests/**"]\n[overrides.rules]\n"recursion.direct" = "warn"\n')
            self.assertIn("forbidden at", self.cli("lint", "--policy", fail=True))
            write(self.policy, '[[overrides]]\nfiles = ["tests/**"]\n[overrides.rules]\n"discard.needless" = "info"\n')
            write(self.app / "tests/test.agni", SOURCE)
            self.assertEqual(self.inspect("tests/test.agni")["rules"]["discard.needless"]["level"], "info")
            self.assertEqual(self.inspect("src/main.agni")["rules"]["discard.needless"]["level"], "error")
            other = self.root / "unlisted"
            package(other, "independent")
            self.assertFalse(self.inspect(cwd=other)["build_checks"])

        def test_workspace_member_same_profile_allowed(self):
            sibling = self.root / "lib"
            package(sibling, "sibling")
            write(self.root / "agni.toml", '[workspace]\nmembers = ["app", "lib"]\n')
            write(self.root / "agni-lint.toml", 'profile = "first-party"\n')
            write(self.policy, 'profile = "first-party"\n')
            policy = self.inspect(cwd=self.app)
            self.assertEqual(policy["profile"], "first-party")
            self.assertTrue(policy["rules"]["import.unused"]["origin"].startswith(str(self.root / "agni-lint.toml")))
            write(self.policy, STRICT)
            self.assertIn("profile already selected", self.cli("lint", "--policy", fail=True))
            self.cli("fetch")
            lint_msg = self.cli("lint", fail=True)
            self.assertIn("E0005", lint_msg)
            self.assertIn("profile already selected", lint_msg)
            write(self.policy, DEFAULT)
            self.assertIn("profile already selected", self.cli("lint", "--policy", fail=True))
            # Root config without explicit profile uses default "recommended".
            write(self.root / "agni-lint.toml", '[rules]\n"recursion.direct" = "warn"\n')
            write(self.policy, DEFAULT)
            self.assertEqual(self.inspect(cwd=self.app)["profile"], "recommended")
            write(self.policy, STRICT)
            self.assertIn("profile already selected", self.cli("lint", "--policy", fail=True))

        def test_nonoverlapping_and_contradictory_patterns(self):
            config = ('[[overrides]]\nfiles=["src/**"]\n[overrides.rules]\n"recursion.direct"="forbid"\n'
                      '[[overrides]]\nfiles=["tests/**"]\n[overrides.rules]\n"recursion.direct"="warn"\n')
            write(self.policy, config)
            self.assertTrue(self.inspect("src/main.agni")["rules"]["recursion.direct"]["locked"])
            for overlapping in ("src/inner/**", "src/extra.agni", "src/**"):
                write(self.policy, config.replace("tests/**", overlapping))
                self.assertIn("forbidden at", self.cli("lint", "--policy", fail=True))

        def test_configuration_errors(self):
            for invalid in ('profile = "typo"', 'profile="strict"\nprofile="strict"',
                            '[rules]\n"bogus"="off"', '[rules]\n"import.unused"="sometimes"',
                            'generated = ["../lib.agni"]', 'generated = ["src/**"]',
                            '[[overrides]]\nfiles=["src/*.agni"]\n[overrides.rules]\n"recursion.direct"="error"',
                            'unknown = true', '#' * 65537):
                with self.subTest(invalid=invalid[:50]):
                    write(self.policy, invalid)
                    self.assertIn("agni-lint.toml", self.cli("lint", "--policy", fail=True))
            self.cli("check")
            self.assertIn("agni-lint.toml", self.cli("build", fail=True))

        def test_fix_is_explicit_and_idempotent(self):
            write(self.policy, STRICT)
            write(self.source, 'module main;\nfn main(): i32 { discard 1; return 0; }\n')
            self.cli("fmt")
            before = self.source.read_bytes()
            self.assertIn("W0938", self.cli("build", fail=True))
            self.cli("fix", "--dry-run", "--code", "W0938")
            self.assertEqual(self.source.read_bytes(), before)
            self.cli("fix", "--code", "W0938")
            self.cli("fmt")
            after = self.source.read_bytes()
            self.assertNotIn(b"discard", after)
            self.cli("fix", "--code", "W0938")
            self.cli("fmt", "--check")
            self.assertEqual(self.source.read_bytes(), after)
            self.cli("build")

        def test_safety_checks_are_unconditional(self):
            write(self.source, "module main;\nunsafe fn raw() {}\nfn main(): i32 { raw(); return 0; }\n")
            off = '[rules]\n' + ''.join(f'"{name}" = "off"\n' for name in self.inspect()["rules"])
            for settings in ("", DEFAULT, STRICT, off):
                write(self.policy, settings)
                for command in ("check", "lint", "build"):
                    self.assertIn("unsafe", self.cli(command, fail=True).lower())

    return [("ProjectPolicy", ProjectPolicy)]


def _section_first_party() -> list[tuple[str, type[unittest.TestCase]]]:
    """First-party checks must observe resolved local bindings and preserve source."""
    import json
    import os
    from pathlib import Path
    import re
    import subprocess
    import sys
    import tempfile
    import unittest

    AGNI = get_compiler()
    PROFILE = 'profile = "first-party"\n'
    LIST = "import std::collection::ArrayList;\n/// Sample.\npub fn f(n: usize): usize { "
    STRING = "import std::string::String;\n/// Sample.\npub fn f(s: &String): usize { "
    CASES = [
        ("W0960", "unnecessary_mutability",
         "/// Sample.\npub fn f(x: i32): i32 { var y = x; return y + 1; }",
         "/// Sample.\npub fn f(x: i32): i32 { var y = x; y += 1; return y; }"),
        ("W0961", "redundant_binding",
         "/// Sample.\npub fn f(x: i32): i32 { let answer = x; return answer; }",
         "/// Sample.\npub fn f(x: i32): i32 { let answer = x; return answer + 1; }"),
        ("W0962", "constant_boolean_condition",
         "/// Sample.\npub fn f(): i32 { if (false) { return 1; } return 0; }",
         "/// Sample.\npub fn f(x: bool): i32 { if (x) { return 1; } return 0; }"),
        ("W0963", "identical_branch_bodies",
         "/// Sample.\npub fn f(x: bool): i32 { if (x) { return 3; } else { return 3; } }",
         "/// Sample.\npub fn f(x: bool): i32 { if (x) { return 3; } else { return 4; } }"),
        ("W0964", "shadowed_local",
         "/// Sample.\npub fn f(x: i32): i32 { if (x > 0) { let x = 4; return x + 1; } return x; }",
         "/// Sample.\npub fn f(x: i32): i32 { if (x > 0) { let y = 4; return y + 1; } return x; }"),
        ("W0965", "redundant_borrow",
         "/// Sample.\npub fn f(x: i32): i32 { return *&x; }",
         "/// Sample.\npub fn f(x: &i32): i32 { return *x; }"),
        ("W0966", "ambiguous_boolean_parameters",
         "/// Sample.\npub fn f(log: bool, save: bool): bool { return log || save; }",
         "/// Sample.\npub fn f(log: bool, id: i32, save: bool): bool { return log && id > 0 && save; }"),
        ("W0967", "allocation_in_loop",
         LIST + "while (n > 0) { var a = ArrayList<u8>::with_capacity(n); return a.len(); } return 0; }",
         LIST + "var a = ArrayList<u8>::with_capacity(n); return a.len(); }"),
        ("W0968", "unnecessary_clone",
         STRING + "return s.clone().len(); }", STRING + "return s.len(); }"),
    ]


    class FirstParty(unittest.TestCase):
        def setUp(self):
            folder = tempfile.TemporaryDirectory()
            self.addCleanup(folder.cleanup)
            self.root = Path(folder.name).resolve()
            self.source = self.root / "src/main.agni"
            self.source.parent.mkdir()
            self.policy = self.root / "agni-lint.toml"
            (self.root / "agni.toml").write_text(
                '[package]\nname = "quality"\nversion = "0.1.0"\nentry = "src/main.agni"\n')

        def run_tool(self, *args, status=0):
            result = subprocess.run([AGNI, *args], cwd=self.root, capture_output=True, timeout=90,
                                    env={**os.environ, "AGNI_DAEMON": "off"})
            self.assertEqual(result.returncode, status, (args, result.stdout[:1600], result.stderr[:400]))
            return result.stdout + result.stderr

        def check(self, code, body, policy, status=0):
            source = ("module main;\n// π\n" + body + "\nfn main(): i32 { return 0; }\n").encode()
            self.source.write_bytes(source)
            self.policy.write_text(policy, encoding="utf8")
            data = self.run_tool("check", self.source, "--lint", "--format", "json",
                                 "--diagnostics-version", "1.2", status=status)
            self.assertEqual(source, self.source.read_bytes())
            diagnostics = json.loads(data)["diagnostics"]
            self.assertFalse([d for d in diagnostics if d["code"].startswith("E")], diagnostics)
            return [row for row in diagnostics if row["code"] == code]

        def test_guarded_narrowing(self):
            cases = [
                ("u32", "if (x < 1 || x > 64) { return 0; } return x as u8;", 0),
                ("i32", "if (x >= 0 && x < 256) { return x as u8; } return 0;", 0),
                ("i32", "if (x < 0) { return 0; } if (255 < x) { return 1; } return x as u8;", 0),
                ("i32", "if (0 > x || 256 <= x) { return 0; } else { return x as u8; }", 0),
                ("i32", "if (x > 255) { return 0; } return x as u8;", 1),
                ("u32", "if (x > 256) { return 0; } return x as u8;", 1),
                ("u32", "if (x < 255) { return 0; } return x as u8;", 1),
                ("u32", "if (x < 255 || x > 259) { return x as u8; } return 0;", 1),
                ("u32", "if (x > 255) { x += 1; } return x as u8;", 1),
                ("u32", "if (x > 255) { return 0; } x = 300; return x as u8;", 1),
                ("u32", "if (x > 255) { return 0; } return y as u8;", 1),
                ("u32", "if (x <= 255) { x += 1; return x as u8; } return 0;", 1),
                ("u32", "if (x > 255) { return 0; } bump(&mut x); return x as u8;", 1),
                ("u32", "var z: u8 = 0; if (x > 255) { return 0; } z = x as u8; return z;", 0),
                ("u32", "if (y > 255) { return 0; } bump(&mut x); return y as u8;", 0),
                ("u32", "if (y > 255) { return 0; } if (x == 9) { return y as u8; } return 0;", 0),
                ("u32", "if (y <= 255) { x += 1; } return y as u8;", 1),
                ("u32", "assert(x <= 255); return x as u8;", 0),
                ("u32", "if (x <= 255 && y / 2 > 0) { return x as u8; } return 0;", 0),
                ("u32", "if (x <= 255 && (x as u8) > 0) { return 1; } return 0;", 0),
                ("u32", "if (x > 255 || (x as u8) == 0) { return 1; } return 0;", 0),
                ("u32", "if (x <= 255 || (x as u8) == 0) { return 1; } return 0;", 1),
                ("u32", "if (x / 2 <= 255) { return x as u8; } return 0;", 1),
                ("u32", "if (x <= 255 && (x as u8) > 0) { return 1; } return x as u8;", 1),
                ("u32", "assert(x <= 255); x = 256; return x as u8;", 1),
                ("u32", "if (x <= 255) { bump(&mut x); return x as u8; } return 0;", 1),
            ]
            for typ, body, count in cases:
                with self.subTest(body=body):
                    code = ("fn bump(x: &mut u32) { *x = 300; }\n"
                            f"/// Sample.\npub fn sample(initial: {typ}, y: u32): u8 {{ var x = initial; {body} }}")
                    self.assertEqual(len(self.check("W0925", code, PROFILE)), count)

        def test_named_guard_limits(self):
            for limit, count in [(255, 0), (256, 1)]:
                body = (f"const LIMIT: usize = {limit};\n"
                        "/// Sample.\npub fn sample(x: usize): u8 { if (x > LIMIT) { return 0; } "
                        "return x as u8; }")
                with self.subTest(limit=limit):
                    self.assertEqual(len(self.check("W0925", body, PROFILE)), count)

        def test_dispatch_chain_preserves_inner_guard(self):
            constants = "".join(f"const K{i}: u32 = {i}; " for i in range(12))
            branches = "".join(f"if (tag == K{i}) {{ return 0; }} else " for i in range(12))
            for limit, count in [(3, 0), (256, 1)]:
                body = (constants + "\n/// Sample.\npub fn sample(tag: u32, n: u32): u8 { " + branches +
                        f"{{ if (n == 0 || n > {limit}) {{ return 0; }} return n as u8; }} }}")
                with self.subTest(limit=limit):
                    self.assertEqual(len(self.check("W0925", body, PROFILE)), count)

        def test_range_bounds(self):
            for bounds, count in [("0..256", 0), ("0..=255", 0), ("0..=256", 1),
                                  ("0..257", 1), ("0..n", 1)]:
                with self.subTest(bounds=bounds):
                    body = ("/// Sample.\npub fn sample(n: usize): u8 { var result: u8 = 0; "
                            f"for (i in {bounds}) {{ result = i as u8; }} return result; }}")
                    self.assertEqual(len(self.check("W0925", body, PROFILE)), count)

        def test_literal_representation_and_unsigned_operations(self):
            cases = [
                ("Closed::low.raw()", 0), ("Closed::high.raw()", 1),
                ("Flag::low.raw()", 0), ("Flag::high.raw()", 1), ("(move v).raw()", 1),
                ("(x % 8) * 8", 0), ("(x % 33) * 8", 1), ("48 + (x % 10)", 0),
                ("(x & 31) * 2", 0), ("(x & 128) * 2", 1),
            ]
            for expr, count in cases:
                with self.subTest(expr=expr):
                    code = ("enum Closed: u32 { low = 1, high = 256, }\n"
                            "/// Sample flag.\npub c enum Flag: u32 { low = 1, high = 256, }\n"
                            f"/// Sample.\npub fn sample(x: u32, v: Flag): u8 {{ return ({expr}) as u8; }}")
                    self.assertEqual(len(self.check("W0925", code, PROFILE)), count)

        def test_failure_helpers(self):
            for body, count in (('assert(false, "failed");', 0),
                                ('if (flag) { return; } assert(false);', 1),
                                ('if (flag) { assert(false); }', 1),
                                ('assert(flag);', 1)):
                with self.subTest(body=body):
                    code = ("enum E { absent, }\n"
                            f"fn report(flag: bool) {{ {body} }}\n"
                            "/// Sample.\npub fn value(r: Result<i32, E>) { "
                            "match r { ok(_) => {}, err(_) => { report(true); }, } }")
                    self.assertEqual(len(self.check("W0928", code, PROFILE)), count)

        def test_error_projection_and_explanation(self):
            cases = [
                ("bool", "ok(_) => true, err(_) => false,", 0),
                ("bool", "err(_) => true, ok(_) => false,", 0),
                ("bool", "ok(_) => false, err(_) => false,", 1),
                ("i32?", "ok(x) => x, err(_) => null,", 0),
                ("i32?", "ok(_) => null, err(_) => null,", 1),
                ("i32", "ok(x) => x, err(_) => 0,", 1),
                ("i32", "ok(x) => x, // cleanup\nerr(_) => 0,", 1),
                ("i32", "ok(x) => x,\n// Keep the surface absent. Rendering starts only after creation.\nerr(_) => 0,", 0),
                ("i32", "ok(x) => x,\n// TODO explain this branch.\nerr(_) => 0,", 1),
                ("i32", "ok(x) => x,\n// This unrelated paragraph precedes a blank line.\n\nerr(_) => 0,", 1),
            ]
            for typ, arms, count in cases:
                with self.subTest(arms=arms):
                    code = ("enum E { absent, }\n"
                            f"/// Sample.\npub fn value(r: Result<i32, E>): {typ} {{ return match r {{ {arms} }}; }}")
                    self.assertEqual(len(self.check("W0928", code, PROFILE)), count)
            for condition, count in (("false", 0), ("true", 1), ("flag", 1)):
                code = ("enum E { absent, }\n/// Sample.\npub fn value(r: Result<i32, E>, flag: bool) { "
                        "match r { ok(_) => {}, err(_) => { assert(" + condition + "); }, } }")
                self.assertEqual(len(self.check("W0928", code, PROFILE)), count)

        def test_levels_and_counterexamples(self):
            for code, name, body, other in CASES:
                with self.subTest(rule=name):
                    for profile in ("recommended", "strict"):
                        self.assertEqual(self.check(code, body, f'profile = "{profile}"'), [])
                    self.assertFalse(self.check(code, other, PROFILE))
                    for level, severity in (("off", None), ("info", "note"), ("warn", "warning"),
                                            ("error", "error"), ("forbid", "error")):
                        cfg = PROFILE + f'[rules]\n"{name}" = "{level}"'
                        rows = self.check(code, body, cfg, int(severity == "error"))
                        self.assertEqual([row["severity"] for row in rows], [severity] if severity else [])
                        for row in rows:
                            self.assertEqual(row["fixes"], [])
                            span = row["primary_span"]
                            self.assertLess(span["start_byte"], span["end_byte"])

        def test_interpolation_references(self):
            body = """import std::io;
fn twice(n: i32): i32 { return n * 2; }
fn literal_only(): i32 { return 1; }
/// Sample.
pub fn display() { discard io::println($"literal_only() {twice(2)}"); }"""
            for profile in (PROFILE, 'profile = "strict"'):
                rows = self.check("W0927", body, profile)
                self.assertEqual(len(rows), 1, rows)
                self.assertIn("literal_only", rows[0]["message"])

        def test_existing_findings_have_policy_controls(self):
            cases = [
                ("unused_private_declaration", "W0927", "fn never_called() {}", PROFILE),
                ("redundant_conversion", "W0921", "/// Sample.\npub fn id(x: i32): i32 { return x as i32; }", PROFILE),
                ("unexplained_error_discard", "W0928",
                 "enum E { gone, }\n/// Sample.\npub fn read(v: Result<i32, E>): i32 { match v { ok(x) => { return x; }, err(_) => {}, } return 0; }",
                 PROFILE + '[rules]\nunexplained_empty_error_arm = "off"\n'),
            ]
            for name, code, body, base in cases:
                with self.subTest(rule=name):
                    self.assertEqual(len(self.check(code, body, base)), 1)
                    config = base + ("" if "[rules]" in base else "[rules]\n") + f"{name} = "
                    self.assertFalse(self.check(code, body, config + '"off"'))
                    rows = self.check(code, body, config + '"forbid"', 1)
                    self.assertEqual([d["severity"] for d in rows], ["error"])

        def test_build_checks(self):
            self.policy.write_text(PROFILE)
            self.source.write_text("module main;\nfn main(): i32 { if (false) { return 1; } return 0; }\n")
            settings = json.loads(self.run_tool("lint", "--policy", "--json"))
            self.assertEqual(settings["profile"], "first-party")
            self.assertTrue(settings["build_checks"])
            for name in ("import.unused", "discard.needless", "move.redundant-return",
                         "identical_branch_bodies", "constant_boolean_condition"):
                self.assertEqual(settings["rules"][name]["level"], "error")
            initial = self.source.read_bytes()
            self.assertIn(b"F0002", self.run_tool("build", "--offline", status=1))
            self.assertEqual(initial, self.source.read_bytes())
            self.run_tool("fmt", self.source)
            clean = self.source.read_bytes()
            self.assertIn(b"W0962", self.run_tool("build", "--offline", status=1))
            self.assertEqual(clean, self.source.read_bytes())
            self.policy.write_text(PROFILE + '[rules]\nconstant_boolean_condition = "off"')
            self.run_tool("build", "--offline")
            self.assertEqual(clean, self.source.read_bytes())

        def test_scope_and_exceptions(self):
            code = "W0962"
            text = "/// Sample.\npub fn f(): i32 {\n    // agni:allow(constant_boolean_condition) - test fixture\n    if (false) { return 1; }\n    return 0;\n}"
            self.assertFalse(self.check(code, text, PROFILE))
            locked = PROFILE + '[rules]\nconstant_boolean_condition = "forbid"'
            self.assertTrue(self.check(code, text, locked, 1))
            self.assertTrue(self.check("W0942", text, locked, 1))
            self.assertFalse(self.check(code, CASES[2][2], PROFILE + 'generated = ["src/main.agni"]'))
            self.assertFalse(self.check("W0960", "fn set(x: &mut i32) { *x = 1; }\n/// Sample.\npub fn f(): i32 { var x = 0; set(&mut x); return x; }", PROFILE))

        def test_style_examples(self):
            guide = _AGNI_REPO_ROOT / "docs/first-party-style.md"
            blocks = re.findall(r"(?ms)^\x60{3}agni\n(.*?)^\x60{3}", guide.read_text(encoding="utf8"))
            self.assertTrue(blocks)
            self.policy.write_text(PROFILE)
            for source in blocks:
                self.source.write_text(source, encoding="utf8")
                self.run_tool("check", self.source, "--lint")

    return [("FirstParty", FirstParty)]


def _section_first_party_audit() -> list[tuple[str, type[unittest.TestCase]]]:
    """Controls for contract coverage and advisory-only review thresholds."""
    from pathlib import Path
    import sys
    import unittest

    sys.path.insert(0, str(_AGNI_REPO_ROOT / "scripts"))
    import audit_first_party as audit


    def scan(text):
        stats, rows = audit.inspect({"stdlib/lib.agni": text.encode()})
        return rows


    class Audit(unittest.TestCase):
        def test_scope(self):
            source = """
// pub fn commented() { unsafe {} }
/// Multiline declarations belong to the owning method.
@target::os("linux")
pub fn Map<
    T: Hash + Eq,
    V
>.get(self: &Self, key: &T): &V? {
    let msg = "unsafe { pub fn stray() {} }";
    return null;
}
/// A constant constructor.
pub const fn Cell.new(value: T): Self { return Cell<T> { inner: value }; }
pub(pkg) fn narrow() {}
"""
            self.assertEqual(scan(source), [])

        def test_docs_belong_above_multiline_attributes(self):
            source = """
/// Accept an attachment for the requested task.
@ctrl::Post {
    path: "/{id}/attachment"
}
@auth::RequireRole {
    roles: "writer"
}
@audit::Log
pub fn Controller.upload() {}
"""
            self.assertEqual(scan(source), [])
            for other in (source.replace("/// Accept", "// Accept"),
                          source.replace("@ctrl::Post", "\n@ctrl::Post"),
                          source.replace("@ctrl::Post", "fn previous() {}\n@ctrl::Post")):
                self.assertEqual([r.owner for r in scan(other)], ["fn Controller.upload"])
            nested = source.replace("/// Accept", "// Accept").replace('    path:', '    /// Route\n    path:')
            self.assertEqual([r.owner for r in scan(nested)], ["fn Controller.upload"])

        def test_public_type_modifiers_and_abi(self):
            for item in ("linear ref struct View {}", "c struct Buffer {}", "ref enum Value {}",
                         "c union Storage {}", "distinct Offset: i64;", "static COUNT: i32 = 0;",
                         "extern C unsafe fn read();", "export C fn write() {}"):
                with self.subTest(item=item):
                    source = "pub " + item
                    self.assertEqual([r.rule for r in scan(source)], ["missing_public_documentation"])
                    self.assertEqual(scan("/// Boundary.\n" + source), [])

        def test_forward_declaration_is_not_a_definition(self):
            data = b"fn external();\nfn caller(data: [u8; 4]) { unsafe { external(); } }"
            stats, rows = audit.inspect({"stdlib/lib.agni": data})
            self.assertEqual(stats["functions"], 1)
            self.assertEqual([r.owner for r in rows], ["fn caller"])

        def test_regression_identity(self):
            first = "pub fn f() {\n    unsafe { call(); }\n}\n"
            rows = scan(first)
            self.assertEqual({r.rule for r in rows},
                             {"missing_public_documentation", "missing_unsafe_justification"})
            self.assertEqual(list(audit.regressions(scan("\n" + first), rows)), [])
            changed = first.replace("f()", "g()")
            self.assertEqual(len(list(audit.regressions(scan(changed), rows))), 2)
            more = first.replace("call(); }", "call(); }\n    unsafe { call(); }")
            self.assertEqual(len(list(audit.regressions(scan(more), rows))), 1)
            fixed = "/// Calls a checked foreign function.\n" + first.replace(
                "    unsafe", "    /// SAFETY(ffi): the native context remains owned until return\n    unsafe")
            self.assertEqual(scan(fixed), [])

        def test_actual_contract_changes(self):
            self.assertEqual(len(scan("pub enum State { ready, done, }")), 1)
            self.assertEqual(len(scan("fn f(){ match v { err(_) => {}, } }")), 1)
            self.assertFalse(scan("fn f(){ match v { err(_) => { // closed connection\n}, } }"))
            self.assertFalse(scan("/// Owner.\npub struct Engine {}"))
            data = {"stdlib/agni-lint.toml": b'generated = ["tables.agni"]',
                    "stdlib/tables.agni": b"pub fn table() {}", "stdlib/code.agni": b"fn start() {}"}
            self.assertFalse(audit.inspect(data)[1])
            del data["stdlib/tables.agni"]
            with self.assertRaises(ValueError):
                audit.inspect(data)

        def test_advice_does_not_reject(self):
            rows = scan("/// Backend.\npub fn BadName(backend: u8, a: i32, b: i32, c: i32, d: i32, e: i32) {}")
            self.assertEqual({r.rule for r in rows},
                             {"raw_integer_discriminant", "inconsistent_api_naming", "parameter_count"})
            self.assertFalse(list(audit.regressions(rows, [])))

        def test_structural_growth(self):
            def measure(*scores):
                return audit.review_metrics([
                    audit.Finding("complexity", "a.agni", 1, f"fn f{i}", str(score))
                    for i, score in enumerate(scores)])
            limits = measure(20, 30)
            self.assertFalse(audit.exceeded(measure(19, 28), limits))
            self.assertIn("complexity.peak", audit.exceeded(measure(31), limits))
            self.assertIn("complexity.count", audit.exceeded(measure(16, 16, 16), limits))
            self.assertIn("complexity.total", audit.exceeded(measure(26, 26), limits))
            self.assertIn("nesting.count", audit.exceeded({"nesting.count": 1}, limits))
            for corrupt in ({}, {"nesting.count": -1}, {"nesting.count": True}):
                with self.assertRaises(ValueError):
                    audit.exceeded({}, corrupt)

        def test_duplicate_literals_and_order(self):
            body = "\n".join(f'    out.append("entry_{i:02}");' for i in range(10))
            text = "fn first() {\n" + body + "\n}\nfn second() {\n" + body + "\n}\n"
            self.assertEqual([row.rule for row in scan(text)], ["duplicate_implementation"])
            self.assertFalse(scan(text.replace("entry_00", "entry_11", 1)))

    return [("Audit", Audit)]


if "--list-cases" in sys.argv[1:]:
    import json as _json
    for _pub_name, _cls in _section_safety_lint():
        globals()[_pub_name] = _cls
    _std_dir = REPO_ROOT / "stdlib" / "std"
    _targets = ("windows-x64", "linux-x64", "macos-arm64")
    _check_files = []
    for _path in sorted(_std_dir.rglob("*.agni")):
        _rel = _path.relative_to(_std_dir).as_posix()
        if _rel == "result.agni":
            continue
        _text = _path.read_text(encoding="utf-8")
        if _path.parent == _std_dir or "unsafe" in _text:
            _check_files.append(_rel)
    _cases = []
    _scls = globals().get("SafetyLintTests")
    if _scls is not None:
        for _method in sorted(n for n in dir(_scls) if n.startswith("test_") and callable(getattr(_scls, n))):
            _cases.append({"id": f"safety-lint::SafetyLintTests::{_method}", "kind": "unittest", "method": _method})
    for _rel in _check_files:
        for _target in _targets:
            _cases.append({
                "id": f"safety-lint::std-gate::{_rel}::{_target}",
                "kind": "std_target_check",
                "file": f"stdlib/std/{_rel}",
                "target": _target,
            })
    print(_json.dumps({
        "schema": "agni-case-inventory/1",
        "suite": "safety-lint",
        "targets": list(_targets),
        "std_file_count": len(_check_files),
        "cases": _cases,
    }, indent=2, sort_keys=True))
    sys.exit(0)

def _section_lint_packet_e3() -> list[tuple[str, type[unittest.TestCase]]]:
    """Regression tests for Wave 4 Lane 5 (Packet E3: CR-142..CR-155)."""

    import json
    import os
    from pathlib import Path
    import subprocess
    import tempfile
    import unittest

    compiler = get_compiler()

    class LintPacketE3Tests(unittest.TestCase):
        def setUp(self):
            work = tempfile.TemporaryDirectory(prefix="agni-e3-")
            self.addCleanup(work.cleanup)
            self.root = Path(work.name)
            self.env = dict(
                os.environ,
                AGNI_DAEMON="off",
                AGNI_STD_CACHE=str(self.root / "std-cache"),
            )

        def check_src(self, name: str, source: str, extra_args=(), config: str | None = None, expect_rc: int | None = 0):
            cfg = self.root / "agni-lint.toml"
            if config is None:
                if cfg.exists():
                    cfg.unlink()
            else:
                cfg.write_text(config, encoding="utf-8")
            src = self.root / f"{name}.agni"
            src.write_text(source, encoding="utf-8", newline="\n")
            res = subprocess.run(
                [
                    str(compiler),
                    "check",
                    str(src),
                    "--no-daemon",
                    "--lint",
                    "--format",
                    "json",
                    "--diagnostics-version",
                    "1.2",
                    *extra_args,
                ],
                cwd=self.root,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=120,
            )
            data = json.loads(res.stdout) if res.stdout.strip() else {}
            if expect_rc is not None:
                self.assertEqual(res.returncode, expect_rc, (res.stdout[:1200], res.stderr[:400]))
            return src, res, data

        def apply_edits(self, text: str, diag: dict) -> str:
            raw = text.encode("utf-8")
            edits = sorted(diag["fixes"][0]["edits"], key=lambda e: e["start_byte"], reverse=True)
            for edit in edits:
                raw = raw[:edit["start_byte"]] + edit["replacement"].encode("utf-8") + raw[edit["end_byte"]:]
            return raw.decode("utf-8")

        def test_cr142_touched_traverses_count_and_update_base(self):
            code = """module e3_cr142;
struct Pair { a: i32; b: i32; }
fn pick_base(n: &mut i32, base: Pair): Pair {
    *n = 0;
    return base;
}
pub fn in_update_base(mut_n: i32): i32 {
    var n = mut_n;
    let base = Pair { a: 1, b: 2 };
    var acc = 0;
    for (var i = 0; i < n; i += 1) {
        let p = Pair { a: i, ..pick_base(&mut n, base) };
        acc += p.a + p.b;
    }
    return acc;
}
fn main(): i32 { return 0; }
"""
            _, _, data = self.check_src("cr142", code)
            w920 = [d for d in data.get("diagnostics", []) if d["code"] == "W0920"]
            self.assertEqual(w920, [], data)

        def test_cr143_source_index_skips_double_quoted_and_interpolated_strings(self):
            code = """module e3_cr143;
import std::string::StringView;
const TAG: StringView = "ok";
pub fn f(x: i32): i32 {
    let msg = "don't as cast";
    let interp = $"don't as {TAG}";
    let real_cast = x as u8;
    discard msg;
    discard interp;
    discard real_cast;
    return x;
}
fn main(): i32 { return 0; }
"""
            _, _, data = self.check_src("cr143", code)
            w925 = [d for d in data.get("diagnostics", []) if d["code"] == "W0925"]
            self.assertEqual(len(w925), 1, data)

        def test_cr144_stacked_directives_around_w0937(self):
            good = """module e3_cr144_good;
pub fn f(): i32 {
    // agni:allow(constant_boolean_condition) - intentional test
    // agni:allow(W0937)
    if (false) { return 1; }
    return 0;
}
fn main(): i32 { return 0; }
"""
            cfg = '[rules]\nconstant_boolean_condition = "warn"\n'
            _, _, good_data = self.check_src("cr144_good", good, config=cfg)
            self.assertEqual(
                [d for d in good_data.get("diagnostics", []) if d["code"] in ("W0962", "W0942")],
                [],
                good_data,
            )

            bad = """module e3_cr144_bad;
pub fn f(): i32 {
    // agni:allow(constant_boolean_condition) - detached
    // agni:allow(W0937)

    if (false) { return 1; }
    return 0;
}
fn main(): i32 { return 0; }
"""
            _, _, bad_data = self.check_src("cr144_bad", bad, config=cfg, expect_rc=1)
            self.assertTrue(any(d["code"] == "W0942" for d in bad_data.get("diagnostics", [])), bad_data)

        def test_cr145_counting_for_rejects_self_referential_stop(self):
            code = """module e3_cr145;
pub fn self_bound(): i32 {
    var acc = 0;
    for (var i = 0; i < i; i += 1) {
        acc += i;
    }
    return acc;
}
pub fn invariant_bound(n: i32): i32 {
    var acc = 0;
    for (var i = 0; i < n; i += 1) {
        acc += i;
    }
    return acc;
}
fn main(): i32 { return 0; }
"""
            _, _, data = self.check_src("cr145", code, config='[rules]\nmanual_index_loop = "off"\n')
            w920 = [d for d in data.get("diagnostics", []) if d["code"] == "W0920"]
            self.assertEqual(len(w920), 1, data)
            self.assertGreater(w920[0]["primary_span"]["start_line"], 7, w920)

        def test_cr146_counting_for_rejects_arbitrary_len_method(self):
            code = """module e3_cr146;
struct Growing { n: usize; }
fn Growing.len(): usize { return self.n; }
pub fn f(g: &Growing): usize {
    var acc: usize = 0;
    for (var i: usize = 0; i < g.len(); i += 1) {
        acc += i;
    }
    return acc;
}
fn main(): i32 { return 0; }
"""
            _, _, data = self.check_src("cr146", code, config='[rules]\nmanual_index_loop = "off"\n')
            self.assertEqual([d for d in data.get("diagnostics", []) if d["code"] == "W0920"], [], data)

        def test_cr147_counting_for_preserves_trailing_comment_with_parens(self):
            code = """module e3_cr147;
pub fn f(n: i32): i32 {
    var acc = 0;
    for (var i = 0; i < n; i += 1) // keep (parens)
    {
        acc += i;
    }
    return acc;
}
fn main(): i32 { return 0; }
"""
            _, _, data = self.check_src("cr147", code, config='[rules]\nmanual_index_loop = "off"\n')
            w920 = [d for d in data.get("diagnostics", []) if d["code"] == "W0920"]
            self.assertEqual(len(w920), 1, data)
            edited = self.apply_edits(code, w920[0])
            self.assertIn("// keep (parens)", edited)
            self.assertIn("for (i in 0..n)", edited)
            self.check_src("cr147_fixed", edited, config='[rules]\nmanual_index_loop = "off"\n')

        def test_cr148_deref_shadow_includes_inherited_and_diamond_requirements(self):
            code = """module e3_cr148;
import std::ops;
pub interface Base { fn ping(): i32; }
pub interface Left: Base {}
pub interface Right: Base {}
pub interface Child: Left, Right {}
pub struct Wrap<T: Child>: ops::Deref {
    inner: T;
}
type Wrap::Target = T;
pub fn Wrap.deref(): &T from self { return &self.inner; }
pub fn Wrap.ping(): i32 { return 1; }
fn main(): i32 { return 0; }
"""
            _, _, data = self.check_src("cr148", code)
            w936 = [d for d in data.get("diagnostics", []) if d["code"] == "W0936"]
            self.assertEqual(len(w936), 1, data)

        def test_cr149_deref_shadow_substitutes_generic_instance_args(self):
            code = """module e3_cr149;
import std::ops;
pub struct LeafA { alpha: i32; }
pub struct LeafB { beta: i32; }
pub struct Mid<T>: ops::Deref {
    inner: T;
}
type Mid::Target = T;
pub fn Mid.deref(): &T from self { return &self.inner; }
pub struct WrapA: ops::Deref {
    mid: Mid<LeafA>;
    alpha: i32;
}
type WrapA::Target = Mid<LeafA>;
pub fn WrapA.deref(): &Mid<LeafA> from self { return &self.mid; }
pub struct WrapB: ops::Deref {
    mid: Mid<LeafB>;
    alpha: i32;
}
type WrapB::Target = Mid<LeafB>;
pub fn WrapB.deref(): &Mid<LeafB> from self { return &self.mid; }
fn main(): i32 { return 0; }
"""
            _, _, data = self.check_src("cr149", code)
            w936 = [d for d in data.get("diagnostics", []) if d["code"] == "W0936"]
            self.assertEqual(len(w936), 1, data)
            self.assertIn("WrapA.alpha", w936[0]["message"], w936)

        def test_cr150_safety_comment_delimiter_classification(self):
            code = """module e3_cr150;
pub fn f(p: i32*): i32 {
    var out = 0;
    /*
    /// SAFETY(raw-rw): fake doc inside block comment
    */
    unsafe { out = *p; }
    /** SAFETY(raw-rw): fake javadoc block */
    unsafe { out = *p; }
    //// SAFETY(raw-rw): four slashes
    unsafe { out = *p; }
    /// SAFETY(raw-rw): real doc comment
    unsafe { out = *p; }
    return out;
}
fn main(): i32 { return 0; }
"""
            _, _, data = self.check_src("cr150", code)
            w932 = [d for d in data.get("diagnostics", []) if d["code"] == "W0932"]
            self.assertEqual(len(w932), 3, data)
            self.assertTrue(all(d.get("rule") == "safety.missing-tag" for d in w932), w932)

        def test_cr151_redundant_marker_removal_list_introducer_and_comments(self):
            sole = """module e3_cr151_sole;
/// Invariant: x is immutable.
pub struct Only: unsafe Share { x: i32; }
fn main(): i32 { return 0; }
"""
            _, _, sole_data = self.check_src("cr151_sole", sole)
            w930_sole = [d for d in sole_data.get("diagnostics", []) if d["code"] == "W0930"]
            self.assertEqual(len(w930_sole), 1, sole_data)
            sole_fixed = self.apply_edits(sole, w930_sole[0])
            self.assertNotIn(":", sole_fixed.splitlines()[2].split("{")[0])
            self.check_src("cr151_sole_fixed", sole_fixed)

            first = """module e3_cr151_first;
/// Invariant: x is plain.
pub struct First: unsafe Share, unsafe Transfer { x: i32; }
fn main(): i32 { return 0; }
"""
            _, _, first_data = self.check_src("cr151_first", first)
            share_first = [d for d in first_data.get("diagnostics", []) if d["code"] == "W0930" and "Share" in d["message"]]
            self.assertEqual(len(share_first), 1, first_data)
            first_fixed = self.apply_edits(first, share_first[0])
            self.check_src("cr151_first_fixed", first_fixed)

            last = """module e3_cr151_last;
/// Invariant: x is plain.
pub struct Last: unsafe Transfer, unsafe Share { x: i32; }
fn main(): i32 { return 0; }
"""
            _, _, last_data = self.check_src("cr151_last", last)
            share_last = [d for d in last_data.get("diagnostics", []) if d["code"] == "W0930" and "Share" in d["message"]]
            self.assertEqual(len(share_last), 1, last_data)
            last_fixed = self.apply_edits(last, share_last[0])
            self.check_src("cr151_last_fixed", last_fixed)

            commented = """module e3_cr151_comment;
/// Invariant: x is plain.
pub struct Keep: /* keep */ unsafe Share { x: i32; }
fn main(): i32 { return 0; }
"""
            _, _, comment_data = self.check_src("cr151_comment", commented)
            w930_comment = [d for d in comment_data.get("diagnostics", []) if d["code"] == "W0930"]
            self.assertEqual(len(w930_comment), 1, comment_data)
            self.assertEqual(w930_comment[0].get("fixes", []), [], w930_comment)

        def test_cr152_w0934_sees_generic_instance_arg(self):
            code = """module e3_cr152;
pub fn wrapped<ref F: Fn(): i32>(pair: (F, i32)): i32 {
    return pair.1;
}
pub fn in_result<ref F: Fn(): i32>(r: Result<F, i32>): i32 {
    match (move r) {
        ok(_) => { return 1; },
        err(e) => { return e; },
    }
}
fn main(): i32 { return 0; }
"""
            _, _, data = self.check_src("cr152", code)
            self.assertEqual([d for d in data.get("diagnostics", []) if d["code"] == "W0934"], [], data)

        def test_cr153_unused_import_keeps_name_after_double_dot(self):
            (self.root / "defaults.agni").write_text(
                "module defaults;\npub struct Cfg: Copy { pub x: i32; pub y: i32; }\npub const base: Cfg = Cfg { x: 1, y: 2 };\npub struct Boxed { pub other_mod: i32; }\n",
                encoding="utf-8",
                newline="\n",
            )
            (self.root / "other_mod.agni").write_text(
                "module other_mod;\npub const UNUSED_VAL: i32 = 1;\n",
                encoding="utf-8",
                newline="\n",
            )
            code = """module e3_cr153;
import defaults::Cfg;
import defaults::base;
pub fn make(): Cfg {
    return Cfg { x: 9, ..base };
}
fn main(): i32 { return make().x; }
"""
            _, _, data = self.check_src("cr153", code)
            w922 = [d for d in data.get("diagnostics", []) if d["code"] == "W0922"]
            self.assertFalse(any("base" in d["message"] for d in w922), w922)

            member = """module e3_cr153_member;
import defaults::Boxed;
import other_mod;
pub fn read(h: Boxed): i32 { return h.other_mod; }
fn main(): i32 { return 0; }
"""
            _, _, mdata = self.check_src("cr153_member", member)
            mw922 = [d for d in mdata.get("diagnostics", []) if d["code"] == "W0922"]
            self.assertTrue(any("other_mod" in d["message"] for d in mw922), mw922)

        def test_cr154_lending_fn_bound_excludes_fnonce(self):
            code = """module e3_cr154;
pub fn lend<F: Fn(): &i32 from self>(f: F): i32 {
    return *f();
}
pub fn plain<F: Fn(): i32>(f: F): i32 {
    return f();
}
fn main(): i32 { return 0; }
"""
            _, _, data = self.check_src("cr154", code)
            w934 = [d for d in data.get("diagnostics", []) if d["code"] == "W0934"]
            self.assertFalse(any("FnOnce" in d["message"] and d["primary_span"]["start_line"] == 2 for d in w934), w934)
            plain_hits = [d for d in w934 if "FnOnce" in d["message"] and d["primary_span"]["start_line"] == 5]
            self.assertEqual(len(plain_hits), 1, w934)
            self.check_src("cr154_fixed", self.apply_edits(code, plain_hits[0]))

        def test_cr155_redundant_ref_skips_wrapped_callable(self):
            code = """module e3_cr155;
pub fn tup<ref F: Fn(): i32>(pair: (F, i32)): i32 {
    return pair.1;
}
pub fn res<ref F: Fn(): i32>(r: Result<F, i32>): i32 {
    match (move r) {
        ok(_) => { return 1; },
        err(e) => { return e; },
    }
}
pub fn simple<ref F: Fn(): i32>(f: F): i32 {
    return f();
}
fn main(): i32 { return 0; }
"""
            _, _, data = self.check_src("cr155", code)
            w935 = [d for d in data.get("diagnostics", []) if d["code"] == "W0935"]
            self.assertEqual(len(w935), 1, w935)
            self.assertEqual(w935[0]["primary_span"]["start_line"], 11, w935)
            self.check_src("cr155_fixed", self.apply_edits(code, w935[0]))

    return [("LintPacketE3Tests", LintPacketE3Tests)]


for _factory in (
    _section_safety_lint,
    _section_lint_and_fix,
    _section_discard_lint,
    _section_from_lint,
    _section_lint_idioms,
    _section_lint_restrictions,
    _section_project_policy,
    _section_first_party,
    _section_first_party_audit,
    _section_lint_packet_e3,
):
    for _pub_name, _cls in _factory():
        _cls.__name__ = _pub_name
        _cls.__qualname__ = _pub_name
        globals()[_pub_name] = _cls

def list_safety_lint_cases():
    """Enumerate logical unittest cases and stdlib safety-lint (file, target) matrix."""
    import json as _json
    std_dir = REPO_ROOT / "stdlib" / "std"
    targets = ("windows-x64", "linux-x64", "macos-arm64")
    check_files = []
    for path in sorted(std_dir.rglob("*.agni")):
        rel = path.relative_to(std_dir).as_posix()
        if rel == "result.agni":
            continue
        text = path.read_text(encoding="utf-8")
        if path.parent == std_dir or "unsafe" in text:
            check_files.append(rel)
    cases = []
    cls = globals().get("SafetyLintTests")
    if cls is not None:
        for method in sorted(n for n in dir(cls) if n.startswith("test_") and callable(getattr(cls, n))):
            cases.append({"id": f"safety-lint::SafetyLintTests::{method}", "kind": "unittest", "method": method})
    for rel in check_files:
        for target in targets:
            cases.append({
                "id": f"safety-lint::std-gate::{rel}::{target}",
                "kind": "std_target_check",
                "file": f"stdlib/std/{rel}",
                "target": target,
            })
    return {
        "schema": "agni-case-inventory/1",
        "suite": "safety-lint",
        "targets": list(targets),
        "std_file_count": len(check_files),
        "cases": cases,
    }


if "--list-cases" in sys.argv[1:]:
    import json as _json
    print(_json.dumps(list_safety_lint_cases(), indent=2, sort_keys=True))
    sys.exit(0)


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
