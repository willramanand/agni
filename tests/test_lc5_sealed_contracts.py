"""LC5 Part 1 tests: Unique<T>, Region, StableList, and container migrations."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def _default_compiler() -> Path:
    if len(sys.argv) > 1 and sys.argv[1] and not sys.argv[1].startswith("-"):
        return Path(sys.argv[1]).resolve()
    exe = "agnic.exe" if os.name == "nt" else "agnic"
    for build_dir in ("build-release", "build", "build-debug"):
        candidate = ROOT / build_dir / exe
        if candidate.is_file():
            return candidate.resolve()
    return (ROOT / "build-release" / exe).resolve()


COMPILER = _default_compiler()


class Lc5SealedContractsTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="lc5-")
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)
        self.env = dict(
            os.environ,
            AGNI_DAEMON="off",
            AGNI_STD_CACHE=str(self.root / "std-cache"),
            CRUX_INTERNAL_SINK_CHECK="",
            CRUX_INTERNAL_BORROW_SMALL="",
        )

    def invoke(self, *args):
        return subprocess.run(
            [str(COMPILER), *args],
            cwd=self.root,
            env=self.env,
            capture_output=True,
            text=True,
            timeout=120,
        )

    def check_reject(self, name: str, source: str, expected_codes: list[str], extra_substr: str = ""):
        src = self.root / f"{name}.agni"
        src.write_text(source, encoding="utf-8")
        res = self.invoke(
            "check", "-j", "1", str(src), "--format", "json", "--cache-root", str(self.root / "cache")
        )
        self.assertNotEqual(res.returncode, 0, (name, res.stdout, res.stderr))
        report = json.loads(res.stdout)
        codes = [d["code"] for d in report["diagnostics"] if d["severity"] == "error"]
        self.assertTrue(any(c in expected_codes for c in codes), (name, expected_codes, codes, report))
        if extra_substr:
            joined = " ".join(d["message"] for d in report["diagnostics"])
            self.assertIn(extra_substr, joined, (name, report))
        return report

    def build_and_run(self, name: str, source: str, expected_exit: int = 42):
        src = self.root / f"{name}.agni"
        exe = self.root / (f"{name}.exe" if os.name == "nt" else name)
        src.write_text(source, encoding="utf-8")
        res = self.invoke("build", str(src), "-o", str(exe), "--cache-root", str(self.root / "cache"))
        self.assertEqual(res.returncode, 0, (name, res.stdout, res.stderr))
        run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
        self.assertEqual(run.returncode, expected_exit, (name, run.stdout, run.stderr))
        return run

    def test_unique_runtime_ops_and_thread_handoff(self):
        src = """module main;
import std::memory;
import std::memory::Unique;
import std::thread;

fn check_share<T: Share>(_x: &T) {}
fn check_transfer<T: Transfer>(_x: T) {}

linear struct Token {
    v: i32;
}

fn Token.consume(self: Self): i32 {
    return self.v;
}

fn main(): i32 {
    let layout = memory::Layout.of<i32>();
    let heap = memory::Heap {};
    let block = match heap.alloc(layout) {
        ok(p) => p,
        err(_) => { return 1; }
    };
    unsafe {
        let p = memory::transmute<i32*>(block);
        p.write(10);
        var u = Unique<i32>.new_unchecked(p);
        if (*u.as_ptr() != 10) { return 2; }
        *u.as_mut_ptr() = 21;

        check_share(&u);
        let u_ptr = (move u).into_raw();
        let u2 = Unique<i32>.new_unchecked(u_ptr);
        let h = thread::start(fn [move u2](): i32 {
            let p2 = move u2;
            unsafe {
                let got = *p2.as_ptr();
                let raw = (move p2).into_raw();
                memory::Heap {}.free(memory::transmute<u8*>(raw), memory::Layout.of<i32>());
                return got;
            }
        });
        let joined = (move h).join();
        if (joined != 21) { return 3; }

        let d = Unique<i32>.dangling();
        if (d.as_ptr().addr() != memory::align_of<i32>()) { return 4; }
        discard (move d).into_raw();

        // Unique<Token> accepts linear T and releases cleanly via into_raw.
        var tok_slot = Token { v: 21 };
        let ut = Unique<Token>.new_unchecked(&raw mut tok_slot);
        let raw_tok = (move ut).into_raw();
        let tv = (*raw_tok).v;
        discard (move tok_slot).consume();
        if (tv != 21) { return 5; }
    }
    return 42;
}
"""
        self.build_and_run("unique_ops", src, expected_exit=42)

    def test_unique_negative_capabilities_and_sealing(self):
        # 1. Unique<T> is !Copy
        self.check_reject(
            "unique_not_copy",
            """module main;
import std::memory::Unique;
fn need_copy<T: Copy>(_x: T) {}
fn main() {
    let u = Unique<i32>.dangling();
    need_copy(u);
}
""",
            ["E0102"],
            "opted out of Copy",
        )
        # 2. Unique<T> is !Plain
        self.check_reject(
            "unique_not_plain",
            """module main;
import std::memory;
import std::memory::Unique;
fn main() {
    let _u = memory::zeroed<Unique<i32>>();
}
""",
            ["E0832"],
        )
        # 3. Unique<Cell<i32>> is !Share
        self.check_reject(
            "unique_cell_not_share",
            """module main;
import std::cell::Cell;
import std::memory::Unique;
fn need_share<T: Share>(_x: &T) {}
fn main() {
    let u = Unique<Cell<i32>>.dangling();
    need_share(&u);
}
""",
            ["E0863"],
            "Share",
        )
        # 4. Unique<Shared<i32>> is !Transfer
        self.check_reject(
            "unique_shared_not_transfer",
            """module main;
import std::shared::Shared;
import std::memory::Unique;
fn need_transfer<T: Transfer>(_x: T) {}
fn main() {
    let u = Unique<Shared<i32>>.dangling();
    need_transfer(move u);
}
""",
            ["E0863"],
            "Transfer",
        )
        # 5. Linear Unique<Token> cannot be dropped implicitly
        self.check_reject(
            "unique_linear_leak",
            """module main;
import std::memory::Unique;
linear struct Token { x: i32; }
fn main() {
    let _u = Unique<Token>.dangling();
}
""",
            ["E0208"],
        )
        # 6. User declaration cannot claim @runtime::lang_item("Unique")
        self.check_reject(
            "untrusted_lang_item_unique",
            """module main;
@runtime::lang_item("Unique")
pub struct FakeUnique<linear T> { ptr: T*; }
fn main() {}
""",
            ["E0801"],
        )

    def test_migrated_collections_structural_capabilities(self):
        src = """module main;
import std::collection::ArrayList;
import std::collection::SmallList;
import std::thread;

linear struct Token { v: i32; }
fn Token.consume(self: Self): i32 { return self.v; }

fn main(): i32 {
    var sl = SmallList<i32, 2>.new();
    sl.push(10);
    sl.push(12);
    sl.push(20); // spills to heap Unique<i32>
    let sum = sl[0] + sl[1] + sl[2];
    if (sum != 42) { return 1; }

    let h = thread::start(fn [move sl](): i32 {
        return sl[0] + sl[1] + sl[2];
    });
    if ((move h).join() != 42) { return 2; }

    var al = ArrayList<i32>.new();
    al.push(19);
    al.push(23);
    let fl = (move al).freeze();
    let h2 = thread::start(fn [move fl](): i32 {
        return fl[0] + fl[1];
    });
    if ((move h2).join() != 42) { return 3; }

    // ArrayListIntoIter also propagates Transfer structurally through Unique<T>.
    var al2 = ArrayList<i32>.new();
    al2.push(40);
    al2.push(2);
    var it = (move al2).into_iter();
    var tot = 0;
    while (true) {
        if let v = it.next() {
            tot += v;
        } else {
            break;
        }
    }
    if (tot != 42) { return 4; }

    // SmallList with linear Token: spill, pop back down, and destroy_empty.
    var tl = SmallList<Token, 2>.new();
    tl.push(Token { v: 1 });
    tl.push(Token { v: 2 });
    tl.push(Token { v: 39 });
    var acc = 0;
    while (!tl.is_empty()) {
        if let t = tl.pop() {
            acc += (move t).consume();
        }
    }
    (move tl).destroy_empty();
    if (acc != 42) { return 5; }

    return 42;
}
"""
        self.build_and_run("migrated_collections", src, expected_exit=42)

        # Negative capability propagation without manual `impl unsafe` opt-ins on SmallList / FrozenList.
        self.check_reject(
            "small_list_cell_not_share",
            """module main;
import std::cell::Cell;
import std::collection::SmallList;
fn need_share<T: Share>(_x: &T) {}
fn main() {
    var sl = SmallList<Cell<i32>, 2>.new();
    sl.push(Cell.new(1));
    need_share(&sl);
}
""",
            ["E0863"],
            "Share",
        )
        self.check_reject(
            "frozen_list_cell_not_share",
            """module main;
import std::cell::Cell;
import std::collection::ArrayList;
import std::collection::FrozenList;
fn need_share<T: Share>(_x: &T) {}
fn main() {
    var al = ArrayList<Cell<i32>>.new();
    al.push(Cell.new(1));
    let fl = (move al).freeze();
    need_share(&fl);
}
""",
            ["E0863"],
            "Share",
        )

    def test_region_and_stable_list_contracts(self):
        src = """module main;
import std::cell::Cell;
import std::memory;
import std::memory::AllocError;
import std::memory::AllocRef;
import std::memory::Arena;
import std::memory::Layout;
import std::memory::Region;
import std::memory::StableList;
import std::memory::arena::ArenaList;

struct SlabPool impl unsafe Region {
    buf: u8[64];
    used: Cell<usize>;
}

pub unsafe fn SlabPool.alloc_raw(self: &Self, layout: Layout): u8* fails AllocError {
    let align = layout.align();
    let size = layout.size();
    let cur = self.used.get();
    let start = (cur + align - 1) & ~(align - 1);
    if (start > 64 || size > 64 - start) {
        return err(AllocError.out_of_memory);
    }
    self.used.set(start + size);
    unsafe {
        return ok((&raw self.buf[0]).cast_mut().add(start));
    }
}

struct UserStable impl unsafe StableList {
    count: usize;
}

fn alloc_from_region<R: Region>(region: &R, layout: Layout): u8* fails AllocError {
    unsafe {
        return region.alloc_raw(layout);
    }
}

fn accept_stable<ref L: StableList>(_list: &L) {}

fn main(): i32 {
    let arena = Arena.new(AllocRef.heap());
    match alloc_from_region(&arena, Layout.of<u64>()) {
        ok(p) => {
            unsafe {
                let u = memory::transmute<u64*>(p);
                u.write(20);
                if (u.read() != 20) { return 1; }
            }
        },
        err(_) => { return 2; }
    }

    let pool = SlabPool { buf: [0; 64], used: Cell.new(0) };
    match alloc_from_region(&pool, Layout.of<u64>()) {
        ok(p) => {
            unsafe {
                let u = memory::transmute<u64*>(p);
                u.write(22);
                if (u.read() != 22) { return 3; }
            }
        },
        err(_) => { return 4; }
    }

    var al = ArenaList<i32>.new(&arena);
    al.push(10);
    al.push(32);
    accept_stable(&al);
    let us = UserStable { count: 2 };
    accept_stable(&us);

    if ((al.pop_front() ?? 0) + (al.pop_front() ?? 0) != 42) { return 5; }
    return 42;
}
"""
        self.build_and_run("region_stable_contracts", src, expected_exit=42)

        # Safe impl of unsafe interface Region must fail with E0422.
        self.check_reject(
            "safe_impl_region_rejected",
            """module main;
import std::memory::AllocError;
import std::memory::Layout;
import std::memory::Region;
struct BadPool impl Region { dummy: u8; }
fn BadPool.alloc_raw(self: &Self, _layout: Layout): u8* fails AllocError {
    return err(AllocError.out_of_memory);
}
fn main() {}
""",
            ["E0422"],
        )
        # Safe impl of unsafe interface StableList must fail with E0422.
        self.check_reject(
            "safe_impl_stable_rejected",
            """module main;
import std::memory::StableList;
struct BadList impl StableList { dummy: u8; }
fn main() {}
""",
            ["E0422"],
        )

    def test_lc5_part2_region_create_contracts_and_rejections(self):
        src = """module main;
import std::cell::Cell;
import std::memory;
import std::memory::core as memory_core;
import std::memory::AllocError;
import std::memory::Layout;
import std::memory::Region;

struct SlabPool impl unsafe Region {
    buf: u8[128];
    used: Cell<usize>;
}

pub unsafe fn SlabPool.alloc_raw(self: &Self, layout: Layout): u8* fails AllocError {
    let align = layout.align();
    let size = layout.size();
    let cur = self.used.get();
    let start = (cur + align - 1) & ~(align - 1);
    if (start > 128 || size > 128 - start) {
        return err(AllocError.out_of_memory);
    }
    self.used.set(start + size);
    unsafe {
        return ok((&raw self.buf[0]).cast_mut().add(start));
    }
}

struct NonCopyNoDrop {
    val: i32;
}
NonCopyNoDrop impl not Copy;

fn accept_owned<T: Owned>(_v: T) {}

fn main(): i32 {
    let owned_v = NonCopyNoDrop { val: 1 };
    accept_owned(move owned_v);
    let pool = SlabPool { buf: [0; 128], used: Cell.new(0) };
    let v1 = NonCopyNoDrop { val: 20 };
    let v2 = NonCopyNoDrop { val: 22 };
    let a = memory_core::region_create(&pool, move v1);
    let b = match memory_core::region_try_create(&pool, move v2) {
        ok(r) => move r,
        err(_) => { return 1; }
    };
    a.val += 1;
    b.val -= 1;
    if (a.val + b.val != 42) { return 2; }
    return 42;
}
"""
        self.build_and_run("lc5_part2_region_create", src, expected_exit=42)

        # NoDrop bound rejects types with destructors on region_create & Arena.create.
        self.check_reject(
            "nodrop_rejects_drop_struct",
            """module main;
import std::cell::Cell;
import std::memory::core as memory_core;
import std::memory::AllocError;
import std::memory::Layout;
import std::memory::Region;
struct Pool impl unsafe Region { used: Cell<usize>; }
pub unsafe fn Pool.alloc_raw(self: &Self, _layout: Layout): u8* fails AllocError {
    return err(AllocError.out_of_memory);
}
struct WithDrop { v: i32; }
drop fn WithDrop(self: &mut WithDrop) {}
fn main() {
    let pool = Pool { used: Cell.new(0) };
    discard memory_core::region_create(&pool, WithDrop { v: 1 });
}
""",
            ["E0102"],
            "NoDrop",
        )

        # Owned bound rejects references and ref structs.
        self.check_reject(
            "owned_rejects_borrow",
            """module main;
fn take_owned<T: Owned>(_x: T) {}
fn main() {
    let x: i32 = 1;
    take_owned(&x);
}
""",
            ["E0102"],
            "Owned",
        )

        # Same-shape user functions without @runtime::lang_item("region_create") get no FreshLoan exemption:
        # (a) `<ref T>` returning `&mut T` is rejected by `sealed_carrier` (E0902);
        # (b) `&self` returning `&mut i32 from self` is rejected because shared `&Self` cannot yield mutable borrow without FreshLoan.
        self.check_reject(
            "same_shape_non_lang_rejected",
            """module main;
import std::cell::Cell;
import std::memory::AllocError;
import std::memory::Layout;
import std::memory::Region;
struct Pool impl unsafe Region { used: Cell<usize>; }
pub unsafe fn Pool.alloc_raw(self: &Self, _layout: Layout): u8* fails AllocError {
    return err(AllocError.out_of_memory);
}
pub fn fake_create<R: Region, ref T: NoDrop>(_r: &R, _v: T): &mut T {
    var v = move _v;
    return &mut v;
}
fn main() {
    let pool = Pool { used: Cell.new(0) };
    let n: i32 = 1;
    discard fake_create(&pool, &n);
}
""",
            ["E0902"],
        )
        self.check_reject(
            "shared_self_mut_return_rejected",
            """module main;
struct Pool { v: i32; }
pub fn Pool.bad_create(self: &Self): &mut i32 from self {
    return &mut self.v;
}
fn main() {}
""",
            ["E0102", "E0204", "E0202", "E0203"],
        )

        # User code cannot claim @runtime::lang_item("region_create") or ("foreign_symbol").
        for marker, body in (
            ("region_create", "pub fn hack<R, ref T>(_r: &R, _v: T): i32 { return 0; }"),
            ("foreign_symbol", "pub fn hack<F>(_n: i32): i32 { return 0; }"),
        ):
            self.check_reject(
                f"untrusted_{marker}",
                f"""module main;
@runtime::lang_item("{marker}")
{body}
fn main() {{}}
""",
                ["E0801"],
            )


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0]])
