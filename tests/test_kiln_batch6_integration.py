"""Cross-interaction integration tests for Kiln Batch 6 Change Set G (X1-X10 + cache fail-closed)."""

import json
import os
from pathlib import Path
import struct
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


class KilnBatch6IntegrationTests(unittest.TestCase):
    def setUp(self) -> None:
        td = tempfile.TemporaryDirectory(prefix="kiln-batch6-integration-")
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

    def _run(
        self,
        args: list[str],
        cwd: Path | None = None,
        env: dict[str, str] | None = None,
    ) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [str(COMPILER), *args],
            cwd=cwd or self.tmp,
            env=env if env is not None else self.env,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=120,
        )

    def _check_json(
        self,
        src: Path,
        *extra: str,
        env: dict[str, str] | None = None,
    ) -> tuple[subprocess.CompletedProcess[str], dict]:
        res = self._run(["check", str(src), "--format", "json", *extra], env=env)
        data = json.loads(res.stdout) if res.stdout.strip().startswith("{") else {}
        return res, data

    def _build_json(
        self,
        src: Path,
        exe: Path,
        cache_dir: Path,
        *extra: str,
        env: dict[str, str] | None = None,
    ) -> tuple[subprocess.CompletedProcess[str], dict]:
        res = self._run(
            ["build", str(src), "-o", str(exe), "--cache-root", str(cache_dir), "--format", "json", *extra],
            env=env,
        )
        data = json.loads(res.stdout) if res.stdout.strip().startswith("{") else {}
        return res, data

    def _build_and_run(
        self,
        src: Path,
        *,
        release: bool = False,
        expect_exit: int = 0,
        suffix: str = "",
        cache_dir: Path | None = None,
        env: dict[str, str] | None = None,
    ) -> subprocess.CompletedProcess[str]:
        mode = "rel" if release else "dbg"
        exe = self.tmp / f"{src.stem}_{mode}{suffix}{EXE}"
        cache = cache_dir or (self.tmp / f"cache-{mode}")
        args = ["build", str(src), "-o", str(exe), "--cache-root", str(cache)]
        if release:
            args.append("--release")
        build = self._run(args, env=env)
        self.assertEqual(
            build.returncode,
            0,
            msg=f"build ({mode}) failed:\n{build.stdout}\n{build.stderr}",
        )
        run = subprocess.run(
            [str(exe)],
            cwd=self.tmp,
            env=env if env is not None else self.env,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=60,
        )
        self.assertEqual(
            run.returncode,
            expect_exit,
            msg=f"run ({mode}) exit={run.returncode}:\n{run.stdout}\n{run.stderr}",
        )
        return run

    @staticmethod
    def _diag_text(diag: dict) -> str:
        parts: list[str] = []
        for key in ("message", "help", "note"):
            val = diag.get(key)
            if isinstance(val, str):
                parts.append(val)
        for key in ("notes", "helps", "hints", "suggestions"):
            items = diag.get(key)
            if isinstance(items, list):
                for item in items:
                    if isinstance(item, str):
                        parts.append(item)
                    elif isinstance(item, dict):
                        for sub in ("message", "text", "replacement"):
                            if isinstance(item.get(sub), str):
                                parts.append(item[sub])
        for rel in diag.get("related") or []:
            if isinstance(rel, dict) and isinstance(rel.get("message"), str):
                parts.append(rel["message"])
        return "\n".join(parts)

    def _assert_check_ok(self, name: str, code: str) -> Path:
        src = self._write(f"{name}.agni", code)
        res, _ = self._check_json(src)
        self.assertEqual(
            res.returncode,
            0,
            msg=f"{name} expected check ok, got rc={res.returncode}:\n{res.stdout}\n{res.stderr}",
        )
        return src

    def _assert_diags(
        self,
        label: str,
        res: subprocess.CompletedProcess[str],
        data: dict,
        *,
        codes: set[str] | None = None,
        contains: tuple[str, ...] = (),
        forbid_ci: tuple[str, ...] = (),
    ) -> list[dict]:
        self.assertNotEqual(
            res.returncode,
            0,
            msg=f"{label} expected rejection, got ok:\n{res.stdout}\n{res.stderr}",
        )
        diags = data.get("diagnostics") or []
        self.assertTrue(diags, msg=f"{label} expected diagnostics, got:\n{res.stdout}\n{res.stderr}")
        got_codes = {d.get("code") for d in diags if d.get("code")}
        if codes is not None:
            self.assertTrue(
                got_codes & codes,
                msg=f"{label}: expected one of {sorted(codes)}, got {sorted(got_codes)}\n{data}",
            )
            matching = [d for d in diags if d.get("code") in codes]
        else:
            matching = diags
        combined = "\n".join(self._diag_text(d) for d in matching)
        for needle in contains:
            self.assertIn(needle, combined, msg=f"{label}: missing {needle!r} in:\n{combined}")
        combined_lower = combined.lower()
        for bad in forbid_ci:
            self.assertNotIn(bad.lower(), combined_lower, msg=f"{label}: unexpected {bad!r} in:\n{combined}")
        return matching

    def _assert_check_err(
        self,
        name: str,
        code: str,
        *,
        codes: set[str] | None = None,
        contains: tuple[str, ...] = (),
        forbid_ci: tuple[str, ...] = (),
    ) -> list[dict]:
        src = self._write(f"{name}.agni", code)
        res, data = self._check_json(src)
        return self._assert_diags(
            f"check:{name}",
            res,
            data,
            codes=codes,
            contains=contains,
            forbid_ci=forbid_ci,
        )

    def _assert_build_err(
        self,
        name: str,
        src: Path,
        *,
        release: bool = False,
        cache_dir: Path | None = None,
        codes: set[str] | None = None,
        contains: tuple[str, ...] = (),
        forbid_ci: tuple[str, ...] = (),
    ) -> list[dict]:
        mode = "rel" if release else "dbg"
        exe = self.tmp / f"{name}_{mode}{EXE}"
        cache = cache_dir or (self.tmp / f"cache-{name}-{mode}")
        extra = ("--release",) if release else ()
        res, data = self._build_json(src, exe, cache, *extra)
        return self._assert_diags(
            f"build({mode}):{name}",
            res,
            data,
            codes=codes,
            contains=contains,
            forbid_ci=forbid_ci,
        )

    # --- X1 (01 + 07): Guard binding + StringView? borrow ---

    def test_x1_guard_binding_optional_view_borrow(self) -> None:
        ok_src = self._assert_check_ok(
            "x1_guard_view_ok",
            """module main;
import std::string::String;
import std::string::StringView;

fn read_or_zero(present: bool): u32 {
    var s = String::from("hello");
    let opt_view: StringView? = if (present) { s.view() } else { null };
    let v = opt_view ?? return 0;
    let n = v.byte_len() as u32;
    s.push_str("!");
    assert(s.len() == 6);
    return n;
}

fn main(): i32 {
    assert(read_or_zero(false) == 0);
    assert(read_or_zero(true) == 5);
    return 0;
}
""",
        )
        self._build_and_run(ok_src, release=False)
        self._build_and_run(ok_src, release=True)

        self._assert_check_err(
            "x1_guard_view_mut_while_live",
            """module main;
import std::string::String;
import std::string::StringView;

fn bad(present: bool): u32 {
    var s = String::from("hello");
    let opt_view: StringView? = if (present) { s.view() } else { null };
    let v = opt_view ?? return 0;
    s.push_str("!");
    return v.byte_len() as u32;
}

fn main(): i32 {
    return bad(true) as i32;
}
""",
            codes={"E0202"},
        )

    # --- X2 (02 + 07): Defaulted optional fields on struct / ref struct with ops::Eq ---

    def test_x2_defaulted_optional_field_eq_and_contains(self) -> None:
        src = self._assert_check_ok(
            "x2_event_optional_eq",
            """module main;
import std::ops;
import std::option;
import std::string::String;
import std::string::StringView;

struct Header: ops::Eq {
    id: u32? = null;
}

ref struct Event: ops::Eq {
    id: u32? = null;
    view: StringView? = null;
}

fn main(): i32 {
    let h_empty = Header {};
    let h_empty2 = Header { id: null };
    let h_one = Header { id: 7 };
    let target_id: u32 = 7;

    if (!(h_empty == h_empty2)) { return 1; }
    if (h_empty != h_empty2) { return 2; }
    if (h_empty == h_one) { return 3; }
    if (!(h_empty != h_one)) { return 4; }
    if (h_empty.id.contains(&target_id)) { return 5; }
    if (!h_one.id.contains(&target_id)) { return 6; }

    let s1 = String::from("ping");
    let s2 = String::from("ping");
    let s3 = String::from("pong");
    let target_sv: StringView = "ping";

    let e_empty = Event {};
    let e_empty2 = Event { id: null, view: null };
    let e_id_only = Event { id: 7, .. };
    let e_view_only = Event { view: s1.view(), .. };
    let e_view1 = Event { id: 7, view: s1.view() };
    let e_view2 = Event { id: 7, view: s2.view() };
    let e_view3 = Event { id: 7, view: s3.view() };

    if (!(e_empty == e_empty2)) { return 7; }
    if (e_empty != e_empty2) { return 8; }
    if (e_empty == e_id_only) { return 9; }
    if (!(e_empty != e_id_only)) { return 10; }
    if (e_id_only == e_view1) { return 11; }
    if (e_view_only == e_view1) { return 12; }
    if (!(e_view1 == e_view2)) { return 13; }
    if (e_view1 != e_view2) { return 14; }
    if (e_view1 == e_view3) { return 15; }
    if (!(e_view1 != e_view3)) { return 16; }
    if (e_empty.id.contains(&target_id)) { return 17; }
    if (e_empty.view.contains(&target_sv)) { return 18; }
    if (e_id_only.view.contains(&target_sv)) { return 19; }
    if (!e_view1.view.contains(&target_sv)) { return 20; }
    if (e_view3.view.contains(&target_sv)) { return 21; }

    return 0;
}
""",
        )
        self._build_and_run(src, release=False)
        self._build_and_run(src, release=True)

    # --- X3 (02 + 14): Option<Slice<u32>> equality in Debug & Release ---

    def test_x3_optional_slice_eq_debug_and_release(self) -> None:
        src = self._assert_check_ok(
            "x3_opt_slice_eq",
            """module main;
import std::option;
import std::slice;

fn main(): i32 {
    let none_a: Slice<u32>? = null;
    let none_b: Slice<u32>? = null;
    let empty_raw: u32[0] = [];
    let empty_slice: Slice<u32> = &empty_raw;
    let empty_a: Slice<u32>? = slice::empty<u32>();
    let empty_b: Slice<u32>? = empty_slice;

    let a1_raw: u32[2] = [1, 2];
    let a2_raw: u32[2] = [1, 2];
    let a3_raw: u32[2] = [1, 3];
    let s1_view: Slice<u32> = &a1_raw;
    let s2_view: Slice<u32> = &a2_raw;
    let s3_view: Slice<u32> = &a3_raw;
    let s1: Slice<u32>? = s1_view;
    let s2: Slice<u32>? = s2_view;
    let s3: Slice<u32>? = s3_view;

    if (!(none_a == none_b)) { return 1; }
    if (none_a != none_b) { return 2; }
    if (!(none_a != empty_a)) { return 3; }
    if (none_a == empty_a) { return 4; }
    if (!(empty_a != null)) { return 5; }
    if (empty_a == null) { return 6; }
    if (!(null != empty_a)) { return 7; }
    if (!(empty_a == empty_b)) { return 8; }
    if (empty_a != empty_b) { return 9; }
    if (!(s1 == s2)) { return 10; }
    if (s1 != s2) { return 11; }
    if (!(s1 != s3)) { return 12; }
    if (s1 == s3) { return 13; }
    if (s1 == empty_a) { return 14; }
    if (s1 == none_a) { return 15; }

    return 0;
}
""",
        )
        self._build_and_run(src, release=False)
        self._build_and_run(src, release=True)

    # --- X4 (03 + 04): Non-Copy ArrayList<String> struct rejected in copy-update ---

    def test_x4_non_copy_arraylist_copy_update_rejected(self) -> None:
        self._assert_check_err(
            "x4_non_copy_update",
            """module main;
import std::collection::ArrayList;
import std::string::String;

struct Order {
    price: u32;
    tags: ArrayList<String>;
}

fn Order::new(price: u32): Order {
    return Order {
        price,
        tags: ArrayList<String>::new(),
    };
}

fn main(): i32 {
    let base = Order::new(10);
    let updated = Order { price: 1, ..base };
    return updated.price as i32;
}
""",
            codes={"E0102"},
            forbid_ci=("internal error", "assertion failed", "panic"),
        )

    # --- X5 (03 + 17): Unnamed record update in if branch rejected cleanly ---

    def test_x5_unnamed_record_update_in_if_branch_rejected(self) -> None:
        cases = (
            (
                "x5_unnamed_update_if_braced",
                """module main;

struct Pt {
    x: u32;
    y: u32;
}

fn choose(flag: bool, base: Pt): Pt {
    return if (flag) { { x: 1, ..base } } else { base };
}

fn main(): i32 {
    let p = Pt { x: 0, y: 2 };
    return choose(true, p).x as i32;
}
""",
            ),
            (
                "x5_unnamed_update_if_direct",
                """module main;

struct Pt {
    x: u32;
    y: u32;
}

fn choose(flag: bool, base: Pt): Pt {
    return if (flag) { x: 1, ..base } else { base };
}

fn main(): i32 {
    let p = Pt { x: 0, y: 2 };
    return choose(true, p).x as i32;
}
""",
            ),
        )
        for name, code in cases:
            with self.subTest(case=name):
                self._assert_check_err(
                    name,
                    code,
                    forbid_ci=("internal error", "assertion failed", "panic", "anonymous record"),
                )

    # --- X6 (05 + 10 + 18.1): Disjoint capture of &(Executor + Share) while sibling mutates ---

    def test_x6_disjoint_capture_share_exec_sibling_mut(self) -> None:
        src = self._assert_check_ok(
            "x6_disjoint_share_exec",
            """module main;

interface Executor {
    fn run(x: i32): i32;
}

struct Good: Executor {
    base: i32;
}

fn Good.run(x: i32): i32 {
    return self.base + x;
}

ref struct State {
    exec: &(Executor + Share);
    count: u32;
}

fn require_share<ref T: Share>(x: T) {
    discard move x;
}

fn require_transfer<ref T: Transfer>(x: T) {
    discard move x;
}

fn main(): i32 {
    let good = Good { base: 10 };
    var state = State { exec: &good, count: 0 };
    let task = fn(): i32 {
        require_share(state.exec);
        require_transfer(state.exec);
        return state.exec.run(5);
    };
    require_share(state.exec);
    require_transfer(state.exec);
    state.count += 1;
    state.count += 4;
    if (task() != 15) { return 1; }
    if (state.count != 5) { return 2; }
    return 0;
}
""",
        )
        self._build_and_run(src, release=False)
        self._build_and_run(src, release=True)

    # --- X7 (06 + 11): Acyclic multi-module wire schema invalidation ---

    def test_x7_multimodule_wire_schema_incremental_invalidation(self) -> None:
        inc_cache = self.tmp / "x7-inc-cache"
        clean_err_cache = self.tmp / "x7-clean-err-cache"

        wire_defs = self._write(
            "x7_wire/wire_defs.agni",
            """module wire_defs;

pub interface Wire {
    const MAX_BITS: u64;
}

u16 impl Wire;
const u16::MAX_BITS: u64 = 16;
u32 impl Wire;
const u32::MAX_BITS: u64 = 32;

pub struct Field: Wire {
    pub v: u32;
}
pub const Field::MAX_BITS: u64 = 32;
""",
        )
        self._write(
            "x7_wire/packet.agni",
            """module packet;
import std::meta;
import wire_defs;

pub struct Packet {
    pub tag: u16;
    pub f: wire_defs::Field;
    pub a: u32;
    pub b: u32;
}

pub const fn record_max_bits<T: meta::Record>(): u64 {
    var bits: u64 = 0;
    const for <F: wire_defs::Wire> (_f in meta::fields<T>()) {
        bits += F::MAX_BITS;
    }
    return bits;
}

pub fn validate_packet<T: meta::Record>() {
    static_assert(record_max_bits<T>() <= 112, "packet exceeds its wire budget");
}
""",
        )
        main_src = self._write(
            "x7_wire/main.agni",
            """module main;
import packet;

fn main() {
    packet::validate_packet<packet::Packet>();
}
""",
        )

        # Clean check & build pass at 112 bits (16 + 32 + 32 + 32).
        res_clean_chk, _ = self._check_json(main_src, "--cache-root", str(inc_cache))
        self.assertEqual(
            res_clean_chk.returncode,
            0,
            msg=f"x7 clean check failed:\n{res_clean_chk.stdout}\n{res_clean_chk.stderr}",
        )
        self._build_and_run(main_src, release=False, suffix="_clean", cache_dir=inc_cache)

        # Edit MAX_BITS 32 -> 33 => 113 bits -> warm check, warm build, clean build all fail E0835.
        orig_wire = wire_defs.read_text(encoding="utf-8")
        wire_defs.write_text(
            orig_wire.replace(
                "pub const Field::MAX_BITS: u64 = 32;",
                "pub const Field::MAX_BITS: u64 = 33;",
            ),
            encoding="utf-8",
        )
        res_warm_chk, data_warm_chk = self._check_json(main_src, "--cache-root", str(inc_cache))
        warm_chk_diags = self._assert_diags("x7_warm_check", res_warm_chk, data_warm_chk, codes={"E0835"})
        warm_bld_diags = self._assert_build_err(
            "x7_warm_build",
            main_src,
            release=False,
            cache_dir=inc_cache,
            codes={"E0835"},
        )
        clean_bld_diags = self._assert_build_err(
            "x7_clean_build_33",
            main_src,
            release=False,
            cache_dir=clean_err_cache,
            codes={"E0835"},
        )
        self.assertEqual(
            [(d.get("code"), d.get("message")) for d in warm_chk_diags],
            [(d.get("code"), d.get("message")) for d in clean_bld_diags],
        )
        self.assertEqual(
            [(d.get("code"), d.get("message")) for d in warm_bld_diags],
            [(d.get("code"), d.get("message")) for d in clean_bld_diags],
        )

        # Restore 32 -> warm build passes again.
        wire_defs.write_text(orig_wire, encoding="utf-8")
        self._build_and_run(main_src, release=False, suffix="_restored", cache_dir=inc_cache)

    # --- X8 (07 + 15 + 16): Returned view routed through option, union, generic id, enum match ---

    def test_x8_returned_view_loan_survives_option_union_id_match(self) -> None:
        common = """import std::string::String;
import std::string::StringView;

enum Which {
    primary,
    secondary,
}

fn id<ref T>(x: T): T from x {
    return move x;
}

fn pick_union(a: StringView, b: StringView, which: Which): StringView? {
    let chosen: StringView = match which {
        .primary => id(a),
        .secondary => id(b),
    };
    return chosen;
}
"""
        ok_src = self._assert_check_ok(
            "x8_view_loan_ok",
            f"""module main;
{common}
fn main(): i32 {{
    let s1 = String::from("alpha");
    let s2 = String::from("beta");
    let opt = pick_union(s1.view(), s2.view(), Which::primary);
    let v = opt ?? return 1;
    assert(v.byte_len() == 5 && v.starts_with("alpha"));
    return 0;
}}
""",
        )
        self._build_and_run(ok_src, release=False)

        # Mutating primary source while returned view live -> E0202
        self._assert_check_err(
            "x8_view_loan_mut_primary",
            f"""module main;
{common}
fn main(): i32 {{
    var s1 = String::from("alpha");
    let s2 = String::from("beta");
    let opt = pick_union(s1.view(), s2.view(), Which::primary);
    let v = opt ?? return 1;
    s1.push_str("!");
    return v.byte_len() as i32;
}}
""",
            codes={"E0202"},
        )

        # Mutating secondary (conservative union) source while returned view live -> E0202
        self._assert_check_err(
            "x8_view_loan_mut_secondary",
            f"""module main;
{common}
fn main(): i32 {{
    let s1 = String::from("alpha");
    var s2 = String::from("beta");
    let opt = pick_union(s1.view(), s2.view(), Which::primary);
    let v = opt ?? return 1;
    s2.push_str("!");
    return v.byte_len() as i32;
}}
""",
            codes={"E0202"},
        )

    # --- X9 (04 + 12): Parameter default rejections + const DEFAULT_CFG allowed ---

    def test_x9_param_defaults_collection_and_record(self) -> None:
        self._assert_check_err(
            "x9_reject_arraylist_param_default",
            """module main;
import std::collection::ArrayList;

fn f(xs: ArrayList<u32> = ArrayList<u32>::new()) {
    discard xs;
}

fn main() {}
""",
            forbid_ci=("internal error", "assertion failed", "panic"),
        )

        self._assert_check_err(
            "x9_reject_empty_record_param_default",
            """module main;

struct Cfg {
    retries: u32 = 3;
}

fn g(c: Cfg = {}) {
    discard c;
}

fn main() {}
""",
            forbid_ci=("internal error", "assertion failed", "panic"),
        )

        ok_src = self._assert_check_ok(
            "x9_const_default_cfg_ok",
            """module main;

struct Cfg {
    retries: u32 = 3;
    timeout: u32 = 250;
}

const DEFAULT_CFG: Cfg = {};

fn h(c: Cfg = DEFAULT_CFG): u32 {
    return c.retries + c.timeout;
}

fn main(): i32 {
    assert(h() == 253);
    let custom = Cfg { retries: 10, .. };
    assert(h(custom) == 260);
    return 0;
}
""",
        )
        self._build_and_run(ok_src, release=False)
        self._build_and_run(ok_src, release=True)

    # --- X10 (01 + 08): Guard return match + cleanup + double-format idempotence ---

    def test_x10_guard_return_match_cleanup_and_fmt(self) -> None:
        src = self._assert_check_ok(
            "x10_guard_return_match",
            """module main;
import std::cell::Cell;
import std::string::StringView;

thread_local static DROPS: Cell<u32> = Cell::new(0);

struct Guard {
    id: u32;
}

drop fn Guard(self: &mut Guard) {
    DROPS.set(DROPS.get() + 1);
}

fn hit_and(hits: &mut u32, value: u32): u32 {
    *hits += 1;
    return value;
}

fn eval_guard(opt: u32?, kind: StringView, hits: &mut u32): u32 {
    let owned = Guard { id: 1 };
    let v = opt ?? return match kind {
        "A" => hit_and(hits, 10),
        "B" => hit_and(hits, 20),
        _ => 30,
    };
    return v + owned.id;
}

fn main(): i32 {
    var hits: u32 = 0;

    DROPS.set(0);
    if (eval_guard(41, "A", &mut hits) != 42) { return 1; }
    if (hits != 0) { return 2; }
    if (DROPS.get() != 1) { return 3; }

    hits = 0;
    DROPS.set(0);
    if (eval_guard(null, "A", &mut hits) != 10) { return 4; }
    if (hits != 1) { return 5; }
    if (DROPS.get() != 1) { return 6; }

    hits = 0;
    DROPS.set(0);
    if (eval_guard(null, "B", &mut hits) != 20) { return 7; }
    if (hits != 1) { return 8; }
    if (DROPS.get() != 1) { return 9; }

    hits = 0;
    DROPS.set(0);
    if (eval_guard(null, "Z", &mut hits) != 30) { return 10; }
    if (hits != 0) { return 11; }
    if (DROPS.get() != 1) { return 12; }

    return 0;
}
""",
        )
        self._build_and_run(src, release=False, suffix="_pre_fmt")

        fmt1 = self._run(["fmt", str(src)])
        self.assertEqual(fmt1.returncode, 0, msg=f"fmt pass 1 failed:\n{fmt1.stdout}\n{fmt1.stderr}")
        after_p1 = src.read_text(encoding="utf-8")

        fmt2 = self._run(["fmt", str(src)])
        self.assertEqual(fmt2.returncode, 0, msg=f"fmt pass 2 failed:\n{fmt2.stdout}\n{fmt2.stderr}")
        after_p2 = src.read_text(encoding="utf-8")
        self.assertEqual(after_p1, after_p2, msg="formatter 2nd pass was not idempotent")

        fmt_check = self._run(["fmt", "--check", str(src)])
        self.assertEqual(
            fmt_check.returncode,
            0,
            msg=f"fmt --check failed:\n{fmt_check.stdout}\n{fmt_check.stderr}",
        )

        self._build_and_run(src, release=False, suffix="_post_fmt")

    # --- Cache fail-closed: stale v23 std cache header rejected & recompiled cleanly ---

    def test_cache_fail_closed_stale_v23_header(self) -> None:
        fresh_std_cache = self.tmp / "fresh-std-cache"
        fresh_env = dict(self.env, AGNI_STD_CACHE=str(fresh_std_cache))
        src = self._write(
            "cache_probe.agni",
            """module main;
import std::string::String;

fn main(): i32 {
    let s = String::from("ok");
    return if (s.len() == 2) { 0 } else { 1 };
}
""",
        )

        # Warm fresh std cache via clean build & run.
        self._build_and_run(
            src,
            release=False,
            suffix="_warm",
            cache_dir=self.tmp / "cache-probe-1",
            env=fresh_env,
        )

        # Plant a stale v23 `.agnistd` file in the fresh AGNI_STD_CACHE directory.
        stale_header = b"AGMD01\x00\x00" + struct.pack("<II", 23, 0) + (b"\x00" * 32) + b"stale"
        stale_agnistd = fresh_std_cache / "stale_v23.agnistd"
        stale_agnistd.write_bytes(stale_header)

        # Also downgrade any generated snapshot/*.agnimod file header to version 23.
        snap_files = sorted((fresh_std_cache / "snapshot").glob("*.agnimod"))
        self.assertTrue(snap_files, msg=f"expected snapshot .agnimod file under {fresh_std_cache}")
        for snap in snap_files:
            raw = bytearray(snap.read_bytes())
            self.assertGreaterEqual(len(raw), 48, msg=f"unexpected short snapshot: {snap}")
            self.assertEqual(bytes(raw[:8]), b"AGMD01\x00\x00", msg=f"unexpected snapshot magic: {snap}")
            orig_ver = struct.unpack_from("<I", raw, 8)[0]
            self.assertGreater(orig_ver, 23, msg=f"expected snapshot version > 23, got {orig_ver}")
            struct.pack_into("<I", raw, 8, 23)
            snap.write_bytes(bytes(raw))

        # Rebuild with a fresh project cache so std cache load is exercised directly.
        res_chk, _ = self._check_json(src, env=fresh_env)
        self.assertEqual(
            res_chk.returncode,
            0,
            msg=f"check with stale v23 cache must fail closed and succeed:\n{res_chk.stdout}\n{res_chk.stderr}",
        )
        self._build_and_run(
            src,
            release=False,
            suffix="_after_v23",
            cache_dir=self.tmp / "cache-probe-2",
            env=fresh_env,
        )

        # Ensure snapshot files were rewritten with a current version (> 23).
        for snap in snap_files:
            rebuilt = snap.read_bytes()
            self.assertEqual(rebuilt[:8], b"AGMD01\x00\x00")
            rebuilt_ver = struct.unpack_from("<I", rebuilt, 8)[0]
            self.assertGreater(rebuilt_ver, 23, msg=f"snapshot {snap} still has stale version {rebuilt_ver}")


if __name__ == "__main__":
    unittest.main()
