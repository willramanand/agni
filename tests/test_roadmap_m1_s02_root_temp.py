"""M1-S02 tests: fs::Root, strict relative validation, safe TempFile/TempDir, atomic durability, and fs::read_file_limited."""

import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


def _default_compiler() -> Path:
    if len(sys.argv) > 1 and Path(sys.argv[1]).is_file():
        return Path(sys.argv[1]).resolve()
    env_c = os.environ.get("AGNI_CLI")
    if env_c and Path(env_c).is_file():
        return Path(env_c).resolve()
    root = Path(__file__).resolve().parents[1]
    exe = "agni.exe" if os.name == "nt" else "agni"
    for build_dir in ("build-release", "build", "build-debug"):
        candidate = root / build_dir / "bin" / exe
        if candidate.is_file():
            return candidate.resolve()
        candidate = root / build_dir / exe
        if candidate.is_file():
            return candidate.resolve()
    return (root / "build-release" / "bin" / exe).resolve()


REPO_ROOT = Path(__file__).resolve().parents[1]
COMPILER = _default_compiler()


MAIN_TEST_SOURCE = r"""module main;

import std::collection::array_list::ArrayList;
import std::env;
import std::fs;
import std::fs::AtomicWriteError;
import std::fs::DirEntry;
import std::fs::File;
import std::fs::LinkPolicy;
import std::fs::OpenOptions;
import std::fs::Root;
import std::fs::RootOptions;
import std::fs::TempDir;
import std::fs::TempFile;
import std::fs::root as fs_root;
import std::fs::temp as fs_temp;
import std::io;
import std::io::ErrorKind;
import std::io::IoError;
import std::io::SeekFrom;
import std::memory::alloc_ref::AllocRef;
import std::path::Path;
import std::string::String;
import std::string::StringView;

fn kind_tag(k: ErrorKind): i32 {
    return match k {
        .permission_denied => 1,
        .not_found => 2,
        .unsupported => 3,
        .already_exists => 4,
        .limit_exceeded => 5,
        .is_a_directory => 6,
        .not_a_directory => 7,
        .invalid_data => 8,
        .invalid_input => 9,
        _ => 99,
    };
}

fn is_kind(e: IoError, expected: ErrorKind): bool {
    return kind_tag(e.kind) == kind_tag(expected);
}

fn bytes_eq(a: Slice<u8>, b: Slice<u8>): bool {
    if (a.len() != b.len()) {
        return false;
    }
    for (i in 0..a.len()) {
        if (a[i] != b[i]) {
            return false;
        }
    }
    return true;
}

fn check(cond: bool, code: i32) {
    if (!cond) {
        match io::println($"FAIL code={code}") { ok() => {}, err(_) => {} }
        assert(false, "M1-S02 test failure");
    }
}

fn assert_denied_open_file(root: &Root, rel: StringView, code: i32) {
    match root.open_file(rel) {
        ok(_f) => check(false, code),
        err(e) => {
            check(is_kind(e, ErrorKind::permission_denied), code);
            check(e.code == 0, code + 1000);
        },
    }
}

fn assert_denied_create_new(root: &Root, rel: StringView, code: i32) {
    match root.create_new(rel) {
        ok(_f) => check(false, code),
        err(e) => {
            check(is_kind(e, ErrorKind::permission_denied), code);
            check(e.code == 0, code + 1000);
        },
    }
}

fn assert_denied_persist(root: &Root, rel: StringView, code: i32) {
    let tf = match root.temp_file() {
        ok(t) => move t,
        err(_e) => {
            check(false, code);
            return;
        },
    };
    match (move tf).persist(rel, false) {
        ok(_f) => check(false, code),
        err(e) => {
            check(is_kind(e, ErrorKind::permission_denied), code);
            check(e.code == 0, code + 1000);
        },
    }
}

fn make_nul_str(): String {
    var b = ArrayList<u8>::new();
    b.extend_from_slice("foo".bytes());
    b.push(0);
    b.extend_from_slice("bar".bytes());
    return match String::from_utf8(move b) {
        ok(s) => s,
        err(_e) => String::from(""),
    };
}

fn run_tests(base_dir: StringView, link_file_name: StringView, link_dir_name: StringView, has_links: bool, link_dir_abs: StringView): i32 {
    // Verify re-exports through std::fs::root and std::fs::temp match std::fs.
    let _check_opts = RootOptions::new().with_link_policy(LinkPolicy::deny_links);
    check(_check_opts.link_policy == LinkPolicy::deny_links, 1);

    let root = match Root::open(base_dir) {
        ok(r) => move r,
        err(_e) => {
            return 2;
        },
    };
    check(root.link_policy() == LinkPolicy::deny_links, 3);

    // 1. Strict relative path validation (before any OS call -> permission_denied, code == 0).
    assert_denied_open_file(&root, "", 10);
    assert_denied_open_file(&root, "..", 11);
    assert_denied_open_file(&root, "../outside.txt", 12);
    assert_denied_open_file(&root, "a/../b", 13);
    assert_denied_open_file(&root, "a\\..\\b", 14);
    assert_denied_open_file(&root, "/etc/passwd", 15);
    assert_denied_open_file(&root, "\\windows\\system32", 16);
    assert_denied_open_file(&root, "C:\\Windows\\win.ini", 17);
    assert_denied_open_file(&root, "C:relative.txt", 18);
    assert_denied_open_file(&root, "\\\\?\\C:\\foo", 19);
    assert_denied_open_file(&root, "\\\\.\\pipe\\foo", 20);
    assert_denied_open_file(&root, ".", 21);
    assert_denied_open_file(&root, "sub/.", 22);
    let nul_path = make_nul_str();
    assert_denied_open_file(&root, nul_path.view(), 23);
    assert_denied_create_new(&root, "trailing/", 24);
    assert_denied_create_new(&root, "trailing\\", 25);

    // Distinct missing target -> not_found (NOT permission_denied).
    match root.open_file("definitely_missing.txt") {
        ok(_f) => { return 30; },
        err(e) => check(is_kind(e, ErrorKind::not_found), 31),
    }

    // 2. Basic Root directory & file operations.
    match root.create_dir("sub") {
        ok() => {},
        err(_e) => { return 40; },
    }
    match root.create_dir("sub/deep") {
        ok() => {},
        err(_e) => { return 41; },
    }
    {
        var f = match root.create_new("sub/deep/hello.txt") {
            ok(x) => move x,
            err(_e) => { return 42; },
        };
        match io::write_all(&mut f, "hello world".bytes()) {
            ok() => {},
            err(_e) => { return 43; },
        }
    }
    // create_new collision -> already_exists.
    match root.create_new("sub/deep/hello.txt") {
        ok(_f) => { return 44; },
        err(e) => check(is_kind(e, ErrorKind::already_exists), 45),
    }

    // open_dir narrowing & policy widening refusal.
    let sub_root = match root.open_dir("sub") {
        ok(r) => move r,
        err(_e) => { return 46; },
    };
    match sub_root.open_dir_with("deep", RootOptions::new().with_link_policy(LinkPolicy::allow_in_root_links)) {
        ok(_r) => { return 47; },
        err(e) => check(is_kind(e, ErrorKind::permission_denied), 48),
    }
    let data = match sub_root.read_file_limited("deep/hello.txt", 11) {
        ok(d) => move d,
        err(_e) => { return 49; },
    };
    check(bytes_eq(data.as_slice(), "hello world".bytes()), 50);

    // Narrowed root still denies escapes.
    assert_denied_open_file(&sub_root, "../sub/deep/hello.txt", 51);
    assert_denied_open_file(&sub_root, "..", 52);

    // open_file_with (append + truncate).
    var app_opts = OpenOptions::new();
    app_opts.read = true;
    app_opts.append = true;
    {
        var af = match sub_root.open_file_with("deep/hello.txt", app_opts) {
            ok(x) => move x,
            err(_e) => { return 53; },
        };
        match io::write_all(&mut af, "!".bytes()) {
            ok() => {},
            err(_e) => { return 54; },
        }
    }
    let appended = match sub_root.read_file_limited("deep/hello.txt", 12) {
        ok(d) => move d,
        err(_e) => { return 55; },
    };
    check(bytes_eq(appended.as_slice(), "hello world!".bytes()), 56);

    // metadata & read_dir (including root dot `.`).
    let meta = match root.metadata("sub/deep/hello.txt") {
        ok(m) => m,
        err(_e) => { return 57; },
    };
    check(meta.is_file() && meta.size == 12, 58);
    let root_meta = match root.metadata(".") {
        ok(m) => m,
        err(_e) => { return 59; },
    };
    check(root_meta.is_dir(), 60);
    let entries = match root.read_dir("sub/deep") {
        ok(es) => move es,
        err(_e) => { return 61; },
    };
    check(entries.len() == 1, 62);
    check(bytes_eq(entries[0].name.as_bytes(), "hello.txt".bytes()), 63);
    let root_entries = match root.read_dir(".") {
        ok(es) => move es,
        err(_e) => { return 64; },
    };
    check(root_entries.len() >= 1, 65);
    let root_entries_2 = match root.read_dir(".") {
        ok(es) => move es,
        err(_e) => { return 64; },
    };
    check(root_entries_2.len() == root_entries.len(), 65);

    // open_dir on a file -> not_a_directory.
    match root.open_dir("sub/deep/hello.txt") {
        ok(_r) => { return 66; },
        err(e) => check(is_kind(e, ErrorKind::not_a_directory), 67),
    }
    // open_file on a directory -> is_a_directory.
    match root.open_file("sub") {
        ok(_f) => { return 68; },
        err(e) => check(is_kind(e, ErrorKind::is_a_directory), 69),
    }
    // remove_file on a directory -> is_a_directory.
    match root.remove_file("sub") {
        ok() => { return 70; },
        err(e) => check(is_kind(e, ErrorKind::is_a_directory), 71),
    }

    // rename & remove_file within root.
    match root.rename("sub/deep/hello.txt", "sub/renamed.txt") {
        ok() => {},
        err(_e) => { return 72; },
    }
    match root.open_file("sub/deep/hello.txt") {
        ok(_f) => { return 73; },
        err(e) => check(is_kind(e, ErrorKind::not_found), 74),
    }
    match root.open_file("sub/renamed.txt") {
        ok(_f) => {},
        err(_e) => { return 75; },
    }

    // 3. read_file_limited boundaries (0, N-1, N, N+1) on fs & Root.
    match root.write_atomic("exact.txt", "0123456789".bytes()) {
        ok() => {},
        err(_e) => { return 80; },
    }
    match root.write_atomic("empty.txt", "".bytes()) {
        ok() => {},
        err(_e) => { return 81; },
    }
    let full_path = Path::from(base_dir).view().join("exact.txt");
    let empty_path = Path::from(base_dir).view().join("empty.txt");
    // 0-byte file with max_bytes=0 -> ok.
    let e0 = match fs::read_file_limited(empty_path.view(), 0) {
        ok(b) => move b,
        err(_e) => { return 82; },
    };
    check(e0.len() == 0, 83);
    // 10-byte file with max_bytes=0 -> limit_exceeded.
    match fs::read_file_limited(full_path.view(), 0) {
        ok(_b) => { return 84; },
        err(e) => check(is_kind(e, ErrorKind::limit_exceeded), 85),
    }
    // N-1 (9) -> limit_exceeded.
    match fs::read_file_limited(full_path.view(), 9) {
        ok(_b) => { return 86; },
        err(e) => check(is_kind(e, ErrorKind::limit_exceeded), 87),
    }
    // N (10) -> ok.
    let b10 = match fs::read_file_limited_in(full_path.view(), 10, AllocRef::heap()) {
        ok(b) => move b,
        err(_e) => { return 88; },
    };
    check(bytes_eq(b10.as_slice(), "0123456789".bytes()), 89);
    // N+1 (11) -> ok.
    let s11 = match fs::read_to_string_limited(full_path.view(), 11) {
        ok(s) => move s,
        err(_e) => { return 90; },
    };
    check(bytes_eq(s11.as_bytes(), "0123456789".bytes()), 91);
    // Root.read_file_limited N-1 -> limit_exceeded.
    match root.read_file_limited("exact.txt", 9) {
        ok(_b) => { return 92; },
        err(e) => check(is_kind(e, ErrorKind::limit_exceeded), 93),
    }

    // 4. write_atomic & write_atomic_durable.
    match root.write_atomic("exact.txt", "replaced!".bytes()) {
        ok() => {},
        err(_e) => { return 100; },
    }
    let rep = match root.read_file_limited("exact.txt", 32) {
        ok(b) => move b,
        err(_e) => { return 101; },
    };
    check(bytes_eq(rep.as_slice(), "replaced!".bytes()), 102);

    match root.write_atomic_durable("durable.txt", "durable-payload".bytes()) {
        ok() => {},
        err(_ae) => { return 103; },
    }
    let dur = match root.read_file_limited("durable.txt", 32) {
        ok(b) => move b,
        err(_e) => { return 104; },
    };
    check(bytes_eq(dur.as_slice(), "durable-payload".bytes()), 105);

    // Replace existing durable file.
    match root.write_atomic_durable("durable.txt", "durable-v2".bytes()) {
        ok() => {},
        err(_ae) => { return 106; },
    }
    let dur2 = match root.read_file_limited("durable.txt", 32) {
        ok(b) => move b,
        err(_e) => { return 107; },
    };
    check(bytes_eq(dur2.as_slice(), "durable-v2".bytes()), 108);

    // 5. Symlink / junction rejection under deny_links.
    if (has_links) {
        if (link_file_name.byte_len() > 0) {
            assert_denied_open_file(&root, link_file_name, 110);
            match root.metadata(link_file_name) {
                ok(_m) => { return 111; },
                err(e) => check(is_kind(e, ErrorKind::permission_denied), 112),
            }
            match root.write_atomic(link_file_name, "nope".bytes()) {
                ok() => { return 113; },
                err(e) => check(is_kind(e, ErrorKind::permission_denied), 114),
            }
            match root.remove_file(link_file_name) {
                ok() => { return 115; },
                err(e) => check(is_kind(e, ErrorKind::permission_denied), 116),
            }
        }
        if (link_dir_name.byte_len() > 0) {
            match root.open_dir(link_dir_name) {
                ok(_r) => { return 117; },
                err(e) => check(is_kind(e, ErrorKind::permission_denied), 118),
            }
            let through_link = Path::from(link_dir_name).view().join("secret.txt");
            match root.open_file(through_link.view()) {
                ok(_f) => { return 119; },
                err(e) => check(is_kind(e, ErrorKind::permission_denied), 120),
            }
            // Opening a symlink/junction directly as Root fails permission_denied.
            match Root::open(link_dir_abs) {
                ok(_r) => { return 121; },
                err(e) => check(is_kind(e, ErrorKind::permission_denied), 122),
            }
        }
    }

    // 6. TempFile: creation, drop cleanup, explicit close, persist(replace=false/true), persist_durable, escape refusal.
    let before_tf = match root.read_dir(".") {
        ok(es) => es.len(),
        err(_e) => { return 130; },
    };
    {
        var dropped_tf = match root.temp_file() {
            ok(t) => move t,
            err(_e) => { return 131; },
        };
        match io::write_all(dropped_tf.file_mut(), "ephemeral".bytes()) {
            ok() => {},
            err(_e) => { return 132; },
        }
    }
    let after_drop = match root.read_dir(".") {
        ok(es) => es.len(),
        err(_e) => { return 133; },
    };
    check(after_drop == before_tf, 134);

    // Explicit close.
    let closed_tf = match root.temp_file() {
        ok(t) => move t,
        err(_e) => { return 135; },
    };
    match (move closed_tf).close() {
        ok() => {},
        err(_e) => { return 136; },
    }
    let after_close = match root.read_dir(".") {
        ok(es) => es.len(),
        err(_e) => { return 137; },
    };
    check(after_close == before_tf, 138);

    // Escape refusal on persist.
    assert_denied_persist(&root, "../escape.txt", 139);
    assert_denied_persist(&root, "/abs_escape.txt", 140);
    assert_denied_persist(&root, "C:\\abs_escape.txt", 141);
    assert_denied_persist(&root, "", 142);

    // persist(replace=false) succeeds when absent.
    {
        var tf1 = match root.temp_file() {
            ok(t) => move t,
            err(_e) => { return 143; },
        };
        match io::write_all(tf1.file_mut(), "first".bytes()) {
            ok() => {},
            err(_e) => { return 144; },
        }
        var pf1 = match (move tf1).persist("sub/persisted.txt", false) {
            ok(f) => move f,
            err(_e) => { return 145; },
        };
        match pf1.seek(SeekFrom::start { offset: 0 }) {
            ok(_p) => {},
            err(_e) => { return 146; },
        }
        var pbuf = ArrayList<u8>::new();
        match io::read_to_end(&mut pf1, &mut pbuf) {
            ok(_n) => {},
            err(_e) => { return 147; },
        }
        check(bytes_eq(pbuf.as_slice(), "first".bytes()), 148);
    }

    // persist(replace=false) fails already_exists when target exists and preserves old content.
    {
        var tf2 = match root.temp_file() {
            ok(t) => move t,
            err(_e) => { return 149; },
        };
        match io::write_all(tf2.file_mut(), "collision".bytes()) {
            ok() => {},
            err(_e) => { return 150; },
        }
        match (move tf2).persist("sub/persisted.txt", false) {
            ok(_f) => { return 151; },
            err(e) => check(is_kind(e, ErrorKind::already_exists), 152),
        }
        let still_first = match root.read_file_limited("sub/persisted.txt", 32) {
            ok(b) => move b,
            err(_e) => { return 153; },
        };
        check(bytes_eq(still_first.as_slice(), "first".bytes()), 154);
    }

    // persist(replace=true) replaces target atomically.
    {
        var tf3 = match root.temp_file() {
            ok(t) => move t,
            err(_e) => { return 155; },
        };
        match io::write_all(tf3.file_mut(), "second".bytes()) {
            ok() => {},
            err(_e) => { return 156; },
        }
        let _pf3 = match (move tf3).persist("sub/persisted.txt", true) {
            ok(f) => move f,
            err(_e) => { return 157; },
        };
        let now_second = match root.read_file_limited("sub/persisted.txt", 32) {
            ok(b) => move b,
            err(_e) => { return 158; },
        };
        check(bytes_eq(now_second.as_slice(), "second".bytes()), 159);
    }

    // persist_durable(replace=true).
    {
        var tf4 = match fs_temp::TempFile::new_in(&root) {
            ok(t) => move t,
            err(_e) => { return 160; },
        };
        match io::write_all(tf4.file_mut(), "third-durable".bytes()) {
            ok() => {},
            err(_e) => { return 161; },
        }
        let _pf4 = match (move tf4).persist_durable("sub/persisted.txt", true) {
            ok(f) => move f,
            err(_ae) => { return 162; },
        };
        let now_third = match root.read_file_limited("sub/persisted.txt", 32) {
            ok(b) => move b,
            err(_e) => { return 163; },
        };
        check(bytes_eq(now_third.as_slice(), "third-durable".bytes()), 164);
    }

    // Ambient TempFile::new() smoke.
    let amb_tf = match TempFile::new() {
        ok(t) => move t,
        err(_e) => { return 165; },
    };
    match (move amb_tf).close() {
        ok() => {},
        err(_e) => { return 166; },
    }

    // 7. TempDir: creation, nested write, open_root, close, drop cleanup.
    let before_td = match root.read_dir(".") {
        ok(es) => es.len(),
        err(_e) => { return 170; },
    };
    {
        let td = match root.temp_dir() {
            ok(d) => move d,
            err(_e) => { return 171; },
        };
        check(td.path().as_bytes().len() > 0, 172);
        match td.as_root().create_dir("nested") {
            ok() => {},
            err(_e) => { return 173; },
        }
        match td.as_root().write_atomic("nested/item.txt", "inside".bytes()) {
            ok() => {},
            err(_e) => { return 174; },
        }
        let dup_r = match td.open_root() {
            ok(r) => move r,
            err(_e) => { return 175; },
        };
        let inside = match dup_r.read_file_limited("nested/item.txt", 16) {
            ok(b) => move b,
            err(_e) => { return 176; },
        };
        check(bytes_eq(inside.as_slice(), "inside".bytes()), 177);
    }
    let after_td_drop = match root.read_dir(".") {
        ok(es) => es.len(),
        err(_e) => { return 178; },
    };
    check(after_td_drop == before_td, 179);

    // Explicit TempDir.close() via std::fs::temp re-export.
    let td2 = match fs_temp::TempDir::new_in(&root) {
        ok(d) => move d,
        err(_e) => { return 180; },
    };
    match td2.as_root().write_atomic("leaf.txt", "bye".bytes()) {
        ok() => {},
        err(_e) => { return 181; },
    }
    match (move td2).close() {
        ok() => {},
        err(_e) => { return 182; },
    }
    let after_td_close = match root.read_dir(".") {
        ok(es) => es.len(),
        err(_e) => { return 183; },
    };
    check(after_td_close == before_td, 184);

    // Ambient TempDir::new() smoke.
    let amb_td = match TempDir::new() {
        ok(d) => move d,
        err(_e) => { return 185; },
    };
    match (move amb_td).close() {
        ok() => {},
        err(_e) => { return 186; },
    }

    // Verify no stale temp files remain in root.
    let final_entries = match root.read_dir(".") {
        ok(es) => move es,
        err(_e) => { return 190; },
    };
    for (i in 0..final_entries.len()) {
        let nb = final_entries[i].name.as_bytes();
        check(
            !(nb.len() >= 10 && bytes_eq(nb[0..10], ".agni-tmp-".bytes())),
            191
        );
        check(
            !(nb.len() >= 10 && bytes_eq(nb[0..10], ".agni-dir-".bytes())),
            192
        );
    }

    // Verify AtomicWriteError & fs_root::Root re-export types are usable directly.
    let _ae = AtomicWriteError {
        error: IoError { kind: ErrorKind::other, code: 0 },
        replaced: true,
    };
    check(_ae.replaced, 193);
    let _r2 = match fs_root::Root::open(base_dir) {
        ok(r) => move r,
        err(_e) => { return 194; },
    };
    check(_r2.link_policy() == LinkPolicy::deny_links, 195);

    return 0;
}

fn sv_from_bytes(b: Slice<u8>): StringView {
    /// SAFETY(test): test harness passes valid UTF-8 CLI arguments.
    unsafe {
        return StringView::from_utf8_unchecked(b);
    }
}

fn main(): i32 {
    let args = env::args();
    if (args.len() < 5) {
        return 250;
    }
    let base_dir = args[1].as_bytes();
    let link_file = args[2].as_bytes();
    let link_dir = args[3].as_bytes();
    let has_links = bytes_eq(args[4].as_bytes(), "1".bytes());
    let link_dir_abs = if (args.len() >= 6) {
        args[5].as_bytes()
    } else {
        "".bytes()
    };
    return run_tests(
        sv_from_bytes(base_dir),
        sv_from_bytes(link_file),
        sv_from_bytes(link_dir),
        has_links,
        sv_from_bytes(link_dir_abs)
    );
}
"""


def _create_windows_junction(link_path: Path, target_path: Path) -> bool:
    proc = subprocess.run(
        ["cmd", "/c", "mklink", "/J", str(link_path), str(target_path)],
        capture_output=True,
        text=True,
    )
    return proc.returncode == 0 and link_path.exists()


class TestM1S02RootTemp(unittest.TestCase):
    def _build_and_run(self, source: str, run_args: list[str]) -> subprocess.CompletedProcess[str]:
        with tempfile.TemporaryDirectory(prefix="agni_m1_s02_build_") as tmp:
            tmp_path = Path(tmp)
            src = tmp_path / "main.agni"
            exe = tmp_path / ("main.exe" if os.name == "nt" else "main")
            src.write_text(source, encoding="utf-8")
            build = subprocess.run(
                [str(COMPILER), "build", str(src), "-o", str(exe), "--no-daemon"],
                cwd=str(REPO_ROOT),
                capture_output=True,
                text=True,
            )
            self.assertEqual(
                build.returncode,
                0,
                f"build failed:\nstdout:\n{build.stdout}\nstderr:\n{build.stderr}",
            )
            return subprocess.run(
                [str(exe), *run_args],
                cwd=str(REPO_ROOT),
                capture_output=True,
                text=True,
                timeout=30,
            )

    def test_root_temp_limited_and_links(self) -> None:
        with tempfile.TemporaryDirectory(prefix="agni_m1_s02_root_") as root_tmp, tempfile.TemporaryDirectory(
            prefix="agni_m1_s02_outside_"
        ) as outside_tmp:
            root_path = Path(root_tmp)
            outside_path = Path(outside_tmp)
            secret_file = outside_path / "secret.txt"
            secret_file.write_text("TOP_SECRET", encoding="utf-8")

            link_file_name = ""
            link_dir_name = ""
            link_dir_abs = ""
            has_links = "0"

            link_file_path = root_path / "link_secret.txt"
            try:
                os.symlink(str(secret_file), str(link_file_path))
                link_file_name = "link_secret.txt"
                has_links = "1"
            except OSError:
                link_file_name = ""

            link_dir_path = root_path / "link_outside"
            try:
                os.symlink(str(outside_path), str(link_dir_path), target_is_directory=True)
                link_dir_name = "link_outside"
                link_dir_abs = str(link_dir_path)
                has_links = "1"
            except OSError:
                if os.name == "nt" and _create_windows_junction(link_dir_path, outside_path):
                    link_dir_name = "link_outside"
                    link_dir_abs = str(link_dir_path)
                    has_links = "1"

            proc = self._build_and_run(
                MAIN_TEST_SOURCE,
                [str(root_path), link_file_name, link_dir_name, has_links, link_dir_abs],
            )
            self.assertEqual(
                proc.returncode,
                0,
                f"test binary failed (rc={proc.returncode}):\nstdout:\n{proc.stdout}\nstderr:\n{proc.stderr}",
            )
            # Confirm outside secret file was NEVER modified or deleted.
            self.assertTrue(secret_file.is_file())
            self.assertEqual(secret_file.read_text(encoding="utf-8"), "TOP_SECRET")
            self.assertEqual((root_path / "sub" / "persisted.txt").read_text(encoding="utf-8"), "third-durable")
            self.assertEqual((root_path / "durable.txt").read_text(encoding="utf-8"), "durable-v2")

    def test_no_temp_path_only_api(self) -> None:
        temp_agni = (REPO_ROOT / "stdlib" / "std" / "fs" / "temp.agni").read_text(encoding="utf-8")
        root_agni = (REPO_ROOT / "stdlib" / "std" / "fs" / "root.agni").read_text(encoding="utf-8")
        root_code_lines = "\n".join(
            line for line in root_agni.splitlines() if not line.lstrip().startswith("//")
        )
        self.assertNotIn("pub fn temp_path", temp_agni)
        self.assertNotIn("pub fn temp_path", root_code_lines)
        self.assertNotIn("pub fn make_temp_name", root_code_lines)
        self.assertNotIn("GetFinalPathNameByHandleW", root_code_lines)


if __name__ == "__main__":
    if len(sys.argv) > 1 and Path(sys.argv[1]).is_file():
        COMPILER = Path(sys.argv.pop(1)).resolve()
    unittest.main()
