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


ROOT = Path(__file__).resolve().parents[1]


def _default_compiler() -> Path:
    exe = "agni.exe" if os.name == "nt" else "agni"
    for build_dir in ("build-release", "build", "build-debug"):
        candidate = ROOT / build_dir / exe
        if candidate.is_file():
            return candidate.resolve()
    return (ROOT / "build-release" / exe).resolve()


COMPILER = _default_compiler()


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
        src.write_text(source, encoding="utf-8")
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
                cache_dir = str(self.root / f"std-gate-{threading.get_ident()}")
                tls.cache_dir = cache_dir
            env = dict(self.env, AGNI_STD_SAFETY_LINT="1", AGNI_STD_CACHE=cache_dir)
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


if __name__ == "__main__":
    if "--list-cases" in sys.argv[1:]:
        print(json.dumps(list_safety_lint_cases(), indent=2, sort_keys=True))
        sys.exit(0)
    if len(sys.argv) > 1:
        COMPILER = Path(sys.argv.pop(1)).resolve()
    unittest.main()
