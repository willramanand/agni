"""P1 regression tests for deferred generic static_assert over const fn and std::meta queries."""

from __future__ import annotations

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
REPO = HERE.parent
EXE = ".exe" if os.name == "nt" else ""


def find_agnic() -> Path:
    if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
        cand = Path(sys.argv[1])
        if cand.is_file():
            sys.argv.pop(1)
            return cand.resolve()
    env_val = os.environ.get("CRUX_BIN", "").strip()
    if env_val and Path(env_val).is_file():
        return Path(env_val).resolve()
    for d in ("build-release", "build", "build-debug"):
        cand = REPO / d / f"agnic{EXE}"
        if cand.is_file():
            return cand.resolve()
    raise RuntimeError("agnic binary not found")


AGNIC = find_agnic()

HELPER_CX = r'''module helper;

import std::meta;
import std::string::StringView;

@meta::annotation("field") pub ref struct Rename impl Copy { pub name: StringView; }
@meta::annotation("field") pub struct Skip impl Copy {}
@meta::annotation("struct") pub struct Tag impl Copy {}

pub struct Support impl Copy {
    pub rename: bool;
    pub skip: bool;
}

pub const fn unsupported<T: meta::Record>(s: Support): bool {
    const for (f in meta::fields<T>()) {
        if (!s.rename && f.has<Rename>()) { return true; }
        if (!s.skip && f.has<Skip>()) { return true; }
    }
    return false;
}

pub const ONLY_RENAME: Support = Support { rename: true, skip: false };

pub interface Codec {
    fn codec_ok(self: &Self): i32 {
        static_assert(!unsupported<Self>(ONLY_RENAME), "codec does not support @Skip");
        return 11;
    }
}
'''


def base_env() -> dict[str, str]:
    env = os.environ.copy()
    env.setdefault("CRUX_STDLIB_DIR", str(REPO / "stdlib"))
    if "CRUX_INTERNAL_VENDOR_ROOT" not in env:
        for cand in (
            REPO / "build-release" / "vendor-stage",
            REPO.parent / "cairn" / "build-release" / "vendor-stage",
        ):
            if cand.is_dir():
                env["CRUX_INTERNAL_VENDOR_ROOT"] = str(cand)
                break
    env["AGNI_STD_CACHE"] = "off"
    env["AGNI_DAEMON"] = "off"
    env["AGNI_COLOR"] = "never"
    return env


def run_agnic(args: list[str], cwd: Path) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [str(AGNIC), *args],
        cwd=cwd,
        env=base_env(),
        capture_output=True,
        text=True,
        timeout=120,
    )


def parse_json_envelope(proc: subprocess.CompletedProcess[str]) -> dict:
    try:
        return json.loads(proc.stdout)
    except json.JSONDecodeError as exc:
        raise AssertionError(
            f"expected JSON output, got rc={proc.returncode}\nstdout:\n{proc.stdout}\nstderr:\n{proc.stderr}"
        ) from exc


class DeferredStaticAssertTests(unittest.TestCase):
    def _run_module_case(self, files: dict[str, str], check_only: bool = True) -> dict:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            for name, content in files.items():
                p = root / name
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_text(content, encoding="utf-8")
            main_cx = root / "main.agni"
            cache_dir = root / "cache"
            if check_only:
                res = run_agnic(["check", str(main_cx), "--cache-root", str(cache_dir), "--format", "json"], root)
                return parse_json_envelope(res)

            exe = root / f"app{EXE}"
            res = run_agnic(
                ["build", str(main_cx), "-o", str(exe), "--cache-root", str(cache_dir), "--format", "json"],
                root,
            )
            env = base_env()
            data = parse_json_envelope(res)
            self.assertEqual(res.returncode, 0, data)
            self.assertEqual(data.get("status"), "success", data)
            run = subprocess.run([str(exe)], cwd=root, env=env, capture_output=True, text=True, timeout=30)
            self.assertEqual(run.returncode, 42, (run.returncode, run.stdout, run.stderr))
            return data

    def test_passing_const_fn_meta_and_generic_impl_build_and_run(self) -> None:
        main_cx = r'''module main;

import std::meta;
import helper;

@helper::Tag
struct Good impl helper::Codec {
    @helper::Rename { name: "id" }
    pub value: i32;
}

struct Wrap<T: meta::Record> {
    pub inner: T;
}

fn Wrap.verify(self: &Self): i32 {
    static_assert(!helper::unsupported<T>(helper::ONLY_RENAME), "wrap rejects @Skip");
    static_assert(meta::of<T>().has<helper::Tag>(), "wrap requires @Tag");
    return 31;
}

fn verify_generic<U: Copy + meta::Record>(x: &U): i32 {
    static_assert(!helper::unsupported<U>(helper::ONLY_RENAME), "fn rejects @Skip");
    static_assert(meta::of<U>().has<helper::Tag>(), "fn requires @Tag");
    let w = Wrap<U> { inner: *x };
    return w.verify();
}

fn main(): i32 {
    let g = Good { value: 1 };
    let a = g.codec_ok();
    let b = verify_generic<Good>(&g);
    return a + b;
}
'''
        self._run_module_case({"helper.agni": HELPER_CX, "main.agni": main_cx}, check_only=False)

    def test_failing_generic_fn_reports_e0835(self) -> None:
        main_cx = r'''module main;

import std::meta;
import helper;

struct HasSkip {
    @helper::Skip
    pub secret: i32;
}

fn verify_generic<U: meta::Record>() {
    static_assert(!helper::unsupported<U>(helper::ONLY_RENAME), "fn rejects @Skip");
}

fn main() {
    verify_generic<HasSkip>();
}
'''
        data = self._run_module_case({"helper.agni": HELPER_CX, "main.agni": main_cx}, check_only=True)
        diags = data.get("diagnostics", [])
        self.assertTrue(any(d["code"] == "E0835" and "fn rejects @Skip" in d["message"] for d in diags), data)

    def test_failing_default_interface_and_generic_method_report_e0835(self) -> None:
        default_fail_cx = r'''module main;

import helper;

struct BadCodec impl helper::Codec {
    @helper::Skip
    pub x: i32;
}

fn main(): i32 {
    let b = BadCodec { x: 1 };
    return b.codec_ok();
}
'''
        data = self._run_module_case({"helper.agni": HELPER_CX, "main.agni": default_fail_cx}, check_only=True)
        diags = data.get("diagnostics", [])
        self.assertTrue(
            any(d["code"] == "E0835" and "codec does not support @Skip" in d["message"] for d in diags),
            data,
        )

        generic_impl_fail_cx = r'''module main;

import std::meta;
import helper;

struct BadInner {
    @helper::Skip
    pub x: i32;
}

struct Wrap<T: meta::Record> {
    pub inner: T;
}

fn Wrap.verify(self: &Self): i32 {
    static_assert(!helper::unsupported<T>(helper::ONLY_RENAME), "wrap rejects @Skip");
    return 1;
}

fn forward_wrap<U: meta::Record>(w: &Wrap<U>): i32 {
    return w.verify();
}

fn main(): i32 {
    let w = Wrap<BadInner> { inner: BadInner { x: 5 } };
    return forward_wrap<BadInner>(&w);
}
'''
        data2 = self._run_module_case({"helper.agni": HELPER_CX, "main.agni": generic_impl_fail_cx}, check_only=True)
        diags2 = data2.get("diagnostics", [])
        self.assertTrue(
            any(d["code"] == "E0835" and "wrap rejects @Skip" in d["message"] for d in diags2),
            data2,
        )

    def test_generic_conformance_instantiation_checks_deferred_assert(self) -> None:
        # Generic conformance `Wrap<T> impl helper::Codec`: checker skips the open target
        # during conformance check; Instantiator::check_deferred_assert checks the concrete
        # Wrap<BadWrap> instance during build.
        conformance_fail_cx = r'''module main;

import helper;

struct Wrap<T> impl helper::Codec {
    @helper::Skip
    pub inner: T;
}

fn run_codec<C: helper::Codec>(c: &C): i32 {
    return c.codec_ok();
}

fn main(): i32 {
    let w = Wrap<i32> { inner: 1 };
    return run_codec<Wrap<i32>>(&w);
}
'''
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            (root / "helper.agni").write_text(HELPER_CX, encoding="utf-8")
            main_cx = root / "main.agni"
            main_cx.write_text(conformance_fail_cx, encoding="utf-8")
            exe = root / f"app{EXE}"
            res = run_agnic(
                ["build", str(main_cx), "-o", str(exe), "--cache-root", str(root / "cache"), "--format", "json"],
                root,
            )
            data = parse_json_envelope(res)
            self.assertNotEqual(res.returncode, 0, data)
            diags = data.get("diagnostics", [])
            self.assertTrue(
                any(d["code"] == "E0835" and "codec does not support @Skip" in d["message"] for d in diags),
                data,
            )

    def test_failing_meta_of_has_reports_e0835(self) -> None:
        main_cx = r'''module main;

import std::meta;
import helper;

struct Plain {
    pub x: i32;
}

fn need_tag<T>() {
    static_assert(meta::of<T>().has<helper::Tag>(), "missing @Tag");
}

fn main() {
    need_tag<Plain>();
}
'''
        data = self._run_module_case({"helper.agni": HELPER_CX, "main.agni": main_cx}, check_only=True)
        diags = data.get("diagnostics", [])
        self.assertTrue(any(d["code"] == "E0835" and "missing @Tag" in d["message"] for d in diags), data)

    def test_bare_generic_layout_query_pin_kept_e0835(self) -> None:
        main_cx = r'''module main;

import std::memory;

fn f<T>() {
    static_assert(memory::size_of<T>() == 1, "generic");
}

fn main() {}
'''
        data = self._run_module_case({"main.agni": main_cx}, check_only=True)
        diags = data.get("diagnostics", [])
        self.assertTrue(
            any(d["code"] == "E0835" and "not a constant" in d["message"] for d in diags),
            data,
        )


if __name__ == "__main__":
    unittest.main()
