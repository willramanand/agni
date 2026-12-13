"""L-OWN.6 + L-OWN.5 generic borrowedness tests: Owned bound, <ref T> propagation, LD-017."""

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
        exe = "clynxc.exe" if os.name == "nt" else "clynxc"
        candidate = ROOT / build_dir / exe
        if candidate.is_file():
            return candidate.resolve()
    raise RuntimeError("clynxc executable not found")


COMPILER = _resolve_compiler()


class Lown6BorrowedGenericsTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="lown6-")
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)
        self.env = dict(
            os.environ,
            CLYNX_DAEMON="off",
            CLYNX_STD_CACHE=str(self.root / "std-cache"),
            CRUX_INTERNAL_SINK_CHECK="",
            CRUX_INTERNAL_BORROW_SMALL="",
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

    def run_ok(self, name: str, source: str):
        src = self.root / f"{name}.cx"
        src.write_text(source, encoding="utf-8")
        res = self.invoke("run", str(src), "--std-root", str(STD_ROOT))
        self.assertEqual(res.returncode, 0, (name, res.stdout, res.stderr))

    def check_reject(self, name: str, source: str, code: str, *substrings: str):
        src = self.root / f"{name}.cx"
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

struct MemReader impl Read {
    data: u8[4];
    pos: usize;
}

fn MemReader.Read.read(self: &mut Self, buf: SliceMut<u8>): usize fails IoError {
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
    let borrowed_enum = MaybeRef<&u32>.some { v: &x };
    var owned = OwnedStore {
        outer: Outer<u32> { w: Wrap<u32> { v: 10 } },
        tup: TupleWrap<u32> { pair: (2, 3) },
        maybe: MaybeRef<u32>.some { v: 5 },
        reader: BufReader<MemReader>.new(MemReader { data: [1, 2, 3, 4], pos: 0 }),
    };
    let raw: u8[2] = [9, 8];
    let slice_br = BufReader<SliceReader>.new(SliceReader.new(&raw[..]));
    discard slice_br.get_ref();
    let mr = owned.reader.get_mut();
    mr.pos = 1;
    let sh = Shared.new(Outer<u32> { w: Wrap<u32> { v: 7 } });
    let sh_tup = Shared.new(TupleWrap<u32> { pair: (1, 2) });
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
    var br = BufReader<SliceReader>.new(SliceReader.new(&raw[..]));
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
    var br = BufReader<SliceReader>.new(SliceReader.new(&raw[..]));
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
    return BufReader<SliceReader>.new(SliceReader.new(&raw[..]));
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

struct MemReader impl Read {
    pos: usize;
}

fn MemReader.Read.read(self: &mut Self, _buf: SliceMut<u8>): usize fails IoError {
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
        v: BufReader<MemReader>.new(MemReader { pos: 0 }),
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
    let _r = NeedOwned<SliceReader> { v: SliceReader.new(&raw[..]) };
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
    var xs = ArrayList<StringView>.new();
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
    var s = String.new();
    discard s.push_str("ok");
    let b = NeedOwned<String> { v: move s };
    discard accept_bufreader;
    let total = a + (b.v.len() as i32);
    return if (total == 14) { 0 } else { 1 };
}
""",
        )


if __name__ == "__main__":
    unittest.main()
