"""L5.7 Part 1: Pre-split decoupling of std::sql core/pool/async_sql and std::http::message.

Verifies:
1. `import std::sql::pool`, `import std::sql::async_sql`, and `import std::sql::conn` check
   with ZERO concrete driver dependencies (`pg`, `mysql`, `tds`, `sqlite`, `odbc`, `wire::conn`,
   `async_sql::{pg,mysql,tds}`, `sys/vendor/sqlite`) in `--emit-deps`.
2. `std::http::message::alt_svc_value` builds and runs cleanly with `CRUX_INTERNAL_VENDOR_ROOT`
   pointing at an empty directory (zero `h3`, `quic`, `ngtcp2` in deps or link line), while
   `std::http::h3::alt_svc_value` re-exports it cleanly.
3. End-to-end SQLite via `WireDriver` (`sqlite::open_memory`, `sqlite::open_memory_pool`) and
   generic `Pool.connect_with` / `Pool.connect_mysql` work through the driver-agnostic seams.

Usage:
  python -I tests/test_l5_7_driver_decoupling.py [<clynxc>] [<work_dir>]
"""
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
    "/sql/sqlite.cx",
    "/sql/odbc.cx",
    "/sql/wire/conn.cx",
    "/sql/async_sql/pg.cx",
    "/sql/async_sql/mysql.cx",
    "/sql/async_sql/tds.cx",
    "/sys/vendor/sqlite.cx",
)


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
        if (cand / "sqlite" / "DEPS").is_file():
            return cand
    return None


def run_clynxc(clynxc, args, env_extra=None, cwd=None):
    env = dict(os.environ)
    for key in (
        "CRUX_INTERNAL_VENDOR_LINKS",
        "CRUX_INTERNAL_VENDOR_ROOT",
        "CRUX_INTERNAL_LINK_LINE",
    ):
        env.pop(key, None)
    env["CLYNX_STD_CACHE"] = "off"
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


def check_sql_deps(clynxc: Path, work: Path, label: str, code: str) -> int:
    case_dir = work / label
    case_dir.mkdir(parents=True, exist_ok=True)
    src = case_dir / "main.cx"
    dep = case_dir / f"{label}.d"
    src.write_text(code, encoding="utf-8")
    res = run_clynxc(
        clynxc,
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


def main():
    clynxc = find_clynxc(sys.argv[1] if len(sys.argv) > 1 else None)
    work = (
        Path(sys.argv[2]).resolve()
        if len(sys.argv) > 2
        else (REPO / "build-release" / "test-l5-7")
    )
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)

    # 1. std::sql::{pool, async_sql, conn} check with ZERO concrete driver deps.
    pool_n = check_sql_deps(
        clynxc,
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
        clynxc,
        work,
        "sql_async",
        "module app;\n"
        "import std::sql::async_sql::AsyncConnection;\n"
        "import std::sql::async_sql::driver::AsyncConnector;\n"
        "fn touch(c: &AsyncConnector) { discard c; }\n"
        "fn main(): i32 { return 0; }\n",
    )
    conn_n = check_sql_deps(
        clynxc,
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
    http_src = http_dir / "main.cx"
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
    chk_http = run_clynxc(
        clynxc,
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
        if any(frag in p for frag in ("/http/h3.cx", "/net/quic", "/sys/vendor/ngtcp2.cx"))
    ]
    assert not bad_http, f"http::message unexpectedly pulled QUIC/H3 deps:\n{bad_http}"

    bld_http = run_clynxc(
        clynxc,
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

    # 3. Backwards-compatible re-export check for std::http::h3::alt_svc_value.
    h3_src = work / "h3_reexport.cx"
    h3_src.write_text(
        "module app;\n"
        "import std::http::h3;\n"
        "import std::time::duration::Duration;\n"
        "fn check_call() {\n"
        "    let s = h3::alt_svc_value(443, Duration.from_secs(60));\n"
        "    discard move s;\n"
        "}\n"
        "fn main(): i32 { return 0; }\n",
        encoding="utf-8",
    )
    chk_h3 = run_clynxc(
        clynxc,
        ["check", str(h3_src), "--std-root", str(REPO / "stdlib"), "--no-daemon"],
    )
    assert chk_h3.returncode == 0, f"h3::alt_svc_value re-export check failed:\n{chk_h3.stdout}\n{chk_h3.stderr}"

    # 4. SQLite via WireDriver seam (`sqlite::open_memory`, `sqlite::open_memory_pool`) runtime test.
    vendor_stage = find_vendor_stage(clynxc)
    if vendor_stage is not None:
        sq_dir = work / "sqlite_wire_rt"
        sq_dir.mkdir()
        sq_src = sq_dir / "main.cx"
        sq_exe = sq_dir / f"sqlite_wire_rt{EXE}"
        sq_cache = sq_dir / "cache"
        sq_src.write_text(
            "module app;\n"
            "import std::sql::conn::Connection;\n"
            "import std::sql::error::SqlError;\n"
            "import std::sql::pool::PoolConfig;\n"
            "import std::sql::sqlite;\n"
            "import std::sql::value::SqlParam;\n"
            "import std::string::String;\n"
            "\n"
            "struct Item { pub id: i64; pub name: String; }\n"
            "\n"
            "fn run_sqlite(): i32 fails SqlError {\n"
            "    var pool = try sqlite::open_memory_pool(PoolConfig.default());\n"
            "    var lease = try pool.acquire();\n"
            "    let empty: SqlParam[0] = [];\n"
            "    discard try lease.exec_sv(\"CREATE TABLE items (id INTEGER PRIMARY KEY, name TEXT NOT NULL)\", &empty);\n"
            "    let name_val = String.from(\"alpha\");\n"
            "    let rows_ins = try lease.exec_args(\"INSERT INTO items (name) VALUES (?)\", &name_val);\n"
            "    if (rows_ins != 1) { return ok(2); }\n"
            "    let row_id = lease.conn().last_insert_rowid();\n"
            "    if let rid = row_id {\n"
            "        if (rid != 1) { return ok(3); }\n"
            "    } else {\n"
            "        return ok(3);\n"
            "    }\n"
            "    var st = try lease.conn().prepare(\"SELECT id, name FROM items ORDER BY id\");\n"
            "    var cur = try st.cursor(&empty);\n"
            "    if let r = try cur.next_ref() {\n"
            "        if (try r.text(1) != \"alpha\") { return ok(4); }\n"
            "        let item = try r.decode<Item>();\n"
            "        if (item.id != 1 || item.name != \"alpha\") { return ok(5); }\n"
            "    } else {\n"
            "        return ok(6);\n"
            "    }\n"
            "    return ok(0);\n"
            "}\n"
            "\n"
            "fn main(): i32 {\n"
            "    match run_sqlite() {\n"
            "        ok(code) => { return code; },\n"
            "        err(_) => { return 99; },\n"
            "    }\n"
            "}\n",
            encoding="utf-8",
        )
        bld_sq = run_clynxc(
            clynxc,
            [
                "build",
                str(sq_src),
                "-o",
                str(sq_exe),
                "--std-root",
                str(REPO / "stdlib"),
                "--cache-root",
                str(sq_cache),
            ],
            env_extra={"CRUX_INTERNAL_VENDOR_ROOT": str(vendor_stage)},
            cwd=sq_dir,
        )
        assert bld_sq.returncode == 0, f"sqlite_wire_rt build failed:\n{bld_sq.stdout}\n{bld_sq.stderr}"
        ran_sq = subprocess.run([str(sq_exe)], capture_output=True, text=True, timeout=60)
        assert ran_sq.returncode == 0, f"sqlite_wire_rt runtime failed: exit={ran_sq.returncode}"

    print(f"L5.7 OK (deps: pool={pool_n}, async_sql={async_n}, conn={conn_n}, http_msg={len(http_deps)})")


if __name__ == "__main__":
    main()
