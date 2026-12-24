"""Regression tests for Kiln Batch 6 Change Set E (FR-464, FR-90, FR-94, FR-92, FR-697)."""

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


class KilnBatch6ConstTests(unittest.TestCase):
    def setUp(self) -> None:
        td = tempfile.TemporaryDirectory(prefix="kiln-batch6-const-")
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

    def _check_manifest_json(
        self,
        manifest: Path,
        *extra: str,
    ) -> tuple[subprocess.CompletedProcess[str], dict]:
        res = self._run(["check", "--manifest-path", str(manifest), "--format", "json", *extra])
        data = json.loads(res.stdout) if res.stdout.strip().startswith("{") else {}
        return res, data

    def _build_json(
        self,
        src: Path,
        exe: Path,
        cache_dir: Path,
        *extra: str,
    ) -> tuple[subprocess.CompletedProcess[str], dict]:
        res = self._run(
            ["build", str(src), "-o", str(exe), "--cache-root", str(cache_dir), "--format", "json", *extra]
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
    ) -> subprocess.CompletedProcess[str]:
        mode = "rel" if release else "dbg"
        exe = self.tmp / f"{src.stem}_{mode}{suffix}{EXE}"
        cache = cache_dir or (self.tmp / f"cache-{mode}")
        args = ["build", str(src), "-o", str(exe), "--cache-root", str(cache)]
        if release:
            args.append("--release")
        build = self._run(args)
        self.assertEqual(
            build.returncode,
            0,
            msg=f"build ({mode}) failed:\n{build.stdout}\n{build.stderr}",
        )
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
        combined = "\n".join(
            part
            for d in matching
            for part in (
                d.get("message", ""),
                " ".join(
                    n if isinstance(n, str) else (n.get("message", "") if isinstance(n, dict) else "")
                    for n in (d.get("notes") or [])
                ),
                " ".join(
                    r.get("message", "") for r in (d.get("related") or []) if isinstance(r, dict)
                ),
                self._diag_text(d),
            )
            if part
        )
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

    # --- Topic 04 / FR-464: Empty collection defaults prototype boundary (04A-04D) ---

    def test_04_empty_collection_defaults_prototype_boundary(self) -> None:
        # 04A/04B: explicit factory creating independent empty ArrayList<String> and String,
        # plus ZST, aligned (@layout::align(32)), and destructor-bearing element ArrayLists
        # matching direct ArrayList::new() capacity/growth/drop behavior in Debug and Release.
        code_ok = """module main;
import std::atomic::Atomic;
import std::collection::ArrayList;
import std::string::String;

static DROPS: Atomic<u32> = Atomic::new(0);

struct Unit {}

@layout::align(32)
struct Aligned {
    v: u64;
}

struct DropElem {
    id: i32;
}
drop fn DropElem(self: &mut DropElem) {
    DROPS.fetch_add_wrapping(1);
}

struct Item {
    tags: ArrayList<String>;
    title: String;
    units: ArrayList<Unit>;
    aligned: ArrayList<Aligned>;
    tracked: ArrayList<DropElem>;
}

fn Item::new(): Item {
    return Item {
        tags: ArrayList<String>::new(),
        title: String::new(),
        units: ArrayList<Unit>::new(),
        aligned: ArrayList<Aligned>::new(),
        tracked: ArrayList<DropElem>::new(),
    };
}

fn main() {
    var a = Item::new();
    let b = Item::new();
    var direct_units = ArrayList<Unit>::new();
    var direct_aligned = ArrayList<Aligned>::new();
    var direct_tracked = ArrayList<DropElem>::new();

    assert(a.tags.len() == 0 && a.tags.capacity() == 0);
    assert(a.title.len() == 0 && a.title.capacity() == 0);
    assert(b.tags.len() == 0 && b.tags.capacity() == 0);
    assert(b.title.len() == 0 && b.title.capacity() == 0);
    assert(a.units.capacity() == direct_units.capacity());
    assert(a.aligned.capacity() == direct_aligned.capacity());
    assert(a.tracked.capacity() == direct_tracked.capacity());

    a.tags.push(String::from("one"));
    a.title.push_str("hello");
    assert(a.tags.len() == 1 && a.tags.capacity() > 0);
    assert(a.title.len() == 5 && a.title.capacity() > 0);
    assert(b.tags.len() == 0 && b.tags.capacity() == 0);
    assert(b.title.len() == 0 && b.title.capacity() == 0);

    var i: usize = 0;
    while (i < 10) {
        a.units.push(Unit {});
        direct_units.push(Unit {});
        a.aligned.push(Aligned { v: i as u64 });
        direct_aligned.push(Aligned { v: i as u64 });
        i += 1;
    }
    assert(a.units.len() == direct_units.len());
    assert(a.units.capacity() == direct_units.capacity());
    assert(a.aligned.len() == direct_aligned.len());
    assert(a.aligned.capacity() == direct_aligned.capacity());
    assert(a.aligned.as_slice()[9].v == 9);

    let before = DROPS.load();
    {
        var item_drops = Item::new();
        item_drops.tracked.push(DropElem { id: 1 });
        item_drops.tracked.push(DropElem { id: 2 });
        item_drops.tracked.push(DropElem { id: 3 });
        assert(item_drops.tracked.len() == 3);
        assert(item_drops.tracked.capacity() > 0);
    }
    let item_drop_delta = DROPS.load() - before;

    let before_direct = DROPS.load();
    {
        direct_tracked.push(DropElem { id: 1 });
        direct_tracked.push(DropElem { id: 2 });
        direct_tracked.push(DropElem { id: 3 });
        assert(direct_tracked.len() == 3);
        assert(direct_tracked.capacity() > 0);
    }
    assert(item_drop_delta == 3);
    assert(direct_tracked.len() == 3);
    assert(DROPS.load() == before_direct);
}
"""
        src_ok = self._assert_check_ok("t04_factory_ok", code_ok)
        self._build_and_run(src_ok, release=False)
        self._build_and_run(src_ok, release=True)

        # 04C: reject collection constructor calls as struct field defaults.
        for label, decl in (
            (
                "arraylist_default",
                """import std::collection::ArrayList;
import std::string::String;
struct Bad {
    tags: ArrayList<String> = ArrayList<String>::new();
}
""",
            ),
            (
                "string_default",
                """import std::string::String;
struct Bad {
    title: String = String::new();
}
""",
            ),
            (
                "hashmap_default",
                """import std::collection::hash_map::Map as HashMap;
struct Bad {
    map: HashMap<u32, u32> = HashMap<u32, u32>::new();
}
""",
            ),
        ):
            self._assert_check_err(
                f"t04c_{label}",
                f"module main;\n{decl}fn main() {{}}\n",
                forbid_ci=("internal error", "assertion failed", "panic"),
            )

        # 04D: inline empty record parameter default remains rejected (Topic 12 survives).
        self._assert_check_err(
            "t04d_inline_empty_param_default",
            """module main;
struct Limits {
    max: u32 = 1;
}
fn open(x: Limits = {}) {
    discard x;
}
fn main() {}
""",
        )

    # --- Topic 06.1 / FR-90: Wire schema validation and incremental invalidation ---

    def test_06a_wire_schema_validation_and_incremental(self) -> None:
        # b1_bound_ok: concrete scalar bound associated constant
        code_scalar = """module main;
interface Wire {
    const MAX_BITS: u64;
}
u32 impl Wire;
const u32::MAX_BITS: u64 = 32;

fn check<T: Wire>() {
    static_assert(T::MAX_BITS <= 112, "packet exceeds its wire budget");
}

fn main() {
    check<u32>();
}
"""
        src_scalar = self._assert_check_ok("t06a_b1_bound_ok", code_scalar)
        self._build_and_run(src_scalar, release=False)

        wire_prelude = """import std::meta;

interface Wire {
    const MAX_BITS: u64;
}
bool impl Wire;
const bool::MAX_BITS: u64 = 1;
u16 impl Wire;
const u16::MAX_BITS: u64 = 16;
u32 impl Wire;
const u32::MAX_BITS: u64 = 32;

const fn record_max_bits<T: meta::Record>(): u64 {
    var bits: u64 = 0;
    const for <F: Wire> (_f in meta::fields<T>()) {
        bits += F::MAX_BITS;
    }
    return bits;
}

fn check<T: meta::Record>() {
    static_assert(record_max_bits<T>() <= 112, "packet exceeds its wire budget");
}
"""
        # Exact 112-bit nested record: Header (u16, 16) + 3 x u32 (96) = 112 bits -> PASSES.
        code_112 = f"""module main;
{wire_prelude}
struct Header: Wire {{
    tag: u16;
}}
const Header::MAX_BITS: u64 = 16;

struct Packet112 {{
    hdr: Header;
    a: u32;
    b: u32;
    c: u32;
}}

fn main() {{
    check<Packet112>();
}}
"""
        src_112 = self._assert_check_ok("t06a_packet_112_ok", code_112)
        self._build_and_run(src_112, release=False)

        # Adding bool (1 bit) -> 113 bits -> FAILS with E0835 identifying instantiation.
        code_113 = f"""module main;
{wire_prelude}
struct Header: Wire {{
    tag: u16;
}}
const Header::MAX_BITS: u64 = 16;

struct Packet113 {{
    hdr: Header;
    a: u32;
    b: u32;
    c: u32;
    flag: bool;
}}

fn main() {{
    check<Packet113>();
}}
"""
        self._assert_check_err(
            "t06a_packet_113_err",
            code_113,
            codes={"E0835"},
            contains=("Packet113",),
        )

        # Direct static_assert(F::MAX_BITS <= 32, "field too wide") inside const for.
        def _direct_field_assert(extra_field: str) -> str:
            return f"""module main;
import std::meta;

interface Wire {{
    const MAX_BITS: u64;
}}
u16 impl Wire;
const u16::MAX_BITS: u64 = 16;
u32 impl Wire;
const u32::MAX_BITS: u64 = 32;
u64 impl Wire;
const u64::MAX_BITS: u64 = 64;

fn check_fields<T: meta::Record>() {{
    const for <F: Wire> (_f in meta::fields<T>()) {{
        static_assert(F::MAX_BITS <= 32, "field too wide");
    }}
}}

struct Rec {{
    tag: u16;
    val: u32;
    {extra_field}
}}

fn main() {{
    check_fields<Rec>();
}}
"""

        src_fields_ok = self._assert_check_ok("t06a_const_for_field_ok", _direct_field_assert(""))
        self._build_and_run(src_fields_ok, release=False)
        self._assert_check_err(
            "t06a_const_for_field_err",
            _direct_field_assert("wide: u64;"),
            codes={"E0835"},
            contains=("field too wide",),
        )

        # Overflowing repeated field: count * bound exceeding u64::MAX -> E0835 in Debug and Release.
        code_overflow = """module main;
interface Wire {
    const MAX_BITS: u64;
}
u32 impl Wire;
const u32::MAX_BITS: u64 = 32;

const fn repeated_bits(count: u64, unit_bits: u64): u64 {
    return count * unit_bits;
}

fn check_repeated<T: Wire, const COUNT: u64>() {
    static_assert(repeated_bits(COUNT, T::MAX_BITS) <= 112, "repeated field exceeds budget");
}

fn main() {
    check_repeated<u32, 1000000000000000000>();
}
"""
        src_overflow = self._write("t06a_overflow.agni", code_overflow)
        self._assert_build_err("t06a_overflow", src_overflow, release=False, codes={"E0835"})
        self._assert_build_err("t06a_overflow", src_overflow, release=True, codes={"E0835"})

        # w5_set_in_const_for check-vs-build parity.
        def _set_code(bad_extra_field: str) -> str:
            return f"""module main;
{wire_prelude}
struct Good {{
    tag: u16;
    a: u32;
    b: u32;
    c: u32;
}}

struct Bad {{
    tag: u16;
    a: u32;
    b: u32;
    c: u32;
    {bad_extra_field}
}}

struct Set {{
    good: Good;
    bad: Bad;
}}

fn create<S: meta::Record>() {{
    const for <M: meta::Record> (_m in meta::fields<S>()) {{
        check<M>();
    }}
}}

fn main() {{
    create<Set>();
}}
"""

        src_set_bad = self._write("t06a_w5_set_bad.agni", _set_code("flag: bool;"))
        res_chk, data_chk = self._check_json(src_set_bad)
        self._assert_diags("w5_set_bad:check", res_chk, data_chk, codes={"E0835"})
        self._assert_build_err("t06a_w5_set_bad", src_set_bad, release=False, codes={"E0835"})

        src_set_ok = self._assert_check_ok("t06a_w5_set_ok", _set_code(""))
        self._build_and_run(src_set_ok, release=False)

        # Incremental warm-build invalidation across modules.
        inc_cache = self.tmp / "inc-wire-cache"
        schema_path = self._write(
            "inc_wire/schema.agni",
            """module schema;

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
        inc_main = self._write(
            "inc_wire/main.agni",
            """module main;
import std::meta;
import schema;

const fn record_max_bits<T: meta::Record>(): u64 {
    var bits: u64 = 0;
    const for <F: schema::Wire> (_f in meta::fields<T>()) {
        bits += F::MAX_BITS;
    }
    return bits;
}

fn check<T: meta::Record>() {
    static_assert(record_max_bits<T>() <= 112, "packet exceeds its wire budget");
}

struct Packet {
    tag: u16;
    f: schema::Field;
    a: u32;
    b: u32;
}

fn main() {
    check<Packet>();
}
""",
        )
        res_clean_chk, _ = self._check_json(inc_main, "--cache-root", str(inc_cache))
        self.assertEqual(
            res_clean_chk.returncode,
            0,
            msg=f"incremental clean check failed:\n{res_clean_chk.stdout}\n{res_clean_chk.stderr}",
        )
        self._build_and_run(inc_main, release=False, suffix="_inc_clean", cache_dir=inc_cache)

        # Edit MAX_BITS 32 -> 33 => 113 bits -> warm check and warm build MUST fail with E0835.
        orig_schema = schema_path.read_text(encoding="utf-8")
        schema_path.write_text(
            orig_schema.replace("= 32;\n", "= 33;\n")
            if "pub const Field::MAX_BITS: u64 = 32;" not in orig_schema
            else orig_schema.replace(
                "pub const Field::MAX_BITS: u64 = 32;",
                "pub const Field::MAX_BITS: u64 = 33;",
            ),
            encoding="utf-8",
        )
        res_warm_chk, data_warm_chk = self._check_json(inc_main, "--cache-root", str(inc_cache))
        self._assert_diags("inc_wire_warm_check", res_warm_chk, data_warm_chk, codes={"E0835"})
        self._assert_build_err(
            "inc_wire_warm_build",
            inc_main,
            release=False,
            cache_dir=inc_cache,
            codes={"E0835"},
        )

        # Restore 32 -> warm build PASSES again.
        schema_path.write_text(orig_schema, encoding="utf-8")
        self._build_and_run(inc_main, release=False, suffix="_inc_restored", cache_dir=inc_cache)

    # --- Topic 06.2 / FR-94: Checked wire enum conversion ---

    def test_06b_checked_wire_enum_conversion(self) -> None:
        code_ok = """module main;

interface WireEnum {
    fn Self::decode_raw(raw: u8): Self?;
    fn Self::decode_checked(raw: u8): Self? {
        return Self::decode_raw(raw);
    }
}

enum Kind: u8 impl WireEnum {
    alpha = 1,
    beta = 10,
}

fn Kind::decode_raw(raw: u8): Kind? {
    return Kind::from_raw(raw);
}

enum SignedKind: i8 {
    neg = -5,
    pos = 7,
}

fn decode_via_iface<T: WireEnum>(raw: u8): T? {
    return T::decode_checked(raw);
}

fn main() {
    let k1 = decode_via_iface<Kind>(1);
    let k10 = decode_via_iface<Kind>(10);
    let k0 = decode_via_iface<Kind>(0);
    let k2 = decode_via_iface<Kind>(2);

    if let v = k1 {
        assert(v == Kind::alpha);
    } else {
        assert(false);
    }
    if let v = k10 {
        assert(v == Kind::beta);
    } else {
        assert(false);
    }
    assert(k0 == null);
    assert(k2 == null);

    let s_neg = SignedKind::from_raw(-5);
    let s_pos = SignedKind::from_raw(7);
    let s_zero = SignedKind::from_raw(0);
    let s_m1 = SignedKind::from_raw(-1);

    if let v = s_neg {
        assert(v == SignedKind::neg);
    } else {
        assert(false);
    }
    if let v = s_pos {
        assert(v == SignedKind::pos);
    } else {
        assert(false);
    }
    assert(s_zero == null);
    assert(s_m1 == null);
}
"""
        src_ok = self._assert_check_ok("t06b_wire_enum_ok", code_ok)
        self._build_and_run(src_ok, release=False)

        # Negative checks: payload enum and unbacked enum cannot fabricate unchecked raw conversion.
        self._assert_check_err(
            "t06b_payload_enum_from_raw",
            """module main;
enum Payload {
    num { v: u8 },
    empty,
}
fn main() {
    let p = Payload::from_raw(1);
    discard p;
}
""",
        )
        self._assert_check_err(
            "t06b_unbacked_enum_from_raw",
            """module main;
enum Plain {
    a,
    b,
}
fn main() {
    let p = Plain::from_raw(0);
    discard p;
}
""",
        )
        self._assert_check_err(
            "t06b_unchecked_cast_to_backed_enum",
            """module main;
enum Kind: u8 {
    alpha = 1,
    beta = 10,
}
fn main() {
    let k = 1 as Kind;
    discard k;
}
""",
        )

    # --- Topic 06.3 / FR-92: Fixed-array wire wrapper ---

    def test_06c_fixed_array_wire_wrapper(self) -> None:
        code_ok = """module main;

interface Wire {
    const MAX_BITS: u64;
}

struct Vec3Wire: Wire {
    v: f32[3];
}
const Vec3Wire::MAX_BITS: u64 = 96;

fn encoded_array_bits<T: Wire, const N: u64>(): u64 {
    static_assert(T::MAX_BITS * N <= 1024, "encoded array exceeds wire budget");
    return T::MAX_BITS * N;
}

fn main() {
    let w = Vec3Wire { v: [1.0, 2.0, 3.0] };
    assert(w.v[0] == 1.0 && w.v[2] == 3.0);
    assert(encoded_array_bits<Vec3Wire, 1>() == 96);
    assert(encoded_array_bits<Vec3Wire, 4>() == 384);
}
"""
        src_ok = self._assert_check_ok("t06c_vec3_wire_ok", code_ok)
        self._build_and_run(src_ok, release=False)

        code_over = """module main;

interface Wire {
    const MAX_BITS: u64;
}

struct Vec3Wire: Wire {
    v: f32[3];
}
const Vec3Wire::MAX_BITS: u64 = 96;

fn encoded_array_bits<T: Wire, const N: u64>(): u64 {
    static_assert(T::MAX_BITS * N <= 1024, "encoded array exceeds wire budget");
    return T::MAX_BITS * N;
}

fn main() {
    discard encoded_array_bits<Vec3Wire, 11>();
}
"""
        self._assert_check_err("t06c_vec3_wire_over", code_over, codes={"E0835"})

    # --- Re-export vs same-name submodule (submodule wins non-pub imports) ---

    def test_fr697_reexport_vs_same_name_submodule(self) -> None:
        ws = self.tmp / "fr697_ws"
        app = ws / "app"
        dep = app / "dep"
        dep2 = app / "dep2"

        self._write(
            "fr697_ws/app/dep/agni.toml",
            '[package]\nname = "dep"\nversion = "0.1.0"\n',
        )
        self._write(
            "fr697_ws/app/dep/src/lib.agni",
            "module lib;\npub import reach::reach;\n",
        )
        self._write(
            "fr697_ws/app/dep/src/reach.agni",
            "module reach;\npub fn reach(): i32 { return 1; }\npub fn helper(): i32 { return 2; }\n",
        )

        self._write(
            "fr697_ws/app/dep2/agni.toml",
            '[package]\nname = "dep2"\nversion = "0.1.0"\n',
        )
        self._write(
            "fr697_ws/app/dep2/src/lib.agni",
            "module lib;\n",
        )
        self._write(
            "fr697_ws/app/dep2/src/sub.agni",
            "module sub;\npub fn val(): i32 { return 7; }\n",
        )

        manifest = self._write(
            "fr697_ws/app/agni.toml",
            '[package]\nname = "app"\nversion = "0.1.0"\nentry = "src/main.agni"\n\n'
            '[dependencies]\ndep = { path = "dep" }\ndep2 = { path = "dep2" }\n',
        )
        main_path = self._write("fr697_ws/app/src/main.agni", "module main;\nfn main() {}\n")

        fetch = self._run(["fetch", "--manifest-path", str(manifest)], cwd=app)
        self.assertEqual(
            fetch.returncode,
            0,
            msg=f"agni fetch failed:\n{fetch.stdout}\n{fetch.stderr}",
        )

        cases = (
            (
                "grouped_and_explicit_member",
                """module main;
import dep::{reach};
import dep::reach::helper;

fn main() {
    assert(reach::reach() == 1 && helper() == 2);
}
""",
            ),
            (
                "submodule_member_calls",
                """module main;
import dep::reach;

fn main() {
    assert(reach::reach() == 1 && reach::helper() == 2);
}
""",
            ),
            (
                "unexported_submodule_import",
                """module main;
import dep2::sub;

fn main() {
    assert(sub::val() == 7);
}
""",
            ),
        )

        for label, main_code in cases:
            main_path.parent.mkdir(parents=True, exist_ok=True)
            main_path.write_text(main_code, encoding="utf-8")

            chk, _ = self._check_manifest_json(manifest)
            self.assertEqual(
                chk.returncode,
                0,
                msg=f"{label} check failed:\n{chk.stdout}\n{chk.stderr}",
            )

            exe = self.tmp / f"fr697_{label}{EXE}"
            bld = self._run(["build", "--manifest-path", str(manifest), "-o", str(exe)])
            self.assertEqual(
                bld.returncode,
                0,
                msg=f"{label} build failed:\n{bld.stdout}\n{bld.stderr}",
            )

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
            self.assertEqual(
                run.returncode,
                0,
                msg=f"{label} run exit={run.returncode}:\n{run.stdout}\n{run.stderr}",
            )

        main_path.write_text(
            "module main;\nimport dep::reach;\nfn main() { assert(reach() == 1); }\n",
            encoding="utf-8",
        )
        chk_neg, data_neg = self._check_manifest_json(manifest)
        report_neg = (
            json.loads(data_neg["compiler_report_json"])
            if isinstance(data_neg.get("compiler_report_json"), str)
            else data_neg
        )
        self._assert_diags("plain_call_refused_as_module", chk_neg, report_neg, codes={"E0100"})

    # --- Submodule vs same-name parent export import resolution ---

    def _run_import_case(
        self,
        name: str,
        files: dict[str, str],
        *,
        run_binary: bool = True,
        expect_err_codes: set[str] | None = None,
    ) -> None:
        base = f"submod_import/{name}"
        self._write(
            f"{base}/agni.toml",
            '[package]\nname = "app"\nversion = "0.1.0"\nentry = "src/main.agni"\n',
        )
        main_path: Path | None = None
        for rel, code in files.items():
            written = self._write(f"{base}/src/{rel}.agni", code)
            if rel == "main":
                main_path = written
        assert main_path is not None

        chk, data = self._check_json(main_path)
        if expect_err_codes is not None:
            self._assert_diags(name, chk, data, codes=expect_err_codes)
            return
        self.assertEqual(
            chk.returncode,
            0,
            msg=f"{name} check failed:\n{chk.stdout}\n{chk.stderr}\n{data}",
        )
        if run_binary:
            self._build_and_run(
                main_path,
                release=False,
                suffix=f"_{name}",
                cache_dir=self.tmp / f"cache_{name}",
            )

    def test_submodule_vs_parent_export_imports(self) -> None:
        parent = "module kdf;\npub fn mix(x: i32): i32 { return x; }\n"
        child = (
            "module kdf::mix;\n"
            "pub fn mix(x: i32): i32 { return x + 1; }\n"
            "pub fn other(x: i32): i32 { return x + 2; }\n"
        )
        reexport = "module kdf;\npub import kdf::deep::mix;\n"
        deep = "module kdf::deep;\npub fn mix(x: i32): i32 { return x + 5; }\n"
        typed = (
            "module kdf;\n"
            "pub struct mix: Copy { v: i32; }\n"
            "pub fn mix::two(x: i32): i32 { return x + 7; }\n"
        )
        child_two = "module kdf::mix;\npub fn two(x: i32): i32 { return x + 1; }\n"

        cases: tuple[tuple[str, dict[str, str], bool, set[str] | None], ...] = (
            (
                "std_alias",
                {
                    "main": (
                        "module main;\n"
                        "import std::crypto::kdf::pbkdf2 as kdf_pbkdf2;\n"
                        "fn main() { let f = kdf_pbkdf2::pbkdf2; discard f; }\n"
                    ),
                },
                False,
                None,
            ),
            (
                "std_no_alias",
                {
                    "main": (
                        "module main;\n"
                        "import std::crypto::kdf::pbkdf2;\n"
                        "fn main() { let f = pbkdf2::pbkdf2; discard f; }\n"
                    ),
                },
                False,
                None,
            ),
            (
                "child_alias",
                {
                    "main": (
                        "module main;\n"
                        "import kdf::mix as k;\n"
                        "fn main() { assert(k::mix(1) == 2); }\n"
                    ),
                    "kdf": parent,
                    "kdf/mix": child,
                },
                True,
                None,
            ),
            (
                "child_alias_other",
                {
                    "main": (
                        "module main;\n"
                        "import kdf::mix as k;\n"
                        "fn main() { assert(k::other(1) == 3); }\n"
                    ),
                    "kdf": parent,
                    "kdf/mix": child,
                },
                True,
                None,
            ),
            (
                "child_alias_function",
                {
                    "main": (
                        "module main;\n"
                        "import kdf::mix as k;\n"
                        "fn main() { assert(k(1) == 1); }\n"
                    ),
                    "kdf": parent,
                    "kdf/mix": child,
                },
                False,
                {"E0100"},
            ),
            (
                "child_no_alias",
                {
                    "main": (
                        "module main;\n"
                        "import kdf::mix;\n"
                        "fn main() { assert(mix::mix(1) == 2); }\n"
                    ),
                    "kdf": parent,
                    "kdf/mix": child,
                },
                True,
                None,
            ),
            (
                "child_no_function",
                {
                    "main": (
                        "module main;\n"
                        "import kdf::mix as k;\n"
                        "fn main() { assert(k::mix(1) == 2); }\n"
                    ),
                    "kdf": "module kdf;\npub fn no(x: i32): i32 { return x; }\n",
                    "kdf/mix": child,
                },
                True,
                None,
            ),
            (
                "both_uses",
                {
                    "main": (
                        "module main;\n"
                        "import kdf::mix as k;\n"
                        "fn main() { assert(k::mix(1) == 2 && k(1) == 1); }\n"
                    ),
                    "kdf": parent,
                    "kdf/mix": child,
                },
                False,
                {"E0100"},
            ),
            (
                "reexport_path",
                {
                    "main": (
                        "module main;\n"
                        "import kdf::mix;\n"
                        "fn main() { assert(mix::mix(1) == 2); }\n"
                    ),
                    "kdf": reexport,
                    "kdf/deep": deep,
                    "kdf/mix": child,
                },
                True,
                None,
            ),
            (
                "reexport_plain",
                {
                    "main": (
                        "module main;\n"
                        "import kdf::mix;\n"
                        "fn main() { assert(mix(1) == 6); }\n"
                    ),
                    "kdf": reexport,
                    "kdf/deep": deep,
                    "kdf/mix": child,
                },
                False,
                {"E0100"},
            ),
            (
                "type_or_module",
                {
                    "main": (
                        "module main;\n"
                        "import kdf::mix;\n"
                        "fn main() { assert(mix::two(1) == 2); }\n"
                    ),
                    "kdf": typed,
                    "kdf/mix": child_two,
                },
                True,
                None,
            ),
        )

        for name, files, run_binary, expect_err_codes in cases:
            with self.subTest(case=name):
                self._run_import_case(
                    name,
                    files,
                    run_binary=run_binary,
                    expect_err_codes=expect_err_codes,
                )

    def test_submodule_vs_parent_export_edge_cases(self) -> None:
        cases: tuple[tuple[str, dict[str, str]], ...] = (
            (
                "type_or_module_reexport",
                {
                    "other": (
                        "module other;\n"
                        "pub struct mix: Copy { v: i32; }\n"
                        "pub fn mix::two(x: i32): i32 { return x + 7; }\n"
                    ),
                    "kdf": "module kdf;\npub import other::mix;\n",
                    "kdf/mix": "module kdf::mix;\npub fn two(x: i32): i32 { return x + 1; }\n",
                    "main": (
                        "module main;\n"
                        "import kdf::mix;\n"
                        "fn main() { assert(mix::two(1) == 2); }\n"
                    ),
                },
            ),
            (
                "const_collision_submodule",
                {
                    "kdf": "module kdf;\npub const mix: i32 = 99;\n",
                    "kdf/mix": "module kdf::mix;\npub fn two(): i32 { return 2; }\n",
                    "main": (
                        "module main;\n"
                        "import kdf::mix;\n"
                        "fn main() { assert(mix::two() == 2); }\n"
                    ),
                },
            ),
            (
                "parent_imports_child_no_cycle",
                {
                    "kdf": (
                        "module kdf;\n"
                        "import kdf::mix as sub;\n"
                        "pub fn mix(x: i32): i32 { return sub::helper(x); }\n"
                    ),
                    "kdf/mix": (
                        "module kdf::mix;\n"
                        "pub fn mix(x: i32): i32 { return x + 1; }\n"
                        "pub fn helper(x: i32): i32 { return x + 10; }\n"
                    ),
                    "main": (
                        "module main;\n"
                        "import kdf::mix as k;\n"
                        "fn main() { assert(k::mix(1) == 2); }\n"
                    ),
                },
            ),
            (
                "child_imports_parent_no_cycle",
                {
                    "kdf": (
                        "module kdf;\n"
                        "pub fn mix(x: i32): i32 { return x + 10; }\n"
                        "pub fn base(): i32 { return 5; }\n"
                    ),
                    "kdf/mix": (
                        "module kdf::mix;\n"
                        "import kdf;\n"
                        "pub fn mix(x: i32): i32 { return kdf::base() + x; }\n"
                    ),
                    "main": (
                        "module main;\n"
                        "import kdf::mix as k;\n"
                        "fn main() { assert(k::mix(1) == 6); }\n"
                    ),
                },
            ),
            (
                "pub_import_parent_type_still_reexports",
                {
                    "kdf": "module kdf;\npub struct mix: Copy { pub v: i32; }\n",
                    "kdf/mix": "module kdf::mix;\npub fn helper(): i32 { return 0; }\n",
                    "facade": "module facade;\npub import kdf::mix;\n",
                    "main": (
                        "module main;\n"
                        "import facade::mix;\n"
                        "fn main() { let m = mix { v: 3 }; assert(m.v == 3); }\n"
                    ),
                },
            ),
            (
                "imported_const_and_static_field_access",
                {
                    "dep": (
                        "module dep;\n"
                        "pub struct Pt: Copy { pub x: i32; }\n"
                        "pub const ORIGIN: Pt = Pt { x: 7 };\n"
                        "pub static SHARED: Pt = Pt { x: 9 };\n"
                    ),
                    "main": (
                        "module main;\n"
                        "import dep::ORIGIN;\n"
                        "import dep::SHARED;\n"
                        "fn main() {\n"
                        "    assert(ORIGIN.x == 7 && dep::ORIGIN.x == 7 && SHARED.x == 9 && dep::SHARED.x == 9);\n"
                        "}\n"
                    ),
                },
            ),
            (
                "facade_reexport_back_alias",
                {
                    "main": (
                        "module main;\n"
                        "import kdf::mix;\n"
                        "fn main() { assert(mix::two(1) == 3); }\n"
                    ),
                    "kdf": "module kdf;\npub import other::mix;\n",
                    "other": (
                        "module other;\n"
                        "import kdf::mix as m;\n"
                        "pub fn mix(x: i32): i32 { return x + 9; }\n"
                    ),
                    "kdf/mix": "module kdf::mix;\npub fn two(x: i32): i32 { return x + 2; }\n",
                },
            ),
            (
                "facade_reexport_back_child",
                {
                    "main": (
                        "module main;\n"
                        "import kdf::mix;\n"
                        "fn main() { assert(mix::two(1) == 3); }\n"
                    ),
                    "kdf": "module kdf;\npub import other::mix;\n",
                    "other": (
                        "module other;\n"
                        "import kdf::mix;\n"
                        "pub fn mix(x: i32): i32 { return x + 9; }\n"
                    ),
                    "kdf/mix": "module kdf::mix;\npub fn two(x: i32): i32 { return x + 2; }\n",
                },
            ),
            (
                "facade_reexport_back_parent",
                {
                    "main": (
                        "module main;\n"
                        "import kdf::mix;\n"
                        "fn main() { assert(mix::two(1) == 3); }\n"
                    ),
                    "kdf": "module kdf;\npub import other::mix;\n",
                    "other": (
                        "module other;\n"
                        "import kdf;\n"
                        "pub fn mix(x: i32): i32 { return x + 9; }\n"
                    ),
                    "kdf/mix": "module kdf::mix;\npub fn two(x: i32): i32 { return x + 2; }\n",
                },
            ),
            (
                "facade_reexport_back_main",
                {
                    "main": (
                        "module main;\n"
                        "import kdf::mix;\n"
                        "fn main() { assert(mix::two(1) == 3); }\n"
                    ),
                    "kdf": "module kdf;\npub import other::mix;\n",
                    "other": (
                        "module other;\n"
                        "import main;\n"
                        "pub fn mix(x: i32): i32 { return x + 9; }\n"
                    ),
                    "kdf/mix": "module kdf::mix;\npub fn two(x: i32): i32 { return x + 2; }\n",
                },
            ),
        )

        for name, files in cases:
            with self.subTest(case=name):
                self._run_import_case(name, files, run_binary=True)

        # Verify parent `pub const mix` is not dual-bound into imported symbols.
        with self.subTest(case="const_collision_match_not_dual_bound"):
            self._run_import_case(
                "const_collision_match_not_dual_bound",
                {
                    "kdf": "module kdf;\npub const mix: i32 = 99;\n",
                    "kdf/mix": "module kdf::mix;\npub fn two(): i32 { return 2; }\n",
                    "main": (
                        "module main;\n"
                        "import kdf::mix;\n"
                        "fn main() {\n"
                        "    let x: i32 = 1;\n"
                        "    match x {\n"
                        "        mix => { assert(mix == 1); }\n"
                        "    };\n"
                        "}\n"
                    ),
                },
                run_binary=False,
                expect_err_codes={"E0100"},
            )

        # Real import cycles are still rejected with E0901.
        with self.subTest(case="two_module_cycle"):
            self._run_import_case(
                "two_module_cycle",
                {
                    "main": "module main;\nimport a;\nfn main() { assert(a::f() == 1); }\n",
                    "a": "module a;\nimport b;\npub fn f(): i32 { return b::g(); }\n",
                    "b": "module b;\nimport a;\npub fn g(): i32 { return 2; }\n",
                },
                run_binary=False,
                expect_err_codes={"E0901"},
            )


if __name__ == "__main__":
    unittest.main()
