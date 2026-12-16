"""L10.10 Part 1 tests: parser, formatter (fmt-cx + cxx), and E0901/E0003 diagnostics."""

import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


def _default_bin(name: str) -> Path:
    exe = f"{name}.exe" if os.name == "nt" else name
    if build_dir := os.environ.get("CRUX_BUILD_DIR"):
        return (Path(build_dir) / exe).resolve()
    for build_dir in ("build-release", "build", "build-debug"):
        candidate = ROOT / build_dir / exe
        if candidate.is_file():
            return candidate.resolve()
    return (ROOT / "build-release" / exe).resolve()


COMPILER = _default_bin("agnic")
CLI = _default_bin("agni")


class L1010ParserTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="l10_10_parser-")
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)
        self.base_env = dict(
            os.environ,
            AGNI_DAEMON="off",
            AGNI_STD_CACHE=str(self.root / "std-cache"),
        )
        self.base_env.pop("CRUX_DAEMON", None)

    def fmt(self, source: str, engine: str, name: str = "sample.agni", check: bool = False):
        env = dict(self.base_env, CRUX_FMT_ENGINE=engine)
        cmd = [str(CLI), "fmt", "--stdin", "--stdin-filepath", str(self.root / name)]
        if check:
            cmd.append("--check")
        return subprocess.run(
            cmd,
            input=source,
            cwd=self.root,
            env=env,
            capture_output=True,
            text=True,
            timeout=60,
        )

    def check_json(self, name: str, source: str):
        src = self.root / f"{name}.agni"
        src.write_text(source, encoding="utf-8")
        res = subprocess.run(
            [
                str(COMPILER),
                "check",
                "-j",
                "1",
                str(src),
                "--format",
                "json",
                "--diagnostics-version",
                "1.2",
                "--cache-root",
                str(self.root / "cache"),
            ],
            cwd=self.root,
            env=self.base_env,
            capture_output=True,
            text=True,
            timeout=120,
        )
        return res.returncode, json.loads(res.stdout), res.stderr

    def assert_fmt_both_engines_roundtrip(self, name: str, raw: str, expected_substrings: list[str]):
        res_cxx = self.fmt(raw, "cxx", f"{name}.agni")
        self.assertEqual(res_cxx.returncode, 0, (name, "cxx", res_cxx.stdout, res_cxx.stderr))
        res_crux = self.fmt(raw, "crux", f"{name}.agni")
        self.assertEqual(res_crux.returncode, 0, (name, "crux", res_crux.stdout, res_crux.stderr))
        self.assertEqual(res_cxx.stdout, res_crux.stdout, (name, res_cxx.stdout, res_crux.stdout))
        for needle in expected_substrings:
            self.assertIn(needle, res_cxx.stdout, (name, needle, res_cxx.stdout))
        for engine in ("cxx", "crux"):
            chk = self.fmt(res_cxx.stdout, engine, f"{name}.agni", check=True)
            self.assertEqual(chk.returncode, 0, (name, engine, chk.stdout, chk.stderr))

    def test_positive_async_interface_hm_op_closures_and_main_format(self):
        src = """module l10_10_ok;
pub struct Holder<T>{pub item:T;}
pub interface Handler{
async fn handle(self:&Self,req:i32):i32;
async unsafe fn step(self:&mut Self,x:i32):i32{return x+1;}
unsafe async fn step2(self:&Self,x:i32):i32;
fn inspect(op:Self.handle.Op):i32;
}
pub fn project_op<H:Handler>(a:H.handle.Op,b:Holder<H.handle.Op?>):i32{return 0;}
pub async fn main():i32{
let base:i32=7;
let c1=async fn(x:i32):i32=>x+1;
let c2=async fn[move base](x:i32):i32{return base+x;};
let c3=new async fn[move base](x:i32):i32{return base+x;};
return 0;
}
"""
        self.assert_fmt_both_engines_roundtrip(
            "l10_10_ok",
            src,
            [
                "async fn handle(self: &Self, req: i32): i32;",
                "async unsafe fn step(self: &mut Self, x: i32): i32 {",
                "unsafe async fn step2(self: &Self, x: i32): i32;",
                "fn inspect(op: Self.handle.Op): i32;",
                "pub fn project_op<H: Handler>(a: H.handle.Op, b: Holder<H.handle.Op?>): i32 {",
                "pub async fn main(): i32 {",
                "let c1 = async fn(x: i32): i32 => x + 1;",
                "let c2 = async fn [move base](x: i32): i32 {",
                "let c3 = new async fn [move base](x: i32): i32 {",
            ],
        )

    def test_positive_async_fn_main_void_format(self):
        src = "module m;async fn main():void{}\n"
        self.assert_fmt_both_engines_roundtrip(
            "async_main_void",
            src,
            ["async fn main(): void {"],
        )

    def test_negative_pipe_closures_and_arrow_returns_rejected(self):
        cases = [
            ("async_pipe_closure", "module m;\nfn main(): void {\n    let f = async |x| { x };\n}\n", "E0003"),
            ("async_empty_pipe", "module m;\nfn main(): void {\n    let f = async || { 1 };\n}\n", "E0003"),
            ("arrow_iface_async", "module m;\npub interface H {\n    async fn handle(self: &Self) -> i32;\n}\n", "E0003"),
            ("arrow_async_main", "module m;\nasync fn main() -> i32 {\n    return 0;\n}\n", "E0003"),
            ("non_param_dot_op", "module m;\nfn f(x: Foo.bar.Op): void {}\n", "E0003"),
            ("qualified_self_dot_op", "module m;\ninterface H {\n    fn f(x: Self::bar.Op): void;\n}\n", "E0003"),
            ("param_dot_non_op", "module m;\npub interface H {\n    fn m(self: &Self): i32;\n}\nfn f<T: H>(x: T.m.Wrong): void {}\n", "E0003"),
            ("extra_dot_after_op", "module m;\npub interface H {\n    fn m(self: &Self): i32;\n}\nfn f<T: H>(x: T.m.Op.More): void {}\n", "E0003"),
        ]
        for name, src, expected_code in cases:
            with self.subTest(name=name):
                rc, report, _ = self.check_json(name, src)
                self.assertNotEqual(rc, 0, (name, report))
                codes = [d["code"] for d in report["diagnostics"] if d["severity"] == "error"]
                self.assertIn(expected_code, codes, (name, report))
                for engine in ("cxx", "crux"):
                    fmt_res = self.fmt(src, engine, f"{name}.agni")
                    self.assertNotEqual(fmt_res.returncode, 0, (name, engine, fmt_res.stdout))

    def test_deferred_e0901_preserved_for_async_gen(self):
        # LD-030: `async gen` stays unsupported (E0901) everywhere.
        deferred = [
            ("async_gen_decl", "module m;\nasync gen fn stream(): i32 { yield 1; return; }\nfn main(): void {}\n", "E0901"),
            ("async_gen_iface", "module m;\ninterface S { async gen fn next(self: &Self): i32; }\nfn main(): void {}\n", "E0901"),
            ("async_gen_closure", "module m;\nfn main(): void { let s = async gen fn(): i32 { yield 1; return; }; }\n", "E0901"),
        ]
        for name, src, expected_code in deferred:
            with self.subTest(name=name):
                rc, report, _ = self.check_json(name, src)
                self.assertNotEqual(rc, 0, (name, report))
                codes = [d["code"] for d in report["diagnostics"] if d["severity"] == "error"]
                self.assertIn(expected_code, codes, (name, report))

        accepted = [
            ("async_iface_check", "module m;\nimport std::task;\npub interface H { async fn handle(self: &Self): i32; }\nfn main(): void {}\n"),
            ("async_closure_check", "module m;\nimport std::task;\nfn main(): void { let f = async fn(x: i32): i32 => x + 1; discard f; }\n"),
            ("async_main_check", "module m;\nasync fn main(): i32 { return 0; }\n"),
        ]
        for name, src in accepted:
            with self.subTest(name=name):
                rc, report, _ = self.check_json(name, src)
                self.assertEqual(rc, 0, (name, report))


if __name__ == "__main__":
    unittest.main()
