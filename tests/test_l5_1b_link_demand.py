"""L5.1b: Reachability-driven vendor/system link demand and @link::library security gates.

Usage:
  python -I tests/test_l5_1b_link_demand.py [<clynxc>] [<work_dir>]
"""
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent
EXE = ".exe" if os.name == "nt" else ""
sys.path.insert(0, str(REPO / "scripts"))
import vendor_c  # noqa: E402


def find_clynxc(explicit=None):
    if explicit:
        return Path(explicit).resolve()
    for cand in (
        REPO / "build-release" / f"clynxc{EXE}",
        REPO / "build" / f"clynxc{EXE}",
        REPO / "build" / "Release" / f"clynxc{EXE}",
    ):
        if cand.is_file():
            return cand
    raise RuntimeError("clynxc binary not found")


def find_vendor_stage(clynxc):
    for cand in (
        clynxc.parent / "vendor-stage",
        REPO / "build-release" / "vendor-stage",
        Path("C:/repos/cairn/build-release/vendor-stage"),
    ):
        if (cand / "sqlite" / "DEPS").is_file() and (cand / "zstd" / "DEPS").is_file():
            return cand
    return None


def make_fake_vendor(root, work, name, c_body):
    folder = root / name
    folder.mkdir(parents=True, exist_ok=True)
    clang = vendor_c.find_tool(None, ["clang"])
    ar = vendor_c.find_tool(None, ["llvm-ar"])
    src = work / f"{name}_fake.c"
    obj = work / f"{name}_fake.o"
    archive = f"{name}-1.0.a"
    src.write_text(c_body, encoding="utf-8")
    subprocess.run([clang, "-c", str(src), "-o", str(obj)], check=True)
    subprocess.run([ar, "rcs", str(folder / archive), str(obj)], check=True)
    (folder / "ARCHIVES").write_text(archive + "\n", encoding="utf-8")
    (folder / "DEPS").write_text("", encoding="utf-8")
    (folder / "NOTICE.txt").write_text(f"{name} fake notice\n", encoding="utf-8")


def run_cruxc(clynxc, args, env_extra=None, cwd=None):
    env = dict(os.environ)
    for key in ("CRUX_INTERNAL_VENDOR_LINKS", "CRUX_INTERNAL_VENDOR_ROOT", "CRUX_INTERNAL_LINK_LINE"):
        env.pop(key, None)
    if env_extra:
        env.update(env_extra)
    return subprocess.run(
        [str(clynxc), *args],
        capture_output=True,
        text=True,
        timeout=300,
        cwd=str(cwd) if cwd else None,
        env=env,
    )


def main():
    clynxc = find_clynxc(sys.argv[1] if len(sys.argv) > 1 else None)
    work = Path(sys.argv[2]).resolve() if len(sys.argv) > 2 else (REPO / "build-release" / "test-l5-1b")
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)

    empty_vendor = work / "empty_vendor"
    empty_vendor.mkdir()

    # 1. Pure re-export facade (`std::sql::Uuid.nil()`) builds cleanly with ZERO vendor root and
    # produces zero vendor archives and zero THIRD_PARTY_NOTICES.txt, both cold and warm-cached.
    sqluuid_dir = work / "sqluuid"
    sqluuid_dir.mkdir()
    sqluuid_src = sqluuid_dir / "main.cx"
    sqluuid_src.write_text(
        "module app;\n"
        "import std::sql;\n"
        "fn main(): i32 {\n"
        "    let u = sql::Uuid.nil();\n"
        "    if (u.is_nil()) { return 0; }\n"
        "    return 1;\n"
        "}\n",
        encoding="utf-8",
    )
    sqluuid_cache = work / "cache-sqluuid"
    for pass_name in ("cold", "warm"):
        exe = sqluuid_dir / f"sqluuid-{pass_name}{EXE}"
        link_file = sqluuid_dir / f"sqluuid-{pass_name}.link"
        res = run_cruxc(
            clynxc,
            ["build", str(sqluuid_src), "-o", str(exe), "--cache-root", str(sqluuid_cache)],
            env_extra={
                "CRUX_INTERNAL_VENDOR_ROOT": str(empty_vendor),
                "CRUX_INTERNAL_LINK_LINE": str(link_file),
            },
            cwd=sqluuid_dir,
        )
        assert res.returncode == 0, f"sqluuid {pass_name} failed:\n{res.stdout}\n{res.stderr}"
        if link_file.is_file():
            line_text = link_file.read_text(encoding="utf-8")
            for lib in ("sqlite", "aws-lc", "argon2", "zstd", "zlib-ng", "lz4", "ngtcp2", "nghttp2", "llhttp"):
                assert lib not in line_text, f"sqluuid {pass_name} unexpectedly linked {lib}:\n{line_text}"
        notices = sqluuid_dir / f"{exe.name}.THIRD_PARTY_NOTICES.txt"
        assert not notices.exists(), f"sqluuid {pass_name} unexpectedly wrote {notices}"
        ran = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
        assert ran.returncode == 0, f"sqluuid {pass_name} exit={ran.returncode}"
    print("ok   1. sqluuid builds & runs with empty vendor root, 0 archives, 0 notices (cold+warm)")

    # 2. Unreached std::sys::vendor::sqlite function in dead helper triggers NO vendor demand;
    # reached sqlite extern fails cleanly with E9002 when vendor root is missing.
    dead_sql = work / "dead_sql.cx"
    dead_sql.write_text(
        "module dead_sql;\n"
        "import std::sys::vendor::sqlite;\n"
        "fn never_called(): bool {\n"
        "    unsafe { return sqlite::sqlite3_libversion() != null; }\n"
        "}\n"
        "fn main(): i32 { return 0; }\n",
        encoding="utf-8",
    )
    dead_exe = work / f"dead_sql{EXE}"
    dead_line = work / "dead_sql.link"
    res = run_cruxc(
        clynxc,
        ["build", str(dead_sql), "-o", str(dead_exe), "--cache-root", str(work / "cache-dead-sql")],
        env_extra={
            "CRUX_INTERNAL_VENDOR_ROOT": str(empty_vendor),
            "CRUX_INTERNAL_LINK_LINE": str(dead_line),
        },
        cwd=work,
    )
    assert res.returncode == 0, f"dead sqlite helper failed:\n{res.stdout}\n{res.stderr}"
    assert "sqlite" not in dead_line.read_text(encoding="utf-8")
    assert not (work / f"{dead_exe.name}.THIRD_PARTY_NOTICES.txt").exists()

    live_sql = work / "live_sql.cx"
    live_sql.write_text(
        "module live_sql;\n"
        "import std::sys::vendor::sqlite;\n"
        "fn main(): i32 {\n"
        "    unsafe {\n"
        "        if (sqlite::sqlite3_libversion() != null) { return 0; }\n"
        "    }\n"
        "    return 1;\n"
        "}\n",
        encoding="utf-8",
    )
    res_missing = run_cruxc(
        clynxc,
        ["build", str(live_sql), "-o", str(work / f"live_sql_missing{EXE}"),
         "--cache-root", str(work / "cache-live-sql-missing")],
        env_extra={"CRUX_INTERNAL_VENDOR_ROOT": str(empty_vendor)},
        cwd=work,
    )
    assert res_missing.returncode != 0, "expected missing sqlite vendor lib to fail"
    combined = res_missing.stdout + res_missing.stderr
    assert "E9002" in combined and "sqlite" in combined, combined
    print("ok   2. dead vendor extern skipped; live missing vendor extern fails E9002")

    # 3. Real vendor archive demand: reached sqlite + reached zstd pull exact archives + notices.
    vendor_stage = find_vendor_stage(clynxc)
    if vendor_stage is not None:
        live_exe = work / f"live_sql{EXE}"
        live_line = work / "live_sql.link"
        live_cache = work / "cache-live-sql"
        for pass_name in ("cold", "warm"):
            res_ok = run_cruxc(
                clynxc,
                ["build", str(live_sql), "-o", str(live_exe), "--cache-root", str(live_cache)],
                env_extra={
                    "CRUX_INTERNAL_VENDOR_ROOT": str(vendor_stage),
                    "CRUX_INTERNAL_LINK_LINE": str(live_line),
                },
                cwd=work,
            )
            assert res_ok.returncode == 0, f"live sqlite {pass_name} failed:\n{res_ok.stdout}\n{res_ok.stderr}"
            if pass_name == "cold":
                line_text = live_line.read_text(encoding="utf-8")
                assert "sqlite-" in line_text and "zstd-" not in line_text, line_text
            notices = work / f"{live_exe.name}.THIRD_PARTY_NOTICES.txt"
            assert notices.is_file() and "==== sqlite ====" in notices.read_text(encoding="utf-8")
            ran = subprocess.run([str(live_exe)], capture_output=True, text=True, timeout=60)
            assert ran.returncode == 0, f"live sqlite run {pass_name} exit={ran.returncode}"

        live_zstd = work / "live_zstd.cx"
        live_zstd.write_text(
            "module live_zstd;\n"
            "import std::sys::vendor::zstd;\n"
            "fn main(): i32 {\n"
            "    unsafe {\n"
            "        if (zstd::ZSTD_versionNumber() > 0) { return 0; }\n"
            "    }\n"
            "    return 1;\n"
            "}\n",
            encoding="utf-8",
        )
        zstd_exe = work / f"live_zstd{EXE}"
        zstd_line = work / "live_zstd.link"
        res_z = run_cruxc(
            clynxc,
            ["build", str(live_zstd), "-o", str(zstd_exe), "--cache-root", str(work / "cache-live-zstd")],
            env_extra={
                "CRUX_INTERNAL_VENDOR_ROOT": str(vendor_stage),
                "CRUX_INTERNAL_LINK_LINE": str(zstd_line),
            },
            cwd=work,
        )
        assert res_z.returncode == 0, res_z.stdout + res_z.stderr
        zline = zstd_line.read_text(encoding="utf-8")
        assert "zstd-" in zline and "sqlite-" not in zline, zline
        print("ok   3. reached sqlite/zstd externs link exact archives & notices (cold+warm)")
    else:
        print("skip 3. vendor-stage not found locally; skipping real-archive check")

    # 4. System library demand from reached extern C fn & extern C let (and pruning of dead externs).
    dead_and_live_sys = work / "sys_demand.cx"
    dead_and_live_sys.write_text(
        "module sys_demand;\n"
        '@link::library("nonexistent_dead_sys_lib")\n'
        "extern C fn dead_fn(): c_int;\n"
        '@link::library("nonexistent_dead_global_lib")\n'
        "extern C let dead_glob: c_int;\n"
        + (
            '@link::library("ws2_32")\n'
            '@link::name("WSAGetLastError")\n'
            "extern C fn live_ws_err(): c_int;\n"
            "fn main(): i32 { unsafe { discard live_ws_err(); } return 0; }\n"
            if os.name == "nt"
            else
            '@link::library("m")\n'
            "extern C fn sqrt(x: f64): f64;\n"
            "fn main(): i32 { unsafe { if (sqrt(4.0) == 2.0) { return 0; } } return 1; }\n"
        ),
        encoding="utf-8",
    )
    sys_exe = work / f"sys_demand{EXE}"
    sys_line = work / "sys_demand.link"
    res_sys = run_cruxc(
        clynxc,
        ["build", str(dead_and_live_sys), "-o", str(sys_exe), "--cache-root", str(work / "cache-sys")],
        env_extra={"CRUX_INTERNAL_LINK_LINE": str(sys_line)},
        cwd=work,
    )
    assert res_sys.returncode == 0, res_sys.stdout + res_sys.stderr
    sline = sys_line.read_text(encoding="utf-8")
    assert "nonexistent_dead_sys_lib" not in sline and "nonexistent_dead_global_lib" not in sline, sline
    expected_arg = "ws2_32.lib" if os.name == "nt" else "-lm"
    assert expected_arg in sline, f"expected {expected_arg} in:\n{sline}"
    assert subprocess.run([str(sys_exe)], timeout=60).returncode == 0

    # Fake vendor lib linked via reached extern C let + reached extern C fn.
    fake_vroot = work / "fake_vendor"
    make_fake_vendor(
        fake_vroot,
        work,
        "customglob",
        "int l51b_global_val = 42;\nint l51b_get_val(void) { return l51b_global_val; }\n",
    )
    glob_cx = work / "glob_demand.cx"
    glob_cx.write_text(
        "module glob_demand;\n"
        '@link::library("customglob")\n'
        "extern C let l51b_global_val: c_int;\n"
        "fn main(): i32 { unsafe { if (l51b_global_val == 42) { return 0; } } return 1; }\n",
        encoding="utf-8",
    )
    glob_exe = work / f"glob_demand{EXE}"
    glob_line = work / "glob_demand.link"
    res_glob = run_cruxc(
        clynxc,
        ["build", str(glob_cx), "-o", str(glob_exe), "--cache-root", str(work / "cache-glob")],
        env_extra={
            "CRUX_INTERNAL_VENDOR_ROOT": str(fake_vroot),
            "CRUX_INTERNAL_LINK_LINE": str(glob_line),
        },
        cwd=work,
    )
    assert res_glob.returncode == 0, res_glob.stdout + res_glob.stderr
    assert "customglob-1.0.a" in glob_line.read_text(encoding="utf-8")
    assert subprocess.run([str(glob_exe)], timeout=60).returncode == 0
    print("ok   4. system library + extern C let vendor demand & dead extern pruning")

    # 5. Security gates: invalid charsets, flags, traversal, overlong, wrong targets, excessive count.
    bad_cases = [
        ("flag_dash", '@link::library("-lfoo")\nextern C fn ext(): c_int;'),
        ("flag_double_dash", '@link::library("--export-dynamic")\nextern C fn ext(): c_int;'),
        ("flag_slash", '@link::library("/LIBPATH:c")\nextern C fn ext(): c_int;'),
        ("traversal_dotdot_slash", '@link::library("../evil")\nextern C fn ext(): c_int;'),
        ("traversal_mid_dotdot", '@link::library("a..b")\nextern C fn ext(): c_int;'),
        ("leading_dot", '@link::library(".hidden")\nextern C fn ext(): c_int;'),
        ("trailing_dot", '@link::library("trailing.")\nextern C fn ext(): c_int;'),
        ("path_sep", '@link::library("dir/lib")\nextern C fn ext(): c_int;'),
        ("backslash", '@link::library("dir\\\\lib")\nextern C fn ext(): c_int;'),
        ("empty_name", '@link::library("")\nextern C fn ext(): c_int;'),
        ("whitespace", '@link::library("foo bar")\nextern C fn ext(): c_int;'),
        ("colon", '@link::library("windows:ws2_32")\nextern C fn ext(): c_int;'),
        ("plus_disallowed", '@link::library("std++")\nextern C fn ext(): c_int;'),
        ("overlong_129", f'@link::library("{"a" * 129}")\nextern C fn ext(): c_int;'),
        ("non_extern_fn", '@link::library("m")\nfn helper() {}'),
        ("export_c_fn", '@link::library("m")\nexport C fn cb(): c_int { return 0; }'),
        ("non_extern_let", '@link::library("m")\nlet G: i32 = 1;'),
    ]
    for idx, (label, decl) in enumerate(bad_cases):
        bad_file = work / f"sec_{label}.cx"
        bad_file.write_text(f"module sec_{idx};\n{decl}\nfn main() {{}}\n", encoding="utf-8")
        for cmd in ("check", "build"):
            args = [cmd, str(bad_file), "--format", "json"]
            if cmd == "build":
                args.extend(["-o", str(work / f"sec_{label}{EXE}"), "--cache-root", str(work / f"cache-sec-{label}")])
            r = run_cruxc(clynxc, args, cwd=work)
            assert r.returncode != 0, f"{label} ({cmd}) unexpectedly succeeded"
            data = json.loads(r.stdout)
            codes = {d["code"] for d in data.get("diagnostics", [])}
            assert "E0801" in codes or "E0901" in codes, f"{label} ({cmd}) diagnostics={data}"

    # Boundary pass: length 128 valid name + 260 externs sharing 1 name pass `check`.
    ok_boundary = work / "sec_ok_128_and_shared.cx"
    shared_decls = "\n".join(
        f'@link::library("{"a" * 128}")\nextern C fn s_{i}(): c_int;' for i in range(260)
    )
    ok_boundary.write_text(f"module sec_ok;\n{shared_decls}\nfn main() {{}}\n", encoding="utf-8")
    r_ok = run_cruxc(clynxc, ["check", str(ok_boundary)], cwd=work)
    assert r_ok.returncode == 0, f"valid 128-char / 260 shared externs failed check:\n{r_ok.stdout}\n{r_ok.stderr}"

    # Reject >256 distinct libraries in one attribute, across one module, and across 2 modules.
    attr_257 = ", ".join(f'"lib_{i}"' for i in range(257))
    f_attr_257 = work / "sec_attr_257.cx"
    f_attr_257.write_text(
        f"module sec_attr_257;\n@link::library({attr_257})\nextern C fn f(): c_int;\nfn main() {{}}\n",
        encoding="utf-8",
    )
    r_attr_257 = run_cruxc(clynxc, ["check", str(f_attr_257), "--format", "json"], cwd=work)
    assert r_attr_257.returncode != 0
    assert "E0802" in {d["code"] for d in json.loads(r_attr_257.stdout)["diagnostics"]}

    mod_257 = "\n".join(f'@link::library("lib_{i}")\nextern C fn f_{i}(): c_int;' for i in range(257))
    f_mod_257 = work / "sec_mod_257.cx"
    f_mod_257.write_text(f"module sec_mod_257;\n{mod_257}\nfn main() {{}}\n", encoding="utf-8")
    r_mod_257 = run_cruxc(clynxc, ["check", str(f_mod_257), "--format", "json"], cwd=work)
    assert r_mod_257.returncode != 0
    assert "E0801" in {d["code"] for d in json.loads(r_mod_257.stdout)["diagnostics"]}

    prog_dir = work / "sec_prog_257"
    prog_dir.mkdir()
    dep_decls = "\n".join(f'@link::library("dep_{i}")\npub extern C fn d_{i}(): c_int;' for i in range(200))
    (prog_dir / "dep.cx").write_text(f"module dep;\n{dep_decls}\n", encoding="utf-8")
    main_decls = "\n".join(f'@link::library("app_{i}")\nextern C fn a_{i}(): c_int;' for i in range(57))
    (prog_dir / "main.cx").write_text(
        f"module app;\nimport dep;\n{main_decls}\nfn main() {{}}\n", encoding="utf-8"
    )
    r_prog_257 = run_cruxc(clynxc, ["check", str(prog_dir / "main.cx"), "--format", "json"], cwd=prog_dir)
    assert r_prog_257.returncode != 0
    assert "E0801" in {d["code"] for d in json.loads(r_prog_257.stdout)["diagnostics"]}
    print("ok   5. security gates reject invalid charsets/flags/traversal/targets/>256 libs")

    shutil.rmtree(work, ignore_errors=True)
    print("test_l5_1b_link_demand: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
