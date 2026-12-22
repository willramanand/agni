"""Kiln Batch 2 P3 generics regression tests: FR-50, FR-155, FR-51, FR-45."""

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


class KilnBatch2P3GenericsTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="kiln-b2-p3-")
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

    def test_fr50_generic_interface_bound_repro(self):
        self.check_ok(
            "fr50_repro",
            """module main;

interface Loader<T> {
    fn load(bytes: Slice<u8>): T;
}

fn run<T: Owned, L: Loader<T>>(loader: &L, bytes: Slice<u8>): T {
    return loader.load(bytes);
}

fn main() {}
""",
        )

    def test_fr50_generic_interface_bound_run_and_forward(self):
        self.run_ok(
            "fr50_run",
            """module main;

interface Loader<T> {
    fn load(bytes: Slice<u8>): T;
}

struct U32Loader: Loader<u32> {
    base: u32;
}

fn U32Loader.load(bytes: Slice<u8>): u32 {
    return self.base + (bytes.len() as u32);
}

struct Pipeline<T: Owned, L: Loader<T>> {
    loader: L;
}

fn run<T: Owned, L: Loader<T>>(loader: &L, bytes: Slice<u8>): T {
    return loader.load(bytes);
}

fn wrap<U: Owned, M: Loader<U>>(loader: &M, bytes: Slice<u8>): U {
    return run<U, M>(loader, bytes);
}

fn run_pipe<T: Owned, L: Loader<T>>(pipe: &Pipeline<T, L>, bytes: Slice<u8>): T {
    return pipe.loader.load(bytes);
}

fn main(): i32 {
    let data: u8[3] = [1, 2, 3];
    let bytes: Slice<u8> = data[..];
    let loader = U32Loader { base: 10 };
    let a: u32 = run<u32, U32Loader>(&loader, bytes);
    let b: u32 = wrap<u32, U32Loader>(&loader, bytes);
    let pipe = Pipeline<u32, U32Loader> { loader: U32Loader { base: 20 } };
    let c: u32 = run_pipe<u32, U32Loader>(&pipe, bytes);
    return (a + b + c) as i32;
}
""",
            expected_exit=49,
        )
        self.run_ok(
            "fr50_two_concrete_loaders",
            """module main;

interface Loader<T> {
    fn load(bytes: Slice<u8>): T;
}

struct U32Loader: Loader<u32> {
    bias: u32;
}

fn U32Loader.load(bytes: Slice<u8>): u32 {
    return self.bias + (bytes.len() as u32);
}

struct I32Loader: Loader<i32> {
    bias: i32;
}

fn I32Loader.load(bytes: Slice<u8>): i32 {
    return self.bias * 2 + (bytes.len() as i32);
}

fn run<T: Owned, L: Loader<T>>(loader: &L, bytes: Slice<u8>): T {
    return loader.load(bytes);
}

fn main(): i32 {
    let data: u8[2] = [1, 2];
    let ul = U32Loader { bias: 5 };
    let il = I32Loader { bias: 5 };
    let u: u32 = run<u32, U32Loader>(&ul, data[..]);
    let s: i32 = run<i32, I32Loader>(&il, data[..]);
    return (u as i32) + s;
}
""",
            expected_exit=19,
        )

    def test_fr50_generic_interface_bound_rejects_mismatch(self):
        self.check_reject(
            "fr50_wrong_call_arg",
            """module main;

interface Loader<T> {
    fn load(bytes: Slice<u8>): T;
}

struct U32Loader: Loader<u32> {
    base: u32;
}

fn U32Loader.load(bytes: Slice<u8>): u32 {
    return self.base + (bytes.len() as u32);
}

fn run<T: Owned, L: Loader<T>>(loader: &L, bytes: Slice<u8>): T {
    return loader.load(bytes);
}

fn main(): i32 {
    let data: u8[1] = [0];
    let loader = U32Loader { base: 1 };
    let x: i32 = run<i32, U32Loader>(&loader, data[..]);
    return x;
}
""",
            "E0414",
            "Loader<i32>",
        )
        self.check_reject(
            "fr50_wrong_struct_arg",
            """module main;

interface Loader<T> {
    fn load(bytes: Slice<u8>): T;
}

struct U32Loader: Loader<u32> {}

fn U32Loader.load(bytes: Slice<u8>): u32 {
    return bytes.len() as u32;
}

struct Pipeline<T: Owned, L: Loader<T>> {
    loader: L;
}

fn main() {
    let p = Pipeline<i32, U32Loader> { loader: U32Loader {} };
    discard p;
}
""",
            "E0414",
            "Loader<i32>",
        )
        self.check_reject(
            "fr50_wrong_forward_param",
            """module main;

interface Loader<T> {
    fn load(bytes: Slice<u8>): T;
}

fn run<T: Owned, L: Loader<T>>(loader: &L, bytes: Slice<u8>): T {
    return loader.load(bytes);
}

fn bad_wrap<U: Owned, V: Owned, M: Loader<V>>(loader: &M, bytes: Slice<u8>): U {
    return run<U, M>(loader, bytes);
}

fn main() {}
""",
            "E0414",
            "Loader<U>",
        )

    def test_fr155_bound_in_generic_struct(self):
        self.check_ok(
            "fr155_repro",
            """module main;

interface Carrier {
    fn room(): usize;
}

interface Set {}

struct Server<T: Carrier, S: Set> {
    carrier: T;
    set: S;
}

struct Numbers: Set {}

struct Game<T: Carrier> {
    server: Server<T, Numbers>;
}

fn main() {}
""",
        )
        self.run_ok(
            "fr155_run",
            """module main;

interface Carrier {
    fn room(): usize;
}

interface Set {}

struct Server<T: Carrier, S: Set> {
    carrier: T;
    set: S;
}

struct Numbers: Set {
    v: i32;
}

struct Room: Carrier {
    cap: usize;
}

fn Room.room(): usize {
    return self.cap;
}

struct Game<T: Carrier> {
    server: Server<T, Numbers>;
}

fn main(): i32 {
    let g = Game<Room> { server: Server<Room, Numbers> { carrier: Room { cap: 7 }, set: Numbers { v: 5 } } };
    return (g.server.carrier.room() as i32) + g.server.set.v;
}
""",
            expected_exit=12,
        )
        self.check_reject(
            "fr155_bad_concrete_arg",
            """module main;

interface Carrier {
    fn room(): usize;
}

interface Set {}

struct Server<T: Carrier, S: Set> {
    carrier: T;
    set: S;
}

struct NotASet {}

struct Game<T: Carrier> {
    server: Server<T, NotASet>;
}

fn main() {}
""",
            "E0414",
            "Set",
        )
        self.check_reject(
            "fr155_bad_parametric_arg",
            """module main;

interface Carrier {
    fn room(): usize;
}

interface Set {}

struct Server<T: Carrier, S: Set> {
    carrier: T;
    set: S;
}

struct Numbers: Set {}

struct Game<T> {
    server: Server<T, Numbers>;
}

fn main() {}
""",
            "E0414",
            "Carrier",
        )

    def test_fr51_fn_owned_bound(self):
        self.run_ok(
            "fr51_run",
            """module main;

fn require_owned<T: Owned>(v: T): T {
    return move v;
}

fn call_fn<F: Fn(u32): u32 + Owned>(f: F, x: u32): u32 {
    let owned_f = require_owned<F>(move f);
    return owned_f(x);
}

fn call_fn_rev<F: Owned + Fn(u32): u32>(f: F, x: u32): u32 {
    return f(x);
}

fn call_fn_mut<F: FnMut(u32): u32 + Owned>(var f: F, x: u32): u32 {
    return f(x);
}

fn call_fn_once<F: FnOnce(u32): u32 + Owned>(f: F, x: u32): u32 {
    return f(x);
}

fn inc(x: u32): u32 {
    return x + 1;
}

ref struct Holder<F: Fn(u32): u32 + Owned> {
    f: F;
}

fn main(): i32 {
    let a = call_fn(inc, 1);
    let b = call_fn(fn (x: u32): u32 => x + 2, 2);
    let k: u32 = 3;
    let c = call_fn_rev(fn [move k](x: u32): u32 => x + k, 4);
    let d = call_fn_mut(fn (x: u32): u32 => x + 5, 6);
    let e = call_fn_once(fn (x: u32): u32 => x + 7, 8);
    let h = Holder { f: inc };
    discard h;
    return (a + b + c + d + e) as i32;
}
""",
            expected_exit=39,
        )
        self.check_reject(
            "fr51_reject_borrowing_closure",
            """module main;

fn call_fn<F: Fn(u32): u32 + Owned>(f: F, x: u32): u32 {
    return f(x);
}

fn main(): i32 {
    let base: u32 = 10;
    let r: &u32 = &base;
    return call_fn(fn (x: u32): u32 => x + *r, 5) as i32;
}
""",
            "E0102",
            "Owned",
        )
        self.check_reject(
            "fr51_reject_ref_plus_owned_fn",
            """module main;

fn bad<ref F: Fn(u32): u32 + Owned>(f: F): u32 {
    return f(1);
}

fn main() {}
""",
            "E0102",
            "Owned",
        )

    def test_fr45_infer_ref_struct_from_fn(self):
        self.run_ok(
            "fr45_run",
            """module main;

ref struct State {
    n: i32;
}

fn bump(s: &mut State) {
    s.n = s.n + 5;
}

fn apply_ref<ref S>(cb: fn(&mut S): void, s: &mut S) {
    cb(s);
}

fn count_ref<ref S>(cb: fn(&mut S): void): i32 {
    discard cb;
    return 11;
}

struct Plain {
    n: i32;
}

fn bump_plain(p: &mut Plain) {
    p.n = p.n + 3;
}

fn count_plain<T>(cb: fn(&mut T): void): i32 {
    discard cb;
    return 13;
}

fn main(): i32 {
    var st = State { n: 2 };
    apply_ref(bump, &mut st);
    let a = count_ref(bump);
    let b = count_plain(bump_plain);
    return st.n + a + b;
}
""",
            expected_exit=31,
        )
        self.check_reject(
            "fr45_non_ref_param_rejects_ref_struct",
            """module main;

ref struct State {
    n: i32;
}

fn bump(s: &mut State) {
    s.n = s.n + 1;
}

fn need_owned<S>(cb: fn(&mut S): void): i32 {
    discard cb;
    return 0;
}

fn main(): i32 {
    return need_owned(bump);
}
""",
            "E0213",
        )


if __name__ == "__main__":
    unittest.main()
