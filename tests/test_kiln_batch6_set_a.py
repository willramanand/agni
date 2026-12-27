"""Regression tests for Kiln Batch 6 Change Set A (07A, 09A-C, 12A-C, 13A-C, 17A-D, 18A-B, Batch 5 controls)."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
EXE = ".exe" if os.name == "nt" else ""


def _default_compiler() -> Path:
    exe = f"agni{EXE}"
    for build_dir in ("build-release", "build", "build-debug"):
        candidate = ROOT / build_dir / exe
        if candidate.is_file():
            return candidate.resolve()
    return (ROOT / "build-release" / exe).resolve()


if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
    COMPILER = Path(sys.argv.pop(1)).resolve()
else:
    COMPILER = _default_compiler()


def _apply_edits(path: Path, edits: list[dict]) -> str:
    raw = path.read_bytes()
    for edit in sorted(edits, key=lambda e: (e["start_byte"], e["end_byte"]), reverse=True):
        start = edit["start_byte"]
        end = edit["end_byte"]
        raw = raw[:start] + edit["replacement"].encode("utf-8") + raw[end:]
    return raw.decode("utf-8")


class KilnBatch6SetATests(unittest.TestCase):
    def setUp(self) -> None:
        td = tempfile.TemporaryDirectory(prefix="kiln-batch6-set-a-")
        self.addCleanup(td.cleanup)
        self.tmp = Path(td.name)
        self.env = dict(
            os.environ,
            AGNI_DAEMON="off",
            AGNI_STD_CACHE=str(self.tmp / "std-cache"),
            AGNI_COLOR="never",
        )

    def _write(self, rel: str, code: str) -> Path:
        path = self.tmp / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(code, encoding="utf-8")
        return path

    def _run(self, args: list[str], cwd: Path | None = None) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [str(COMPILER), *args],
            cwd=cwd or self.tmp,
            env=self.env,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=120,
        )

    def _check_json(self, src: Path, *extra: str) -> tuple[subprocess.CompletedProcess[str], dict]:
        res = self._run(["check", str(src), "--format", "json", *extra])
        data = json.loads(res.stdout) if res.stdout.strip().startswith("{") else {}
        return res, data

    def _build_and_run(self, src: Path, expect_exit: int = 0) -> subprocess.CompletedProcess[str]:
        exe = self.tmp / f"{src.stem}{EXE}"
        build = self._run(["build", str(src), "-o", str(exe), "--cache-root", str(self.tmp / "cache")])
        self.assertEqual(build.returncode, 0, msg=f"build failed:\n{build.stdout}\n{build.stderr}")
        run = subprocess.run(
            [str(exe)],
            cwd=self.tmp,
            env=self.env,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=60,
        )
        self.assertEqual(run.returncode, expect_exit, msg=f"run exit={run.returncode}:\n{run.stdout}\n{run.stderr}")
        return run

    # --- 07A: Optional borrowed views / null defaults ---

    def test_07a_optional_borrowed_views_positive_and_cross_module(self) -> None:
        self._write(
            "texmod.agni",
            """module texmod;
pub ref struct Texels: Copy {
    pub bytes: Slice<u8>;
}
pub ref struct Maps {
    pub color: Texels? = null;
    pub raw: Slice<u8>? = null;
}
pub fn tex_len(t: Texels? = null): usize {
    if let v = t { return v.bytes.len(); }
    return 0;
}
pub fn slice_len(s: Slice<u8>? = null): usize {
    if let v = s { return v.len(); }
    return 0;
}
pub fn explicit_only(s: Slice<u8>?): usize {
    if let v = s { return v.len(); }
    return 0;
}
""",
        )
        src = self._write(
            "opt_view_main.agni",
            """module main;
import texmod::{Texels, Maps, tex_len, slice_len, explicit_only};

ref struct LocalMaps {
    color: Texels? = null;
    raw: Slice<u8>? = null;
}

fn local_tex(t: Texels? = null): usize {
    if let v = t { return v.bytes.len(); }
    return 0;
}

fn local_slice(s: Slice<u8>? = null): usize {
    if let v = s { return v.len(); }
    return 0;
}

fn main(): i32 {
    if (explicit_only(null) != 0) { return 1; }
    if (local_tex() != 0) { return 2; }
    if (local_slice() != 0) { return 3; }
    if (tex_len() != 0) { return 4; }
    if (slice_len() != 0) { return 5; }
    let data: u8[3] = [1, 2, 3];
    let t = Texels { bytes: &data };
    if (local_tex(t) != 3) { return 6; }
    if (local_slice(&data) != 3) { return 7; }
    if (tex_len(t) != 3) { return 8; }
    if (slice_len(&data) != 3) { return 9; }
    if (tex_len(null) != 0) { return 10; }
    if (slice_len(null) != 0) { return 11; }
    let omitted = Maps { .. };
    let explicit = Maps { color: null, raw: null };
    if (omitted.color != null || omitted.raw != null) { return 12; }
    if (explicit.color != null || explicit.raw != null) { return 13; }
    var lm = LocalMaps { .. };
    if (lm.color != null || lm.raw != null) { return 14; }
    lm.color = t;
    lm.raw = &data;
    if let c = lm.color {
        if (c.bytes.len() != 3) { return 15; }
    } else {
        return 16;
    }
    return 0;
}
""",
        )
        self._build_and_run(src)

        unused_src = self._write(
            "opt_view_unused.agni",
            """module main;
ref struct Texels { bytes: Slice<u8>; }
ref struct UnusedMaps { color: Texels? = null; raw: Slice<u8>? = null; }
fn helper(s: Slice<u8>? = null): usize {
    if let v = s { return v.len(); }
    return 0;
}
fn main(): i32 {
    let data: u8[2] = [9, 8];
    return if (helper(&data) == 2) { 0 } else { 1 };
}
""",
        )
        self._build_and_run(unused_src)

    def test_07a_owner_invalidation_and_negatives(self) -> None:
        inval = self._write(
            "opt_view_inval.agni",
            """module main;
import std::collection::ArrayList;

fn main(): i32 {
    var owner = ArrayList<u8>::new();
    owner.push(1);
    var view: Slice<u8>? = owner.as_slice();
    owner.push(2);
    if let v = view {
        return v.len() as i32;
    }
    return 0;
}
""",
        )
        res, _ = self._check_json(inval)
        self.assertNotEqual(res.returncode, 0, msg="owner mutation while optional view live must be rejected")

        non_opt = self._write(
            "opt_view_non_opt.agni",
            """module main;
fn f(s: Slice<u8>): usize { return s.len(); }
fn main(): usize { return f(null); }
""",
        )
        res2, _ = self._check_json(non_opt)
        self.assertNotEqual(res2.returncode, 0)

        global_ref = self._write(
            "opt_view_global.agni",
            """module main;
static BAD: Slice<u8> = null;
fn main(): i32 { return BAD.len() as i32; }
""",
        )
        res3, _ = self._check_json(global_ref)
        self.assertNotEqual(res3.returncode, 0)

    # --- 09A-C: Empty slice literal diagnostics and machine-applicable fixes ---

    def test_09a_empty_slice_machine_applicable_fixes(self) -> None:
        cases = [
            (
                "ret_plain",
                "module main;\nimport std::slice;\nfn f(): Slice<u32> { return []; }\nfn main(): usize { return f().len(); }\n",
            ),
            (
                "ret_borrow",
                "module main;\nimport std::slice;\nfn f(): Slice<u32> { return &[]; }\nfn main(): usize { return f().len(); }\n",
            ),
            (
                "call_arg_plain",
                "module main;\nimport std::slice;\nfn take(s: Slice<u32>): usize { return s.len(); }\nfn main(): usize { return take([]); }\n",
            ),
            (
                "call_arg_borrow",
                "module main;\nimport std::slice;\nfn take(s: Slice<u32>): usize { return s.len(); }\nfn main(): usize { return take(&[]); }\n",
            ),
            (
                "type_alias",
                "module main;\nimport std::slice;\ntype U32s = Slice<u32>;\nfn take(s: U32s): usize { return s.len(); }\nfn main(): usize { return take(&[]); }\n",
            ),
            (
                "struct_field",
                "module main;\nimport std::slice;\nref struct Bag { items: Slice<u32>; }\nfn main(): usize { let b = Bag { items: &[] }; return b.items.len(); }\n",
            ),
            (
                "nested_call",
                "module main;\nimport std::slice;\nfn inner(s: Slice<u32>): usize { return s.len(); }\nfn outer(n: usize): usize { return n; }\nfn main(): usize { return outer(inner(&[])); }\n",
            ),
        ]
        for name, code in cases:
            with self.subTest(case=name):
                src = self._write(f"s09_{name}.agni", code)
                res, data = self._check_json(src)
                self.assertNotEqual(res.returncode, 0, msg=f"{name} should fail check")
                e0102 = [d for d in data.get("diagnostics", []) if d.get("code") == "E0102"]
                self.assertEqual(len(e0102), 1, msg=f"{name} expected single E0102, got: {data}")
                fixes = e0102[0].get("fixes", [])
                self.assertTrue(fixes, msg=f"{name} expected fix: {e0102[0]}")
                self.assertEqual(fixes[0].get("applicability"), "machine_applicable", msg=fixes[0])
                edits = fixes[0].get("edits", [])
                self.assertTrue(edits, msg=fixes[0])
                self.assertEqual(edits[0].get("replacement"), "slice::empty()", msg=edits[0])
                fixed_code = _apply_edits(src, edits)
                self.assertNotIn("&slice::empty()", fixed_code, msg=fixed_code)
                fixed_path = self._write(f"s09_{name}_fixed.agni", fixed_code)
                check_fixed, data_fixed = self._check_json(fixed_path)
                self.assertEqual(check_fixed.returncode, 0, msg=f"{name} fixed failed:\n{fixed_code}\n{data_fixed}")

    def test_09b_c_no_invalid_fix_and_fixed_zero_array(self) -> None:
        no_import = self._write(
            "s09_no_import.agni",
            "module main;\nfn f(): Slice<u32> { return &[]; }\nfn main(): usize { return f().len(); }\n",
        )
        res, data = self._check_json(no_import)
        self.assertNotEqual(res.returncode, 0)
        for d in data.get("diagnostics", []):
            self.assertFalse(d.get("fixes"), msg=f"missing std::slice must not emit invalid fix: {d}")

        shadowed = self._write(
            "s09_shadowed.agni",
            """module main;
import std::slice;
fn f(slice: i32): Slice<u32> {
    discard slice;
    return &[];
}
fn main(): usize { return f(1).len(); }
""",
        )
        res2, data2 = self._check_json(shadowed)
        self.assertNotEqual(res2.returncode, 0)
        for d in data2.get("diagnostics", []):
            self.assertFalse(d.get("fixes"), msg=f"shadowed slice must not emit invalid fix: {d}")

        mut_slice = self._write(
            "s09_mut.agni",
            """module main;
import std::slice;
fn take_mut(s: SliceMut<u32>): usize { return s.len(); }
fn main(): usize { return take_mut(&mut []); }
""",
        )
        res3, data3 = self._check_json(mut_slice)
        self.assertNotEqual(res3.returncode, 0)
        combined = res3.stdout + res3.stderr
        self.assertIn("mut", combined.lower())
        for d in data3.get("diagnostics", []):
            for fix in d.get("fixes", []):
                for edit in fix.get("edits", []):
                    self.assertNotEqual(edit.get("replacement"), "slice::empty()", msg=d)

        zero_arr = self._write(
            "s09_zero_arr.agni",
            """module main;
fn main(): i32 {
    let a: u32[0] = [];
    discard a;
    return 0;
}
""",
        )
        self._build_and_run(zero_arr)

    # --- 12A-C: Parameter defaults ---

    def test_12a_c_named_const_defaults_and_rejections(self) -> None:
        self._write(
            "limits_mod.agni",
            """module limits_mod;
pub struct Limits: Copy {
    pub cap: i32;
}
pub const DEFAULT_LIMITS: Limits = Limits { cap: 7 };
pub fn read_cap(limits: Limits = DEFAULT_LIMITS): i32 {
    return limits.cap;
}
""",
        )
        pos = self._write(
            "s12_pos.agni",
            """module main;
import limits_mod::{Limits, DEFAULT_LIMITS, read_cap};

const LOCAL_DEFAULT: Limits = Limits { cap: 11 };

fn local_cap(limits: Limits = LOCAL_DEFAULT): i32 {
    return limits.cap;
}

fn call_fp(fp: fn(Limits): i32, l: Limits): i32 {
    return fp(l);
}

fn main(): i32 {
    if (read_cap() != 7) { return 1; }
    if (read_cap(Limits { cap: 3 }) != 3) { return 2; }
    if (local_cap() != 11) { return 3; }
    if (local_cap(DEFAULT_LIMITS) != 7) { return 4; }
    if (call_fp(read_cap, Limits { cap: 5 }) != 5) { return 5; }
    return 0;
}
""",
        )
        self._build_and_run(pos)

        bad_inline = self._write(
            "s12_inline.agni",
            """module main;
struct Limits { cap: i32 = 1; }
fn f(limits: Limits = {}): i32 { return limits.cap; }
fn main(): i32 { return f(); }
""",
        )
        res, data = self._check_json(bad_inline)
        self.assertNotEqual(res.returncode, 0)
        msg_all = res.stdout + res.stderr
        self.assertIn("E0003", msg_all)
        self.assertIn("const", msg_all.lower(), msg=f"expected named-const hint: {data}")

        bad_ctor = self._write(
            "s12_ctor.agni",
            """module main;
struct Limits { cap: i32; }
fn make(): Limits { return Limits { cap: 1 }; }
fn f(limits: Limits = make()): i32 { return limits.cap; }
fn main(): i32 { return f(); }
""",
        )
        res2, _ = self._check_json(bad_ctor)
        self.assertNotEqual(res2.returncode, 0)
        self.assertIn("E0003", res2.stdout + res2.stderr)

        bad_fp = self._write(
            "s12_fp_arity.agni",
            """module main;
fn f(x: i32 = 1): i32 { return x; }
fn call_zero(fp: fn(): i32): i32 { return fp(); }
fn main(): i32 { return call_zero(f); }
""",
        )
        res3, _ = self._check_json(bad_fp)
        self.assertNotEqual(res3.returncode, 0)

    # --- 13A-C: Interpolation reference deref diagnostics and fix-its ---

    def test_13a_deref_machine_applicable_fixes(self) -> None:
        cases = [
            (
                "u32_param",
                "module main;\nimport std::io;\nfn show(v: &u32) { discard io::println($\"{v}\"); }\nfn main() { let n: u32 = 42; show(&n); }\n",
                "42",
            ),
            (
                "f64_param",
                "module main;\nimport std::io;\nfn show(v: &f64) { discard io::println($\"{v}\"); }\nfn main() { let n: f64 = 2.5; show(&n); }\n",
                "2.5",
            ),
            (
                "u32_hex_param",
                "module main;\nimport std::io;\nfn show(v: &u32) { discard io::println($\"{v:x}\"); }\nfn main() { let n: u32 = 255; show(&n); }\n",
                "ff",
            ),
            (
                "u32_hex_loop",
                "module main;\nimport std::io;\nfn main() { let xs: u32[1] = [255]; for (item in &xs) { discard io::println($\"{item:x}\"); } }\n",
                "ff",
            ),
        ]
        for name, code, expected in cases:
            with self.subTest(case=name):
                src = self._write(f"s13_{name}.agni", code)
                res, data = self._check_json(src)
                self.assertNotEqual(res.returncode, 0, msg=f"{name} should fail check")
                e0102 = [d for d in data.get("diagnostics", []) if d.get("code") == "E0102"]
                self.assertTrue(e0102, msg=f"{name} expected E0102: {data}")
                fixes = e0102[0].get("fixes", [])
                self.assertTrue(fixes, msg=f"{name} expected fix: {e0102[0]}")
                self.assertEqual(fixes[0].get("applicability"), "machine_applicable", msg=fixes[0])
                edits = fixes[0].get("edits", [])
                self.assertTrue(edits and edits[0].get("replacement", "").startswith("*"), msg=edits)
                fixed_path = self._write(f"s13_{name}_fixed.agni", _apply_edits(src, edits))
                run = self._build_and_run(fixed_path)
                self.assertIn(expected, run.stdout)

    def test_13b_c_no_invalid_fixes_and_describe_i128_preserved(self) -> None:
        dbl_ref = self._write(
            "s13_dbl.agni",
            'module main;\nimport std::string::String;\nfn f(v: &&u32): String { return String::format($"{v}"); }\n',
        )
        res, data = self._check_json(dbl_ref)
        self.assertNotEqual(res.returncode, 0)
        for d in data.get("diagnostics", []):
            for fix in d.get("fixes", []):
                for edit in fix.get("edits", []):
                    rep = edit.get("replacement", "")
                    self.assertFalse(rep.startswith("*") and not rep.startswith("**"), msg=f"1-star fix on &&u32: {d}")

        f64_hex = self._write(
            "s13_f64_hex.agni",
            'module main;\nimport std::string::String;\nfn f(v: &f64): String { return String::format($"{v:x}"); }\n',
        )
        res2, data2 = self._check_json(f64_hex)
        self.assertNotEqual(res2.returncode, 0)
        for d in data2.get("diagnostics", []):
            self.assertFalse(d.get("fixes"), msg=f"&f64 with :x must not emit invalid fix: {d}")

        preserved = self._write(
            "s13_preserved.agni",
            """module main;
import std::fmt;
import std::io;
import std::string::StringView;

struct Tag: fmt::Describe { n: i32; }
fn Tag.description(): StringView {
    return "tag=5";
}

fn main(): i32 {
    let t = Tag { n: 5 };
    let big: i128 = 1234567890123456789012345;
    discard io::println($"{t}:{big}");
    return 0;
}
""",
        )
        run = self._build_and_run(preserved)
        self.assertIn("tag=5:1234567890123456789012345", run.stdout)

    # --- 17A-D: Unnamed record literals ---

    def test_17a_d_unnamed_record_literals_and_diagnostics(self) -> None:
        pos = self._write(
            "s17_pos.agni",
            """module main;
struct Point { x: i32; y: i32; }
fn sum(p: Point): i32 { return p.x + p.y; }
fn main(): i32 {
    let p: Point = { x: 2, y: 5 };
    if (p.x + p.y != 7) { return 1; }
    if (sum({ x: 3, y: 4 }) != 7) { return 2; }
    return 0;
}
""",
        )
        self._build_and_run(pos)

        stmt_pos = self._write(
            "s17_stmt.agni",
            """module main;
fn main() {
    let enabled = true;
    if (enabled) { x: 1, y: 2 }
}
""",
        )
        res, _ = self._check_json(stmt_pos)
        self.assertNotEqual(res.returncode, 0)
        combined = res.stdout + res.stderr
        self.assertIn("E0913", combined)
        self.assertIn("block", combined.lower())
        self.assertIn("type name", combined.lower())

        generic_arg = self._write(
            "s17_generic.agni",
            """module main;
struct Point { x: i32; y: i32; }
fn id<T>(v: T): T { return v; }
fn main() {
    let p = id({ x: 1, y: 2 });
    discard p;
}
""",
        )
        res2, _ = self._check_json(generic_arg)
        self.assertNotEqual(res2.returncode, 0)
        combined2 = res2.stdout + res2.stderr
        self.assertIn("E0102", combined2)
        self.assertIn("TypeName", combined2)

        # Stability regardless of import order for two identical-field structs.
        self._write("s17_m1.agni", "module s17_m1;\npub struct A { pub x: i32; pub y: i32; }\n")
        self._write("s17_m2.agni", "module s17_m2;\npub struct B { pub x: i32; pub y: i32; }\n")
        for idx, imports in enumerate(
            [
                "import s17_m1::A;\nimport s17_m2::B;\n",
                "import s17_m2::B;\nimport s17_m1::A;\n",
            ]
        ):
            src = self._write(
                f"s17_order_{idx}.agni",
                f"""module main;
{imports}
fn id<T>(v: T): T {{ return v; }}
fn main() {{
    let p = id({{ x: 1, y: 2 }});
    discard p;
}}
""",
            )
            ro, _ = self._check_json(src)
            self.assertNotEqual(ro.returncode, 0, msg=f"order {idx} must stay rejected")
            self.assertIn("E0102", ro.stdout + ro.stderr)

    # --- 18A: Precise closure capture ---

    def test_18a_precise_closure_capture(self) -> None:
        pos = self._write(
            "s18a_pos.agni",
            """module main;
struct State { read_only: i32; counter: i32; }
fn run<F: Fn()>(f: &F) { f(); }
fn main(): i32 {
    var st = State { read_only: 10, counter: 0 };
    let r = fn(): i32 => st.read_only;
    st.counter += 5;
    if (r() + st.counter != 15) { return 1; }
    return 0;
}
""",
        )
        self._build_and_run(pos)

        conflict = self._write(
            "s18a_conflict.agni",
            """module main;
struct State { read_only: i32; counter: i32; }
fn main(): i32 {
    var st = State { read_only: 10, counter: 0 };
    let r = fn(): i32 => st.read_only;
    st.read_only += 1;
    return r();
}
""",
        )
        res, _ = self._check_json(conflict)
        self.assertNotEqual(res.returncode, 0, msg="conflicting write to captured field must be rejected")

        move_field = self._write(
            "s18a_move.agni",
            """module main;
import std::string::String;
struct Pair { label: String; count: i32; }
fn main(): i32 {
    var p = Pair { label: String::from("ok"), count: 1 };
    let get_len = fn(): usize => p.label.len();
    p.count += 2;
    return if (get_len() == 2 && p.count == 3) { 0 } else { 1 };
}
""",
        )
        self._build_and_run(move_field)

        non_share = self._write(
            "s18a_non_share.agni",
            """module main;
import std::cell::Cell;
struct Boxed { ro: i32; cell: Cell<i32>; }
fn main(): i32 {
    var b = Boxed { ro: 4, cell: Cell::new(1) };
    let get_ro = fn(): i32 => b.ro;
    b.cell.set(9);
    return if (get_ro() == 4 && b.cell.get() == 9) { 0 } else { 1 };
}
""",
        )
        self._build_and_run(non_share)

    # --- 18B: Package-owned @build::embed & @build::embed_text ---

    def test_18b_package_embed_and_out_of_root_refusal(self) -> None:
        pkg = self.tmp / "embed_pkg"
        (pkg / "src").mkdir(parents=True)
        (pkg / "assets").mkdir(parents=True)
        (pkg / "agni.toml").write_text('[package]\nname = "embed_pkg"\nversion = "0.1.0"\n', encoding="utf-8")
        data_file = pkg / "assets" / "msg.txt"
        data_file.write_text("alpha", encoding="utf-8")
        (pkg / "src" / "main.agni").write_text(
            """module main;
import std::io;
import std::string::StringView;
const RAW: Slice<u8> = @build::embed("../assets/msg.txt");
const TXT: StringView = @build::embed_text("../assets/msg.txt");
fn main(): i32 {
    if (RAW.len() != TXT.byte_len()) { return 1; }
    discard io::println($"{TXT}");
    return 0;
}
""",
            encoding="utf-8",
        )
        r1 = self._run(["run", "--manifest-path", str(pkg / "agni.toml")])
        self.assertEqual(r1.returncode, 0, msg=f"embed run 1 failed:\n{r1.stdout}\n{r1.stderr}")
        self.assertIn("alpha", r1.stdout)

        data_file.write_text("beta!", encoding="utf-8")
        r2 = self._run(["run", "--manifest-path", str(pkg / "agni.toml")])
        self.assertEqual(r2.returncode, 0, msg=f"embed run 2 failed:\n{r2.stdout}\n{r2.stderr}")
        self.assertIn("beta!", r2.stdout)

        (self.tmp / "outside.txt").write_text("secret", encoding="utf-8")
        bad_pkg = self.tmp / "bad_embed_pkg"
        (bad_pkg / "src").mkdir(parents=True)
        (bad_pkg / "agni.toml").write_text('[package]\nname = "bad_embed_pkg"\nversion = "0.1.0"\n', encoding="utf-8")
        (bad_pkg / "src" / "main.agni").write_text(
            """module main;
const BAD: Slice<u8> = @build::embed("../../outside.txt");
fn main(): i32 { return BAD.len() as i32; }
""",
            encoding="utf-8",
        )
        r_bad = self._run(["check", "--manifest-path", str(bad_pkg / "agni.toml")])
        self.assertNotEqual(r_bad.returncode, 0)
        combined = r_bad.stdout + r_bad.stderr
        self.assertIn("E0890", combined)
        self.assertIn("package that owns the file", combined)

    # --- Batch 5 controls ---

    def test_batch5_controls(self) -> None:
        src = self._write(
            "b5_controls.agni",
            """module main;
import std::slice;
import std::string::String;
import std::string::StringView;

enum Event { none, key { code: i32, mods: i32 } }

fn ignore_two(_: i32, _: i32): i32 { return 1; }

fn first_ref(a: &i32, b: &i32): &i32 from a {
    discard b;
    return a;
}

fn main(): i32 {
    // FR-324/394
    let ev = Event::key { code: 13, mods: 1 };
    let code = match ev {
        .key { code, .. } => code,
        .none => 0,
    };
    if (code != 13) { return 1; }

    // FR-507
    let names: StringView[2] = ["alpha", "beta"];
    let view: Slice<StringView> = &names;
    let needle: StringView = "beta";
    if (!view.contains(&needle)) { return 2; }

    // FR-509
    let big: i128 = -170141183460469231731687303715884105727 - 1;
    let s = String::format($"{big}");
    if (s.view() != "-170141183460469231731687303715884105728") { return 3; }

    // FR-512
    if (ignore_two(1, 2) != 1) { return 4; }

    // FR-518
    var acc: i32 = 0;
    for ((a, b) in [(1, 2), (3, 4)]) { acc += *a + *b; }
    if (acc != 10) { return 5; }

    // FR-527
    let pair: (i32, i32)? = (3, 4);
    var sum: i32 = 0;
    if let (x, z) = pair { sum = x + z; }
    if (sum != 7) { return 6; }

    // FR-383
    let x: i32 = 7;
    let y: i32 = 9;
    if (*first_ref(&x, &y) != 7) { return 7; }

    return 0;
}
""",
        )
        self._build_and_run(src)

        # FR-402: collision line
        coll = self._write(
            "b5_fr402.agni",
            "module main;\nstruct S { foo: i32; }\nfn S.foo(): i32 { return self.foo; }\n",
        )
        res, _ = self._check_json(coll)
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("foo", res.stdout + res.stderr)


if __name__ == "__main__":
    unittest.main()
