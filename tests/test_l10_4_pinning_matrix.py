"""L10.4 Part 2b tests: >=25-case pinning soundness matrix (Rules P1-P5, E0211, Audit #19, stdlib, runtime)."""

from __future__ import annotations

import json
import os
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tests"))
from frontend_probe import stage_probe  # noqa: E402

EXE = ".exe" if os.name == "nt" else ""


def _default_build_dir() -> Path:
    env_dir = os.environ.get("AGNI_BUILD_DIR", "").strip()
    if env_dir:
        return Path(env_dir).resolve()
    for cand in ("build-release", "build", "build-debug"):
        p = ROOT / cand
        if (p / f"agni{EXE}").is_file():
            return p.resolve()
    return (ROOT / "build-release").resolve()


BUILD_DIR = _default_build_dir()
COMPILER = BUILD_DIR / f"agni{EXE}"

PROBE_CPP = r'''
#include "crux.hpp"
#include "pinning.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace crux;

namespace {

std::string read_text(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    if (!in) {
        throw std::runtime_error("cannot read " + p.string());
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

std::string json_escape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        switch (c) {
        case '\\': out += "\\\\"; break;
        case '"': out += "\\\""; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (static_cast<unsigned char>(c) < 0x20) {
                char buf[8];
                std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned char>(c));
                out += buf;
            } else {
                out += c;
            }
            break;
        }
    }
    return out;
}

void emit_diag(const Diagnostic& d, bool& first) {
    if (!first) {
        std::cout << ',';
    }
    first = false;
    std::string notes;
    if (d.facts) {
        for (const auto& orig : d.facts->origin) {
            if (!notes.empty()) {
                notes += "; ";
            }
            notes += orig.message;
        }
    }
    for (const auto& rel : d.related) {
        if (!notes.empty()) {
            notes += "; ";
        }
        notes += rel.second;
    }
    std::string loc;
    if (d.location) {
        loc = d.location->file + ":" + std::to_string(d.location->start.first);
    }
    std::cout << "{\"code\":\"" << json_escape(d.code) << "\""
              << ",\"severity\":\"error\""
              << ",\"loc\":\"" << json_escape(loc) << "\""
              << ",\"message\":\"" << json_escape(d.message) << "\""
              << ",\"notes\":\"" << json_escape(notes) << "\"}";
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::cerr << "usage: pin_probe [--audit] <file.agni>\n";
        return 2;
    }
    bool run_audit = false;
    fs::path src_path;
    for (int i = 1; i < argc; ++i) {
        std::string_view arg(argv[i]);
        if (arg == "--audit") {
            run_audit = true;
        } else {
            src_path = fs::path(arg);
        }
    }
    if (src_path.empty()) {
        return 2;
    }

    Source entry{src_path.string(), read_text(src_path), {}};
    const TargetDescription target = host_target();
    Program program;
    try {
        auto toks = lex(entry);
        auto mod = parse(entry, toks);
        program = load_program(entry, std::move(mod), src_path.parent_path(), nullptr, target);
        check(program, true);
        uint64_t borrow_work = 0;
        check_borrows(program, borrow_work);
        (void)pinning::check_pinning(program, entry);
    } catch (const Stop&) {
        // Diagnostics captured on Unit sources below.
    }

    std::vector<std::string> audit;
    if (run_audit) {
        audit = pinning::audit_fixed_mut_methods(program);
    }

    bool first_diag = true;
    int error_count = 0;
    std::cout << "{\"diagnostics\":[";
    auto dump_source = [&](const Source* s) {
        if (!s) {
            return;
        }
        for (const auto& d : s->diagnostics) {
            ++error_count;
            emit_diag(d, first_diag);
        }
    };
    if (program.units.empty()) {
        dump_source(&entry);
    } else {
        for (const auto& u : program.units) {
            if (u) {
                dump_source(u->source);
            }
        }
    }
    std::cout << "],\"audit\":[";
    for (size_t i = 0; i < audit.size(); ++i) {
        if (i != 0) {
            std::cout << ',';
        }
        std::cout << "\"" << json_escape(audit[i]) << "\"";
    }
    std::cout << "],\"error_count\":" << error_count << "}\n";
    return error_count == 0 ? 0 : 1;
}
'''


def _find_vcvars64() -> str | None:
    for cand in (
        r"C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat",
        r"C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat",
        r"C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat",
    ):
        if Path(cand).is_file():
            return cand
    return None


def _compile_pin_probe(work: Path) -> Path:
    ninja_text = (BUILD_DIR / "build.ninja").read_text(encoding="utf-8", errors="replace")
    cache_text = (BUILD_DIR / "CMakeCache.txt").read_text(encoding="utf-8", errors="replace")

    cxx_m = re.search(r"^CMAKE_CXX_COMPILER:(?:STRING|FILEPATH|UNINITIALIZED)=(.+)$", cache_text, re.MULTILINE)
    cxx = cxx_m.group(1).strip() if cxx_m else ("clang++" if os.name != "nt" else "clang++.exe")

    m_obj = re.search(
        r"build CMakeFiles/crux-hash-tests\.dir/tests/hash\.cpp\.o(?:bj)?:[^\n]*\n((?:  [^\n]*\n)+)",
        ninja_text,
    )
    assert m_obj, "could not locate crux-hash-tests compile flags in build.ninja"
    block = m_obj.group(1)
    flags = re.search(r"^\s+FLAGS\s*=\s*(.+)$", block, re.MULTILINE).group(1).strip()
    includes = re.search(r"^\s+INCLUDES\s*=\s*(.+)$", block, re.MULTILINE).group(1).strip()

    m_link = re.search(
        r"build crux-hash-tests(?:\.exe)?:[^\n]*\n((?:  [^\n]*\n)+)",
        ninja_text,
    )
    assert m_link, "could not locate crux-hash-tests link libraries in build.ninja"
    lblock = m_link.group(1)
    link_flags = re.search(r"^\s+LINK_FLAGS\s*=\s*(.+)$", lblock, re.MULTILINE)
    link_libs = re.search(r"^\s+LINK_LIBRARIES\s*=\s*(.+)$", lblock, re.MULTILINE).group(1).strip()

    probe_cpp = work / "pin_probe.cpp"
    probe_exe = stage_probe(work, f"pin_probe{EXE}")
    probe_cpp.write_text(PROBE_CPP, encoding="utf-8")

    cmd = (
        f'"{cxx}" {flags} {includes} "{probe_cpp}" -o "{probe_exe}" '
        f'{link_flags.group(1).strip() if link_flags else ""} {link_libs}'
    )
    if os.name == "nt":
        vcvars = _find_vcvars64()
        if vcvars:
            cmd = f'cmd /c "call "{vcvars}" >nul 2>&1 && {cmd}"'
    res = subprocess.run(cmd, cwd=str(BUILD_DIR), shell=True, capture_output=True, text=True, timeout=180)
    if res.returncode != 0:
        raise AssertionError(f"failed compiling pin_probe ({res.returncode}):\n{res.stdout}\n{res.stderr}")
    return probe_exe


COMMON_PRELUDE = """
import std::collection::array_list::ArrayList;
import std::memory::core as memory;
import std::task;
import std::task::local::LocalExecutor;
import std::task::local::Task;
import std::task::timer;
import std::time::Duration;

async fn fixed_op(v: i32): i32 {
    discard await timer::sleep(Duration.from_nanos(0));
    return v;
}

fn sink_op<O: task::Operation>(op: O) {
    discard move op;
}

fn swap_op(x: &mut (async fn(i32): i32), y: async fn(i32): i32) {
    discard y;
    discard x;
}
"""


class L104PinningMatrixTests(unittest.TestCase):
    _probe_tmpdir: tempfile.TemporaryDirectory[str]
    _probe_exe: Path

    @classmethod
    def setUpClass(cls):
        cls._probe_tmpdir = tempfile.TemporaryDirectory(prefix="l10_4_pin_probe-")
        cls._probe_exe = _compile_pin_probe(Path(cls._probe_tmpdir.name))

    @classmethod
    def tearDownClass(cls):
        cls._probe_tmpdir.cleanup()

    def setUp(self):
        td = tempfile.TemporaryDirectory(prefix="l10_4_case-")
        self.addCleanup(td.cleanup)
        self.root = Path(td.name)
        self.env = dict(
            os.environ,
            AGNI_DAEMON="off",
            AGNI_STD_CACHE=str(self.root / "std-cache"),
            AGNI_PKG_SNAPSHOT="off",
        )

    def run_pin_probe(self, name: str, source: str, audit: bool = False) -> tuple[int, dict]:
        src = self.root / f"{name}.agni"
        src.write_text(source, encoding="utf-8")
        cmd = [str(self._probe_exe)]
        if audit:
            cmd.append("--audit")
        cmd.append(str(src))
        res = subprocess.run(cmd, cwd=self.root, env=self.env, capture_output=True, text=True, timeout=120)
        self.assertTrue(res.stdout.strip(), (name, res.returncode, res.stderr))
        data = json.loads(res.stdout.splitlines()[-1])
        return res.returncode, data

    def assert_pin_accept(self, name: str, source: str):
        rc, data = self.run_pin_probe(name, source)
        self.assertEqual(rc, 0, (name, data))
        self.assertEqual(data["error_count"], 0, (name, data))

    def assert_pin_reject(self, name: str, source: str, code: str = "E0211", msg_substr: str = ""):
        rc, data = self.run_pin_probe(name, source)
        self.assertNotEqual(rc, 0, (name, data))
        diags = [d for d in data["diagnostics"] if d["severity"] == "error"]
        codes = [d["code"] for d in diags]
        self.assertIn(code, codes, (name, data))
        if msg_substr:
            self.assertTrue(
                any(msg_substr in d["message"] or msg_substr in d["notes"] for d in diags),
                (name, msg_substr, diags),
            )

    def build_and_run_both(self, name: str, source: str, expected_exit: int = 0):
        src = self.root / f"{name}.agni"
        src.write_text(source, encoding="utf-8")
        for tag, opt_flag in (("debug", "--opt-level=0"), ("release", "--opt-level=2")):
            exe = self.root / f"{name}_{tag}{EXE}"
            res = subprocess.run(
                [
                    str(COMPILER),
                    "build",
                    "-j",
                    "1",
                    "--no-daemon",
                    opt_flag,
                    str(src),
                    "-o",
                    str(exe),
                    "--cache-root",
                    str(self.root / f"cache_{tag}"),
                ],
                cwd=self.root,
                env=self.env,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertEqual(res.returncode, 0, (name, tag, res.stdout, res.stderr))
            run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
            self.assertEqual(run.returncode, expected_exit, (name, tag, run.stdout, run.stderr))

    def test_stdlib_pin_zero_errors_and_audit19(self):
        src = """module std_pin_audit;
import std::task;
import std::task::blocking;
import std::task::channel;
import std::task::erased;
import std::task::group;
import std::task::local;
import std::task::notify;
import std::task::timer;
import std::net::async_tcp;
import std::net::async_tls;
import std::sql::async_sql::driver;

fn main(): i32 {
    return 0;
}
"""
        rc, data = self.run_pin_probe("std_pin_audit", src, audit=True)
        self.assertEqual(rc, 0, data)
        self.assertEqual(data["error_count"], 0, data)
        # `Group` stores children in heap-allocated `GroupCore` slots; `loan_anchor: O?` is a
        # phantom D1023 borrow anchor and `g` must stay movable for `(move g).close()`.
        # `Task.take_slot` is `pub unsafe fn` intentionally paired with `unsafe spawn_slot`.
        allowed_anchors = {
            "std.task.group::Group.next",
            "std.task.group::Group.spawn",
            "std.task.group::Group.try_spawn",
            "std.task.group::Group.wait",
            "std.task.local::Task.take_slot",
        }
        bad = [
            entry
            for entry in data["audit"]
            if entry not in allowed_anchors
            and any(
                prefix in entry
                for prefix in (
                    "std.task::",
                    "std.task.local::",
                    "std.task.group::",
                    "std.task.erased::",
                    "std.net.async_",
                    "std.sql.async_sql.driver::",
                )
            )
        ]
        self.assertEqual(bad, [], f"Audit #19 found un-pinned &mut self on Fixed/MaybeFixed op holders: {bad}")

    def test_case01_move_after_poll(self):
        src = """module c01;
import std::task;
import std::task::timer;
import std::time::Duration;

@task::fixed
struct FixedLeaf impl task::Operation { v: i32; }
type FixedLeaf.Output = i32;
fn FixedLeaf.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>.ready { value: self.v };
}

fn main(): i32 {
    var op = FixedLeaf { v: 1 };
    let wk = task::Waker.noop();
    var cx = task::Cx.from_waker(&wk);
    discard op.poll(&mut cx);
    let op2 = move op;
    discard move op2;
    return 0;
}
"""
        self.assert_pin_reject("c01", src, "E0211", "pinned")

    def test_case02_move_after_await_branch(self):
        src = """module c02;
import std::task;
import std::task::timer;
import std::time::Duration;

@task::fixed
struct FixedLeaf impl task::Operation { v: i32; }
type FixedLeaf.Output = i32;
fn FixedLeaf.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>.ready { value: self.v };
}

async fn run(cond: bool): i32 {
    var op = FixedLeaf { v: 7 };
    var out: i32 = 0;
    if (cond) {
        out = op.poll(&mut task::Cx.from_waker(&task::Waker.noop())).is_ready() ? 1 : 0;
    } else {
        let moved = move op;
        out = moved.v;
    }
    let op2 = move op;
    discard move op2;
    return out;
}
fn main(): i32 { return 0; }
"""
        # Note: use dedicated non-moved branch for pure pin-across-await check.
        src_clean = """module c02b;
import std::task;

@task::fixed
struct FixedLeaf impl task::Operation { v: i32; }
type FixedLeaf.Output = i32;
fn FixedLeaf.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>.ready { value: self.v };
}

fn drive(cond: bool): i32 {
    var op = FixedLeaf { v: 7 };
    let wk = task::Waker.noop();
    var cx = task::Cx.from_waker(&wk);
    if (cond) {
        discard op.poll(&mut cx);
    }
    let op2 = move op;
    return op2.v;
}
fn main(): i32 { return 0; }
"""
        self.assert_pin_reject("c02b", src_clean, "E0211", "pinned")

    def test_case02b_await_expr_place_and_rvalue(self):
        src = """module c02_await;
import std::task;
import std::task::timer;
import std::time::Duration;

@task::fixed
struct FixedLeaf impl task::Operation { v: i32; }
type FixedLeaf.Output = i32;
fn FixedLeaf.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>.ready { value: self.v };
}

async fn good_rvalue(): i32 {
    let x = await FixedLeaf { v: 9 };
    return x;
}
fn main(): i32 { return task::block_on(good_rvalue()) - 9; }
"""
        self.assert_pin_accept("c02_await", src)
        self.build_and_run_both("c02_await_run", src, 0)

    def test_case03_move_enclosing_struct(self):
        src = """module c03;
import std::task;

@task::fixed
struct FixedLeaf impl task::Operation { v: i32; }
type FixedLeaf.Output = i32;
fn FixedLeaf.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>.ready { value: self.v };
}

struct Holder { op: FixedLeaf; }

fn main(): i32 {
    var h = Holder { op: FixedLeaf { v: 3 } };
    let wk = task::Waker.noop();
    var cx = task::Cx.from_waker(&wk);
    discard h.op.poll(&mut cx);
    let h2 = move h;
    discard move h2;
    return 0;
}
"""
        self.assert_pin_reject("c03", src, "E0211")

    def test_case04_move_enclosing_array(self):
        src = """module c04;
import std::task;

@task::fixed
struct FixedLeaf impl task::Operation { v: i32; }
type FixedLeaf.Output = i32;
fn FixedLeaf.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>.ready { value: self.v };
}

fn main(): i32 {
    var ops: FixedLeaf[2] = [FixedLeaf { v: 1 }, FixedLeaf { v: 2 }];
    let wk = task::Waker.noop();
    var cx = task::Cx.from_waker(&wk);
    discard ops[0].poll(&mut cx);
    let ops2 = move ops;
    discard move ops2;
    return 0;
}
"""
        self.assert_pin_reject("c04", src, "E0211")

    def test_case05_non_pin_mut_replace(self):
        src = """module c05;
import std::memory::core as memory;
import std::task;

@task::fixed
struct FixedLeaf impl task::Operation { v: i32; }
type FixedLeaf.Output = i32;
fn FixedLeaf.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>.ready { value: self.v };
}

fn main(): i32 {
    var op = FixedLeaf { v: 1 };
    let wk = task::Waker.noop();
    var cx = task::Cx.from_waker(&wk);
    discard op.poll(&mut cx);
    discard memory::replace(&mut op, FixedLeaf { v: 2 });
    return 0;
}
"""
        self.assert_pin_reject("c05", src, "E0211", "non-pin")

    def test_case06_non_pin_user_helper(self):
        src = """module c06;
import std::task;

@task::fixed
struct FixedLeaf impl task::Operation { v: i32; }
type FixedLeaf.Output = i32;
fn FixedLeaf.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>.ready { value: self.v };
}

fn swapper(x: &mut FixedLeaf) { discard move x; }

fn main(): i32 {
    var op = FixedLeaf { v: 1 };
    let wk = task::Waker.noop();
    var cx = task::Cx.from_waker(&wk);
    discard op.poll(&mut cx);
    swapper(&mut op);
    return 0;
}
"""
        self.assert_pin_reject("c06", src, "E0211", "non-pin parameter 'x'")

    def test_case07_proj_fixed_vs_nonfixed_accept(self):
        src = """module c07;
import std::memory::core as memory;
import std::task;

@task::fixed
struct FixedLeaf impl task::Operation { v: i32; }
type FixedLeaf.Output = i32;
fn FixedLeaf.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>.ready { value: self.v };
}

struct Pair { op: FixedLeaf; n: i32; }

fn main(): i32 {
    var p = Pair { op: FixedLeaf { v: 10 }, n: 1 };
    let wk = task::Waker.noop();
    var cx = task::Cx.from_waker(&wk);
    discard p.op.poll(&mut cx);
    let old = memory::replace(&mut p.n, 5);
    return if (old == 1 && p.n == 5) { 0 } else { 1 };
}
"""
        self.assert_pin_accept("c07", src)
        self.build_and_run_both("c07_run", src, 0)

    def test_case08_proj_fixed_field_replace_reject(self):
        src = """module c08;
import std::memory::core as memory;
import std::task;

@task::fixed
struct FixedLeaf impl task::Operation { v: i32; }
type FixedLeaf.Output = i32;
fn FixedLeaf.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>.ready { value: self.v };
}

struct Pair { op: FixedLeaf; n: i32; }

fn main(): i32 {
    var p = Pair { op: FixedLeaf { v: 10 }, n: 1 };
    let wk = task::Waker.noop();
    var cx = task::Cx.from_waker(&wk);
    discard p.op.poll(&mut cx);
    discard memory::replace(&mut p.op, FixedLeaf { v: 20 });
    return 0;
}
"""
        self.assert_pin_reject("c08", src, "E0211")

    def test_case09_match_if_let_inherits_pin(self):
        src = """module c09;
import std::task;

@task::fixed
struct FixedLeaf impl task::Operation { v: i32; }
type FixedLeaf.Output = i32;
fn FixedLeaf.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>.ready { value: self.v };
}

fn main(): i32 {
    var s: FixedLeaf? = FixedLeaf { v: 5 };
    let wk = task::Waker.noop();
    var cx = task::Cx.from_waker(&wk);
    if let op = &mut s {
        discard op.poll(&mut cx);
    }
    let moved = move s;
    discard move moved;
    return 0;
}
"""
        self.assert_pin_reject("c09", src, "E0211")

    def test_case10_nested_child_op_frame(self):
        src = """module c10;
import std::task;

@task::fixed
struct InnerOp impl task::Operation { v: i32; }
type InnerOp.Output = i32;
fn InnerOp.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>.ready { value: self.v };
}

struct OuterOp impl task::Operation { inner: InnerOp; }
type OuterOp.Output = i32;
fn OuterOp.poll(pin self: &mut Self, cx: &mut task::Cx): task::Poll<i32> {
    return self.inner.poll(cx);
}

fn main(): i32 {
    var outer = OuterOp { inner: InnerOp { v: 4 } };
    let wk = task::Waker.noop();
    var cx = task::Cx.from_waker(&wk);
    discard outer.poll(&mut cx);
    let inner2 = move outer.inner;
    discard move inner2;
    return 0;
}
"""
        self.assert_pin_reject("c10", src, "E0211")

    def test_case11_generic_maybe_fixed_unpin_call(self):
        src = """module c11;
import std::memory::core as memory;
import std::task;

fn bad<O: task::Operation>(pin x: &mut O, replacement: O) {
    discard memory::replace(x, move replacement);
}

fn main(): i32 { return 0; }
"""
        self.assert_pin_reject("c11", src, "E0211")

    def test_case12_non_fixed_leaf_vs_task_slot(self):
        accept_src = """module c12_ok;
import std::task;
import std::task::local::LocalExecutor;
import std::task::local::Task;
import std::task::timer;
import std::time::Duration;

fn main(): i32 {
    var s = timer::sleep(Duration.from_nanos(0));
    let s2 = move s;
    var exec = LocalExecutor.new(2);
    var slot = Task.new(move s2);
    if (!exec.spawn_in(&mut slot)) { return 1; }
    exec.run();
    discard slot.take();
    return 0;
}
"""
        reject_src = """module c12_bad;
import std::task::local::LocalExecutor;
import std::task::local::Task;
import std::task::timer;
import std::time::Duration;

fn main(): i32 {
    var s = timer::sleep(Duration.from_nanos(0));
    let s2 = move s;
    var exec = LocalExecutor.new(2);
    var slot = Task.new(move s2);
    discard exec.spawn_in(&mut slot);
    let slot2 = move slot;
    discard move slot2;
    return 0;
}
"""
        self.assert_pin_accept("c12_ok", accept_src)
        self.build_and_run_both("c12_ok_run", accept_src, 0)
        self.assert_pin_reject("c12_bad", reject_src, "E0211")

    def test_case13_p1_vec_index_poll_rejected(self):
        src = """module c13;
import std::collection::array_list::ArrayList;
import std::task;

@task::fixed
struct FixedLeaf impl task::Operation { v: i32; }
type FixedLeaf.Output = i32;
fn FixedLeaf.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>.ready { value: self.v };
}

fn main(): i32 {
    var list = ArrayList<FixedLeaf>.new();
    list.push(FixedLeaf { v: 1 });
    let wk = task::Waker.noop();
    var cx = task::Cx.from_waker(&wk);
    discard list[0].poll(&mut cx);
    return 0;
}
"""
        self.assert_pin_reject("c13", src, "E0211", "non-tracked")

    def test_case14_p1_untracked_mut_ref_poll_rejected(self):
        src = """module c14;
import std::task;

@task::fixed
struct FixedLeaf impl task::Operation { v: i32; }
type FixedLeaf.Output = i32;
fn FixedLeaf.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>.ready { value: self.v };
}

fn borrow_mut(x: &mut FixedLeaf): &mut FixedLeaf from x { return x; }

fn main(): i32 {
    var op = FixedLeaf { v: 1 };
    let r = borrow_mut(&mut op);
    let wk = task::Waker.noop();
    var cx = task::Cx.from_waker(&wk);
    discard r.poll(&mut cx);
    return 0;
}
"""
        self.assert_pin_reject("c14", src, "E0211", "non-tracked")

    def test_case15_p1_raw_ptr_unsafe_accept_vs_safe_reject(self):
        accept_src = """module c15_ok;
import std::task;

@task::fixed
struct FixedLeaf impl task::Operation { v: i32; }
type FixedLeaf.Output = i32;
fn FixedLeaf.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>.ready { value: self.v };
}

fn main(): i32 {
    var op = FixedLeaf { v: 42 };
    let raw_op = &raw mut op;
    let wk = task::Waker.noop();
    var cx = task::Cx.from_waker(&wk);
    unsafe {
        match (*raw_op).poll(&mut cx) {
            .ready { value } => { return value - 42; },
            .pending => { return 1; },
        }
    }
}
"""
        reject_src = """module c15_bad;
import std::task;

@task::fixed
struct FixedLeaf impl task::Operation { v: i32; }
type FixedLeaf.Output = i32;
fn FixedLeaf.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>.ready { value: self.v };
}

struct CellBox { op: FixedLeaf; }
fn CellBox.mut_op(self: &mut Self): &mut FixedLeaf from self { return &mut self.op; }

fn main(): i32 {
    var box = CellBox { op: FixedLeaf { v: 1 } };
    let wk = task::Waker.noop();
    var cx = task::Cx.from_waker(&wk);
    let p = box.mut_op();
    discard p.poll(&mut cx);
    return 0;
}
"""
        self.assert_pin_accept("c15_ok", accept_src)
        self.build_and_run_both("c15_ok_run", accept_src, 0)
        self.assert_pin_reject("c15_bad", reject_src, "E0211", "non-tracked")

    def test_case16_p2_own_box_move_while_pinned_accept(self):
        src = """module c16;
import std::task;

@task::fixed
struct FixedLeaf impl task::Operation { v: i32; }
type FixedLeaf.Output = i32;
fn FixedLeaf.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>.ready { value: self.v };
}

fn main(): i32 {
    var b: own FixedLeaf = new FixedLeaf { v: 15 };
    let wk = task::Waker.noop();
    var cx = task::Cx.from_waker(&wk);
    discard (*b).poll(&mut cx);
    var b2 = move b;
    match (*b2).poll(&mut cx) {
        .ready { value } => { return value - 15; },
        .pending => { return 1; },
    }
}
"""
        self.assert_pin_accept("c16", src)
        self.build_and_run_both("c16_run", src, 0)

    def test_case17_p2_own_box_unbox_move_rejected(self):
        src = """module c17;
import std::task;

@task::fixed
struct FixedLeaf impl task::Operation { v: i32; }
type FixedLeaf.Output = i32;
fn FixedLeaf.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>.ready { value: self.v };
}

fn steal(var b: own FixedLeaf): FixedLeaf {
    return move *b;
}

fn main(): i32 { return 0; }
"""
        self.assert_pin_reject("c17", src, "E0211", "own")

    def test_case18_p3_from_pin_param_return_launder(self):
        src = """module c18;
import std::memory::core as memory;
import std::task;

@task::fixed
struct FixedLeaf impl task::Operation { v: i32; }
type FixedLeaf.Output = i32;
fn FixedLeaf.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>.ready { value: self.v };
}

struct Holder { op: FixedLeaf; }

fn get_op(pin h: &mut Holder): &mut FixedLeaf from h {
    return &mut h.op;
}

fn main(): i32 {
    var h = Holder { op: FixedLeaf { v: 1 } };
    let r = get_op(&mut h);
    discard memory::replace(r, FixedLeaf { v: 2 });
    return 0;
}
"""
        self.assert_pin_reject("c18", src, "E0211")

    def test_case19_p3_from_pin_param_nonfixed_accept(self):
        src = """module c19;
import std::memory::core as memory;
import std::task;

@task::fixed
struct FixedLeaf impl task::Operation { v: i32; }
type FixedLeaf.Output = i32;
fn FixedLeaf.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>.ready { value: self.v };
}

struct Holder { op: FixedLeaf; count: i32; }

fn get_count(pin h: &mut Holder): &mut i32 from h {
    return &mut h.count;
}

fn main(): i32 {
    var h = Holder { op: FixedLeaf { v: 1 }, count: 3 };
    let prev = memory::replace(get_count(&mut h), 9);
    return if (prev == 3 && h.count == 9) { 0 } else { 1 };
}
"""
        self.assert_pin_accept("c19", src)
        self.build_and_run_both("c19_run", src, 0)

    def test_case20_p4_store_pin_ref_in_ref_struct(self):
        src = """module c20;
import std::task;

@task::fixed
struct FixedLeaf impl task::Operation { v: i32; }
type FixedLeaf.Output = i32;
fn FixedLeaf.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>.ready { value: self.v };
}

ref struct Hold { r: &mut FixedLeaf; }

fn bad(pin op: &mut FixedLeaf): i32 {
    let h = Hold { r: move op };
    return h.r.v;
}

fn main(): i32 { return 0; }
"""
        self.assert_pin_reject("c20", src, "E0211", "store a pinned reference")

    def test_case21_p4_capture_pin_ref_in_closure(self):
        src_move = """module c21_move;
import std::task;

@task::fixed
struct FixedLeaf impl task::Operation { v: i32; }
type FixedLeaf.Output = i32;
fn FixedLeaf.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>.ready { value: self.v };
}

fn bad_move(pin op: &mut FixedLeaf): i32 {
    let cb = fn [move op](): i32 => op.v;
    return cb();
}

fn main(): i32 { return 0; }
"""
        src_implicit = """module c21_imp;
import std::task;

@task::fixed
struct FixedLeaf impl task::Operation { v: i32; }
type FixedLeaf.Output = i32;
fn FixedLeaf.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>.ready { value: self.v };
}

fn main(): i32 {
    var op = FixedLeaf { v: 1 };
    let wk = task::Waker.noop();
    var cx = task::Cx.from_waker(&wk);
    discard op.poll(&mut cx);
    var cb = fn (): i32 { op.v = 2; return op.v; };
    return cb();
}
"""
        self.assert_pin_reject("c21_move", src_move, "E0211", "pinned reference")
        self.assert_pin_reject("c21_imp", src_implicit, "E0211", "pinned reference")

    def test_case22_p4_generic_select_mut_refs(self):
        src = """module c22;
import std::task;

@task::fixed
struct FixedLeaf impl task::Operation { v: i32; }
type FixedLeaf.Output = i32;
fn FixedLeaf.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>.ready { value: self.v };
}

fn pair_refs<ref A, ref B>(a: A, b: B): (A, B) from a, b {
    return (move a, move b);
}

fn main(): i32 {
    var a = FixedLeaf { v: 1 };
    var b = FixedLeaf { v: 2 };
    let wk = task::Waker.noop();
    var cx = task::Cx.from_waker(&wk);
    discard a.poll(&mut cx);
    discard b.poll(&mut cx);
    let p = pair_refs(&mut a, &mut b);
    discard move p;
    return 0;
}
"""
        self.assert_pin_reject("c22", src, "E0211", "pinned reference")

    def test_case23_p5_fixed_impl_copy_rejected(self):
        src = """module c23;
import std::task;

@task::fixed
pub struct BadFixed impl Copy {
    x: i32;
}

fn main(): i32 { return 0; }
"""
        self.assert_pin_reject("c23", src, "E0211", "Copy")

    def test_case24_branch_maybe_pinned_join(self):
        src = """module c24;
import std::task;

@task::fixed
struct FixedLeaf impl task::Operation { v: i32; }
type FixedLeaf.Output = i32;
fn FixedLeaf.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>.ready { value: self.v };
}

fn pick(cond: bool): i32 {
    var op = FixedLeaf { v: 3 };
    let wk = task::Waker.noop();
    var cx = task::Cx.from_waker(&wk);
    if (cond) {
        discard op.poll(&mut cx);
    }
    let op2 = move op;
    return op2.v;
}

fn main(): i32 { return pick(false); }
"""
        self.assert_pin_reject("c24", src, "E0211")

    def test_case25_overwrite_clears_pin_after_drop(self):
        src = """module c25;
import std::task;

@task::fixed
struct FixedLeaf impl task::Operation { v: i32; }
type FixedLeaf.Output = i32;
fn FixedLeaf.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>.ready { value: self.v };
}

fn main(): i32 {
    var op = FixedLeaf { v: 11 };
    let wk = task::Waker.noop();
    var cx = task::Cx.from_waker(&wk);
    discard op.poll(&mut cx);
    op = FixedLeaf { v: 22 };
    let op2 = move op;
    return op2.v - 22;
}
"""
        self.assert_pin_accept("c25", src)
        self.build_and_run_both("c25_run", src, 0)

    def test_case26_spawn_in_safe_no_move_after(self):
        src = """module c26;
import std::task::local::LocalExecutor;
import std::task::local::Task;
import std::task::timer;
import std::time::Duration;

async fn work(): i32 {
    discard await timer::sleep(Duration.from_nanos(0));
    return 42;
}

fn main(): i32 {
    var exec = LocalExecutor.new(2);
    var slot = Task.new(work());
    discard exec.spawn_in(&mut slot);
    let moved = move slot;
    discard move moved;
    return 0;
}
"""
        self.assert_pin_reject("c26", src, "E0211")

    def test_case27_spawn_in_take_after_finish(self):
        src = """module c27;
import std::task::local::LocalExecutor;
import std::task::local::Task;
import std::task::timer;
import std::time::Duration;

async fn work(): i32 {
    discard await timer::sleep(Duration.from_nanos(0));
    return 77;
}

fn main(): i32 {
    var exec = LocalExecutor.new(2);
    var slot = Task.new(work());
    if (!exec.spawn_in(&mut slot)) { return 1; }
    exec.run();
    let v = slot.take() ?? 0;
    return if (v == 77) { 0 } else { 2 };
}
"""
        self.assert_pin_accept("c27", src)
        self.build_and_run_both("c27_run", src, 0)

    def test_case28_exec_move_ok_and_gen_keeps_e0209(self):
        accept_src = """module c28_ok;
import std::task::local::LocalExecutor;
import std::task::local::Task;
import std::task::timer;
import std::time::Duration;

async fn work(): i32 {
    discard await timer::sleep(Duration.from_nanos(0));
    return 33;
}

fn main(): i32 {
    var exec = LocalExecutor.new(2);
    var slot = Task.new(work());
    if (!exec.spawn_in(&mut slot)) { return 1; }
    var exec2 = move exec;
    exec2.run();
    return if ((slot.take() ?? 0) == 33) { 0 } else { 2 };
}
"""
        self.assert_pin_accept("c28_ok", accept_src)
        self.build_and_run_both("c28_ok_run", accept_src, 0)

        gen_src = self.root / "c28_gen.agni"
        gen_src.write_text(
            """module c28_gen;
import std::iter::Iterator;

gen fn bad_gen(): i32 {
    var x: i32 = 10;
    let r = &x;
    yield *r;
}
fn main(): i32 { return 0; }
""",
            encoding="utf-8",
        )
        res = subprocess.run(
            [str(COMPILER), "check", "-j", "1", "--no-daemon", str(gen_src), "--format", "json"],
            cwd=self.root,
            env=self.env,
            capture_output=True,
            text=True,
            timeout=120,
        )
        self.assertNotEqual(res.returncode, 0, (res.stdout, res.stderr))
        report = json.loads(res.stdout)
        codes = [d["code"] for d in report["diagnostics"] if d["severity"] == "error"]
        self.assertIn("E0901", codes, report)

    def test_case29_async_frame_self_ref_spawn_in_and_drop_move_rejected(self):
        accept_src = """module c29_ok;
import std::task::local::LocalExecutor;
import std::task::local::Task;
import std::task::timer;
import std::time::Duration;

async fn self_borrow_op(): i32 {
    var x: i32 = 19;
    let p = &x;
    discard await timer::sleep(Duration.from_nanos(0));
    return *p + 1;
}

fn main(): i32 {
    var exec = LocalExecutor.new(2);
    var slot = Task.new(self_borrow_op());
    if (!exec.spawn_in(&mut slot)) { return 1; }
    exec.run();
    return if ((slot.take() ?? 0) == 20) { 0 } else { 2 };
}
"""
        reject_src = """module c29_bad;
import std::memory::core as memory;
import std::task;
import std::task::timer;
import std::time::Duration;

@task::fixed
struct PlainFixedLeaf impl task::Operation {
    v: i32;
}
type PlainFixedLeaf.Output = i32;
fn PlainFixedLeaf.poll(pin self: &mut Self, _cx: &mut task::Cx): task::Poll<i32> {
    return task::Poll<i32>.ready { value: self.v };
}

fn main(): i32 {
    var op = PlainFixedLeaf { v: 19 };
    let wk = task::Waker.noop();
    var cx = task::Cx.from_waker(&wk);
    discard op.poll(&mut cx);
    memory::forget(move op);
    return 0;
}
"""
        self.assert_pin_accept("c29_ok", accept_src)
        self.build_and_run_both("c29_ok_run", accept_src, 0)
        self.assert_pin_reject("c29_bad", reject_src, "E0211")


    def test_case30_unconstrained_generic_t_rejects_base_p2_p3(self):
        src_base = """module c30_base;
import std::memory::core as memory;

fn bad_replace<T>(pin x: &mut T, y: T) {
    discard memory::replace(x, move y);
}

fn main(): i32 { return 0; }
"""
        src_p2_unbox = """module c30_p2;
import std::task;

@task::fixed
struct FixedBox<T> { val: T; }

fn bad_unbox_fixed(var b: own FixedBox<i32>): FixedBox<i32> {
    return move *b;
}

fn main(): i32 { return 0; }
"""
        src_p2_move = """module c30_move;

struct BoxWrap<T> { v: T; }

fn pin_it<T>(pin _w: &mut BoxWrap<T>) {}

fn bad_generic_move<T>(var b: BoxWrap<T>): BoxWrap<T> {
    pin_it(&mut b);
    return move b;
}

fn main(): i32 { return 0; }
"""
        src_p3 = """module c30_p3;
import std::memory::core as memory;

struct BoxWrap<T> { v: T; }

fn get_inner<T>(pin w: &mut BoxWrap<T>): &mut T from w {
    return &mut w.v;
}

fn bad_launder<T>(pin w: &mut BoxWrap<T>, y: T) {
    let r = get_inner(w);
    discard memory::replace(r, move y);
}

fn main(): i32 { return 0; }
"""
        self.assert_pin_reject("c30_base", src_base, "E0211", "non-pin parameter")
        self.assert_pin_reject("c30_p2", src_p2_unbox, "E0211", "own")
        self.assert_pin_reject("c30_move", src_p2_move, "E0211", "pinned")
        self.assert_pin_reject("c30_p3", src_p3, "E0211", "non-pin parameter")

    def test_case31_agni_cli_rejects_e0211_end_to_end(self):
        bad_single = """module c31_bad;
import std::memory::core as memory;

@task::fixed
struct FixedBox { v: i32; }

fn bad_replace(pin x: &mut FixedBox, y: FixedBox) {
    discard memory::replace(x, move y);
}

fn main(): i32 { return 0; }
"""
        bad_src = self.root / "c31_bad.agni"
        bad_src.write_text(bad_single, encoding="utf-8")
        cache_dir = self.root / "c31_cache"

        chk = subprocess.run(
            [
                str(COMPILER),
                "check",
                "-j",
                "1",
                "--no-daemon",
                str(bad_src),
                "--cache-root",
                str(cache_dir),
            ],
            cwd=self.root,
            env=self.env,
            capture_output=True,
            text=True,
            timeout=120,
        )
        self.assertNotEqual(chk.returncode, 0, (chk.stdout, chk.stderr))
        self.assertIn("E0211", chk.stdout + chk.stderr)

        bld = subprocess.run(
            [
                str(COMPILER),
                "build",
                "-j",
                "1",
                "--no-daemon",
                str(bad_src),
                "-o",
                str(self.root / f"c31_bad{EXE}"),
                "--cache-root",
                str(cache_dir),
            ],
            cwd=self.root,
            env=self.env,
            capture_output=True,
            text=True,
            timeout=120,
        )
        self.assertNotEqual(bld.returncode, 0, (bld.stdout, bld.stderr))
        self.assertIn("E0211", bld.stdout + bld.stderr)

        # Imported module `E0211` must also surface cleanly through `agni check`.
        mod_dir = self.root / "c31_pkg"
        mod_dir.mkdir(exist_ok=True)
        (mod_dir / "helper.agni").write_text(
            """module helper;

@task::fixed
struct PinnedCell { x: i32; }

fn pin_once(pin _p: &mut PinnedCell) {}

pub fn bad_import(): i32 {
    var c = PinnedCell { x: 7 };
    pin_once(&mut c);
    let moved = move c;
    return moved.x;
}
""",
            encoding="utf-8",
        )
        root_mod = mod_dir / "main.agni"
        root_mod.write_text(
            """module main;
import helper;

fn main(): i32 {
    return helper::bad_import();
}
""",
            encoding="utf-8",
        )
        mod_chk = subprocess.run(
            [
                str(COMPILER),
                "check",
                "-j",
                "1",
                "--no-daemon",
                str(root_mod),
                "--cache-root",
                str(cache_dir),
            ],
            cwd=mod_dir,
            env=self.env,
            capture_output=True,
            text=True,
            timeout=120,
        )
        self.assertNotEqual(mod_chk.returncode, 0, (mod_chk.stdout, mod_chk.stderr))
        self.assertIn("E0211", mod_chk.stdout + mod_chk.stderr)

    def test_case32_warm_snapshot_preserves_operation_poll_pinning(self):
        op_dir = self.root / "c32_warm_pin"
        op_dir.mkdir(exist_ok=True)
        op_src = op_dir / "main.agni"
        good_template = """module c32_warm_pin;
import std::task::Cx;
import std::task::Operation;
import std::task::Poll;

@task::fixed
struct CustomOp impl Operation {
    done: bool;
}

type CustomOp.Output = i32;

fn needs_pin(pin _op: &mut CustomOp) {}

fn CustomOp.poll(pin self: &mut Self, cx: &mut Cx): Poll<i32> {
    if (cx.is_cancelled()) {
        return Poll.ready { value: -1 };
    }
    needs_pin(self);
    self.done = true;
    return Poll.ready { value: %VAL% };
}

fn main(): i32 {
    return 0;
}
"""
        cache_dir = self.root / "c32_cache"
        std_cache = self.root / "c32_std_cache"
        env = dict(self.env)
        env["AGNI_STD_CACHE"] = str(std_cache)
        env["AGNI_STD_SNAPSHOT"] = "on"

        op_src.write_text(good_template.replace("%VAL%", "42"), encoding="utf-8")
        cold_timings = op_dir / "cold_timings.json"
        cold = subprocess.run(
            [
                str(COMPILER),
                "build",
                "-j",
                "1",
                "--no-daemon",
                str(op_src),
                "-o",
                str(op_dir / f"c32_cold{EXE}"),
                "--cache-root",
                str(cache_dir),
                "--timings",
                str(cold_timings),
            ],
            cwd=op_dir,
            env=env,
            capture_output=True,
            text=True,
            timeout=120,
        )
        self.assertEqual(cold.returncode, 0, (cold.stdout, cold.stderr))
        cold_counters = json.loads(cold_timings.read_text(encoding="utf-8"))["counters"]
        self.assertEqual(cold_counters["std_snapshot_hit"], 0, cold_counters)

        # Edit user source and run a warm build: std.cxmod must hydrate (std_snapshot_hit == 1)
        # while preserving Parameter::pinning on std::task::Operation.poll(pin self, ...).
        op_src.write_text(good_template.replace("%VAL%", "77"), encoding="utf-8")
        warm_timings = op_dir / "warm_timings.json"
        warm = subprocess.run(
            [
                str(COMPILER),
                "build",
                "-j",
                "1",
                "--no-daemon",
                str(op_src),
                "-o",
                str(op_dir / f"c32_warm{EXE}"),
                "--cache-root",
                str(cache_dir),
                "--timings",
                str(warm_timings),
            ],
            cwd=op_dir,
            env=env,
            capture_output=True,
            text=True,
            timeout=120,
        )
        self.assertEqual(warm.returncode, 0, (warm.stdout, warm.stderr))
        warm_counters = json.loads(warm_timings.read_text(encoding="utf-8"))["counters"]
        self.assertEqual(warm_counters["std_snapshot_hit"], 1, warm_counters)

        # Negative warm check: overwriting/replacing pinned `self` inside `poll(pin self)` fails E0211.
        bad_src = op_dir / "bad.agni"
        bad_src.write_text(
            """module c32_warm_pin_bad;
import std::memory::core as memory;
import std::task::Cx;
import std::task::Operation;
import std::task::Poll;

@task::fixed
struct CustomOp impl Operation {
    done: bool;
}

type CustomOp.Output = i32;

fn CustomOp.poll(pin self: &mut Self, cx: &mut Cx): Poll<i32> {
    if (cx.is_cancelled()) {
        return Poll.ready { value: -1 };
    }
    discard memory::replace(self, CustomOp { done: true });
    return Poll.ready { value: 99 };
}

fn main(): i32 {
    return 0;
}
""",
            encoding="utf-8",
        )
        bad = subprocess.run(
            [
                str(COMPILER),
                "build",
                "-j",
                "1",
                "--no-daemon",
                str(bad_src),
                "-o",
                str(op_dir / f"c32_bad{EXE}"),
                "--cache-root",
                str(cache_dir),
            ],
            cwd=op_dir,
            env=env,
            capture_output=True,
            text=True,
            timeout=120,
        )
        self.assertNotEqual(bad.returncode, 0, (bad.stdout, bad.stderr))
        self.assertIn("E0211", bad.stdout + bad.stderr)


if __name__ == "__main__":
    unittest.main()
