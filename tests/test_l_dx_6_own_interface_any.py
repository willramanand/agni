"""Phase 4 L-DX.6 tests: `own I` owned interface objects and `std::any` (`Any` / `TransferAny`).

Covers:
  - Former E0901 (`own I`, `new T as own I`, `move x as own I`, heterogeneous containers, returns)
  - Shared/mutable dynamic method dispatch on `own I` & borrowing `&own I -> &I` / `&mut own I -> &mut I`
  - Single-drop verification across debug (`--debug=full`) and release (`--release`) for `own I`,
    `Any.downcast<T>()` (match & mismatch), `Any.try_downcast<T>()`, ZSTs, and `TransferAny` over threads
  - Compile-fail rejections: non-`Transfer` handoffs (`own I`, `Any`, `TransferAny.new<NonTransfer>`),
    `linear` / borrowed payloads, immutable `&mut Self` calls, deref `*own I`, and missing `move` (`E0205`)
"""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def _default_compiler() -> Path:
    exe = "agnic.exe" if os.name == "nt" else "agnic"
    if build_dir := os.environ.get("CRUX_BUILD_DIR"):
        return (Path(build_dir) / exe).resolve()
    for build_dir in ("build-release", "build", "build-debug"):
        candidate = ROOT / build_dir / exe
        if candidate.is_file():
            return candidate.resolve()
    return (ROOT / "build-release" / exe).resolve()


COMPILER = _default_compiler()


class LDx6OwnInterfaceAnyTests(unittest.TestCase):
    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory(prefix="ldx6-")
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.env = dict(
            os.environ,
            AGNI_DAEMON="off",
            AGNI_STD_CACHE="off",
            AGNI_COLOR="never",
        )

    def _invoke(self, *args: str) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [str(COMPILER), *args],
            cwd=self.root,
            env=self.env,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=120,
        )

    def _build_and_run(
        self, name: str, source: str, *build_flags: str, expected_exit: int = 0
    ) -> subprocess.CompletedProcess[str]:
        src = self.root / f"{name}.agni"
        exe = self.root / f"{name}{'.exe' if os.name == 'nt' else ''}"
        src.write_text(source, encoding="utf-8")
        res = self._invoke(
            "build",
            str(src),
            "-o",
            str(exe),
            "--cache-root",
            str(self.root / f"{name}-cache"),
            *build_flags,
        )
        self.assertEqual(res.returncode, 0, (name, build_flags, res.stdout, res.stderr))
        run = subprocess.run(
            [str(exe)],
            cwd=self.root,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=60,
        )
        self.assertEqual(run.returncode, expected_exit, (name, build_flags, run.stdout, run.stderr))
        return run

    def _check_reject(
        self, name: str, source: str, expected_codes: tuple[str, ...]
    ) -> list[str]:
        src = self.root / f"{name}.agni"
        src.write_text(source, encoding="utf-8")
        res = self._invoke(
            "check",
            str(src),
            "--format",
            "json",
            "--cache-root",
            str(self.root / f"{name}-cache"),
        )
        self.assertNotEqual(res.returncode, 0, (name, res.stdout, res.stderr))
        report = json.loads(res.stdout)
        codes = [d["code"] for d in report["diagnostics"] if d["severity"] == "error"]
        self.assertTrue(
            any(c in expected_codes for c in codes),
            (name, expected_codes, codes, report),
        )
        return codes

    def test_own_interface_dispatch_collections_and_returns(self) -> None:
        source = """module main;
import std::collection::ArrayList;

interface Counter {
    fn read(self: &Self): i32;
    fn add(self: &mut Self, delta: i32);
}

interface Marker {}

struct Step impl Counter, Marker {
    val: i32;
}
fn Step.read(self: &Self): i32 {
    return self.val;
}
fn Step.add(self: &mut Self, delta: i32) {
    self.val += delta;
}

struct DoubleStep impl Counter {
    val: i32;
}
fn DoubleStep.read(self: &Self): i32 {
    return self.val;
}
fn DoubleStep.add(self: &mut Self, delta: i32) {
    self.val += delta * 2;
}

struct Boxed<T: Counter + Owned> impl Counter {
    inner: T;
}
fn Boxed.read(self: &Self): i32 {
    return self.inner.read();
}
fn Boxed.add(self: &mut Self, delta: i32) {
    self.inner.add(delta);
}

fn read_borrowed(c: &Counter): i32 {
    return c.read();
}

fn bump_borrowed(c: &mut Counter, n: i32) {
    c.add(n);
}

fn make_step(seed: i32): own Counter {
    let s = new Step { val: seed };
    return s; // L-DX.2 implicit move + own Step -> own Counter coercion
}

fn make_boxed<T: Counter + Owned>(v: T): own Counter {
    return new Boxed<T> { inner: move v } as own Counter;
}

fn main(): i32 {
    // Former E0901 sites: `new T as own I`, empty marker interface, heterogeneous list.
    var direct = new Step { val: 10 } as own Counter;
    direct.add(5);
    if (direct.read() != 15) {
        return 1;
    }
    if (read_borrowed(&direct) != 15) {
        return 2;
    }
    bump_borrowed(&mut direct, 3);
    if (direct.read() != 18) {
        return 3;
    }

    let marker: own Marker = new Step { val: 1 } as own Marker;
    discard &marker;

    var list = ArrayList<own Counter>.new();
    list.push(move direct);
    list.push(new DoubleStep { val: 4 } as own Counter);
    list.push(make_step(7));
    list.push(make_boxed<Step>(Step { val: 20 }));

    var total: i32 = 0;
    for (var i: usize = 0; i < list.len(); i += 1) {
        list[i].add(2);
        total += list[i].read();
    }
    // direct: 18+2=20, DoubleStep: 4+4=8, make_step: 7+2=9, Boxed<Step>: 20+2=22 => 59
    if (total != 59) {
        return 4;
    }
    return 0;
}
"""
        for mode, flags in (("debug", ("--debug=full",)), ("release", ("--release",))):
            with self.subTest(mode=mode):
                self._build_and_run(f"own_iface_{mode}", source, *flags, expected_exit=0)

    def test_single_drop_own_interface_and_any_debug_and_release(self) -> None:
        source = """module main;
import std::any::Any;
import std::any::TransferAny;
import std::atomic::Atomic;
import std::atomic::MemoryOrder;
import std::collection::ArrayList;
import std::string::String;
import std::sync::mpsc;
import std::thread;

interface Named {
    fn tag(self: &Self): i32;
}

struct Tracked impl Named {
    tag_val: i32;
    drops: i32*;
}
Tracked impl not Copy;

fn Tracked.tag(self: &Self): i32 {
    return self.tag_val;
}

drop fn Tracked(self: &mut Tracked) {
    unsafe {
        let cur = self.drops.read();
        self.drops.write(cur + 1);
    }
}

struct ZstTracked {
    marker: u8[0];
}
ZstTracked impl not Copy;

static ZST_DROPS: Atomic<i32> = Atomic.new(0);

drop fn ZstTracked(self: &mut ZstTracked) {
    discard ZST_DROPS.fetch_add_wrapping(1);
}

struct SendTracked {
    val: i32;
    drops: const Atomic<i32>*;
}
SendTracked impl not Copy;
/// SAFETY(transfer): `drops` points to a process-lifetime static `Atomic<i32>`.
SendTracked impl unsafe Transfer;

drop fn SendTracked(self: &mut SendTracked) {
    unsafe {
        let p = self.drops;
        discard (*p).fetch_add_wrapping(1);
    }
}

static THREAD_DROPS: Atomic<i32> = Atomic.new(0);

fn main(): i32 {
    var drops: i32 = 0;

    // 1. Direct `own Named` drop on scope exit => 1 drop.
    {
        let obj: own Named = new Tracked { tag_val: 11, drops: &raw mut drops } as own Named;
        if (obj.tag() != 11) {
            return 1;
        }
    }
    if (drops != 1) {
        return 2;
    }

    // 2. Heterogeneous `ArrayList<own Named>` + `move` => exact 1 drop per element.
    {
        var items = ArrayList<own Named>.new();
        let a = new Tracked { tag_val: 22, drops: &raw mut drops } as own Named;
        items.push(move a);
        items.push(new Tracked { tag_val: 33, drops: &raw mut drops } as own Named);
        if (drops != 1) {
            return 3;
        }
    }
    if (drops != 3) {
        return 4;
    }

    // 3. `Any` dropped without downcast => 1 drop.
    {
        let boxed = Any.new(Tracked { tag_val: 44, drops: &raw mut drops });
        if (!boxed.is<Tracked>() || boxed.is<i32>()) {
            return 5;
        }
        if (drops != 3) {
            return 6;
        }
    }
    if (drops != 4) {
        return 7;
    }

    // 4. `Any` successful downcast<Tracked>() + downcast_ref / downcast_mut => exact 1 drop after caller drops value.
    {
        var a = Any.new(Tracked { tag_val: 50, drops: &raw mut drops });
        if let r = a.downcast_ref<Tracked>() {
            if (r.tag_val != 50) {
                return 8;
            }
        } else {
            return 9;
        }
        if let m = a.downcast_mut<Tracked>() {
            m.tag_val = 55;
        } else {
            return 10;
        }
        if (drops != 4) {
            return 11;
        }
        let recovered = (move a).downcast<Tracked>();
        if (drops != 4) {
            return 12;
        }
        if let val = move recovered {
            if (val.tag_val != 55) {
                return 13;
            }
        } else {
            return 14;
        }
        // `recovered` dropped at end of `if let val = ...`? Let's check after scope exits.
    }
    if (drops != 5) {
        return 15;
    }

    // 5. `Any` FAILED downcast<i32>() => payload drops ONCE immediately.
    {
        let a = Any.new(Tracked { tag_val: 66, drops: &raw mut drops });
        let wrong = (move a).downcast<i32>();
        if (wrong != null) {
            return 16;
        }
        if (drops != 6) {
            return 17;
        }
    }
    if (drops != 6) {
        return 18;
    }

    // 6. `Any.try_downcast<Wrong>()` preserves payload untouched (0 drops), drops once when `err(a)` drops.
    {
        let a = Any.new(Tracked { tag_val: 77, drops: &raw mut drops });
        match (move a).try_downcast<i32>() {
            ok(_n) => { return 19; }
            err(back) => {
                if (drops != 6) {
                    return 20;
                }
                match (move back).try_downcast<Tracked>() {
                    ok(v) => {
                        if (v.tag_val != 77 || drops != 6) {
                            return 21;
                        }
                    }
                    err(_missing) => { return 22; }
                }
            }
        }
    }
    if (drops != 7) {
        return 23;
    }

    // 7. Owned String + ZST drop tracking in `Any`.
    {
        let s_any = Any.new(String.from("agni-any"));
        let s_got = (move s_any).downcast<String>();
        if let s = move s_got {
            if (s.len() != 8) {
                return 24;
            }
        } else {
            return 25;
        }
    }
    {
        let z_ok = Any.new(ZstTracked { marker: [] });
        if ((move z_ok).downcast<ZstTracked>() == null) {
            return 26;
        }
        let z_bad = Any.new(ZstTracked { marker: [] });
        if ((move z_bad).downcast<i32>() != null) {
            return 27;
        }
    }
    if (ZST_DROPS.load() != 2) {
        return 28;
    }

    // 8. `TransferAny` over `thread::start` + `mpsc::channel`, single drop on receiver.
    let pair = mpsc::channel<TransferAny>(4);
    let tx = move pair.sender;
    let rx = move pair.receiver;
    let handle = thread::start(fn [move tx](): i32 {
        let msg = TransferAny.new(SendTracked { val: 99, drops: &raw THREAD_DROPS });
        discard tx.send(move msg);
        return 0;
    });
    if let received = rx.recv() {
        if (THREAD_DROPS.load() != 0) {
            return 29;
        }
        if let unpacked = (move received).downcast<SendTracked>() {
            if (unpacked.val != 99) {
                return 30;
            }
        } else {
            return 31;
        }
    } else {
        return 32;
    }
    if ((move handle).join() != 0) {
        return 33;
    }
    if (THREAD_DROPS.load() != 1) {
        return 34;
    }

    return 0;
}
"""
        for mode, flags in (("debug", ("--debug=full",)), ("release", ("--release",))):
            with self.subTest(mode=mode):
                self._build_and_run(f"single_drop_{mode}", source, *flags, expected_exit=0)

    def test_negative_safety_transfer_and_linearity(self) -> None:
        # 1. Default `own I` is `!Transfer`: handing across `thread::start` or `mpsc::channel` fails E0863.
        self._check_reject(
            "reject_own_iface_thread_handoff",
            """module main;
import std::thread;

interface Work {
    fn run(self: &Self): i32;
}
struct Job impl Work {
    v: i32;
}
fn Job.run(self: &Self): i32 {
    return self.v;
}
fn main(): i32 {
    let w: own Work = new Job { v: 1 } as own Work;
    let h = thread::start(fn [move w](): i32 {
        return w.run();
    });
    return h.join().unwrap_or(0);
}
""",
            ("E0863",),
        )
        self._check_reject(
            "reject_own_iface_channel_handoff",
            """module main;
import std::sync::mpsc;
import std::thread;

interface Work {
    fn run(self: &Self): i32;
}
struct Job impl Work {
    v: i32;
}
fn Job.run(self: &Self): i32 {
    return self.v;
}
fn main(): i32 {
    let ch = mpsc::channel<own Work>(4);
    let tx = ch.sender;
    let h = thread::start(fn [move tx](): i32 {
        discard tx.send(new Job { v: 1 } as own Work);
        return 0;
    });
    discard move ch.receiver;
    return h.join().unwrap_or(0);
}
""",
            ("E0863",),
        )

        # 2. `Any` is `!Transfer`: handing across `thread::start` fails E0863.
        self._check_reject(
            "reject_any_thread_handoff",
            """module main;
import std::any::Any;
import std::thread;

fn main(): i32 {
    let a = Any.new(42);
    let h = thread::start(fn [move a](): i32 {
        return (move a).downcast<i32>() ?? 0;
    });
    return h.join().unwrap_or(0);
}
""",
            ("E0863",),
        )

        # 3. `TransferAny.new` rejects non-`Transfer` payloads (`Shared<i32>` / `impl not Transfer`).
        self._check_reject(
            "reject_transfer_any_non_transfer",
            """module main;
import std::any::TransferAny;
import std::shared::Shared;

fn main(): i32 {
    let ta = TransferAny.new(Shared<i32>.new(5));
    discard move ta;
    return 0;
}
""",
            ("E0863", "E0102"),
        )

        # 4. Linear payload rejected in both `new T as own I` and `Any.new(T)`.
        self._check_reject(
            "reject_linear_in_own_iface",
            """module main;

interface I {
    fn ping(self: &Self): i32;
}
linear struct Token impl I {
    v: i32;
}
fn Token.ping(self: &Self): i32 {
    return self.v;
}
fn main(): i32 {
    let x: own I = new Token { v: 1 } as own I;
    return x.ping();
}
""",
            ("E0208", "E0102", "E0206", "E0423"),
        )
        self._check_reject(
            "reject_linear_in_any",
            """module main;
import std::any::Any;

linear struct Token {
    v: i32;
}
fn main(): i32 {
    let a = Any.new(Token { v: 1 });
    discard move a;
    return 0;
}
""",
            ("E0126", "E0102", "E0206"),
        )

        # 5. Borrowed / ref-struct payload rejected in `Any.new` (`Owned`) and `own I`.
        self._check_reject(
            "reject_borrowed_in_any",
            """module main;
import std::any::Any;
import std::string::String;

fn main(): i32 {
    let s = String.from("hi");
    let a = Any.new(s.view());
    discard move a;
    return 0;
}
""",
            ("E0102", "E0207", "E0204"),
        )

        # 6. `own I` enforces non-Copy explicit `move`, use-after-move, immutable `&mut Self`, and no `*own I`.
        self._check_reject(
            "reject_missing_move_into_own_iface",
            """module main;

interface I {
    fn get(self: &Self): i32;
}
struct S impl I {
    v: i32;
}
fn S.get(self: &Self): i32 {
    return self.v;
}
fn main(): i32 {
    let s = new S { v: 1 };
    let x: own I = s;
    return x.get();
}
""",
            ("E0205",),
        )
        self._check_reject(
            "reject_use_after_move_own_iface",
            """module main;

interface I {
    fn get(self: &Self): i32;
}
struct S impl I {
    v: i32;
}
fn S.get(self: &Self): i32 {
    return self.v;
}
fn main(): i32 {
    let a: own I = new S { v: 1 } as own I;
    let b: own I = move a;
    return a.get() + b.get();
}
""",
            ("E0201",),
        )
        self._check_reject(
            "reject_mut_method_on_immutable_own_iface",
            """module main;

interface I {
    fn bump(self: &mut Self);
}
struct S impl I {
    v: i32;
}
fn S.bump(self: &mut Self) {
    self.v += 1;
}
fn main(): i32 {
    let a: own I = new S { v: 1 } as own I;
    a.bump();
    return 0;
}
""",
            ("E0102", "E0104"),
        )
        self._check_reject(
            "reject_deref_own_iface",
            """module main;

interface I {
    fn get(self: &Self): i32;
}
struct S impl I {
    v: i32;
}
fn S.get(self: &Self): i32 {
    return self.v;
}
fn main(): i32 {
    let a: own I = new S { v: 1 } as own I;
    discard *a;
    return 0;
}
""",
            ("E0102",),
        )
        self._check_reject(
            "reject_non_object_safe_own_iface",
            """module main;

interface Bad {
    fn clone_self(self: &Self): Self;
}
struct S impl Bad {
    v: i32;
}
fn S.clone_self(self: &Self): Self {
    return S { v: self.v };
}
fn main(): i32 {
    let a: own Bad = new S { v: 1 } as own Bad;
    let _b = a.clone_self();
    return 0;
}
""",
            ("E0421",),
        )


if __name__ == "__main__":
    if len(sys.argv) > 1 and Path(sys.argv[1]).is_file():
        COMPILER = Path(sys.argv.pop(1)).resolve(strict=True)
    unittest.main(verbosity=2)
