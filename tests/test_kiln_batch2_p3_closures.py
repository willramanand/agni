"""Kiln Batch 2 Item 8 (FR-46): disjoint-field closure capture regression tests."""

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


class KilnBatch2DisjointClosureCaptureTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="fr46-")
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

    def build_and_run(self, name: str, source: str, expected_exit: int = 0):
        src = self.root / f"{name}.agni"
        exe = self.root / (f"{name}.exe" if os.name == "nt" else name)
        src.write_text(source, encoding="utf-8")
        res = self.invoke("build", str(src), "-o", str(exe), "--cache-root", str(self.root / "cache"))
        self.assertEqual(res.returncode, 0, (name, res.stdout, res.stderr))
        run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
        self.assertEqual(run.returncode, expected_exit, (name, run.stdout, run.stderr))
        return run

    def check_reject(self, name: str, source: str, expected_codes):
        src = self.root / f"{name}.agni"
        src.write_text(source, encoding="utf-8")
        res = self.invoke(
            "check", "-j", "1", str(src), "--format", "json", "--cache-root", str(self.root / "cache")
        )
        self.assertNotEqual(res.returncode, 0, (name, res.stdout, res.stderr))
        report = json.loads(res.stdout)
        codes = [d["code"] for d in report["diagnostics"] if d["severity"] == "error"]
        self.assertTrue(any(c in expected_codes for c in codes), (name, expected_codes, report))
        return codes, report

    def test_fr46_repro_owned_and_through_reference(self):
        source = """module main;

struct List {
    items: u32;
}

struct Pair {
    a: List;
    b: List;
}

fn List.each<F: FnMut(u32): void>(body: F) {
    var call = move body;
    call(self.items);
}

mut fn List.push(value: u32) {
    self.items += value;
}

fn owned(): u32 {
    var pair: Pair = { a: { items: 10 }, b: { items: 2 } };
    pair.a.each(
        fn(value: u32) {
            pair.b.push(value);
        }
    );
    return pair.b.items;
}

fn through_reference(pair: &mut Pair) {
    pair.a.each(
        fn(value: u32) {
            pair.b.push(value);
        }
    );
}

fn main(): i32 {
    let r1 = owned();
    var p: Pair = { a: { items: 20 }, b: { items: 3 } };
    through_reference(&mut p);
    if (r1 != 12) {
        return 1;
    }
    if (p.b.items != 23) {
        return 2;
    }
    return 0;
}
"""
        self.build_and_run("fr46_repro", source, 0)

    def test_deep_nested_disjoint_fields(self):
        source = """module main;

struct Cell {
    x: u32;
    y: u32;
}

struct Branch {
    x: Cell;
    y: Cell;
}

struct World {
    a: Branch;
    b: Branch;
}

fn Cell.visit<F: FnMut(u32): void>(body: F) {
    var call = move body;
    call(self.x + self.y);
}

mut fn Cell.add(v: u32) {
    self.x += v;
}

fn main(): i32 {
    var world: World = {
        a: { x: { x: 3, y: 4 }, y: { x: 0, y: 0 } },
        b: { x: { x: 0, y: 0 }, y: { x: 5, y: 0 } },
    };
    world.a.x.visit(fn(v: u32) {
        world.b.y.add(v);
    });
    if (world.b.y.x != 12) {
        return 1;
    }
    return 0;
}
"""
        self.build_and_run("fr46_deep_nested", source, 0)

    def test_two_disjoint_fields_captured_together(self):
        source = """module main;

struct List {
    items: u32;
}

struct Triple {
    a: List;
    b: List;
    c: List;
}

fn List.each<F: FnMut(u32): void>(body: F) {
    var call = move body;
    call(self.items);
}

mut fn List.push(v: u32) {
    self.items += v;
}

fn main(): i32 {
    var t: Triple = { a: { items: 4 }, b: { items: 1 }, c: { items: 2 } };
    t.a.each(fn(v: u32) {
        t.b.push(v);
        t.c.push(v * 2);
    });
    if (t.b.items != 5) {
        return 1;
    }
    if (t.c.items != 10) {
        return 2;
    }
    return 0;
}
"""
        self.build_and_run("fr46_two_disjoint", source, 0)

    def test_overlapping_field_and_subfield_collapse(self):
        source = """module main;

struct List {
    items: u32;
}

struct Pair {
    a: List;
    b: List;
}

fn List.each<F: FnMut(u32): void>(body: F) {
    var call = move body;
    call(self.items);
}

mut fn List.push(v: u32) {
    self.items += v;
}

fn main(): i32 {
    var pair: Pair = { a: { items: 5 }, b: { items: 1 } };
    pair.a.each(fn(v: u32) {
        pair.b.push(v);
        pair.b.items += 2;
    });
    if (pair.b.items != 8) {
        return 1;
    }
    return 0;
}
"""
        self.build_and_run("fr46_overlapping", source, 0)

    def test_readonly_and_mutable_field_write_captures(self):
        source = """module main;

struct List {
    items: u32;
}

struct Triple {
    a: List;
    b: List;
    c: List;
}

fn List.each<F: FnMut(u32): void>(body: F) {
    var call = move body;
    call(self.items);
}

fn read_only(pair: &Triple): u32 {
    var acc: u32 = 0;
    pair.a.each(fn(v: u32) {
        acc += v + pair.b.items;
    });
    return acc;
}

fn main(): i32 {
    var t: Triple = { a: { items: 7 }, b: { items: 3 }, c: { items: 1 } };
    let sum = read_only(&t);
    t.a.each(fn(v: u32) {
        t.c.items += v + t.b.items;
    });
    if (sum != 10) {
        return 1;
    }
    if (t.c.items != 11) {
        return 2;
    }
    return 0;
}
"""
        self.build_and_run("fr46_readonly_and_write", source, 0)

    def test_nested_closure_disjoint_field_capture(self):
        source = """module main;

struct List {
    items: u32;
}

struct Pair {
    a: List;
    b: List;
}

fn List.each<F: FnMut(u32): void>(body: F) {
    var call = move body;
    call(self.items);
}

mut fn List.push(v: u32) {
    self.items += v;
}

fn main(): i32 {
    var pair: Pair = { a: { items: 6 }, b: { items: 4 } };
    pair.a.each(fn(v: u32) {
        var inner = fn(w: u32) {
            pair.b.push(v + w);
        };
        inner(5);
    });
    if (pair.b.items != 15) {
        return 1;
    }
    return 0;
}
"""
        self.build_and_run("fr46_nested_closure", source, 0)

    def test_conflicting_same_field_still_rejected_e0202(self):
        source = """module main;

struct List {
    items: u32;
}

struct Pair {
    a: List;
    b: List;
}

fn List.each<F: FnMut(u32): void>(body: F) {
    var call = move body;
    call(self.items);
}

mut fn List.push(value: u32) {
    self.items += value;
}

fn main() {
    var pair: Pair = { a: { items: 1 }, b: { items: 2 } };
    pair.a.each(
        fn(value: u32) {
            pair.a.push(value);
        }
    );
}
"""
        self.check_reject("fr46_conflict_e0202", source, {"E0202"})

    def test_packed_struct_falls_back_safely(self):
        source = """module main;

@layout::packed
struct Packed {
    a: u8;
    b: u32;
}

fn apply<F: Fn(): u32>(f: F): u32 {
    return f();
}

fn main(): i32 {
    let p: Packed = { a: 1, b: 9 };
    let v = apply(fn(): u32 {
        return p.b;
    });
    if (v != 9) {
        return 1;
    }
    return 0;
}
"""
        self.build_and_run("fr46_packed_fallback", source, 0)


if __name__ == "__main__":
    unittest.main()
