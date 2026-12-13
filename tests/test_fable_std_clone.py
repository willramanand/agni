"""Fable Stdlib Batch 2 (P0-6) regression tests: std::ops::Clone & member-wise derive."""

import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
REPO = HERE.parent
EXE = ".exe" if os.name == "nt" else ""


def _resolve_compiler() -> Path:
    if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
        arg = Path(sys.argv[1])
        if arg.is_file():
            sys.argv.pop(1)
            return arg.resolve()
    for key in ("CLYNX_COMPILER", "CRUX_BIN"):
        if raw := os.environ.get(key, "").strip():
            cand = Path(raw).expanduser().resolve()
            if cand.is_file():
                return cand
    for rel in (
        REPO / "build-release" / f"clynxc{EXE}",
        REPO / "build" / f"clynxc{EXE}",
        REPO / "build-debug" / f"clynxc{EXE}",
    ):
        if rel.is_file():
            return rel.resolve()
    raise RuntimeError("clynxc binary not found")


CLYNXC = _resolve_compiler()


def run_clynxc(args: list[str], cwd: Path) -> subprocess.CompletedProcess[str]:
    env = dict(os.environ)
    env["CLYNX_STDLIB_DIR"] = str(REPO / "stdlib")
    env["CLYNX_STD_CACHE"] = "off"
    env.pop("CLYNX_DAEMON", None)
    return subprocess.run(
        [str(CLYNXC), *args],
        cwd=cwd,
        env=env,
        capture_output=True,
        text=True,
        timeout=120,
        check=False,
    )


def build_and_run_cx(source: str, tmpdir: Path, name: str, mode: str) -> int:
    src = tmpdir / f"{name}_{mode}.cx"
    exe = tmpdir / f"{name}_{mode}{EXE}"
    src.write_text(source, encoding="utf-8")
    args = ["build", str(src), "-o", str(exe), "--cache-root", str(tmpdir / "cache")]
    if mode == "release":
        args.append("--release")
    res = run_clynxc(args, tmpdir)
    if res.returncode != 0:
        raise AssertionError(f"clynxc {mode} build failed for {name}:\n{res.stdout}\n{res.stderr}")
    run = subprocess.run(
        [str(exe)],
        cwd=tmpdir,
        capture_output=True,
        text=True,
        timeout=30,
        check=False,
    )
    if run.returncode != 0:
        raise AssertionError(
            f"{name} ({mode}) exited {run.returncode}:\nstdout={run.stdout}\nstderr={run.stderr}"
        )
    return run.returncode


class FableStdCloneTests(unittest.TestCase):
    def run_both_modes(self, source: str, name: str) -> None:
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                with tempfile.TemporaryDirectory() as tmp:
                    self.assertEqual(build_and_run_cx(source, Path(tmp), name, mode), 0)

    def test_01_derived_struct_and_containers_clone(self) -> None:
        """Member-wise derived struct Clone, generic dup<T: Clone>, String/Option/Result/ArrayList/Map/OrderedMap/Set."""
        code = r'''module main;

import std::collection::ArrayList;
import std::collection::Map;
import std::collection::OrderedMap;
import std::collection::Set;
import std::ops::Clone;
import std::ops::Eq;
import std::option;
import std::result;
import std::string::String;

pub struct UserProfile impl Clone {
    pub id: u64;
    pub active: bool;
    pub name: String;
    pub tags: ArrayList<String>;
    pub note: String?;
}

fn dup<T: Clone>(v: &T): T {
    return v.clone();
}

fn main(): i32 {
    // 1. String + ArrayList<String> deep clone (independent mutation).
    var tags = ArrayList<String>.new();
    tags.push(String.from("alpha"));
    tags.push(String.from("beta"));
    let p1 = UserProfile {
        id: 42,
        active: true,
        name: String.from("ada"),
        tags: move tags,
        note: String.from("hi"),
    };
    var p2 = dup(&p1);
    if (p1.id != p2.id || p1.active != p2.active || p1.name != p2.name || p1.tags != p2.tags) { return 1; }
    let n1 = if let s = &p1.note { s.view() } else { "" };
    let n2 = if let s = &p2.note { s.view() } else { "" };
    if (n1 != n2 || n1 != "hi") { return 1; }
    p2.name.push_str("-v2");
    p2.tags[0].push_str("-mut");
    if (p1.name != "ada" || p1.tags[0] != "alpha") { return 2; }
    if (p2.name != "ada-v2" || p2.tags[0] != "alpha-mut") { return 3; }

    // 2. Option<String> + Result<String, String> clone (some, null, ok, err).
    let o1: String? = String.from("present");
    let o2 = dup(&o1);
    let ov1 = if let s = &o1 { s.view() } else { "" };
    let ov2 = if let s = &o2 { s.view() } else { "" };
    if (ov1 != "present" || ov2 != "present") { return 4; }
    let o_none: String? = null;
    let o_none2 = dup(&o_none);
    if (o_none2 != null) { return 5; }

    let r_ok: Result<String, i32> = ok(String.from("yay"));
    let r_ok2 = dup(&r_ok);
    discard move r_ok;
    let r_ok_v = if let s = (move r_ok2).ok() { move s } else { String.new() };
    if (r_ok_v != "yay") { return 6; }
    let r_err: Result<i32, String> = err(String.from("nay"));
    let r_err2 = dup(&r_err);
    discard move r_err;
    let r_err_v = if let s = (move r_err2).err() { move s } else { String.new() };
    if (r_err_v != "nay") { return 7; }

    // 3. Map<String, ArrayList<String>>.clone deep isolation.
    var m1: Map<String, ArrayList<String>> = Map.new();
    var v1 = ArrayList<String>.new();
    v1.push(String.from("x"));
    discard m1.insert(String.from("k1"), move v1);
    var m2 = dup(&m1);
    if let slot = m2.get_mut_str("k1") {
        slot.push(String.from("y"));
    } else {
        return 8;
    }
    let l1 = if let v = m1.get_str("k1") { v.len() } else { 0 };
    let l2 = if let v = m2.get_str("k1") { v.len() } else { 0 };
    if (l1 != 1 || l2 != 2) { return 9; }

    // 4. OrderedMap<String, i32> & Set<String> clone.
    var om1: OrderedMap<String, i32> = OrderedMap.new();
    discard om1.insert(String.from("b"), 2);
    discard om1.insert(String.from("a"), 1);
    var om2 = om1.clone();
    discard om2.insert(String.from("c"), 3);
    let k_a = String.from("a");
    if (om1.len() != 2 || om2.len() != 3 || *(om2.get(&k_a) ?? &0) != 1) { return 10; }

    var s1: Set<String> = Set.new();
    discard s1.insert(String.from("one"));
    var s2 = s1.clone();
    discard s2.insert(String.from("two"));
    let k_one = String.from("one");
    if (s1.len() != 1 || s2.len() != 2 || !s2.contains(&k_one)) { return 11; }

    var sa: Set<String> = Set.new();
    discard sa.insert(String.from("a"));
    discard sa.insert(String.from("b"));
    var sb: Set<String> = Set.new();
    discard sb.insert(String.from("b"));
    discard sb.insert(String.from("c"));
    let su = sa.union_set(&sb);
    let si = sa.intersection_set(&sb);
    let sd = sa.difference_set(&sb);
    let ka = String.from("a");
    let kb = String.from("b");
    let kc = String.from("c");
    if (su.len() != 3 || !su.contains(&ka) || !su.contains(&kb) || !su.contains(&kc)) { return 13; }
    if (si.len() != 1 || !si.contains(&kb) || si.contains(&ka)) { return 14; }
    if (sd.len() != 1 || !sd.contains(&ka) || sd.contains(&kb)) { return 15; }

    // 5. Primitives work in generic callers.
    let num: i64 = 99;
    let ch = 'z';
    if (dup(&num) != 99 || dup(&ch) != 'z') { return 12; }

    return 0;
}
'''
        self.run_both_modes(code, "p0_6_clone")

    def test_02_existing_clone_compat_and_private_field_safety(self) -> None:
        """Existing .clone() on Shared/Context/AllocRef works without ambiguity; hidden fields reject cleanly."""
        code = r'''module main;

import std::memory::alloc_ref::AllocRef;
import std::ops::Clone;
import std::shared::Shared;
import std::string::String;
import std::sync::arc::AtomicShared;

fn main(): i32 {
    let sh = Shared.new(String.from("shared"));
    let sh2 = sh.clone();
    if (*sh.get() != "shared" || *sh2.get() != "shared") { return 1; }

    let ash = AtomicShared.new(123);
    let ash2 = ash.clone();
    if (*ash.get() != 123 || *ash2.get() != 123) { return 2; }

    let al = AllocRef.heap();
    let _al2 = al.clone();
    return 0;
}
'''
        self.run_both_modes(code, "p0_6_existing_clone_compat")

        bad_hidden = r'''module main;
import std::ops::Clone;
import std::string::String;

struct Hidden impl Clone {
    secret: String;
    pub ok_field: i32;
}

fn main() {
    let h = Hidden { secret: String.from("x"), ok_field: 1 };
    let _c = h.clone();
}
'''
        bad_enum = r'''module main;
import std::ops::Clone;

enum BadEnum impl Clone {
    a,
    b,
}

fn main() {
    let e = BadEnum.a;
    let _c = e.clone();
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            tdir = Path(tmp)
            for fname, bad in (("bad_hidden.cx", bad_hidden), ("bad_enum.cx", bad_enum)):
                with self.subTest(neg=fname):
                    p = tdir / fname
                    p.write_text(bad, encoding="utf-8")
                    res = run_clynxc(["check", str(p)], tdir)
                    self.assertNotEqual(res.returncode, 0, f"{fname} unexpectedly compiled")


if __name__ == "__main__":
    unittest.main()
