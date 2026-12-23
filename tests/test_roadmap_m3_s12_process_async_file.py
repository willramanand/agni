"""M3-S12 Bounded Subprocess Capture, Resource Limits / Job Objects, and AsyncFile tests:
- std::process::{CaptureLimits, CapturedOutput, OverflowPolicy, ResourceLimits}
- Command.output_with / Child.wait_with_output_limited (concurrent >64 KiB stdout+stderr,
  .terminate -> limit_exceeded, .drain_and_truncate -> exact totals & truncation flags,
  max_total_bytes cap, Context timeout -> timed_out, CancelSource -> cancelled)
- Command.with_resource_limits (Windows Job Objects: kill_on_drop, max_memory_bytes,
  max_active_processes; fail-closed .unsupported before spawn for unsupported limits)
- std::fs::async_file::{AsyncFile, OpenFileOp, ReadChunkOp, WriteOwnedOp, SyncFileOp, MetadataOp}
  (owned buffer transfers, concurrent read_at, write_owned/write_at, sync_all/sync_data,
  metadata, read_exact_buf, pre-cancel owned buffer return, drop/cancel teardown safety)
"""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time


PROCESS_SOURCE = """module s12_process;
import std::collection::array_list::ArrayList;
import std::context::CancelSource;
import std::context::Context;
import std::env;
import std::fs;
import std::io::error::ErrorKind;
import std::process::CaptureLimits;
import std::process::Command;
import std::process::OverflowPolicy;
import std::process::ResourceLimits;
import std::string::String;
import std::string::StringView;
import std::thread;
import std::time::duration::Duration;

fn eq_kind(a: ErrorKind, b: ErrorKind): bool {
    let ai = match a {
        .limit_exceeded => 1,
        .timed_out => 2,
        .cancelled => 3,
        .unsupported => 4,
        .invalid_input => 5,
        _ => 0,
    };
    let bi = match b {
        .limit_exceeded => 1,
        .timed_out => 2,
        .cancelled => 3,
        .unsupported => 4,
        .invalid_input => 5,
        _ => 0,
    };
    return ai == bi && ai != 0;
}

fn env_str(name: StringView): String {
    match env::var_str(name) {
        ok(v) => {
            if let s = move v {
                return s;
            }
            return String::from("");
        },
        err(_) => {
            return String::from("");
        },
    }
}

fn all_byte(buf: Slice<u8>, b: u8): bool {
    for (i in 0..buf.len()) {
        if (buf[i] != b) {
            return false;
        }
    }
    return true;
}

fn main(): i32 {
    let py = env_str("AGNI_S12_PY");
    let dir = env_str("AGNI_S12_DIR");
    if (py.len() == 0 || dir.len() == 0) {
        return 1;
    }
    let ctx = Context::none();

    // 1. Concurrent >64 KiB stdout & stderr without pipe deadlock.
    {
        var cmd = Command::new(&py)
            .arg("-c")
            .arg("import sys; o=b'O'*4096; e=b'E'*4096; [ (sys.stdout.buffer.write(o), sys.stderr.buffer.write(e)) for _ in range(25) ]; sys.stdout.buffer.flush(); sys.stderr.buffer.flush()");
        let limits = CaptureLimits::new(131072, 131072);
        match cmd.output_with(&ctx, limits) {
            ok(out) => {
                if (!out.status.success()) { return 10; }
                if (out.stdout.len() != 102400 || out.stderr.len() != 102400) { return 11; }
                if (out.stdout_truncated || out.stderr_truncated) { return 12; }
                if (out.stdout_total_bytes != 102400 || out.stderr_total_bytes != 102400) { return 13; }
                if (!all_byte(out.stdout.as_slice(), b'O') || !all_byte(out.stderr.as_slice(), b'E')) { return 14; }
            },
            err(_) => { return 15; },
        }
    }

    // 2. .terminate mode kills runaway child and returns limit_exceeded.
    {
        var cmd = Command::new(&py)
            .arg("-c")
            .arg("import sys, time; [sys.stdout.buffer.write(b'X'*8192) or sys.stdout.buffer.flush() for _ in range(200)]; time.sleep(30)");
        let limits = CaptureLimits::new(4096, 4096)
            .with_overflow(.terminate)
            .with_kill_grace(Duration::from_secs(2));
        match cmd.output_with(&ctx, limits) {
            ok(_) => { return 20; },
            err(e) => {
                if (!eq_kind(e.kind, .limit_exceeded)) { return 21; }
            },
        }
    }

    // 3. .drain_and_truncate caps retained bytes, records full totals, exits 0 cleanly.
    {
        var cmd = Command::new(&py)
            .arg("-c")
            .arg("import sys; sys.stdout.buffer.write(b'A'*92160); sys.stderr.buffer.write(b'B'*81920); sys.stdout.buffer.flush(); sys.stderr.buffer.flush()");
        let limits = CaptureLimits::new(1024, 512)
            .with_overflow(.drain_and_truncate);
        match cmd.output_with(&ctx, limits) {
            ok(out) => {
                if (!out.status.success()) { return 30; }
                if (out.stdout.len() != 1024 || out.stderr.len() != 512) { return 31; }
                if (!out.stdout_truncated || !out.stderr_truncated) { return 32; }
                if (out.stdout_total_bytes != 92160 || out.stderr_total_bytes != 81920) { return 33; }
                if (!all_byte(out.stdout.as_slice(), b'A') || !all_byte(out.stderr.as_slice(), b'B')) { return 34; }
            },
            err(_) => { return 35; },
        }
    }

    // 4. Combined max_total_bytes cap in both .terminate and .drain_and_truncate.
    {
        var cmd1 = Command::new(&py)
            .arg("-c")
            .arg("import sys; sys.stdout.buffer.write(b'1'*4000); sys.stderr.buffer.write(b'2'*4000); sys.stdout.buffer.flush(); sys.stderr.buffer.flush()");
        let lim_term = CaptureLimits::new(10000, 10000).with_max_total_bytes(5000);
        match cmd1.output_with(&ctx, lim_term) {
            ok(_) => { return 40; },
            err(e) => {
                if (!eq_kind(e.kind, .limit_exceeded)) { return 41; }
            },
        }

        var cmd2 = Command::new(&py)
            .arg("-c")
            .arg("import sys; sys.stdout.buffer.write(b'1'*4000); sys.stderr.buffer.write(b'2'*4000); sys.stdout.buffer.flush(); sys.stderr.buffer.flush()");
        let lim_trunc = CaptureLimits::new(10000, 10000)
            .with_max_total_bytes(5000)
            .with_overflow(.drain_and_truncate);
        match cmd2.output_with(&ctx, lim_trunc) {
            ok(out) => {
                if (!out.status.success()) { return 42; }
                if (out.stdout.len() + out.stderr.len() != 5000) { return 43; }
                if (!out.stdout_truncated && !out.stderr_truncated) { return 44; }
                if (out.stdout_total_bytes != 4000 || out.stderr_total_bytes != 4000) { return 45; }
            },
            err(_) => { return 46; },
        }
    }

    // 5. Context::timeout kills sleeping child and returns timed_out.
    {
        var cmd = Command::new(&py).arg("-c").arg("import time; time.sleep(30)");
        let tctx = Context::timeout(Duration::from_millis(200));
        match cmd.output_with(&tctx, CaptureLimits::new(4096, 4096)) {
            ok(_) => { return 50; },
            err(e) => {
                if (!eq_kind(e.kind, .timed_out)) { return 51; }
            },
        }
    }

    // 6. CancelSource cancels sleeping child promptly and returns cancelled.
    {
        let src = CancelSource::new();
        let cctx = src.context();
        let canceller = src.canceller();
        let t = thread::start(
            fn [move canceller](): u8 {
                thread::sleep(Duration::from_millis(150));
                canceller.cancel();
                return 0;
            }
        );
        var cmd = Command::new(&py).arg("-c").arg("import time; time.sleep(30)");
        let res = cmd.output_with(&cctx, CaptureLimits::new(4096, 4096));
        discard (move t).join();
        match move res {
            ok(_) => { return 60; },
            err(e) => {
                if (!eq_kind(e.kind, .cancelled)) { return 61; }
            },
        }
    }

    // 7. ResourceLimits fail-closed before spawn for unsupported limits.
    {
        let sentinel = env_str("AGNI_S12_SENTINEL");
        var cmd = Command::new(&py)
            .arg("-c")
            .arg("import os; open(os.environ['AGNI_S12_SENTINEL'], 'w').write('bad')");
        let lim = ResourceLimits::none().with_max_open_files(64);
        discard cmd.with_resource_limits(lim);
        match cmd.start() {
            ok(_) => { return 70; },
            err(e) => {
                if (!eq_kind(e.kind, .unsupported)) { return 71; }
            },
        }
        match fs::exists(&sentinel) {
            ok(ex) => {
                if (ex) { return 72; }
            },
            err(_) => { return 73; },
        }

        var cmd_cpu = Command::new(&py).arg("-c").arg("pass");
        discard cmd_cpu.with_resource_limits(ResourceLimits::none().with_max_cpu_secs(5));
        match cmd_cpu.start() {
            ok(_) => { return 74; },
            err(e) => {
                if (!eq_kind(e.kind, .unsupported)) { return 75; }
            },
        }
    }

    // 8. Windows Job Object enforcement: memory + active process limit + kill_on_drop.
    @target::os("windows") {
        // Active process limit = 1 prevents spawning a grandchild.
        var cmd_job = Command::new(&py)
            .arg("-c")
            .arg("import subprocess, sys; exec('try:'+chr(10)+' subprocess.run([sys.executable, chr(45)+chr(99), chr(112)+chr(97)+chr(115)+chr(115)], check=True)'+chr(10)+' sys.exit(99)'+chr(10)+'except OSError:'+chr(10)+' sys.exit(0)')");
        let job_lim = ResourceLimits::none()
            .with_kill_on_drop(true)
            .with_max_memory_bytes(256 * 1024 * 1024)
            .with_max_active_processes(1);
        discard cmd_job.with_resource_limits(job_lim);
        match cmd_job.output_with(&ctx, CaptureLimits::new(4096, 4096)) {
            ok(out) => {
                if (!out.status.success()) { return 80; }
            },
            err(_) => { return 81; },
        }

        // kill_on_drop terminates a live sleeping child when Child is dropped.
        let pid_file = env_str("AGNI_S12_PIDFILE");
        {
            var cmd_kod = Command::new(&py)
                .arg("-c")
                .arg("import os, time; open(os.environ['AGNI_S12_PIDFILE'], 'w').write(str(os.getpid())); time.sleep(30)");
            discard cmd_kod.with_resource_limits(ResourceLimits::none().with_kill_on_drop(true));
            var child = match cmd_kod.start() {
                ok(c) => move c,
                err(_) => { return 82; },
            };
            // Wait briefly for child to write pid file before dropping Child.
            var wrote = false;
            for (var i: usize = 0; i < 100; i += 1) {
                match fs::exists(&pid_file) {
                    ok(ex) => {
                        if (ex) {
                            wrote = true;
                            break;
                        }
                    },
                    err(_) => {},
                }
                thread::sleep(Duration::from_millis(20));
            }
            if (!wrote) { return 83; }
            // Dropping `child` closes its Job Object with KILL_ON_JOB_CLOSE.
            discard move child;
        }
    }

    return 0;
}
"""


ASYNC_FILE_SOURCE = """module s12_async_file;
import std::collection::array_list::ArrayList;
import std::context::CancelSource;
import std::context::Context;
import std::env;
import std::fs::async_file::AsyncFile;
import std::fs::options::OpenOptions;
import std::io::error::ErrorKind;
import std::string::String;
import std::string::StringView;
import std::sync::arc::AtomicShared;
import std::task::blocking::Pool;
import std::task;

fn env_str(name: StringView): String {
    match env::var_str(name) {
        ok(v) => {
            if let s = move v {
                return s;
            }
            return String::from("");
        },
        err(_) => {
            return String::from("");
        },
    }
}

fn fill_pattern(len: usize, base: u8): ArrayList<u8> {
    var out = ArrayList<u8>::new();
    for (i in 0..len) {
        out.push(((base as usize) + (i % 31)) as u8);
    }
    return out;
}

fn check_pattern(buf: Slice<u8>, start: usize, base: u8): bool {
    for (i in 0..buf.len()) {
        let want = ((base as usize) + ((start + i) % 31)) as u8;
        if (buf[i] != want) {
            return false;
        }
    }
    return true;
}

fn main(): i32 {
    let path = env_str("AGNI_S12_FILE");
    if (path.len() == 0) {
        return 1;
    }
    let pool = AtomicShared::new(Pool::new(4));

    // 1. Open read+write+create+truncate, owned write + sync_all + sync_data + metadata.
    var opts = OpenOptions::new();
    opts.read = true;
    opts.write = true;
    opts.create = true;
    opts.truncate = true;
    let af = match task::block_on(AsyncFile::open_with(&pool, path.clone(), opts)) {
        ok(f) => move f,
        err(_) => { return 10; },
    };

    let payload = fill_pattern(8192, 7);
    let wr = match task::block_on(af.write_owned(move payload)) {
        ok(res) => move res,
        err(_) => { return 11; },
    };
    if (wr.bytes_written != 8192 || wr.buffer.len() != 8192) {
        return 12;
    }
    match task::block_on(af.sync_all()) {
        ok() => {},
        err(_) => { return 13; },
    }
    match task::block_on(af.sync_data()) {
        ok() => {},
        err(_) => { return 14; },
    }
    match task::block_on(af.metadata()) {
        ok(meta) => {
            if (meta.size != 8192) { return 15; }
        },
        err(_) => { return 16; },
    }

    // 2. Concurrent read_at across 4 offsets on the blocking pool.
    let f1 = af.clone();
    let f2 = af.clone();
    let f3 = af.clone();
    let f4 = af.clone();
    var r1 = f1.read_at(0, 1024);
    var r2 = f2.read_at(2048, 1024);
    var r3 = f3.read_at(4096, 1024);
    var r4 = f4.read_at(7168, 1024);

    match task::block_on(move r1) {
        ok(b) => { if (b.len() != 1024 || !check_pattern(b.as_slice(), 0, 7)) { return 20; } },
        err(_) => { return 21; },
    }
    match task::block_on(move r2) {
        ok(b) => { if (b.len() != 1024 || !check_pattern(b.as_slice(), 2048, 7)) { return 22; } },
        err(_) => { return 23; },
    }
    match task::block_on(move r3) {
        ok(b) => { if (b.len() != 1024 || !check_pattern(b.as_slice(), 4096, 7)) { return 24; } },
        err(_) => { return 25; },
    }
    match task::block_on(move r4) {
        ok(b) => { if (b.len() != 1024 || !check_pattern(b.as_slice(), 7168, 7)) { return 26; } },
        err(_) => { return 27; },
    }

    // 3. Positional write_at + read_at round-trip.
    let patch = fill_pattern(256, 42);
    match task::block_on(af.write_at(1000, move patch)) {
        ok(w) => {
            if (w.bytes_written != 256) { return 30; }
        },
        err(_) => { return 31; },
    }
    match task::block_on(af.read_at(1000, 256)) {
        ok(b) => {
            if (b.len() != 256 || !check_pattern(b.as_slice(), 0, 42)) { return 32; }
        },
        err(_) => { return 33; },
    }

    // 4. Open read-only + read_exact_buf + early EOF -> unexpected_eof.
    let ro = match task::block_on(AsyncFile::open(&pool, move path)) {
        ok(f) => move f,
        err(_) => { return 40; },
    };
    match task::block_on(ro.read_exact_buf(1000)) {
        ok(b) => {
            if (b.len() != 1000 || !check_pattern(b.as_slice(), 0, 7)) { return 41; }
        },
        err(_) => { return 42; },
    }
    match task::block_on(ro.read_exact_buf(9000)) {
        ok(_) => { return 43; },
        err(e) => {
            let is_eof = match e.kind {
                .unexpected_eof => true,
                _ => false,
            };
            if (!is_eof) { return 44; }
        },
    }

    // 5. Pre-cancelled write_owned_ctx returns owned buffer intact, indeterminate=false.
    let src = CancelSource::new();
    src.cancel();
    let cctx = src.context();
    let cancelled_buf = fill_pattern(128, 9);
    match task::block_on(af.write_owned_ctx(&cctx, move cancelled_buf)) {
        ok(_) => { return 50; },
        err(we) => {
            let is_c = match we.error.kind {
                .cancelled => true,
                _ => false,
            };
            if (!is_c || we.bytes_written != 0 || we.indeterminate) { return 51; }
            if let ret_buf = move we.buffer {
                if (ret_buf.len() != 128) { return 52; }
            } else {
                return 53;
            }
        },
    }

    // 6. Drop/cancel during active in-flight file I/O (zero UAF / zero crash).
    {
        let op_a = af.read_at(0, 4096);
        let op_b = af.read_at(1024, 4096);
        let op_c = af.read_at(2048, 4096);
        let op_d = af.write_at(4096, fill_pattern(2048, 13));
        discard move op_a;
        discard move op_b;
        discard move op_c;
        discard move op_d;
    }

    return 0;
}
"""


def _pid_alive(pid: int) -> bool:
    if os.name == "nt":
        import ctypes

        PROCESS_QUERY_LIMITED_INFORMATION = 0x1000
        STILL_ACTIVE = 259
        handle = ctypes.windll.kernel32.OpenProcess(
            PROCESS_QUERY_LIMITED_INFORMATION, False, pid
        )
        if not handle:
            return False
        try:
            code = ctypes.c_ulong(0)
            if not ctypes.windll.kernel32.GetExitCodeProcess(
                handle, ctypes.byref(code)
            ):
                return False
            return code.value == STILL_ACTIVE
        finally:
            ctypes.windll.kernel32.CloseHandle(handle)
    else:
        try:
            os.kill(pid, 0)
            return True
        except OSError:
            return False


def main(agni: Path) -> None:
    env_base = dict(os.environ, AGNI_DAEMON="off")
    with tempfile.TemporaryDirectory(prefix="agni_m3_s12_") as directory:
        root = Path(directory)

        # Build & run subprocess capture + resource limit suite.
        proc_src = root / "s12_process.agni"
        proc_exe = root / ("s12_process.exe" if os.name == "nt" else "s12_process")
        proc_src.write_text(PROCESS_SOURCE, encoding="utf-8")
        subprocess.run(
            [str(agni), "build", str(proc_src), "-o", str(proc_exe)],
            cwd=root,
            check=True,
            timeout=240,
            env=env_base,
        )
        proc_env = dict(
            env_base,
            AGNI_S12_PY=sys.executable,
            AGNI_S12_DIR=str(root),
            AGNI_S12_SENTINEL=str(root / "should_not_exist.txt"),
            AGNI_S12_PIDFILE=str(root / "kod_pid.txt"),
        )
        t0 = time.monotonic()
        res = subprocess.run([str(proc_exe)], cwd=root, timeout=30, env=proc_env)
        elapsed = time.monotonic() - t0
        if res.returncode != 0:
            raise SystemExit(
                f"M3-S12 case 'process' failed with exit code {res.returncode}"
            )
        if elapsed > 15.0:
            raise SystemExit(
                f"M3-S12 case 'process' took too long ({elapsed:.2f}s); child kill/timeout hung"
            )
        if os.name == "nt":
            pid_file = root / "kod_pid.txt"
            if not pid_file.exists():
                raise SystemExit("M3-S12 kill_on_drop did not write child PID file")
            pid = int(pid_file.read_text(encoding="utf-8").strip())
            deadline = time.monotonic() + 3.0
            while time.monotonic() < deadline and _pid_alive(pid):
                time.sleep(0.05)
            if _pid_alive(pid):
                raise SystemExit(
                    f"M3-S12 kill_on_drop left child PID {pid} alive after Child drop"
                )

        # Build & run AsyncFile suite.
        af_src = root / "s12_async_file.agni"
        af_exe = root / ("s12_async_file.exe" if os.name == "nt" else "s12_async_file")
        af_src.write_text(ASYNC_FILE_SOURCE, encoding="utf-8")
        subprocess.run(
            [str(agni), "build", str(af_src), "-o", str(af_exe)],
            cwd=root,
            check=True,
            timeout=240,
            env=env_base,
        )
        af_env = dict(env_base, AGNI_S12_FILE=str(root / "async_test.bin"))
        res_af = subprocess.run([str(af_exe)], cwd=root, timeout=30, env=af_env)
        if res_af.returncode != 0:
            raise SystemExit(
                f"M3-S12 case 'async_file' failed with exit code {res_af.returncode}"
            )

    print("M3-S12 process + async_file tests passed")


if __name__ == "__main__":
    main(Path(sys.argv[1]).resolve())
