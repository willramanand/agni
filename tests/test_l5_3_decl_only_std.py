"""L5.3 declaration-only std loading tests (Part 1: frontend/loader parity & snapshot behavior)."""

import json
import os
import pathlib
import re
import subprocess
import sys
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parent.parent
STDLIB_ROOT = ROOT / "stdlib"
DOC_PATH = ROOT / "docs" / "architecture" / "decl-only-std-loading.md"
EXE = ".exe" if os.name == "nt" else ""


def find_agnic() -> pathlib.Path:
    candidates = []
    if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
        arg_path = pathlib.Path(sys.argv[1])
        if arg_path.is_file():
            sys.argv.pop(1)
            candidates.append(arg_path.resolve())
    for key in ("AGNI_COMPILER", "CRUX_BIN"):
        if env := os.environ.get(key):
            candidates.append(pathlib.Path(env))
    candidates.extend(
        (
            ROOT / "build-release" / f"agnic{EXE}",
            ROOT / "build-debug" / f"agnic{EXE}",
            ROOT / "build" / f"agnic{EXE}",
        )
    )
    for cand in candidates:
        if cand.is_file():
            return cand
    raise RuntimeError("agnic binary not found")


def resolve_build_dir(compiler: pathlib.Path) -> pathlib.Path:
    if env := os.environ.get("CRUX_BUILD_DIR"):
        return pathlib.Path(env).resolve()
    for cand in (compiler.parent, compiler.parent.parent):
        if (cand / "CMakeCache.txt").is_file() or (cand / "generated").is_dir():
            return cand
    return compiler.parent


AGNIC = find_agnic()
BUILD_DIR = resolve_build_dir(AGNIC)


def cmake_cxx_compiler(build_dir: pathlib.Path) -> pathlib.Path | None:
    cache = build_dir / "CMakeCache.txt"
    if not cache.is_file():
        return None
    for line in cache.read_text(encoding="utf-8", errors="replace").splitlines():
        if line.startswith("CMAKE_CXX_COMPILER:"):
            val = line.split("=", 1)[1].strip()
            p = pathlib.Path(val)
            return p if p.is_file() else None
    return None


def frontend_sanitizer_flags(build_dir: pathlib.Path) -> list[str]:
    # The probe links directly to CMake's instrumented static libraries.
    # Match their runtime and failure semantics on the standalone link too.
    cache = (build_dir / "CMakeCache.txt").read_text(encoding="utf-8", errors="replace")
    options = set(cache.splitlines())
    if "CRUX_SANITIZE_THREAD:BOOL=ON" in options:
        return ["-fsanitize=thread", "-fno-omit-frame-pointer"]
    if options & {"CRUX_SANITIZE:BOOL=ON", "CRUX_FUZZ:BOOL=ON"}:
        return ["-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-fno-omit-frame-pointer"]
    return []


def find_vsdevcmd() -> pathlib.Path | None:
    for year in ("18", "2022", "2019"):
        for ed in ("Community", "Professional", "Enterprise", "BuildTools"):
            p = pathlib.Path(
                rf"C:\Program Files\Microsoft Visual Studio\{year}\{ed}\Common7\Tools\VsDevCmd.bat"
            )
            if p.is_file():
                return p
    return None


def run_agnic(args, cwd, env_extra=None):
    env = os.environ.copy()
    env.pop("AGNI_STD_CACHE", None)
    env["AGNI_DAEMON"] = "0"
    env["CRUX_DAEMON"] = "0"
    if env_extra:
        env.update(env_extra)
    return subprocess.run(
        [str(AGNIC), *args],
        cwd=str(cwd),
        env=env,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=180,
    )


class DeclOnlyStdLoadingPart1Tests(unittest.TestCase):
    def test_architecture_doc_present(self) -> None:
        self.assertTrue(DOC_PATH.is_file(), f"missing architecture note: {DOC_PATH}")

    def test_uuid_check_and_build_cold_warm_parity(self) -> None:
        code = (
            "module main;\n"
            "import std::uuid::Uuid;\n"
            "fn main(): i32 {\n"
            "    let u = Uuid.nil();\n"
            "    if (u.is_nil()) { return 0; }\n"
            "    return 1;\n"
            "}\n"
        )
        with tempfile.TemporaryDirectory(prefix="l5_3_uuid_") as td:
            td_path = pathlib.Path(td)
            src = td_path / "uuid_app.agni"
            src.write_text(code, encoding="utf-8")

            check_timings = td_path / "check_cold.json"
            check_res = run_agnic(
                [
                    "check",
                    str(src),
                    "--cache-root",
                    str(td_path / "cache_cold"),
                    "--no-incremental",
                    "--no-daemon",
                    "--timings",
                    str(check_timings),
                ],
                cwd=td_path,
                env_extra={"AGNI_STD_SNAPSHOT": "off"},
            )
            self.assertEqual(check_res.returncode, 0, check_res.stderr or check_res.stdout)
            check_counters = json.loads(check_timings.read_text(encoding="utf-8"))["counters"]
            self.assertEqual(check_counters["modules_checked"], 26)
            self.assertGreaterEqual(check_counters["bodies_unparsed"], 400, check_counters)

            build_timings = td_path / "build_cold.json"
            exe_path = td_path / f"uuid_app{EXE}"
            build_res = run_agnic(
                [
                    "build",
                    str(src),
                    "-o",
                    str(exe_path),
                    "--cache-root",
                    str(td_path / "cache_cold"),
                    "--no-incremental",
                    "--no-daemon",
                    "--timings",
                    str(build_timings),
                ],
                cwd=td_path,
                env_extra={"AGNI_STD_SNAPSHOT": "off"},
            )
            self.assertEqual(build_res.returncode, 0, build_res.stderr or build_res.stdout)
            build_counters = json.loads(build_timings.read_text(encoding="utf-8"))["counters"]
            self.assertEqual(build_counters["modules_checked"], 26)
            self.assertEqual(build_counters["bodies_unparsed"], 0, build_counters)
            self.assertLess(
                check_counters["std_bodies_checked"],
                build_counters["std_bodies_checked"] // 2 + 100,
                (check_counters, build_counters),
            )
            self.assertLess(
                check_counters["borrow_work"],
                build_counters["borrow_work"],
                (check_counters, build_counters),
            )

            # Explicit --std-root, --lint, and --doc-check disable decl_only_std so full std bodies check.
            stdroot_timings = td_path / "check_stdroot.json"
            stdroot_res = run_agnic(
                [
                    "check",
                    str(src),
                    "--std-root",
                    str(STDLIB_ROOT),
                    "--cache-root",
                    str(td_path / "cache_stdroot"),
                    "--no-incremental",
                    "--no-daemon",
                    "--timings",
                    str(stdroot_timings),
                ],
                cwd=td_path,
                env_extra={"AGNI_STD_SNAPSHOT": "off"},
            )
            self.assertEqual(stdroot_res.returncode, 0, stdroot_res.stderr or stdroot_res.stdout)
            stdroot_counters = json.loads(stdroot_timings.read_text(encoding="utf-8"))["counters"]
            self.assertEqual(stdroot_counters["bodies_unparsed"], 0, stdroot_counters)

            # Build seeds complete std.cxmod (decl-only check never corrupts snapshot), and warm
            # build hits std_snapshot cleanly.
            warm_cache = td_path / "cache_warm"
            env_warm = {
                "AGNI_STD_CACHE": str(warm_cache),
                "AGNI_STD_SNAPSHOT": "on",
                "CRUX_INTERNAL_STD_SNAPSHOT_STRICT": "1",
            }
            seed_res = run_agnic(
                [
                    "build",
                    str(src),
                    "-o",
                    str(td_path / f"uuid_seed{EXE}"),
                    "--cache-root",
                    str(td_path / "cache_seed"),
                    "--no-daemon",
                ],
                cwd=td_path,
                env_extra=env_warm,
            )
            self.assertEqual(seed_res.returncode, 0, seed_res.stderr or seed_res.stdout)

            warm_timings = td_path / "build_warm.json"
            warm_res = run_agnic(
                [
                    "build",
                    str(src),
                    "-o",
                    str(td_path / f"uuid_warm{EXE}"),
                    "--cache-root",
                    str(td_path / "cache_warm_build"),
                    "--no-daemon",
                    "--timings",
                    str(warm_timings),
                ],
                cwd=td_path,
                env_extra=env_warm,
            )
            self.assertEqual(warm_res.returncode, 0, warm_res.stderr or warm_res.stdout)
            warm_counters = json.loads(warm_timings.read_text(encoding="utf-8"))["counters"]
            self.assertEqual(warm_counters.get("std_snapshot_hit"), 1)
            self.assertEqual(warm_counters.get("modules_checked"), 1)
            self.assertEqual(warm_counters.get("std_bodies_checked"), 0)

    def test_const_fn_generics_and_diagnostics_parity(self) -> None:
        ok_code = (
            "module main;\n"
            "import std::option;\n"
            "const fn make_len(x: usize): usize { return x + 2; }\n"
            "fn main(): i32 {\n"
            "    let arr: u8[make_len(2)] = [1, 2, 3, 4];\n"
            "    let opt: u8? = arr[0];\n"
            "    return (opt.unwrap_or(0) as i32) - 1;\n"
            "}\n"
        )
        bad_code = (
            "module main;\n"
            "import std::uuid::Uuid;\n"
            "fn main(): i32 {\n"
            "    let u = Uuid.nil(1);\n"
            "    return if u.is_nil() { 0 } else { 1 };\n"
            "}\n"
        )
        with tempfile.TemporaryDirectory(prefix="l5_3_parity_") as td:
            td_path = pathlib.Path(td)
            ok_src = td_path / "ok_generics.agni"
            ok_src.write_text(ok_code, encoding="utf-8")
            for mode, extra in (
                ("check", []),
                ("build", ["-o", str(td_path / f"ok_generics{EXE}")]),
            ):
                res = run_agnic(
                    [
                        mode,
                        str(ok_src),
                        *extra,
                        "--cache-root",
                        str(td_path / f"cache_{mode}"),
                        "--no-incremental",
                        "--no-daemon",
                    ],
                    cwd=td_path,
                    env_extra={"AGNI_STD_SNAPSHOT": "off"},
                )
                self.assertEqual(res.returncode, 0, (mode, res.stderr, res.stdout))

            bad_src = td_path / "bad_call.agni"
            bad_src.write_text(bad_code, encoding="utf-8")
            outputs = {}
            for mode, extra in (
                ("check", []),
                ("build", ["-o", str(td_path / f"bad_call{EXE}")]),
            ):
                res = run_agnic(
                    [
                        mode,
                        str(bad_src),
                        *extra,
                        "--cache-root",
                        str(td_path / f"cache_bad_{mode}"),
                        "--no-incremental",
                        "--no-daemon",
                    ],
                    cwd=td_path,
                    env_extra={"AGNI_STD_SNAPSHOT": "off"},
                )
                self.assertNotEqual(res.returncode, 0, f"{mode} unexpectedly passed")
                outputs[mode] = res.stderr + res.stdout
                self.assertIn("E0102", outputs[mode])
            self.assertEqual(outputs["check"], outputs["build"])

    def test_range_closure_and_interpolated_string_cli_parity(self) -> None:
        code = (
            "module main;\n"
            "import std::string::StringView;\n"
            "const TAG: StringView = \"sum\";\n"
            "fn run_work(xs: Slice<i32>): i32 {\n"
            "    var sum: i32 = 0;\n"
            "    for (i in 0..3) { sum = sum + i; }\n"
            "    let r = 0..=2;\n"
            "    let sub = xs[0..=1];\n"
            "    let f = fn(n: i32): i32 => n + sub[0] + r.end;\n"
            "    let msg: StringView = $\"{TAG}=ok\";\n"
            "    if (msg == \"bad\") { return -1; }\n"
            "    return f(sum);\n"
            "}\n"
            "fn main(): i32 {\n"
            "    let xs: i32[3] = [1, 2, 3];\n"
            "    return run_work(xs[0..3]) - 6;\n"
            "}\n"
        )
        with tempfile.TemporaryDirectory(prefix="l5_3_features_") as td:
            td_path = pathlib.Path(td)
            src = td_path / "features.agni"
            src.write_text(code, encoding="utf-8")
            for mode, extra in (
                ("check", []),
                ("build", ["-o", str(td_path / f"features{EXE}")]),
            ):
                res = run_agnic(
                    [
                        mode,
                        str(src),
                        *extra,
                        "--cache-root",
                        str(td_path / f"cache_{mode}"),
                        "--no-incremental",
                        "--no-daemon",
                    ],
                    cwd=td_path,
                    env_extra={"AGNI_STD_SNAPSHOT": "off"},
                )
                self.assertEqual(res.returncode, 0, (mode, res.stderr, res.stdout))

    def test_decl_only_frontend_regression_guards(self) -> None:
        cxx = cmake_cxx_compiler(BUILD_DIR)
        if os.name == "nt":
            libs = [
                BUILD_DIR / "crux_frontend.lib",
                BUILD_DIR / "crux_noop.lib",
                BUILD_DIR / "crux_blake3.lib",
            ]
            vsdev = find_vsdevcmd()
            if not cxx or not vsdev or not all(p.is_file() for p in libs):
                self.skipTest("Windows frontend libs or VS dev env unavailable")
        else:
            libs = [
                BUILD_DIR / "libcrux_frontend.a",
                BUILD_DIR / "libcrux_noop.a",
                BUILD_DIR / "libcrux_blake3.a",
            ]
            if not cxx or not all(p.is_file() for p in libs):
                self.skipTest("POSIX frontend libs or compiler unavailable")

        cpp_src = r'''
#include "crux.hpp"
#include "std_snapshot.hpp"

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

using namespace crux;
namespace fs = std::filesystem;

static void check_or_die(bool cond, const char* msg) {
    if (!cond) {
        std::cerr << "FAIL: " << msg << '\n';
        std::exit(1);
    }
}

static bool has_import_alias(const Module& m, std::string_view alias) {
    for (const auto& imp : m.imports) {
        if (imp.alias == alias) return true;
    }
    return false;
}

static bool has_closure_fn(const Module& m) {
    for (const auto& f : m.functions) {
        if (f.closure && f.name.rfind("$closure", 0) == 0) return true;
    }
    return false;
}

int main() {
    const fs::path std_root = fs::canonical("''' + STDLIB_ROOT.as_posix() + r'''");

    // 1. Regression: `..`/`..=` for/slice must NOT trigger `$Range` or `$RangeInclusive` imports.
    {
        const std::string src = R"(
module regr::ranges;
fn loop_only(xs: Slice<i32>): i32 {
    var acc: i32 = 0;
    for (i in 0..3) { acc = acc + i; }
    let sub = xs[0..=1];
    return acc + sub[0];
}
fn plain_skippable(x: i32): i32 {
    return x + 42;
}
)";
        Source s_full{"ranges_full.agni", src, {}};
        s_full.validate();
        Module m_full = parse(s_full, lex(s_full));
        check_or_die(s_full.diagnostics.empty(), "ranges full parse clean");

        Source s_decl{"ranges_decl.agni", src, {}};
        s_decl.validate();
        Module m_decl = parse_decl_only(s_decl, lex(s_decl));
        check_or_die(s_decl.diagnostics.empty(), "ranges decl parse clean");

        check_or_die(!has_import_alias(m_full, "$Range"), "full must not inject $Range");
        check_or_die(!has_import_alias(m_decl, "$Range"),
                     "decl_only must NOT inject spurious $Range on for/slice ..");
        check_or_die(!has_import_alias(m_full, "$RangeInclusive"),
                     "full must not inject $RangeInclusive on slice ..=");
        check_or_die(!has_import_alias(m_decl, "$RangeInclusive"),
                     "decl_only must NOT inject spurious $RangeInclusive on slice ..=");

        const Function* loop_fn = nullptr;
        Function* skip_fn = nullptr;
        for (auto& f : m_decl.functions) {
            if (f.name == "loop_only") loop_fn = &f;
            if (f.name == "plain_skippable") skip_fn = &f;
        }
        check_or_die(loop_fn && loop_fn->lazy_body.end == 0,
                     "loop_only with ../..= must fall back cleanly");
        check_or_die(skip_fn && skip_fn->lazy_body.end != 0, "plain_skippable must skip");
        AstArenaScope scope(m_decl.arena.get());
        check_or_die(parse_lazy_body(s_decl, *skip_fn), "plain_skippable lazy reparse");
    }

    // 2. Regression: closure literals `fn(` / `fn[` and interpolated strings `$"..."` must fall back
    // cleanly so `$closureN` lifting is preserved and `parse_lazy_body` never drops closures.
    {
        const std::string src = R"(
module regr::closures;
fn with_closure(x: i32): i32 {
    let f = fn(n: i32): i32 => n + x;
    return f(1);
}
fn with_block_closure(x: i32): i32 {
    let f = fn(n: i32): i32 { return n + x; };
    return f(2);
}
fn with_interp(x: i32): StringView {
    return $"val={x}";
}
struct GenBox<T> { value: T; }
fn GenBox.get(self: &GenBox<T>): T { return self.value; }
const fn cadd(a: i32, b: i32): i32 { return a + b; }
struct Foo { x: i32; }
fn Foo.inc(self: Foo): i32 { return self.x + 1; }
drop fn Foo(self: &mut Foo) {}
)";
        Source s{"closures.agni", src, {}};
        s.validate();
        Module m = parse_decl_only(s, lex(s));
        check_or_die(s.diagnostics.empty(), "closures parse clean");
        check_or_die(has_closure_fn(m), "decl_only must preserve lifted $closureN functions");
        check_or_die(has_import_alias(m, "$text"), "decl_only must preserve $text import");

        auto find_fn = [&](std::string_view name) -> Function* {
            for (auto& f : m.functions) {
                if (f.name == name) return &f;
            }
            return nullptr;
        };
        Function* w_cl = find_fn("with_closure");
        Function* w_cap = find_fn("with_block_closure");
        Function* w_int = find_fn("with_interp");
        Function* gen_m = find_fn("GenBox.get");
        Function* c_fn = find_fn("cadd");
        Function* f_drop = find_fn("$drop.Foo");
        Function* f_inc = find_fn("Foo.inc");
        check_or_die(w_cl && w_cl->lazy_body.end == 0, "with_closure must fall back cleanly");
        check_or_die(w_cap && w_cap->lazy_body.end == 0, "with_capture_closure must fall back cleanly");
        check_or_die(w_int && w_int->lazy_body.end == 0, "with_interp must fall back cleanly");
        check_or_die(gen_m && gen_m->lazy_body.end == 0, "GenBox.get must NOT skip");
        check_or_die(c_fn && c_fn->lazy_body.end == 0, "const fn cadd must NOT skip");
        check_or_die(f_drop && f_drop->lazy_body.end == 0, "drop Foo must NOT skip");
        check_or_die(f_inc && f_inc->lazy_body.end != 0, "Foo.inc must skip");

        AstArenaScope scope(m.arena.get());
        check_or_die(parse_lazy_body(s, *f_inc), "Foo.inc lazy reparse must succeed");
    }

    // 3. Full vs decl_only closure on std::uuid::Uuid: exact module/import parity, 100% lazy-reparse,
    // and serialize_std_snapshot refusal when any `lazy_body.end != 0`.
    {
        const std::string entry_text =
            "module app::main;\nimport std::uuid::Uuid;\nfn main() { let u = Uuid.nil(); discard u.is_nil(); }\n";
        TargetDescription target = host_target();
        BuildConfig cfg{&target};
        const fs::path app_root = fs::temp_directory_path();

        Source e_decl{"app.agni", entry_text, {}};
        e_decl.validate();
        Module m_decl_entry = parse(e_decl, lex(e_decl));
        Program p_decl =
            load_program_decl_only_std(e_decl, std::move(m_decl_entry), app_root, nullptr, cfg);

        Source e_full{"app.agni", entry_text, {}};
        e_full.validate();
        Module m_full_entry = parse(e_full, lex(e_full));
        Program p_full = load_program(e_full, std::move(m_full_entry), app_root, nullptr, cfg);

        check_or_die(p_full.units.size() == p_decl.units.size(), "closure unit count mismatch");
        size_t std_total = 0, std_skipped = 0, std_reparsed = 0;
        for (size_t i = 0; i < p_decl.units.size(); ++i) {
            auto& du = *p_decl.units[i];
            const auto& fu = *p_full.units[i];
            check_or_die(du.module.name == fu.module.name, "unit name order mismatch");
            check_or_die(du.module.imports.size() == fu.module.imports.size(),
                         "decl_only must match full import count per unit (no spurious $Range)");
            for (size_t j = 0; j < du.module.imports.size(); ++j) {
                check_or_die(du.module.imports[j].path == fu.module.imports[j].path &&
                                 du.module.imports[j].alias == fu.module.imports[j].alias,
                             "import entry mismatch");
            }
            if (i == 0) {
                for (const auto& f : du.module.functions) {
                    check_or_die(f.lazy_body.end == 0, "entry unit must not skip bodies");
                }
            } else if (du.shipped_std) {
                check_or_die(du.module.functions.size() == fu.module.functions.size(),
                             "std fn count mismatch (no dropped $closureN)");
                AstArenaScope scope(du.module.arena.get());
                for (auto& f : du.module.functions) {
                    ++std_total;
                    if (f.lazy_body.end != 0) {
                        ++std_skipped;
                        check_or_die(parse_lazy_body(*du.source, f),
                                     "every decl_only skipped std body must reparse cleanly");
                        ++std_reparsed;
                    }
                }
            }
        }
        std::cout << "REGR: uuid_units=" << p_decl.units.size()
                  << " std_fns=" << std_total
                  << " std_skipped=" << std_skipped
                  << " std_reparsed=" << std_reparsed << '\n';
        check_or_die(std_skipped > 100 && std_skipped == std_reparsed,
                     "expected >100 skipped std bodies with 100% lazy reparse");

        // Reload decl-only (since we reparsed above) and verify snapshot refusal.
        Source e_decl2{"app2.agni", entry_text, {}};
        e_decl2.validate();
        Module m_decl2 = parse(e_decl2, lex(e_decl2));
        Program p_decl2 =
            load_program_decl_only_std(e_decl2, std::move(m_decl2), app_root, nullptr, cfg);
        Digest secret{};
        Digest ctx{};
        check_or_die(!serialize_std_snapshot(secret, ctx, p_decl2, std_root).has_value(),
                     "serialize_std_snapshot must refuse unit with lazy_body");
    }

    std::cout << "L53_REGR_OK\n";
    return 0;
}
'''
        with tempfile.TemporaryDirectory(prefix="l5_3_cpp_regr_") as td:
            td_path = pathlib.Path(td)
            src_file = td_path / "regr.cpp"
            exe_file = td_path / f"regr{EXE}"
            src_file.write_text(cpp_src, encoding="utf-8")
            std_dir_def = f'-DCRUX_STDLIB_DIR=\\"{STDLIB_ROOT.as_posix()}\\"'
            inc_flags = (
                f'-I"{(ROOT / "src").as_posix()}" '
                f'-I"{(BUILD_DIR / "generated").as_posix()}" '
                f'-isystem "{(ROOT / "third_party" / "blake3").as_posix()}"'
            )
            lib_args = " ".join(f'"{p.as_posix()}"' for p in libs)
            if os.name == "nt":
                cmd = (
                    f'"{vsdev}" -arch=amd64 -no_logo && '
                    f'"{cxx}" -std=c++20 -O2 -DNDEBUG -D_DLL -D_MT -Xclang --dependent-lib=msvcrt '
                    f'{std_dir_def} {inc_flags} "{src_file}" {lib_args} '
                    f'-lbcrypt -ladvapi32 -Xlinker /STACK:8388608 -fuse-ld=lld-link '
                    f'-o "{exe_file}" && "{exe_file}"'
                )
                res = subprocess.run(cmd, shell=True, capture_output=True, text=True, timeout=120)
            else:
                res = subprocess.run(
                    [
                        str(cxx),
                        *frontend_sanitizer_flags(BUILD_DIR),
                        "-std=c++20",
                        "-O2",
                        "-DNDEBUG",
                        f'-DCRUX_STDLIB_DIR="{STDLIB_ROOT.as_posix()}"',
                        "-I",
                        str(ROOT / "src"),
                        "-I",
                        str(BUILD_DIR / "generated"),
                        "-isystem",
                        str(ROOT / "third_party" / "blake3"),
                        str(src_file),
                        *[str(p) for p in libs],
                        "-lpthread",
                        "-o",
                        str(exe_file),
                    ],
                    capture_output=True,
                    text=True,
                    timeout=120,
                )
                if res.returncode == 0:
                    res = subprocess.run([str(exe_file)], capture_output=True, text=True, timeout=120)
            self.assertEqual(res.returncode, 0, (res.stdout, res.stderr))
            self.assertIn("L53_REGR_OK", res.stdout)


if __name__ == "__main__":
    unittest.main()
