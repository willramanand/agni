"""Regression tests for Fable Compiler Batch 2 bugs and String interpolation extensions."""

import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


class CompilerBatch2Tests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="batch2-")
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

    def invoke(self, *args, env_extra=None):
        env = dict(self.env, **(env_extra or {}))
        return subprocess.run(
            [str(COMPILER), *args],
            cwd=self.root,
            env=env,
            capture_output=True,
            text=True,
            timeout=120,
        )

    def check_ok(self, source):
        path = self.root / "main.agni"
        path.write_text(source, encoding="utf-8")
        res = self.invoke("check", str(path), "--cache-root", str(self.root / "cache"))
        self.assertEqual(res.returncode, 0, (source, res.stdout, res.stderr))

    def check_err(self, source, code):
        path = self.root / "bad.agni"
        path.write_text(source, encoding="utf-8")
        res = self.invoke("check", str(path), "--cache-root", str(self.root / "cache"))
        self.assertNotEqual(res.returncode, 0, (source, res.stdout, res.stderr))
        self.assertIn(code, res.stdout + res.stderr, (res.stdout, res.stderr))

    def build_and_run(self, source, expected_exit=0, expected_stdout=None):
        src = self.root / "main.agni"
        exe = self.root / ("main.exe" if os.name == "nt" else "main")
        src.write_text(source, encoding="utf-8")
        res = self.invoke("build", str(src), "-o", str(exe), "--cache-root", str(self.root / "cache"))
        self.assertEqual(res.returncode, 0, (res.stdout, res.stderr))
        run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
        self.assertEqual(run.returncode, expected_exit, (run.stdout, run.stderr))
        if expected_stdout is not None:
            self.assertEqual(run.stdout, expected_stdout, (run.stdout, run.stderr))

    def test_string_write_and_format_interpolation(self):
        self.build_and_run(
            """module main;
import std::fmt;
import std::string::String;
import std::string::StringView;

struct Holder {
    pub buf: String;
}

struct Tag: fmt::Describe {
    pub flag: bool;
}
fn Tag.description(): StringView {
    return if (self.flag) { "ok" } else { "no" };
}

fn generic_format<T: fmt::Describe>(label: StringView, value: T): String {
    return String::format($"{label}={value}");
}

fn take_string(s: String): bool {
    return s == "arg:42";
}

fn take_two_strings(a: String, b: String): bool {
    return a == "first=12" && b == "second=abc";
}

fn main(): i32 {
    let assert = 1;
    var s = String::new();
    let count: i32 = 12;
    let tag: StringView = "abc";
    s.write($"n={count},tag={tag},");
    s.write("raw;");

    var holder = Holder { buf: String::new() };
    holder.buf.write($"hex={0x2a:x}");
    let sv: StringView = "|tail";
    holder.buf.write(sv);

    let f1 = String::format($"a={count},b={tag}");
    let t = Tag { flag: true };
    let f2 = generic_format("k", t);
    let f3 = String::format("literal");
    let f4 = String::format(tag);

    if (assert != 1) { return 99; }
    if (s != "n=12,tag=abc,raw;") { return 1; }
    if (holder.buf != "hex=2a|tail") { return 2; }
    if (f1 != "a=12,b=abc") { return 3; }
    if (f2 != "k=ok") { return 4; }
    if (f3 != "literal") { return 5; }
    if (f4 != "abc") { return 6; }
    if (!take_string(String::format($"arg:{count + 30}"))) { return 7; }
    if (!take_two_strings(String::format($"first={count}"), String::format($"second={tag}"))) { return 8; }
    return 0;
}
"""
        )
        self.check_err(
            """module main;
import std::string::String;
fn main(): i32 {
    let bad = String::format<i32>($"x={1}");
    discard bad;
    return 0;
}
""",
            "E0",
        )
        self.check_err(
            """module main;
import std::string::String;
fn main(): i32 {
    var s = String::new();
    s.write<i32>($"x={1}");
    return 0;
}
""",
            "E0",
        )

    def test_string_format_early_exit_drops_outer_temp_once(self):
        self.build_and_run(
            """module main;
import std::string::String;

struct DropWatch {
    pub count: i32*;
}

drop fn DropWatch(self: &mut DropWatch) {
    unsafe {
        self.count.write(self.count.read() + 1);
    }
}

fn fallible_hole(ok_flag: bool): i32 fails i32 {
    if (ok_flag) { return ok(7); }
    return err(99);
}

fn consume_pair(w: DropWatch, s: String): i32 {
    if (s != "v=7") { return -1; }
    discard move w;
    return 1;
}

fn run_early_exit(flag: bool, drops: i32*): i32 fails i32 {
    return ok(consume_pair(
        DropWatch { count: drops },
        String::format($"v={try fallible_hole(flag)}")
    ));
}

fn main(): i32 {
    var drops: i32 = 0;
    let ptr = &raw mut drops;
    match run_early_exit(false, ptr) {
        ok(_) => { return 1; },
        err(code) => {
            if (code != 99 || drops != 1) { return 2; }
        },
    }
    match run_early_exit(true, ptr) {
        ok(v) => {
            if (v != 1 || drops != 2) { return 3; }
        },
        err(_) => { return 4; },
    }
    return 0;
}
"""
        )

    def test_associated_type_copy_bound_in_struct(self):
        self.build_and_run(
            """module main;

pub interface Backend {
    type CommandList: Copy + Transfer;
    fn Self::make_cmd(id: u32): Self::CommandList;
    fn Self::cmd_id(cmd: Self::CommandList): u32;
}

pub struct DummyCmd: Copy {
    pub raw: u32;
}

pub struct DummyBackend: Backend, Copy {}
type DummyBackend::CommandList = DummyCmd;
pub fn DummyBackend::make_cmd(id: u32): DummyCmd { return DummyCmd { raw: id }; }
pub fn DummyBackend::cmd_id(cmd: DummyCmd): u32 { return cmd.raw; }

pub struct GraphCmdHandle<B: Backend>: Copy {
    pub cmd: B::CommandList;
}

pub struct HandleWrapper<B: Backend>: Copy {
    pub inner: GraphCmdHandle<B>;
    pub tag: u32;
}

fn dup_handle<B: Backend>(h: GraphCmdHandle<B>): (u32, u32) {
    let copy_h = h;
    return (B::cmd_id(h.cmd), B::cmd_id(copy_h.cmd));
}

fn main(): i32 {
    let h = GraphCmdHandle<DummyBackend> { cmd: DummyBackend::make_cmd(7) };
    let w = HandleWrapper<DummyBackend> { inner: h, tag: 9 };
    let (a, b) = dup_handle<DummyBackend>(w.inner);
    if (a != 7 || b != 7 || w.tag != 9) { return 1; }
    return 0;
}
"""
        )
        self.check_err(
            """module main;
pub interface Backend {
    type NonCopy;
}
pub struct BadHandle<B: Backend>: Copy {
    pub item: B::NonCopy;
}
fn main(): i32 { return 0; }
""",
            "E0102",
        )

    def test_nested_generic_field_receiver_call(self):
        self.build_and_run(
            """module main;

pub interface Backend {
    type Device;
    fn Self::create_device(): Self::Device;
    fn Self::score(dev: &Self::Device, v: u32): u32;
}

pub struct CpuDev { pub scale: u32; }
pub struct CpuBackend: Backend {}
type CpuBackend::Device = CpuDev;
pub fn CpuBackend::create_device(): CpuDev { return CpuDev { scale: 3 }; }
pub fn CpuBackend::score(dev: &CpuDev, v: u32): u32 { return dev.scale * v; }

pub struct Renderer<B: Backend> {
    pub dev: B::Device;
    pub passes: u32;
}

pub mut fn Renderer.render_into_ex(w: u32, h: u32, flag: bool): u32 {
    if (flag) {
        self.passes += 1;
    }
    return B::score(&self.dev, w + h) + self.passes;
}

pub struct EmbeddedHost<B: Backend> {
    pub id: u32;
    pub renderer: Renderer<B>;
    pub phys_width: u32;
    pub phys_height: u32;
}

fn step_host<B: Backend>(eh: &mut EmbeddedHost<B>, flag: bool): u32 {
    return eh.renderer.render_into_ex(eh.phys_width, eh.phys_height, flag);
}

fn main(): i32 {
    var host = EmbeddedHost<CpuBackend> {
        id: 1,
        renderer: Renderer<CpuBackend> { dev: CpuBackend::create_device(), passes: 0 },
        phys_width: 4,
        phys_height: 5,
    };
    let res = step_host(&mut host, true);
    if (res != 28) { return 1; }
    return 0;
}
"""
        )

    def test_arena_create_closure_and_arenalist_fn_in_generic_fn(self):
        self.build_and_run(
            """module main;
import std::memory::AllocRef;
import std::memory::arena::Arena;
import std::memory::arena::ArenaList;

pub interface Backend {
    fn Self::bias(): i32;
}

pub struct AddBackend: Backend {}
pub fn AddBackend::bias(): i32 { return 10; }

fn run_with_arena<B: Backend>(seed: i32): i32 {
    let arena = Arena::new(AllocRef::heap());
    var list: ArenaList<&Fn(i32): i32> = ArenaList::new(&arena);
    let cb = arena.create(fn(x: i32): i32 { return x + seed + B::bias(); });
    let direct = cb(20);
    let cb2 = arena.create(fn(x: i32): i32 { return x + seed + B::bias(); });
    list.push(move cb2);
    if let found = list.get(0) {
        return direct + (*found)(20);
    }
    return -1;
}

fn main(): i32 {
    let out = run_with_arena<AddBackend>(12);
    if (out != 84) { return 1; }
    return 0;
}
"""
        )

    def test_multi_format_imports_no_e0413_flake(self):
        source = """module main;
import std::csv;
import std::json::typed as json;
import std::xml;
import std::toml::typed as toml;

fn main(): i32 {
    return 0;
}
"""
        for _ in range(4):
            self.check_ok(source)


if __name__ == "__main__":
    COMPILER = Path(sys.argv.pop(1)).resolve(strict=True)
    unittest.main()
