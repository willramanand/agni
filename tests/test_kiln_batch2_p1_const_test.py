"""Regression tests for Kiln Batch 2 items 2 (FR-33) and 3 (FR-25)."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


def _default_compiler() -> Path:
    exe = "agni.exe" if os.name == "nt" else "agni"
    for build_dir in ("build", "build-release", "build-debug"):
        candidate = ROOT / build_dir / exe
        if candidate.is_file():
            return candidate.resolve()
    return (ROOT / "build-release" / exe).resolve()


if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
    COMPILER = Path(sys.argv.pop(1)).resolve()
else:
    COMPILER = _default_compiler()


FR33_BASE = """module main;

import std::meta;

interface Holder {
    type Item;
}

struct Box<T: Owned>: Holder {
    value: T;
}

type Box::Item = T;

struct Pair {
    pub first: Box<u32>;
    pub second: Box<__SECOND__>;
}

const fn repeats<Q: meta::Record>(): bool {
    var count: usize = 0;
    const for <F: Holder>(_other in meta::fields<Q>()) {
        const for (field in meta::fields<Q>()) {
            if (field.is<Box<F::Item>>()) {
                count += 1;
            }
        }
    }
    return count > 2;
}

fn check<Q: meta::Record>() {
    static_assert(!repeats<Q>(), "a type is repeated");
}

fn main() {
    check<Pair>();
    assert(__EXPECT_REPEATS__);
}
"""


class KilnBatch2P1ConstTestTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="kiln-batch2-p1-")
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)
        self.env = dict(
            os.environ,
            AGNI_STD_CACHE=str(self.root / "std-cache"),
            AGNI_INTERNAL_SINK_CHECK="",
            AGNI_INTERNAL_BORROW_SMALL="",
        )
        self.env.pop("AGNI_DAEMON", None)

    def invoke(self, *args, cwd: Path | None = None):
        return subprocess.run(
            [str(COMPILER), *args],
            cwd=cwd or self.root,
            env=self.env,
            capture_output=True,
            text=True,
            timeout=120,
        )

    def build_and_run(self, name: str, source: str, expected_exit: int = 0):
        src = self.root / f"{name}.agni"
        exe = self.root / (f"{name}.exe" if os.name == "nt" else name)
        src.write_text(source, encoding="utf-8")
        res = self.invoke(
            "build", str(src), "-o", str(exe), "--cache-root", str(self.root / "cache")
        )
        self.assertEqual(res.returncode, 0, (name, res.stdout, res.stderr))
        run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
        self.assertEqual(run.returncode, expected_exit, (name, run.stdout, run.stderr))
        return res, run

    def check_reject(self, name: str, source: str, expected_code: str, expected_text: str = ""):
        src = self.root / f"{name}.agni"
        src.write_text(source, encoding="utf-8")
        res = self.invoke(
            "check", "-j", "1", str(src), "--format", "json", "--cache-root", str(self.root / "cache")
        )
        self.assertNotEqual(res.returncode, 0, (name, res.stdout, res.stderr))
        report = json.loads(res.stdout)
        matching = [
            d
            for d in report["diagnostics"]
            if d["severity"] == "error" and d["code"] == expected_code
        ]
        self.assertTrue(matching, (name, expected_code, report))
        if expected_text:
            self.assertTrue(
                any(expected_text in d["message"] for d in matching),
                (name, expected_text, matching),
            )
        return report

    def _write_pkg(self, name: str, files: dict[str, str], deps: dict[str, Path] | None = None) -> Path:
        pkg = self.root / name
        (pkg / "src").mkdir(parents=True, exist_ok=True)
        toml = f'[package]\nname = "{name}"\nversion = "0.1.0"\n'
        if deps:
            toml += "\n[dependencies]\n"
            for dep_name, dep_path in deps.items():
                rel = os.path.relpath(dep_path, pkg).replace("\\", "/")
                toml += f'{dep_name} = {{ path = "{rel}" }}\n'
        (pkg / "agni.toml").write_text(toml, encoding="utf-8")
        for rel_path, content in files.items():
            full = pkg / rel_path
            full.parent.mkdir(parents=True, exist_ok=True)
            full.write_text(content, encoding="utf-8")
        return pkg

    def test_fr33_const_associated_type_duplicate_rejected(self):
        source = FR33_BASE.replace("__SECOND__", "u32").replace("__EXPECT_REPEATS__", "repeats<Pair>()")
        self.check_reject("fr33_dup", source, "E0835", "a type is repeated")

    def test_fr33_const_associated_type_distinct_passes(self):
        source = FR33_BASE.replace("__SECOND__", "i32").replace("__EXPECT_REPEATS__", "!repeats<Pair>()")
        self.build_and_run("fr33_distinct", source, expected_exit=0)

    def test_fr33_const_associated_type_direct_projection(self):
        source = """module main;

import std::meta;

interface Holder {
    type Item;
}

struct Box<T: Owned>: Holder {
    value: T;
}

type Box::Item = T;

struct Pair {
    pub first: Box<u32>;
    pub second: u32;
}

const fn has_item_match<Q: meta::Record>(): bool {
    const for <F: Holder>(_other in meta::fields<Q>()) {
        const for (field in meta::fields<Q>()) {
            if (field.is<F::Item>()) {
                return true;
            }
        }
    }
    return false;
}

fn check<Q: meta::Record>() {
    static_assert(!has_item_match<Q>(), "matched F::Item");
}

fn main() {
    check<Pair>();
}
"""
        self.check_reject("fr33_direct_proj", source, "E0835", "matched F::Item")

    def test_fr33_cross_package_private_fields(self):
        def make_mod(name: str, second: str, expose_all: bool) -> str:
            attr = '@meta::fields("all")\n' if expose_all else ""
            return f"""module {name};

import std::meta;

pub interface Holder {{
    type Item;
}}

pub struct Box<T: Owned>: Holder {{
    value: T;
}}

type Box::Item = T;

{attr}pub struct Pair {{
    first: Box<u32>;
    second: Box<{second}>;
}}

pub const fn repeats<Q: meta::Record>(): bool {{
    var count: usize = 0;
    const for <F: Holder>(_other in meta::fields<Q>()) {{
        const for (field in meta::fields<Q>()) {{
            if (field.is<Box<F::Item>>()) {{
                count += 1;
            }}
        }}
    }}
    return count > 2;
}}
"""

        # Helper defined inside dep module sees private fields of dep::Pair in both
        # const eval and runtime even without @meta::fields("all").
        dep_dup = self._write_pkg("dep_dup", {"src/lib.agni": make_mod("dep_dup", "u32", False)})
        app_dup = self._write_pkg(
            "app_dup",
            {
                "src/main.agni": """module main;
import std::meta;
import dep_dup;

fn check<Q: meta::Record>() {
    static_assert(!dep_dup::repeats<Q>(), "a type is repeated");
}

fn main() {
    check<dep_dup::Pair>();
}
"""
            },
            deps={"dep_dup": dep_dup},
        )
        fetch_dup = self.invoke("fetch", "--manifest-path", str(app_dup / "agni.toml"), "--offline")
        self.assertEqual(fetch_dup.returncode, 0, (fetch_dup.stdout, fetch_dup.stderr))
        res_dup = self.invoke("check", "--manifest-path", str(app_dup / "agni.toml"), "--offline", "--format", "json")
        self.assertNotEqual(res_dup.returncode, 0, (res_dup.stdout, res_dup.stderr))
        self.assertIn("a type is repeated", res_dup.stdout + res_dup.stderr)

        dep_ok = self._write_pkg("dep_ok", {"src/lib.agni": make_mod("dep_ok", "i32", False)})
        app_ok = self._write_pkg(
            "app_ok",
            {
                "src/main.agni": """module main;
import std::meta;
import dep_ok;

fn check<Q: meta::Record>() {
    static_assert(!dep_ok::repeats<Q>(), "a type is repeated");
}

fn main() {
    check<dep_ok::Pair>();
    assert(!dep_ok::repeats<dep_ok::Pair>());
}
"""
            },
            deps={"dep_ok": dep_ok},
        )
        fetch_ok = self.invoke("fetch", "--manifest-path", str(app_ok / "agni.toml"), "--offline")
        self.assertEqual(fetch_ok.returncode, 0, (fetch_ok.stdout, fetch_ok.stderr))
        res_ok = self.invoke("run", "--manifest-path", str(app_ok / "agni.toml"), "--offline")
        self.assertEqual(res_ok.returncode, 0, (res_ok.stdout, res_ok.stderr))

        # External module iterating dep::Pair without @meta::fields("all") sees 0 hidden fields
        # (matching runtime), while @meta::fields("all") exposes them to external callers too.
        app_ext_hidden = self._write_pkg(
            "app_ext_hidden",
            {
                "src/main.agni": """module main;
import std::meta;
import dep_dup;

const fn ext_repeats<Q: meta::Record>(): bool {
    var count: usize = 0;
    const for <F: dep_dup::Holder>(_other in meta::fields<Q>()) {
        const for (field in meta::fields<Q>()) {
            if (field.is<dep_dup::Box<F::Item>>()) {
                count += 1;
            }
        }
    }
    return count > 2;
}

fn check<Q: meta::Record>() {
    static_assert(!ext_repeats<Q>(), "a type is repeated");
}

fn main() {
    check<dep_dup::Pair>();
    assert(!ext_repeats<dep_dup::Pair>());
}
"""
            },
            deps={"dep_dup": dep_dup},
        )
        fetch_ext_hidden = self.invoke("fetch", "--manifest-path", str(app_ext_hidden / "agni.toml"), "--offline")
        self.assertEqual(fetch_ext_hidden.returncode, 0, (fetch_ext_hidden.stdout, fetch_ext_hidden.stderr))
        res_ext_hidden = self.invoke("run", "--manifest-path", str(app_ext_hidden / "agni.toml"), "--offline")
        self.assertEqual(res_ext_hidden.returncode, 0, (res_ext_hidden.stdout, res_ext_hidden.stderr))

        dep_all = self._write_pkg("dep_all", {"src/lib.agni": make_mod("dep_all", "u32", True)})
        app_ext_all = self._write_pkg(
            "app_ext_all",
            {
                "src/main.agni": """module main;
import std::meta;
import dep_all;

const fn ext_repeats<Q: meta::Record>(): bool {
    var count: usize = 0;
    const for <F: dep_all::Holder>(_other in meta::fields<Q>()) {
        const for (field in meta::fields<Q>()) {
            if (field.is<dep_all::Box<F::Item>>()) {
                count += 1;
            }
        }
    }
    return count > 2;
}

fn check<Q: meta::Record>() {
    static_assert(!ext_repeats<Q>(), "a type is repeated");
}

fn main() {
    check<dep_all::Pair>();
}
"""
            },
            deps={"dep_all": dep_all},
        )
        fetch_ext_all = self.invoke("fetch", "--manifest-path", str(app_ext_all / "agni.toml"), "--offline")
        self.assertEqual(fetch_ext_all.returncode, 0, (fetch_ext_all.stdout, fetch_ext_all.stderr))
        res_ext_all = self.invoke(
            "check", "--manifest-path", str(app_ext_all / "agni.toml"), "--offline", "--format", "json"
        )
        self.assertNotEqual(res_ext_all.returncode, 0, (res_ext_all.stdout, res_ext_all.stderr))
        self.assertIn("a type is repeated", res_ext_all.stdout + res_ext_all.stderr)

    def test_fr25_inline_test_excluded_in_non_test_builds(self):
        lib = self._write_pkg(
            "lib",
            {
                "src/lib.agni": """module lib;

pub fn one(): i32 {
    return 1;
}

@build::test
fn helper(): i32 {
    return 1;
}

test "one" {
    assert(one() == helper());
}

@build::test
test "explicit" {
    assert(helper() == 1);
}
"""
            },
        )
        app = self._write_pkg(
            "app",
            {
                "src/main.agni": """module main;
import lib;

fn main(): i32 {
    return lib::one() - 1;
}
"""
            },
            deps={"lib": lib},
        )

        # Library `check` and `build` pass (inline `test` blocks excluded).
        lib_check = self.invoke("check", "--manifest-path", str(lib / "agni.toml"), "--offline")
        self.assertEqual(lib_check.returncode, 0, (lib_check.stdout, lib_check.stderr))

        lib_build = self.invoke("build", "--manifest-path", str(lib / "agni.toml"), "--offline")
        self.assertEqual(lib_build.returncode, 0, (lib_build.stdout, lib_build.stderr))

        # Dependent package `check` passes.
        app_fetch = self.invoke("fetch", "--manifest-path", str(app / "agni.toml"), "--offline")
        self.assertEqual(app_fetch.returncode, 0, (app_fetch.stdout, app_fetch.stderr))
        app_check = self.invoke("check", "--manifest-path", str(app / "agni.toml"), "--offline")
        self.assertEqual(app_check.returncode, 0, (app_check.stdout, app_check.stderr))

        # Library `test` includes and runs both `test "one"` and `@build::test test "explicit"`.
        lib_test = self.invoke("test", "--manifest-path", str(lib / "agni.toml"), "--offline", "--format", "json")
        self.assertEqual(lib_test.returncode, 0, (lib_test.stdout, lib_test.stderr))
        report = json.loads(lib_test.stdout)
        names = {tc["name"] for tc in report.get("test_cases", [])}
        self.assertEqual(names, {"one", "explicit"}, report)

        # Intentional error inside inline `test` still fails `agni test` and `agni check --test`,
        # while plain `agni check` excludes it.
        (lib / "src/lib.agni").write_text(
            """module lib;

pub fn one(): i32 {
    return 1;
}

@build::test
fn helper(): i32 {
    return 1;
}

test "one" {
    assert(one() == missing_fn());
}
""",
            encoding="utf-8",
        )
        lib_check_ok = self.invoke("check", "--manifest-path", str(lib / "agni.toml"), "--offline")
        self.assertEqual(lib_check_ok.returncode, 0, (lib_check_ok.stdout, lib_check_ok.stderr))

        lib_test_fail = self.invoke("test", "--manifest-path", str(lib / "agni.toml"), "--offline")
        self.assertNotEqual(lib_test_fail.returncode, 0, (lib_test_fail.stdout, lib_test_fail.stderr))


if __name__ == "__main__":
    unittest.main()
