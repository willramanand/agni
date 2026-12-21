"""Stage F1 executable and compile-fail tests (Edition 3 §5.10, V01-V11 default parameter values)."""
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

AGNI_EXE = Path(sys.argv[1]).resolve()
WORK_ROOT = Path(sys.argv[2]).resolve()
WORK_ROOT.mkdir(parents=True, exist_ok=True)
ENV_BASE = {
    "AGNI_DAEMON": "off",
    "AGNI_COLOR": "never",
    "AGNI_DIAGNOSTIC_STYLE": "plain",
    "AGNI_STD_CACHE": "off",
}


def run_cmd(exe, *args, cwd=None, env=None, expected=0):
    merged = {k: v for k, v in os.environ.items() if k not in {"AGNI_BUILD_DIR", "AGNI_CACHE_DIR"}}
    merged.update(ENV_BASE)
    if env:
        merged.update(env)
    proc = subprocess.run(
        [str(exe), *(str(a) for a in args)],
        cwd=str(cwd) if cwd else None,
        env=merged,
        capture_output=True,
        text=True,
    )
    if expected is not None:
        assert proc.returncode == expected, (
            f"{Path(exe).name} {' '.join(str(a) for a in args)} exited {proc.returncode} "
            f"(expected {expected}):\nSTDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}"
        )
    return proc


class OoStageF1Tests(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="agni-oo-f1-", dir=str(WORK_ROOT)))
        self.cache = self.tmp / "cache"

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def write_file(self, rel, text):
        p = self.tmp / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(text, encoding="utf-8")
        return p

    def check_ok(self, src, extra=()):
        return run_cmd(
            AGNI_EXE,
            "check",
            src,
            "--language=2026",
            "--cache-root",
            self.cache,
            *extra,
            expected=0,
        )

    def check_fail(self, src, extra=(), code=None, contains=None, contains_all=(), regex=None):
        proc = run_cmd(
            AGNI_EXE,
            "check",
            src,
            "--language=2026",
            "--cache-root",
            self.cache,
            *extra,
            expected=1,
        )
        if code is not None:
            self.assertIn(f"error {code}:", proc.stderr)
        if contains is not None:
            self.assertIn(contains, proc.stderr)
        for needle in contains_all:
            self.assertIn(needle, proc.stderr)
        if regex is not None:
            self.assertRegex(proc.stderr, regex)
        return proc

    def build_and_run(self, src, extra=(), expected_rc=0, suffix=""):
        exe = self.tmp / (src.stem + suffix + (".exe" if os.name == "nt" else ""))
        run_cmd(
            AGNI_EXE,
            "build",
            src,
            "--language=2026",
            "--cache-root",
            self.cache,
            "-o",
            exe,
            *extra,
            expected=0,
        )
        return run_cmd(exe, cwd=self.tmp, expected=expected_rc)

    # ------------------------------------------------------------------
    # V01: Verbatim §5.10 in_range + all-defaulted zero-arg function
    # ------------------------------------------------------------------
    def test_v01_in_range_and_all_defaulted_zero_arg(self):
        src = self.write_file(
            "v01_ok.agni",
            """module v01_ok;
const MAX_SCORE: i32 = 100;

fn in_range(value: i32, low: i32 = 0, high: i32 = MAX_SCORE): bool {
    return value >= low && value <= high;
}

fn configure(width: i32 = 800, height: i32 = 600): i32 {
    return width * 1000 + height;
}

fn main(): i32 {
    if (!in_range(75)) { return 1; }
    if (in_range(120)) { return 2; }
    if (!in_range(75, 50)) { return 3; }
    if (in_range(25, 50)) { return 4; }
    if (!in_range(75, 50, 80)) { return 5; }
    if (in_range(90, 50, 80)) { return 6; }
    if (configure() != 800600) { return 7; }
    if (configure(1024) != 1024600) { return 8; }
    if (configure(1024, 768) != 1024768) { return 9; }
    return 0;
}
""",
        )
        self.build_and_run(src, expected_rc=0)

    # ------------------------------------------------------------------
    # V02: Non-trailing, defaulted receiver, missing init, arity range,
    #      named arg, `_` value arg, recovery of next declaration
    # ------------------------------------------------------------------
    def test_v02_syntax_and_arity_diagnostics_and_recovery(self):
        non_trailing = self.write_file(
            "v02_non_trailing.agni",
            """module v02_non_trailing;
fn bad(a: i32 = 1, b: i32): i32 => a + b;
fn recovered(): i32 => 42;
fn main(): i32 => recovered();
""",
        )
        self.check_fail(
            non_trailing,
            code="E0003",
            contains="required parameter 'b' cannot follow a parameter with a default value ('a')",
        )

        # Defaulted receiver
        def_recv = self.write_file(
            "v02_def_recv.agni",
            """module v02_def_recv;
struct S { x: i32; }
fn S.get(self: &S = null): i32 => 0;
fn main(): i32 => 0;
""",
        )
        self.check_fail(
            def_recv,
            code="E0003",
            contains="the 'self' receiver cannot declare a default value",
        )

        # Missing initializer after `=`
        miss_init = self.write_file(
            "v02_miss_init.agni",
            """module v02_miss_init;
fn bad(a: i32 = ): i32 => a;
fn good(): i32 => 1;
fn main(): i32 => good();
""",
        )
        self.check_fail(miss_init, code="E0003", contains="parameter defaults must be")

        # Insufficient args (assert range message `1..3` or `1 to 3`)
        too_few = self.write_file(
            "v02_too_few.agni",
            """module v02_too_few;
fn in_range(value: i32, low: i32 = 0, high: i32 = 100): bool => value >= low && value <= high;
fn main(): i32 {
    if (in_range()) { return 1; }
    return 0;
}
""",
        )
        self.check_fail(too_few, code="E0102", regex=r"1(\.\.| to |-)3")

        # Excess args (assert range message `1..3` or `1 to 3`)
        too_many = self.write_file(
            "v02_too_many.agni",
            """module v02_too_many;
fn in_range(value: i32, low: i32 = 0, high: i32 = 100): bool => value >= low && value <= high;
fn main(): i32 {
    if (in_range(1, 2, 3, 4)) { return 1; }
    return 0;
}
""",
        )
        self.check_fail(too_many, code="E0102", regex=r"1(\.\.| to |-)3")

        # Named argument rejected
        named = self.write_file(
            "v02_named.agni",
            """module v02_named;
fn in_range(value: i32, low: i32 = 0, high: i32 = 100): bool => value >= low && value <= high;
fn main(): i32 {
    if (in_range(75, high: 50)) { return 1; }
    return 0;
}
""",
        )
        self.check_fail(named, code="E0003", contains=":")

        # `_` as value arg rejected
        us_arg = self.write_file(
            "v02_us_arg.agni",
            """module v02_us_arg;
fn in_range(value: i32, low: i32 = 0, high: i32 = 100): bool => value >= low && value <= high;
fn main(): i32 {
    if (in_range(75, _, 50)) { return 1; }
    return 0;
}
""",
        )
        self.check_fail(us_arg, code="E0102", contains="'_' cannot be used as a value argument")

        # Recovery: syntax error in `bad` must emit diagnostics for BOTH `bad` AND `next_decl`
        recovery = self.write_file(
            "v02_recovery.agni",
            """module v02_recovery;
fn bad(a: i32 = 1, b: i32): i32 => a + b;
fn next_decl(): i32 {
    let x: bool = 123;
    return 0;
}
fn main(): i32 => 0;
""",
        )
        proc = self.check_fail(
            recovery,
            code="E0003",
            contains="required parameter 'b' cannot follow a parameter with a default value ('a')",
        )
        self.assertIn("error E0102:", proc.stderr)
        self.assertIn("bool", proc.stderr)
        self.assertRegex(proc.stderr, r"v02_recovery\.agni:4:")

    # ------------------------------------------------------------------
    # V03: Valid default forms, shadowing, explicit zero/false/null overrides
    # ------------------------------------------------------------------
    def test_v03_valid_default_forms_shadowing_and_overrides(self):
        self.write_file(
            "v03_defs.agni",
            """module v03_defs;
pub const LIMIT: i32 = 50;
pub enum Mode: Copy { fast, safe }
""",
        )
        src = self.write_file(
            "v03_main.agni",
            """module v03_main;
import v03_defs;
const MAX_SCORE: i32 = 100;

fn check_i8(v: i8 = -128): i8 => v;
fn check_i32_min(v: i32 = -2147483648): i32 => v;
fn check_limit(v: i32 = v03_defs::LIMIT): i32 => v;
fn check_mode(m: v03_defs::Mode = v03_defs::Mode::safe): bool {
    return match m {
        .fast => false,
        .safe => true,
    };
}
fn check_opt(x: i32? = null): i32 => x ?? 7;
fn check_score(s: i32 = MAX_SCORE): i32 => s;
fn check_flag(b: bool = true): bool => b;
fn check_nonzero(n: i32 = 99): i32 => n;
fn check_opt_some(x: i32? = 42): i32 => x ?? -1;

fn main(): i32 {
    if (check_i8() != -128) { return 1; }
    if (check_i32_min() != -2147483648) { return 2; }
    if (check_limit() != 50) { return 3; }
    if (!check_mode()) { return 4; }
    if (check_mode(.fast)) { return 5; }
    if (check_opt() != 7) { return 6; }
    {
        let MAX_SCORE = 5;
        if (check_score() != 100) { return 7; }
    }
    if (check_nonzero(0) != 0) { return 8; }
    if (check_flag(false)) { return 9; }
    if (check_opt_some(null) != -1) { return 10; }
    return 0;
}
""",
        )
        self.build_and_run(src, extra=("--module-root", self.tmp), expected_rc=0)

    # ------------------------------------------------------------------
    # V04: Invalid default expressions rejected on BOTH unused decls
    #      AND fully supplied calls
    # ------------------------------------------------------------------
    def test_v04_invalid_defaults_unused_and_fully_supplied(self):
        invalid_cases = (
            ("u8_overflow", "", "fn f(a: u8 = 256): u8 => a;", "let _ = f(1);", "E0102", "outside the range of 'u8'"),
            ("wrong_type", "", "fn f(a: i32 = true): i32 => a;", "let _ = f(1);", "E0102", "bool"),
            ("unknown_name", "", "fn f(a: i32 = NO_SUCH): i32 => a;", "let _ = f(1);", "E0100", "unknown constant or enum variant 'NO_SUCH'"),
            ("cycle_const", "const A: i32 = B; const B: i32 = A;", "fn f(a: i32 = A): i32 => a;", "let _ = f(1);", None, r"error E0(100|102):.*(cyclic|cycle|unknown|constant)"),
            ("ref_self", "struct S { x: i32; }", "fn S.f(self: &S, a: i32 = self.x): i32 => a;", "let s = S { x: 1 }; let _ = s.f(2);", "E0003", "parameter defaults must be a literal"),
            ("earlier_param", "", "fn f(x: i32, a: i32 = x): i32 => a;", "let _ = f(1, 2);", "E0102", "cannot reference parameter 'x'"),
            ("later_param", "", "fn f(a: i32 = b, b: i32 = 1): i32 => a + b;", "let _ = f(1, 2);", "E0102", "cannot reference parameter 'b'"),
            ("static_var", "static SV: i32 = 5;", "fn f(a: i32 = SV): i32 => a;", "let _ = f(1);", "E0102", "non-constant global"),
            ("call_expr", "fn helper(): i32 => 5;", "fn f(a: i32 = helper()): i32 => a;", "let _ = f(1);", "E0003", "parameter defaults must be"),
            ("inline_arith", "", "fn f(a: i32 = 1 + 2): i32 => a;", "let _ = f(1);", "E0003", "parameter defaults must be"),
        )
        for label, prelude, decl, call_stmt, code, msg in invalid_cases:
            unused = self.write_file(
                f"v04_{label}_unused.agni",
                f"""module v04_{label}_unused;
{prelude}
{decl}
fn main(): i32 => 0;
""",
            )
            if code is None:
                self.check_fail(unused, regex=msg)
            else:
                self.check_fail(unused, code=code, contains=msg)

            supplied = self.write_file(
                f"v04_{label}_supplied.agni",
                f"""module v04_{label}_supplied;
{prelude}
{decl}
fn main(): i32 {{
    {call_stmt}
    return 0;
}}
""",
            )
            if code is None:
                self.check_fail(supplied, regex=msg)
            else:
                self.check_fail(supplied, code=code, contains=msg)

    # ------------------------------------------------------------------
    # V05: Defaults + params, closures, extern C fn / variadic; ordinary params ok
    # ------------------------------------------------------------------
    def test_v05_params_closures_and_extern_c_rejected(self):
        cases = (
            ("default_then_params", "fn f(a: i32 = 1, params xs: Slice<i32>): i32 => a;", "E0003", "params"),
            ("params_then_default", "fn f(params xs: Slice<i32>, a: i32 = 1): i32 => a;", "E0124", "a `params` parameter must be the last parameter"),
            ("default_on_params", "fn f(params xs: Slice<i32> = null): i32 => 0;", "E0003", "a `params` parameter cannot declare a default value"),
            ("closure_default", "fn main(): i32 { let g = fn(x: i32 = 1): i32 => x; return 0; }", "E0003", "closures cannot declare parameter defaults"),
            ("extern_c_default", "extern C fn c_foo(x: c_int = 1): c_int;", "E0003", "foreign ABI functions cannot declare parameter defaults"),
            ("extern_c_variadic_default", "extern C fn c_var(x: c_int = 1, ...): c_int;", "E0003", "foreign ABI functions cannot declare parameter defaults"),
        )
        for label, code_body, code, msg in cases:
            if "fn main" in code_body:
                text = f"module v05_{label};\n{code_body}\n"
            else:
                text = f"module v05_{label};\n{code_body}\nfn main(): i32 => 0;\n"
            src = self.write_file(f"v05_{label}.agni", text)
            self.check_fail(src, code=code, contains=msg)

        ordinary_params = self.write_file(
            "v05_ordinary_params.agni",
            """module v05_ordinary_params;
fn sum_all(params xs: Slice<i32>): i32 {
    var total = 0;
    for (x in xs) {
        total += *x;
    }
    return total;
}
fn main(): i32 {
    return sum_all(1, 2, 3, 4) - 10;
}
""",
        )
        self.build_and_run(ordinary_params, expected_rc=0)

    # ------------------------------------------------------------------
    # V06: All call kinds, side-effect order, single evaluation, fallible & async
    # ------------------------------------------------------------------
    def test_v06_all_call_kinds_eval_order_fallible_and_async(self):
        self.write_file(
            "v06_lib.agni",
            """module v06_lib;
pub fn imported_add(a: i32, b: i32 = 10): i32 => a + b;
""",
        )
        src = self.write_file(
            "v06_main.agni",
            """module v06_main;
import v06_lib;

enum CalcErr { bad }
struct Counter { val: i32; }
fn Counter::make(v: i32 = 7): Counter => Counter { val: v };
fn Counter.shared_add(n: i32 = 3): i32 => self.val + n;
mut fn Counter.excl_add(n: i32 = 4) { self.val += n; }
move fn Counter.into_sum(n: i32 = 5): i32 => self.val + n;

fn free_add(a: i32, b: i32 = 2): i32 => a + b;
fn fallible_add(a: i32, b: i32 = 6): i32 fails CalcErr {
    if (a < 0) { return err(.bad); }
    return ok(a + b);
}
async fn async_add(a: i32, b: i32 = 8): i32 => a + b;

fn tick(log: &mut i32, digit: i32): i32 {
    *log = *log * 10 + digit;
    return digit;
}
fn ordered(a: i32, b: i32 = 9, c: i32 = 1): i32 => a * 100 + b * 10 + c;

async fn main(): i32 {
    if (free_add(5) != 7) { return 1; }
    if (v06_lib::imported_add(5) != 15) { return 2; }
    var c: Counter = .make();
    if (c.val != 7) { return 3; }
    if (c.shared_add() != 10) { return 4; }
    c.excl_add();
    if (c.val != 11) { return 5; }
    if (Counter::shared_add(&c) != 14) { return 6; }
    let moved = (move c).into_sum();
    if (moved != 16) { return 7; }

    var log = 0;
    let r = ordered(tick(&mut log, 2), tick(&mut log, 3));
    if (r != 231 || log != 23) { return 8; }

    match fallible_add(4) {
        ok(v) => { if (v != 10) { return 9; } },
        err(_) => { return 10; },
    }
    if (await async_add(4) != 12) { return 11; }
    return 0;
}
""",
        )
        self.build_and_run(src, extra=("--module-root", self.tmp), expected_rc=0)

    # ------------------------------------------------------------------
    # V07: Interface / conformance defaults rejected even when all args supplied;
    #      separate helper and unrelated method allowed; incremental add/remove
    # ------------------------------------------------------------------
    def test_v07_interface_conformance_rejects_and_helpers_allowed(self):
        cases = (
            (
                "iface_req_no_body",
                """interface Drawable { fn draw(scale: f32 = 1.0); }
fn main(): i32 => 0;""",
                "E0003",
                "interface requirements cannot declare parameter defaults",
            ),
            (
                "iface_req_with_body",
                """interface Drawable { fn draw(scale: f32 = 1.0) {} }
fn main(): i32 => 0;""",
                "E0003",
                "interface requirements cannot declare parameter defaults",
            ),
            (
                "concrete_impl",
                """interface Drawable { fn draw(scale: f32); }
struct Sprite: Drawable { id: i32; }
fn Sprite.draw(scale: f32 = 1.0) {}
fn main(): i32 {
    let s = Sprite { id: 1 };
    s.draw(2.0);
    return 0;
}""",
                "E0413",
                "parameter default on 'scale'",
            ),
            (
                "assoc_impl",
                """interface Maker { fn Self::make(n: i32): Self; }
struct Item: Maker { n: i32; }
fn Item::make(n: i32 = 1): Item => Item { n };
fn main(): i32 {
    let _ = Item::make(2);
    return 0;
}""",
                "E0413",
                "parameter default on 'n'",
            ),
            (
                "inherited_req",
                """interface Base { fn ping(n: i32); }
interface Child: Base {}
struct Node: Child { id: i32; }
fn Node.ping(n: i32 = 1) {}
fn main(): i32 {
    let n = Node { id: 1 };
    n.ping(2);
    return 0;
}""",
                "E0413",
                "parameter default on 'n'",
            ),
            (
                "override_default",
                """interface Base { fn ping(n: i32) {} }
struct Node: Base { id: i32; }
fn Node.ping(n: i32 = 1) {}
fn main(): i32 {
    let n = Node { id: 1 };
    n.ping(2);
    return 0;
}""",
                "E0413",
                "parameter default on 'n'",
            ),
            (
                "qualified_conformance",
                """interface A { fn get(x: i32); }
interface B { fn get(x: i32); }
struct S: A, B { v: i32; }
fn S::A.get(x: i32 = 1) {}
fn S::B.get(x: i32) {}
fn main(): i32 {
    return 0;
}""",
                "E0413",
                "parameter default on 'x'",
            ),
            (
                "conditional_conformance",
                """interface Show { fn show(n: i32); }
struct Wrap<T> { v: T; }
Wrap<T: Show> impl Show;
fn Wrap<T: Show>.show(n: i32 = 1) {}
fn main(): i32 => 0;""",
                "E0413",
                "parameter default on 'n'",
            ),
        )
        for label, body, code, msg in cases:
            src = self.write_file(f"v07_{label}.agni", f"module v07_{label};\n{body}\n")
            self.check_fail(src, code=code, contains=msg)

        # Separate helper + unrelated same-named method allowed
        allowed = self.write_file(
            "v07_allowed.agni",
            """module v07_allowed;
interface Drawable { fn draw(scale: f32); }
struct Sprite: Drawable { id: i32; }
fn Sprite.draw(scale: f32) {}
fn Sprite.render(scale: f32 = 1.0): f32 => scale;

struct Other { id: i32; }
fn Other.draw(scale: f32 = 2.0): f32 => scale;

fn main(): i32 {
    let s = Sprite { id: 1 };
    s.draw(1.0);
    if (s.render() != 1.0) { return 1; }
    let o = Other { id: 2 };
    if (o.draw() != 2.0) { return 2; }
    return 0;
}
""",
        )
        self.build_and_run(allowed, expected_rc=0)

        # Incremental conformance add/remove
        inc = self.write_file(
            "v07_inc.agni",
            """module v07_inc;
interface Drawable { fn draw(scale: f32); }
struct Sprite { id: i32; }
fn Sprite.draw(scale: f32 = 1.0) {}
fn main(): i32 {
    let s = Sprite { id: 1 };
    s.draw();
    return 0;
}
""",
        )
        self.check_ok(inc)
        inc.write_text(
            """module v07_inc;
interface Drawable { fn draw(scale: f32); }
struct Sprite: Drawable { id: i32; }
fn Sprite.draw(scale: f32 = 1.0) {}
fn main(): i32 {
    let s = Sprite { id: 1 };
    s.draw(1.0);
    return 0;
}
""",
            encoding="utf-8",
        )
        self.check_fail(inc, code="E0413", contains="parameter default on 'scale'")
        inc.write_text(
            """module v07_inc;
interface Drawable { fn draw(scale: f32); }
struct Sprite { id: i32; }
fn Sprite.draw(scale: f32 = 1.0) {}
fn main(): i32 {
    let s = Sprite { id: 1 };
    s.draw();
    return 0;
}
""",
            encoding="utf-8",
        )
        self.check_ok(inc)

    # ------------------------------------------------------------------
    # V08: Function pointer type keeps full arity; shorter ptr/call fails
    # ------------------------------------------------------------------
    def test_v08_function_pointer_full_arity(self):
        ok_src = self.write_file(
            "v08_ok.agni",
            """module v08_ok;
fn in_range(value: i32, low: i32 = 0, high: i32 = 100): bool => value >= low && value <= high;
fn main(): i32 {
    let check: fn(i32, i32, i32): bool = in_range;
    if (!check(75, 0, 100)) { return 1; }
    if (check(75, 80, 100)) { return 2; }
    return 0;
}
""",
        )
        self.build_and_run(ok_src, expected_rc=0)

        short_ptr = self.write_file(
            "v08_short_ptr.agni",
            """module v08_short_ptr;
fn in_range(value: i32, low: i32 = 0, high: i32 = 100): bool => value >= low && value <= high;
fn main(): i32 {
    let check: fn(i32): bool = in_range;
    return 0;
}
""",
        )
        self.check_fail(short_ptr, code="E0102", contains_all=("fn(", "i32"))

        short_call = self.write_file(
            "v08_short_call.agni",
            """module v08_short_call;
fn in_range(value: i32, low: i32 = 0, high: i32 = 100): bool => value >= low && value <= high;
fn main(): i32 {
    let check: fn(i32, i32, i32): bool = in_range;
    if (check(75)) { return 1; }
    return 0;
}
""",
        )
        self.check_fail(short_call, code="E0102", contains="3")

    # ------------------------------------------------------------------
    # V09: Generic functions + defaults, prefix, expected result, phantom,
    #      unconstrained `value: T = 0` rejected
    # ------------------------------------------------------------------
    def test_v09_generic_defaults(self):
        ok_src = self.write_file(
            "v09_ok.agni",
            """module v09_ok;
fn keep<T>(value: T, enabled: bool = true): T => value;
fn pair_tag<A, B>(a: A, b: B, flag: bool = true): i32 => if (flag) { 1 } else { 0 };
struct Marker<T> { tag: i32; }
fn make_marker<T>(tag: i32 = 5): Marker<T> => Marker<T> { tag };

fn main(): i32 {
    let x = keep(42);
    let y = keep<u32>(9);
    let z: u64 = keep(7);
    let p = pair_tag<i32>(1, 2);
    let m: Marker<u32> = make_marker();
    if (x != 42 || y != 9 || z != 7 || p != 1 || m.tag != 5) { return 1; }
    return 0;
}
""",
        )
        self.build_and_run(ok_src, expected_rc=0)

        phantom_fail = self.write_file(
            "v09_phantom_fail.agni",
            """module v09_phantom_fail;
struct Marker<T> { tag: i32; }
fn make_marker<T>(tag: i32 = 5): Marker<T> => Marker<T> { tag };
fn main(): i32 {
    let m = make_marker();
    return m.tag;
}
""",
        )
        self.check_fail(phantom_fail, code="E0102", contains_all=("cannot infer", "T"))

        uncon_t = self.write_file(
            "v09_uncon_t.agni",
            """module v09_uncon_t;
fn bad<T>(value: T = 0): T => value;
fn main(): i32 => 0;
""",
        )
        self.check_fail(uncon_t, code="E0102", contains="parameter default")

    # ------------------------------------------------------------------
    # V10: Multi-module producer/consumer incremental rebuild + remove default
    # ------------------------------------------------------------------
    def test_v10_cross_module_incremental_default_update(self):
        producer = self.write_file(
            "v10_prod.agni",
            """module v10_prod;
const MAX_SCORE: i32 = 100;
pub fn in_range(value: i32, low: i32 = 0, high: i32 = MAX_SCORE): bool {
    return value >= low && value <= high;
}
""",
        )
        consumer = self.write_file(
            "v10_cons.agni",
            """module v10_cons;
import v10_prod;
fn main(): i32 {
    let d = v10_prod::in_range(95);
    let e = v10_prod::in_range(95, 0, 100);
    if (!e) { return 10; }
    if (d) { return 1; }
    return 2;
}
""",
        )
        # With MAX_SCORE = 100: both d and e are true -> exit 1
        self.build_and_run(consumer, extra=("--module-root", self.tmp), expected_rc=1, suffix="_100")

        # Update MAX_SCORE -> 90: d flips false, e stays true -> exit 2
        producer.write_text(
            """module v10_prod;
const MAX_SCORE: i32 = 90;
pub fn in_range(value: i32, low: i32 = 0, high: i32 = MAX_SCORE): bool {
    return value >= low && value <= high;
}
""",
            encoding="utf-8",
        )
        self.build_and_run(consumer, extra=("--module-root", self.tmp), expected_rc=2, suffix="_90")

        # Remove defaults -> short call in consumer must fail
        producer.write_text(
            """module v10_prod;
pub fn in_range(value: i32, low: i32, high: i32): bool {
    return value >= low && value <= high;
}
""",
            encoding="utf-8",
        )
        self.check_fail(consumer, extra=("--module-root", self.tmp), code="E0102", contains="3")

    # ------------------------------------------------------------------
    # V11: Debug & --release comparison (identical behavior, single spec)
    # ------------------------------------------------------------------
    def test_v11_debug_and_release_parity(self):
        src = self.write_file(
            "v11_parity.agni",
            """module v11_parity;
const MAX_SCORE: i32 = 100;
fn in_range(value: i32, low: i32 = 0, high: i32 = MAX_SCORE): bool {
    return value >= low && value <= high;
}
fn keep<T>(value: T, enabled: bool = true): T => value;

fn main(): i32 {
    if (in_range(75) != in_range(75, 0, 100)) { return 1; }
    if (in_range(120) != in_range(120, 0, 100)) { return 2; }
    if (in_range(25, 50) != in_range(25, 50, 100)) { return 3; }
    if (keep(33) != keep(33, true)) { return 4; }
    return 0;
}
""",
        )
        self.build_and_run(src, expected_rc=0, suffix="_debug")
        self.build_and_run(src, extra=("--release",), expected_rc=0, suffix="_release")


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0], *sys.argv[3:]], verbosity=2)
