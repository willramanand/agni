"""Borrow checking, ownership, capabilities, sealed contracts, interior mutability, and error-return traces integration suite."""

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

def _section_borrowedness() -> list[tuple[str, type[unittest.TestCase]]]:
    """L-OWN.5 Part 1 tests: std::io owned/borrowed reader baseline + instance-level borrowedness prep."""

    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest


    ROOT = _AGNI_REPO_ROOT
    STD_ROOT = ROOT / "stdlib"


    def _resolve_compiler() -> Path:
        if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
            candidate = Path(str(get_compiler())).resolve(strict=True)
            if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
                str(get_compiler())
            return candidate
        for build_dir in ("build-release", "build", "build-debug"):
            exe = "agni.exe" if os.name == "nt" else "agni"
            candidate = ROOT / build_dir / exe
            if candidate.is_file():
                return candidate.resolve()
        raise RuntimeError("agni executable not found")


    COMPILER = get_compiler()


    class Lown5BorrowednessTests(unittest.TestCase):
        def setUp(self):
            work = tempfile.TemporaryDirectory(prefix="lown5-")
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

        def invoke(self, *args):
            return subprocess.run(
                [str(COMPILER), *args],
                cwd=self.root,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=120,
            )

        def run_ok(self, name: str, source: str):
            src = self.root / f"{name}.agni"
            src.write_text(source, encoding="utf-8")
            res = self.invoke("run", str(src), "--std-root", str(STD_ROOT))
            self.assertEqual(res.returncode, 0, (name, res.stdout, res.stderr))

        def check_reject(self, name: str, source: str, code: str, *substrings: str):
            src = self.root / f"{name}.agni"
            src.write_text(source, encoding="utf-8")
            res = self.invoke(
                "check",
                str(src),
                "--std-root",
                str(STD_ROOT),
                "--format",
                "json",
                "--diagnostics-version",
                "1.2",
            )
            self.assertNotEqual(res.returncode, 0, (name, res.stdout, res.stderr))
            report = json.loads(res.stdout)
            matching = [
                d for d in report["diagnostics"] if d["severity"] == "error" and d["code"] == code
            ]
            self.assertTrue(matching, (name, report))
            if substrings:
                joined = "\n".join(d.get("message", "") for d in matching)
                for needle in substrings:
                    self.assertIn(needle, joined, (name, joined))
            return matching

        def test_owned_bufreader_and_borrowed_slice_readers_baseline(self):
            self.run_ok(
                "io_baseline",
                """module main;
import std::io;
import std::io::buffered::BufReader;
import std::io::error::IoError;
import std::io::stream::Read;
import std::io::stream::ReadRef;
import std::io::stream::SliceReader;
import std::shared::Shared;
import std::slice;
import std::string::String;

struct MemReader: Read {
    data: u8[5];
    pos: usize;
}

mut fn MemReader::Read.read(buf: SliceMut<u8>): usize fails IoError {
    if (self.pos >= 5 || buf.len() == 0) {
        return ok(0);
    }
    var n = buf.len();
    let rem = 5 - self.pos;
    if (rem < n) { n = rem; }
    var i: usize = 0;
    while (i < n) {
        buf[i] = self.data[self.pos + i];
        i += 1;
    }
    self.pos += n;
    return ok(n);
}

struct OwnedWrapper {
    br: BufReader<MemReader>;
}

fn main(): i32 {
    // Owned BufReader<MemReader> fits inside owned structs & Shared today.
    var ow = OwnedWrapper { br: BufReader<MemReader>::with_capacity(4, MemReader { data: [104, 105, 10, 111, 107], pos: 0 }) };
    var line = String::new();
    match ow.br.read_line(&mut line) {
        ok(n) => { if (n != 3) { return 1; } },
        err(_) => { return 2; },
    }
    if (!line.as_bytes().eq(b"hi\\n")) { return 3; }

    let sh = Shared::new(BufReader<MemReader>::new(MemReader { data: [65, 66, 67, 68, 69], pos: 0 }));
    discard move sh;

    // Borrowed SliceReader and ReadRef work directly with BufRead / Read free functions.
    let raw: u8[4] = [111, 110, 101, 10];
    var sr = SliceReader::new(&raw[..]);
    var line2 = String::new();
    match io::read_line(&mut sr, &mut line2) {
        ok(n) => { if (n != 4) { return 4; } },
        err(_) => { return 5; },
    }
    if (!line2.as_bytes().eq(b"one\\n")) { return 6; }

    var mr = MemReader { data: [1, 2, 3, 4, 5], pos: 0 };
    var rr = ReadRef::new(&mut mr);
    var out: u8[3] = [0; 3];
    match io::read_exact(&mut rr, &mut out[..]) {
        ok() => {},
        err(_) => { return 7; },
    }
    if (out[0] != 1 || out[2] != 3) { return 8; }
    return 0;
}
""",
            )

        def test_declaration_and_instance_borrow_boundaries(self):
            self.check_reject(
                "non_ref_struct_rejects_slicereader",
                """module main;
import std::io::stream::SliceReader;

struct BadHolder {
    sr: SliceReader;
}

fn main(): i32 { return 0; }
""",
                "E0207",
            )
            self.check_reject(
                "bufreader_slicereader_rejected_in_owned_struct",
                """module main;
import std::io::buffered::BufReader;
import std::io::stream::SliceReader;

struct BadReaderHolder {
    br: BufReader<SliceReader>;
}

fn main(): i32 { return 0; }
""",
                "E0207",
                "inner",
                "SliceReader",
            )
            # L-OWN.5 (p09 r1-r3): `ref struct Wrap<ref T>` derives borrowedness per instance.
            # `Wrap<u32>` is owned (accepted in owned structs and `Shared.new`), while
            # `Wrap<&u32>` and `Wrap<SliceReader>` remain rejected in owned structs (E0207).
            self.run_ok(
                "explicit_ref_wrapper_owned_instance_passes",
                """module main;
import std::shared::Shared;

ref struct Wrap<ref T> {
    v: T;
}

struct OwnedWrap {
    w: Wrap<u32>;
}

fn main(): i32 {
    let o = OwnedWrap { w: Wrap<u32> { v: 11 } };
    let sh = Shared::new(Wrap<u32> { v: 31 });
    let sum = o.w.v + (*sh.get()).v;
    discard move sh;
    return if (sum == 42) { 0 } else { 1 };
}
""",
            )
            self.check_reject(
                "explicit_ref_wrapper_borrowed_ref_rejected",
                """module main;
ref struct Wrap<ref T> {
    v: T;
}

struct BadOwnedRef {
    w: Wrap<&u32>;
}

fn main(): i32 { return 0; }
""",
                "E0207",
                "Wrap",
            )
            self.check_reject(
                "explicit_ref_wrapper_borrowed_struct_rejected",
                """module main;
import std::io::stream::SliceReader;

ref struct Wrap<ref T> {
    v: T;
}

struct BadOwnedSlice {
    w: Wrap<SliceReader>;
}

fn main(): i32 { return 0; }
""",
                "E0207",
                "SliceReader",
            )
            ref_fix_diags = self.check_reject(
                "literal_borrow_struct_emits_ref_fixit",
                """module main;
struct MissingRef {
    r: &u32;
}

fn main(): i32 { return 0; }
""",
                "E0204",
            )
            fixes = ref_fix_diags[0].get("fixes", [])
            self.assertTrue(fixes, ref_fix_diags[0])
            self.assertEqual(fixes[0]["edits"][0]["replacement"], "ref ", fixes[0])

            # Opaque ref struct views (`ErasedOp<T>`, pointer-only `ref struct View<ref T>`) must
            # stay borrowed even when instantiated with owned types (never stripped to owned).
            self.check_reject(
                "opaque_erased_op_stays_borrowed",
                """module main;
import std::task::erased::ErasedOp;

struct BadErasedHolder {
    op: ErasedOp<i32>;
}

fn main(): i32 { return 0; }
""",
                "E0207",
            )
            self.check_reject(
                "opaque_ptr_ref_struct_view_stays_borrowed",
                """module main;
ref struct OpaquePtrView<ref T> {
    ptr: T*;
}

struct BadPtrHolder {
    v: OpaquePtrView<u32>;
}

fn main(): i32 { return 0; }
""",
                "E0207",
            )
            # F26: mixed raw-pointer + `<ref T>` field shape must also keep explicit `ref`.
            self.check_reject(
                "mixed_raw_pointer_ref_struct_stays_borrowed",
                """module main;
ref struct MixedView<ref T> {
    p: u8*;
    x: T;
}

struct BadMixedHolder {
    mv: MixedView<u32>;
}

fn main(): i32 { return 0; }
""",
                "E0207",
            )
            # `c struct` cannot carry `ref`: must not offer invalid `Add 'ref'` fix-it.
            c_diags = self.check_reject(
                "c_struct_borrowed_field_no_ref_fixit",
                """module main;
c struct BadCStruct {
    r: &u32;
}

fn main(): i32 { return 0; }
""",
                "E0204",
            )
            self.assertEqual(c_diags[0].get("fixes", []), [], c_diags[0])

        def test_lown5_unified_bufreader_and_instance_borrowedness_part2(self):
            self.run_ok(
                "lown5_unified",
                """module main;
import std::io::buffered::BufReader;
import std::io::stream::SliceReader;
import std::shared::Shared;
import std::string::String;

struct Wrap<ref T> {
    v: T;
}

struct OwnedHost {
    w: Wrap<u32>;
}

fn main(): i32 {
    let host = OwnedHost { w: Wrap<u32> { v: 42 } };
    let sh = Shared::new(Wrap<u32> { v: 7 });
    discard move sh;

    let raw: u8[3] = [97, 98, 10];
    var br = BufReader<SliceReader>::new(SliceReader::new(&raw[..]));
    var line = String::new();
    match br.read_line(&mut line) {
        ok(n) => { if (n != 3) { return 1; } },
        err(_) => { return 2; },
    }
    return if (host.w.v == 42) { 0 } else { 3 };
}
""",
            )
            self.check_reject(
                "lown5_borrowed_instance_still_rejected",
                """module main;
struct Wrap<ref T> {
    v: T;
}

struct BadHost {
    w: Wrap<&u32>;
}

fn main(): i32 { return 0; }
""",
                "E0207",
                "v",
                "&u32",
            )

    return [("Lown5BorrowednessTests", Lown5BorrowednessTests)]


def _section_borrowed_generics() -> list[tuple[str, type[unittest.TestCase]]]:
    """L-OWN.6 + L-OWN.5 generic borrowedness tests: Owned bound, <ref T> propagation, LD-017."""

    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest


    ROOT = _AGNI_REPO_ROOT
    STD_ROOT = ROOT / "stdlib"


    def _resolve_compiler() -> Path:
        if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
            candidate = Path(str(get_compiler())).resolve(strict=True)
            if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
                str(get_compiler())
            return candidate
        for build_dir in ("build-release", "build", "build-debug"):
            exe = "agni.exe" if os.name == "nt" else "agni"
            candidate = ROOT / build_dir / exe
            if candidate.is_file():
                return candidate.resolve()
        raise RuntimeError("agni executable not found")


    COMPILER = get_compiler()


    class Lown6BorrowedGenericsTests(unittest.TestCase):
        def setUp(self):
            work = tempfile.TemporaryDirectory(prefix="lown6-")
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

        def invoke(self, *args):
            return subprocess.run(
                [str(COMPILER), *args],
                cwd=self.root,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=120,
            )

        def run_ok(self, name: str, source: str):
            src = self.root / f"{name}.agni"
            src.write_text(source, encoding="utf-8")
            res = self.invoke("run", str(src), "--std-root", str(STD_ROOT))
            self.assertEqual(res.returncode, 0, (name, res.stdout, res.stderr))

        def check_reject(self, name: str, source: str, code: str, *substrings: str):
            src = self.root / f"{name}.agni"
            src.write_text(source, encoding="utf-8")
            res = self.invoke(
                "check",
                str(src),
                "--std-root",
                str(STD_ROOT),
                "--format",
                "json",
                "--diagnostics-version",
                "1.2",
            )
            self.assertNotEqual(res.returncode, 0, (name, res.stdout, res.stderr))
            report = json.loads(res.stdout)
            matching = [
                d for d in report["diagnostics"] if d["severity"] == "error" and d["code"] == code
            ]
            self.assertTrue(matching, (name, report))
            if substrings:
                joined = "\n".join(d.get("message", "") for d in matching)
                for needle in substrings:
                    self.assertIn(needle, joined, (name, joined))

        def test_nested_generic_instances_and_enums_track_borrowedness_per_instance(self):
            self.run_ok(
                "nested_owned_and_borrowed",
                """module main;
import std::io::buffered::BufReader;
import std::io::error::IoError;
import std::io::stream::Read;
import std::io::stream::SliceReader;
import std::shared::Shared;

struct Wrap<ref T> {
    v: T;
}

struct TupleWrap<ref T> {
    pair: (T, u32);
}

struct Outer<ref T> {
    w: Wrap<T>;
}

enum MaybeRef<ref T> {
    some { v: T },
    none,
}

struct MemReader: Read {
    data: u8[4];
    pos: usize;
}

mut fn MemReader::Read.read(buf: SliceMut<u8>): usize fails IoError {
    if (self.pos >= self.data.len() || buf.len() == 0) {
        return ok(0);
    }
    var n: usize = 0;
    while (self.pos < self.data.len() && n < buf.len()) {
        buf[n] = self.data[self.pos];
        self.pos += 1;
        n += 1;
    }
    return ok(n);
}

struct OwnedStore {
    outer: Outer<u32>;
    tup: TupleWrap<u32>;
    maybe: MaybeRef<u32>;
    reader: BufReader<MemReader>;
}

fn main(): i32 {
    let x: u32 = 19;
    let borrowed = Outer<&u32> { w: Wrap<&u32> { v: &x } };
    let borrowed_tup = TupleWrap<&u32> { pair: (&x, 1) };
    let borrowed_enum = MaybeRef<&u32>::some { v: &x };
    var owned = OwnedStore {
        outer: Outer<u32> { w: Wrap<u32> { v: 10 } },
        tup: TupleWrap<u32> { pair: (2, 3) },
        maybe: MaybeRef<u32>::some { v: 5 },
        reader: BufReader<MemReader>::new(MemReader { data: [1, 2, 3, 4], pos: 0 }),
    };
    let raw: u8[2] = [9, 8];
    let slice_br = BufReader<SliceReader>::new(SliceReader::new(&raw[..]));
    discard slice_br.get_ref();
    let mr = owned.reader.get_mut();
    mr.pos = 1;
    let sh = Shared::new(Outer<u32> { w: Wrap<u32> { v: 7 } });
    let sh_tup = Shared::new(TupleWrap<u32> { pair: (1, 2) });
    discard move sh;
    discard move sh_tup;
    discard move owned.reader;
    let ev = match borrowed_enum {
        .some { v } => *v,
        .none => 0,
    };
    let total = *borrowed.w.v + owned.outer.w.v + ev + owned.tup.pair.0 + *borrowed_tup.pair.0 - *borrowed_tup.pair.0 - owned.tup.pair.0;
    return if (total == 48) { 0 } else { 1 };
}
""",
            )

        def test_literal_borrowed_fields_still_rejected_on_non_ref_decl(self):
            self.check_reject(
                "literal_ref_field_with_ref_param",
                """module main;
struct BadLiteral<ref T> {
    r: &u32;
    v: T;
}
fn main(): i32 { return 0; }
""",
                "E0204",
            )
            self.check_reject(
                "ref_of_param_field",
                """module main;
struct BadWrapped<ref T> {
    r: &T;
}
fn main(): i32 { return 0; }
""",
                "E0207",
            )
            self.check_reject(
                "concrete_borrowed_instance_field",
                """module main;
struct Wrap<ref T> { v: T; }
struct BadConcrete<ref T> {
    w: Wrap<&u32>;
    v: T;
}
fn main(): i32 { return 0; }
""",
                "E0207",
                "v",
                "&u32",
            )

        def test_borrowed_instances_rejected_for_owned_storage_and_escape(self):
            self.check_reject(
                "new_rejects_wrap_ref",
                """module main;
struct Wrap<ref T> { v: T; }
fn main(): i32 {
    let x: u32 = 1;
    let boxed = new Wrap<&u32> { v: &x };
    discard move boxed;
    return 0;
}
""",
                "E0207",
                "v",
                "&u32",
            )
            self.check_reject(
                "plain_enum_rejects_maybe_ref_borrowed",
                """module main;
enum MaybeRef<ref T> { some { v: T }, none }
enum BadEnum {
    hold { m: MaybeRef<&u32> },
}
fn main(): i32 { return 0; }
""",
                "E0207",
                "&u32",
            )
            self.check_reject(
                "bufreader_slicereader_get_mut_rejected",
                """module main;
import std::io::buffered::BufReader;
import std::io::stream::SliceReader;

fn main(): i32 {
    let raw: u8[2] = [1, 2];
    var br = BufReader<SliceReader>::new(SliceReader::new(&raw[..]));
    discard br.get_mut();
    return 0;
}
""",
                "E0902",
            )
            self.check_reject(
                "indirect_generic_bufreader_get_mut_rejected",
                """module main;
import std::io::buffered::BufReader;
import std::io::stream::Read;
import std::io::stream::SliceReader;

fn touch_mut<ref R: Read>(br: &mut BufReader<R>) {
    discard br.get_mut();
}

fn main(): i32 {
    let raw: u8[2] = [1, 2];
    var br = BufReader<SliceReader>::new(SliceReader::new(&raw[..]));
    touch_mut(&mut br);
    return 0;
}
""",
                "E0902",
            )
            self.check_reject(
                "indirect_generic_nested_shared_of_mut_rejected",
                """module main;
fn id_ref<ref T>(p: &T): &T from p {
    return p;
}

fn via_generic<ref T>(p: &T) {
    discard id_ref(p);
}

fn main(): i32 {
    var x: i32 = 1;
    let mr: &mut i32 = &mut x;
    via_generic(&mr);
    return 0;
}
""",
                "E0902",
            )
            self.check_reject(
                "tuple_wrap_borrowed_instance_rejected_in_struct",
                """module main;
struct TupleWrap<ref T> { pair: (T, u32); }
struct BadTupleHost { tw: TupleWrap<&u32>; }
fn main(): i32 { return 0; }
""",
                "E0207",
                "pair",
                "&u32",
            )
            self.check_reject(
                "bufreader_slicereader_escape_rejected",
                """module main;
import std::io::buffered::BufReader;
import std::io::stream::SliceReader;

fn escape(): BufReader<SliceReader> {
    let raw: u8[2] = [1, 2];
    return BufReader<SliceReader>::new(SliceReader::new(&raw[..]));
}

fn main(): i32 { return 0; }
""",
                "E0204",
            )

        def test_default_param_unchanged_per_ld017_and_owned_bound_enforced(self):
            # LD-017: plain generic parameter T without <ref> still rejects borrowed arguments (E0213).
            self.check_reject(
                "plain_param_rejects_ref",
                """module main;
struct Boxed<T> { v: T; }
fn main(): i32 {
    let x: i32 = 3;
    let b = Boxed<&i32> { v: &x };
    discard b;
    return 0;
}
""",
                "E0213",
            )
            self.check_reject(
                "plain_fn_param_rejects_borrowed_instance",
                """module main;
struct Wrap<ref T> { v: T; }
fn take<T>(v: T): T { return v; }
fn main(): i32 {
    let x: u32 = 3;
    let w = Wrap<&u32> { v: &x };
    discard take(w);
    return 0;
}
""",
                "E0213",
            )

            # Positive Owned bound cases.
            self.run_ok(
                "owned_bound_positive",
                """module main;
import std::io::buffered::BufReader;
import std::io::error::IoError;
import std::io::stream::Read;

struct Wrap<ref T> { v: T; }
struct NeedOwned<T: Owned> { v: T; }

struct MemReader: Read {
    pos: usize;
}

mut fn MemReader::Read.read(_buf: SliceMut<u8>): usize fails IoError {
    return ok(0);
}

fn keep_owned<T: Owned>(v: T): T {
    return move v;
}

fn forward_default<U>(v: U): U {
    return keep_owned<U>(move v);
}

fn forward_owned<U: Owned>(v: U): U {
    let boxed = NeedOwned<U> { v: move v };
    return move boxed.v;
}

fn main(): i32 {
    let a = keep_owned<u32>(5);
    let b = forward_default<Wrap<u32>>(Wrap<u32> { v: 6 });
    let c = forward_owned<u32>(7);
    let d = NeedOwned<BufReader<MemReader>> {
        v: BufReader<MemReader>::new(MemReader { pos: 0 }),
    };
    discard move d;
    return if (a + b.v + c == 18) { 0 } else { 1 };
}
""",
            )

            # Negative Owned bound cases: E0102 naming Owned.
            for name, src in (
                (
                    "owned_bound_rejects_ref",
                    """module main;
fn keep_owned<T: Owned>(v: T): T { return move v; }
fn main(): i32 {
    let x: i32 = 1;
    discard keep_owned<&i32>(&x);
    return 0;
}
""",
                ),
                (
                    "owned_bound_rejects_string_view",
                    """module main;
import std::string::StringView;
struct NeedOwned<T: Owned> { v: T; }
fn main(): i32 {
    let _x = NeedOwned<StringView> { v: "hi" };
    return 0;
}
""",
                ),
                (
                    "owned_bound_rejects_slicereader",
                    """module main;
import std::io::stream::SliceReader;
struct NeedOwned<T: Owned> { v: T; }
fn main(): i32 {
    let raw: u8[1] = [1];
    let _r = NeedOwned<SliceReader> { v: SliceReader::new(&raw[..]) };
    return 0;
}
""",
                ),
                (
                    "owned_bound_rejects_wrap_ref",
                    """module main;
struct Wrap<ref T> { v: T; }
fn keep_owned<T: Owned>(v: T): T { return move v; }
fn main(): i32 {
    let x: u32 = 1;
    let w = Wrap<&u32> { v: &x };
    discard keep_owned(w);
    return 0;
}
""",
                ),
                (
                    "owned_bound_rejects_bufreader_slicereader",
                    """module main;
import std::io::buffered::BufReader;
import std::io::stream::SliceReader;
struct NeedOwned<T: Owned> { v: T; }
fn take(x: NeedOwned<BufReader<SliceReader>>): i32 {
    discard x;
    return 0;
}
fn main(): i32 { return 0; }
""",
                ),
                (
                    "owned_bound_rejects_forwarded_ref_param",
                    """module main;
fn keep_owned<T: Owned>(v: T): T { return move v; }
fn bad_forward<ref U>(v: U): i32 {
    discard keep_owned<U>(move v);
    return 0;
}
fn main(): i32 { return 0; }
""",
                ),
                (
                    "ref_plus_owned_bound_contradiction",
                    """module main;
fn bad_sig<ref T: Owned>(v: T): T { return move v; }
fn main(): i32 { return 0; }
""",
                ),
            ):
                self.check_reject(name, src, "E0102", "Owned")

        def test_thread_start_arraylist_stringview_and_owned_string_gates(self):
            # F16 (L-OWN.6): thread::start rejects borrowed closures, ArrayList<StringView> rejects
            # non-ref parameter under LD-017, and <T: Owned> rejects StringView/&i32 while accepting String/BufReader<File>.
            self.check_reject(
                "thread_start_rejects_borrowed_closure",
                """module main;
import std::thread;
fn main(): i32 {
    let x: i32 = 1;
    let r: &i32 = &x;
    let h = thread::start(fn(): i32 => *r);
    return h.join();
}
""",
                "E0204",
            )
            self.check_reject(
                "arraylist_stringview_rejected_by_ld017",
                """module main;
import std::collection::ArrayList;
import std::string::StringView;
fn main(): i32 {
    var xs = ArrayList<StringView>::new();
    xs.push("hi");
    return 0;
}
""",
                "E0213",
                "StringView",
            )
            self.check_reject(
                "owned_bound_rejects_stringview",
                """module main;
import std::string::StringView;
struct NeedOwned<T: Owned> { v: T; }
fn main(): i32 {
    let _s = NeedOwned<StringView> { v: "hi" };
    return 0;
}
""",
                "E0102",
                "Owned",
            )
            self.run_ok(
                "owned_bound_accepts_i32_string_and_bufreader_file",
                """module main;
import std::fs::File;
import std::io::buffered::BufReader;
import std::string::String;

struct NeedOwned<T: Owned> { v: T; }

fn keep_owned<T: Owned>(v: T): T {
    return move v;
}

fn accept_bufreader(r: BufReader<File>): BufReader<File> {
    return keep_owned<BufReader<File>>(move r);
}

fn main(): i32 {
    let a = keep_owned<i32>(12);
    var s = String::new();
    discard s.push_str("ok");
    let b = NeedOwned<String> { v: move s };
    discard accept_bufreader;
    let total = a + (b.v.len() as i32);
    return if (total == 14) { 0 } else { 1 };
}
""",
            )

    return [("Lown6BorrowedGenericsTests", Lown6BorrowedGenericsTests)]


def _section_union_default() -> list[tuple[str, type[unittest.TestCase]]]:
    """Tests for L-OWN.7 Part 2: union default for >= 2 borrowed inputs and caller diagnostics."""

    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest

    TESTS = _AGNI_TESTS_DIR
    ROOT = TESTS.parent
    sys.path.insert(0, str(TESTS))  # CTest runs with isolated Python (-I).
    from schema_check import validate  # noqa: E402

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


    AGNI = get_compiler()
    WORK_ROOT = get_work_dir()


    class LOwn7UnionDefaultTests(unittest.TestCase):
        def setUp(self):
            if WORK_ROOT is not None:
                WORK_ROOT.mkdir(parents=True, exist_ok=True)
            self._tmp = tempfile.TemporaryDirectory(
                prefix="l-own-7-union-", dir=str(WORK_ROOT) if WORK_ROOT else None
            )
            self.addCleanup(self._tmp.cleanup)
            self.tmp = Path(self._tmp.name)

        def check_json(self, name: str, source: str, expected_rc: int = 0) -> dict:
            path = self.tmp / f"{name}.agni"
            path.write_text(source, encoding="utf-8")
            proc = subprocess.run(
                [str(AGNI), "check", str(path), "--format", "json", "--diagnostics-version", "1.2"],
                capture_output=True,
                text=True,
                encoding="utf-8",
                timeout=60,
            )
            self.assertEqual(
                proc.returncode,
                expected_rc,
                f"{name}: rc={proc.returncode} (expected {expected_rc})\nSTDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}",
            )
            report = json.loads(proc.stdout)
            validate(report, SCHEMA_1_2, SCHEMA_1_2)
            return report

        def build_and_run(self, name: str, source: str, expected_exit: int = 0):
            src = self.tmp / f"{name}.agni"
            exe = self.tmp / f"{name}{EXE}"
            src.write_text(source, encoding="utf-8")
            build = subprocess.run(
                [str(AGNI), "build", str(src), "-o", str(exe)],
                capture_output=True,
                text=True,
                encoding="utf-8",
                timeout=120,
            )
            self.assertEqual(
                build.returncode,
                0,
                f"build {name} failed:\nSTDOUT:\n{build.stdout}\nSTDERR:\n{build.stderr}",
            )
            run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
            self.assertEqual(
                run.returncode,
                expected_exit,
                f"run {name} exited {run.returncode} (expected {expected_exit})\nSTDOUT:\n{run.stdout}\nSTDERR:\n{run.stderr}",
            )

        def test_p10_union_default_and_narrowing_runtime(self):
            source = """module p10_union;

ref struct RefErr { msg: &i32; }
struct BoxPair { value: i32; }
struct Tag { code: i32; }

fn pick(a: &i32, b: &i32, flag: bool): &i32 {
    if (flag) { return a; }
    return b;
}

fn pick_narrow(a: &i32, b: &i32): &i32 from b {
    return b;
}

fn pick_mut(a: &i32, b: &mut i32): &mut i32 {
    discard a;
    return b;
}

fn fail_ref(x: &i32): i32 fails RefErr from x {
    return err(RefErr { msg: x });
}

fn try_union(a: &i32, b: &i32, branch: i32): i32 fails RefErr {
    if (branch == 1) {
        let v = try fail_ref(a);
        return ok(v);
    }
    if (branch == 2) {
        let v = try fail_ref(b);
        return ok(v);
    }
    return ok(*a + *b);
}

fn try_narrow(a: &i32, b: &i32, fail_on_b: bool): i32 fails RefErr from b {
    if (fail_on_b) {
        let v = try fail_ref(b);
        return ok(v);
    }
    return ok(*a + *b);
}

fn BoxPair.keep_self(other: &i32): &i32 {
    discard other;
    return &self.value;
}

move fn Tag.pick_non_borrowed_self(a: &i32, b: &i32, flag: bool): &i32 {
    discard self;
    if (flag) { return a; }
    return b;
}

fn main(): i32 {
    var x = 10;
    var y = 32;
    let r1 = pick(&x, &y, true);
    let r2 = pick(&x, &y, false);
    if (*r1 + *r2 != 42) { return 1; }

    // Narrowing `from b` releases `a` while the returned reference lives.
    let rn = pick_narrow(&x, &y);
    x = 100;
    if (*rn != 32 || x != 100) { return 2; }

    var m = 20;
    let rm = pick_mut(&x, &mut m);
    *rm += 22;
    if (m != 42) { return 3; }

    // Result / `?` union default keeps both `a` and `b` allowed as error origins, and `from b` releases `a`.
    var p = 7;
    var q = 9;
    let t1 = match try_union(&p, &q, 1) { ok(v) => v, err(e) => *e.msg, };
    let t2 = match try_union(&p, &q, 2) { ok(v) => v, err(e) => *e.msg, };
    let res_n = try_narrow(&p, &q, true);
    p = 11;
    let t3 = match res_n { ok(v) => v, err(e) => *e.msg, };
    if (t1 != 7 || t2 != 9 || t3 != 9 || p != 11) { return 4; }

    // Receiver method with borrowed `self` still defaults to `self`, releasing `other`.
    let bp = BoxPair { value: 15 };
    var other = 5;
    let bs = bp.keep_self(&other);
    other = 8;
    if (*bs + other != 23) { return 5; }

    // Receiver method whose `self` has no borrows defaults to union of borrowed args.
    let tag = Tag { code: 0 };
    if (*tag.pick_non_borrowed_self(&p, &other, false) != 8) { return 6; }

    // Multi-input closures with explicit borrowed result type or contextual callable type default to union.
    let k = 1;
    let cls = fn(u: &i32, v: &i32): &i32 => if k == 1 { u } else { v };
    if (*cls(&p, &other) != 11) { return 7; }

    return 42;
}
"""
            self.build_and_run("p10_union", source, expected_exit=42)

        def test_caller_conflict_diagnostic_and_narrowing_note(self):
            # Conflict on first borrowed arg `a` suggests `from b`.
            report_a = self.check_json(
                "conflict_a",
                "module t;\n"
                "fn pick(a: &i32, b: &i32, flag: bool): &i32 {\n"
                "  if (flag) { return a; }\n"
                "  return b;\n"
                "}\n"
                "fn main() {\n"
                "  var x = 1;\n"
                "  var y = 2;\n"
                "  let r = pick(&x, &y, true);\n"
                "  x = 3;\n"
                "  discard r;\n"
                "}\n",
                expected_rc=1,
            )
            d, = report_a["diagnostics"]
            self.assertEqual(d["code"], "E0202")
            notes = " ".join(d["notes"])
            self.assertIn("result may borrow 'a' and 'b' (default: every borrowed input); write `from b` on `pick` to narrow", notes)
            self.assertTrue(any(o["role"] == "contract" for o in d["origin"]))

            # Conflict on second borrowed arg `b` suggests `from a`.
            report_b = self.check_json(
                "conflict_b",
                "module t;\n"
                "fn pick(a: &i32, b: &i32, flag: bool): &i32 {\n"
                "  if (flag) { return a; }\n"
                "  return b;\n"
                "}\n"
                "fn main() {\n"
                "  var x = 1;\n"
                "  var y = 2;\n"
                "  let r = pick(&x, &y, true);\n"
                "  y = 4;\n"
                "  discard r;\n"
                "}\n",
                expected_rc=1,
            )
            d2, = report_b["diagnostics"]
            self.assertEqual(d2["code"], "E0202")
            self.assertIn("result may borrow 'a' and 'b' (default: every borrowed input); write `from a` on `pick` to narrow", " ".join(d2["notes"]))

            # Three borrowed inputs suggest `from b, c` when `a` conflicts.
            report_3 = self.check_json(
                "conflict_3",
                "module t;\n"
                "fn pick3(a: &i32, b: &i32, c: &i32, k: i32): &i32 {\n"
                "  if (k == 0) { return a; }\n"
                "  if (k == 1) { return b; }\n"
                "  return c;\n"
                "}\n"
                "fn main() {\n"
                "  var x = 1; var y = 2; var z = 3;\n"
                "  let r = pick3(&x, &y, &z, 0);\n"
                "  x = 9;\n"
                "  discard r;\n"
                "}\n",
                expected_rc=1,
            )
            d3, = report_3["diagnostics"]
            self.assertEqual(d3["code"], "E0202")
            self.assertIn("result may borrow 'a', 'b' and 'c' (default: every borrowed input); write `from b, c` on `pick3` to narrow", " ".join(d3["notes"]))

            # Defaulted `fails` Result keeps both inputs borrowed in caller and emits narrowing note.
            report_try = self.check_json(
                "conflict_try_caller",
                "module t;\n"
                "ref struct RefErr { msg: &i32; }\n"
                "fn fail_ref(x: &i32): i32 fails RefErr from x { return err(RefErr { msg: x }); }\n"
                "fn try_union(a: &i32, b: &i32): i32 fails RefErr {\n"
                "  let v = try fail_ref(a);\n"
                "  return ok(v + *b);\n"
                "}\n"
                "fn main() {\n"
                "  var x = 1; var y = 2;\n"
                "  let res = try_union(&x, &y);\n"
                "  y = 5;\n"
                "  match res { ok(_) => {}, err(_) => {}, }\n"
                "}\n",
                expected_rc=1,
            )
            dt, = report_try["diagnostics"]
            self.assertEqual(dt["code"], "E0202")
            self.assertIn("result may borrow 'a' and 'b' (default: every borrowed input); write `from a` on `try_union` to narrow", " ".join(dt["notes"]))

        def test_false_narrowing_local_escape_and_receiver_rejections(self):
            cases = [
                (
                    "false_narrow_return",
                    "module t; fn bad(a: &i32, b: &i32): &i32 from a { return b; } fn main() {}\n",
                    "E0204",
                ),
                (
                    "false_narrow_try",
                    "module t;\n"
                    "ref struct RefErr { msg: &i32; }\n"
                    "fn fail_ref(x: &i32): i32 fails RefErr from x { return err(RefErr { msg: x }); }\n"
                    "fn bad(a: &i32, b: &i32): i32 fails RefErr from a {\n"
                    "  let v = try fail_ref(b);\n"
                    "  return ok(v);\n"
                    "}\nfn main() {}\n",
                    "E0204",
                ),
                (
                    "union_local_escape_return",
                    "module t; fn bad(a: &i32, b: &i32): &i32 { discard a; discard b; let loc = 1; return &loc; } fn main() {}\n",
                    "E0204",
                ),
                (
                    "union_local_escape_try",
                    "module t;\n"
                    "ref struct RefErr { msg: &i32; }\n"
                    "fn fail_ref(x: &i32): i32 fails RefErr from x { return err(RefErr { msg: x }); }\n"
                    "fn bad(a: &i32, b: &i32): i32 fails RefErr {\n"
                    "  discard a; discard b; let loc = 1;\n"
                    "  let v = try fail_ref(&loc);\n"
                    "  return ok(v);\n"
                    "}\nfn main() {}\n",
                    "E0204",
                ),
                (
                    "receiver_still_defaults_to_self",
                    "module t;\n"
                    "struct S { x: i32; }\n"
                    "fn S.bad(other: &i32): &i32 { return other; }\n"
                    "fn main() {}\n",
                    "E0204",
                ),
                (
                    "closure_union_and_false_narrow",
                    "module t; fn main() { let k = 1; let f = fn(x: &i32, y: &i32): &i32 from x => if k == 1 { y } else { y }; discard f; }\n",
                    "E0204",
                ),
                (
                    "union_mut_without_exclusive_input",
                    "module t; fn bad(a: &i32, b: &i32): &mut i32 { discard a; discard b; return bad(a, b); } fn main() {}\n",
                    "E0204",
                ),
            ]
            for name, src, code in cases:
                with self.subTest(name=name):
                    report = self.check_json(name, src, expected_rc=1)
                    self.assertIn(code, [d["code"] for d in report["diagnostics"]], report)

        def test_interface_requirement_and_closure_union_borrow_live(self):
            report_ctx_cls = self.check_json(
                "contextual_closure_union",
                "module t;\n"
                "fn apply<F: Fn(&i32, &i32): &i32>(f: F): i32 {\n"
                "  var x = 10; var y = 20;\n"
                "  let r = f(&x, &y);\n"
                "  return *r;\n"
                "}\n"
                "fn main(): i32 { let k = 1; return apply(fn(x: &i32, y: &i32) => if k == 1 { x } else { y }); }\n",
                expected_rc=0,
            )
            self.assertEqual(report_ctx_cls["diagnostics"], [])

            report_cls = self.check_json(
                "closure_keeps_both_borrowed",
                "module t;\n"
                "fn main() {\n"
                "  var x = 1; var y = 2; let k = 1;\n"
                "  let cls = fn(a: &i32, b: &i32): &i32 => if k == 1 { a } else { a };\n"
                "  let r = cls(&x, &y);\n"
                "  y = 4;\n"
                "  discard r;\n"
                "}\n",
                expected_rc=1,
            )
            self.assertEqual([d["code"] for d in report_cls["diagnostics"]], ["E0202"])

            report_iface = self.check_json(
                "interface_requirement_union",
                "module t;\n"
                "interface Picker {\n"
                "  move fn choose(a: &i32, b: &i32): &i32;\n"
                "}\n"
                "struct Impl: Picker {}\n"
                "move fn Impl.choose(a: &i32, b: &i32): &i32 { discard self; discard a; return b; }\n"
                "fn call_it<P: Picker>(p: P): i32 {\n"
                "  var x = 1; var y = 2;\n"
                "  let r = (move p).choose(&x, &y);\n"
                "  x = 5;\n"
                "  return *r;\n"
                "}\n"
                "fn main(): i32 { return call_it<Impl>(Impl {}); }\n",
                expected_rc=1,
            )
            self.assertEqual([d["code"] for d in report_iface["diagnostics"]], ["E0202"])

    return [("UnionDefaultTests", LOwn7UnionDefaultTests)]


def _section_receiver_view() -> list[tuple[str, type[unittest.TestCase]]]:
    """L-OWN.8 tests: resolve_call_receiver_view, package-scoped receiver views, fix-it, and autoref.

Usage:
  python -I tests/test_l_own_8_receiver_view.py [<agni>] [<work_dir>]
"""


    import json
    import os
    from pathlib import Path
    import shutil
    import subprocess
    import sys
    import tempfile
    import unittest

    HERE = _AGNI_TESTS_DIR
    REPO = HERE.parent
    EXE = ".exe" if os.name == "nt" else ""


    def find_bin(name: str, explicit: str | None = None) -> Path:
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


    AGNI_EXE = get_compiler()
    WORK_ROOT = get_work_dir()


    def run_cmd(exe: Path, *args, expected=0, timeout=240):
        merged = dict(os.environ)
        merged["AGNI_DAEMON"] = "off"
        merged["AGNI_STD_CACHE"] = "off"
        merged["AGNI_COLOR"] = "never"
        proc = subprocess.run(
            [str(exe), *(str(a) for a in args)],
            env=merged,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=timeout,
        )
        if expected is not None and proc.returncode != expected:
            raise AssertionError(
                f"{exe.name} {' '.join(str(a) for a in args)} exited {proc.returncode} "
                f"(expected {expected})\nSTDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}"
            )
        return proc


    def write_tree(root: Path, files: dict[str, str]) -> None:
        root.mkdir(parents=True, exist_ok=True)
        for rel, content in files.items():
            path = root / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(content, encoding="utf-8")


    class LOwn8ReceiverViewTests(unittest.TestCase):
        def setUp(self):
            if WORK_ROOT is not None:
                case_dir = WORK_ROOT / self._testMethodName
                shutil.rmtree(case_dir, ignore_errors=True)
                case_dir.mkdir(parents=True, exist_ok=True)
                self.root = case_dir
            else:
                tmp = tempfile.TemporaryDirectory(prefix="l_own_8-")
                self.addCleanup(tmp.cleanup)
                self.root = Path(tmp.name)

        def test_same_package_cross_module_inferred_view_and_transitive_chain(self) -> None:
            proj = self.root / "same_pkg"
            exe = self.root / f"same_pkg_bin{EXE}"
            tim = self.root / "tim.json"
            write_tree(
                proj,
                {
                    "storage.agni": (
                        "module storage;\n\n"
                        "pub struct Pair {\n"
                        "    pub a: i32;\n"
                        "    pub b: i32;\n"
                        "}\n\n"
                        "pub fn Pair.inner_a(): i32 {\n"
                        "    return self.a;\n"
                        "}\n\n"
                        "pub fn Pair.outer_a(): i32 {\n"
                        "    return self.inner_a();\n"
                        "}\n"
                    ),
                    "ops.agni": (
                        "module ops;\n"
                        "import storage::Pair;\n\n"
                        "pub struct Holder {\n"
                        "    pub p: Pair;\n"
                        "    pub tag: i32;\n"
                        "}\n\n"
                        "pub fn Holder.read_outer(): i32 {\n"
                        "    return self.p.outer_a();\n"
                        "}\n"
                    ),
                    "main.agni": (
                        "module main;\n"
                        "import storage::Pair;\n"
                        "import ops::Holder;\n\n"
                        "fn main(): i32 {\n"
                        "    var h = Holder { p: Pair { a: 17, b: 10 }, tag: 15 };\n"
                        "    let rb = &mut h.tag;\n"
                        "    let va = h.read_outer();\n"
                        "    *rb += va;\n"
                        "    var p = Pair { a: 17, b: 25 };\n"
                        "    let rpb = &mut p.b;\n"
                        "    let vpa = p.outer_a();\n"
                        "    *rpb += vpa;\n"
                        "    if (h.tag + p.b == 74) {\n"
                        "        return 42;\n"
                        "    }\n"
                        "    return 1;\n"
                        "}\n"
                    ),
                },
            )
            run_cmd(
                AGNI_EXE,
                "build",
                proj / "main.agni",
                "--cache-root",
                proj / ".agni",
                "--timings",
                tim,
                "-o",
                exe,
            )
            counters = json.loads(tim.read_text(encoding="utf-8"))["counters"]
            self.assertGreater(counters["summary_view_edges"], 0, counters)
            self.assertEqual(run_cmd(exe, expected=None).returncode, 42)

        def test_cross_package_rejects_without_view_emits_fixit_and_passes_with_explicit_view(
            self,
        ) -> None:
            ws = self.root / "xpkg"
            pkg_lib = ws / "pkg_lib"
            pkg_app = ws / "pkg_app"
            plan = ws / "source_plan.toml"
            exe = self.root / f"xpkg_bin{EXE}"

            def write_lib(explicit_view: bool, extra_body: str = "return self.a;") -> None:
                sig = "pub fn Pair.bump_a(self: &mut Self.{ a }): i32" if explicit_view else "pub mut fn Pair.bump_a(): i32"
                write_tree(
                    pkg_lib,
                    {
                        "src/lib.agni": (
                            "module lib;\n\n"
                            "pub struct Pair {\n"
                            "    pub a: i32;\n"
                            "    pub b: i32;\n"
                            "}\n\n"
                            f"{sig} {{\n"
                            "    self.a += 1;\n"
                            "    return self.a;\n"
                            "}\n\n"
                            "pub fn Pair.internal_helper(): i32 {\n"
                            f"    {extra_body}\n"
                            "}\n"
                        ),
                    },
                )

            write_lib(explicit_view=False)
            write_tree(
                pkg_app,
                {
                    "src/main.agni": (
                        "module main;\n"
                        "import lib::Pair;\n\n"
                        "fn main(): i32 {\n"
                        "    var p = Pair { a: 10, b: 30 };\n"
                        "    let rb = &p.b;\n"
                        "    let va = p.bump_a();\n"
                        "    return va + *rb;\n"
                        "}\n"
                    ),
                },
            )
            plan.write_text(
                'schema_version = 2\n'
                'entry_package = "p_app"\n'
                'profiles = ["dev"]\n'
                '[[packages]]\n'
                'id = "p_lib"\n'
                f'root = {json.dumps(pkg_lib.as_posix())}\n'
                'source_root = "src"\n'
                'entry = "src/lib.agni"\n'
                'name = "lib"\n'
                'version = "0.1.0"\n'
                '[[packages]]\n'
                'id = "p_app"\n'
                f'root = {json.dumps(pkg_app.as_posix())}\n'
                'source_root = "src"\n'
                'entry = "src/main.agni"\n'
                'name = "app"\n'
                'version = "0.1.0"\n'
                '[packages.dependencies]\n'
                'lib = "p_lib"\n',
                encoding="utf-8",
            )

            # Cross-package without explicit .{a}: rejected with E0202 + publisher fix-it!
            rej = run_cmd(
                AGNI_EXE,
                "check",
                pkg_app / "src" / "main.agni",
                "--source-plan",
                plan,
                expected=1,
            )
            self.assertIn("E0202", rej.stderr)
            self.assertIn(".{a}", rej.stderr)
            self.assertIn("package-scoped", rej.stderr)

            # Explicit `.{ a }` on pkg_lib enables cross-package disjoint borrow!
            write_lib(explicit_view=True)
            run_cmd(
                AGNI_EXE,
                "build",
                pkg_app / "src" / "main.agni",
                "--source-plan",
                plan,
                "--cache-root",
                ws / ".agni",
                "-o",
                exe,
            )
            self.assertEqual(run_cmd(exe, expected=None).returncode, 41)

            # Unannotated `internal_helper` body edit must not invalidate app summary via external view.
            write_lib(explicit_view=True, extra_body="return self.a + self.b;")
            tim = ws / "tim.json"
            run_cmd(
                AGNI_EXE,
                "build",
                pkg_app / "src" / "main.agni",
                "--source-plan",
                plan,
                "--cache-root",
                ws / ".agni",
                "--timings",
                tim,
                "-o",
                exe,
            )
            c = json.loads(tim.read_text(encoding="utf-8"))["counters"]
            self.assertEqual(c["units_summarized"], 1, c)

        def test_incremental_callee_view_edit_invalidates_same_pkg_caller(self) -> None:
            proj = self.root / "inc_view"
            cache_dir = proj / ".agni"
            exe = self.root / f"inc_view_bin{EXE}"

            def write_proj(reads_b: bool) -> None:
                ret = "return self.a + self.b;" if reads_b else "return self.a;"
                write_tree(
                    proj,
                    {
                        "storage.agni": (
                            "module storage;\n\n"
                            "pub struct Pair {\n"
                            "    pub a: i32;\n"
                            "    pub b: i32;\n"
                            "}\n\n"
                            "pub fn Pair.read_a(): i32 {\n"
                            f"    {ret}\n"
                            "}\n"
                        ),
                        "main.agni": (
                            "module main;\n"
                            "import storage::Pair;\n\n"
                            "fn main(): i32 {\n"
                            "    var p = Pair { a: 12, b: 30 };\n"
                            "    let rb = &mut p.b;\n"
                            "    let va = p.read_a();\n"
                            "    *rb += va;\n"
                            "    return p.b;\n"
                            "}\n"
                        ),
                    },
                )

            write_proj(reads_b=False)
            run_cmd(AGNI_EXE, "build", proj / "main.agni", "--cache-root", cache_dir, "-o", exe)
            self.assertEqual(run_cmd(exe, expected=None).returncode, 42)

            # Widen callee to read self.b too -> incremental build must re-borrow-check main and fail E0202!
            write_proj(reads_b=True)
            bad = run_cmd(
                AGNI_EXE,
                "build",
                proj / "main.agni",
                "--cache-root",
                cache_dir,
                "-o",
                exe,
                expected=1,
            )
            self.assertIn("E0202", bad.stderr)

            # Revert -> compiles cleanly and matches cold build.
            write_proj(reads_b=False)
            run_cmd(
                AGNI_EXE,
                "build",
                proj / "main.agni",
                "--cache-root",
                cache_dir,
                "--verify-incremental",
                "-o",
                exe,
            )
            self.assertEqual(run_cmd(exe, expected=None).returncode, 42)

        def test_autoref_two_phase_vs_explicit_mut_borrow(self) -> None:
            proj = self.root / "autoref"
            exe = self.root / f"autoref_bin{EXE}"

            # Implicit autoref (even with extra whitespace / parens) uses two-phase borrow and succeeds.
            write_tree(
                proj,
                {
                    "main.agni": (
                        "module main;\n\n"
                        "struct Buf { val: i32; }\n"
                        "fn Buf.get_val(): i32 { return self.val; }\n"
                        "mut fn Buf.add_val(delta: i32): i32 {\n"
                        "    self.val += delta;\n"
                        "    return self.val;\n"
                        "}\n\n"
                        "fn main(): i32 {\n"
                        "    var b = Buf { val: 21 };\n"
                        "    return b\n"
                        "        .add_val(\n"
                        "            b.get_val()\n"
                        "        );\n"
                        "}\n"
                    ),
                },
            )
            run_cmd(AGNI_EXE, "build", proj / "main.agni", "-o", exe)
            self.assertEqual(run_cmd(exe, expected=None).returncode, 42)

            # Explicit `&mut b` passed to static method `Buf.add_val(&mut b, b.get_val())` rejects E0202.
            write_tree(
                proj,
                {
                    "main.agni": (
                        "module main;\n\n"
                        "struct Buf { val: i32; }\n"
                        "fn Buf.get_val(): i32 { return self.val; }\n"
                        "mut fn Buf.add_val(delta: i32): i32 {\n"
                        "    self.val += delta;\n"
                        "    return self.val;\n"
                        "}\n\n"
                        "fn main(): i32 {\n"
                        "    var b = Buf { val: 21 };\n"
                        "    return Buf::add_val(&mut b, b.get_val());\n"
                        "}\n"
                    ),
                },
            )
            res = run_cmd(AGNI_EXE, "check", proj / "main.agni", expected=1)
            self.assertIn("E0202", res.stderr)

            # Explicit `(&mut b).add_val(b.get_val())` also has autoref == false -> rejects E0202.
            write_tree(
                proj,
                {
                    "main.agni": (
                        "module main;\n\n"
                        "struct Buf { val: i32; }\n"
                        "fn Buf.get_val(): i32 { return self.val; }\n"
                        "mut fn Buf.add_val(delta: i32): i32 {\n"
                        "    self.val += delta;\n"
                        "    return self.val;\n"
                        "}\n\n"
                        "fn main(): i32 {\n"
                        "    var b = Buf { val: 21 };\n"
                        "    return (&mut b).add_val(b.get_val());\n"
                        "}\n"
                    ),
                },
            )
            res2 = run_cmd(AGNI_EXE, "check", proj / "main.agni", expected=1)
            self.assertIn("E0202", res2.stderr)

        def test_shipped_std_isolated_from_loose_build_and_fn_reorder(self) -> None:
            loose = self.root / "loose_std"
            tim = self.root / "loose_tim.json"
            exe = self.root / f"loose{EXE}"
            write_tree(
                loose,
                {
                    "main.agni": (
                        "module main;\n"
                        "import std::collection::ArrayList;\n\n"
                        "fn main(): i32 {\n"
                        "    var xs = ArrayList<i32>::new();\n"
                        "    xs.push(42);\n"
                        "    return xs[0];\n"
                        "}\n"
                    ),
                },
            )
            run_cmd(
                AGNI_EXE,
                "build",
                loose / "main.agni",
                "--cache-root",
                loose / ".agni",
                "--timings",
                tim,
                "-o",
                exe,
            )
            # In a loose build (`package_id == ""`), shipped `std` units are a distinct package, so
            # `std` -> `main` must never create package-internal inferred-view edges (`std` edges stay inside `std`).
            self.assertEqual(run_cmd(exe, expected=None).returncode, 42)
            c_loose = json.loads(tim.read_text(encoding="utf-8"))["counters"]

            # Function reorder + insertion + widened view in `storage.agni` must still invalidate `main.agni`.
            proj = self.root / "reorder"
            cache_dir = proj / ".agni"
            re_exe = self.root / f"reorder_bin{EXE}"

            def write_reordered(widen_and_reorder: bool) -> None:
                if not widen_and_reorder:
                    storage = (
                        "module storage;\n"
                        "pub struct Pair { pub a: i32; pub b: i32; }\n"
                        "pub fn Pair.read_a(): i32 { return self.a; }\n"
                    )
                else:
                    storage = (
                        "module storage;\n"
                        "pub struct Pair { pub a: i32; pub b: i32; }\n"
                        "pub fn added_top(): i32 { return 0; }\n"
                        "pub fn Pair.read_a(): i32 { return self.a + self.b; }\n"
                    )
                write_tree(
                    proj,
                    {
                        "storage.agni": storage,
                        "main.agni": (
                            "module main;\n"
                            "import storage::Pair;\n\n"
                            "fn main(): i32 {\n"
                            "    var p = Pair { a: 12, b: 30 };\n"
                            "    let rb = &mut p.b;\n"
                            "    let va = p.read_a();\n"
                            "    *rb += va;\n"
                            "    return p.b;\n"
                            "}\n"
                        ),
                    },
                )

            write_reordered(widen_and_reorder=False)
            run_cmd(AGNI_EXE, "build", proj / "main.agni", "--cache-root", cache_dir, "-o", re_exe)
            self.assertEqual(run_cmd(re_exe, expected=None).returncode, 42)

            write_reordered(widen_and_reorder=True)
            bad = run_cmd(
                AGNI_EXE,
                "build",
                proj / "main.agni",
                "--cache-root",
                cache_dir,
                "-o",
                re_exe,
                expected=1,
            )
            self.assertIn("E0202", bad.stderr, c_loose)

    return [("ReceiverViewTests", LOwn8ReceiverViewTests)]


def _section_capabilities_and_moves() -> list[tuple[str, type[unittest.TestCase]]]:
    """Regression tests for LC3 (capability opt-outs & redundant marker lint),
LC6 (opt-in public Copy/Plain promises & conditional generics), and HD-005."""
    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest

    ROOT = _AGNI_REPO_ROOT
    sys.path.insert(0, str(ROOT / "tests"))
    from host_timing import SCALE
    from schema_check import validate

    SCHEMA = json.loads((ROOT / "docs/diagnostics-1.2.schema.json").read_text(encoding="utf-8"))
    EXE = ".exe" if os.name == "nt" else ""
    CLI = Path(os.environ.get("AGNI_CLI") or (ROOT / "build-release" / f"agni{EXE}")).resolve()


    def apply_edit(text: str, fix: dict) -> str:
        data = text.encode("utf-8")
        edit = fix["edits"][0]
        out = data[:edit["start_byte"]] + edit["replacement"].encode("utf-8") + data[edit["end_byte"]:]
        return out.decode("utf-8")


    class Lc3Lc6Tests(unittest.TestCase):
        def run_check(self, source: str, *, lint: bool = False, extra_env: dict | None = None,
                      extra_files: dict[str, str] | None = None):
            with tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                main_path = root / "main.agni"
                main_path.write_bytes(source.encode("utf-8"))
                if extra_files:
                    for rel, body in extra_files.items():
                        p = root / rel
                        p.parent.mkdir(parents=True, exist_ok=True)
                        p.write_bytes(body.encode("utf-8"))
                env = dict(os.environ)
                env.setdefault("AGNI_DAEMON", "off")
                if extra_env:
                    env.update(extra_env)
                args = [str(CLI), "check", str(main_path),
                        "--module-root", str(root),
                        "--format", "json", "--diagnostics-version", "1.2"]
                if lint:
                    args.append("--lint")
                res = subprocess.run(args, cwd=root, capture_output=True, text=True,
                                     env=env, timeout=90 * SCALE)
                self.assertIn(res.returncode, (0, 1), (res.returncode, res.stderr, res.stdout))
                data = json.loads(res.stdout)
                validate(data, SCHEMA)
                return res.returncode, data, root

        def expect_error(self, source: str, code: str, *, needle: str | None = None,
                         origin_role: str | None = None, extra_env: dict | None = None,
                         extra_files: dict[str, str] | None = None):
            rc, data, _ = self.run_check(source, extra_env=extra_env, extra_files=extra_files)
            self.assertEqual(rc, 1, data)
            matches = [d for d in data["diagnostics"] if d["code"] == code]
            self.assertTrue(matches, (code, data["diagnostics"]))
            d = matches[0]
            if needle:
                self.assertIn(needle, d["message"], d)
            if origin_role:
                roles = [o["role"] for o in d.get("origin", [])]
                self.assertIn(origin_role, roles, d)
            return d

        def test_lc3_opt_out_share_transfer_reload_safe_copy(self):
            # Basic opt-outs in head & statement form work and block the capability with opt-out location.
            for cap, bound_fn, err_code in (
                ("Share", "fn need<T: Share>(x: &T) {}", "E0863"),
                ("Transfer", "fn need<T: Transfer>(x: own T) {}", "E0863"),
                ("ReloadSafe", "fn need<T: ReloadSafe>(x: &T) {}", "E0864"),
            ):
                src = (
                    "module main;\n"
                    f"struct Box: not {cap} {{ x: i32; }}\n"
                    f"{bound_fn}\n"
                    "fn probe(b: own Box) { need(b); }\n" if cap == "Transfer" else
                    "module main;\n"
                    f"struct Box: not {cap} {{ x: i32; }}\n"
                    f"{bound_fn}\n"
                    "fn probe(b: &Box) { need(b); }\n"
                )
                d = self.expect_error(src, err_code, needle=f"opted out of {cap} at",
                                      origin_role="opt-out")
                self.assertIn(":2:", d["message"])

            copy_src = (
                "module main;\n"
                "struct Token { v: i32; }\n"
                "Token impl not Copy;\n"
                "fn dup<T: Copy>(x: T): T { return x; }\n"
                "fn probe(t: Token) { dup(t); }\n"
            )
            self.expect_error(copy_src, "E0102", needle="opted out of Copy at")

        def test_lc3_invalid_opt_outs_and_contradictions(self):
            self.expect_error("module main; struct S: unsafe not Share { x: i32; } fn main() {}",
                              "E0003")
            self.expect_error("module main; struct S: not unsafe Share { x: i32; } fn main() {}",
                              "E0003")
            self.expect_error("module main; struct S: not Plain { x: i32; } fn main() {}",
                              "E0863")
            self.expect_error("module main; interface I {} struct S: not I { x: i32; } fn main() {}",
                              "E0863")
            self.expect_error(
                "module main;\n"
                "/// SAFETY: test\n"
                "struct S: unsafe Share, not Share { x: i32; }\n"
                "fn main() {}",
                "E0418",
            )
            self.expect_error(
                "module main;\n"
                "pub struct S: Copy, not Copy { pub x: i32; }\n"
                "fn main() {}",
                "E0418",
            )

        def test_lc3_redundant_unsafe_lint_and_autofix(self):
            src = (
                "module main;\n"
                "/// SAFETY: pure integer.\n"
                "struct Pure { x: i32; }\n"
                "/// SAFETY: pure integer.\n"
                "Pure impl unsafe Share;\n"
                "/// SAFETY: raw pointer really needs override.\n"
                "struct Raw: unsafe Transfer { p: u8*; }\n"
                "fn main() {}\n"
            )
            rc, data, _ = self.run_check(src, lint=True)
            self.assertEqual(rc, 0, data)
            w930 = [d for d in data["diagnostics"] if d["code"] == "W0930"]
            self.assertEqual(len(w930), 1, w930)
            self.assertIn("Pure", w930[0]["message"])
            self.assertTrue(w930[0]["fixes"], w930[0])
            fixed = apply_edit(src, w930[0]["fixes"][0])
            rc2, data2, _ = self.run_check(fixed, lint=True)
            self.assertEqual(rc2, 0, data2)
            self.assertFalse([d for d in data2["diagnostics"] if d["code"] == "W0930"], data2)

        def test_lc3_stdlib_async_sql_optout_and_strict_shipped_std(self):
            # FixedBitSet & Handle now infer Share/Transfer/ReloadSafe structurally without overrides.
            ok_src = (
                "module main;\n"
                "import std::collection::fixed_bit_set::FixedBitSet;\n"
                "import std::collection::store::Handle;\n"
                "fn check_all<T: Share + Transfer + ReloadSafe>() {}\n"
                "fn main() { check_all<FixedBitSet<64>>(); check_all<Handle<i32>>(); }\n"
            )
            rc, data, _ = self.run_check(ok_src)
            self.assertEqual(rc, 0, data)
            # AsyncConnection opts out of Share while still Transfer.
            async_transfer = (
                "module main;\n"
                "import std::sql::async_sql::AsyncConnection;\n"
                "fn need_transfer<T: Transfer>() {}\n"
                "fn main() { need_transfer<AsyncConnection>(); }\n"
            )
            rc_at, data_at, _ = self.run_check(async_transfer)
            self.assertEqual(rc_at, 0, data_at)
            async_share = (
                "module main;\n"
                "import std::sql::async_sql::AsyncConnection;\n"
                "fn need_share<T: Share>() {}\n"
                "fn main() { need_share<AsyncConnection>(); }\n"
            )
            self.expect_error(async_share, "E0863", needle="opted out of Share at",
                              origin_role="opt-out")
            # Shipped std modules (e.g. std::task) now compile cleanly with zero redundant markers.
            rc_std, data_std, _ = self.run_check(
                "module main;\nimport std::task;\nfn main() {}\n",
            )
            self.assertEqual(rc_std, 0, data_std)
            self.assertEqual(data_std["diagnostics"], [], data_std["diagnostics"])

        def test_lc6_promises_validation_and_generics(self):
            # Valid pub Copy & Plain promises (list, statement, enum, conditional generics).
            ok_src = (
                "module main;\n"
                "pub struct Point: Copy, Plain { pub x: i32; pub y: i32; }\n"
                "pub enum Mode: Copy { Fast, Slow { v: u32 } }\n"
                "pub struct Pair<T> { pub a: T; pub b: T; }\n"
                "Pair<T: Copy> impl Copy;\n"
                "Pair<T: Plain> impl Plain;\n"
                "fn need_copy<T: Copy>() {}\n"
                "fn need_plain<T: Plain>() {}\n"
                "fn main() {\n"
                "    need_copy<Point>();\n"
                "    need_plain<Point>();\n"
                "    need_copy<Mode>();\n"
                "    need_copy<Pair<i32>>();\n"
                "    need_plain<Pair<u32>>();\n"
                "}\n"
            )
            rc, data, _ = self.run_check(ok_src)
            self.assertEqual(rc, 0, data)
            # Cannot assert Copy or Plain unsafely.
            self.expect_error("module main; pub struct P: unsafe Copy { pub x: i32; } fn main() {}",
                              "E0102")
            self.expect_error("module main; pub struct P: unsafe Plain { pub x: i32; } fn main() {}",
                              "E0832")
            # Invalid Copy promise rejected at declaration.
            self.expect_error(
                "module main; pub struct Bad: Copy { x: own i32; } fn main() {}",
                "E0102", needle="cannot satisfy `impl Copy`",
            )
            # Invalid Plain promise (concrete padding & enum) rejected at declaration.
            self.expect_error(
                "module main; pub struct BadPad: Plain { pub a: u8; pub b: u32; } fn main() {}",
                "E0832", needle="cannot satisfy `impl Plain`",
            )
            self.expect_error(
                "module main; pub enum BadEnum: Plain { A } fn main() {}",
                "E0832", needle="cannot satisfy `impl Plain`",
            )
            # Generic padding must be caught AT DECLARATION even with no failing instantiation!
            self.expect_error(
                "module main;\n"
                "pub struct GenPad<T> { pub tag: u8; pub val: T; }\n"
                "GenPad<T: Plain> impl Plain;\n"
                "fn main() {}\n",
                "E0832", needle="padding",
            )
            # Conditional Copy violation when instantiated with non-Copy arg.
            self.expect_error(
                "module main;\n"
                "pub struct Pair<T> { pub a: T; pub b: T; }\n"
                "Pair<T: Copy> impl Copy;\n"
                "fn need<T: Copy>() {}\n"
                "fn main() { need<Pair<own i32>>(); }\n",
                "E0102",
            )

        def test_lc6_strict_withholding_preview_and_snapshot_parity(self):
            dep_src = (
                "module dep;\n"
                "pub struct PublicPlain { pub x: i32; }\n"
                "pub struct PromisedCopy: Copy { pub x: i32; }\n"
            )
            user_unpromised_copy = (
                "module main;\n"
                "import dep;\n"
                "struct Priv { x: i32; }\n"
                "fn need_copy<T: Copy>() {}\n"
                "fn main() { need_copy<Priv>(); need_copy<dep::PublicPlain>(); }\n"
            )
            # Unconditional strict enforcement: private struct infers Copy/Plain; unpromised pub fails by default.
            self.expect_error(
                user_unpromised_copy, "E0102",
                needle="public type without `impl Copy`",
                extra_files={"dep.agni": dep_src},
            )
            user_unpromised_plain = (
                "module main;\n"
                "import dep;\n"
                "struct Priv { x: i32; }\n"
                "fn need_plain<T: Plain>() {}\n"
                "fn main() { need_plain<Priv>(); need_plain<dep::PromisedCopy>(); }\n"
            )
            self.expect_error(
                user_unpromised_plain, "E0832",
                needle="public type without `impl Plain`",
                extra_files={"dep.agni": dep_src},
            )
            # Preview mode emits W0931 on eligible unpromised pub types.
            rc_prev, data_prev, _ = self.run_check(
                "module main;\npub struct Missed { pub x: i32; }\nfn main() {}\n",
                extra_env={"AGNI_PREVIEW_CAPABILITY_PROMISES": "1"},
            )
            self.assertEqual(rc_prev, 0, data_prev)
            w931 = [d for d in data_prev["diagnostics"] if d["code"] == "W0931"]
            self.assertEqual(len(w931), 2, w931)

        def test_hd005_borrow_exclusive_input_facts(self):
            # Call site (14192) & closure literal (15193) must populate place + contract origin.
            call_src = (
                "module main;\n"
                "fn apply<F: Fn(&i32): &mut i32>(f: F, x: &i32) {\n"
                "    let y = f(x);\n"
                "}\n"
                "fn main() {}\n"
            )
            d_call = self.expect_error(call_src, "E0204", origin_role="contract")
            self.assertEqual(d_call["rule"], "borrow.exclusive-input", d_call)
            self.assertEqual(d_call.get("attempted", {}).get("place"), "x", d_call)

            closure_lit_src = (
                "module main;\n"
                "fn main() {\n"
                "    let f = fn(x: &i32): &mut i32 => x;\n"
                "}\n"
            )
            d_cls = self.expect_error(closure_lit_src, "E0204", origin_role="contract")
            self.assertEqual(d_cls["rule"], "borrow.exclusive-input", d_cls)
            self.assertEqual(d_cls.get("attempted", {}).get("place"), "x", d_cls)

        def test_std_snapshot_optout_and_strict_parity(self):
            with tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                cache = root / "std-cache"
                main_source = root / "main.agni"
                main_source.write_bytes((
                    "module main;\n"
                    "import std::collection::fixed_bit_set::FixedBitSet;\n"
                    "import std::collection::store::Handle;\n"
                    "fn check_all<T: Share + Transfer + ReloadSafe>() {}\n"
                    "fn main() { check_all<FixedBitSet<64>>(); check_all<Handle<i32>>(); }\n"
                ).encode("utf-8"))
                env = dict(os.environ, AGNI_DAEMON="off", AGNI_STD_CACHE=str(cache))
                # Cold build publishes std.agnimod; warm build hits it with same capability semantics.
                for expected_hit in (0, 1):
                    timings = root / f"timings_{expected_hit}.json"
                    args = [str(CLI), "build", str(main_source), "-o", str(root / f"app{EXE}"),
                            "--cache-root", str(root / f"cache_{expected_hit}"),
                            "--timings", str(timings), "--format", "json", "--diagnostics-version", "1.2"]
                    res = subprocess.run(args, cwd=root, capture_output=True, text=True, env=env,
                                         timeout=90 * SCALE)
                    self.assertEqual(res.returncode, 0, res.stderr + res.stdout)
                    counters = json.loads(timings.read_text(encoding="utf-8"))["counters"]
                    self.assertEqual(counters["std_snapshot_hit"], expected_hit, counters)

                # Check opt-out behavior under warm std.agnimod for AsyncConnection (check-only, no vendor link).
                sql_source = root / "sql_check.agni"
                sql_source.write_bytes((
                    "module main;\n"
                    "import std::sql::async_sql::AsyncConnection;\n"
                    "fn need_transfer<T: Transfer>() {}\n"
                    "fn need_share<T: Share>(c: &T) {}\n"
                    "fn ok_use() { need_transfer<AsyncConnection>(); }\n"
                    "fn bad_use(c: &AsyncConnection) { need_share(c); }\n"
                ).encode("utf-8"))
                res_bad = subprocess.run(
                    [str(CLI), "check", str(sql_source), "--format", "json", "--diagnostics-version", "1.2"],
                    cwd=root, capture_output=True, text=True, env=env, timeout=90 * SCALE,
                )
                self.assertEqual(res_bad.returncode, 1, res_bad.stdout)
                d_bad = json.loads(res_bad.stdout)["diagnostics"]
                e863 = [d for d in d_bad if d["code"] == "E0863"]
                self.assertTrue(e863, d_bad)
                self.assertIn("opted out of Share at", e863[0]["message"])

        def test_lc6_review_regressions(self):
            # 1 & 2. Strict mode: anonymous tuples stay Copy/Plain & `impl Plain` implies `Copy`.
            strict_env = {"AGNI_STRICT_CAPABILITY_PROMISES": "1"}
            ok_strict = (
                "module main;\n"
                "pub struct OnlyPlain: Plain { pub x: i32; }\n"
                "pub struct Wrap<T> { pub v: T; }\n"
                "Wrap<T: Plain> impl Plain;\n"
                "fn need_copy<T: Copy>() {}\n"
                "fn need_plain<T: Plain>() {}\n"
                "fn main() {\n"
                "    need_copy<(i32, OnlyPlain)>();\n"
                "    need_plain<(i32, OnlyPlain)>();\n"
                "    need_copy<OnlyPlain>();\n"
                "    need_copy<Wrap<OnlyPlain>>();\n"
                "}\n"
            )
            rc, data, _ = self.run_check(ok_strict, extra_env=strict_env)
            self.assertEqual(rc, 0, data)

            # 3. Swapped generic type parameters inside nested field instance (`Inner<Q, P>`).
            swap_ok = (
                "module main;\n"
                "pub struct Inner<A, B> { pub x: A; pub y: B; }\n"
                "Inner<A: Copy, B: Copy> impl Copy;\n"
                "pub struct Outer<P, Q> { pub inner: Inner<Q, P>; }\n"
                "Outer<P: Copy, Q: Copy> impl Copy;\n"
                "fn need<T: Copy>() {}\n"
                "fn main() { need<Outer<i32, i64>>(); }\n"
            )
            rc2, data2, _ = self.run_check(swap_ok)
            self.assertEqual(rc2, 0, data2)
            swap_bad = (
                "module main;\n"
                "pub struct Inner<A, B> { pub x: A; pub y: B; }\n"
                "pub struct Outer<P, Q> { pub inner: Inner<Q, P>; }\n"
                "Outer<P: Copy, Q> impl Copy;\n"
                "fn main() {}\n"
            )
            self.expect_error(swap_bad, "E0102")

            # 4. marker_need_plain inside Copy promise + conditional enum Copy needs.
            plain_need_bad = (
                "module main;\n"
                "pub struct NeedPlain<T> { pub v: T; }\n"
                "NeedPlain<T: Plain> impl Copy;\n"
                "pub struct Outer<U> { pub w: NeedPlain<U>; }\n"
                "Outer<U: Copy> impl Copy;\n"
                "fn main() {}\n"
            )
            self.expect_error(plain_need_bad, "E0102")
            enum_cond = (
                "module main;\n"
                "pub enum Boxed<T> { Some { v: T }, None }\n"
                "Boxed<T: Copy> impl Copy;\n"
                "pub struct Holder<U> { pub e: Boxed<U>; }\n"
                "Holder<U> impl Copy;\n"
                "fn main() {}\n"
            )
            self.expect_error(enum_cond, "E0102")

            # 5. Parametric tuple padding rejected at declaration; balanced tuple allowed.
            self.expect_error(
                "module main;\n"
                "pub struct TupPad<T> { pub v: (u8, T); }\n"
                "TupPad<T: Plain> impl Plain;\n"
                "fn main() {}\n",
                "E0832", needle="padding",
            )
            rc3, data3, _ = self.run_check(
                "module main;\n"
                "pub struct TupGood<T> { pub v: (T, T); }\n"
                "TupGood<T: Plain> impl Plain;\n"
                "fn main() {}\n"
            )
            self.assertEqual(rc3, 0, data3)

            # 6. <linear T> generic parameter cannot satisfy unbounded impl Copy.
            self.expect_error(
                "module main;\n"
                "pub struct LinBox<linear T> { pub x: i32; }\n"
                "LinBox<T> impl Copy;\n"
                "fn main() {}\n",
                "E0102", needle="linear",
            )

            # 7. Non-identity recursive self-instantiation (`Node<u8*>`) is NOT marked redundant W0930.
            non_id_src = (
                "module main;\n"
                "/// SAFETY: raw pointer node.\n"
                "struct Node<T>: unsafe Share { next: (own Node<u8*>)?; v: T; }\n"
                "fn main() {}\n"
            )
            rc4, data4, _ = self.run_check(non_id_src, lint=True)
            self.assertEqual(rc4, 0, data4)
            self.assertFalse([d for d in data4["diagnostics"] if d["code"] == "W0930"], data4)

    return [("Lc3Lc6Tests", Lc3Lc6Tests)]


def _section_unsafe_containers() -> list[tuple[str, type[unittest.TestCase]]]:
    """LC4a audit tests: unsafe generic containers, erased owners, cross-thread handoffs, and drop counts."""

    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest


    class Lc4aAuditTests(unittest.TestCase):
        def setUp(self):
            work = tempfile.TemporaryDirectory(prefix="lc4a-")
            self.addCleanup(work.cleanup)
            self.root = Path(work.name)
            self.env = dict(
                os.environ,
                AGNI_DAEMON="off",
                AGNI_STD_CACHE=str(self.root / "std-cache"),
                AGNI_INTERNAL_SINK_CHECK="",
                AGNI_INTERNAL_BORROW_SMALL="",
            )
            self.env.pop("CRUX_DAEMON", None)

        def invoke(self, *args, **env):
            return subprocess.run(
                [str(COMPILER), *args],
                cwd=self.root,
                env={**self.env, **env},
                capture_output=True,
                text=True,
                timeout=120,
            )

        def check_ok(self, source):
            path = self.root / "main.agni"
            path.write_text(source, encoding="utf-8")
            res = self.invoke("check", str(path), "--format", "json", "--diagnostics-version", "1.2")
            self.assertEqual(res.returncode, 0, (source, res.stdout, res.stderr))

        def check_reject(self, source, code, needle=""):
            path = self.root / "main.agni"
            path.write_text(source, encoding="utf-8")
            res = self.invoke("check", str(path), "--format", "json", "--diagnostics-version", "1.2")
            self.assertNotEqual(res.returncode, 0, ("expected reject", source, res.stdout))
            report = json.loads(res.stdout)
            errors = [d for d in report["diagnostics"] if d["severity"] == "error"]
            self.assertTrue(errors, report)
            self.assertIn(code, {d["code"] for d in errors}, report)
            if needle:
                self.assertTrue(any(needle in d["message"] for d in errors), report)

        def build_and_run(self, source, expected_exit=0, expected_stdout=None):
            src = self.root / "main.agni"
            exe = self.root / ("main.exe" if os.name == "nt" else "main")
            src.write_text(source, encoding="utf-8")
            res = self.invoke("build", str(src), "-o", str(exe), "--cache-root", str(self.root / "cache"))
            self.assertEqual(res.returncode, 0, (res.stdout, res.stderr))
            run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
            self.assertEqual(run.returncode, expected_exit, (run.stdout, run.stderr))
            if expected_stdout is not None:
                self.assertEqual(run.stdout.splitlines(), expected_stdout, run.stderr)
            return run

        def test_generic_containers_negative_non_transfer_handoff(self):
            cases = [
                ("ArrayList<Shared<u32>>", "var c = ArrayList<Shared<u32>>::new(); c.push(Shared::new(1 as u32));"),
                ("InlineList<Shared<u32>, 4>", "var c = InlineList<Shared<u32>, 4>::new(); discard c.try_push(Shared::new(1 as u32));"),
                ("SmallList<Shared<u32>, 4>", "var c = SmallList<Shared<u32>, 4>::new(); c.push(Shared::new(1 as u32));"),
                ("Deque<Shared<u32>>", "var c = Deque<Shared<u32>>::new(); c.push_back(Shared::new(1 as u32));"),
                ("Map<u32, Shared<u32>>", "var c = Map<u32, Shared<u32>>::new(); discard c.insert(1, Shared::new(2 as u32));"),
                ("OrderedMap<u32, Shared<u32>>", "var c = OrderedMap<u32, Shared<u32>>::new(); discard c.insert(1, Shared::new(2 as u32));"),
                ("FrozenList<Shared<u32>>", "var tmp = ArrayList<Shared<u32>>::new(); tmp.push(Shared::new(1 as u32)); let c = (move tmp).freeze();"),
                ("Store<Shared<u32>>", "var c = Store<Shared<u32>>::new(); discard c.insert(Shared::new(1 as u32));"),
            ]
            for label, init in cases:
                with self.subTest(container=label):
                    src = (
                        "module main;\n"
                        "import std::collection::ArrayList;\n"
                        "import std::collection::Deque;\n"
                        "import std::collection::FrozenList;\n"
                        "import std::collection::InlineList;\n"
                        "import std::collection::Map;\n"
                        "import std::collection::OrderedMap;\n"
                        "import std::collection::SmallList;\n"
                        "import std::collection::Store;\n"
                        "import std::shared::Shared;\n"
                        "import std::thread;\n"
                        "fn main() {\n"
                        f"    {init}\n"
                        "    let h = thread::start(fn [move c](): u32 => 0);\n"
                        "    discard (move h).join();\n"
                        "}\n"
                    )
                    self.check_reject(src, "E0863", "Transfer")

        def test_generic_containers_positive_and_drop_counts(self):
            src = """module main;
import std::collection::ArrayList;
import std::collection::Deque;
import std::collection::FrozenList;
import std::collection::InlineList;
import std::collection::Map;
import std::collection::OrderedMap;
import std::collection::OrderedSet;
import std::collection::SmallList;
import std::collection::Store;
import std::io;
import std::atomic::Atomic;
import std::ops;
import std::thread;

static DROPS: Atomic<u32> = Atomic::new(0);
static ORDER_ACC: Atomic<u32> = Atomic::new(0);

struct Item: ops::Eq, ops::Order {
    id: u32;
}

fn Item.eq(other: &Self): bool => self.id == other.id;
fn Item.compare(other: &Self): ops::Ordering {
    if (self.id < other.id) { return .less; }
    if (self.id > other.id) { return .greater; }
    return .equal;
}

drop fn Item(self: &mut Item) {
    let prev = DROPS.fetch_add_wrapping(1);
    discard prev;
    let cur = ORDER_ACC.load();
    ORDER_ACC.store(cur *% 10 +% self.id);
}

fn main(): i32 {
    // ArrayList: push 1,2,3, pop 3, drop remaining 1,2 in forward order -> 12
    {
        var al = ArrayList<Item>::new();
        al.push(Item { id: 1 });
        al.push(Item { id: 2 });
        al.push(Item { id: 3 });
        if let popped = al.pop() {
            discard move popped;
        }
        let h = thread::start(fn [move al](): usize => al.len());
        if ((move h).join() != 2) { return 1; }
    }
    if (DROPS.load() != 3 || ORDER_ACC.load() != 312) { return 2; }

    // InlineList + SmallList spill + Deque + Map + OrderedMap + FrozenList + Store
    DROPS.store(0);
    ORDER_ACC.store(0);
    {
        var il = InlineList<Item, 4>::new();
        discard il.try_push(Item { id: 1 });
        discard il.try_push(Item { id: 2 });
    }
    if (DROPS.load() != 2 || ORDER_ACC.load() != 12) { return 3; }

    DROPS.store(0);
    {
        var sl = SmallList<Item, 2>::new();
        sl.push(Item { id: 1 });
        sl.push(Item { id: 2 });
        sl.push(Item { id: 3 }); // spills to heap
    }
    if (DROPS.load() != 3) { return 4; }

    DROPS.store(0);
    {
        var dq = Deque<Item>::new();
        dq.push_back(Item { id: 1 });
        dq.push_back(Item { id: 2 });
        dq.push_front(Item { id: 3 });
        if let f = dq.pop_front() { discard move f; }
    }
    if (DROPS.load() != 3) { return 5; }

    DROPS.store(0);
    {
        var mp = Map<u32, Item>::new();
        discard mp.insert(10, Item { id: 1 });
        discard mp.insert(20, Item { id: 2 });
        discard mp.remove(&10);
    }
    if (DROPS.load() != 2) { return 6; }

    DROPS.store(0);
    {
        var om = OrderedMap<Item, Item>::new();
        discard om.insert(Item { id: 1 }, Item { id: 2 });
        discard om.insert(Item { id: 3 }, Item { id: 4 });
    }
    if (DROPS.load() != 4) { return 7; }

    DROPS.store(0);
    {
        var fl_src = ArrayList<Item>::new();
        fl_src.push(Item { id: 1 });
        fl_src.push(Item { id: 2 });
        let fl = (move fl_src).freeze();
        if (fl.len() != 2) { return 8; }
    }
    if (DROPS.load() != 2) { return 9; }

    DROPS.store(0);
    {
        var st = Store<Item>::new();
        let k1 = st.insert(Item { id: 1 });
        let k2 = st.insert(Item { id: 2 });
        if let removed = st.remove(k1) { discard move removed; }
        if (st.get(k2) == null) { return 10; }
    }
    if (DROPS.load() != 2) { return 11; }

    discard io::println("ok");
    return 0;
}
"""
            self.build_and_run(src, expected_exit=0, expected_stdout=["ok"])

        def test_arena_contracts(self):
            # Arena is !Share
            self.check_reject(
                """module main;
import std::memory::AllocRef;
import std::memory::Arena;
import std::thread;
fn main() {
    let arena = Arena::new(AllocRef::heap());
    thread::scope(fn(s: &thread::Scope) {
        let h = s.start(fn(): usize {
            let _a = &arena;
            return 1;
        });
        discard (move h).join();
    });
}
""",
                "E0863",
                "Transfer",
            )
            # Arena.create rejects types with destructors (NoDrop)
            self.check_reject(
                """module main;
import std::memory::AllocRef;
import std::memory::Arena;
struct Res { x: u32; }
drop fn Res(self: &mut Res) {}
fn main() {
    let arena = Arena::new(AllocRef::heap());
    discard arena.create(Res { x: 1 });
}
""",
                "E0102",
            )
            # Arena Transfer + multiple create() borrows
            self.build_and_run(
                """module main;
import std::memory::AllocRef;
import std::memory::Arena;
import std::thread;
struct Node { val: u32; }
fn main(): i32 {
    let arena = Arena::new(AllocRef::heap());
    let a = arena.create(Node { val: 10 });
    let b = arena.create(Node { val: 32 });
    a.val += b.val;
    if (a.val != 42) { return 1; }
    let h = thread::start(fn [move arena](): u32 {
        let c = arena.create(Node { val: 7 });
        return c.val;
    });
    if ((move h).join() != 7) { return 2; }
    return 0;
}
""",
                expected_exit=0,
            )

        def test_sync_and_thread_handoffs(self):
            # Non-Share inside AtomicShared fails thread::start
            self.check_reject(
                """module main;
import std::cell::Cell;
import std::sync::AtomicShared;
import std::thread;
fn main() {
    let x = AtomicShared::new(Cell::new(1 as u32));
    let h = thread::start(fn [move x](): u32 => x.get().get());
    discard (move h).join();
}
""",
                "E0863",
            )
            # Non-Transfer inside Mutex/RwLock/Once/mpsc/MainThread fails Transfer
            for label, body in [
                ("Mutex<Shared<u32>>", "let x = Mutex::new(Shared::new(1 as u32));"),
                ("RwLock<Shared<u32>>", "let x = RwLock::new(Shared::new(1 as u32));"),
                ("Once<Shared<u32>>", "let x: Once<Shared<u32>> = Once::new();"),
                ("Channel<Shared<u32>>", "let x = mpsc::channel<Shared<u32>>(2);"),
                ("MainThread<u32>", "let x = MainThread::new(1 as u32);"),
            ]:
                with self.subTest(sync=label):
                    self.check_reject(
                        "module main;\n"
                        "import std::shared::Shared;\n"
                        "import std::sync::Mutex;\n"
                        "import std::sync::Once;\n"
                        "import std::sync::RwLock;\n"
                        "import std::sync::mpsc;\n"
                        "import std::thread;\n"
                        "import std::thread::MainThread;\n"
                        "fn main() {\n"
                        f"    {body}\n"
                        "    let h = thread::start(fn [move x](): u32 => 0);\n"
                        "    discard (move h).join();\n"
                        "}\n",
                        "E0863",
                        "Transfer",
                    )

            # Positive + drop-count == 1 across AtomicShared, mpsc, JoinHandle unclaimed, Once
            self.build_and_run(
                """module main;
import std::atomic::Atomic;
import std::sync::AtomicShared;
import std::sync::Mutex;
import std::sync::Once;
import std::sync::RwLock;
import std::sync::mpsc;
import std::thread;
import std::time::Duration;

static DROPS: Atomic<u32> = Atomic::new(0);
static CHILD_DROPS: Atomic<u32> = Atomic::new(0);

struct Tracked { v: u32; }
drop fn Tracked(self: &mut Tracked) {
    discard DROPS.fetch_add_wrapping(1);
}

struct ChildTracked { v: u32; }
drop fn ChildTracked(self: &mut ChildTracked) {
    discard CHILD_DROPS.fetch_add_wrapping_explicit(1, .acq_rel);
}

fn main(): i32 {
    // AtomicShared multi-thread drop == 1
    {
        let a = AtomicShared::new(Tracked { v: 1 });
        let b = a.clone();
        let h = thread::start(fn [move b](): u32 => b.get().v);
        if ((move h).join() != 1) { return 1; }
    }
    if (DROPS.load() != 1) { return 2; }

    // mpsc channel drops queued unreceived value once
    DROPS.store(0);
    {
        let ch = mpsc::channel<Tracked>(4);
        discard ch.sender.send(Tracked { v: 9 });
    }
    if (DROPS.load() != 1) { return 3; }

    // JoinHandle unclaimed result drops once when handle and child finish
    CHILD_DROPS.store_explicit(0, .release);
    {
        let h = thread::start(fn(): ChildTracked => ChildTracked { v: 5 });
        discard move h;
    }
    var wait_ms: u32 = 0;
    while (CHILD_DROPS.load_explicit(.acquire) == 0 && wait_ms < 2000) {
        thread::sleep(Duration::from_millis(1));
        wait_ms += 1;
    }
    if (CHILD_DROPS.load_explicit(.acquire) != 1) { return 7; }

    // Once COMPLETE vs INCOMPLETE drop count:
    let once_done: Once<Tracked> = Once::new();
    let once_empty: Once<Tracked> = Once::new();
    DROPS.store(0);
    {
        let o1 = Once<Tracked>::new();
        discard o1.get_or_init(fn(): Tracked => Tracked { v: 3 });
        let o2 = Once<Tracked>::new();
        discard o2.is_completed();
    }
    if (DROPS.load() != 1) { return 4; }
    discard move once_done;
    discard move once_empty;

    // Mutex + RwLock drop count
    DROPS.store(0);
    {
        let mu = Mutex::new(Tracked { v: 11 });
        let rw = RwLock::new(Tracked { v: 12 });
        let g1 = mu.lock();
        let g2 = rw.read();
        if (g1.get().v + g2.get().v != 23) { return 5; }
    }
    if (DROPS.load() != 2) { return 6; }
    return 0;
}
""",
                expected_exit=0,
            )

        def test_erased_owners_and_soundness_fixes(self):
            # 1. Response.chunked rejects unverified non-Transfer ChunkProducer (requires TransferChunkProducer)
            self.check_reject(
                """module main;
import std::collection::ArrayList;
import std::http::message::ChunkPoll;
import std::http::message::Response;
import std::shared::Shared;
fn main() {
    let s = Shared::new(1 as u32);
    discard Response::chunked(
        200,
        "text/plain",
        new fn [move s](buf: &mut ArrayList<u8>): ChunkPoll {
            discard s.get();
            discard buf;
            return .done;
        }
    );
}
""",
                "E0102",
                "TransferChunkProducer",
            )
            # 2. TransferChunkProducer / Response.chunked_transfer rejects non-Transfer closure
            self.check_reject(
                """module main;
import std::collection::ArrayList;
import std::http::message::ChunkPoll;
import std::http::message::Response;
import std::shared::Shared;
fn main() {
    let s = Shared::new(1 as u32);
    discard Response::chunked_transfer(
        200,
        "text/plain",
        fn [move s](buf: &mut ArrayList<u8>): ChunkPoll {
            discard s.get();
            discard buf;
            return .done;
        }
    );
}
""",
                "E0863",
                "Transfer",
            )
            # 3. TransferUpgradeCallback / Response.upgrade_transfer rejects non-Transfer closure
            self.check_reject(
                """module main;
import std::context::Context;
import std::http::message::Response;
import std::http::message::UpgradeStream;
import std::shared::Shared;
fn main() {
    let s = Shared::new(1 as u32);
    discard Response::upgrade_transfer(
        101,
        fn [move s](_us: &mut UpgradeStream, _ctx: &Context) {
            discard s.get();
        }
    );
}
""",
                "E0863",
                "Transfer",
            )
            # 4. RawUpgradeAdapter is !Transfer and from_ref is pub(std) (cannot be called from user code)
            self.check_reject(
                """module main;
import std::http::websocket::transport::RawUpgradeAdapter;
import std::thread;
fn check_transfer(a: RawUpgradeAdapter) {
    let h = thread::start(fn [move a](): u32 => 0);
    discard (move h).join();
}
fn main() {}
""",
                "E0863",
                "Transfer",
            )
            self.check_reject(
                """module main;
import std::http::message::UpgradeStream;
import std::http::websocket::transport::RawUpgradeAdapter;
fn escape(u: &mut UpgradeStream): RawUpgradeAdapter {
    return RawUpgradeAdapter::from_ref(u);
}
fn main() {}
""",
                "E0111",
            )
            # 5. Check FakeServer + Dialect + Pool (post-L5.7 std::sql decoupling)
            self.check_ok(
                """module main;
import std::sql::dialect::Dialect;
import std::sql::pool::Pool;
import std::sql::pool::PoolConfig;
import std::sql::testing::FakeServer;

fn main() {
    let srv = FakeServer::new(Dialect::mysql);
    let cloned = srv.clone();
    discard cloned.pool(PoolConfig::default());
}
"""
            )
            # 6. Positive runtime: TransferChunkProducer + AllocRef.shared drop count
            self.build_and_run(
                """module main;
import std::atomic::Atomic;
import std::collection::ArrayList;
import std::http::message::ChunkPoll;
import std::http::message::Response;
import std::http::message::ResponseBody;
import std::memory::AllocRef;
import std::memory::core::Heap;
import std::memory::testing::Counting;
import std::sync::AtomicShared;
import std::thread;

fn main(): i32 {
    // Response created with Response.chunked_transfer is Transfer and runnable across threads
    let counter = AtomicShared::new(Atomic<u32>::new(0));
    let c2 = counter.clone();
    let resp = Response::chunked_transfer(
        200,
        "text/plain",
        fn [move c2](_buf: &mut ArrayList<u8>): ChunkPoll {
            discard c2.get().fetch_add_wrapping(1);
            return .done;
        }
    );
    if (resp.status.code != 200) { return 1; }
    let h = thread::start(fn [move resp](): u32 {
        var r = move resp;
        var buf = ArrayList<u8>::new();
        match &mut r.body {
            .stream { produce } => {
                discard produce.next(&mut buf);
            },
            _ => { return 2; },
        }
        return 0;
    });
    if ((move h).join() != 0) { return 5; }
    if (counter.get().load() != 1) { return 6; }

    // AllocRef.shared drop count and allocation tracking
    let alloc_arc = AtomicShared::new(Counting<Heap>::new(Heap {}));
    {
        let aref = AllocRef::shared(alloc_arc.clone());
        var list = ArrayList<u32>::using(move aref);
        list.push(42);
        if (list[0] != 42) { return 3; }
    }
    if (alloc_arc.get().live_blocks() != 0) { return 4; }
    return 0;
}
""",
                expected_exit=0,
            )

    return [("Lc4aAuditTests", Lc4aAuditTests)]


def _section_sealed_contracts() -> list[tuple[str, type[unittest.TestCase]]]:
    """LC5 Part 1 tests: Unique<T>, Region, StableList, and container migrations."""

    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest

    ROOT = _AGNI_REPO_ROOT


    def _default_compiler() -> Path:
        if len(sys.argv) > 1 and sys.argv[1] and not sys.argv[1].startswith("-"):
            return get_compiler()
        exe = "agni.exe" if os.name == "nt" else "agni"
        for build_dir in ("build-release", "build", "build-debug"):
            candidate = ROOT / build_dir / exe
            if candidate.is_file():
                return candidate.resolve()
        return (ROOT / "build-release" / exe).resolve()


    COMPILER = get_compiler()


    class Lc5SealedContractsTests(unittest.TestCase):
        def setUp(self):
            work = tempfile.TemporaryDirectory(prefix="lc5-")
            self.addCleanup(work.cleanup)
            self.root = Path(work.name)
            self.env = dict(
                os.environ,
                AGNI_DAEMON="off",
                AGNI_STD_CACHE=str(self.root / "std-cache"),
                AGNI_INTERNAL_SINK_CHECK="",
                AGNI_INTERNAL_BORROW_SMALL="",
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

move fn Token.consume(): i32 {
    return self.v;
}

fn main(): i32 {
    let layout = memory::Layout::of<i32>();
    let heap = memory::Heap {};
    let block = match heap.alloc(layout) {
        ok(p) => p,
        err(_) => { return 1; }
    };
    unsafe {
        let p = memory::transmute<i32*>(block);
        p.write(10);
        var u = Unique<i32>::new_unchecked(p);
        if (*u.as_ptr() != 10) { return 2; }
        *u.as_mut_ptr() = 21;

        check_share(&u);
        let u_ptr = (move u).into_raw();
        let u2 = Unique<i32>::new_unchecked(u_ptr);
        let h = thread::start(fn [move u2](): i32 {
            let p2 = move u2;
            unsafe {
                let got = *p2.as_ptr();
                let raw = (move p2).into_raw();
                memory::Heap {}.free(memory::transmute<u8*>(raw), memory::Layout::of<i32>());
                return got;
            }
        });
        let joined = (move h).join();
        if (joined != 21) { return 3; }

        let d = Unique<i32>::dangling();
        if (d.as_ptr().addr() != memory::align_of<i32>()) { return 4; }
        discard (move d).into_raw();

        // Unique<Token> accepts linear T and releases cleanly via into_raw.
        var tok_slot = Token { v: 21 };
        let ut = Unique<Token>::new_unchecked(&raw mut tok_slot);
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
    let u = Unique<i32>::dangling();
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
    let u = Unique<Cell<i32>>::dangling();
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
    let u = Unique<Shared<i32>>::dangling();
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
    let _u = Unique<Token>::dangling();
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
move fn Token.consume(): i32 { return self.v; }

fn main(): i32 {
    var sl = SmallList<i32, 2>::new();
    sl.push(10);
    sl.push(12);
    sl.push(20); // spills to heap Unique<i32>
    let sum = sl[0] + sl[1] + sl[2];
    if (sum != 42) { return 1; }

    let h = thread::start(fn [move sl](): i32 {
        return sl[0] + sl[1] + sl[2];
    });
    if ((move h).join() != 42) { return 2; }

    var al = ArrayList<i32>::new();
    al.push(19);
    al.push(23);
    let fl = (move al).freeze();
    let h2 = thread::start(fn [move fl](): i32 {
        return fl[0] + fl[1];
    });
    if ((move h2).join() != 42) { return 3; }

    // ArrayListIntoIter also propagates Transfer structurally through Unique<T>.
    var al2 = ArrayList<i32>::new();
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
    var tl = SmallList<Token, 2>::new();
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
    var sl = SmallList<Cell<i32>, 2>::new();
    sl.push(Cell::new(1));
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
    var al = ArrayList<Cell<i32>>::new();
    al.push(Cell::new(1));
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

struct SlabPool: unsafe Region {
    buf: u8[64];
    used: Cell<usize>;
}

pub unsafe fn SlabPool.alloc_raw(layout: Layout): u8* fails AllocError {
    let align = layout.align();
    let size = layout.size();
    let cur = self.used.get();
    let start = (cur + align - 1) & ~(align - 1);
    if (start > 64 || size > 64 - start) {
        return err(AllocError::out_of_memory);
    }
    self.used.set(start + size);
    unsafe {
        return ok((&raw self.buf[0]).cast_mut().add(start));
    }
}

struct UserStable: unsafe StableList {
    count: usize;
}

fn alloc_from_region<R: Region>(region: &R, layout: Layout): u8* fails AllocError {
    unsafe {
        return region.alloc_raw(layout);
    }
}

fn accept_stable<ref L: StableList>(_list: &L) {}

fn main(): i32 {
    let arena = Arena::new(AllocRef::heap());
    match alloc_from_region(&arena, Layout::of<u64>()) {
        ok(p) => {
            unsafe {
                let u = memory::transmute<u64*>(p);
                u.write(20);
                if (u.read() != 20) { return 1; }
            }
        },
        err(_) => { return 2; }
    }

    let pool = SlabPool { buf: [0; 64], used: Cell::new(0) };
    match alloc_from_region(&pool, Layout::of<u64>()) {
        ok(p) => {
            unsafe {
                let u = memory::transmute<u64*>(p);
                u.write(22);
                if (u.read() != 22) { return 3; }
            }
        },
        err(_) => { return 4; }
    }

    var al = ArenaList<i32>::new(&arena);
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
struct BadPool: Region { dummy: u8; }
fn BadPool.alloc_raw(_layout: Layout): u8* fails AllocError {
    return err(AllocError::out_of_memory);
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
struct BadList: StableList { dummy: u8; }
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

struct SlabPool: unsafe Region {
    buf: u8[128];
    used: Cell<usize>;
}

pub unsafe fn SlabPool.alloc_raw(layout: Layout): u8* fails AllocError {
    let align = layout.align();
    let size = layout.size();
    let cur = self.used.get();
    let start = (cur + align - 1) & ~(align - 1);
    if (start > 128 || size > 128 - start) {
        return err(AllocError::out_of_memory);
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
    let pool = SlabPool { buf: [0; 128], used: Cell::new(0) };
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
struct Pool: unsafe Region { used: Cell<usize>; }
pub unsafe fn Pool.alloc_raw(_layout: Layout): u8* fails AllocError {
    return err(AllocError::out_of_memory);
}
struct WithDrop { v: i32; }
drop fn WithDrop(self: &mut WithDrop) {}
fn main() {
    let pool = Pool { used: Cell::new(0) };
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
struct Pool: unsafe Region { used: Cell<usize>; }
pub unsafe fn Pool.alloc_raw(_layout: Layout): u8* fails AllocError {
    return err(AllocError::out_of_memory);
}
pub fn fake_create<R: Region, ref T: NoDrop>(_r: &R, _v: T): &mut T {
    var v = move _v;
    return &mut v;
}
fn main() {
    let pool = Pool { used: Cell::new(0) };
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
pub fn Pool.bad_create(): &mut i32 from self {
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

    return [("Lc5SealedContractsTests", Lc5SealedContractsTests)]


def _section_const_constructors() -> list[tuple[str, type[unittest.TestCase]]]:
    """Tests for LC7 generic const fn constructors across Atomic, InteriorMut, Uninit, Cell, Mutex, Condvar, Once, MainThread."""

    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest

    TESTS = _AGNI_TESTS_DIR
    ROOT = TESTS.parent
    EXE = ".exe" if os.name == "nt" else ""


    def find_bin(name: str, explicit: str | None = None) -> Path:
        if explicit:
            return Path(explicit).resolve()
        for cand in (
            ROOT / "build-release" / f"{name}{EXE}",
            ROOT / "build" / f"{name}{EXE}",
            ROOT / "build" / "Release" / f"{name}{EXE}",
        ):
            if cand.is_file():
                return cand.resolve()
        raise RuntimeError(f"{name} binary not found")


    AGNI_EXE = get_compiler()


    class Lc7ConstConstructorsTests(unittest.TestCase):
        def setUp(self):
            td = tempfile.TemporaryDirectory(prefix="lc7-const-")
            self.addCleanup(td.cleanup)
            self.tmp = Path(td.name)
            self.env = dict(
                os.environ,
                AGNI_DAEMON="off",
                AGNI_STD_CACHE=str(self.tmp / "std-cache"),
            )

        def test_std_const_and_static_constructors(self):
            inactive_os = "macos" if sys.platform != "darwin" else "linux"
            src = self.tmp / "std_const.agni"
            src.write_text(
                f"""module main;

    import std::atomic::Atomic;
    import std::cell::Cell;
    import std::memory::core::InteriorMut;
    import std::memory::core::Uninit;
    import std::sync::mutex::Condvar;
    import std::sync::mutex::Mutex;
    import std::sync::once::Once;
    import std::thread::MainThread;

    struct Pair<T> {{
        pub x: T;
        pub y: T;
    }}

    enum TargetTag {{
        @target::os("{inactive_os}")
        never_tag {{ pub p: i32* }},
        live_tag {{ pub v: i32 }},
    }}

    pub const fn Pair::new(a: T, b: T): Self {{
        return Pair<T> {{ x: move a, y: move b }};
    }}

    const K_ATOMIC: Atomic<u32> = Atomic<u32>::new(3);
    const K_CELL: Cell<i32> = Cell<i32>::new(4);
    const K_MUTEX: Mutex<i32> = Mutex<i32>::new(5);
    const K_CV: Condvar = Condvar::new();
    const K_ONCE: Once<i32> = Once<i32>::new();
    const K_MAIN: MainThread<i32> = MainThread<i32>::new(6);
    const K_IM: InteriorMut<i32> = InteriorMut<i32>::new(2);
    const K_UNINIT: Uninit<i32> = Uninit<i32>::new();
    const K_ENUM_ONCE: Once<TargetTag> = Once<TargetTag>::new();
    const K_PAIR: Pair<i32> = Pair<i32>::new(7, 7);

    static S_ATOMIC: Atomic<u32> = Atomic<u32>::new(1);
    static S_MUTEX: Mutex<i32> = Mutex<i32>::new(2);
    static S_CV: Condvar = Condvar::new();
    static S_ONCE: Once<i32> = Once<i32>::new();
    static S_MAIN: MainThread<i32> = MainThread<i32>::new(3);
    thread_local static TL_CELL: Cell<i32> = Cell<i32>::new(9);

    fn main(): i32 {{
        let a = K_ATOMIC;
        let c = K_CELL;
        let m = K_MUTEX;
        let cv = K_CV;
        let o = K_ONCE;
        let mt = K_MAIN;
        let im = K_IM;
        var u = K_UNINIT;
        u.write(4);

        var total: i32 = 0;
        total += a.load() as i32;
        total += c.get();
        {{
            let g = m.lock();
            total += *g.get();
        }}
        discard move cv;
        total += *o.get_or_init(fn(): i32 {{ return 5; }});
        total += mt.with(fn(v: &mut i32): i32 {{ return *v; }});
        unsafe {{
            total += *im.get_ptr();
            total += u.assume_init();
        }}
        total += K_PAIR.x + K_PAIR.y - 7;
        let eo = K_ENUM_ONCE;
        match eo.get_or_init(fn(): TargetTag {{ return TargetTag::live_tag {{ v: 1 }}; }}) {{
            .live_tag {{ v }} => {{ total += *v - 1; }},
            _ => {{ return 98; }},
        }}

        // 3 + 4 + 5 + 5 + 6 + 2 + 4 + 7 = 36; add statics -> 42.
        total += S_ATOMIC.load() as i32;
        {{
            let sg = S_MUTEX.lock();
            total += *sg.get();
        }}
        let cv_ref = &S_CV;
        discard cv_ref;
        total += *S_ONCE.get_or_init(fn(): i32 {{ return 1; }});
        total += S_MAIN.with(fn(v: &mut i32): i32 {{ return *v; }});
        TL_CELL.set(TL_CELL.get() - 10);
        let tl_val = TL_CELL.get();
        // 36 + S_ATOMIC(1) + S_MUTEX(2) + S_ONCE(1) + S_MAIN(3) + TL_CELL(-1) = 42.
        return total + tl_val;
    }}
    """,
                encoding="utf-8",
                newline="\n",
            )
            exe = self.tmp / f"std_const{EXE}"
            b = subprocess.run(
                [str(AGNI_EXE), "build", str(src), "-o", str(exe), "--cache-root", str(self.tmp / "c1")],
                capture_output=True,
                text=True,
                env=self.env,
                timeout=120,
            )
            self.assertEqual(b.returncode, 0, msg=b.stdout + b.stderr)
            r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
            self.assertEqual(r.returncode, 42, msg=r.stdout + r.stderr)

        def test_negative_generic_const_constraints(self):
            # Free generic const fn with bare T remains refused (E0901).
            bad_free = self.tmp / "bad_free.agni"
            bad_free.write_text(
                "module main;\nconst fn id<T>(x: T): T { return x; }\nconst A: i32 = id<i32>(1);\nfn main() {}\n",
                encoding="utf-8",
            )
            r1 = subprocess.run(
                [str(AGNI_EXE), "check", str(bad_free), "--format", "json"],
                capture_output=True,
                text=True,
                env=self.env,
                timeout=60,
            )
            self.assertNotEqual(r1.returncode, 0)
            d1 = json.loads(r1.stdout)["diagnostics"]
            self.assertEqual(d1[0]["code"], "E0901")
            self.assertIn("type const fn v1 cannot hold", d1[0]["message"])

            # Generic const constructor instantiated with non-const raw pointer fails const eval.
            bad_inst = self.tmp / "bad_inst.agni"
            bad_inst.write_text(
                "module main;\nimport std::memory::core::Uninit;\n"
                "const BAD: Uninit<i32*> = Uninit<i32*>::new();\nfn main() {}\n",
                encoding="utf-8",
            )
            r2 = subprocess.run(
                [str(AGNI_EXE), "check", str(bad_inst), "--format", "json"],
                capture_output=True,
                text=True,
                env=self.env,
                timeout=60,
            )
            self.assertNotEqual(r2.returncode, 0)

            # Enum with no active variant for current target fails uninit_value evaluation cleanly.
            inactive_os = "macos" if sys.platform != "darwin" else "linux"
            all_inactive = self.tmp / "all_inactive.agni"
            all_inactive.write_text(
                "module main;\nimport std::memory::core::Uninit;\n"
                f'enum EmptyForHost {{ @target::os("{inactive_os}") only }}\n'
                "const BAD: Uninit<EmptyForHost> = Uninit<EmptyForHost>::new();\n"
                "fn main() {}\n",
                encoding="utf-8",
            )
            r3 = subprocess.run(
                [str(AGNI_EXE), "check", str(all_inactive), "--format", "json"],
                capture_output=True,
                text=True,
                env=self.env,
                timeout=60,
            )
            self.assertNotEqual(r3.returncode, 0)

    return [("Lc7ConstConstructorsTests", Lc7ConstConstructorsTests)]


def _section_const_eval_rules() -> list[tuple[str, type[unittest.TestCase]]]:
    """Tests for LC7 Part 2b: zero D-bucket std string compares in modules/abi/build_cache/annotations + @runtime::hook + @link::vendor."""

    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest

    TESTS = _AGNI_TESTS_DIR
    ROOT = TESTS.parent
    EXE = ".exe" if os.name == "nt" else ""


    def find_bin(name: str, explicit: str | None = None) -> Path:
        if explicit:
            return Path(explicit).resolve()
        for cand in (
            ROOT / "build-release" / f"{name}{EXE}",
            ROOT / "build" / f"{name}{EXE}",
            ROOT / "build" / "Release" / f"{name}{EXE}",
        ):
            if cand.is_file():
                return cand.resolve()
        raise RuntimeError(f"{name} binary not found")


    AGNI_EXE = get_compiler()


    sys.path.insert(0, str(TESTS))
    from cpp_source import check_runtime_hooks  # noqa: E402


    class Lc7DBucketTests(unittest.TestCase):
        def test_zero_unexpected_d_bucket_std_string_compares_in_cleaned_files(self):
            check_runtime_hooks(ROOT / "src")

        def test_link_vendor_annotation_and_demand(self):
            caps_proc = subprocess.run(
                [str(AGNI_EXE), "capabilities"],
                capture_output=True,
                text=True,
                encoding="utf-8",
                check=True,
                timeout=60,
            )
            caps = json.loads(caps_proc.stdout)
            by_name = {row["name"]: row for row in caps["builtin_annotations"]}
            self.assertIn("link::vendor", by_name)
            vendor_row = by_name["link::vendor"]
            self.assertEqual(vendor_row["argument"], "none")
            self.assertTrue(vendor_row["effective"])

            with tempfile.TemporaryDirectory(prefix="lc7-vendor-") as td:
                tmp = Path(td)
                empty_vendor = tmp / "empty_vendor"
                empty_vendor.mkdir()
                env = dict(
                    os.environ,
                    AGNI_DAEMON="off",
                    AGNI_STD_CACHE=str(tmp / "std-cache"),
                    AGNI_INTERNAL_VENDOR_ROOT=str(empty_vendor),
                )

                bad_target = tmp / "bad_vendor_target.agni"
                bad_target.write_text(
                    "module main;\n@link::vendor fn helper() {}\nfn main() {}\n",
                    encoding="utf-8",
                )
                r_target = subprocess.run(
                    [str(AGNI_EXE), "check", str(bad_target), "--format", "json"],
                    capture_output=True,
                    text=True,
                    env=env,
                    timeout=60,
                )
                self.assertNotEqual(r_target.returncode, 0)
                self.assertEqual(json.loads(r_target.stdout)["diagnostics"][0]["code"], "E0801")

                bad_arg = tmp / "bad_vendor_arg.agni"
                bad_arg.write_text(
                    'module main;\n@link::vendor("sqlite") extern C fn ext(): c_int;\nfn main() {}\n',
                    encoding="utf-8",
                )
                r_arg = subprocess.run(
                    [str(AGNI_EXE), "check", str(bad_arg), "--format", "json"],
                    capture_output=True,
                    text=True,
                    env=env,
                    timeout=60,
                )
                self.assertNotEqual(r_arg.returncode, 0)
                self.assertEqual(json.loads(r_arg.stdout)["diagnostics"][0]["code"], "E0802")

                no_lib = tmp / "vendor_without_lib.agni"
                no_lib.write_text(
                    "module main;\n@link::vendor extern C fn ext(): c_int;\nfn main() {}\n",
                    encoding="utf-8",
                )
                r_nolib = subprocess.run(
                    [str(AGNI_EXE), "check", str(no_lib), "--format", "json"],
                    capture_output=True,
                    text=True,
                    env=env,
                    timeout=60,
                )
                self.assertNotEqual(r_nolib.returncode, 0)
                self.assertEqual(json.loads(r_nolib.stdout)["diagnostics"][0]["code"], "E0801")

                # Reserved crux_* runtime symbols cannot be aliased via @link::vendor unless matching
                # `@link::library("<lib>")` -> `crux_<norm_lib>_*` (excluding agni_rt_* / agni_fn_*).
                for bad_sym, lib in (
                    ("agni_panic", "myvendor"),
                    ("agni_allocate", "myvendor"),
                    ("agni_rt_args", "rt"),
                    ("agni_other_fn", "myvendor"),
                ):
                    bad_vendor = tmp / f"bad_{bad_sym}.agni"
                    bad_vendor.write_text(
                        "module main;\n"
                        f'@link::library("{lib}")\n'
                        "@link::vendor\n"
                        f"extern C fn {bad_sym}(): c_int;\n"
                        "fn main() {}\n",
                        encoding="utf-8",
                    )
                    r_bad = subprocess.run(
                        [str(AGNI_EXE), "check", str(bad_vendor), "--format", "json"],
                        capture_output=True,
                        text=True,
                        env=env,
                        timeout=60,
                    )
                    self.assertNotEqual(r_bad.returncode, 0, msg=bad_sym)
                    self.assertEqual(json.loads(r_bad.stdout)["diagnostics"][0]["code"], "E0611", msg=bad_sym)

                # Matching normalized prefix passes check on both functions and extern globals.
                ok_vendor_norm = tmp / "ok_vendor_norm.agni"
                ok_vendor_norm.write_text(
                    "module main;\n"
                    '@link::library("my-lib.v1")\n'
                    "@link::vendor\n"
                    "extern C let crux_my_lib_v1_flag: c_int;\n"
                    '@link::library("my-lib.v1")\n'
                    "@link::vendor\n"
                    "extern C fn crux_my_lib_v1_init(): c_int;\n"
                    "fn main() {}\n",
                    encoding="utf-8",
                )
                r_ok_norm = subprocess.run(
                    [str(AGNI_EXE), "check", str(ok_vendor_norm), "--format", "json"],
                    capture_output=True,
                    text=True,
                    env=env,
                    timeout=60,
                )
                self.assertEqual(r_ok_norm.returncode, 0, msg=r_ok_norm.stdout + r_ok_norm.stderr)

                # Dead @link::vendor extern produces no link demand; reached @link::vendor extern fails E9002.
                dead_cx = tmp / "dead_vendor.agni"
                dead_cx.write_text(
                    'module main;\n'
                    '@link::library("myvendor")\n'
                    '@link::vendor\n'
                    'extern C fn unreached_ext(): c_int;\n'
                    "fn main(): i32 { return 0; }\n",
                    encoding="utf-8",
                )
                r_dead = subprocess.run(
                    [str(AGNI_EXE), "build", str(dead_cx), "-o", str(tmp / f"dead{EXE}"), "--cache-root", str(tmp / "c1")],
                    capture_output=True,
                    text=True,
                    env=env,
                    timeout=120,
                )
                self.assertEqual(r_dead.returncode, 0, msg=r_dead.stdout + r_dead.stderr)

                live_cx = tmp / "live_vendor.agni"
                live_cx.write_text(
                    'module main;\n'
                    '@link::library("myvendor")\n'
                    '@link::vendor\n'
                    'extern C fn reached_ext(): c_int;\n'
                    "fn main(): i32 { unsafe { discard reached_ext(); } return 0; }\n",
                    encoding="utf-8",
                )
                r_live = subprocess.run(
                    [str(AGNI_EXE), "build", str(live_cx), "-o", str(tmp / f"live{EXE}"), "--cache-root", str(tmp / "c2")],
                    capture_output=True,
                    text=True,
                    env=env,
                    timeout=120,
                )
                self.assertNotEqual(r_live.returncode, 0)
                self.assertIn("E9002", r_live.stdout + r_live.stderr)
                self.assertIn("myvendor", r_live.stdout + r_live.stderr)

                # Stdlib vendor leaf triggers E9002 purely via `@link::vendor` without module-name special case.
                std_b3 = tmp / "std_blake3.agni"
                std_b3.write_text(
                    "module main;\n"
                    "import std::sys::vendor::blake3;\n"
                    "fn main(): i32 { unsafe { discard blake3::blake3_version(); } return 0; }\n",
                    encoding="utf-8",
                )
                r_std = subprocess.run(
                    [str(AGNI_EXE), "build", str(std_b3), "-o", str(tmp / f"std_b3{EXE}"), "--cache-root", str(tmp / "c3")],
                    capture_output=True,
                    text=True,
                    env=env,
                    timeout=120,
                )
                self.assertNotEqual(r_std.returncode, 0)
                self.assertIn("E9002", r_std.stdout + r_std.stderr)
                self.assertIn("blake3", r_std.stdout + r_std.stderr)

        def test_runtime_hook_in_capabilities_and_parser_validation(self):
            caps_proc = subprocess.run(
                [str(AGNI_EXE), "capabilities"],
                capture_output=True,
                text=True,
                encoding="utf-8",
                check=True,
                timeout=60,
            )
            caps = json.loads(caps_proc.stdout)
            by_name = {row["name"]: row for row in caps["builtin_annotations"]}
            self.assertIn("runtime::hook", by_name)
            hook_row = by_name["runtime::hook"]
            self.assertEqual(hook_row["argument"], "string_choice")
            self.assertTrue(hook_row["effective"])
            self.assertEqual(
                hook_row["choices"],
                ["args", "ignore_sigpipe", "main_thread", "executable", "async_main"],
            )

            with tempfile.TemporaryDirectory(prefix="lc7-hook-") as td:
                tmp = Path(td)
                env = dict(os.environ, AGNI_DAEMON="off", AGNI_STD_CACHE=str(tmp / "std-cache"))

                bad_choice = tmp / "bad_choice.agni"
                bad_choice.write_text(
                    'module main;\n@runtime::hook("bogus") fn init() {}\nfn main() {}\n',
                    encoding="utf-8",
                )
                r_choice = subprocess.run(
                    [str(AGNI_EXE), "check", str(bad_choice), "--format", "json"],
                    capture_output=True,
                    text=True,
                    env=env,
                    timeout=60,
                )
                self.assertNotEqual(r_choice.returncode, 0)
                self.assertEqual(json.loads(r_choice.stdout)["diagnostics"][0]["code"], "E0802")

                bad_target = tmp / "bad_target.agni"
                bad_target.write_text(
                    'module main;\n@runtime::hook("args") struct S { x: i32; }\nfn main() {}\n',
                    encoding="utf-8",
                )
                r_target = subprocess.run(
                    [str(AGNI_EXE), "check", str(bad_target), "--format", "json"],
                    capture_output=True,
                    text=True,
                    env=env,
                    timeout=60,
                )
                self.assertNotEqual(r_target.returncode, 0)
                self.assertEqual(json.loads(r_target.stdout)["diagnostics"][0]["code"], "E0801")

                ok_syntax = tmp / "ok_hook.agni"
                ok_syntax.write_text(
                    'module main;\n'
                    '@runtime::hook("args") fn h1() {}\n'
                    '@runtime::hook("ignore_sigpipe") fn h2() {}\n'
                    '@runtime::hook("main_thread") fn h3() {}\n'
                    '@runtime::hook("executable") fn h4() {}\n'
                    "fn main() {}\n",
                    encoding="utf-8",
                )
                r_ok = subprocess.run(
                    [str(AGNI_EXE), "check", str(ok_syntax), "--format", "json"],
                    capture_output=True,
                    text=True,
                    env=env,
                    timeout=60,
                )
                self.assertEqual(r_ok.returncode, 0, msg=r_ok.stdout + r_ok.stderr)

                # Cold + warm build+run exercising `@runtime::hook` scanning in both lowering and cache keys.
                hooks_prog = tmp / "hooks_e2e.agni"
                hooks_prog.write_text(
                    "module main;\n"
                    "import std::env;\n"
                    "import std::io;\n"
                    "fn main(): i32 {\n"
                    "    let args = env::args();\n"
                    "    if (args.len() < 1) { return 1; }\n"
                    '    match io::println("hooks-ok") {\n'
                    "        ok() => {},\n"
                    "        err(_) => { return 2; },\n"
                    "    }\n"
                    "    return 0;\n"
                    "}\n",
                    encoding="utf-8",
                )
                cache_root = tmp / "build-cache"
                for idx in (1, 2):
                    exe = tmp / f"hooks_e2e_{idx}{EXE}"
                    r_build = subprocess.run(
                        [str(AGNI_EXE), "build", str(hooks_prog), "-o", str(exe), "--cache-root", str(cache_root)],
                        capture_output=True,
                        text=True,
                        env=env,
                        timeout=120,
                    )
                    self.assertEqual(r_build.returncode, 0, msg=r_build.stdout + r_build.stderr)
                    r_run = subprocess.run([str(exe), "arg1"], capture_output=True, text=True, timeout=60)
                    self.assertEqual(r_run.returncode, 0, msg=r_run.stdout + r_run.stderr)
                    self.assertIn("hooks-ok", r_run.stdout)

        def test_fmt_lang_items_and_user_static_const_fn(self):
            with tempfile.TemporaryDirectory(prefix="lc7-part2c-") as td:
                tmp = Path(td)
                env = dict(os.environ, AGNI_DAEMON="off", AGNI_STD_CACHE=str(tmp / "std-cache"))
                src = tmp / "part2c.agni"
                src.write_text(
                    """module main;
import std::fmt;
import std::fmt::Buffer;
import std::fmt::Describe;
import std::slice;
import std::string::StringView;

struct Pair<T> {
    pub a: T;
    pub b: T;
}

pub const fn Pair::new(a: T, b: T): Self {
    return Pair<T> { a: move a, b: move b };
}

struct Tag: Describe {
    code: i32;
}

pub fn Tag.description(): StringView {
    return "tag";
}

static PAIR_STATIC: Pair<i32> = Pair<i32>::new(20, 22);

fn main(): i32 {
    var storage: u8[32] = [0; 32];
    var buf = Buffer::over(&mut storage);
    let t = Tag { code: 1 };
    match buf.try_write($"{t}={PAIR_STATIC.a}") {
        ok() => {},
        err(_) => { return 1; },
    }
    if (!buf.as_bytes().eq("tag=20".bytes())) { return 2; }
    return PAIR_STATIC.a + PAIR_STATIC.b;
}
""",
                    encoding="utf-8",
                )
                exe = tmp / f"part2c{EXE}"
                r_build = subprocess.run(
                    [str(AGNI_EXE), "build", str(src), "-o", str(exe), "--cache-root", str(tmp / "c1")],
                    capture_output=True,
                    text=True,
                    env=env,
                    timeout=120,
                )
                self.assertEqual(r_build.returncode, 0, msg=r_build.stdout + r_build.stderr)
                r_run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
                self.assertEqual(r_run.returncode, 42, msg=r_run.stdout + r_run.stderr)

    return [("Lc7DBucketTests", Lc7DBucketTests)]


def _section_interior_mutability() -> list[tuple[str, type[unittest.TestCase]]]:
    """LC8 regression tests: InteriorMut/Cell is Transfer iff contents Transfer (never Share),
explicit `impl not Transfer` on thread-affine stdlib types, and deleted sync `impl unsafe Transfer`."""

    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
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


    class Lc8InteriorMutTests(unittest.TestCase):
        def setUp(self):
            work = tempfile.TemporaryDirectory(prefix="lc8-")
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

        def check_src(self, name: str, source: str, extra_args=(), extra_env=None):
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
            return res, json.loads(res.stdout)

        def build_and_run(self, name: str, source: str, expected_rc: int = 42):
            src = self.root / f"{name}.agni"
            exe = self.root / (f"{name}.exe" if os.name == "nt" else name)
            src.write_text(source, encoding="utf-8")
            res = subprocess.run(
                [
                    str(COMPILER),
                    "build",
                    str(src),
                    "-o",
                    str(exe),
                    "--no-daemon",
                    "--format",
                    "json",
                ],
                cwd=self.root,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
            self.assertEqual(run.returncode, expected_rc, run.stderr)

        def test_interior_mut_conditional_transfer_and_never_share(self):
            # InteriorMut<T> and Cell<T> are Transfer iff T is Transfer, and never Share.
            ok_src = """module main;
import std::cell::Cell;
import std::memory::InteriorMut;
import std::thread;

struct GenericBox<T> {
    inner: InteriorMut<T>;
}

fn need_transfer<T: Transfer>(x: T) {
    discard move x;
}

fn pass_generic_transfer<T: Transfer>(b: GenericBox<T>) {
    need_transfer(move b);
}

fn main() {
    need_transfer(InteriorMut<i32>::new(1));
    need_transfer(Cell::new(2));
    let b = GenericBox<Cell<i32>> { inner: InteriorMut<Cell<i32>>::new(Cell::new(3)) };
    pass_generic_transfer(move b);
}
"""
            res, data = self.check_src("cond_transfer_ok", ok_src)
            self.assertEqual(res.returncode, 0, data)

            # Native thread handoff + return of Cell<i32>.
            run_src = """module main;
import std::cell::Cell;
import std::thread;

fn main(): i32 {
    let c = Cell::new(20);
    let h = thread::start(fn [move c](): Cell<i32> {
        c.set(c.get() + 22);
        return move c;
    });
    let out = (move h).join();
    return out.get();
}
"""
            self.build_and_run("cell_thread_handoff", run_src, 42)

            # Non-Transfer inside InteriorMut / Cell / GenericBox is rejected; Share is always rejected.
            rejects = [
                (
                    "interior_mut_non_transfer",
                    """module main;
import std::memory::InteriorMut;
import std::shared::Shared;
fn need_transfer<T: Transfer>(x: T) { discard move x; }
fn main() { need_transfer(InteriorMut<Shared<i32>>::new(Shared::new(1))); }
""",
                ),
                (
                    "cell_non_transfer",
                    """module main;
import std::cell::Cell;
import std::shared::Shared;
fn need_transfer<T: Transfer>(x: T) { discard move x; }
fn main() { need_transfer(Cell::new(Shared::new(1))); }
""",
                ),
                (
                    "generic_box_non_transfer",
                    """module main;
import std::memory::InteriorMut;
import std::shared::Shared;
struct GenericBox<T> { inner: InteriorMut<T>; }
fn need_transfer<T: Transfer>(x: T) { discard move x; }
fn main() { need_transfer(GenericBox<Shared<i32>> { inner: InteriorMut<Shared<i32>>::new(Shared::new(1)) }); }
""",
                ),
                (
                    "interior_mut_never_share",
                    """module main;
import std::memory::InteriorMut;
fn need_share<T: Share>(x: &T) {}
fn main() { let m = InteriorMut<i32>::new(1); need_share(&m); }
""",
                ),
                (
                    "cell_never_share",
                    """module main;
import std::cell::Cell;
fn need_share<T: Share>(x: &T) {}
fn main() { let c = Cell::new(1); need_share(&c); }
""",
                ),
            ]
            for label, src in rejects:
                with self.subTest(reject=label):
                    r, d = self.check_src(label, src)
                    self.assertEqual(r.returncode, 1, d)
                    self.assertIn("E0863", [x["code"] for x in d.get("diagnostics", [])], d)

        def test_thread_affine_opt_outs_remain_non_transfer(self):
            # MainThread, OsReactor, RwLockReadGuard, RwLockWriteGuard, and StdoutLock must reject Transfer.
            cases = [
                (
                    "main_thread",
                    """module main;
import std::thread;
import std::thread::MainThread;
fn main() {
    let m = MainThread::new(1);
    let h = thread::start(fn [move m](): i32 { return 0; });
    (move h).join();
}
""",
                    "Transfer",
                ),
                (
                    "os_reactor",
                    """module main;
import std::task::reactor::OsReactor;
fn need_transfer<T: Transfer>() {}
fn main() { need_transfer<OsReactor>(); }
""",
                    "Transfer",
                ),
                (
                    "rwlock_read_guard",
                    """module main;
import std::sync::RwLock;
import std::thread;
fn main() {
    let l = RwLock::new(1);
    thread::scope(fn(s: &thread::Scope) {
        let g = l.read();
        let a = s.start(fn [move g](): i32 { return *g.get(); });
        (move a).join();
    });
}
""",
                    None,
                ),
                (
                    "rwlock_write_guard",
                    """module main;
import std::sync::RwLock;
import std::thread;
fn main() {
    let l = RwLock::new(1);
    thread::scope(fn(s: &thread::Scope) {
        let g = l.write();
        let a = s.start(fn [move g](): i32 { return *g.get(); });
        (move a).join();
    });
}
""",
                    None,
                ),
                (
                    "stdout_lock",
                    """module main;
import std::io;
fn need_transfer<T: Transfer>() {}
fn main() { need_transfer<io::StdoutLock>(); }
""",
                    "StdoutLock",
                ),
                (
                    "local_executor_non_transfer",
                    """module main;
import std::task::local::LocalExecutor;
fn need_transfer<T: Transfer>() {}
fn main() { need_transfer<LocalExecutor>(); }
""",
                    "LocalExecutor",
                ),
                (
                    "local_executor_non_share",
                    """module main;
import std::task::local::LocalExecutor;
fn need_share<T: Share>() {}
fn main() { need_share<LocalExecutor>(); }
""",
                    "LocalExecutor",
                ),
            ]
            for label, src, needle in cases:
                with self.subTest(affine=label):
                    r, d = self.check_src(label, src)
                    self.assertEqual(r.returncode, 1, d)
                    diags = d.get("diagnostics", [])
                    self.assertIn("E0863", [x["code"] for x in diags], d)
                    if needle:
                        self.assertTrue(any(needle in x["message"] for x in diags), d)

        def test_sync_structural_transfer_after_deleting_unsafe_overrides(self):
            # Mutex<T>, Once<T>, RwLock<T> deleted `impl unsafe Transfer` and now infer Transfer structurally.
            for rel in ("sync/mutex.agni", "sync/once.agni", "sync/rwlock.agni", "task/reactor.agni"):
                text = (ROOT / "stdlib" / "std" / rel).read_text(encoding="utf-8")
                self.assertNotIn("unsafe Transfer", text, rel)

            ok_src = """module main;
import std::cell::Cell;
import std::sync::{Mutex, Once, RwLock};
fn need_transfer<T: Transfer>() {}
fn main() {
    need_transfer<Mutex<i32>>();
    need_transfer<Mutex<Cell<i32>>>();
    need_transfer<Once<i32>>();
    need_transfer<Once<Cell<i32>>>();
    need_transfer<RwLock<i32>>();
    need_transfer<RwLock<Cell<i32>>>();
}
"""
            r, d = self.check_src("sync_transfer_ok", ok_src, extra_args=("--lint",))
            self.assertEqual(r.returncode, 0, d)
            self.assertEqual(d.get("diagnostics", []), [], d)

            # Redundant `impl unsafe Transfer` on concrete InteriorMut wrapper emits W0930.
            red_src = """module main;
import std::memory::InteriorMut;
/// SAFETY(owner): holds Transfer InteriorMut<i32>.
struct Boxed { v: InteriorMut<i32>; }
/// SAFETY(owner): redundant after LC8.
Boxed impl unsafe Transfer;
fn main() {}
"""
            r_red, d_red = self.check_src("redundant_transfer", red_src, extra_args=("--lint",))
            self.assertEqual(r_red.returncode, 0, d_red)
            w930 = [x for x in d_red.get("diagnostics", []) if x["code"] == "W0930"]
            self.assertTrue(w930, d_red)

    return [("Lc8InteriorMutTests", Lc8InteriorMutTests)]


def _section_error_return_trace() -> list[tuple[str, type[unittest.TestCase]]]:
    """LD-033: Opt-in debug error-return traces (--error-traces) with zero cost when disabled.

Usage:
  python -I tests/test_ld033_error_trace.py [<agni>] [<work_dir>]
"""
    import os
    import re
    import shutil
    import subprocess
    import sys
    from pathlib import Path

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


    def run_cmd(cmd, cwd, extra_env=None, check=True):
        env = os.environ.copy()
        env.setdefault("AGNI_STD_CACHE", "off")
        if extra_env:
            env.update(extra_env)
        proc = subprocess.run(
            cmd,
            cwd=str(cwd),
            env=env,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
        )
        if check and proc.returncode != 0:
            raise AssertionError(
                f"command failed ({proc.returncode}): {' '.join(cmd)}\n"
                f"stdout:\n{proc.stdout}\nstderr:\n{proc.stderr}"
            )
        return proc


    def read_ir_texts(cache_root):
        ir_files = sorted(cache_root.glob("**/ir/*.ll"))
        assert ir_files, f"no emitted .ll files found under {cache_root}"
        return "\n".join(p.read_text(encoding="utf-8") for p in ir_files)


    def extract_type_defs(ir_text):
        return [line for line in ir_text.splitlines() if " = type " in line]


    def test_panic_trace_and_line_numbers(agni, work):
        case = work / "panic_trace"
        case.mkdir(parents=True, exist_ok=True)
        src = case / "main.agni"
        lines = [
            "module main;",                               # line 1
            "fn leaf(fail: bool): i32 fails i32 {",      # line 2
            "    if (fail) {",                            # line 3
            "        return err(42);",                    # line 4
            "    }",                                      # line 5
            "    return ok(7);",                          # line 6
            "}",                                          # line 7
            "",                                           # line 8
            "fn mid(fail: bool): i32 fails i32 {",       # line 9
            "    let x = try leaf(fail);",                # line 10
            "    return ok(x + 1);",                      # line 11
            "}",                                          # line 12
            "",                                           # line 13
            "fn top(fail: bool): i32 fails i32 {",       # line 14
            "    let x = try mid(fail);",                 # line 15
            "    return ok(x + 1);",                      # line 16
            "}",                                          # line 17
            "",                                           # line 18
            "fn main() {",                                # line 19
            "    match top(true) {",                       # line 20
            "        ok(v) => assert(v >= 0),",            # line 21
            "        err(_) => assert(false, \"unhandled\"),",  # line 22
            "    }",                                      # line 23
            "}",                                          # line 24
        ]
        src.write_text("\n".join(lines) + "\n", encoding="utf-8")

        # Test with both default (-O0) and --release (-O2) + sink-check verification
        for tag, extra_flags in [("o0", []), ("o2", ["--release"])]:
            exe = case / f"app_{tag}{EXE}"
            cache = case / f"cache_{tag}"
            run_cmd(
                [str(agni), "build", *extra_flags, "--error-traces", "--cache-root", str(cache), "-o", str(exe), str(src)],
                cwd=case,
            )
            proc = run_cmd([str(exe)], cwd=case, check=False)
            assert proc.returncode != 0, f"expected panic exit code for {tag}"
            err = proc.stderr
            assert "agni-error-trace count=3" in err, f"missing trace header in {tag} stderr:\n{err}"
            trace_lines = [
                ln.strip()
                for ln in err.splitlines()
                if ln.startswith("  err ") or ln.startswith("  try ")
            ]
            assert len(trace_lines) == 3, f"expected 3 trace lines in {tag}, got:\n{err}"
            assert re.match(r"^err leaf at .*:4:\d+$", trace_lines[0]), f"unexpected frame 0: {trace_lines[0]}"
            assert re.match(r"^try mid at .*:10:\d+$", trace_lines[1]), f"unexpected frame 1: {trace_lines[1]}"
            assert re.match(r"^try top at .*:15:\d+$", trace_lines[2]), f"unexpected frame 2: {trace_lines[2]}"

        # Sink equivalence check under --error-traces --emit-llvm
        cache_sink = case / "cache_sink"
        run_cmd(
            [str(agni), "build", "--error-traces", "--emit-llvm", "--cache-root", str(cache_sink), "-o", str(case / f"app_sink{EXE}"), str(src)],
            cwd=case,
            extra_env={"AGNI_INTERNAL_SINK_CHECK": "1"},
        )


    def test_ok_path_and_wraps_chain(agni, work):
        # 1. Success (ok) path records zero error frames even with --error-traces enabled.
        ok_case = work / "ok_path"
        ok_case.mkdir(parents=True, exist_ok=True)
        ok_src = ok_case / "main.agni"
        ok_src.write_text(
            """
module main;

fn leaf(fail: bool): i32 fails i32 {
    if (fail) {
        return err(9);
    }
    return ok(1);
}

fn mid(fail: bool): i32 fails i32 {
    let v = try leaf(fail);
    return ok(v);
}

fn main() {
    match mid(false) {
        ok(v) => assert(v == 1),
        err(_) => assert(false, "unexpected err"),
    }
    assert(false, "clean ok panic check");
}
""".lstrip(),
            encoding="utf-8",
        )
        ok_exe = ok_case / f"ok{EXE}"
        run_cmd(
            [str(agni), "build", "--error-traces", "--cache-root", str(ok_case / "cache"), "-o", str(ok_exe), str(ok_src)],
            cwd=ok_case,
        )
        ok_panic = run_cmd([str(ok_exe)], cwd=ok_case, check=False)
        assert ok_panic.returncode != 0
        assert "clean ok panic check" in ok_panic.stderr
        assert "agni-error-trace" not in ok_panic.stderr, (
            f"ok path should not record error-trace frames:\n{ok_panic.stderr}"
        )

        # 2. Multi-layer `wraps` propagation preserves chronological err -> try -> try frames.
        wraps_case = work / "wraps_chain"
        wraps_case.mkdir(parents=True, exist_ok=True)
        wraps_src = wraps_case / "main.agni"
        wraps_lines = [
            "module main;",
            "enum LeafErr { bad }",
            "enum MidErr { inner wraps LeafErr }",
            "enum TopErr { mid wraps MidErr }",
            "fn leaf(): i32 fails LeafErr { return err(.bad); }",
            "fn mid(): i32 fails MidErr { return ok(try leaf()); }",
            "fn top(): i32 fails TopErr { return ok(try mid()); }",
            "fn main() {",
            "    match top() {",
            "        ok(v) => assert(v >= 0),",
            "        err(_) => assert(false, \"wrapped unhandled\"),",
            "    }",
            "}",
        ]
        wraps_src.write_text("\n".join(wraps_lines) + "\n", encoding="utf-8")
        wraps_exe = wraps_case / f"wraps{EXE}"
        run_cmd(
            [str(agni), "build", "--error-traces", "--cache-root", str(wraps_case / "cache"), "-o", str(wraps_exe), str(wraps_src)],
            cwd=wraps_case,
        )
        wraps_panic = run_cmd([str(wraps_exe)], cwd=wraps_case, check=False)
        assert wraps_panic.returncode != 0
        assert "agni-error-trace count=3" in wraps_panic.stderr, wraps_panic.stderr
        trace_lines = [
            ln.strip()
            for ln in wraps_panic.stderr.splitlines()
            if ln.startswith("  err ") or ln.startswith("  try ")
        ]
        assert len(trace_lines) == 3, wraps_panic.stderr
        assert re.match(r"^err leaf at .*:5:\d+$", trace_lines[0]), trace_lines[0]
        assert re.match(r"^try mid at .*:6:\d+$", trace_lines[1]), trace_lines[1]
        assert re.match(r"^try top at .*:7:\d+$", trace_lines[2]), trace_lines[2]


        # 3. Handled error followed by a fresh error: origin resets ring so handled errors are dropped.
        handled_case = work / "handled_reset"
        handled_case.mkdir(parents=True, exist_ok=True)
        handled_src = handled_case / "main.agni"
        handled_lines = [
            "module main;",
            "fn first_leaf(): i32 fails i32 { return err(1); }",
            "fn first_mid(): i32 fails i32 { return ok(try first_leaf()); }",
            "fn second_leaf(): i32 fails i32 { return err(2); }",
            "fn second_mid(): i32 fails i32 { return ok(try second_leaf()); }",
            "fn main() {",
            "    match first_mid() {",
            "        ok(_) => assert(false, \"expected err\"),",
            "        err(e) => assert(e == 1),",
            "    }",
            "    match second_mid() {",
            "        ok(v) => assert(v >= 0),",
            "        err(_) => assert(false, \"second error unhandled\"),",
            "    }",
            "}",
        ]
        handled_src.write_text("\n".join(handled_lines) + "\n", encoding="utf-8")
        handled_exe = handled_case / f"handled{EXE}"
        run_cmd(
            [str(agni), "build", "--error-traces", "--cache-root", str(handled_case / "cache"), "-o", str(handled_exe), str(handled_src)],
            cwd=handled_case,
        )
        handled_panic = run_cmd([str(handled_exe)], cwd=handled_case, check=False)
        assert handled_panic.returncode != 0
        assert "agni-error-trace count=2" in handled_panic.stderr, handled_panic.stderr
        handled_trace = [
            ln.strip()
            for ln in handled_panic.stderr.splitlines()
            if ln.startswith("  err ") or ln.startswith("  try ")
        ]
        assert len(handled_trace) == 2, handled_panic.stderr
        assert re.match(r"^err second_leaf at .*:4:\d+$", handled_trace[0]), handled_trace[0]
        assert re.match(r"^try second_mid at .*:5:\d+$", handled_trace[1]), handled_trace[1]


    def test_emit_obj_error_traces(agni, work):
        case = work / "emit_obj"
        case.mkdir(parents=True, exist_ok=True)
        src = case / "main.agni"
        src.write_text(
            """
module main;

fn leaf(): i32 fails i32 {
    return err(3);
}

fn main() {
    match leaf() {
        ok(v) => assert(v >= 0),
        err(e) => assert(e == 3),
    }
}
""".lstrip(),
            encoding="utf-8",
        )
        obj_off = case / "obj_off"
        obj_on = case / "obj_on"
        run_cmd(
            [str(agni), "build", "--emit-obj", "-o", str(obj_off), str(src)],
            cwd=case,
        )
        run_cmd(
            [str(agni), "build", "--emit-obj", "--error-traces", "-o", str(obj_on), str(src)],
            cwd=case,
        )
        off_bytes = sorted(obj_off.glob("cgu-*.o"))[0].read_bytes()
        on_bytes = sorted(obj_on.glob("cgu-*.o"))[0].read_bytes()
        assert b"agni_error_trace_record" not in off_bytes, "--emit-obj without --error-traces leaked trace hook"
        assert b"agni_error_trace_record" in on_bytes, "--emit-obj --error-traces dropped trace hook"


    def test_zero_cost_ir_parity_when_disabled(agni, work):
        case = work / "zero_cost_ir"
        case.mkdir(parents=True, exist_ok=True)
        src = case / "main.agni"
        src.write_text(
            """
module main;

fn leaf(fail: bool): i32 fails i32 {
    if (fail) {
        return err(5);
    }
    return ok(10);
}

fn caller(fail: bool): i32 fails i32 {
    let x = try leaf(fail);
    return ok(x);
}

fn main() {
    match caller(true) {
        ok(v) => assert(v >= 0),
        err(_) => assert(false, "boom"),
    }
}
""".lstrip(),
            encoding="utf-8",
        )

        off_cache_a = case / "cache_off_a"
        off_cache_b = case / "cache_off_b"
        on_cache = case / "cache_on"

        run_cmd(
            [str(agni), "build", "--emit-llvm", "--cache-root", str(off_cache_a), "-o", str(case / f"off_a{EXE}"), str(src)],
            cwd=case,
        )
        run_cmd(
            [str(agni), "build", "--emit-llvm", "--cache-root", str(off_cache_b), "-o", str(case / f"off_b{EXE}"), str(src)],
            cwd=case,
        )
        run_cmd(
            [str(agni), "build", "--error-traces", "--emit-llvm", "--cache-root", str(on_cache), "-o", str(case / f"on{EXE}"), str(src)],
            cwd=case,
        )

        ir_off_a = read_ir_texts(off_cache_a)
        ir_off_b = read_ir_texts(off_cache_b)
        ir_on = read_ir_texts(on_cache)

        assert ir_off_a == ir_off_b, "deterministic trace-off IR mismatch"
        assert "crux_error_trace" not in ir_off_a, "trace-off IR must contain zero error-trace hooks"
        assert "agni_error_trace_record" in ir_on, "trace-on IR missing agni_error_trace_record"
        # Verify struct layout / ABI type definitions remain unchanged between trace-off and trace-on.
        assert extract_type_defs(ir_off_a) == extract_type_defs(ir_on), (
            "trace-on changed struct layouts/ABI type definitions"
        )


    def test_cache_invalidation_between_modes(agni, work):
        case = work / "cache_invalidation"
        case.mkdir(parents=True, exist_ok=True)
        src = case / "main.agni"
        src.write_text(
            """
module main;

fn leaf(): i32 fails i32 {
    return err(7);
}

fn wrap(): i32 fails i32 {
    return ok(try leaf());
}

fn main() {
    match wrap() {
        ok(v) => assert(v >= 0),
        err(_) => assert(false, "boom"),
    }
}
""".lstrip(),
            encoding="utf-8",
        )

        shared_cache = case / "shared_cache"
        exe = case / f"app{EXE}"

        # 1. Build trace-off
        run_cmd(
            [str(agni), "build", "--cache-root", str(shared_cache), "-o", str(exe), str(src)],
            cwd=case,
        )
        p1 = run_cmd([str(exe)], cwd=case, check=False)
        assert p1.returncode != 0
        assert "agni-error-trace" not in p1.stderr, f"unexpected trace in trace-off binary:\n{p1.stderr}"

        # 2. Rebuild same output & cache with --error-traces (must not hit trace-off cache)
        run_cmd(
            [str(agni), "build", "--error-traces", "--cache-root", str(shared_cache), "-o", str(exe), str(src)],
            cwd=case,
        )
        p2 = run_cmd([str(exe)], cwd=case, check=False)
        assert p2.returncode != 0
        assert "agni-error-trace count=2" in p2.stderr, f"stale cache reused trace-off build:\n{p2.stderr}"

        # 3. Rebuild same output & cache without --error-traces (must restore trace-off binary)
        run_cmd(
            [str(agni), "build", "--cache-root", str(shared_cache), "-o", str(exe), str(src)],
            cwd=case,
        )
        p3 = run_cmd([str(exe)], cwd=case, check=False)
        assert p3.returncode != 0
        assert "agni-error-trace" not in p3.stderr, f"stale cache reused trace-on build:\n{p3.stderr}"


    def main():
        explicit = sys.argv[1] if len(sys.argv) > 1 and not sys.argv[1].startswith("-") else None
        work_arg = sys.argv[2] if len(sys.argv) > 2 else None
        agni = find_agni(explicit)
        work = Path(work_arg).resolve() if work_arg else (REPO / "build-release" / "test-ld033-work")
        if work.exists():
            shutil.rmtree(work)
        work.mkdir(parents=True, exist_ok=True)

        test_panic_trace_and_line_numbers(agni, work)
        test_ok_path_and_wraps_chain(agni, work)
        test_emit_obj_error_traces(agni, work)
        test_zero_cost_ir_parity_when_disabled(agni, work)
        test_cache_invalidation_between_modes(agni, work)
        print("TESTS: OK (LD-033)")

    class _WrappedScriptTests(unittest.TestCase):
        def test_error_return_trace(self) -> None:
            _old_argv = sys.argv
            try:
                sys.argv = ['error_return_trace', str(get_compiler()), str(get_work_dir() / 'error_return_trace')]
                rc = main()
            finally:
                sys.argv = _old_argv
            if isinstance(rc, int):
                self.assertEqual(rc, 0)

    return [("ErrorReturnTraceTests", _WrappedScriptTests)]


def _section_linear_bufwriter() -> list[tuple[str, type[unittest.TestCase]]]:
    """LD-035 / D4.6 tests: linear BufWriter with recoverable finish, tail retry, zero-retry cleanup/cancel/abort, E0208."""

    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import unittest


    class Ld035BufWriterTests(unittest.TestCase):
        def setUp(self):
            work = tempfile.TemporaryDirectory(prefix="ld035-")
            self.addCleanup(work.cleanup)
            self.root = Path(work.name)
            self.env = dict(
                os.environ,
                AGNI_DAEMON="off",
                AGNI_STD_CACHE=str(self.root / "std-cache"),
                AGNI_INTERNAL_SINK_CHECK="",
                AGNI_INTERNAL_BORROW_SMALL="",
            )
            self.env.pop("CRUX_DAEMON", None)

        def invoke(self, *args):
            return subprocess.run(
                [str(COMPILER), *args],
                cwd=self.root,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=120,
            )

        def build_and_run(self, source, expected_exit=0):
            src = self.root / "main.agni"
            exe = self.root / ("main.exe" if os.name == "nt" else "main")
            src.write_text(source, encoding="utf-8")
            res = self.invoke("build", str(src), "-o", str(exe), "--cache-root", str(self.root / "cache"))
            self.assertEqual(res.returncode, 0, (res.stdout, res.stderr))
            run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
            self.assertEqual(run.returncode, expected_exit, (run.stdout, run.stderr))
            return run

        def check_fail(self, source, expected_code):
            src = self.root / "fail.agni"
            src.write_text(source, encoding="utf-8")
            res = self.invoke("check", "-j", "1", str(src), "--cache-root", str(self.root / "cache"))
            self.assertNotEqual(res.returncode, 0, (res.stdout, res.stderr))
            combined = res.stdout + res.stderr
            self.assertIn(expected_code, combined, combined)
            return combined

        def test_short_writes_partial_failure_and_retry_tail_exact(self):
            self.build_and_run(
                """module main;
import std::atomic::Atomic;
import std::collection::ArrayList;
import std::io::BufFinishError;
import std::io::BufWriter;
import std::io::IoError;
import std::io::ErrorKind;
import std::io::Write;
import std::slice;
import std::sync::AtomicShared;
import std::sync::Mutex;

struct ScriptState {
    data: ArrayList<u8>;
    writes: u32;
    drops: u32;
    step: u32;
}

fn new_script(): AtomicShared<Mutex<ScriptState>> {
    return AtomicShared<Mutex<ScriptState>>::new(Mutex<ScriptState>::new(ScriptState {
        data: ArrayList<u8>::new(),
        writes: 0,
        drops: 0,
        step: 0,
    }));
}

struct ScriptWriter: Write {
    st: AtomicShared<Mutex<ScriptState>>;
}

mut fn ScriptWriter::Write.write(bytes: Slice<u8>): usize fails IoError {
    var g = self.st.get().lock();
    let s = g.get_mut();
    s.writes = s.writes + 1;
    let cur = s.step;
    s.step = cur + 1;
    // Step 0: short write 3 bytes
    // Step 1: fail would_block
    // Step 2: short write 2 bytes
    // Step 3: fail broken_pipe
    // Step 4+: write all remaining bytes
    if (cur == 0) {
        let take: usize = if (bytes.len() < 3) { bytes.len() } else { 3 };
        var i: usize = 0;
        while (i < take) {
            s.data.push(bytes[i]);
            i += 1;
        }
        return ok(take);
    }
    if (cur == 1) {
        return err(IoError { kind: ErrorKind::would_block, code: 11 });
    }
    if (cur == 2) {
        let take: usize = if (bytes.len() < 2) { bytes.len() } else { 2 };
        var i: usize = 0;
        while (i < take) {
            s.data.push(bytes[i]);
            i += 1;
        }
        return ok(take);
    }
    if (cur == 3) {
        return err(IoError { kind: ErrorKind::broken_pipe, code: 32 });
    }
    var i: usize = 0;
    while (i < bytes.len()) {
        s.data.push(bytes[i]);
        i += 1;
    }
    return ok(bytes.len());
}

drop fn ScriptWriter(self: &mut ScriptWriter) {
    var g = self.st.get().lock();
    let s = g.get_mut();
    s.drops = s.drops + 1;
}

fn main(): void fails IoError {
    let st = new_script();
    var bw = BufWriter<ScriptWriter>::with_capacity(64, ScriptWriter { st: st.clone() });
    try bw.write_str("hello ");
    try bw.write_str("world!");
    assert(bw.buffered() == 12, "all 12 bytes buffered before finish");

    // Attempt 1: writes "hel" (3 bytes), then fails would_block leaving 9-byte tail "lo world!".
    var retry1 = match (move bw).finish() {
        ok(w) => {
            discard move w;
            assert(false, "attempt 1 must fail would_block");
            return ok();
        },
        err(e) => (move e).into_writer(),
    };
    assert(retry1.buffered() == 9, "exact 9-byte tail preserved after first failure");
    {
        let g = st.get().lock();
        assert(g.get().data.as_slice().eq("hel".bytes()), "prefix accepted once");
    }

    // Attempt 2: writes "lo" (2 bytes), then fails broken_pipe leaving 7-byte tail " world!".
    let retry2 = match (move retry1).finish() {
        ok(w) => {
            discard move w;
            assert(false, "attempt 2 must fail broken_pipe");
            return ok();
        },
        err(e) => (move e),
    };
    let err2 = retry2.error;
    let w2 = (move retry2).into_writer();
    match err2.kind {
        .broken_pipe => {},
        _ => { assert(false, "expected broken_pipe"); },
    }
    assert(w2.buffered() == 7, "exact 7-byte tail preserved after second failure");
    {
        let g = st.get().lock();
        assert(g.get().data.as_slice().eq("hello".bytes()), "second prefix accepted once");
    }

    // Attempt 3: finishes remaining 7-byte tail and returns ScriptWriter cleanly.
    let inner = match (move w2).finish() {
        ok(w) => move w,
        err(e) => {
            return err((move e).abort());
        },
    };
    discard move inner;
    {
        let g = st.get().lock();
        let s = g.get();
        assert(s.writes == 5, "exact write count with zero extra retries");
        assert(s.drops == 1, "inner dropped once");
        assert(s.data.as_slice().eq("hello world!".bytes()), "exact byte-for-byte output");
    }

    // Also verify into_inner delegates cleanly and preserves tail on failure.
    let st2 = new_script();
    var bw2 = BufWriter<ScriptWriter>::with_capacity(64, ScriptWriter { st: st2.clone() });
    try bw2.write_str("abcdef");
    var r2 = match (move bw2).into_inner() {
        ok(w) => {
            discard move w;
            assert(false, "into_inner attempt 1 must fail");
            return ok();
        },
        err(e) => (move e).into_writer(),
    };
    assert(r2.buffered() == 3, "into_inner preserves unwritten tail");
    let inner2 = (move r2).abort();
    discard move inner2;
    {
        let g = st2.get().lock();
        assert(g.get().data.as_slice().eq("abc".bytes()), "abort after into_inner writes nothing more");
        assert(g.get().writes == 2, "no write call during abort");
    }
    return ok();
}
"""
            )

        def test_abort_error_cleanup_and_async_cancel_never_retry(self):
            self.build_and_run(
                """module main;
import std::atomic::Atomic;
import std::collection::ArrayList;
import std::io::BufFinishError;
import std::io::BufWriter;
import std::io::IoError;
import std::io::ErrorKind;
import std::io::Write;
import std::slice;
import std::sync::AtomicShared;
import std::sync::Mutex;
import std::task;
import std::task::Cx;
import std::task::Operation;
import std::task::Poll;
import std::task::Waker;

struct Trace {
    data: ArrayList<u8>;
    writes: u32;
    drops: u32;
    fail_all: bool;
}

fn new_trace(fail_all: bool): AtomicShared<Mutex<Trace>> {
    return AtomicShared<Mutex<Trace>>::new(Mutex<Trace>::new(Trace {
        data: ArrayList<u8>::new(),
        writes: 0,
        drops: 0,
        fail_all: fail_all,
    }));
}

struct TraceWriter: Write {
    tr: AtomicShared<Mutex<Trace>>;
}

mut fn TraceWriter::Write.write(bytes: Slice<u8>): usize fails IoError {
    var g = self.tr.get().lock();
    let t = g.get_mut();
    t.writes = t.writes + 1;
    if (t.fail_all) {
        return err(IoError { kind: ErrorKind::broken_pipe, code: 1 });
    }
    var i: usize = 0;
    while (i < bytes.len()) {
        t.data.push(bytes[i]);
        i += 1;
    }
    return ok(bytes.len());
}

drop fn TraceWriter(self: &mut TraceWriter) {
    var g = self.tr.get().lock();
    let t = g.get_mut();
    t.drops = t.drops + 1;
}

fn fail_after_buffering(tr: AtomicShared<Mutex<Trace>>): void fails IoError {
    var bw = BufWriter<TraceWriter>::with_capacity(64, TraceWriter { tr: move tr });
    try bw.write_str("should-not-flush-on-err");
    // Unwinding via err() must drop bw without attempting any write!
    if (true) {
        return err(IoError { kind: ErrorKind::other, code: 7 });
    }
    let w = (move bw).abort();
    discard move w;
    return ok();
}

struct PendingNever: Operation {
    armed: AtomicShared<Atomic<bool>>;
}
type PendingNever::Output = u8;

mut fn PendingNever.poll(cx: &mut Cx): Poll<u8> {
    self.armed.get().store_explicit(true, .release);
    return Poll<u8>::pending;
}

async fn ready_first(armed: AtomicShared<Atomic<bool>>): u8 {
    return 1;
}

async fn hold_bufwriter_across_await(tr: AtomicShared<Mutex<Trace>>, armed: AtomicShared<Atomic<bool>>): u8 {
    var bw = BufWriter<TraceWriter>::with_capacity(64, TraceWriter { tr: move tr });
    match bw.write_str("buffered-before-cancel") {
        ok() => {},
        err(e) => { discard e; },
    }
    discard await PendingNever { armed: move armed };
    let inner = (move bw).abort();
    discard move inner;
    return 0;
}

async fn hold_finish_error_across_await(tr: AtomicShared<Mutex<Trace>>, armed: AtomicShared<Atomic<bool>>): u8 {
    var bw = BufWriter<TraceWriter>::with_capacity(64, TraceWriter { tr: move tr });
    match bw.write_str("buffered-before-finish-cancel") {
        ok() => {},
        err(e) => { discard e; },
    }
    let ferr = match (move bw).finish() {
        ok(w) => {
            discard move w;
            return 0;
        },
        err(e) => move e,
    };
    discard await PendingNever { armed: move armed };
    discard (move ferr).abort();
    return 1;
}

fn main(): void fails IoError {
    // 1. Explicit abort() discards buffered data with zero writes.
    let t1 = new_trace(false);
    var bw1 = BufWriter<TraceWriter>::with_capacity(64, TraceWriter { tr: t1.clone() });
    try bw1.write_str("aborted-bytes");
    let inner1 = (move bw1).abort();
    discard move inner1;
    {
        let g = t1.get().lock();
        assert(g.get().writes == 0, "abort never writes");
        assert(g.get().data.len() == 0, "abort discards buffer");
        assert(g.get().drops == 1, "inner dropped once on abort");
    }

    // 2. BufFinishError.abort() after failed finish never retries writes.
    let t2 = new_trace(true);
    var bw2 = BufWriter<TraceWriter>::with_capacity(64, TraceWriter { tr: t2.clone() });
    try bw2.write_str("fail-once");
    match (move bw2).finish() {
        ok(w) => {
            discard move w;
            assert(false, "expected flush failure");
        },
        err(e) => {
            let err_out = (move e).abort();
            match err_out.kind {
                .broken_pipe => {},
                _ => { assert(false, "expected broken_pipe"); },
            }
        },
    }
    {
        let g = t2.get().lock();
        assert(g.get().writes == 1, "BufFinishError.abort must not retry flush");
        assert(g.get().drops == 1, "inner dropped once");
    }

    // 3. Error cleanup (`err` exit while BufWriter is live) never writes or retries.
    let t3 = new_trace(false);
    match fail_after_buffering(t3.clone()) {
        ok() => { assert(false, "expected error return"); },
        err(_) => {},
    }
    {
        let g = t3.get().lock();
        assert(g.get().writes == 0, "error cleanup never flushes live BufWriter");
        assert(g.get().data.len() == 0, "error cleanup writes 0 bytes");
        assert(g.get().drops == 1, "inner dropped once on error cleanup");
    }

    // 4. Async cancellation (dropping suspended Operation holding BufWriter via select) never writes.
    let t4 = new_trace(false);
    let armed = AtomicShared<Atomic<bool>>::new(Atomic<bool>::new(false));
    let won = task::block_on(task::select(
        hold_bufwriter_across_await(t4.clone(), armed.clone()),
        ready_first(armed.clone()),
    ));
    assert(won.is_right(), "ready branch won and cancelled holding branch");
    assert(armed.get().load_explicit(.acquire), "holding branch reached await with live BufWriter");
    {
        let g = t4.get().lock();
        assert(g.get().writes == 0, "cancellation drop never flushes");
        assert(g.get().data.len() == 0, "cancellation writes 0 bytes");
        assert(g.get().drops == 1, "inner dropped once on cancel");
    }

    // 5. Async cancellation while holding BufFinishError across await drops cleanly with zero retry writes.
    let t5 = new_trace(true);
    let armed5 = AtomicShared<Atomic<bool>>::new(Atomic<bool>::new(false));
    let won5 = task::block_on(task::select(
        hold_finish_error_across_await(t5.clone(), armed5.clone()),
        ready_first(armed5.clone()),
    ));
    assert(won5.is_right(), "ready branch won and cancelled BufFinishError holder");
    assert(armed5.get().load_explicit(.acquire), "holder reached await with live BufFinishError");
    {
        let g = t5.get().lock();
        assert(g.get().writes == 1, "async cancellation holding BufFinishError must not retry writes");
        assert(g.get().drops == 1, "inner dropped once on BufFinishError cancel");
    }

    return ok();
}
"""
            )

        def test_write_short_prefix_followed_by_error_line_mode_and_passthrough(self):
            self.build_and_run(
                """module main;
import std::collection::ArrayList;
import std::io::BufWriter;
import std::io::IoError;
import std::io::ErrorKind;
import std::io::Write;
import std::slice;
import std::sync::AtomicShared;
import std::sync::Mutex;

struct StepState {
    data: ArrayList<u8>;
    step: u32;
    limit: usize;
    fail_after_first: bool;
}

fn new_step(limit: usize, fail_after_first: bool): AtomicShared<Mutex<StepState>> {
    return AtomicShared<Mutex<StepState>>::new(Mutex<StepState>::new(StepState {
        data: ArrayList<u8>::new(),
        step: 0,
        limit: limit,
        fail_after_first: fail_after_first,
    }));
}

struct StepWriter: Write {
    st: AtomicShared<Mutex<StepState>>;
}

mut fn StepWriter::Write.write(bytes: Slice<u8>): usize fails IoError {
    var g = self.st.get().lock();
    let s = g.get_mut();
    let cur = s.step;
    s.step = cur + 1;
    if (s.fail_after_first && cur == 1) {
        return err(IoError { kind: ErrorKind::would_block, code: 11 });
    }
    var take = bytes.len();
    if (cur == 0 && s.limit < take) {
        take = s.limit;
    }
    var i: usize = 0;
    while (i < take) {
        s.data.push(bytes[i]);
        i += 1;
    }
    return ok(take);
}

fn finish_or_abort(bw: BufWriter<StepWriter>): void fails IoError {
    match (move bw).finish() {
        ok(w) => {
            discard move w;
            return ok();
        },
        err(e) => {
            return err((move e).abort());
        },
    }
}

fn main(): void fails IoError {
    // 1. Pass-through write (bytes.len() >= size): short write 5, then error -> returns ok(5).
    let s1 = new_step(5, true);
    var bw1 = BufWriter<StepWriter>::with_capacity(8, StepWriter { st: s1.clone() });
    let msg1 = "abcdefghijkl".bytes();
    let n1 = try bw1.write(msg1);
    assert(n1 == 5, "passthrough returns exact 5-byte accepted prefix");
    let n1b = try bw1.write(msg1[n1..msg1.len()]);
    assert(n1b == 7, "retry writes remaining 7 bytes");
    try finish_or_abort(move bw1);
    {
        let g = s1.get().lock();
        assert(g.get().data.as_slice().eq(msg1), "passthrough exact no-dup output");
    }

    // 2. Line-mode pass-through (lines > size - held.len()): short write 4000, then error -> returns ok(4000).
    let s2 = new_step(4000, true);
    var bw2 = BufWriter<StepWriter>::line_flushed(StepWriter { st: s2.clone() });
    var msg2_list = ArrayList<u8>::new();
    var k: usize = 0;
    while (k < 8197) {
        msg2_list.push(65 + ((k % 26) as u8));
        k += 1;
    }
    msg2_list.push(10); // newline -> lines = 8198 > 8192
    msg2_list.push(88); // X
    msg2_list.push(89); // Y
    let msg2 = msg2_list.as_slice();
    let n2 = try bw2.write(msg2);
    assert(n2 == 4000, "line-mode passthrough returns 4000-byte accepted prefix");
    let n2b = try bw2.write(msg2[n2..msg2.len()]);
    assert(n2b == 4200, "line-mode retry completes remaining 4200 bytes");
    try finish_or_abort(move bw2);
    {
        let g = s2.get().lock();
        assert(g.get().data.as_slice().eq(msg2), "line-mode passthrough exact no-dup output");
    }

    // 3. Line-mode buffered fit (lines <= size - held.len()) with mid-flush short write + error -> returns ok(lines).
    let s3 = new_step(2, true);
    var bw3 = BufWriter<StepWriter>::line_flushed(StepWriter { st: s3.clone() });
    let msg3 = "hi\\ntail".bytes();
    let n3 = try bw3.write(msg3);
    assert(n3 == 3, "line-mode buffered fit reports accepted line prefix");
    assert(bw3.buffered() == 1, "unflushed newline byte remains in held buffer");
    let n3b = try bw3.write(msg3[n3..msg3.len()]);
    assert(n3b == 4, "caller continues with tail after newline");
    try finish_or_abort(move bw3);
    {
        let g = s3.get().lock();
        assert(g.get().data.as_slice().eq(msg3), "line-mode buffered fit exact no-dup output");
    }
    return ok();
}
""",
            )

        def test_compile_fail_unconsumed_bufwriter_rejected(self):
            # 1. Normal return with unconsumed BufWriter -> E0208.
            self.check_fail(
                """module main;
import std::io;

fn main(): void fails io::IoError {
    var out = io::BufWriter::new(io::stdout());
    try out.write_str("hello");
    return ok();
}
""",
                "E0208",
            )

            # 2. Conditionally consumed BufWriter (only one branch consumes) -> E0208.
            self.check_fail(
                """module main;
import std::io;

fn work(flag: bool): void fails io::IoError {
    var out = io::BufWriter::new(io::stdout());
    try out.write_str("hello");
    if (flag) {
        discard (move out).abort();
    }
    return ok();
}

fn main(): void {}
""",
                "E0208",
            )

            # 3. Unconsumed BufFinishError on error-handled path -> E0208.
            self.check_fail(
                """module main;
import std::io;

fn main(): void {
    let out = io::BufWriter::new(io::stdout());
    match (move out).finish() {
        ok(_) => {},
        err(e) => {
            // Forgot to consume linear BufFinishError / retry or abort!
        },
    }
}
""",
                "E0208",
            )

    return [("Ld035BufWriterTests", Ld035BufWriterTests)]


def _section_borrowed_errors() -> list[tuple[str, type[unittest.TestCase]]]:
    """LD-039 tests: borrowed error deferral evidence & negative escape suite across try, wraps, temporaries, and async."""

    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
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


    COMMON_HEADER = """module main;
import std::string;
import std::string::String;
import std::string::StringView;
import std::task;
import std::task::Cx;
import std::task::Operation;
import std::task::Poll;

ref struct RefErr {
    msg: StringView;
}

ref enum RefEnumErr {
    bad { msg: StringView },
}

enum OwnedErr {
    failed,
}

struct PendingOnce: Operation {
    done: bool;
}
type PendingOnce::Output = i32;

mut fn PendingOnce.poll(cx: &mut Cx): Poll<i32> {
    if (!self.done) {
        self.done = true;
        cx.waker().wake();
        return Poll<i32>::pending;
    }
    return Poll<i32>::ready { value: 1 };
}
"""


    class Ld039BorrowedErrorsTests(unittest.TestCase):
        def setUp(self):
            work = tempfile.TemporaryDirectory(prefix="ld039-")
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

        def invoke(self, *args):
            return subprocess.run(
                [str(COMPILER), *args],
                cwd=self.root,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=120,
            )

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

        def build_and_run(self, name: str, source: str, expected_exit: int = 0):
            src = self.root / f"{name}.agni"
            exe = self.root / (f"{name}.exe" if os.name == "nt" else name)
            src.write_text(source, encoding="utf-8")
            res = self.invoke("build", str(src), "-o", str(exe), "--cache-root", str(self.root / "cache"))
            self.assertEqual(res.returncode, 0, (name, res.stdout, res.stderr))
            run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
            self.assertEqual(run.returncode, expected_exit, (name, run.stdout, run.stderr))
            return run

        def test_a_try_propagation_escapes_rejected(self):
            # 1. Borrowed error from a local String returned directly without static/parameter origin -> E0204.
            self.check_reject(
                "try_local_err",
                COMMON_HEADER
                + """
fn leaf_local(): i32 fails RefErr {
    let s = String::from("boom");
    return err(RefErr { msg: s.view() });
}
fn main(): i32 {
    discard leaf_local();
    return 0;
}
""",
                ("E0204",),
            )

            # 2. Propagating borrowed error via `try` out of a function whose source is a local owner -> E0204.
            self.check_reject(
                "try_propagate_local_source",
                COMMON_HEADER
                + """
fn borrow_fail(s: &String): i32 fails RefErr from s {
    return err(RefErr { msg: s.view() });
}
fn caller(): i32 fails RefErr {
    let local = String::from("err");
    let v = try borrow_fail(&local);
    return ok(v);
}
fn main(): i32 {
    discard caller();
    return 0;
}
""",
                ("E0204",),
            )

            # 3. With two borrowed inputs, wrong `from` origin fails E0204, and omitting `from`
            # defaults to the union of all borrowed inputs (L-OWN.7), keeping `b` borrowed at the caller
            # so mutating `b` while holding the result fails with E0202.
            self.check_reject(
                "try_wrong_from",
                COMMON_HEADER
                + """
fn borrow_fail(s: &String): i32 fails RefErr from s {
    return err(RefErr { msg: s.view() });
}
fn caller(a: &String, b: &String): i32 fails RefErr from a {
    let v = try borrow_fail(b);
    return ok(v);
}
fn main(): i32 { return 0; }
""",
                ("E0204",),
            )
            self.check_reject(
                "try_union_default_borrows_both",
                COMMON_HEADER
                + """
fn borrow_fail(s: &String): i32 fails RefErr from s {
    return err(RefErr { msg: s.view() });
}
fn caller(a: &String, b: &String): i32 fails RefErr {
    let v = try borrow_fail(a);
    return ok(v);
}
fn main(): i32 {
    let a = String::from("a");
    var b = String::from("b");
    let r = caller(&a, &b);
    b.push_str("c");
    match r {
        ok(v) => { return v; }
        err(e) => { return e.msg.byte_len() as i32; }
    }
}
""",
                ("E0202",),
            )

            # 4. Holding a borrowed Result while mutating its source -> E0202.
            self.check_reject(
                "result_conflict_mut",
                COMMON_HEADER
                + """
fn borrow_fail(s: &String): i32 fails RefErr from s {
    return err(RefErr { msg: s.view() });
}
fn main(): i32 {
    var s = String::from("abc");
    let r = borrow_fail(&s);
    s.push_str("def");
    match r {
        ok(v) => { return v; }
        err(e) => { return e.msg.byte_len() as i32; }
    }
}
""",
                ("E0202",),
            )

        def test_b_wraps_borrowed_error_escapes_rejected(self):
            # 1. Plain enum wrapping a `ref struct` error payload -> E0207.
            self.check_reject(
                "plain_wraps_ref_struct",
                COMMON_HEADER
                + """
enum Outer {
    inner wraps RefErr,
}
fn main(): i32 { return 0; }
""",
                ("E0207",),
            )

            # 2. Plain enum wrapping a `ref enum` error payload -> E0207.
            self.check_reject(
                "plain_wraps_ref_enum",
                COMMON_HEADER
                + """
enum Outer {
    inner wraps RefEnumErr,
}
fn main(): i32 { return 0; }
""",
                ("E0207",),
            )

            # 3. Plain enum wrapping a borrowed reference error -> E0305 / E0207.
            self.check_reject(
                "plain_wraps_ref",
                COMMON_HEADER
                + """
enum Outer {
    inner wraps &OwnedErr,
}
fn main(): i32 { return 0; }
""",
                ("E0305", "E0207"),
            )

            # 4 & 5. `ref enum` wrapping `RefErr` cannot escape local owner via `try` or implicit `return` -> E0204.
            self.check_reject(
                "ref_enum_wraps_try_escape",
                COMMON_HEADER
                + """
ref enum RefOuter {
    inner wraps RefErr,
}
fn inner_fail(s: &String): i32 fails RefErr from s {
    return err(RefErr { msg: s.view() });
}
fn wrap_local(): i32 fails RefOuter {
    let s = String::from("local");
    let x = try inner_fail(&s);
    return ok(x);
}
fn main(): i32 {
    discard wrap_local();
    return 0;
}
""",
                ("E0204",),
            )
            self.check_reject(
                "ref_enum_wraps_return_escape",
                COMMON_HEADER
                + """
ref enum RefOuter {
    inner wraps RefErr,
}
fn inner_fail(s: &String): i32 fails RefErr from s {
    return err(RefErr { msg: s.view() });
}
fn wrap_return_local(): i32 fails RefOuter {
    let s = String::from("local");
    return inner_fail(&s);
}
fn main(): i32 {
    discard wrap_return_local();
    return 0;
}
""",
                ("E0204",),
            )

        def test_c_temporary_owner_borrowed_errors_rejected(self):
            # 1. Returning a borrowed error built from a temporary `String::from(...)` -> E0204.
            self.check_reject(
                "temp_owner_return_err",
                COMMON_HEADER
                + """
fn make_tmp(): i32 fails RefErr {
    return err(RefErr { msg: String::from("temp").view() });
}
fn main(): i32 {
    discard make_tmp();
    return 0;
}
""",
                ("E0204",),
            )

            # 2. Binding a Result whose error borrows from a temporary `String` in the initializer -> E0902 / E0204.
            self.check_reject(
                "temp_owner_let_result",
                COMMON_HEADER
                + """
fn borrow_fail(s: &String): i32 fails RefErr from s {
    return err(RefErr { msg: s.view() });
}
fn main(): i32 {
    let r = borrow_fail(&String::from("ephemeral"));
    match r {
        ok(v) => { return v; }
        err(e) => { return e.msg.byte_len() as i32; }
    }
}
""",
                ("E0902", "E0204"),
            )

            # 3. `try` propagating a borrowed error from a temporary owner out of caller -> E0204.
            self.check_reject(
                "temp_owner_try_escape",
                COMMON_HEADER
                + """
fn borrow_sv(v: StringView): i32 fails RefErr from v {
    return err(RefErr { msg: v });
}
fn outer(cond: bool): i32 fails RefErr {
    if (cond) {
        let x = try borrow_sv(String::from("temp").view());
        return ok(x);
    }
    return ok(0);
}
fn main(): i32 {
    discard outer(true);
    return 0;
}
""",
                ("E0204",),
            )

        def test_d_async_suspension_borrowed_errors_rejected(self):
            # 1. `async fn` returning a borrowed error (`RefErr`) is explicitly refused (`E0901`).
            self.check_reject(
                "async_return_borrowed_err",
                COMMON_HEADER
                + """
fn borrow_fail(s: &String): i32 fails RefErr from s {
    return err(RefErr { msg: s.view() });
}
@task::local
async fn bad(): i32 fails RefErr {
    let s = String::from("frame");
    let r = borrow_fail(&s);
    discard await PendingOnce { done: false };
    match r {
        ok(v) => { return ok(v); }
        err(e) => { return err(e); }
    }
}
fn main(): i32 { return 0; }
""",
                ("E0901",),
            )

            # 2. Retired `gen fn` frame check fails cleanly with E0901, while L10.5 keeps
            # pinned `@task::local async fn` frames working (covered in positive controls below).
            self.check_reject(
                "gen_frame_borrowed_result_across_yield",
                COMMON_HEADER
                + """
fn borrow_fail(s: &String): i32 fails RefErr from s {
    return err(RefErr { msg: s.view() });
}
gen fn bad(): i32 {
    let s = String::from("frame");
    let r = borrow_fail(&s);
    yield 1;
    let out = match r {
        ok(v) => v,
        err(e) => e.msg.byte_len() as i32,
    };
    yield out;
}
fn main(): i32 { return 0; }
""",
                ("E0901",),
            )

            # 3. Default Send/Share `async fn` holding `!Transfer`/`!Share` borrowed error (`&Cell<i32>`) across `await` -> E0865 / E0209.
            self.check_reject(
                "async_borrowed_cell_err_across_await",
                COMMON_HEADER.replace("import std::task;", "import std::cell::Cell;\nimport std::task;")
                + """
ref struct CellErr {
    cell: &Cell<i32>;
}
fn check_cell(c: &Cell<i32>): i32 fails CellErr from c {
    return err(CellErr { cell: c });
}
async fn bad(): i32 {
    let c = Cell<i32>::new(1);
    let r = check_cell(&c);
    discard await PendingOnce { done: false };
    match r {
        ok(x) => { return x; }
        err(e) => { return e.cell.get(); }
    }
}
fn main(): i32 { return 0; }
""",
                ("E0865", "E0209"),
            )

        def test_positive_control_owned_error_wrapping_and_scoped_ref_error(self):
            # Owned error wrapping (`wraps`) + strictly local borrowed error (handled in scope, never escaping)
            # + L-OWN.7 explicit `from a` narrowing + L10.5 pinned `@task::local` frame-local borrowed error across await.
            self.build_and_run(
                "positive_controls",
                COMMON_HEADER
                + """
enum InnerOwned {
    io_bad,
}
enum OuterOwned {
    inner wraps InnerOwned,
}
fn fail_owned(): i32 fails InnerOwned {
    return err(.io_bad);
}
fn wrap_owned(): i32 fails OuterOwned {
    let v = try fail_owned();
    return ok(v);
}
fn check_input(s: &String): i32 fails RefErr from s {
    if (s.len() == 0) {
        return err(RefErr { msg: s.view() });
    }
    return ok(s.len() as i32);
}
fn narrow_caller(a: &String, _b: &String): i32 fails RefErr from a {
    return check_input(a);
}
@task::local
async fn local_frame_ref_err(): i32 {
    let empty = String::from("");
    let r = check_input(&empty);
    discard await PendingOnce { done: false };
    match r {
        ok(v) => { return v + 100; }
        err(e) => { return e.msg.byte_len() as i32; }
    }
}
async fn async_owned(): i32 fails OuterOwned {
    discard await PendingOnce { done: false };
    let v = try wrap_owned();
    return ok(v);
}
fn main(): i32 {
    let s = String::from("ok");
    var b = String::from("b");
    let narrowed = narrow_caller(&s, &b);
    b.push_str("c");
    let n = match narrowed {
        ok(v) => v,
        err(_e) => 0,
    };
    if (n != 2 || b.len() != 2) {
        return 1;
    }
    if (task::block_on(local_frame_ref_err()) != 0) {
        return 3;
    }
    match task::block_on(async_owned()) {
        ok(_v) => { return 2; }
        err(e) => {
            match e {
                .inner { cause } => {
                    match cause {
                        .io_bad => { return 0; }
                    }
                }
            }
        }
    }
}
""",
                expected_exit=0,
            )

    return [("Ld039BorrowedErrorsTests", Ld039BorrowedErrorsTests)]


def _section_empty_slice() -> list[tuple[str, type[unittest.TestCase]]]:
    """AS-07 tests: narrow identity-based `std::slice::empty<T>()` contract and diagnostics.

Covers:
  Positive:
  - zero len, aligned pointer, non-null pointer, static validity (returned from local scope)
  - borrowed elements (`StringView`, `&i32`)
  - generic wrappers over `slice::empty<T>()`
  - zero heap allocation in emitted LLVM IR (with positive allocator control)
  - clean and cached (warm snapshot/build) builds
  Negative:
  - unrelated same-named `empty` fn without borrowed input -> E0204
  - lookalike module (`my::std::slice::empty`) -> E0204
  - `@runtime::lang_item("slice_empty")` outside shipped stdlib -> E0801
  - illegal returned loan / nested loan -> E0204 / E0902

Usage:
  python -I tests/test_as07_empty_slice.py [<agni>] [<work_dir>]
"""
    import json
    import os
    from pathlib import Path
    import re
    import shutil
    import subprocess
    import sys

    sys.path.insert(0, str(_AGNI_TESTS_DIR))
    from agni_tool import find_agni

    HERE = _AGNI_TESTS_DIR
    REPO = HERE.parent
    EXE = ".exe" if os.name == "nt" else ""
    ALLOC_CALL_RE = re.compile(
        r"\bcall\b[^\n]*@(?:agni_allocate|crux_alloc|crux_realloc|malloc|calloc|realloc|aligned_alloc|_aligned_malloc|HeapAlloc)\b"
    )


    def run_agni(agni, args, env=None):
        run_env = os.environ.copy()
        if env:
            run_env.update(env)
        else:
            run_env.setdefault("AGNI_STD_CACHE", "off")
        return subprocess.run(
            [str(agni), *args],
            env=run_env,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
        )


    def extract_llvm_define(ir_text, symbol_fragment):
        pattern = re.compile(
            rf"^define\b[^\n]*@{re.escape(symbol_fragment)}\([^\n]*\)\s*[^{{\n]*\{{(.*?)^\}}",
            re.M | re.S,
        )
        matches = list(pattern.finditer(ir_text))
        assert len(matches) == 1, f"expected 1 define matching @{symbol_fragment}, got {len(matches)}"
        body = matches[0].group(1)
        assert body.strip(), f"empty body for @{symbol_fragment}"
        return body


    def main(argv=None):
        argv = sys.argv[1:] if argv is None else argv
        agni = find_agni(argv[0] if len(argv) >= 1 else None)
        work = Path(argv[1]).resolve() if len(argv) >= 2 else (REPO / "build-release" / "test-as07-work")
        shutil.rmtree(work, ignore_errors=True)
        work.mkdir(parents=True, exist_ok=True)
        try:
            # 1. Positive runtime tests: zero len, alignment, non-null, static validity,
            #    borrowed elements (StringView, &i32), and generic forwarding.
            pos_src = work / "empty_pos.agni"
            pos_src.write_text(
                "module main;\n"
                "import std::memory::core as mem;\n"
                "import std::slice;\n"
                "import std::string::StringView;\n"
                "\n"
                "struct align16_t {\n"
                "    a: u64;\n"
                "    b: u64;\n"
                "}\n"
                "\n"
                "struct Box { v: i32; }\n"
                "\n"
                "fn static_empty_i32(): Slice<i32> {\n"
                "    return slice::empty<i32>();\n"
                "}\n"
                "\n"
                "fn static_empty_sv(): Slice<StringView> {\n"
                "    return slice::empty<StringView>();\n"
                "}\n"
                "\n"
                "fn static_empty_ref(): Slice<&i32> {\n"
                "    return slice::empty<&i32>();\n"
                "}\n"
                "\n"
                "fn generic_empty_len<ref T>(): usize {\n"
                "    let s: Slice<T> = slice::empty<T>();\n"
                "    return s.len();\n"
                "}\n"
                "\n"
                "pub fn zero_alloc_probe(): usize {\n"
                "    let s = slice::empty<u64>();\n"
                "    return s.len();\n"
                "}\n"
                "\n"
                "pub fn alloc_control_probe(): usize {\n"
                "    let b = new Box { v: 7 };\n"
                "    return b.v as usize;\n"
                "}\n"
                "\n"
                "fn main(): i32 {\n"
                "    let s1 = static_empty_i32();\n"
                "    if (!s1.is_empty() || s1.len() != 0) { return 1; }\n"
                "    let p1 = s1.as_ptr().addr();\n"
                "    if (p1 == 0 || (p1 % mem::align_of<i32>()) != 0) { return 2; }\n"
                "\n"
                "    let s16 = slice::empty<align16_t>();\n"
                "    let p16 = s16.as_ptr().addr();\n"
                "    if (p16 == 0 || (p16 % mem::align_of<align16_t>()) != 0) { return 3; }\n"
                "\n"
                "    let s_sv = static_empty_sv();\n"
                "    if (s_sv.len() != 0) { return 4; }\n"
                "\n"
                "    let s_ref = static_empty_ref();\n"
                "    if (s_ref.len() != 0) { return 5; }\n"
                "\n"
                "    if (generic_empty_len<u8>() != 0 || generic_empty_len<StringView>() != 0) { return 6; }\n"
                "    if (generic_empty_len<&i32>() != 0) { return 6; }\n"
                "\n"
                "    if (zero_alloc_probe() != 0 || alloc_control_probe() != 7) { return 7; }\n"
                "    return 0;\n"
                "}\n",
                encoding="utf-8",
            )
            exe = work / f"empty_pos{EXE}"
            cache_dir = work / "cache"
            std_cache = work / "std-cache"
            warm_env = os.environ.copy()
            warm_env["AGNI_STD_CACHE"] = str(std_cache)
            warm_env["AGNI_STD_SNAPSHOT"] = "on"
            warm_env["AGNI_DAEMON"] = "off"

            # Clean build + --emit-llvm check.
            r_clean = run_agni(
                agni,
                [
                    "build",
                    str(pos_src),
                    "--backend=llvm",
                    "--emit-llvm",
                    "--cache-root",
                    str(cache_dir),
                    "-o",
                    str(exe),
                    "--format",
                    "json",
                ],
                env=warm_env,
            )
            assert r_clean.returncode == 0, f"clean build failed:\n{r_clean.stdout}\n{r_clean.stderr}"
            r_run = subprocess.run([str(exe)], capture_output=True, text=True)
            assert r_run.returncode == 0, f"run failed rc={r_run.returncode}\n{r_run.stdout}\n{r_run.stderr}"

            ll_files = list(cache_dir.rglob("*.ll"))
            assert ll_files, f"no .ll files emitted under {cache_dir}"
            ir_text = "\n".join(p.read_text(encoding="utf-8", errors="replace") for p in ll_files)
            probe_ir = extract_llvm_define(ir_text, "agni_fn_main$zero_alloc_probe")
            assert not ALLOC_CALL_RE.search(probe_ir), f"unexpected alloc in zero_alloc_probe:\n{probe_ir}"
            ctrl_ir = extract_llvm_define(ir_text, "agni_fn_main$alloc_control_probe")
            assert ALLOC_CALL_RE.search(ctrl_ir), f"positive alloc control failed to detect alloc:\n{ctrl_ir}"

            # Cached rebuild (warm std snapshot + build cache).
            r_warm = run_agni(
                agni,
                [
                    "build",
                    str(pos_src),
                    "--cache-root",
                    str(cache_dir),
                    "-o",
                    str(exe),
                    "--format",
                    "json",
                ],
                env=warm_env,
            )
            assert r_warm.returncode == 0, f"cached build failed:\n{r_warm.stdout}\n{r_warm.stderr}"
            print("ok   1. AS-07 positive: len/align/non-null, static validity, borrowed elements, generic, zero alloc, clean+cached")

            # 2. Negative tests:
            #    (a) unrelated same-named `empty` fn -> E0204
            #    (b) lookalike module `my::std::slice` -> E0204
            #    (c) user `@runtime::lang_item("slice_empty")` -> E0801
            #    (d) unrelated borrowed result without borrowed input (`Slice<StringView>` / `&i32` / local slice) -> E0204 / E0902
            #    (e) `slice::empty<&mut i32>()` nested mutable borrow -> E0902
            neg_cases = [
                (
                    "unrelated_same_name",
                    "module main;\n"
                    "fn empty<ref T>(): Slice<T> {\n"
                    "    let a: T[0] = [];\n"
                    "    return &a;\n"
                    "}\n"
                    "fn main(): i32 { return 0; }\n",
                    ("E0204",),
                ),
                (
                    "lookalike_module",
                    "module my::std::slice;\n"
                    "pub fn empty<ref T>(): Slice<T> {\n"
                    "    let a: T[0] = [];\n"
                    "    return &a;\n"
                    "}\n"
                    "fn main(): i32 { return 0; }\n",
                    ("E0204",),
                ),
                (
                    "forged_lang_item",
                    "module main;\n"
                    "@runtime::lang_item(\"slice_empty\")\n"
                    "pub fn empty<ref T>(): Slice<T> {\n"
                    "    let a: T[0] = [];\n"
                    "    return &a;\n"
                    "}\n"
                    "fn main(): i32 { return 0; }\n",
                    ("E0801",),
                ),
                (
                    "illegal_local_slice_return",
                    "module main;\n"
                    "fn leak(x: &i32): Slice<i32> from x {\n"
                    "    let arr: i32[1] = [*x];\n"
                    "    return &arr;\n"
                    "}\n"
                    "fn main(): i32 { return 0; }\n",
                    ("E0204",),
                ),
                (
                    "illegal_user_nested_borrow_slice",
                    "module main;\n"
                    "import std::string::StringView;\n"
                    "fn bad_nested(s: &StringView): Slice<StringView> from s {\n"
                    "    let arr: StringView[1] = [*s];\n"
                    "    return &arr;\n"
                    "}\n"
                    "fn main(): i32 { return 0; }\n",
                    ("E0204", "E0902"),
                ),
                (
                    "unrelated_shipped_fn_borrowed_return",
                    "module main;\n"
                    "import std::slice;\n"
                    "fn generic_wrapper<ref T>(): Slice<T> {\n"
                    "    return slice::empty<T>();\n"
                    "}\n"
                    "fn main(): i32 { return 0; }\n",
                    ("E0204",),
                ),
                (
                    "mut_ref_empty_slice",
                    "module main;\n"
                    "import std::slice;\n"
                    "fn main(): i32 {\n"
                    "    let s = slice::empty<&mut i32>();\n"
                    "    return s.len() as i32;\n"
                    "}\n",
                    ("E0902",),
                ),
            ]
            for name, code, expected_codes in neg_cases:
                p = work / f"{name}.agni"
                p.write_text(code, encoding="utf-8")
                r = run_agni(agni, ["check", str(p), "--format", "json"])
                assert r.returncode != 0, f"{name}: expected failure ({expected_codes}), got 0"
                diags = json.loads(r.stdout)["diagnostics"]
                assert any(d["code"] in expected_codes for d in diags), (name, expected_codes, diags)
            print("ok   2. AS-07 negative: same-named fn, lookalike module, forged lang_item, illegal loans, &mut element rejected")
        finally:
            shutil.rmtree(work, ignore_errors=True)

    class _WrappedScriptTests(unittest.TestCase):
        def test_empty_slice(self) -> None:
            rc = main([str(get_compiler()), str(get_work_dir() / 'empty_slice')])
            if isinstance(rc, int):
                self.assertEqual(rc, 0)

    return [("EmptySliceTests", _WrappedScriptTests)]


def _section_late_capabilities() -> list[tuple[str, type[unittest.TestCase]]]:
    """Late generic instances must agree with the same types formed in signatures."""

    import json
    import os
    from pathlib import Path
    import subprocess
    import sys
    import tempfile
    import time
    import unittest
    import uuid


    A = "struct A<T> { next: own B<T>?; v: T; }"
    B = "struct B<T> { back: A<T>; }"
    NEED = "fn need<T: Copy>() {}"
    DROP = 'drop fn A(self: &mut Self) { discard io::println("dropped"); }'


    def source(a=A, b=B, *, first="A", signature=False, reverse=False, extra="", body="need<B<u8>>();"):
        early = f"fn early(x: &{first}<u8>) {{}}" if signature else ""
        start = f"let start: {first}<u8>? = null;"
        declarations = [b, a] if reverse else [a, b]
        return "\n".join(["module main;", extra, *declarations, early, NEED,
                          f"fn main() {{ {start} {body} }}"])


    class LateCapabilities(unittest.TestCase):
        def setUp(self):
            work = tempfile.TemporaryDirectory(prefix="late-caps-")
            self.addCleanup(work.cleanup)
            self.root = Path(work.name)
            self.env = dict(os.environ, AGNI_DAEMON="off", AGNI_STD_CACHE="off",
                            AGNI_INTERNAL_SINK_CHECK="", AGNI_INTERNAL_BORROW_SMALL="")
            self.env.pop("CRUX_DAEMON", None)

        def invoke(self, *args, **env):
            return subprocess.run([COMPILER, *args], cwd=self.root, env={**self.env, **env},
                                  capture_output=True, text=True, timeout=120)

        def check(self, text, code=None, message="", *, workers=1, **env):
            path = self.root / "main.agni"
            path.write_bytes(text.encode("utf-8"))
            result = self.invoke("check", path, "--format", "json", "--diagnostics-version", "1.2",
                                 "-j", str(workers), **env)
            self.assertEqual(result.returncode, int(code is not None), (text, result.stdout, result.stderr))
            report = json.loads(result.stdout)
            self.assertEqual(report["status"] == "success", code is None, report)
            errors = [d for d in report["diagnostics"] if d["severity"] == "error"]
            if code:
                self.assertTrue(errors, report)
                self.assertEqual({d["code"] for d in errors}, {code}, report)
                self.assertIn(message, errors[0]["message"])
            return errors

        def check_site(self, text, code, message, spelling, **options):
            errors = self.check(text, code, message, **options)
            self.assertEqual(len(errors), 1, errors)
            span = errors[0]["primary_span"]
            self.assertEqual(Path(span["file"]).resolve(), (self.root / "main.agni").resolve())
            self.assertEqual(text.encode()[span["start_byte"]:span["end_byte"]], spelling.encode())
            return errors[0]["message"]

        def test_recursive_copy_argument(self):
            guard = "struct Guard<X: Copy> { n: u8; }"
            # Guard is deliberately a phantom. A cycle through its argument
            # changes Copy without creating an infinite by-value layout.
            check = "let g: Guard<A<u8>>? = null;"
            control = source(A.replace("own B", "own A"), "", extra=guard, body=check)
            expected = self.check_site(control, "E0102", "owner", check)
            for signature in (False, True):
                for reverse in (False, True):
                    field = "tag: Guard<A<T>>;"
                    fields = [field, "next: own A<T>?;"]
                    if reverse:
                        fields.reverse()
                    a = "struct A<T> { " + " ".join(fields) + " v: T; }"
                    text = source(a, "", signature=signature, extra=guard, body="")
                    with self.subTest(signature=signature, reverse=reverse):
                        actual = self.check_site(text, "E0102", "owner", field,
                                                 workers=3 if reverse else 1)
                        self.assertEqual(actual, expected)
                        self.check(text.replace("own A<T>?", "A<T>*"))
                        after = text.replace(guard + "\n", "") + "\n" + guard
                        self.check_site(after, "E0102", "owner", field)
                        self.check_site(text.replace(guard, "type Guard<X: Copy> = u8;"),
                                        "E0102", "owner", field)
            # The first failing parameter wins. A wrapper also reads the
            # unfinished record, even though the wrapper itself has no traits.
            pair = "struct Pair<X: Copy, Y: Copy> { n: u8; }"
            tag = "tag: Pair<A<T>?, A<T>>;"
            text = source(f"struct A<T> {{ {tag} next: own A<T>?; v:T; }}", "", extra=pair, body="")
            self.check_site(text, "E0102", "bound of 'X' in Pair", tag)
            self.check(source("struct A<T: Copy> { tag: Guard<T>; v: T; }", "", extra=guard, body=""))

        def test_recursive_copy_edit(self):
            daemon = dict(AGNI_DAEMON="1", AGNI_DAEMON_ID="copy-" + uuid.uuid4().hex)
            self.addCleanup(self.invoke, "--daemon-stop", **daemon)
            field = "tag: Guard<B<T>>;"
            text = source(A.replace("v: T;", field + " v: T;"),
                          extra="struct Guard<X: Copy> { n: u8; }", body="")
            # A second use of the same failed group must stay silent.
            text += "\nfn again() { let b: B<u8>? = null; }"
            self.check_site(text, "E0102", "owner", field, **daemon)
            self.check(text.replace("back: A<T>", "back: A<T>*"), **daemon)
            self.check_site(text, "E0102", "owner", field, **daemon)

        def test_recursive_copy_origin(self):
            field = "tag: Guard<A<T>>;"
            dep = self.root / "dep.agni"
            content = ("module dep;\nstruct Guard<X: Copy> { n: u8; }\n"
                       f"struct A<T> {{ {field} next: own A<T>?; v: T; }}\n"
                       "pub struct Holder<T> { a: A<T>?; }")
            dep.write_bytes(content.encode())
            for early in ("", "fn early(x: &dep::Holder<u8>) {}"):
                text = f"module main; import dep; {early} fn main() {{ let a: dep::Holder<u8>? = null; }}"
                errors = self.check(text, "E0102", "owner")
                self.assertEqual(len(errors), 1, errors)
                span = errors[0]["primary_span"]
                self.assertEqual(Path(span["file"]).resolve(), dep.resolve())
                self.assertEqual(content[span["start_byte"]:span["end_byte"]], field)

        def test_copy(self):
            shapes = [(A, B),
                      (A, "enum B<T> { item { back: A<T> }, empty }"),
                      (A, "struct B<T> { back: (A<T>, u8); }"),
                      ("enum A<T> { link { next: own B<T>?, v: T }, empty }", B)]
            for a, b in shapes:
                for reverse in (False, True):
                    for first in ("A", "B"):
                        with self.subTest(a=a, b=b, reverse=reverse, first=first):
                            text = dict(first=first, reverse=reverse)
                            early = self.check(source(a, b, **text, signature=True), "E0102", "Copy")
                            late = self.check(source(a, b, **text), "E0102", "Copy")
                            self.assertEqual(late[0]["message"], early[0]["message"])
            # A raw pointer back to A leaves B copyable.
            for first in ("A", "B"):
                self.check(source(b="struct B<T> { back: A<T>*; }", first=first))

        def test_concrete_signature_arrays(self):
            for declaration, site in (
                    ("struct Bag<T> { items: T[1]; }", "items: T[1];"),
                    ("struct Bag<T> { items: T[1]?; }", "items: T[1]?;"),
                    ("struct Bag<T> { items: (T[1], u8); }", "items: (T[1], u8);"),
                    ("enum Bag<T> { full { items: T[1] }, empty }", "items")):
                with self.subTest(declaration=declaration):
                    prefix = "module main; enum Err { bad } " + declaration
                    bag = "Bag<Result<u8, Err>>"
                    body = prefix + f" fn main() {{ let a: {bag}? = null; }}"
                    early = prefix + f" fn early(a: &{bag}) {{}} fn main() {{}}"
                    expected = self.check_site(body, "E0301", "array element", site)
                    actual = self.check_site(early, "E0301", "array element", site, workers=3)
                    self.assertEqual(actual, expected)
                    self.check(early.replace("Result<u8, Err>", "u8"))
                    self.check(early.replace("T[1]", "T*[1]"))

        def test_signature_array_behind_owner(self):
            # The element is a sibling with a provisional Result bit. Its
            # declaration can come before or after the recursive owner.
            a = "struct A<T> { next: own B<T>?; table: own Bag<T>?; v: T; }"
            site = "items: B<T>[1];"
            bag = f"struct Bag<T> {{ {site} }}"
            daemon = dict(AGNI_DAEMON="1", AGNI_DAEMON_ID="array-" + uuid.uuid4().hex)
            self.addCleanup(self.invoke, "--daemon-stop", **daemon)
            for order in ((a, B, bag), (bag, B, a)):
                prefix = "\n".join(("module main;", "enum Err { bad }", *order))
                for first in ("A", "B"):
                    with self.subTest(order=order, first=first):
                        ty = f"{first}<Result<u8, Err>>"
                        text = prefix + f"\nfn early(x: &{ty}) {{}} fn main() {{ let a: {ty}? = null; }}"
                        self.check_site(text, "E0301", "array element", site, **daemon)
                        self.check(text.replace("back: A<T>", "back: A<T>*"), **daemon)
                        self.check_site(text, "E0301", "array element", site, **daemon)

        def test_late_obligations(self):
            for signature in (False, True):
                with self.subTest(signature=signature):
                    linear = A.replace("v: T;", "v: T; token: Token;")
                    extra = "linear struct Token { n: u8; } struct Box<X> { value: X; }"
                    self.check(source(linear, extra=extra, signature=signature,
                                      body="let x: Box<B<u8>>? = null;"), "E0126", "linear")
                    result = A.replace("v: T;", "v: T; answer: Result<i32, Err>;")
                    self.check(source(result, extra="enum Err { bad }", signature=signature,
                                      body="let a: B<u8>[1]? = null;"), "E0301", "array element")

        def test_nested_argument_cannot_publish_provisional_facts(self):
            # Checking whether Box admits its argument asks for B's linear
            # bit. The cached record also carries B's still-incomplete Result
            # bit. A later array check must see the settled value.
            for arg in ("B<T>", "B<T>?"):
                extra = "enum Err { bad } struct Box<X> { value: X; }"
                a = A.replace("v: T;", f"later: own Box<{arg}>?; v: T; answer: Result<i32, Err>;")
                element = arg.replace("T", "u8")
                for signature in (False, True):
                    with self.subTest(arg=arg, signature=signature):
                        self.check(source(a, extra=extra, signature=signature,
                                          body=f"let a: ({element})[1]? = null;"), "E0301", "array element")

        def test_drop(self):
            # Each project is new. Only the std snapshot is shared. A template
            # first instantiated in a generic body also reaches substitution.
            direct = "let x = B<u8> { back: A<u8> { v: 3, next: null } };"
            extra = "import std::io;\n" + DROP
            generic = "\n".join(["module main;", "import std::io;", A, B, DROP,
                                 "fn make<U>(v: U) { let a: A<U>? = null;",
                                 "let b = B<U> { back: A<U> { v: move v, next: null } }; }",
                                 "fn main() { make(3); }"])
            cases = [source(signature=True, extra=extra, body=direct),
                     source(extra=extra, body=direct),
                     source(first="B", reverse=True, extra=extra, body=direct),
                     source(reverse=True, extra=extra, body=direct), generic, generic]
            for i, text in enumerate(cases):
                with self.subTest(case=i):
                    folder = self.root / str(i)
                    folder.mkdir()
                    src = folder / "main.agni"
                    src.write_text(text, encoding="utf-8")
                    exe = folder / ("main.exe" if os.name == "nt" else "main")
                    timing = folder / "time.json"
                    result = self.invoke("build", src, "-o", exe, "--cache-root", folder / "cache",
                                         "--timings", timing, "-j", "2", *([] if i < 3 else ["--release"]),
                                         AGNI_STD_CACHE=str(self.root / "std"), AGNI_STD_SNAPSHOT="on",
                                         AGNI_INTERNAL_RECHECK_INSTANCES=str(int(i == 5)))
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                    if i == 1:
                        counters = json.loads(timing.read_text(encoding="utf-8"))["counters"]
                        self.assertEqual(counters["std_snapshot_hit"], 1, counters)
                    run = subprocess.run([exe], cwd=folder, text=True, capture_output=True, timeout=15)
                    self.assertEqual((run.returncode, run.stdout.splitlines()), (0, ["dropped"]),
                                     run.stderr)

        def test_failed_group_and_retry(self):
            daemon = dict(AGNI_DAEMON="1", AGNI_DAEMON_ID="late-" + uuid.uuid4().hex)
            self.addCleanup(self.invoke, "--daemon-stop", **daemon)
            bad = source(A.replace("own B<T>?", "B<T>"), body="let again: B<u8>? = null;")
            self.check(bad, "E0102", "recursive by-value", **daemon)
            # The array is spelled while A's fields are resolving. B needs A's
            # final Result bit before the queued storage check. One failure
            # poisons the whole group, including the repeated B use.
            array = """module main;
enum Err { bad }
struct A<T> { next: own B<T>?; table: own Bag<T>?; v: T; }
struct B<T> { back: A<T>; }
struct Bag<T> { items: B<T>[1]; }
fn main() {
    let start: A<Result<u8, Err>>? = null;
    let again: B<Result<u8, Err>>? = null;
    let unrelated: A<i32>? = null;
}"""
            errors = self.check(array, "E0301", "array element", **daemon)
            self.assertEqual(len(errors), 1, errors)
            self.check("module main; fn main() {}", **daemon)
            self.check(array.replace("Result<u8, Err>", "u8"), **daemon)
            self.check(array, "E0301", "array element", **daemon)
            self.check(source(body="let again: B<u8>? = null;"), **daemon)
            self.check(source(), "E0102", "Copy", **daemon)
            self.check(source(b="struct B<T> { back: A<T>*; }"), **daemon)
            status = self.invoke("--daemon-status", "--format", "json", **daemon)
            self.assertGreaterEqual(json.loads(status.stdout)["requests_served"], 8)

        def test_std_snapshot_capability_parity(self):
            std_cache = self.root / "std-cap-cache"
            shared = """module main;
import std::memory;
import std::sync;
import std::cell;
import std::collection::array_list;
struct Packed { a: u32; b: u32; }
struct Padded { a: u8; b: u64; }
struct InnerPad<T> { tag: u8; val: T; }
struct OuterPad<T> { inner: InnerPad<T>; }
struct NullablePtr { p: u8*?; }
linear struct Tok { n: i32; }
fn need_share<T: Share>(v: &T) {}
fn need_transfer<T: Transfer>(v: T) {}
fn need_reload<T: ReloadSafe>(v: T) {}
fn need_plain<T: Plain>(v: T) {}
"""
            cases = [
                ("ok", shared + """fn main() {
    let p = Packed { a: 1, b: 2 };
    need_share(&p);
    need_transfer(p);
    need_reload(p);
    need_plain(p);
    need_plain(OuterPad<u8> { inner: InnerPad<u8> { tag: 1, val: 2 } });
    discard memory::zeroed<Packed>();
    discard memory::c_zeroed<NullablePtr>();
    let m: sync::Mutex<Packed> = sync::Mutex<Packed>.new(p);
    let c: cell::Cell<Packed> = cell::Cell<Packed>.new(p);
    discard c.get();
    let list = array_list::ArrayList<Packed>.new();
    need_share(&m);
    need_transfer(move m);
    need_share(&list);
    need_transfer(move list);
}""", None),
                ("fail-plain-nested-padded", shared + "fn main() { let o = OuterPad<u64> { inner: InnerPad<u64> { tag: 1, val: 2 } }; need_plain(o); }", "E0832"),
                ("fail-share-cell", shared + "fn main() { let c = cell::Cell<i32>.new(1); need_share(&c); }", "E0863"),
                ("fail-transfer-cell", shared + "fn main() { var v: u8 = 0; let c = cell::Cell<u8*>.new(&raw mut v); need_transfer(move c); }", "E0863"),
                ("fail-transfer-ptr-list", shared + """fn main() {
    var list = array_list::ArrayList<u8*>.new();
    need_transfer(move list);
}""", "E0863"),
                ("fail-reload-ptr", shared + "fn main() { let x: u8*? = null; need_reload(x); }", "E0864"),
                ("fail-plain-padded", shared + "fn main() { let p = Padded { a: 1, b: 2 }; need_plain(p); }", "E0832"),
                ("fail-zero-bool", shared + "fn main() { discard memory::zeroed<bool>(); }", "E0832"),
                ("fail-linear-cell", shared + "fn main() { let c = cell::Cell<Tok>.new(Tok { n: 1 }); }", "E0126"),
            ]
            for label, text, expected in cases:
                with self.subTest(case=label):
                    src = self.root / f"{label}.agni"
                    src.write_text(text, encoding="utf-8")
                    t_clean = self.root / f"{label}.clean.json"
                    t_warm = self.root / f"{label}.warm.json"
                    # `build` (full stdlib) populates `std.agnimod` under L5.3 and verifies snapshot hits;
                    # `check` also verifies parity across clean and cached runs.
                    clean = self.invoke("check", src, "--format", "json", "--diagnostics-version", "1.2",
                                        "--timings", t_clean, "-j", "2", AGNI_STD_SNAPSHOT="off")
                    pop_exe = self.root / f"{label}.warm{'.exe' if os.name == 'nt' else ''}"
                    self.invoke("build", src, "-o", pop_exe, "--format", "json", "--diagnostics-version", "1.2",
                                "--cache-root", self.root / f"c-pop-{label}", "-j", "2",
                                AGNI_STD_CACHE=str(std_cache), AGNI_STD_SNAPSHOT="on")
                    warm = self.invoke("build", src, "-o", pop_exe, "--format", "json", "--diagnostics-version", "1.2",
                                       "--cache-root", self.root / f"c-warm-{label}", "--timings", t_warm, "-j", "2",
                                       AGNI_STD_CACHE=str(std_cache), AGNI_STD_SNAPSHOT="on")
                    self.assertEqual(clean.returncode, int(expected is not None), clean.stdout + clean.stderr)
                    self.assertEqual(warm.returncode, clean.returncode, warm.stdout + warm.stderr)
                    clean_rep = json.loads(clean.stdout)
                    warm_rep = json.loads(warm.stdout)
                    clean_codes = [d["code"] for d in clean_rep["diagnostics"] if d["severity"] == "error"]
                    warm_codes = [d["code"] for d in warm_rep["diagnostics"] if d["severity"] == "error"]
                    self.assertEqual(clean_codes, warm_codes)
                    if expected:
                        self.assertIn(expected, warm_codes, warm_rep)
                    else:
                        warm_counters = json.loads(t_warm.read_text(encoding="utf-8"))["counters"]
                        self.assertEqual(warm_counters["std_snapshot_hit"], 1, warm_counters)

            # Corrupted snapshot bytes must fail verification and fall back cleanly.
            snaps = list(std_cache.rglob("*.agnimod"))
            self.assertTrue(snaps, list(std_cache.rglob("*")))
            for snap in snaps:
                raw = bytearray(snap.read_bytes())
                self.assertGreater(len(raw), 64)
                raw[-17] ^= 0xFF
                snap.write_bytes(bytes(raw))
            t_corrupt = self.root / "corrupt.json"
            rebuilt = self.invoke("build", self.root / "ok.agni", "-o", self.root / ("ok.corrupt" + (".exe" if os.name == "nt" else "")),
                                  "--cache-root", self.root / "c-corrupt",
                                  "--format", "json", "--diagnostics-version", "1.2", "--timings", t_corrupt, "-j", "2",
                                  AGNI_STD_CACHE=str(std_cache), AGNI_STD_SNAPSHOT="on")
            self.assertEqual(rebuilt.returncode, 0, rebuilt.stdout + rebuilt.stderr)
            corrupt_counters = json.loads(t_corrupt.read_text(encoding="utf-8"))["counters"]
            self.assertEqual(corrupt_counters["std_snapshot_hit"], 0, corrupt_counters)

        def test_p06_linear_scaling(self):
            std_cache = self.root / "std-p06-cache"
            env = dict(AGNI_STD_CACHE=str(std_cache), AGNI_STD_SNAPSHOT="on")
            def make_p06(depth, late=False):
                lines = ["module main;", "struct S0 { v: u64; }"]
                for i in range(1, depth + 1):
                    lines.append(f"struct S{i} {{ a: (own S{i-1})?; b: (own S{i-1})?; }}")
                lines.append("fn need<T: Share>(v: &T) {} fn main() {}")
                if late:
                    lines.append(f"enum E {{ link {{ child: (own E)?, graph: S{depth} }}, bad {{ ptr: u8* }} }}")
                    lines.append("fn probe(e: &E) { need(e); }")
                else:
                    lines.append(f"fn probe(s: &S{depth}) {{ need(s); }}")
                return "\n".join(lines) + "\n"

            warm_src = self.root / "p06_warm.agni"
            warm_src.write_text(make_p06(8), encoding="utf-8")
            self.assertEqual(self.invoke("check", warm_src, **env).returncode, 0)

            for depth in (8, 16, 24):
                src = self.root / f"p06_{depth}.agni"
                src.write_text(make_p06(depth), encoding="utf-8")
                best = float("inf")
                for _ in range(3):
                    t0 = time.perf_counter()
                    res = self.invoke("check", src, **env)
                    dt = time.perf_counter() - t0
                    self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
                    best = min(best, dt)
                if depth == 24:
                    # Report a slow run without skipping the late diagnostic below.
                    with self.subTest(depth=depth):
                        self.assertLess(best, 0.3, f"p06 depth 24 took {best:.3f}s (>= 0.3s)")

            late_src = self.root / "p06_24_late.agni"
            late_src.write_text(make_p06(24, late=True), encoding="utf-8")
            self.check(make_p06(24, late=True), "E0863", "E.bad.ptr", **env)

    return [("LateCapabilities", LateCapabilities)]


def _section_aggregate_lifetimes() -> list[tuple[str, type[unittest.TestCase]]]:
    import argparse as _ag_argparse
    import os as _ag_os
    compiler = get_compiler()
    work = get_work_dir() / 'aggregate_lifetimes'
    work.mkdir(parents=True, exist_ok=True)
    args = _ag_argparse.Namespace(sanitize=None)
    env = dict(_ag_os.environ, AGNI_HOME=str(work / 'home'), AGNI_DAEMON='off',
               AGNI_PARTITION_CACHE=str(work / 'partitions'), AGNI_STD_CACHE=str(work / 'std'))
    """Test integer-field temporary lifetimes for a native Agni build.

python3 -I tests/test_aggregate_lifetimes.py /path/to/agni [NEW_WORK] [--sanitize=address]
The compiler may itself be sanitized. --sanitize instruments the generated programs.
"""
    import argparse
    from contextlib import ExitStack
    import json
    import os
    from pathlib import Path
    import re
    import subprocess
    import tempfile
    import unittest


    COMMON = """
struct Chunk { lead: i32; tag: i32; pad: i32[16]; }
struct Item { n: i32; }
struct Held { lead: i32; tag: i32; item: own Item; pad: i32[16]; }
drop fn Held(self: &mut Held) { assert(self.item.n == self.tag, "invalid owner"); }
@codegen::noinline fn make(n: i32): Chunk {
    return Chunk { lead: 99, tag: n, pad: [0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0] };
}
@codegen::noinline fn hold(n: i32): Held {
    return Held { lead: 99, tag: n, item: new Item { n: n }, pad: [0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0] };
}
"""

    # Fourteen early returns plus the final fallthrough. Exercise every exit at runtime too.
    EXITS = " ".join(f"if (x == {n}) {{ return {n}; }}" for n in range(14)) + " return 14;"
    SYNC = "module main;\n" + COMMON + """
@codegen::noinline fn read(): i32 { return make(1).tag + make(2).tag + make(3).tag; }
@codegen::noinline fn combine(x: &i32, n: i32, y: &i32): i32 { return *x * 100 + n * 10 + *y; }
@codegen::noinline fn overlap(): i32 { return combine(&make(1).tag, make(2).tag, &make(3).tag); }
@codegen::noinline fn retained(): i32 { return combine(&hold(1).tag, hold(2).tag, &hold(3).tag); }
@codegen::noinline fn owned(): i32 { return hold(1).tag + hold(2).tag + hold(3).tag; }
@codegen::noinline fn verify(n: i32) { assert(n == 9, "wrong deferred tag"); }
@codegen::noinline fn exits(x: i32): i32 { defer verify(hold(9).tag); EXITS }
@codegen::noinline fn plain_exits(x: i32): i32 { defer verify(make(9).tag); EXITS }
@codegen::noinline fn maybe(okay: bool): Result<i32, i32> { if (okay) { return ok(3); } return err(7); }
@codegen::noinline fn attempt(okay: bool): Result<i32, i32> {
    defer hold(8);
    let s = hold(2).tag + (try maybe(okay)) + hold(6).tag;
    return ok(s);
}
fn main(): i32 {
    if (read() != 6) { return 1; }
    if (overlap() != 123) { return 2; }
    if (retained() != 123 || owned() != 6) { return 3; }
    for (var n: i32 = 0; n < 15; n += 1) {
        if (exits(n) != n || plain_exits(n) != n) { return 4; }
    }
    let a = match attempt(true) { ok(n) => n, err(_) => 0, };
    let b = match attempt(false) { ok(_) => 0, err(n) => n, };
    if (a != 11 || b != 7) { return 5; }
    return 42;
}
""".replace("EXITS", EXITS)

    ASYNC = "module main;\nimport std::task;\n" + COMMON + """
async fn delay(): i32 {
    await task::yield_now();
    return 8;
}
async fn sample(): i32 {
    let x = make(1).tag + make(2).tag;
    let held = hold(3);
    let wait = await delay();
    let y = held.tag + wait + hold(4).tag;
    return x + y + make(5).tag;
}
async fn main(): i32 {
    let n = await sample();
    if (n != 23) { return 5; }
    return 42;
}
"""


    class Lifetimes(unittest.TestCase):
        def destinations(self, ir, name, producer, typ, values):
            start = re.search(r"^define [^\n]*@agni_fn_main\$" + re.escape(name) + r"\(", ir, re.M)
            self.assertIsNotNone(start, name)
            body = ir[start.start():ir.index("\n}", start.end())]
            slots = re.findall(r"(%[\w.$]+) = alloca %agni_user_main\." + typ + r"\b", body)
            calls = re.findall(r"call void @agni_fn_main\$" + producer +
                               r"\(ptr [^,]*sret\(%agni_user_main\." + typ +
                               r"\)[^,]* (%[\w.$]+), i32 (\d+)\)", body)
            self.assertEqual([int(n) for _, n in calls], values, name)
            self.assertTrue(all(slot in slots for slot, _ in calls), (name, slots, calls))
            return slots, [slot for slot, _ in calls]

        def check_sync(self, ir):
            for name, producer, typ in (("exits", "hold", "Held"), ("plain_exits", "make", "Chunk")):
                slots, calls = self.destinations(ir, name, producer, typ, [9] * 15)
                self.assertEqual(len(slots), 1, name)
                self.assertEqual(calls, [slots[0]] * 15, name)
            slots, calls = self.destinations(ir, "read", "make", "Chunk", [1, 2, 3])
            self.assertEqual(len(slots), 1)
            self.assertEqual(calls, [slots[0]] * 3)
            # Only the middle argument is a scalar read. Its slot can be reused
            # for the third argument while the first reference is still live.
            _, calls = self.destinations(ir, "overlap", "make", "Chunk", [1, 2, 3])
            self.assertNotEqual(calls[0], calls[1])
            self.assertEqual(calls[1], calls[2])
            for name in ("retained", "owned"):
                _, calls = self.destinations(ir, name, "hold", "Held", [1, 2, 3])
                self.assertEqual(len(set(calls)), 3, name)

        def check_trace(self, stderr, groups):
            # Groups are concurrent Held owners, dropped in reverse order. Ignore
            # unrelated executor resources, but reject unexpected runtime diagnostics.
            events, ids = [], []
            for line in stderr.splitlines():
                parts = line.split()
                self.assertIn(parts[0], ("agni.alloc", "agni.free", "agni.drop"), line)
                if parts[-1] == "main.Item":
                    if parts[0] == "agni.alloc":
                        ids.append(parts[1])
                    events.append((parts[0], parts[1]))
                elif parts[-1] == "main.Held":
                    events.append((parts[0], None))
            self.assertEqual(len(ids), sum(groups))
            self.assertEqual(len(ids), len(set(ids)))
            expected = []
            for size in groups:
                expected.extend(("agni.alloc", i) for i in ids[:size])
                for i in reversed(ids[:size]):
                    expected.extend([("agni.drop", None), ("agni.free", i)])
                ids = ids[size:]
            self.assertEqual(events, expected)

        def test_native(self):
            # retained, owned, 15 deferred calls, try success + defer, try error + defer.
            for case, source, groups in (("sync", SYNC, [3, 3] + [1] * 15 + [2, 1, 1, 1]),
                                         ("async", ASYNC, [2])):
                for opt in (0, 2):
                    with self.subTest(case=case, opt=opt):
                        cwd = work / f"{case}-O{opt}"
                        cwd.mkdir()
                        src = cwd / "main.agni"
                        src.write_text(source, encoding="utf-8")
                        exe = cwd / ("app.exe" if os.name == "nt" else "app")
                        cache = cwd / "cache"
                        command = [compiler, "build", src, "-o", exe, "--cache-root", cache, "--no-daemon",
                                   "-j", "1", "--trace-resources", f"--opt-level={opt}"]
                        if opt == 0:
                            command.append("--emit-llvm")
                        if args.sanitize:
                            command.append("--sanitize=" + args.sanitize)
                        print(json.dumps(list(map(str, command))), flush=True)
                        subprocess.run(command, cwd=cwd, env=env, check=True)
                        run = subprocess.run([exe], cwd=cwd, env=env, text=True, stderr=subprocess.PIPE)
                        (cwd / "trace.txt").write_text(run.stderr, encoding="utf-8")
                        self.assertEqual(run.returncode, 42, run.stderr)
                        self.check_trace(run.stderr, groups)
                        if opt == 0:
                            ir = "".join(p.read_text(encoding="utf-8") for p in cache.glob("cache/*/ir/*.ll"))
                            # The LLVM printer quotes symbols containing '$' in sanitizer builds.
                            ir = re.sub(r'@"(agni_fn_main\$[\w.$]+)"', r'@\1', ir)
                            if case == "sync":
                                self.check_sync(ir)
                            else:
                                # Async frames retain their previous statement-temporary path.
                                _, calls = self.destinations(ir, "sample$op.poll", "make", "Chunk", [1, 2, 5])
                                self.assertNotEqual(calls[0], calls[1])

        def test_temporary_cannot_escape(self):
            src = work / "escape.agni"
            src.write_text("module main;\n" + COMMON + """
fn escaped(seed: &i32): &i32 from seed { return &make(*seed).tag; }
fn main(): i32 { let n: i32 = 42; return *escaped(&n); }
""", encoding="utf-8")
            check = subprocess.run([compiler, "check", src, "--cache-root", work / "negative", "--no-daemon",
                                    "-j", "1", "--format", "json"], cwd=work, env=env, stdout=subprocess.PIPE)
            (work / "escape.json").write_bytes(check.stdout)
            self.assertEqual(check.returncode, 1, check.stdout)
            diagnostic, = json.loads(check.stdout)["diagnostics"]
            self.assertEqual(diagnostic["code"], "E0204")
            self.assertIn("seed", diagnostic["message"])

    return [("Lifetimes", Lifetimes)]


def _section_borrow_paper_corpus() -> list[tuple[str, type[unittest.TestCase]]]:
    """R4d d5 dogfood runner: the history.md#generics-borrowing paper code as real programs.

Usage: test_r4_paper.py AGNI WORK_DIR

Every tests/r4_paper/<name>.agni builds at O0 (default) and O2 (--release), runs, exits 0 and
prints exactly tests/r4_paper/<name>.expected (line endings normalized). Deviations from the
paper code are listed in each program's header and in docs/history.md#friction-log (R4d d5 entries).
"""

    import pathlib
    import shutil
    import subprocess
    import sys

    CORPUS = _AGNI_TESTS_DIR / "r4_paper"
    MODES = (("O0", []), ("O2", ["--release"]))


    def check_program(cruxc, work, source):
        problems = []
        expected_path = source.with_suffix(".expected")
        if not expected_path.exists():
            return [f"{source.name}: missing {expected_path.name}"]
        expected = expected_path.read_text(encoding="utf-8").replace("\r\n", "\n")
        for mode, flags in MODES:
            exe = work / f"{source.stem}-{mode}.exe"
            built = subprocess.run([cruxc, "build", str(source), "-o", str(exe), *flags],
                                   capture_output=True, text=True, cwd=work)
            if built.returncode != 0:
                problems.append(f"{source.name} {mode}: build failed\n{built.stdout}{built.stderr}")
                continue
            ran = subprocess.run([str(exe)], capture_output=True, text=True, cwd=work, timeout=60)
            if ran.returncode != 0:
                problems.append(f"{source.name} {mode}: exit {ran.returncode}")
            got = ran.stdout.replace("\r\n", "\n")
            if got != expected:
                problems.append(f"{source.name} {mode}: stdout\n{got!r}\n!= expected\n{expected!r}")
        return problems


    def main():
        if len(sys.argv) < 3:
            print(__doc__)
            return 2
        cruxc = str(get_compiler())
        work = pathlib.Path(sys.argv[2])
        shutil.rmtree(work, ignore_errors=True)
        work.mkdir(parents=True)
        sources = sorted(CORPUS.glob("*.agni"))
        if not sources:
            print(f"FAIL: no programs under {CORPUS}")
            return 1
        failed = 0
        for source in sources:
            problems = check_program(cruxc, work, source)
            for problem in problems:
                print(f"FAIL {problem}")
            failed += bool(problems)
        print(f"r4_paper: {len(sources) - failed}/{len(sources)} programs pass O0 + O2")
        return 1 if failed else 0

    class _WrappedScriptTests(unittest.TestCase):
        def test_borrow_paper_corpus(self) -> None:
            _old_argv = sys.argv
            try:
                sys.argv = ['borrow_paper_corpus', str(get_compiler()), str(get_work_dir() / 'borrow_paper_corpus')]
                rc = main()
            finally:
                sys.argv = _old_argv
            if isinstance(rc, int):
                self.assertEqual(rc, 0)

    return [("BorrowPaperCorpusTests", _WrappedScriptTests)]


def _section_w2a_l2_regressions() -> list[tuple[str, type[unittest.TestCase]]]:
    """Wave 2A Lane L2 regressions for Packets B1 + B3 (borrow soundness, CFG order, tuples, split returns)."""

    import json
    import subprocess

    ROOT = _AGNI_REPO_ROOT
    STD_ROOT = ROOT / "stdlib"
    COMPILER = get_compiler()

    class W2aL2BorrowTests(unittest.TestCase):
        def setUp(self):
            work = tempfile.TemporaryDirectory(prefix="w2a-l2-")
            self.addCleanup(work.cleanup)
            self.root = Path(work.name)
            self.env = dict(
                os.environ,
                AGNI_STD_CACHE=str(self.root / "std-cache"),
                AGNI_INTERNAL_SINK_CHECK="",
                AGNI_INTERNAL_BORROW_SMALL="",
            )
            self.env.pop("AGNI_DAEMON", None)

        def invoke(self, *args, extra_env: dict[str, str] | None = None):
            env = dict(self.env)
            if extra_env:
                env.update(extra_env)
            return subprocess.run(
                [str(COMPILER), *args],
                cwd=self.root,
                env=env,
                capture_output=True,
                text=True,
                timeout=120,
            )

        def check_ok(self, name: str, source: str, extra_env: dict[str, str] | None = None):
            src = self.root / f"{name}.agni"
            src.write_text(source, encoding="utf-8")
            res = self.invoke("check", str(src), "--std-root", str(STD_ROOT), extra_env=extra_env)
            self.assertEqual(res.returncode, 0, (name, res.stdout, res.stderr))

        def run_ok(self, name: str, source: str, extra_env: dict[str, str] | None = None):
            src = self.root / f"{name}.agni"
            src.write_text(source, encoding="utf-8")
            res = self.invoke("run", str(src), "--std-root", str(STD_ROOT), extra_env=extra_env)
            self.assertEqual(res.returncode, 0, (name, res.stdout, res.stderr))

        def check_reject(self, name: str, source: str, code: str, extra_env: dict[str, str] | None = None):
            src = self.root / f"{name}.agni"
            src.write_text(source, encoding="utf-8")
            res = self.invoke(
                "check",
                str(src),
                "--std-root",
                str(STD_ROOT),
                "--format",
                "json",
                "--diagnostics-version",
                "1.2",
                extra_env=extra_env,
            )
            self.assertNotEqual(res.returncode, 0, (name, res.stdout, res.stderr))
            report = json.loads(res.stdout)
            matching = [d for d in report["diagnostics"] if d["severity"] == "error" and d["code"] == code]
            self.assertTrue(matching, (name, report))
            return matching

        def test_cr015_aggregate_field_and_element_referents(self):
            # Writing a borrowed value into a local struct field keeps the loan live through reads of the field.
            self.check_reject(
                "cr015_field_write_keeps_loan",
                """module main;
ref struct Holder {
    a: &i32;
    b: &i32;
}
fn main(): i32 {
    var x: i32 = 1;
    var y: i32 = 2;
    var h = Holder { a: &y, b: &y };
    h.a = &x;
    x = 3;
    return *h.a;
}
""",
                "E0202",
            )
            # Disjoint local is unaffected.
            self.run_ok(
                "cr015_unrelated_local_control",
                """module main;
ref struct Holder {
    a: &i32;
    b: &i32;
}
fn main(): i32 {
    var x: i32 = 1;
    var y: i32 = 2;
    var z: i32 = 9;
    var h = Holder { a: &y, b: &y };
    h.a = &x;
    z = 10;
    return *h.a + z - 11;
}
""",
            )
            # Element write keeps referent live through array read.
            self.check_reject(
                "cr015_array_element_write_keeps_loan",
                """module main;
fn main(): i32 {
    var x: i32 = 1;
    var y: i32 = 2;
    var arr: (&i32)[2] = [&y, &y];
    arr[0] = &x;
    x = 5;
    return *arr[0];
}
""",
                "E0202",
            )

        def test_cr016_payload_binding_referents(self):
            # Local `if let` and `match` on a ref enum keep referent live inside arm only.
            self.run_ok(
                "cr016_if_let_and_match_payload",
                """module main;
ref enum MaybeRef {
    some { v: &i32 },
    none,
}
fn main(): i32 {
    let x: i32 = 7;
    let opt: (&i32)? = &x;
    var acc: i32 = 0;
    if let p = opt {
        acc += *p;
    }
    let mv = MaybeRef::some { v: &x };
    match (&mv) {
        .some { v } => { acc += *(*v); },
        .none => {},
    }
    if (acc != 14) {
        return 1;
    }
    return 0;
}
""",
            )

        def test_cr017_defer_runs_on_failure_edge_only(self):
            # Deferred assignment runs on try failure without corrupting the success path.
            self.run_ok(
                "cr017_defer_failure_edge",
                """module main;
fn maybe(flag: bool): i32 fails i32 {
    if (flag) { return ok(42); }
    return err(7);
}
fn run_case(flag: bool, out: &mut i32): i32 fails i32 {
    defer { *out = 99; }
    let v = try maybe(flag);
    return ok(v);
}
fn main(): i32 {
    var a: i32 = 0;
    match run_case(true, &mut a) {
        ok(v) => { if (v != 42 || a != 99) { return 1; } },
        err(_) => { return 2; },
    }
    var b: i32 = 0;
    match run_case(false, &mut b) {
        ok(_) => { return 3; },
        err(e) => { if (e != 7 || b != 99) { return 4; } },
    }
    return 0;
}
""",
            )

        def test_cr018_match_scrutinee_try_cleanup_with_impossible_first_arm(self):
            # Variant constructor `.b { v: try consume(move b) }` makes arm 0 (`.a`) provably impossible.
            # Arm 1 (`.b`) reinitializes `b` before returning, so ONLY the dedicated post-scrutinee
            # failure edge sees `b` moved when `defer` runs (E0201).
            self.check_reject(
                "cr018_impossible_first_arm_try_defer_use_after_move",
                """module main;
enum Pick {
    a,
    b { v: i32 },
}
struct Box { v: i32; }
fn consume(b: own Box): i32 fails i32 {
    if (b.v > 0) {
        return ok(b.v);
    }
    return err(b.v);
}
fn read_box(b: &Box): i32 {
    return b.v;
}
fn check_case(): i32 fails i32 {
    var b = new Box { v: 1 };
    defer { discard read_box(&b); }
    match (Pick::b { v: try consume(move b) }) {
        .a => { return ok(1); },
        .b { v } => {
            b = new Box { v: v };
            return ok(v);
        },
    }
}
fn main(): i32 {
    match check_case() {
        ok(v) => { return v; },
        err(e) => { return e; },
    }
}
""",
                "E0201",
            )
            # Clean control: deferred cleanup runs once on both ok and err exits without moving `b`.
            self.run_ok(
                "cr018_impossible_first_arm_try_defer_ok",
                """module main;
enum Pick {
    a,
    b { v: i32 },
}
fn fallible(flag: bool): i32 fails i32 {
    if (flag) {
        return ok(7);
    }
    return err(9);
}
fn check_case(flag: bool, out: &mut i32): i32 fails i32 {
    defer { *out = *out + 1; }
    match (Pick::b { v: try fallible(flag) }) {
        .a => { return ok(0); },
        .b { v } => { return ok(v); },
    }
}
fn main(): i32 {
    var a: i32 = 0;
    match check_case(true, &mut a) {
        ok(v) => { if (v != 7 || a != 1) { return 1; } },
        err(_) => { return 2; },
    }
    var b: i32 = 0;
    match check_case(false, &mut b) {
        ok(_) => { return 3; },
        err(e) => { if (e != 9 || b != 1) { return 4; } },
    }
    return 0;
}
""",
            )

        def test_cr020_pointer_chain_operand_order(self):
            # Chained pointer methods evaluate operands innermost-outward, matching split expressions.
            self.check_reject(
                "cr020_read_after_move_in_chain",
                """module main;
struct Box { v: i32; }
fn take(b: own Box): usize { return b.v as usize; }
fn peek(b: &Box): usize { return b.v as usize; }
fn main(): i32 {
    let data: u8[4] = [1, 2, 3, 4];
    let p = &raw data[0];
    let b = new Box { v: 1 };
    unsafe {
        let s = Slice::from_raw_parts(p.add(take(move b)).add(peek(&b)), 1);
        return s[0] as i32;
    }
}
""",
                "E0201",
            )
            self.run_ok(
                "cr020_read_then_move_in_chain",
                """module main;
struct Box { v: i32; }
fn take(b: own Box): usize { return b.v as usize; }
fn peek(b: &Box): usize { return b.v as usize; }
fn main(): i32 {
    let data: u8[4] = [10, 20, 30, 40];
    let p = &raw data[0];
    let b = new Box { v: 1 };
    unsafe {
        let s = Slice::from_raw_parts(p.add(peek(&b)).add(take(move b)), 1);
        if (s[0] != 30) { return 1; }
    }
    return 0;
}
""",
            )

        def test_cr021_constant_short_circuit_linear_obligation(self):
            # Constant `true && a.spend()` and `false || b.spend()` consume linear obligations.
            self.run_ok(
                "cr021_constant_true_and_false_or",
                """module main;
linear struct Token { id: i32; }
move fn Token.spend(): bool {
    discard self.id;
    return true;
}
fn main(): i32 {
    let a = Token { id: 1 };
    if (!(true && (move a).spend())) { return 1; }
    let b = Token { id: 2 };
    if (!(false || (move b).spend())) { return 2; }
    return 0;
}
""",
            )
            # Unknown condition still requires consuming the obligation on both paths.
            self.check_reject(
                "cr021_unknown_condition_rejects",
                """module main;
linear struct Token { id: i32; }
move fn Token.spend(): bool {
    discard self.id;
    return true;
}
fn check_it(flag: bool): i32 {
    let a = Token { id: 1 };
    if (flag && (move a).spend()) { return 1; }
    return 0;
}
fn main(): i32 { return check_it(false); }
""",
                "E0208",
            )

        def test_cr023_branch_moved_fields_merge(self):
            self.check_reject(
                "cr023_partial_moved_field_use_after_merge",
                """module main;
struct Pair { a: own Box; b: own Box; }
struct Box { v: i32; }
fn drop_box(b: own Box): i32 { return b.v; }
fn f(flag: bool): i32 {
    var p = Pair { a: new Box { v: 1 }, b: new Box { v: 2 } };
    if (flag) {
        discard drop_box(move p.a);
    } else {
        discard drop_box(move p.a);
        discard drop_box(move p.b);
    }
    return drop_box(move p.b);
}
fn main(): i32 { return f(true); }
""",
                "E0203",
            )

        def test_cr024_nested_raw_pointer_indices_order(self):
            self.check_reject(
                "cr024_raw_nested_index_read_after_move",
                """module main;
struct Box { v: i32; }
fn take(b: own Box): usize { return b.v as usize; }
fn peek(b: &Box): usize { return b.v as usize; }
fn main(): i32 {
    let grid: i32[2][2] = [[1, 2], [3, 4]];
    let p = &raw grid;
    let b = new Box { v: 0 };
    unsafe {
        let r = &(*p)[take(move b)][peek(&b)];
        return *r;
    }
}
""",
                "E0201",
            )
            self.run_ok(
                "cr024_raw_nested_index_read_then_move",
                """module main;
struct Box { v: i32; }
fn take(b: own Box): usize { return b.v as usize; }
fn peek(b: &Box): usize { return b.v as usize; }
fn main(): i32 {
    let grid: i32[2][2] = [[1, 2], [3, 4]];
    let p = &raw grid;
    let b = new Box { v: 1 };
    unsafe {
        let r = &(*p)[peek(&b)][take(move b)];
        if (*r != 4) { return 1; }
    }
    return 0;
}
""",
            )

        def test_cr025_ambiguous_generic_read_obligation(self):
            # Borrowing two local generic result-capable values and reading through the
            # ambiguous reference must be rejected (E0902).
            self.check_reject(
                "cr025_ambiguous_generic_result_read",
                """module main;
fn id<T: Copy>(x: T): T { return x; }
fn pick<T: Copy>(flag: bool, seed: T): T {
    let a = id<T>(seed);
    let b = id<T>(seed);
    var r = &a;
    if (flag) {
        r = &b;
    }
    return *r;
}
fn main(): i32 { return pick<i32>(true, 0); }
""",
                "E0902",
            )
            # Obligation-free concrete substitution stays accepted.
            self.run_ok(
                "cr025_ambiguous_i32_ok",
                """module main;
fn pick_i32(flag: bool): i32 {
    let a: i32 = 1;
    let b: i32 = 2;
    var r = &a;
    if (flag) {
        r = &b;
    }
    return *r;
}
fn main(): i32 {
    if (pick_i32(false) != 1 || pick_i32(true) != 2) { return 1; }
    return 0;
}
""",
            )

        def test_cr026_guarded_optional_wildcard_arm(self):
            # Optional match arm feasibility is unit-tested in CheckBorrowsTests.CheckOptionalMatchArmPossible;
            # keep valid Agni end-to-end coverage for guarded enum arms and wildcard obligations.
            self.check_reject(
                "cr026_nonconstant_guard_keeps_wildcard_move",
                """module main;
enum Opt {
    some { v: i32 },
    none,
}
struct Box { v: i32; }
fn take(b: own Box): i32 { return b.v; }
fn f(pred: bool): i32 {
    let opt = Opt::some { v: 1 };
    let b = new Box { v: 7 };
    match opt {
        .some { v } if pred => { discard v; },
        _ => { discard take(move b); },
    }
    return take(move b);
}
fn main(): i32 { return f(false); }
""",
                "E0203",
            )
            self.run_ok(
                "cr026_false_guard_runs_wildcard",
                """module main;
enum Opt {
    some { v: i32 },
    none,
}
linear struct Token { id: i32; }
move fn Token.spend(): i32 { return self.id; }
fn main(): i32 {
    let opt = Opt::some { v: 1 };
    let tok = Token { id: 5 };
    match opt {
        .some { v } if false => { discard v; discard (move tok).spend(); return 1; },
        _ => {
            if ((move tok).spend() != 5) { return 2; }
        },
    }
    return 0;
}
""",
            )
            self.run_ok(
                "cr026_true_guard_covers_present",
                """module main;
enum Opt {
    some { v: i32 },
    none,
}
linear struct Token { id: i32; }
move fn Token.spend(): i32 { return self.id; }
fn main(): i32 {
    let opt = Opt::some { v: 1 };
    let tok = Token { id: 9 };
    match opt {
        .some { v } if true => {
            discard v;
            if ((move tok).spend() != 9) { return 1; }
        },
        _ => {
            discard (move tok).spend();
            return 2;
        },
    }
    return 0;
}
""",
            )

        def test_cr041_stored_loan_kept_on_subsequent_read(self):
            self.check_reject(
                "cr041_store_then_read_keeps_new_loan",
                """module main;
import std::memory;
ref struct Holder<ref T> {
    r: T;
}
fn put<ref T>(dst: &mut T, v: T) {
    unsafe {
        let p = &raw mut *dst;
        memory::copy_nonoverlapping(&raw v, p, 1);
        memory::forget(move v);
    }
}
fn get(h: &mut Holder<&i32>): &i32 from h.r {
    return h.r;
}
fn main(): i32 {
    let a: i32 = 1;
    var h = Holder<&i32> { r: &a };
    var b: i32 = 2;
    put(&mut h, Holder<&i32> { r: &b });
    let out = get(&mut h);
    b = 9;
    return *out;
}
""",
                "E0202",
            )

        def test_cr042_parameter_container_same_loan_store(self):
            # Re-storing an existing loan into a parameter container holding that exact loan is allowed,
            # while storing a distinct source or into a sibling destination is rejected (E0204).
            self.check_ok(
                "cr042_restore_existing_loan_ok",
                """module main;
import std::memory;
ref struct Box<ref T> {
    v: T;
}
ref struct Wrap<ref T> {
    inner: Box<T>;
}
fn put_box<ref T>(dst: &mut Box<T>, val: T) {
    unsafe {
        let p = &raw mut (*dst).v;
        memory::copy_nonoverlapping(&raw val, p, 1);
        memory::forget(move val);
    }
}
fn restore(dst: &mut Wrap<&i32>) {
    let cur = dst.inner.v;
    put_box(&mut dst.inner, cur);
}
fn main(): i32 {
    let a: i32 = 1;
    var w = Wrap<&i32> { inner: Box<&i32> { v: &a } };
    restore(&mut w);
    return *w.inner.v - 1;
}
""",
            )
            self.check_reject(
                "cr042_distinct_source_rejected",
                """module main;
import std::memory;
ref struct Box<ref T> {
    v: T;
}
fn put_box<ref T>(dst: &mut Box<T>, val: T) {
    unsafe {
        let p = &raw mut (*dst).v;
        memory::copy_nonoverlapping(&raw val, p, 1);
        memory::forget(move val);
    }
}
fn bad_distinct(dst: &mut Box<&i32>, other: &i32) {
    put_box(dst, other);
}
fn main(): i32 { return 0; }
""",
                "E0204",
            )
            self.check_reject(
                "cr042_sibling_destination_rejected",
                """module main;
import std::memory;
ref struct Box<ref T> {
    v: T;
}
ref struct Pair<ref T> {
    a: Box<T>;
    b: Box<T>;
}
fn put_box<ref T>(dst: &mut Box<T>, val: T) {
    unsafe {
        let p = &raw mut (*dst).v;
        memory::copy_nonoverlapping(&raw val, p, 1);
        memory::forget(move val);
    }
}
fn bad_sibling(dst: &mut Pair<&i32>) {
    let cur = dst.a.v;
    put_box(&mut dst.b, cur);
}
fn main(): i32 { return 0; }
""",
                "E0204",
            )

        def test_u004_multiple_returned_origins(self):
            self.run_ok(
                "u004_second_returned_origin",
                """module main;
ref struct Pair {
    a: &i32;
    b: &i32;
}
fn first(x: &i32): &i32 from x { return x; }
fn second(y: &i32): &i32 from y { return y; }
fn main(): i32 {
    let x: i32 = 3;
    let y: i32 = 4;
    let p = Pair { a: first(&x), b: second(&y) };
    if (*p.a + *p.b != 7) { return 1; }
    return 0;
}
""",
            )

        def test_u006_tuple_containing_ref_to_ref_struct_rejected(self):
            self.check_reject(
                "u006_tuple_result_nested_ref_struct",
                """module main;
ref struct R {
    v: &i32;
}
fn bad(r: &R): (&R, i32) {
    return (r, 1);
}
fn main(): i32 { return 0; }
""",
                "E0902",
            )
            self.check_reject(
                "u006_generic_tuple_result_nested_ref_struct",
                """module main;
ref struct R {
    v: &i32;
}
fn pair<ref T>(x: T): (T, i32) {
    return (x, 1);
}
fn main(): i32 {
    let n: i32 = 1;
    let r = R { v: &n };
    let _p = pair(&r);
    return 0;
}
""",
                "E0902",
            )

        def test_u007_generic_split_return_exclusivity(self):
            # Generic ref struct field with `<ref T>` must enforce split-return exclusivity just like concrete `&mut`.
            self.check_reject(
                "u007_generic_split_return_rejects",
                """module main;
interface Split {
    mut fn next(): Self;
}
ref struct Holder<ref T: Split> {
    field: T;
}
mut fn Holder.take(): T from self.field {
    return self.field.next();
}
fn main(): i32 { return 0; }
""",
                "E0204",
            )

        def test_u008_loop_exit_with_drop_use_before_stmt(self):
            self.run_ok(
                "u008_loop_exit_drop_use",
                """module main;
ref struct Guard { r: &i32; }
drop fn Guard(self: &mut Guard) {}
fn main(): i32 {
    var x: i32 = 1;
    var i: i32 = 0;
    while (i < 2) {
        let g = Guard { r: &x };
        discard move g;
        i += 1;
    }
    x = 2;
    return x - 2;
}
""",
                extra_env={"AGNI_INTERNAL_CLOSE_CHECK": "1"},
            )

        def test_u009_reborrowed_param_field_call_and_sibling(self):
            # Negative control: mutable field reborrow call on a parameter leaves sibling and parameter consistent.
            self.run_ok(
                "u009_param_field_reborrow_control",
                """module main;
struct Pair { a: i32; b: i32; }
fn bump(p: &mut i32) { *p += 1; }
fn touch(s: &mut Pair) {
    let c = &mut s.a;
    bump(c);
}
fn main(): i32 {
    var p = Pair { a: 1, b: 10 };
    touch(&mut p);
    if (p.a != 2 || p.b != 10) { return 1; }
    return 0;
}
""",
                extra_env={"AGNI_INTERNAL_SPARSE_CROSSCHECK": "1", "AGNI_INTERNAL_CLOSE_CHECK": "1"},
            )

    return [("W2aL2BorrowTests", W2aL2BorrowTests)]


for _factory in (
    _section_borrowedness,
    _section_borrowed_generics,
    _section_union_default,
    _section_receiver_view,
    _section_capabilities_and_moves,
    _section_unsafe_containers,
    _section_sealed_contracts,
    _section_const_constructors,
    _section_const_eval_rules,
    _section_interior_mutability,
    _section_error_return_trace,
    _section_linear_bufwriter,
    _section_borrowed_errors,
    _section_empty_slice,
    _section_late_capabilities,
    _section_aggregate_lifetimes,
    _section_borrow_paper_corpus,
    _section_w2a_l2_regressions,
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
