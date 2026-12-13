"""Fable Stdlib Ergonomics Batch 1 + G3.6 Tests."""

from __future__ import annotations

import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
REPO = HERE.parent
EXE = ".exe" if os.name == "nt" else ""


def find_clynxc() -> Path:
    if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
        cand = Path(sys.argv[1])
        if cand.is_file():
            sys.argv.pop(1)
            return cand.resolve()
    env_val = os.environ.get("CRUX_BIN", "").strip()
    if env_val and Path(env_val).is_file():
        return Path(env_val).resolve()
    for d in ("build-release", "build", "build-debug"):
        cand = REPO / d / f"clynxc{EXE}"
        if cand.is_file():
            return cand.resolve()
    raise RuntimeError("clynxc binary not found")


CLYNXC = find_clynxc()


def base_env() -> dict[str, str]:
    env = os.environ.copy()
    env.setdefault("CLYNX_STDLIB_DIR", str(REPO / "stdlib"))
    if "CLYNX_INTERNAL_VENDOR_ROOT" not in env:
        for cand in (
            REPO / "build-release" / "vendor-stage",
            REPO.parent / "cairn" / "build-release" / "vendor-stage",
        ):
            if cand.is_dir():
                env["CLYNX_INTERNAL_VENDOR_ROOT"] = str(cand)
                break
    env["CLYNX_STD_CACHE"] = "off"
    env["CLYNX_DAEMON"] = "off"
    env["CLYNX_COLOR"] = "never"
    return env


def run_clynxc(args: list[str], cwd: Path) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [str(CLYNXC), *args],
        cwd=cwd,
        env=base_env(),
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=180,
    )


def build_and_run_cx(code: str, tmp: Path, name: str, mode: str) -> int:
    src = tmp / f"{name}_{mode}.cx"
    exe = tmp / f"{name}_{mode}{EXE}"
    src.write_text(code, encoding="utf-8")
    flags = ["build", str(src), "-o", str(exe)]
    if mode == "release":
        flags.append("--release")
    res = run_clynxc(flags, tmp)
    if res.returncode != 0:
        raise AssertionError(f"clynxc {mode} build failed for {name}:\n{res.stdout}\n{res.stderr}")
    run = subprocess.run(
        [str(exe)],
        cwd=tmp,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=60,
    )
    if run.returncode != 0:
        raise AssertionError(
            f"{name} ({mode}) exited {run.returncode}:\nstdout={run.stdout}\nstderr={run.stderr}"
        )
    return run.returncode


class FableStdErgonomicsTests(unittest.TestCase):
    def run_both_modes(self, code: str, name: str) -> None:
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                with tempfile.TemporaryDirectory() as tmp:
                    self.assertEqual(build_and_run_cx(code, Path(tmp), name, mode), 0)

    def test_01_p0_2_string_fmt_handler(self) -> None:
        """String impl fmt::Handler supports direct interpolation via try_write plus format/write."""
        code = r'''module main;

import std::fmt;
import std::string::String;
import std::string::StringView;

pub struct MyErr impl fmt::Describe, Copy {
    pub code: i32;
}
pub fn MyErr.description(self: &Self): StringView {
    return "bad_input";
}

fn main(): i32 {
    var s = String.new();
    let n: i32 = -42;
    let u: u32 = 255;
    let flag = true;
    let ch = 'λ';
    let name = String.from("clynx");
    let pi: f64 = 3.14159;
    let e = MyErr { code: 7 };
    match s.try_write($"n={n} hex={u,4:X2} hex4={u:X4} b={flag} c={ch} s={name,-6} f={pi:F2} e={e}") {
        ok() => {},
        err(_) => { return 1; },
    }
    if (s != "n=-42 hex=  FF hex4=00FF b=true c=λ s=clynx  f=3.14 e=bad_input") {
        return 2;
    }

    // Grows past any fixed stack buffer size (> 4 KiB) without overflow.
    var big = String.new();
    var chunk = String.new();
    var i: usize = 0;
    while (i < 500) {
        chunk.push_str("0123456789");
        i += 1;
    }
    match big.try_write($"head:{chunk}:tail") {
        ok() => {},
        err(_) => { return 3; },
    }
    if (big.len() != 5010) { return 4; }

    // Constant-folded $"..." with String.format and String.write.
    let c_txt = String.format($"val={"12"}");
    if (c_txt != "val=12") { return 5; }
    let raw_txt = String.format("raw-text");
    if (raw_txt != "raw-text") { return 6; }
    var w = String.from("a:");
    w.write($"b");
    if (w != "a:b") { return 7; }

    return 0;
}
'''
        self.run_both_modes(code, "p0_2_string_fmt")

    def test_02_p1_9_guard_deref_and_deref_mut(self) -> None:
        """MutexGuard, RwLockReadGuard, and RwLockWriteGuard implement Deref/DerefMut cleanly."""
        code = r'''module main;

import std::sync::mutex::Mutex;
import std::sync::rwlock::RwLock;

struct Counter {
    pub count: i32;
    pub label: i32;
}
fn Counter.total(self: &Self): i32 {
    return self.count + self.label;
}
fn Counter.inc(self: &mut Self, delta: i32) {
    self.count += delta;
}

fn main(): i32 {
    let m = Mutex.new(Counter { count: 10, label: 5 });
    {
        var g = m.lock();
        if (g.count != 10 || g.total() != 15) { return 1; }
        g.count += 5;
        g.inc(3);
        if (g.get().count != 18) { return 2; }
        g.get_mut().label = 2;
    }
    {
        let g2 = m.lock();
        if (g2.total() != 20) { return 3; }
    }

    let rw = RwLock.new(Counter { count: 100, label: 7 });
    {
        let rg = rw.read();
        if (rg.count != 100 || rg.total() != 107 || rg.get().count != 100) { return 4; }
    }
    {
        var wg = rw.write();
        wg.count += 10;
        wg.inc(5);
        wg.get_mut().label = 8;
        if (wg.total() != 123) { return 5; }
    }
    {
        let rg2 = rw.read();
        if (rg2.count != 115 || rg2.label != 8) { return 6; }
    }
    return 0;
}
'''
        self.run_both_modes(code, "p1_9_guard_deref")

        bad_cases = [
            (
                "read_guard_no_mut.cx",
                "module main;\nimport std::sync::rwlock::RwLock;\n"
                "struct C { pub x: i32; }\n"
                "fn main(): i32 {\n"
                "    let rw = RwLock.new(C { x: 1 });\n"
                "    var rg = rw.read();\n"
                "    rg.x = 2;\n"
                "    return 0;\n"
                "}\n",
            ),
            (
                "mutex_no_deref.cx",
                "module main;\nimport std::sync::mutex::Mutex;\n"
                "struct C { pub x: i32; }\n"
                "fn main(): i32 {\n"
                "    let m = Mutex.new(C { x: 1 });\n"
                "    return m.x;\n"
                "}\n",
            ),
        ]
        with tempfile.TemporaryDirectory() as tmp:
            tdir = Path(tmp)
            for fname, bad in bad_cases:
                with self.subTest(neg=fname):
                    p = tdir / fname
                    p.write_text(bad, encoding="utf-8")
                    res = run_clynxc(["check", str(p)], tdir)
                    self.assertNotEqual(res.returncode, 0, f"{fname} unexpectedly compiled")

    def test_03_p1_11_option_result_combinators(self) -> None:
        """Option.ok_or_else and Result.{map, and_then, or_else} work with non-Copy values and lazy closures."""
        code = r'''module main;

import std::ops::Eq;
import std::option;
import std::result;
import std::string::String;

pub enum Err impl Copy, Eq {
    missing,
    bad,
    recovered,
}

fn parse_pos(n: i32): i32 fails Err {
    if (n > 0) { return ok(n * 2); }
    return err(.bad);
}

fn non_empty(s: String): i32 fails Err {
    if (s.len() == 0) { return err(.missing); }
    return ok(s.len() as i32);
}

fn main(): i32 {
    var lazy_calls: i32 = 0;
    let some_v: i32? = 21;
    let r1 = some_v.ok_or_else(fn (): Err {
        lazy_calls += 1;
        return .missing;
    });
    if ((r1.ok() ?? 0) != 21 || lazy_calls != 0) { return 1; }

    let none_v: i32? = null;
    let r2 = none_v.ok_or_else(fn (): Err {
        lazy_calls += 1;
        return .missing;
    });
    if ((r2.err() ?? .bad) != .missing || lazy_calls != 1) { return 2; }

    let m1 = parse_pos(5).map(fn (x: i32): i32 { return x + 1; });
    if ((m1.ok() ?? 0) != 11) { return 3; }

    let s_ok: Result<String, Err> = ok(String.from("hello"));
    let s_len = (move s_ok)
        .map(fn (s: String): String {
            var out = move s;
            out.push_str("!");
            return move out;
        })
        .and_then(fn (s: String): i32 fails Err { return non_empty(move s); });
    if ((s_len.ok() ?? 0) != 6) { return 4; }

    var or_calls: i32 = 0;
    let ok_keep = parse_pos(3).or_else(fn (_e: Err): i32 fails Err {
        or_calls += 1;
        return ok(99);
    });
    if ((ok_keep.ok() ?? 0) != 6 || or_calls != 0) { return 5; }

    let recovered = parse_pos(-1).or_else(fn (e: Err): i32 fails Err {
        or_calls += 1;
        if (e != .bad) { return err(.recovered); }
        return ok(77);
    });
    if ((recovered.ok() ?? 0) != 77 || or_calls != 1) { return 6; }

    let still_err = parse_pos(-1).or_else(fn (_e: Err): i32 fails Err { return err(.recovered); });
    if ((still_err.err() ?? .bad) != .recovered) { return 7; }

    return 0;
}
'''
        self.run_both_modes(code, "p1_11_combinators")

    def test_04_p2_2_map_get_or_insert_str(self) -> None:
        """Map<String, V>.get_or_insert_str / _with / try_ probe once and avoid String allocation on hit."""
        code = r'''module main;

import std::collection::Map;
import std::string::String;
import std::string::StringView;

fn bump(m: &mut Map<String, i32>, key: StringView): i32 {
    let slot = m.get_or_insert_str(key, 0);
    *slot += 1;
    return *slot;
}

fn main(): i32 {
    var m: Map<String, i32> = Map.new();
    if (bump(&mut m, "hits") != 1) { return 1; }
    if (bump(&mut m, "hits") != 2) { return 2; }
    let kept = m.get_or_insert_str("hits", 999);
    if (*kept != 2) { return 3; }

    var make_calls: i32 = 0;
    let a = m.get_or_insert_str_with("lazy", fn (): i32 {
        make_calls += 1;
        return 42;
    });
    if (*a != 42 || make_calls != 1) { return 4; }
    let b = m.get_or_insert_str_with("lazy", fn (): i32 {
        make_calls += 1;
        return 999;
    });
    if (*b != 42 || make_calls != 1) { return 5; }

    let tc = match m.try_get_or_insert_str("try_key", 7) { ok(p) => *p, err(_) => { return 6; } };
    let td = match m.try_get_or_insert_str("try_key", 88) { ok(p) => *p, err(_) => { return 7; } };
    if (tc != 7 || td != 7 || m.len() != 3) { return 8; }

    return 0;
}
'''
        self.run_both_modes(code, "p2_2_map_get_or_insert_str")

    def test_05_sql_executor_prepare_streaming(self) -> None:
        """SqlExecutor.prepare compiles and streams RowRef uniformly on Connection, Tx, Savepoint, PooledConn."""
        code = r'''module main;

import std::sql::conn::Connection;
import std::sql::conn::SqlExecutor;
import std::sql::error::SqlError;
import std::sql::pool::Pool;
import std::sql::pool::PoolConfig;
import std::sql::testing::FakeCell;
import std::sql::testing::FakeResult;
import std::sql::testing::FakeServer;
import std::sql::value::SqlParam;
import std::string::String;

fn sum_items<ref E: SqlExecutor>(exec: &mut E, min_id: i64): i64 fails SqlError {
    var st = try exec.prepare("SELECT id, tag, score FROM items WHERE id >= ?1 ORDER BY id");
    let params: SqlParam[1] = [SqlParam.i64_val { v: min_id }];
    var rows = try st.cursor(&params);
    var acc: i64 = 0;
    while (true) {
        if let rr = try rows.next_ref() {
            let id = try rr.get<i64>(0);
            let tag = try rr.text(1);
            let score = try rr.get<i64>(2);
            acc += id + (tag.byte_len() as i64) + score;
        } else {
            break;
        }
    }
    return ok(acc);
}

fn make_fake_result(): FakeResult {
    var r = FakeResult.new();
    r.col("id");
    r.col("tag");
    r.col("score");
    r.row();
    r.cell(FakeCell.int { v: 1 });
    r.cell(FakeCell.text { v: String.from("aa") });
    r.cell(FakeCell.int { v: 10 });
    r.row();
    r.cell(FakeCell.int { v: 2 });
    r.cell(FakeCell.text { v: String.from("bbb") });
    r.cell(FakeCell.int { v: 20 });
    return move r;
}

fn run_sql(): i32 fails SqlError {
    let sql = "SELECT id, tag, score FROM items WHERE id >= ?1 ORDER BY id";
    let expected: i64 = (1 + 2 + 10) + (2 + 3 + 20);
    let srv = FakeServer.new(.sqlite);
    srv.on_query(sql, make_fake_result());
    srv.on_exec("SAVEPOINT sp1", 0);
    srv.on_exec("RELEASE SAVEPOINT sp1", 0);

    // 1. Direct Connection through SqlExecutor.prepare
    var conn = srv.connect();
    if ((try sum_items(&mut conn, 1)) != expected) { return ok(1); }

    // 2. Tx + Savepoint through SqlExecutor.prepare
    {
        var tx = try conn.begin();
        if ((try sum_items(&mut tx, 1)) != expected) { return ok(2); }
        {
            var sp = try tx.savepoint("sp1");
            if ((try sum_items(&mut sp, 1)) != expected) { return ok(3); }
            try sp.release();
        }
        try tx.commit();
    }

    // 3. PooledConn through SqlExecutor.prepare
    var cfg = PoolConfig.default();
    cfg.max_size = 1;
    let pool = try srv.pool(cfg);
    {
        var pc = try pool.acquire();
        if ((try sum_items(&mut pc, 1)) != expected) { return ok(4); }
    }
    pool.close();

    return ok(0);
}

fn main(): i32 {
    return match run_sql() {
        ok(c) => c,
        err(_) => 99,
    };
}
'''
        self.run_both_modes(code, "sql_executor_prepare")

    def test_06_g3_6_request_scheme_and_is_secure(self) -> None:
        """http::Request carries validated scheme + is_secure with safe defaults."""
        code = r'''module main;

import std::collection::ArrayList;
import std::http::message::Request;
import std::http::message::Scheme;
import std::http::types::Headers;
import std::http::types::Method;
import std::http::types::QueryParam;
import std::http::types::Uri;
import std::string::String;

fn main(): i32 {
    if (Scheme.http.as_str() != "http" || Scheme.http.is_secure()) { return 1; }
    if (Scheme.https.as_str() != "https" || !Scheme.https.is_secure()) { return 2; }
    if (Scheme.ws.as_str() != "ws" || Scheme.ws.is_secure()) { return 3; }
    if (Scheme.wss.as_str() != "wss" || !Scheme.wss.is_secure()) { return 4; }

    let r0 = match Request.new(.get, "/hello") { ok(r) => move r, err(_) => { return 5; } };
    if (r0.scheme != .http || r0.is_secure) { return 6; }

    let r_https = (move r0).with_scheme(.https);
    if (r_https.scheme != .https || !r_https.is_secure) { return 7; }

    let r_ws = (move r_https).with_scheme(.ws);
    if (r_ws.scheme != .ws || r_ws.is_secure) { return 8; }

    let r_wss = (move r_ws).with_scheme(.wss);
    if (r_wss.scheme != .wss || !r_wss.is_secure) { return 9; }

    let r_override = (move r_wss).with_secure(false);
    if (r_override.scheme != .wss || r_override.is_secure) { return 10; }

    // Existing struct literal callers omitting `scheme` / `is_secure` get safe `.http` / `false` defaults.
    let parsed_uri = match Uri.parse("/lit") { ok(u) => move u, err(_) => { return 11; } };
    let r_lit = Request {
        method: .get,
        raw_method: String.from("GET"),
        uri: move parsed_uri,
        version_major: 1,
        version_minor: 1,
        headers: Headers.new(),
        path_params: ArrayList<QueryParam>.new(),
        remote_addr: String.new(),
        protocol: null,
        body_buf: ArrayList<u8>.new(),
        body_loaded: true,
    };
    if (r_lit.scheme != .http || r_lit.is_secure) { return 12; }

    return 0;
}
'''
        self.run_both_modes(code, "g3_6_request_scheme")


if __name__ == "__main__":
    unittest.main()
