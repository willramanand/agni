"""Regression tests for LC3 (capability opt-outs & redundant marker lint),
LC6 (opt-in public Copy/Plain promises & conditional generics), and HD-005."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tests"))
from host_timing import SCALE
from schema_check import validate

SCHEMA = json.loads((ROOT / "docs/diagnostics-1.2.schema.json").read_text(encoding="utf-8"))
COMPILER = Path(os.environ.get("CLYNX_COMPILER") or (ROOT / "build-release/clynxc.exe"))
CLI = Path(os.environ.get("CLYNX_CLI") or (ROOT / "build-release/clynx.exe"))


def apply_edit(text: str, fix: dict) -> str:
    data = text.encode("utf-8")
    edit = fix["edits"][0]
    out = data[:edit["start_byte"]] + edit["replacement"].encode("utf-8") + data[edit["end_byte"]:]
    return out.decode("utf-8")


class Lc3Lc6Tests(unittest.TestCase):
    def run_check(self, source: str, *, lint: bool = False, extra_env: dict | None = None,
                  extra_files: dict[str, str] | None = None):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            main_path = root / "main.cx"
            main_path.write_bytes(source.encode("utf-8"))
            if extra_files:
                for rel, body in extra_files.items():
                    p = root / rel
                    p.parent.mkdir(parents=True, exist_ok=True)
                    p.write_bytes(body.encode("utf-8"))
            env = dict(os.environ)
            env.setdefault("CLYNX_DAEMON", "off")
            if extra_env:
                env.update(extra_env)
            args = [str(COMPILER), "check", str(main_path),
                    "--module-root", str(root),
                    "--format", "json", "--diagnostics-version", "1.2"]
            if lint:
                args.append("--lint")
            res = subprocess.run(args, cwd=root, capture_output=True, text=True,
                                 env=env, timeout=90 * SCALE)
            self.assertIn(res.returncode, (0, 1), (res.returncode, res.stderr, res.stdout))
            data = json.loads(res.stdout)
            validate(data, SCHEMA)
            return res.returncode, data, root

    def expect_error(self, source: str, code: str, *, needle: str | None = None,
                     origin_role: str | None = None, extra_env: dict | None = None,
                     extra_files: dict[str, str] | None = None):
        rc, data, _ = self.run_check(source, extra_env=extra_env, extra_files=extra_files)
        self.assertEqual(rc, 1, data)
        matches = [d for d in data["diagnostics"] if d["code"] == code]
        self.assertTrue(matches, (code, data["diagnostics"]))
        d = matches[0]
        if needle:
            self.assertIn(needle, d["message"], d)
        if origin_role:
            roles = [o["role"] for o in d.get("origin", [])]
            self.assertIn(origin_role, roles, d)
        return d

    def test_lc3_opt_out_share_transfer_reload_safe_copy(self):
        # Basic opt-outs in head & statement form work and block the capability with opt-out location.
        for cap, bound_fn, err_code in (
            ("Share", "fn need<T: Share>(x: &T) {}", "E0863"),
            ("Transfer", "fn need<T: Transfer>(x: own T) {}", "E0863"),
            ("ReloadSafe", "fn need<T: ReloadSafe>(x: &T) {}", "E0864"),
        ):
            src = (
                "module main;\n"
                f"struct Box impl not {cap} {{ x: i32; }}\n"
                f"{bound_fn}\n"
                "fn probe(b: own Box) { need(b); }\n" if cap == "Transfer" else
                "module main;\n"
                f"struct Box impl not {cap} {{ x: i32; }}\n"
                f"{bound_fn}\n"
                "fn probe(b: &Box) { need(b); }\n"
            )
            d = self.expect_error(src, err_code, needle=f"opted out of {cap} at",
                                  origin_role="opt-out")
            self.assertIn(":2:", d["message"])

        copy_src = (
            "module main;\n"
            "struct Token { v: i32; }\n"
            "Token impl not Copy;\n"
            "fn dup<T: Copy>(x: T): T { return x; }\n"
            "fn probe(t: Token) { dup(t); }\n"
        )
        self.expect_error(copy_src, "E0102", needle="opted out of Copy at")

    def test_lc3_invalid_opt_outs_and_contradictions(self):
        self.expect_error("module main; struct S impl unsafe not Share { x: i32; } fn main() {}",
                          "E0003")
        self.expect_error("module main; struct S impl not unsafe Share { x: i32; } fn main() {}",
                          "E0003")
        self.expect_error("module main; struct S impl not Plain { x: i32; } fn main() {}",
                          "E0863")
        self.expect_error("module main; interface I {} struct S impl not I { x: i32; } fn main() {}",
                          "E0863")
        self.expect_error(
            "module main;\n"
            "/// SAFETY: test\n"
            "struct S impl unsafe Share, not Share { x: i32; }\n"
            "fn main() {}",
            "E0418",
        )
        self.expect_error(
            "module main;\n"
            "pub struct S impl Copy, not Copy { pub x: i32; }\n"
            "fn main() {}",
            "E0418",
        )

    def test_lc3_redundant_unsafe_lint_and_autofix(self):
        src = (
            "module main;\n"
            "/// SAFETY: pure integer.\n"
            "struct Pure { x: i32; }\n"
            "/// SAFETY: pure integer.\n"
            "Pure impl unsafe Share;\n"
            "/// SAFETY: raw pointer really needs override.\n"
            "struct Raw impl unsafe Transfer { p: u8*; }\n"
            "fn main() {}\n"
        )
        rc, data, _ = self.run_check(src, lint=True)
        self.assertEqual(rc, 0, data)
        w930 = [d for d in data["diagnostics"] if d["code"] == "W0930"]
        self.assertEqual(len(w930), 1, w930)
        self.assertIn("Pure", w930[0]["message"])
        self.assertTrue(w930[0]["fixes"], w930[0])
        fixed = apply_edit(src, w930[0]["fixes"][0])
        rc2, data2, _ = self.run_check(fixed, lint=True)
        self.assertEqual(rc2, 0, data2)
        self.assertFalse([d for d in data2["diagnostics"] if d["code"] == "W0930"], data2)

    def test_lc3_stdlib_async_sql_optout_and_strict_shipped_std(self):
        # FixedBitSet & Handle now infer Share/Transfer/ReloadSafe structurally without overrides.
        ok_src = (
            "module main;\n"
            "import std::collection::fixed_bit_set::FixedBitSet;\n"
            "import std::collection::store::Handle;\n"
            "fn check_all<T: Share + Transfer + ReloadSafe>() {}\n"
            "fn main() { check_all<FixedBitSet<64>>(); check_all<Handle<i32>>(); }\n"
        )
        rc, data, _ = self.run_check(ok_src)
        self.assertEqual(rc, 0, data)
        # AsyncConnection opts out of Share while still Transfer.
        async_transfer = (
            "module main;\n"
            "import std::sql::async_sql::AsyncConnection;\n"
            "fn need_transfer<T: Transfer>() {}\n"
            "fn main() { need_transfer<AsyncConnection>(); }\n"
        )
        rc_at, data_at, _ = self.run_check(async_transfer)
        self.assertEqual(rc_at, 0, data_at)
        async_share = (
            "module main;\n"
            "import std::sql::async_sql::AsyncConnection;\n"
            "fn need_share<T: Share>() {}\n"
            "fn main() { need_share<AsyncConnection>(); }\n"
        )
        self.expect_error(async_share, "E0863", needle="opted out of Share at",
                          origin_role="opt-out")
        # Strict mode enforces hard E0863/E0864 on shipped_std modules that still retain redundant markers.
        rc_std, data_std, _ = self.run_check(
            "module main;\nimport std::task;\nfn main() {}\n",
            extra_env={"CLYNX_STRICT_CAPABILITY_PROMISES": "1"},
        )
        self.assertEqual(rc_std, 1, data_std)
        self.assertTrue(any(d["code"] in ("E0863", "E0864") for d in data_std["diagnostics"]),
                        data_std["diagnostics"])

    def test_lc6_promises_validation_and_generics(self):
        # Valid pub Copy & Plain promises (list, statement, enum, conditional generics).
        ok_src = (
            "module main;\n"
            "pub struct Point impl Copy, Plain { pub x: i32; pub y: i32; }\n"
            "pub enum Mode impl Copy { Fast, Slow { v: u32 } }\n"
            "pub struct Pair<T> { pub a: T; pub b: T; }\n"
            "Pair<T: Copy> impl Copy;\n"
            "Pair<T: Plain> impl Plain;\n"
            "fn need_copy<T: Copy>() {}\n"
            "fn need_plain<T: Plain>() {}\n"
            "fn main() {\n"
            "    need_copy<Point>();\n"
            "    need_plain<Point>();\n"
            "    need_copy<Mode>();\n"
            "    need_copy<Pair<i32>>();\n"
            "    need_plain<Pair<u32>>();\n"
            "}\n"
        )
        rc, data, _ = self.run_check(ok_src)
        self.assertEqual(rc, 0, data)
        # Cannot assert Copy or Plain unsafely.
        self.expect_error("module main; pub struct P impl unsafe Copy { pub x: i32; } fn main() {}",
                          "E0102")
        self.expect_error("module main; pub struct P impl unsafe Plain { pub x: i32; } fn main() {}",
                          "E0832")
        # Invalid Copy promise rejected at declaration.
        self.expect_error(
            "module main; pub struct Bad impl Copy { x: own i32; } fn main() {}",
            "E0102", needle="cannot satisfy `impl Copy`",
        )
        # Invalid Plain promise (concrete padding & enum) rejected at declaration.
        self.expect_error(
            "module main; pub struct BadPad impl Plain { pub a: u8; pub b: u32; } fn main() {}",
            "E0832", needle="cannot satisfy `impl Plain`",
        )
        self.expect_error(
            "module main; pub enum BadEnum impl Plain { A } fn main() {}",
            "E0832", needle="cannot satisfy `impl Plain`",
        )
        # Generic padding must be caught AT DECLARATION even with no failing instantiation!
        self.expect_error(
            "module main;\n"
            "pub struct GenPad<T> { pub tag: u8; pub val: T; }\n"
            "GenPad<T: Plain> impl Plain;\n"
            "fn main() {}\n",
            "E0832", needle="padding",
        )
        # Conditional Copy violation when instantiated with non-Copy arg.
        self.expect_error(
            "module main;\n"
            "pub struct Pair<T> { pub a: T; pub b: T; }\n"
            "Pair<T: Copy> impl Copy;\n"
            "fn need<T: Copy>() {}\n"
            "fn main() { need<Pair<own i32>>(); }\n",
            "E0102",
        )

    def test_lc6_strict_withholding_preview_and_snapshot_parity(self):
        dep_src = (
            "module dep;\n"
            "pub struct PublicPlain { pub x: i32; }\n"
            "pub struct PromisedCopy impl Copy { pub x: i32; }\n"
        )
        user_unpromised_copy = (
            "module main;\n"
            "import dep;\n"
            "struct Priv { x: i32; }\n"
            "fn need_copy<T: Copy>() {}\n"
            "fn main() { need_copy<Priv>(); need_copy<dep::PublicPlain>(); }\n"
        )
        # Under strict mode: private struct infers Copy/Plain; unpromised pub fails.
        self.expect_error(
            user_unpromised_copy, "E0102",
            needle="public type without `impl Copy`",
            extra_env={"CLYNX_STRICT_CAPABILITY_PROMISES": "1"},
            extra_files={"dep.cx": dep_src},
        )
        user_unpromised_plain = (
            "module main;\n"
            "import dep;\n"
            "struct Priv { x: i32; }\n"
            "fn need_plain<T: Plain>() {}\n"
            "fn main() { need_plain<Priv>(); need_plain<dep::PromisedCopy>(); }\n"
        )
        self.expect_error(
            user_unpromised_plain, "E0832",
            needle="public type without `impl Plain`",
            extra_env={"CLYNX_STRICT_CAPABILITY_PROMISES": "1"},
            extra_files={"dep.cx": dep_src},
        )
        # Preview mode emits W0931 on eligible unpromised pub types.
        rc_prev, data_prev, _ = self.run_check(
            "module main;\npub struct Missed { pub x: i32; }\nfn main() {}\n",
            extra_env={"CLYNX_PREVIEW_CAPABILITY_PROMISES": "1"},
        )
        self.assertEqual(rc_prev, 0, data_prev)
        w931 = [d for d in data_prev["diagnostics"] if d["code"] == "W0931"]
        self.assertEqual(len(w931), 2, w931)

    def test_hd005_borrow_exclusive_input_facts(self):
        # Call site (14192) & closure literal (15193) must populate place + contract origin.
        call_src = (
            "module main;\n"
            "fn apply<F: Fn(&i32): &mut i32>(f: F, x: &i32) {\n"
            "    let y = f(x);\n"
            "}\n"
            "fn main() {}\n"
        )
        d_call = self.expect_error(call_src, "E0204", origin_role="contract")
        self.assertEqual(d_call["rule"], "borrow.exclusive-input", d_call)
        self.assertEqual(d_call.get("attempted", {}).get("place"), "x", d_call)

        closure_lit_src = (
            "module main;\n"
            "fn main() {\n"
            "    let f = fn(x: &i32): &mut i32 => x;\n"
            "}\n"
        )
        d_cls = self.expect_error(closure_lit_src, "E0204", origin_role="contract")
        self.assertEqual(d_cls["rule"], "borrow.exclusive-input", d_cls)
        self.assertEqual(d_cls.get("attempted", {}).get("place"), "x", d_cls)

    def test_std_snapshot_optout_and_strict_parity(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            cache = root / "std-cache"
            main_cx = root / "main.cx"
            main_cx.write_bytes((
                "module main;\n"
                "import std::collection::fixed_bit_set::FixedBitSet;\n"
                "import std::collection::store::Handle;\n"
                "fn check_all<T: Share + Transfer + ReloadSafe>() {}\n"
                "fn main() { check_all<FixedBitSet<64>>(); check_all<Handle<i32>>(); }\n"
            ).encode("utf-8"))
            env = dict(os.environ, CLYNX_DAEMON="off", CLYNX_STD_CACHE=str(cache))
            # Cold build publishes std.cxmod; warm build hits it with same capability semantics.
            for expected_hit in (0, 1):
                timings = root / f"timings_{expected_hit}.json"
                args = [str(COMPILER), "build", str(main_cx), "-o", str(root / "app.exe"),
                        "--cache-root", str(root / f"cache_{expected_hit}"),
                        "--timings", str(timings), "--format", "json", "--diagnostics-version", "1.2"]
                res = subprocess.run(args, cwd=root, capture_output=True, text=True, env=env,
                                     timeout=90 * SCALE)
                self.assertEqual(res.returncode, 0, res.stderr + res.stdout)
                counters = json.loads(timings.read_text(encoding="utf-8"))["counters"]
                self.assertEqual(counters["std_snapshot_hit"], expected_hit, counters)

            # Check opt-out behavior under warm std.cxmod for AsyncConnection (check-only, no vendor link).
            sql_cx = root / "sql_check.cx"
            sql_cx.write_bytes((
                "module main;\n"
                "import std::sql::async_sql::AsyncConnection;\n"
                "fn need_transfer<T: Transfer>() {}\n"
                "fn need_share<T: Share>(c: &T) {}\n"
                "fn ok_use() { need_transfer<AsyncConnection>(); }\n"
                "fn bad_use(c: &AsyncConnection) { need_share(c); }\n"
            ).encode("utf-8"))
            res_bad = subprocess.run(
                [str(COMPILER), "check", str(sql_cx), "--format", "json", "--diagnostics-version", "1.2"],
                cwd=root, capture_output=True, text=True, env=env, timeout=90 * SCALE,
            )
            self.assertEqual(res_bad.returncode, 1, res_bad.stdout)
            d_bad = json.loads(res_bad.stdout)["diagnostics"]
            e863 = [d for d in d_bad if d["code"] == "E0863"]
            self.assertTrue(e863, d_bad)
            self.assertIn("opted out of Share at", e863[0]["message"])

    def test_lc6_review_regressions(self):
        # 1 & 2. Strict mode: anonymous tuples stay Copy/Plain & `impl Plain` implies `Copy`.
        strict_env = {"CLYNX_STRICT_CAPABILITY_PROMISES": "1"}
        ok_strict = (
            "module main;\n"
            "pub struct OnlyPlain impl Plain { pub x: i32; }\n"
            "pub struct Wrap<T> { pub v: T; }\n"
            "Wrap<T: Plain> impl Plain;\n"
            "fn need_copy<T: Copy>() {}\n"
            "fn need_plain<T: Plain>() {}\n"
            "fn main() {\n"
            "    need_copy<(i32, OnlyPlain)>();\n"
            "    need_plain<(i32, OnlyPlain)>();\n"
            "    need_copy<OnlyPlain>();\n"
            "    need_copy<Wrap<OnlyPlain>>();\n"
            "}\n"
        )
        rc, data, _ = self.run_check(ok_strict, extra_env=strict_env)
        self.assertEqual(rc, 0, data)

        # 3. Swapped generic type parameters inside nested field instance (`Inner<Q, P>`).
        swap_ok = (
            "module main;\n"
            "pub struct Inner<A, B> { pub x: A; pub y: B; }\n"
            "pub struct Outer<P, Q> { pub inner: Inner<Q, P>; }\n"
            "Outer<P: Copy, Q: Copy> impl Copy;\n"
            "fn need<T: Copy>() {}\n"
            "fn main() { need<Outer<i32, i64>>(); }\n"
        )
        rc2, data2, _ = self.run_check(swap_ok)
        self.assertEqual(rc2, 0, data2)
        swap_bad = (
            "module main;\n"
            "pub struct Inner<A, B> { pub x: A; pub y: B; }\n"
            "pub struct Outer<P, Q> { pub inner: Inner<Q, P>; }\n"
            "Outer<P: Copy, Q> impl Copy;\n"
            "fn main() {}\n"
        )
        self.expect_error(swap_bad, "E0102")

        # 4. marker_need_plain inside Copy promise + conditional enum Copy needs.
        plain_need_bad = (
            "module main;\n"
            "pub struct NeedPlain<T> { pub v: T; }\n"
            "NeedPlain<T: Plain> impl Copy;\n"
            "pub struct Outer<U> { pub w: NeedPlain<U>; }\n"
            "Outer<U: Copy> impl Copy;\n"
            "fn main() {}\n"
        )
        self.expect_error(plain_need_bad, "E0102")
        enum_cond = (
            "module main;\n"
            "pub enum Boxed<T> { Some { v: T }, None }\n"
            "Boxed<T: Copy> impl Copy;\n"
            "pub struct Holder<U> { pub e: Boxed<U>; }\n"
            "Holder<U> impl Copy;\n"
            "fn main() {}\n"
        )
        self.expect_error(enum_cond, "E0102")

        # 5. Parametric tuple padding rejected at declaration; balanced tuple allowed.
        self.expect_error(
            "module main;\n"
            "pub struct TupPad<T> { pub v: (u8, T); }\n"
            "TupPad<T: Plain> impl Plain;\n"
            "fn main() {}\n",
            "E0832", needle="padding",
        )
        rc3, data3, _ = self.run_check(
            "module main;\n"
            "pub struct TupGood<T> { pub v: (T, T); }\n"
            "TupGood<T: Plain> impl Plain;\n"
            "fn main() {}\n"
        )
        self.assertEqual(rc3, 0, data3)

        # 6. <linear T> generic parameter cannot satisfy unbounded impl Copy.
        self.expect_error(
            "module main;\n"
            "pub struct LinBox<linear T> { pub x: i32; }\n"
            "LinBox<T> impl Copy;\n"
            "fn main() {}\n",
            "E0102", needle="linear",
        )

        # 7. Non-identity recursive self-instantiation (`Node<u8*>`) is NOT marked redundant W0930.
        non_id_src = (
            "module main;\n"
            "/// SAFETY: raw pointer node.\n"
            "struct Node<T> impl unsafe Share { next: (own Node<u8*>)?; v: T; }\n"
            "fn main() {}\n"
        )
        rc4, data4, _ = self.run_check(non_id_src, lint=True)
        self.assertEqual(rc4, 0, data4)
        self.assertFalse([d for d in data4["diagnostics"] if d["code"] == "W0930"], data4)


if __name__ == "__main__":
    unittest.main()
