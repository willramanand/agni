"""Kiln Batch 3 borrow regression tests: FR-226, FR-170, FR-221, FR-220, FR-273."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
STD_ROOT = ROOT / "stdlib"


def _resolve_compiler() -> Path:
    if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
        candidate = Path(sys.argv.pop(1)).resolve(strict=True)
        if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
            sys.argv.pop(1)
        return candidate
    for build_dir in ("build-release", "build", "build-debug"):
        exe = "agni.exe" if os.name == "nt" else "agni"
        candidate = ROOT / build_dir / exe
        if candidate.is_file():
            return candidate.resolve()
    raise RuntimeError("agni executable not found")


COMPILER = _resolve_compiler()


class KilnBatch3BorrowsTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="kiln-b3-borrows-")
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)
        self.env = dict(
            os.environ,
            AGNI_STD_CACHE=str(self.root / "std-cache"),
            AGNI_INTERNAL_SINK_CHECK="",
            AGNI_INTERNAL_BORROW_SMALL="",
        )
        self.env.pop("AGNI_DAEMON", None)

    def invoke(self, *args):
        return subprocess.run(
            [str(COMPILER), *args],
            cwd=self.root,
            env=self.env,
            capture_output=True,
            text=True,
            timeout=120,
        )

    def check_ok(self, name: str, source: str):
        src = self.root / f"{name}.agni"
        src.write_text(source, encoding="utf-8")
        res = self.invoke("check", str(src), "--std-root", str(STD_ROOT), "--format", "json")
        self.assertEqual(res.returncode, 0, f"{name} failed check:\n{res.stdout}\n{res.stderr}")
        payload = json.loads(res.stdout)
        self.assertEqual(payload.get("diagnostics", []), [], f"{name} emitted diagnostics: {payload}")

    def run_ok(self, name: str, source: str, expected_exit: int = 0):
        src = self.root / f"{name}.agni"
        src.write_text(source, encoding="utf-8")
        res = self.invoke("run", str(src), "--std-root", str(STD_ROOT))
        self.assertEqual(
            res.returncode,
            expected_exit,
            f"{name} expected exit {expected_exit}, got {res.returncode}:\n{res.stdout}\n{res.stderr}",
        )

    def check_reject(self, name: str, source: str, code: str, needle: str = ""):
        src = self.root / f"{name}.agni"
        src.write_text(source, encoding="utf-8")
        res = self.invoke("check", str(src), "--std-root", str(STD_ROOT), "--format", "json")
        self.assertNotEqual(res.returncode, 0, f"{name} unexpectedly passed check")
        payload = json.loads(res.stdout)
        diags = payload.get("diagnostics", [])
        self.assertTrue(diags, f"{name} emitted no diagnostics:\n{res.stdout}\n{res.stderr}")
        matched = [d for d in diags if d.get("code") == code and (not needle or needle in d.get("message", ""))]
        self.assertTrue(matched, f"{name} expected {code} containing {needle!r}, got: {diags}")

    # Item 5: FR-226
    def test_fr226_result_temp_is_ok_is_err_void_and_value(self):
        self.run_ok(
            "fr226_ok",
            """module main;

import std::result;

enum Problem {
    broken,
}

fn work(fails_now: bool): Result<void, Problem> {
    if (fails_now) {
        return err(.broken);
    }
    return ok();
}

fn value_work(fails_now: bool): Result<u32, Problem> {
    if (fails_now) {
        return err(.broken);
    }
    return ok(42);
}

fn main() {
    assert(work(false).is_ok());
    assert(work(true).is_err());
    assert(value_work(false).is_ok());
    assert(value_work(true).is_err());
}
""",
        )

    def test_fr226_bare_result_still_e0301(self):
        self.check_reject(
            "fr226_bare_stmt",
            """module main;

import std::result;

enum Problem {
    broken,
}

fn work(): Result<void, Problem> {
    return ok();
}

fn main() {
    work();
}
""",
            "E0301",
        )

    def test_fr226_named_local_is_ok_still_requires_handling(self):
        self.check_reject(
            "fr226_local_unhandled",
            """module main;

import std::result;

enum Problem {
    broken,
}

fn work(): Result<void, Problem> {
    return ok();
}

fn main() {
    let r = work();
    assert(r.is_ok());
}
""",
            "E0301",
        )

    def test_fr226_linear_result_temp_is_ok_rejected(self):
        self.check_reject(
            "fr226_linear_temp",
            """module main;

import std::result;

linear struct Token {
    id: u32;
}

enum Problem {
    broken,
}

fn make_token(): Result<Token, Problem> {
    return ok(Token { id: 1 });
}

fn main() {
    assert(make_token().is_ok());
}
""",
            "E0126",
        )

    def test_fr226_nested_result_temp_is_ok_rejected(self):
        self.check_reject(
            "fr226_nested_temp",
            """module main;

import std::result;

enum Problem {
    broken,
}

struct Wrap {
    inner: Result<u32, Problem>;
}

fn make_nested(): Result<Wrap, Problem> {
    return ok(Wrap { inner: ok(1) });
}

fn main() {
    assert(make_nested().is_ok());
}
""",
            "E0301",
        )

    # Item 8: FR-170
    def test_fr170_rule_by_reference(self):
        self.run_ok(
            "fr170_repro",
            """module main;

fn each<T: Copy, F: FnMut(u32): T>(rule: &mut F, out: SliceMut<T>) {
    for (at in 0..out.len()) {
        out[at] = rule(1);
    }
}

fn main() {
    var sum: u32 = 0;
    var rule = fn(value: u32): u32 {
        sum += value;
        return sum;
    };
    var out: u32[4] = [0; 4];
    each(&mut rule, out[..]);
    assert(out[3] == 4);
}
""",
        )

    # Item 9: FR-221
    def test_fr221_borrow_of_static_array(self):
        self.run_ok(
            "fr221_repro",
            """module main;

pub struct Item: Copy {
    pub number: u32;
    pub is_last: bool;
}

static ITEMS: Item[1] = [Item { number: 1, is_last: true }];

pub fn items(): Slice<Item> {
    return &ITEMS;
}

fn main() {
    let slice = items();
    assert(slice.len() == 1);
    assert(slice[0].number == 1);
    assert(slice[0].is_last);
}
""",
        )

    def test_fr221_mutable_global_rejected(self):
        self.check_reject(
            "fr221_mut_global",
            """module main;

pub struct Item: Copy {
    pub number: u32;
}

var ITEMS: Item[1] = [Item { number: 1 }];

pub fn items(): Slice<Item> {
    return &ITEMS;
}

fn main() {}
""",
            "E0901",
        )

    def test_fr221_thread_local_static_rejected(self):
        self.check_reject(
            "fr221_tls_static",
            """module main;

pub struct Item: Copy {
    pub number: u32;
}

thread_local static ITEMS: Item[1] = [Item { number: 1 }];

pub fn items(): Slice<Item> {
    return &ITEMS;
}

fn main() {}
""",
            "E0204",
        )

    # Item 10: FR-220 local field projection
    def test_fr220_local_struct_field_store_pass(self):
        self.check_ok(
            "fr220_local_field",
            """module main;

import std::memory::AllocRef;
import std::memory::arena::Arena;
import std::memory::arena::ArenaList;

ref struct Graph {
    passes: ArenaList<&u32>;
}

ref struct Scene {
    graph: Graph;
}

fn main() {
    let arena = Arena::new(AllocRef::heap());
    var scene = Scene { graph: Graph { passes: ArenaList<&u32>::new(&arena) } };
    let token: u32 = 7;
    scene.graph.passes.push(&token);
}
""",
        )

    def test_fr220_borrowed_param_field_store_still_rejected(self):
        self.check_reject(
            "fr220_param_field",
            """module main;

import std::memory::AllocRef;
import std::memory::arena::Arena;
import std::memory::arena::ArenaList;

ref struct Graph {
    passes: ArenaList<&u32>;
}

ref struct Scene {
    graph: Graph;
}

fn add(scene: &mut Scene, token: &u32) {
    scene.graph.passes.push(token);
}

fn main() {}
""",
            "E0204",
        )

    # Item 16: FR-273
    def test_fr273_option_expect_and_unwrap_or_on_borrowed_value(self):
        self.run_ok(
            "fr273_option_borrow",
            """module main;

import std::collection::hash_map::Map;
import std::option;

fn main() {
    var map = Map<u32, u32>::new();
    let prev = map.insert(7, 42);
    assert(prev == null);
    let key: u32 = 7;
    let missing_key: u32 = 9;
    let found: &u32 = map.get(&key).expect("missing");
    assert(*found == 42);
    let fallback: u32 = 99;
    let chosen: &u32 = map.get(&missing_key).unwrap_or(&fallback);
    assert(*chosen == 99);
}
""",
        )


if __name__ == "__main__":
    unittest.main()
