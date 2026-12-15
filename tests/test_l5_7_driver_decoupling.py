"""L5.7 Part 2: Verify std::sql/std::http decoupling and extracted package isolation.

Verifies:
1. All extracted driver/policy modules (`sql/{sqlite,odbc,table,pg,mysql,tds,...}`,
   `net/{quic,smtp}`, `http/{h3,conditional}`, `sys/vendor/{sqlite,ngtcp2}`, `validate`,
   `jobs`) are removed from `stdlib/std/`.
2. `import std::sql`, `import std::sql::pool`, `import std::sql::async_sql`,
   `import std::sql::conn`, `import std::http`, and `import std::http::message` check and build
   with ZERO driver or `sqlite`/`ngtcp2` dependencies under an empty vendor root.
3. Extracted packages (`sql-sqlite`, `sql-odbc`, `sql-wire`, `sql-table`, `quic`, `http3`, `smtp`,
   `validate`, `jobs`, `http-conditional`) in `agni-packages` check cleanly and run end-to-end
   (`sql_sqlite::open_memory_pool` + `jobs::scope` S1-S2 borrow + `http_conditional` + `validate`).

Usage:
  python -I tests/test_l5_7_driver_decoupling.py [<agnic>] [<work_dir>]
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

FORBIDDEN_SQL_DRIVER_FRAGMENTS = (
    "/sql/pg/",
    "/sql/mysql/",
    "/sql/tds/",
    "/sql/sqlite.agni",
    "/sql/odbc.agni",
    "/sql/wire/conn.agni",
    "/sql/async_sql/pg.agni",
    "/sql/async_sql/mysql.agni",
    "/sql/async_sql/tds.agni",
    "/sys/vendor/sqlite.agni",
)


def find_agnic(explicit=None):
    cands: list[Path] = []
    if explicit:
        cands.append(Path(explicit).resolve())
    for key in ("AGNI_COMPILER", "CRUX_BIN"):
        if raw := os.environ.get(key, "").strip():
            cands.append(Path(raw).expanduser().resolve())
    cands.extend((
        REPO / "build-release" / f"agnic{EXE}",
        REPO / "build" / f"agnic{EXE}",
        REPO / "build" / "Release" / f"agnic{EXE}",
    ))
    for cand in cands:
        if cand.is_file():
            return cand
    raise RuntimeError("agnic binary not found")


def find_vendor_stage(agnic):
    cands: list[Path] = []
    if raw := os.environ.get("CRUX_INTERNAL_VENDOR_ROOT", "").strip():
        cands.append(Path(raw).expanduser().resolve())
    cands.extend((
        agnic.parent / "vendor-stage",
        agnic.parent.parent / "vendor-stage",
        REPO / "build-release" / "vendor-stage",
    ))
    if len(REPO.parents) > 1:
        cands.append(REPO.parents[1] / "cairn" / "build-release" / "vendor-stage")
    for cand in cands:
        if (cand / "sqlite" / "DEPS").is_file():
            return cand
    return None


def run_agnic(agnic, args, env_extra=None, cwd=None):
    env = dict(os.environ)
    for key in (
        "CRUX_INTERNAL_VENDOR_LINKS",
        "CRUX_INTERNAL_VENDOR_ROOT",
        "CRUX_INTERNAL_LINK_LINE",
    ):
        env.pop(key, None)
    env["AGNI_STD_CACHE"] = "off"
    if env_extra:
        env.update(env_extra)
    return subprocess.run(
        [str(agnic), *args],
        capture_output=True,
        text=True,
        timeout=300,
        cwd=str(cwd) if cwd else None,
        env=env,
    )


def parse_depfile(dep_path: Path) -> list[str]:
    text = dep_path.read_text(encoding="utf-8")
    # Depfile starts with "<target>: \\" followed by indented paths.
    lines = text.splitlines()[1:]
    paths = []
    for line in lines:
        cleaned = line.strip()
        if cleaned.endswith("\\"):
            cleaned = cleaned[:-1].strip()
        if cleaned:
            paths.append(cleaned.replace("\\", "/").lower())
    return paths


def check_sql_deps(agnic: Path, work: Path, label: str, code: str) -> int:
    case_dir = work / label
    case_dir.mkdir(parents=True, exist_ok=True)
    src = case_dir / "main.agni"
    dep = case_dir / f"{label}.d"
    src.write_text(code, encoding="utf-8")
    res = run_agnic(
        agnic,
        [
            "check",
            str(src),
            "--std-root",
            str(REPO / "stdlib"),
            "--emit-deps",
            str(dep),
            "--no-daemon",
        ],
    )
    assert res.returncode == 0, f"{label} check failed:\n{res.stdout}\n{res.stderr}"
    deps = parse_depfile(dep)
    bad = [
        p
        for p in deps
        if any(frag in p for frag in FORBIDDEN_SQL_DRIVER_FRAGMENTS)
    ]
    assert not bad, f"{label} unexpectedly pulled concrete SQL driver deps:\n{bad}"
    return len(deps)


def find_packages_root() -> Path | None:
    cands: list[Path] = []
    for key in ("AGNI_PACKAGES_DIR", "CRUX_PACKAGES_DIR"):
        raw = os.environ.get(key, "").strip()
        if raw:
            cands.append(Path(raw).expanduser().resolve())
    cands.append(REPO.parent / "agni-packages" / "packages")
    if len(REPO.parents) > 1:
        cands.append(REPO.parents[1] / "agni-packages" / "packages")
    for cand in cands:
        if (cand / "sql-sqlite" / "agni.toml").is_file() and (cand / "http3" / "agni.toml").is_file():
            return cand
    return None


def main():
    agnic = find_agnic(sys.argv[1] if len(sys.argv) > 1 else None)
    work = (
        Path(sys.argv[2]).resolve()
        if len(sys.argv) > 2
        else (REPO / "build-release" / "test-l5-7")
    )
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)

    # 1b. Extracted modules must be absent from stdlib/std.
    removed_paths = (
        "sql/sqlite.agni",
        "sql/odbc.agni",
        "sql/table.agni",
        "sql/pg/conn.agni",
        "sql/mysql/conn.agni",
        "sql/tds/conn.agni",
        "sql/wire/conn.agni",
        "sql/async_sql/pg.agni",
        "sql/async_sql/mysql.agni",
        "sql/async_sql/tds.agni",
        "net/quic.agni",
        "net/smtp.agni",
        "http/h3.agni",
        "http/conditional.agni",
        "sys/vendor/sqlite.agni",
        "sys/vendor/ngtcp2.agni",
        "validate.agni",
        "jobs.agni",
    )
    for rel in removed_paths:
        assert not (REPO / "stdlib" / "std" / rel).exists(), f"extracted file still in std: {rel}"

    # 1. std::sql::{..., pool, async_sql, conn} check with ZERO concrete driver deps.
    sql_n = check_sql_deps(
        agnic,
        work,
        "sql_root",
        "module app;\n"
        "import std::sql;\n"
        "fn touch(c: &sql::Connection) { discard c; }\n"
        "fn main(): i32 { return 0; }\n",
    )
    pool_n = check_sql_deps(
        agnic,
        work,
        "sql_pool",
        "module app;\n"
        "import std::sql::pool::PoolConfig;\n"
        "fn main(): i32 {\n"
        "    let cfg = PoolConfig.default();\n"
        "    if (cfg.max_size == 0) { return 1; }\n"
        "    return 0;\n"
        "}\n",
    )
    async_n = check_sql_deps(
        agnic,
        work,
        "sql_async",
        "module app;\n"
        "import std::sql::async_sql::AsyncConnection;\n"
        "import std::sql::async_sql::driver::AsyncConnector;\n"
        "fn touch(c: &AsyncConnector) { discard c; }\n"
        "fn main(): i32 { return 0; }\n",
    )
    conn_n = check_sql_deps(
        agnic,
        work,
        "sql_conn",
        "module app;\n"
        "import std::sql::conn::Connection;\n"
        "import std::sql::conn::SqlExecutor;\n"
        "fn is_broken(c: &Connection): bool { return c.is_broken(); }\n"
        "fn main(): i32 { return 0; }\n",
    )

    # 2. std::http::message::alt_svc_value builds & links cleanly with ZERO vendor root / ngtcp2.
    empty_vendor = work / "empty_vendor"
    empty_vendor.mkdir()
    http_dir = work / "http_altsvc"
    http_dir.mkdir()
    http_src = http_dir / "main.agni"
    http_dep = http_dir / "http_altsvc.d"
    http_exe = http_dir / f"http_altsvc{EXE}"
    http_link = http_dir / "http_altsvc.link"
    http_cache = http_dir / "cache"
    http_src.write_text(
        "module app;\n"
        "import std::http::message::alt_svc_value;\n"
        "import std::time::duration::Duration;\n"
        "fn main(): i32 {\n"
        "    let s = alt_svc_value(443, Duration.from_secs(86400));\n"
        "    if (s == \"h3=\\\":443\\\"; ma=86400\") { return 0; }\n"
        "    return 1;\n"
        "}\n",
        encoding="utf-8",
    )
    chk_http = run_agnic(
        agnic,
        [
            "check",
            str(http_src),
            "--std-root",
            str(REPO / "stdlib"),
            "--emit-deps",
            str(http_dep),
            "--no-daemon",
        ],
    )
    assert chk_http.returncode == 0, f"http_altsvc check failed:\n{chk_http.stdout}\n{chk_http.stderr}"
    http_deps = parse_depfile(http_dep)
    bad_http = [
        p
        for p in http_deps
        if any(frag in p for frag in ("/http/h3.agni", "/net/quic", "/sys/vendor/ngtcp2.agni"))
    ]
    assert not bad_http, f"http::message unexpectedly pulled QUIC/H3 deps:\n{bad_http}"

    bld_http = run_agnic(
        agnic,
        [
            "build",
            str(http_src),
            "-o",
            str(http_exe),
            "--std-root",
            str(REPO / "stdlib"),
            "--cache-root",
            str(http_cache),
        ],
        env_extra={
            "CRUX_INTERNAL_VENDOR_ROOT": str(empty_vendor),
            "CRUX_INTERNAL_LINK_LINE": str(http_link),
        },
        cwd=http_dir,
    )
    assert bld_http.returncode == 0, f"http_altsvc build failed:\n{bld_http.stdout}\n{bld_http.stderr}"
    if http_link.is_file():
        link_text = http_link.read_text(encoding="utf-8").lower()
        assert "ngtcp2" not in link_text, f"http_altsvc unexpectedly linked ngtcp2:\n{link_text}"
    ran_http = subprocess.run([str(http_exe)], capture_output=True, text=True, timeout=60)
    assert ran_http.returncode == 0, f"http_altsvc runtime failed: exit={ran_http.returncode}"

    # 3. Retained std::http builds cleanly without ngtcp2/h3/quic/conditional.
    http_root_src = work / "http_root_check.agni"
    http_root_src.write_text(
        "module app;\n"
        "import std::http;\n"
        "import std::http::message::alt_svc_value;\n"
        "import std::time::duration::Duration;\n"
        "fn check_call(s: &http::Server) {\n"
        "    discard s;\n"
        "    let alt = alt_svc_value(443, Duration.from_secs(60));\n"
        "    discard move alt;\n"
        "}\n"
        "fn main(): i32 { return 0; }\n",
        encoding="utf-8",
    )
    http_root_dep = work / "http_root.d"
    chk_h = run_agnic(
        agnic,
        ["check", str(http_root_src), "--std-root", str(REPO / "stdlib"), "--emit-deps", str(http_root_dep), "--no-daemon"],
    )
    assert chk_h.returncode == 0, f"std::http check failed:\n{chk_h.stdout}\n{chk_h.stderr}"
    http_root_deps = parse_depfile(http_root_dep)
    assert not any(
        frag in p for p in http_root_deps for frag in ("/http/h3.agni", "/net/quic", "/sys/vendor/ngtcp2.agni", "/http/conditional.agni")
    ), f"std::http unexpectedly pulled extracted deps:\n{http_root_deps}"

    # 4. Extracted packages in agni-packages: ALL 10 check on windows-x64 + linux-x64, plus SQLite/jobs/http_conditional/validate runtime.
    EXTRACTED_PACKAGES = (
        "sql-sqlite",
        "sql-odbc",
        "sql-wire",
        "sql-table",
        "quic",
        "http3",
        "smtp",
        "validate",
        "jobs",
        "http-conditional",
    )
    pkgs_root = find_packages_root()
    vendor_stage = find_vendor_stage(agnic)
    if pkgs_root is None or vendor_stage is None:
        if os.environ.get("AGNI_ALLOW_MISSING_PACKAGES") != "1":
            raise AssertionError(
                f"L5.7 requires sibling agni-packages ({pkgs_root}) and vendor-stage ({vendor_stage}); "
                "set AGNI_ALLOW_MISSING_PACKAGES=1 only outside gate runs"
            )
    if pkgs_root is not None and vendor_stage is not None:
        agni_bin = agnic.parent / f"agni{EXE}"
        assert agni_bin.is_file(), f"expected agni alongside {agnic}"
        pkg_cache_dir = work / "pkg_check_cache"
        pkg_env = dict(
            os.environ,
            AGNI_DAEMON="off",
            AGNI_STD_CACHE="off",
            AGNI_STDLIB_DIR=str(REPO / "stdlib"),
            CRUX_INTERNAL_VENDOR_ROOT=str(vendor_stage),
        )
        for pkg_name in EXTRACTED_PACKAGES:
            pkg_toml = pkgs_root / pkg_name / "agni.toml"
            assert pkg_toml.is_file(), f"missing extracted package manifest: {pkg_toml}"
            for target in ("windows-x64", "linux-x64"):
                chk = subprocess.run(
                    [
                        str(agni_bin),
                        "check",
                        "--manifest-path",
                        str(pkg_toml),
                        "--target",
                        target,
                        "--cache-dir",
                        str(pkg_cache_dir),
                    ],
                    capture_output=True,
                    text=True,
                    env=pkg_env,
                    timeout=120,
                )
                assert chk.returncode == 0, (
                    f"extracted pkg {pkg_name} ({target}) check failed:\n{chk.stdout}\n{chk.stderr}"
                )
        app_dir = work / "pkg_consumer"
        (app_dir / "src").mkdir(parents=True)
        (app_dir / "agni.toml").write_text(
            "[package]\n"
            "name = 'l57_consumer'\n"
            "version = '0.1.0'\n"
            "entry = 'src/main.agni'\n\n"
            "[dependencies]\n"
            f"sql_sqlite = {{ path = '{(pkgs_root / 'sql-sqlite').as_posix()}' }}\n"
            f"jobs = {{ path = '{(pkgs_root / 'jobs').as_posix()}' }}\n"
            f"http_conditional = {{ path = '{(pkgs_root / 'http-conditional').as_posix()}' }}\n"
            f"validate = {{ path = '{(pkgs_root / 'validate').as_posix()}' }}\n",
            encoding="utf-8",
            newline="\n",
        )
        (app_dir / "src" / "main.agni").write_text(
            "module main;\n"
            "import http_conditional;\n"
            "import jobs;\n"
            "import sql_sqlite;\n"
            "import std::sql::conn::Connection;\n"
            "import std::sql::error::SqlError;\n"
            "import std::sql::pool::PoolConfig;\n"
            "import std::sql::value::SqlParam;\n"
            "import std::string::String;\n"
            "import validate;\n"
            "\n"
            "struct Item { pub id: i64; pub name: String; }\n"
            "\n"
            "fn run_sqlite(): i32 fails SqlError {\n"
            "    var pool = try sql_sqlite::open_memory_pool(PoolConfig.default());\n"
            "    var lease = try pool.acquire();\n"
            "    let empty: SqlParam[0] = [];\n"
            "    discard try lease.exec_sv(\"CREATE TABLE items (id INTEGER PRIMARY KEY, name TEXT NOT NULL)\", &empty);\n"
            "    let name_val = String.from(\"alpha\");\n"
            "    let rows_ins = try lease.exec_args(\"INSERT INTO items (name) VALUES (?)\", &name_val);\n"
            "    if (rows_ins != 1) { return ok(2); }\n"
            "    var st = try lease.conn().prepare(\"SELECT id, name FROM items ORDER BY id\");\n"
            "    var cur = try st.cursor(&empty);\n"
            "    if let r = try cur.next_ref() {\n"
            "        let item = try r.decode<Item>();\n"
            "        if (item.id != 1 || item.name != \"alpha\") { return ok(5); }\n"
            "    } else {\n"
            "        return ok(6);\n"
            "    }\n"
            "    return ok(0);\n"
            "}\n"
            "\n"
            "fn main(): i32 {\n"
            "    let xs: i32[3] = [10, 20, 12];\n"
            "    let s: Slice<i32> = xs[0..3];\n"
            "    let job_sum = jobs::scope(fn(sc: &jobs::Scope): i32 {\n"
            "        let h = sc.start(fn(): i32 { return s[0] + s[1] + s[2]; });\n"
            "        return (move h).join();\n"
            "    });\n"
            "    if (job_sum != 42) { return 7; }\n"
            "    let tag = http_conditional::etag_from_bytes(\"abc\".bytes());\n"
            "    if (tag.is_empty()) { return 8; }\n"
            "    let nl = validate::NonBlank {};\n"
            "    discard nl;\n"
            "    match run_sqlite() {\n"
            "        ok(code) => { return code; },\n"
            "        err(_) => { return 99; },\n"
            "    }\n"
            "}\n",
            encoding="utf-8",
            newline="\n",
        )
        f_res = subprocess.run(
            [str(agni_bin), "fetch", "--manifest-path", str(app_dir / "agni.toml")],
            capture_output=True,
            text=True,
            env=pkg_env,
            timeout=120,
        )
        assert f_res.returncode == 0, f"pkg consumer fetch failed:\n{f_res.stdout}\n{f_res.stderr}"
        b_res = subprocess.run(
            [str(agni_bin), "build", "--manifest-path", str(app_dir / "agni.toml")],
            capture_output=True,
            text=True,
            env=pkg_env,
            timeout=180,
        )
        assert b_res.returncode == 0, f"pkg consumer build failed:\n{b_res.stdout}\n{b_res.stderr}"
        found = list(app_dir.rglob(f"l57_consumer{EXE}"))
        assert found, f"consumer exe not found under {app_dir}"
        out_exe = found[0]
        ran_pkg = subprocess.run([str(out_exe)], capture_output=True, text=True, timeout=60)
        assert ran_pkg.returncode == 0, f"pkg consumer run failed: exit={ran_pkg.returncode}\n{ran_pkg.stdout}\n{ran_pkg.stderr}"

    # 5. Security regression checks: vendor crux_* reserve, @runtime::scope UAF/receiver gates, unsafe SPIs.
    sec_env = dict(os.environ, AGNI_DAEMON="off", AGNI_STD_CACHE="off")
    def expect_fail(name: str, code: str, expected_code: str) -> None:
        case_dir = work / f"sec_{name}"
        case_dir.mkdir(parents=True, exist_ok=True)
        src = case_dir / "main.agni"
        src.write_text(code, encoding="utf-8", newline="\n")
        res = run_agnic(
            agnic,
            [
                "check",
                str(src),
                "--std-root",
                str(REPO / "stdlib"),
                "--format",
                "json",
                "--no-daemon",
            ],
        )
        assert res.returncode != 0, f"sec_{name} unexpectedly passed check"
        diag = json.loads(res.stdout)["diagnostics"]
        assert any(d["code"] == expected_code for d in diag), (
            f"sec_{name}: expected {expected_code}, got {diag}"
        )

    expect_fail(
        "vendor_crux_panic",
        'module main;\n@link::library("myvendor")\n@link::vendor\n'
        'extern C fn crux_panic(msg: const u8*, len: usize): never;\n'
        "fn main() {}\n",
        "E0611",
    )
    expect_fail(
        "vendor_crux_allocate",
        'module main;\n@link::library("myvendor")\n@link::vendor\n'
        'extern C fn crux_allocate(size: usize, align: usize): u8*;\n'
        "fn main() {}\n",
        "E0611",
    )
    expect_fail(
        "vendor_crux_global_mismatch",
        'module main;\n@link::library("myvendor")\n@link::vendor\n'
        'extern C let crux_other_flag: c_int;\n'
        "fn main() {}\n",
        "E0611",
    )
    expect_fail(
        "safe_runtime_scope_uaf",
        "module main;\nimport std::thread;\n"
        '@runtime::scope("entry")\n'
        "fn trick<F: FnOnce(Slice<i32>)>(f: F) {\n"
        "    let local: i32[2] = [1, 2];\n"
        "    f(local[0..2]);\n"
        "}\n"
        "fn main() {\n"
        "    thread::scope(fn(outer_s: &thread::Scope) {\n"
        "        trick(fn(sl: Slice<i32>) {\n"
        "            let _h = outer_s.start(fn(): i32 { return sl[0]; });\n"
        "        });\n"
        "    });\n"
        "}\n",
        "E0801",
    )
    expect_fail(
        "cross_scope_outer_capture_bypass",
        "module main;\nimport std::thread;\n"
        "fn run_with(s: &thread::Scope, x: &i32) {\n"
        "    let _h = s.start(fn(): i32 { return *x; });\n"
        "}\n"
        "fn main() {\n"
        "    thread::scope(fn(outer_s: &thread::Scope) {\n"
        "        let local = 42;\n"
        "        thread::scope(fn(inner_s: &thread::Scope) {\n"
        "            discard inner_s;\n"
        "            run_with(outer_s, &local);\n"
        "        });\n"
        "    });\n"
        "}\n",
        "E0204",
    )
    expect_fail(
        "cross_scope_direct_outer_start",
        "module main;\nimport std::thread;\n"
        "struct Holder { s: &thread::Scope; }\n"
        "@runtime::scope(\"spawn\")\n"
        "fn Holder.start<F: FnOnce(): i32 + Transfer>(self: &Self, f: F): i32 {\n"
        "    var x = 0;\n"
        "    unsafe { let _p = &raw x; }\n"
        "    discard f;\n"
        "    return 0;\n"
        "}\n"
        "@runtime::scope(\"entry\")\n"
        "fn with_holder<F: FnOnce(&Holder): i32>(s: &thread::Scope, f: F): i32 {\n"
        "    let h = Holder { s: s };\n"
        "    return f(&h);\n"
        "}\n"
        "fn main() {\n"
        "    let outer_val = 99;\n"
        "    thread::scope(fn(outer_s: &thread::Scope) {\n"
        "        with_holder(outer_s, fn(h: &Holder): i32 {\n"
        "            discard h;\n"
        "            let j = outer_s.start(fn(): i32 { return outer_val; });\n"
        "            return (move j).join();\n"
        "        });\n"
        "    });\n"
        "}\n",
        "E0204",
    )
    expect_fail(
        "safe_release_boxed",
        "module main;\nimport std::sql::wire::boxed::box_value;\nimport std::sql::wire::boxed::release_boxed;\n"
        "fn main() { let p = box_value<i32>(1); release_boxed<i32>(p); }\n",
        "E0830",
    )
    expect_fail(
        "safe_async_wire_wake",
        "module main;\nimport std::sql::async_sql::driver::async_wire_wake;\n"
        "fn main() { async_wire_wake(0); }\n",
        "E0830",
    )
    expect_fail(
        "safe_futex_wait",
        "module main;\n"
        "@target::os(\"windows\")\nimport std::sys::windows as sys;\n"
        "@target::family(\"posix\")\nimport std::sys::posix as sys;\n"
        "import std::atomic::Atomic;\n"
        "fn main() { let a = Atomic<u32>.new(0); discard sys::futex_wait(a.as_ptr().cast_const(), 0, 1); }\n",
        "E0830",
    )
    expect_fail(
        "safe_sql_control_set_sqlite_db",
        "module main;\nimport std::sql::control::QueryControl;\n"
        "extern C fn noop_int(p: void*?) {}\n"
        "fn main() { let c = QueryControl.new(); c.get().set_sqlite_db(0, noop_int); }\n",
        "E0830",
    )
    expect_fail(
        "safe_sql_control_begin_odbc_call",
        "module main;\nimport std::sql::control::QueryControl;\n"
        "extern C fn noop_cancel(p: void*?): c_short { return 0; }\n"
        "fn main() { let c = QueryControl.new(); c.get().begin_odbc_call(null, noop_cancel); }\n",
        "E0830",
    )
    expect_fail(
        "safe_sql_control_begin_wire_call",
        "module main;\nimport std::sql::control::QueryControl;\n"
        "extern C fn noop_wake(addr: usize) { discard addr; }\n"
        "fn main() { let c = QueryControl.new(); c.get().begin_wire_call(1, noop_wake); }\n",
        "E0830",
    )
    expect_fail(
        "safe_sql_control_sqlite_progress_cb",
        "module main;\nimport std::sql::control::sqlite_progress_cb;\n"
        "fn main() { discard sqlite_progress_cb(null); }\n",
        "E0830",
    )

    print(f"L5.7 OK (deps: sql={sql_n}, pool={pool_n}, async_sql={async_n}, conn={conn_n}, http={len(http_root_deps)}, http_msg={len(http_deps)})")


if __name__ == "__main__":
    main()
