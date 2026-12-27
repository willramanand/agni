"""Regression tests for Kiln Batch 6 Change Set D (Topic 05 / FR-28: `&(Interface + Share)`)."""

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


COMMON_IFACE = r'''interface Executor {
    fn run(x: i32): i32;
}

struct Good: Executor {
    base: i32;
}
fn Good.run(x: i32): i32 {
    return self.base + x;
}

struct Good2: Executor {
    scale: i32;
}
fn Good2.run(x: i32): i32 {
    return self.scale * x;
}

fn require_share<ref T: Share>(x: T) {
    discard move x;
}
fn require_transfer<ref T: Transfer>(x: T) {
    discard move x;
}
fn require_reload_safe<ref T: ReloadSafe>() {}
fn require_transfer_val<T: Transfer>(x: T) {
    discard move x;
}
fn id<ref T>(x: T): T from x {
    return move x;
}
'''


class KilnBatch6ShareTests(unittest.TestCase):
    def setUp(self) -> None:
        td = tempfile.TemporaryDirectory(prefix="kiln-batch6-share-")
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
    ) -> subprocess.CompletedProcess[str]:
        mode = "rel" if release else "dbg"
        exe = self.tmp / f"{src.stem}_{mode}{suffix}{EXE}"
        args = ["build", str(src), "-o", str(exe), "--cache-root", str(self.tmp / f"cache-{mode}")]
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

    def _assert_check_ok(self, name: str, code: str) -> None:
        src = self._write(f"{name}.agni", code)
        res, data = self._check_json(src)
        self.assertEqual(
            res.returncode,
            0,
            msg=f"{name} expected check ok, got rc={res.returncode}:\n{res.stdout}\n{res.stderr}",
        )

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
        self.assertNotEqual(
            res.returncode,
            0,
            msg=f"{name} expected rejection, got ok:\n{res.stdout}\n{res.stderr}",
        )
        diags = data.get("diagnostics") or []
        self.assertTrue(diags, msg=f"{name} expected diagnostics, got:\n{res.stdout}\n{res.stderr}")
        got_codes = {d.get("code") for d in diags if d.get("code")}
        if codes is not None:
            self.assertTrue(
                got_codes & codes,
                msg=f"{name}: expected one of {sorted(codes)}, got {sorted(got_codes)}\n{data}",
            )
            matching = [d for d in diags if d.get("code") in codes]
        else:
            matching = diags
        combined = "\n".join(self._diag_text(d) for d in matching)
        for needle in contains:
            self.assertIn(needle, combined, msg=f"{name}: missing {needle!r} in:\n{combined}")
        combined_lower = combined.lower()
        for bad in forbid_ci:
            self.assertNotIn(bad.lower(), combined_lower, msg=f"{name}: unexpected {bad!r} in:\n{combined}")
        return matching

    # --- 05A: Concrete shareability & non-transferable referent ---

    def test_05a_concrete_shareability_and_non_transferable_referent(self) -> None:
        # Good (Share + Transfer) coerces to &(Executor + Share), satisfies Share + Transfer
        self._assert_check_ok(
            "t05a_good_share_transfer",
            f"""module main;
{COMMON_IFACE}
fn main(): i32 {{
    let good = Good {{ base: 10 }};
    let q: &(Executor + Share) = &good;
    require_share(q);
    require_transfer(q);
    return q.run(5);
}}
""",
        )

        # &(Executor + Share) is NOT ReloadSafe
        self._assert_check_err(
            "t05a_good_not_reload_safe",
            f"""module main;
{COMMON_IFACE}
fn main(): i32 {{
    require_reload_safe<&(Executor + Share)>();
    return 0;
}}
""",
            codes={"E0863", "E0864"},
            contains=("ReloadSafe",),
        )

        # BadPtr (holds optional raw pointer u8*?) rejected with E0863 naming BadPtr/raw and NOT suggesting unsafe
        self._assert_check_err(
            "t05a_bad_ptr",
            f"""module main;
{COMMON_IFACE}
struct BadPtr: Executor {{
    raw: u8*?;
}}
fn BadPtr.run(x: i32): i32 {{
    return x;
}}
fn main(): i32 {{
    let bad = BadPtr {{ raw: null }};
    let q: &(Executor + Share) = &bad;
    return q.run(1);
}}
""",
            codes={"E0863"},
            contains=("BadPtr",),
            forbid_ci=("unsafe",),
        )

        # BadOptOut (explicit impl not Share) rejected with E0863 naming BadOptOut and NOT suggesting unsafe
        self._assert_check_err(
            "t05a_bad_optout",
            f"""module main;
{COMMON_IFACE}
struct BadOptOut: Executor {{
    v: i32;
}}
BadOptOut impl not Share;
fn BadOptOut.run(x: i32): i32 {{
    return self.v + x;
}}
fn main(): i32 {{
    let bad = BadOptOut {{ v: 7 }};
    let q: &(Executor + Share) = &bad;
    return q.run(1);
}}
""",
            codes={"E0863"},
            contains=("BadOptOut",),
            forbid_ci=("unsafe",),
        )

        # SharedOnly (Share, NOT Transfer): value itself fails Transfer, &(Executor + Share) passes both
        self._assert_check_ok(
            "t05a_shared_only_ref_passes",
            f"""module main;
{COMMON_IFACE}
struct SharedOnly: Executor {{
    v: i32;
}}
SharedOnly impl not Transfer;
fn SharedOnly.run(x: i32): i32 {{
    return self.v + x;
}}
fn main(): i32 {{
    let s = SharedOnly {{ v: 20 }};
    let q: &(Executor + Share) = &s;
    require_share(q);
    require_transfer(q);
    return q.run(2);
}}
""",
        )
        self._assert_check_err(
            "t05a_shared_only_val_fails_transfer",
            f"""module main;
{COMMON_IFACE}
struct SharedOnly: Executor {{
    v: i32;
}}
SharedOnly impl not Transfer;
fn SharedOnly.run(x: i32): i32 {{
    return self.v + x;
}}
fn main(): i32 {{
    let s = SharedOnly {{ v: 20 }};
    require_transfer_val(s);
    return 0;
}}
""",
            codes={"E0863"},
            contains=("Transfer",),
        )

    # --- 05B: Propagation, generics, fields, optionals, branches, imports, variance & syntax ---

    def test_05b_propagation_generics_fields_optionals_branches_imports_variance_and_syntax(self) -> None:
        # Generic qualify<E: Executor + Share> passes and runs
        gen_src = self._write(
            "t05b_generic_qualify.agni",
            f"""module main;
{COMMON_IFACE}
fn qualify<E: Executor + Share>(e: &E): &(Executor + Share) from e {{
    return e;
}}
fn main(): i32 {{
    let g = Good {{ base: 10 }};
    let q = qualify(&g);
    require_share(q);
    require_transfer(q);
    let q2 = id<&(Executor + Share)>(&g);
    if (q.run(5) != 15) {{ return 1; }}
    if (q2.run(7) != 17) {{ return 2; }}
    return 0;
}}
""",
        )
        self._build_and_run(gen_src)

        # Unconstrained generic fn bad_qualify<E: Executor> fails E0863
        self._assert_check_err(
            "t05b_bad_qualify",
            f"""module main;
{COMMON_IFACE}
fn bad_qualify<E: Executor>(e: &E): &(Executor + Share) from e {{
    return e;
}}
fn main(): i32 {{
    let g = Good {{ base: 1 }};
    return bad_qualify(&g).run(1);
}}
""",
            codes={"E0863"},
            contains=("Share",),
        )

        # ParallelHandle, optional &(Executor + Share)?, Wrap<&(Executor + Share)>
        self._assert_check_ok(
            "t05b_fields_and_optionals_ok",
            f"""module main;
{COMMON_IFACE}
ref struct ParallelHandle {{
    executor: &(Executor + Share);
}}
ref struct Wrap<ref T> {{
    item: T?;
}}
fn main(): i32 {{
    let g = Good {{ base: 4 }};
    let q: &(Executor + Share) = &g;
    let h = ParallelHandle {{ executor: q }};
    require_share(h);
    require_transfer(h);

    let opt: &(Executor + Share)? = q;
    require_share(opt);
    require_transfer(opt);

    let w = Wrap<&(Executor + Share)> {{ item: q }};
    require_share(w);
    require_transfer(w);
    return 0;
}}
""",
        )

        # ReloadSafe fails for ParallelHandle, &(Executor + Share)?, and Wrap<&(Executor + Share)>
        for label, ty_expr in (
            ("parallel_handle", "ParallelHandle"),
            ("optional", "&(Executor + Share)?"),
            ("wrap", "Wrap<&(Executor + Share)>"),
        ):
            with self.subTest(reload_safe_reject=label):
                self._assert_check_err(
                    f"t05b_reload_safe_{label}",
                    f"""module main;
{COMMON_IFACE}
ref struct ParallelHandle {{
    executor: &(Executor + Share);
}}
ref struct Wrap<ref T> {{
    item: T?;
}}
fn main(): i32 {{
    require_reload_safe<{ty_expr}>();
    return 0;
}}
""",
                    codes={"E0863", "E0864"},
                    contains=("ReloadSafe",),
                )

        # Wrap<&Executor> fails Share and Transfer with E0863 mentioning Share
        for bound_name, helper in (("share", "require_share"), ("transfer", "require_transfer")):
            with self.subTest(wrap_plain=bound_name):
                self._assert_check_err(
                    f"t05b_wrap_plain_{bound_name}",
                    f"""module main;
{COMMON_IFACE}
ref struct Wrap<ref T> {{
    item: T?;
}}
fn main(): i32 {{
    let g = Good {{ base: 4 }};
    let p: &Executor = &g;
    let w = Wrap<&Executor> {{ item: p }};
    {helper}(w);
    return 0;
}}
""",
                    codes={"E0863"},
                    contains=("Share",),
                )

        # Forgetting &(Executor + Share) -> &Executor succeeds; upgrade back fails E0863
        self._assert_check_ok(
            "t05b_forget_ok",
            f"""module main;
{COMMON_IFACE}
fn main(): i32 {{
    let g = Good {{ base: 3 }};
    let q: &(Executor + Share) = &g;
    let p: &Executor = q;
    return p.run(4);
}}
""",
        )
        self._assert_check_err(
            "t05b_upgrade_fail",
            f"""module main;
{COMMON_IFACE}
fn main(): i32 {{
    let g = Good {{ base: 3 }};
    let q: &(Executor + Share) = &g;
    let p: &Executor = q;
    let q2: &(Executor + Share) = p;
    return q2.run(4);
}}
""",
            codes={"E0863"},
            contains=("Share",),
        )

        # Branch joins
        self._assert_check_ok(
            "t05b_branch_joins_ok",
            f"""module main;
{COMMON_IFACE}
fn expected_qual_concrete(cond: bool): i32 {{
    let a = Good {{ base: 2 }};
    let b = Good2 {{ scale: 3 }};
    let chosen: &(Executor + Share) = if (cond) {{ &a }} else {{ &b }};
    require_share(chosen);
    return chosen.run(4);
}}
fn expected_plain_mixed(cond: bool): i32 {{
    let a = Good {{ base: 2 }};
    let b = Good2 {{ scale: 3 }};
    let q: &(Executor + Share) = &a;
    let p: &Executor = &b;
    let chosen: &Executor = if (cond) {{ q }} else {{ p }};
    return chosen.run(4);
}}
fn unhinted_mixed(cond: bool): i32 {{
    let a = Good {{ base: 2 }};
    let b = Good2 {{ scale: 3 }};
    let q: &(Executor + Share) = &a;
    let p: &Executor = &b;
    let chosen = if (cond) {{ q }} else {{ p }};
    return chosen.run(4);
}}
fn unhinted_both_qual(cond: bool): i32 {{
    let a = Good {{ base: 2 }};
    let b = Good2 {{ scale: 3 }};
    let q1: &(Executor + Share) = &a;
    let q2: &(Executor + Share) = &b;
    let chosen = if (cond) {{ q1 }} else {{ q2 }};
    require_share(chosen);
    return chosen.run(4);
}}
fn main(): i32 {{
    return expected_qual_concrete(true) + expected_plain_mixed(false) + unhinted_mixed(true) + unhinted_both_qual(false);
}}
""",
        )

        self._assert_check_err(
            "t05b_branch_expected_qual_mixed_fail",
            f"""module main;
{COMMON_IFACE}
fn bad(cond: bool): i32 {{
    let a = Good {{ base: 2 }};
    let b = Good2 {{ scale: 3 }};
    let q: &(Executor + Share) = &a;
    let p: &Executor = &b;
    let chosen: &(Executor + Share) = if (cond) {{ q }} else {{ p }};
    return chosen.run(4);
}}
fn main(): i32 {{ return bad(true); }}
""",
            codes={"E0863"},
            contains=("Share",),
        )

        self._assert_check_err(
            "t05b_branch_unhinted_mixed_not_share",
            f"""module main;
{COMMON_IFACE}
fn bad(cond: bool): i32 {{
    let a = Good {{ base: 2 }};
    let b = Good2 {{ scale: 3 }};
    let q: &(Executor + Share) = &a;
    let p: &Executor = &b;
    let chosen = if (cond) {{ q }} else {{ p }};
    require_share(chosen);
    return chosen.run(4);
}}
fn main(): i32 {{ return bad(true); }}
""",
            codes={"E0863"},
            contains=("Share",),
        )

        # Mutable storage variance
        self._assert_check_err(
            "t05b_slot_assign_plain_fail",
            f"""module main;
{COMMON_IFACE}
fn main(): i32 {{
    let a = Good {{ base: 1 }};
    let b = Good2 {{ scale: 2 }};
    var slot: &(Executor + Share) = &a;
    let p: &Executor = &b;
    slot = p;
    return slot.run(1);
}}
""",
            codes={"E0863"},
            contains=("Share",),
        )
        self._assert_check_err(
            "t05b_slot_mut_ref_invariance_fail",
            f"""module main;
{COMMON_IFACE}
fn take_mut_plain(p: &mut &Executor) {{
    discard p;
}}
fn main(): i32 {{
    let a = Good {{ base: 1 }};
    var slot: &(Executor + Share) = &a;
    take_mut_plain(&mut slot);
    return slot.run(1);
}}
""",
        )

        # Qualified path across modules &(other::Executor + Share)
        self._write(
            "other.agni",
            """module other;
pub interface Executor {
    fn run(x: i32): i32;
}
pub struct RemoteGood: Executor {
    pub delta: i32;
}
pub fn RemoteGood.run(x: i32): i32 {
    return self.delta + x;
}
""",
        )
        self._assert_check_ok(
            "t05b_qualified_cross_module",
            """module main;
import other;
fn require_share<ref T: Share>(x: T) { discard move x; }
fn main(): i32 {
    let r = other::RemoteGood { delta: 10 };
    let q: &(other::Executor + Share) = &r;
    require_share(q);
    return q.run(5);
}
""",
        )

        # Multi-module warm rebuild invalidation: Share -> non-Share must fail warm rebuild
        inv_dir = self.tmp / "inv_pkg"
        inv_dir.mkdir(parents=True, exist_ok=True)
        dep_file = inv_dir / "dep.agni"
        main_file = inv_dir / "main.agni"
        cache_dir = inv_dir / "cache"
        exe = inv_dir / f"inv_main{EXE}"

        dep_file.write_text(
            """module dep;
pub interface Executor {
    fn run(x: i32): i32;
}
pub struct DepExec: Executor {
    pub v: i32;
}
pub fn DepExec.run(x: i32): i32 {
    return self.v + x;
}
""",
            encoding="utf-8",
        )
        main_file.write_text(
            """module main;
import dep::{Executor, DepExec};
fn main(): i32 {
    let d = DepExec { v: 7 };
    let q: &(Executor + Share) = &d;
    return q.run(3) - 10;
}
""",
            encoding="utf-8",
        )
        r_ok, _ = self._build_json(main_file, exe, cache_dir)
        self.assertEqual(r_ok.returncode, 0, msg=f"initial build failed:\n{r_ok.stdout}\n{r_ok.stderr}")

        dep_file.write_text(
            """module dep;
pub interface Executor {
    fn run(x: i32): i32;
}
pub struct DepExec: Executor {
    pub v: i32;
}
DepExec impl not Share;
pub fn DepExec.run(x: i32): i32 {
    return self.v + x;
}
""",
            encoding="utf-8",
        )
        r_bad, d_bad = self._build_json(main_file, exe, cache_dir)
        self.assertNotEqual(r_bad.returncode, 0, msg="warm rebuild must reject DepExec after impl not Share")
        codes_bad = {d.get("code") for d in d_bad.get("diagnostics") or []}
        self.assertIn("E0863", codes_bad, msg=f"expected E0863 on warm rebuild, got:\n{d_bad}")

        # Syntax / formation rejections
        syntax_rejects = [
            ("mut_ref", "fn f(x: &mut (Executor + Share)) {}"),
            ("own_ref", "fn f(x: own (Executor + Share)) {}"),
            ("bare", "fn f(x: (Executor + Share)) {}"),
            ("reversed_order", "fn f(x: &(Share + Executor)) {}"),
            ("transfer_instead", "fn f(x: &(Executor + Transfer)) {}"),
            ("dup_share", "fn f(x: &(Executor + Share + Share)) {}"),
            ("nested_dup_share", "fn f(x: &((Executor + Share) + Share)) {}"),
            ("share_and_transfer", "fn f(x: &(Executor + Share + Transfer)) {}"),
            ("non_iface_u32", "fn f(x: &(u32 + Share)) {}"),
            ("non_iface_fn", "fn f(x: &(Fn(): u32 + Share)) {}"),
        ]
        for label, decl in syntax_rejects:
            with self.subTest(syntax_reject=label):
                self._assert_check_err(
                    f"t05b_syntax_{label}",
                    f"""module main;
{COMMON_IFACE}
{decl}
fn main(): i32 {{ return 0; }}
""",
                )

        # Arithmetic comparison with parenthesized `+` must not mis-parse as type arguments
        self._assert_check_ok(
            "t05b_arith_cmp_not_type_args",
            """module main;
fn f(x: bool, y: bool): i32 {
    if (x && y) { return 1; }
    return 0;
}
fn main(): i32 {
    let a: i32 = 1;
    let b: i32 = 2;
    let c: i32 = 3;
    let d: i32 = 4;
    let e: i32 = 5;
    return f(a < (b + c), d > (e));
}
""",
        )

    # --- 05C: Lifetime & concurrency soundness ---

    def test_05c_lifetime_and_concurrency_soundness(self) -> None:
        # Returning &(Executor + Share) borrowing local object fails E0204
        self._assert_check_err(
            "t05c_return_local_escape",
            f"""module main;
{COMMON_IFACE}
fn escape(): &(Executor + Share) {{
    let local = Good {{ base: 9 }};
    return &local;
}}
fn main(): i32 {{
    return escape().run(1);
}}
""",
            codes={"E0204"},
        )

        # Plain &Executor fails require_share and require_transfer with E0863 mentioning Share
        for helper in ("require_share", "require_transfer"):
            with self.subTest(plain_executor=helper):
                self._assert_check_err(
                    f"t05c_plain_{helper}",
                    f"""module main;
{COMMON_IFACE}
fn main(): i32 {{
    let g = Good {{ base: 1 }};
    let p: &Executor = &g;
    {helper}(p);
    return 0;
}}
""",
                    codes={"E0863"},
                    contains=("Share",),
                )

        # Escaping unscoped thread::start capturing &(Executor + Share) fails borrow/owned-closure check
        res_thread, data_thread = self._check_json(
            self._write(
                "t05c_escape_thread_start.agni",
                f"""module main;
import std::thread;
{COMMON_IFACE}
fn main(): i32 {{
    let g = Good {{ base: 5 }};
    let h: &(Executor + Share) = &g;
    let t = thread::start(fn [move h](): i32 {{
        return h.run(1);
    }});
    return t.join().unwrap_or(0);
}}
""",
            )
        )
        self.assertNotEqual(res_thread.returncode, 0, msg="escaping thread::start capturing &(Executor + Share) must fail")
        thread_diags = data_thread.get("diagnostics") or []
        self.assertTrue(thread_diags, msg=f"expected diagnostics for escaping thread::start, got: {data_thread}")
        thread_codes = {d.get("code") for d in thread_diags if d.get("code")}
        self.assertNotEqual(
            thread_codes,
            {"E0863"},
            msg=f"expected borrow/owned-closure rejection (not just E0863), got: {data_thread}",
        )

        # Boxed escaping closure `new fn [move h]()` capturing &(Executor + Share) fails borrow/owned-closure check
        res_box, data_box = self._check_json(
            self._write(
                "t05c_escape_boxed_closure.agni",
                f"""module main;
{COMMON_IFACE}
fn make_task(h: &(Executor + Share)): own FnOnce(): i32 {{
    return new fn [move h](): i32 {{
        return h.run(1);
    }};
}}
fn main(): i32 {{
    let g = Good {{ base: 5 }};
    let h: &(Executor + Share) = &g;
    let f = make_task(h);
    return f();
}}
""",
            )
        )
        self.assertNotEqual(res_box.returncode, 0, msg="boxed closure capturing &(Executor + Share) must fail")
        box_diags = data_box.get("diagnostics") or []
        self.assertTrue(box_diags, msg=f"expected diagnostics for boxed closure escape, got: {data_box}")
        box_codes = {d.get("code") for d in box_diags if d.get("code")}
        self.assertNotEqual(
            box_codes,
            {"E0863"},
            msg=f"expected borrow/owned-closure rejection (not just E0863), got: {data_box}",
        )

    # --- 05D: Layout parity, Debug+Release execution, double-format idempotence ---

    def test_05d_layout_parity_debug_release_and_formatter_idempotence(self) -> None:
        exec_src = self._write(
            "t05d_exec.agni",
            f"""module main;
import std::memory;
{COMMON_IFACE}
ref struct ParallelHandle {{
    executor: &(Executor + Share);
}}
ref struct Wrap<ref T> {{
    item: T?;
}}
fn qualify<E: Executor + Share>(e: &E): &(Executor + Share) from e {{
    return e;
}}
fn main(): i32 {{
    // Layout parity with plain &Executor
    if (memory::size_of<&(Executor + Share)>() != memory::size_of<&Executor>()) {{ return 1; }}
    if (memory::align_of<&(Executor + Share)>() != memory::align_of<&Executor>()) {{ return 2; }}

    let g1 = Good {{ base: 10 }};
    let g2 = Good2 {{ scale: 3 }};

    // Plain &Executor dynamic dispatch
    let p1: &Executor = &g1;
    let p2: &Executor = &g2;
    if (p1.run(5) != 15) {{ return 3; }}
    if (p2.run(5) != 15) {{ return 4; }}

    // Qualified &(Executor + Share) dynamic dispatch
    let q1: &(Executor + Share) = &g1;
    let q2: &(Executor + Share) = &g2;
    if (q1.run(7) != 17) {{ return 5; }}
    if (q2.run(7) != 21) {{ return 6; }}

    // Generic qualify + explicit type argument id
    let gq1 = qualify(&g1);
    let gq2 = qualify(&g2);
    if (gq1.run(4) != 14) {{ return 7; }}
    if (gq2.run(4) != 12) {{ return 8; }}
    let eid = id<&(Executor + Share)>(&g1);
    if (eid.run(9) != 19) {{ return 9; }}

    // Struct field
    let h = ParallelHandle {{ executor: q2 }};
    if (h.executor.run(6) != 18) {{ return 10; }}

    // Optional & generic Wrap
    let opt: &(Executor + Share)? = q1;
    if let ex = opt {{
        if (ex.run(1) != 11) {{ return 11; }}
    }} else {{
        return 12;
    }}
    let w = Wrap<&(Executor + Share)> {{ item: q2 }};
    if let ex = w.item {{
        if (ex.run(2) != 6) {{ return 13; }}
    }} else {{
        return 14;
    }}

    // Branch join & forget
    let flag = true;
    let chosen: &(Executor + Share) = if (flag) {{ q1 }} else {{ q2 }};
    if (chosen.run(3) != 13) {{ return 15; }}
    let forgotten: &Executor = chosen;
    if (forgotten.run(3) != 13) {{ return 16; }}

    return 0;
}}
""",
        )
        self._build_and_run(exec_src, release=False)
        self._build_and_run(exec_src, release=True)

        # Formatter double-pass idempotence
        self._write(
            "fmtmod.agni",
            """module fmtmod;
pub interface Executor {
    fn run(x: i32): i32;
}
pub struct ModGood: Executor {
    pub k: i32;
}
pub fn ModGood.run(x: i32): i32 {
    return self.k + x;
}
""",
        )
        fmt_src = self._write(
            "t05d_fmt_share.agni",
            """module main;
import fmtmod;

interface Executor {
    fn run(x: i32): i32;
}
struct LocalGood: Executor {
    k: i32;
}
fn LocalGood.run(x: i32): i32 {
    return self.k + x;
}

fn id<ref T>(x: T): T from x{return move x;}

fn use_local(e:&(Executor+Share)):&(Executor+Share) from e{
return e;
}

fn use_mod(e:&(fmtmod::Executor+Share)):&(fmtmod::Executor+Share) from e{
return e;
}

fn main():i32{
let g=LocalGood{k:10};
let mg=fmtmod::ModGood{k:20};
let a:&(Executor + Share)=&g;
let b=use_local(a);
let c=id<&(Executor+Share)>(&g);
let d:&(fmtmod::Executor + Share)=&mg;
let e=use_mod(d);
if(b.run(1)!=11){return 1;}
if(c.run(2)!=12){return 2;}
if(e.run(3)!=23){return 3;}
return 0;
}
""",
        )
        self._build_and_run(fmt_src, suffix="_pre_fmt")

        fmt1 = self._run(["fmt", str(fmt_src)])
        self.assertEqual(fmt1.returncode, 0, msg=f"fmt pass 1 failed:\n{fmt1.stdout}\n{fmt1.stderr}")
        after_p1 = fmt_src.read_text(encoding="utf-8")
        self.assertIn("&(Executor + Share)", after_p1)
        self.assertIn("&(fmtmod::Executor + Share)", after_p1)
        self.assertIn("id<&(Executor + Share)>(&g)", after_p1)

        fmt2 = self._run(["fmt", str(fmt_src)])
        self.assertEqual(fmt2.returncode, 0, msg=f"fmt pass 2 failed:\n{fmt2.stdout}\n{fmt2.stderr}")
        after_p2 = fmt_src.read_text(encoding="utf-8")
        self.assertEqual(after_p1, after_p2, msg="formatter 2nd pass was not idempotent")

        fmt_check = self._run(["fmt", "--check", str(fmt_src)])
        self.assertEqual(
            fmt_check.returncode,
            0,
            msg=f"fmt --check failed:\n{fmt_check.stdout}\n{fmt_check.stderr}",
        )

        self._build_and_run(fmt_src, suffix="_post_fmt")


if __name__ == "__main__":
    unittest.main()
