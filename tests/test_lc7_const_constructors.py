"""Tests for LC7 generic const fn constructors across Atomic, InteriorMut, Uninit, Cell, Mutex, Condvar, Once, MainThread."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

TESTS = Path(__file__).resolve().parent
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


AGNI_EXE = find_bin(
    "agni",
    sys.argv.pop(1) if len(sys.argv) > 1 and not sys.argv[1].startswith("-") else None,
)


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


if __name__ == "__main__":
    unittest.main()
