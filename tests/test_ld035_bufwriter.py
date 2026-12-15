"""LD-035 / D4.6 tests: linear BufWriter with recoverable finish, tail retry, zero-retry cleanup/cancel/abort, E0208."""

import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


class Ld035BufWriterTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="ld035-")
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)
        self.env = dict(
            os.environ,
            AGNI_DAEMON="off",
            AGNI_STD_CACHE=str(self.root / "std-cache"),
            CRUX_INTERNAL_SINK_CHECK="",
            CRUX_INTERNAL_BORROW_SMALL="",
        )
        self.env.pop("CRUX_DAEMON", None)

    def invoke(self, *args):
        return subprocess.run(
            [str(COMPILER), *args],
            cwd=self.root,
            env=self.env,
            capture_output=True,
            text=True,
            timeout=120,
        )

    def build_and_run(self, source, expected_exit=0):
        src = self.root / "main.agni"
        exe = self.root / ("main.exe" if os.name == "nt" else "main")
        src.write_text(source, encoding="utf-8")
        res = self.invoke("build", str(src), "-o", str(exe), "--cache-root", str(self.root / "cache"))
        self.assertEqual(res.returncode, 0, (res.stdout, res.stderr))
        run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
        self.assertEqual(run.returncode, expected_exit, (run.stdout, run.stderr))
        return run

    def check_fail(self, source, expected_code):
        src = self.root / "fail.agni"
        src.write_text(source, encoding="utf-8")
        res = self.invoke("check", "-j", "1", str(src), "--cache-root", str(self.root / "cache"))
        self.assertNotEqual(res.returncode, 0, (res.stdout, res.stderr))
        combined = res.stdout + res.stderr
        self.assertIn(expected_code, combined, combined)
        return combined

    def test_short_writes_partial_failure_and_retry_tail_exact(self):
        self.build_and_run(
            """module main;
import std::atomic::Atomic;
import std::collection::ArrayList;
import std::io::BufFinishError;
import std::io::BufWriter;
import std::io::IoError;
import std::io::ErrorKind;
import std::io::Write;
import std::slice;
import std::sync::AtomicShared;
import std::sync::Mutex;

struct ScriptState {
    data: ArrayList<u8>;
    writes: u32;
    drops: u32;
    step: u32;
}

fn new_script(): AtomicShared<Mutex<ScriptState>> {
    return AtomicShared<Mutex<ScriptState>>.new(Mutex<ScriptState>.new(ScriptState {
        data: ArrayList<u8>.new(),
        writes: 0,
        drops: 0,
        step: 0,
    }));
}

struct ScriptWriter impl Write {
    st: AtomicShared<Mutex<ScriptState>>;
}

fn ScriptWriter.Write.write(self: &mut Self, bytes: Slice<u8>): usize fails IoError {
    var g = self.st.get().lock();
    let s = g.get_mut();
    s.writes = s.writes + 1;
    let cur = s.step;
    s.step = cur + 1;
    // Step 0: short write 3 bytes
    // Step 1: fail would_block
    // Step 2: short write 2 bytes
    // Step 3: fail broken_pipe
    // Step 4+: write all remaining bytes
    if (cur == 0) {
        let take: usize = if (bytes.len() < 3) { bytes.len() } else { 3 };
        var i: usize = 0;
        while (i < take) {
            s.data.push(bytes[i]);
            i += 1;
        }
        return ok(take);
    }
    if (cur == 1) {
        return err(IoError { kind: ErrorKind.would_block, code: 11 });
    }
    if (cur == 2) {
        let take: usize = if (bytes.len() < 2) { bytes.len() } else { 2 };
        var i: usize = 0;
        while (i < take) {
            s.data.push(bytes[i]);
            i += 1;
        }
        return ok(take);
    }
    if (cur == 3) {
        return err(IoError { kind: ErrorKind.broken_pipe, code: 32 });
    }
    var i: usize = 0;
    while (i < bytes.len()) {
        s.data.push(bytes[i]);
        i += 1;
    }
    return ok(bytes.len());
}

drop fn ScriptWriter(self: &mut ScriptWriter) {
    var g = self.st.get().lock();
    let s = g.get_mut();
    s.drops = s.drops + 1;
}

fn main(): void fails IoError {
    let st = new_script();
    var bw = BufWriter<ScriptWriter>.with_capacity(64, ScriptWriter { st: st.clone() });
    try bw.write_str("hello ");
    try bw.write_str("world!");
    assert(bw.buffered() == 12, "all 12 bytes buffered before finish");

    // Attempt 1: writes "hel" (3 bytes), then fails would_block leaving 9-byte tail "lo world!".
    var retry1 = match (move bw).finish() {
        ok(w) => {
            discard move w;
            assert(false, "attempt 1 must fail would_block");
            return ok();
        },
        err(e) => (move e).into_writer(),
    };
    assert(retry1.buffered() == 9, "exact 9-byte tail preserved after first failure");
    {
        let g = st.get().lock();
        assert(slice::eq<u8>(g.get().data.as_slice(), "hel".bytes()), "prefix accepted once");
    }

    // Attempt 2: writes "lo" (2 bytes), then fails broken_pipe leaving 7-byte tail " world!".
    let retry2 = match (move retry1).finish() {
        ok(w) => {
            discard move w;
            assert(false, "attempt 2 must fail broken_pipe");
            return ok();
        },
        err(e) => (move e),
    };
    let err2 = retry2.error;
    let w2 = (move retry2).into_writer();
    match err2.kind {
        .broken_pipe => {},
        _ => { assert(false, "expected broken_pipe"); },
    }
    assert(w2.buffered() == 7, "exact 7-byte tail preserved after second failure");
    {
        let g = st.get().lock();
        assert(slice::eq<u8>(g.get().data.as_slice(), "hello".bytes()), "second prefix accepted once");
    }

    // Attempt 3: finishes remaining 7-byte tail and returns ScriptWriter cleanly.
    let inner = match (move w2).finish() {
        ok(w) => move w,
        err(e) => {
            return err((move e).abort());
        },
    };
    discard move inner;
    {
        let g = st.get().lock();
        let s = g.get();
        assert(s.writes == 5, "exact write count with zero extra retries");
        assert(s.drops == 1, "inner dropped once");
        assert(slice::eq<u8>(s.data.as_slice(), "hello world!".bytes()), "exact byte-for-byte output");
    }

    // Also verify into_inner delegates cleanly and preserves tail on failure.
    let st2 = new_script();
    var bw2 = BufWriter<ScriptWriter>.with_capacity(64, ScriptWriter { st: st2.clone() });
    try bw2.write_str("abcdef");
    var r2 = match (move bw2).into_inner() {
        ok(w) => {
            discard move w;
            assert(false, "into_inner attempt 1 must fail");
            return ok();
        },
        err(e) => (move e).into_writer(),
    };
    assert(r2.buffered() == 3, "into_inner preserves unwritten tail");
    let inner2 = (move r2).abort();
    discard move inner2;
    {
        let g = st2.get().lock();
        assert(slice::eq<u8>(g.get().data.as_slice(), "abc".bytes()), "abort after into_inner writes nothing more");
        assert(g.get().writes == 2, "no write call during abort");
    }
    return ok();
}
"""
        )

    def test_abort_error_cleanup_and_async_cancel_never_retry(self):
        self.build_and_run(
            """module main;
import std::atomic::Atomic;
import std::collection::ArrayList;
import std::io::BufFinishError;
import std::io::BufWriter;
import std::io::IoError;
import std::io::ErrorKind;
import std::io::Write;
import std::slice;
import std::sync::AtomicShared;
import std::sync::Mutex;
import std::task;
import std::task::Cx;
import std::task::Operation;
import std::task::Poll;
import std::task::Waker;

struct Trace {
    data: ArrayList<u8>;
    writes: u32;
    drops: u32;
    fail_all: bool;
}

fn new_trace(fail_all: bool): AtomicShared<Mutex<Trace>> {
    return AtomicShared<Mutex<Trace>>.new(Mutex<Trace>.new(Trace {
        data: ArrayList<u8>.new(),
        writes: 0,
        drops: 0,
        fail_all: fail_all,
    }));
}

struct TraceWriter impl Write {
    tr: AtomicShared<Mutex<Trace>>;
}

fn TraceWriter.Write.write(self: &mut Self, bytes: Slice<u8>): usize fails IoError {
    var g = self.tr.get().lock();
    let t = g.get_mut();
    t.writes = t.writes + 1;
    if (t.fail_all) {
        return err(IoError { kind: ErrorKind.broken_pipe, code: 1 });
    }
    var i: usize = 0;
    while (i < bytes.len()) {
        t.data.push(bytes[i]);
        i += 1;
    }
    return ok(bytes.len());
}

drop fn TraceWriter(self: &mut TraceWriter) {
    var g = self.tr.get().lock();
    let t = g.get_mut();
    t.drops = t.drops + 1;
}

fn fail_after_buffering(tr: AtomicShared<Mutex<Trace>>): void fails IoError {
    var bw = BufWriter<TraceWriter>.with_capacity(64, TraceWriter { tr: move tr });
    try bw.write_str("should-not-flush-on-err");
    // Unwinding via err() must drop bw without attempting any write!
    if (true) {
        return err(IoError { kind: ErrorKind.other, code: 7 });
    }
    let w = (move bw).abort();
    discard move w;
    return ok();
}

struct PendingNever impl Operation {
    armed: AtomicShared<Atomic<bool>>;
}
type PendingNever.Output = u8;

fn PendingNever.poll(self: &mut Self, cx: &mut Cx): Poll<u8> {
    self.armed.get().store_explicit(true, .release);
    return Poll<u8>.pending;
}

async fn ready_first(armed: AtomicShared<Atomic<bool>>): u8 {
    return 1;
}

async fn hold_bufwriter_across_await(tr: AtomicShared<Mutex<Trace>>, armed: AtomicShared<Atomic<bool>>): u8 {
    var bw = BufWriter<TraceWriter>.with_capacity(64, TraceWriter { tr: move tr });
    match bw.write_str("buffered-before-cancel") {
        ok() => {},
        err(e) => { discard e; },
    }
    discard await PendingNever { armed: move armed };
    let inner = (move bw).abort();
    discard move inner;
    return 0;
}

async fn hold_finish_error_across_await(tr: AtomicShared<Mutex<Trace>>, armed: AtomicShared<Atomic<bool>>): u8 {
    var bw = BufWriter<TraceWriter>.with_capacity(64, TraceWriter { tr: move tr });
    match bw.write_str("buffered-before-finish-cancel") {
        ok() => {},
        err(e) => { discard e; },
    }
    let ferr = match (move bw).finish() {
        ok(w) => {
            discard move w;
            return 0;
        },
        err(e) => move e,
    };
    discard await PendingNever { armed: move armed };
    discard (move ferr).abort();
    return 1;
}

fn main(): void fails IoError {
    // 1. Explicit abort() discards buffered data with zero writes.
    let t1 = new_trace(false);
    var bw1 = BufWriter<TraceWriter>.with_capacity(64, TraceWriter { tr: t1.clone() });
    try bw1.write_str("aborted-bytes");
    let inner1 = (move bw1).abort();
    discard move inner1;
    {
        let g = t1.get().lock();
        assert(g.get().writes == 0, "abort never writes");
        assert(g.get().data.len() == 0, "abort discards buffer");
        assert(g.get().drops == 1, "inner dropped once on abort");
    }

    // 2. BufFinishError.abort() after failed finish never retries writes.
    let t2 = new_trace(true);
    var bw2 = BufWriter<TraceWriter>.with_capacity(64, TraceWriter { tr: t2.clone() });
    try bw2.write_str("fail-once");
    match (move bw2).finish() {
        ok(w) => {
            discard move w;
            assert(false, "expected flush failure");
        },
        err(e) => {
            let err_out = (move e).abort();
            match err_out.kind {
                .broken_pipe => {},
                _ => { assert(false, "expected broken_pipe"); },
            }
        },
    }
    {
        let g = t2.get().lock();
        assert(g.get().writes == 1, "BufFinishError.abort must not retry flush");
        assert(g.get().drops == 1, "inner dropped once");
    }

    // 3. Error cleanup (`err` exit while BufWriter is live) never writes or retries.
    let t3 = new_trace(false);
    match fail_after_buffering(t3.clone()) {
        ok() => { assert(false, "expected error return"); },
        err(_) => {},
    }
    {
        let g = t3.get().lock();
        assert(g.get().writes == 0, "error cleanup never flushes live BufWriter");
        assert(g.get().data.len() == 0, "error cleanup writes 0 bytes");
        assert(g.get().drops == 1, "inner dropped once on error cleanup");
    }

    // 4. Async cancellation (dropping suspended Operation holding BufWriter via select) never writes.
    let t4 = new_trace(false);
    let armed = AtomicShared<Atomic<bool>>.new(Atomic<bool>.new(false));
    let won = task::block_on(task::select(
        hold_bufwriter_across_await(t4.clone(), armed.clone()),
        ready_first(armed.clone()),
    ));
    assert(won.is_right(), "ready branch won and cancelled holding branch");
    assert(armed.get().load_explicit(.acquire), "holding branch reached await with live BufWriter");
    {
        let g = t4.get().lock();
        assert(g.get().writes == 0, "cancellation drop never flushes");
        assert(g.get().data.len() == 0, "cancellation writes 0 bytes");
        assert(g.get().drops == 1, "inner dropped once on cancel");
    }

    // 5. Async cancellation while holding BufFinishError across await drops cleanly with zero retry writes.
    let t5 = new_trace(true);
    let armed5 = AtomicShared<Atomic<bool>>.new(Atomic<bool>.new(false));
    let won5 = task::block_on(task::select(
        hold_finish_error_across_await(t5.clone(), armed5.clone()),
        ready_first(armed5.clone()),
    ));
    assert(won5.is_right(), "ready branch won and cancelled BufFinishError holder");
    assert(armed5.get().load_explicit(.acquire), "holder reached await with live BufFinishError");
    {
        let g = t5.get().lock();
        assert(g.get().writes == 1, "async cancellation holding BufFinishError must not retry writes");
        assert(g.get().drops == 1, "inner dropped once on BufFinishError cancel");
    }

    return ok();
}
"""
        )

    def test_write_short_prefix_followed_by_error_line_mode_and_passthrough(self):
        self.build_and_run(
            """module main;
import std::collection::ArrayList;
import std::io::BufWriter;
import std::io::IoError;
import std::io::ErrorKind;
import std::io::Write;
import std::slice;
import std::sync::AtomicShared;
import std::sync::Mutex;

struct StepState {
    data: ArrayList<u8>;
    step: u32;
    limit: usize;
    fail_after_first: bool;
}

fn new_step(limit: usize, fail_after_first: bool): AtomicShared<Mutex<StepState>> {
    return AtomicShared<Mutex<StepState>>.new(Mutex<StepState>.new(StepState {
        data: ArrayList<u8>.new(),
        step: 0,
        limit: limit,
        fail_after_first: fail_after_first,
    }));
}

struct StepWriter impl Write {
    st: AtomicShared<Mutex<StepState>>;
}

fn StepWriter.Write.write(self: &mut Self, bytes: Slice<u8>): usize fails IoError {
    var g = self.st.get().lock();
    let s = g.get_mut();
    let cur = s.step;
    s.step = cur + 1;
    if (s.fail_after_first && cur == 1) {
        return err(IoError { kind: ErrorKind.would_block, code: 11 });
    }
    var take = bytes.len();
    if (cur == 0 && s.limit < take) {
        take = s.limit;
    }
    var i: usize = 0;
    while (i < take) {
        s.data.push(bytes[i]);
        i += 1;
    }
    return ok(take);
}

fn finish_or_abort(bw: BufWriter<StepWriter>): void fails IoError {
    match (move bw).finish() {
        ok(w) => {
            discard move w;
            return ok();
        },
        err(e) => {
            return err((move e).abort());
        },
    }
}

fn main(): void fails IoError {
    // 1. Pass-through write (bytes.len() >= size): short write 5, then error -> returns ok(5).
    let s1 = new_step(5, true);
    var bw1 = BufWriter<StepWriter>.with_capacity(8, StepWriter { st: s1.clone() });
    let msg1 = "abcdefghijkl".bytes();
    let n1 = try bw1.write(msg1);
    assert(n1 == 5, "passthrough returns exact 5-byte accepted prefix");
    let n1b = try bw1.write(msg1[n1..msg1.len()]);
    assert(n1b == 7, "retry writes remaining 7 bytes");
    try finish_or_abort(move bw1);
    {
        let g = s1.get().lock();
        assert(slice::eq<u8>(g.get().data.as_slice(), msg1), "passthrough exact no-dup output");
    }

    // 2. Line-mode pass-through (lines > size - held.len()): short write 4000, then error -> returns ok(4000).
    let s2 = new_step(4000, true);
    var bw2 = BufWriter<StepWriter>.line_flushed(StepWriter { st: s2.clone() });
    var msg2_list = ArrayList<u8>.new();
    var k: usize = 0;
    while (k < 8197) {
        msg2_list.push(65 + ((k % 26) as u8));
        k += 1;
    }
    msg2_list.push(10); // newline -> lines = 8198 > 8192
    msg2_list.push(88); // X
    msg2_list.push(89); // Y
    let msg2 = msg2_list.as_slice();
    let n2 = try bw2.write(msg2);
    assert(n2 == 4000, "line-mode passthrough returns 4000-byte accepted prefix");
    let n2b = try bw2.write(msg2[n2..msg2.len()]);
    assert(n2b == 4200, "line-mode retry completes remaining 4200 bytes");
    try finish_or_abort(move bw2);
    {
        let g = s2.get().lock();
        assert(slice::eq<u8>(g.get().data.as_slice(), msg2), "line-mode passthrough exact no-dup output");
    }

    // 3. Line-mode buffered fit (lines <= size - held.len()) with mid-flush short write + error -> returns ok(lines).
    let s3 = new_step(2, true);
    var bw3 = BufWriter<StepWriter>.line_flushed(StepWriter { st: s3.clone() });
    let msg3 = "hi\\ntail".bytes();
    let n3 = try bw3.write(msg3);
    assert(n3 == 3, "line-mode buffered fit reports accepted line prefix");
    assert(bw3.buffered() == 1, "unflushed newline byte remains in held buffer");
    let n3b = try bw3.write(msg3[n3..msg3.len()]);
    assert(n3b == 4, "caller continues with tail after newline");
    try finish_or_abort(move bw3);
    {
        let g = s3.get().lock();
        assert(slice::eq<u8>(g.get().data.as_slice(), msg3), "line-mode buffered fit exact no-dup output");
    }
    return ok();
}
""",
        )

    def test_compile_fail_unconsumed_bufwriter_rejected(self):
        # 1. Normal return with unconsumed BufWriter -> E0208.
        self.check_fail(
            """module main;
import std::io;

fn main(): void fails io::IoError {
    var out = io::BufWriter.new(io::stdout());
    try out.write_str("hello");
    return ok();
}
""",
            "E0208",
        )

        # 2. Conditionally consumed BufWriter (only one branch consumes) -> E0208.
        self.check_fail(
            """module main;
import std::io;

fn work(flag: bool): void fails io::IoError {
    var out = io::BufWriter.new(io::stdout());
    try out.write_str("hello");
    if (flag) {
        discard (move out).abort();
    }
    return ok();
}

fn main(): void {}
""",
            "E0208",
        )

        # 3. Unconsumed BufFinishError on error-handled path -> E0208.
        self.check_fail(
            """module main;
import std::io;

fn main(): void {
    let out = io::BufWriter.new(io::stdout());
    match (move out).finish() {
        ok(_) => {},
        err(e) => {
            // Forgot to consume linear BufFinishError / retry or abort!
        },
    }
}
""",
            "E0208",
        )


if __name__ == "__main__":
    COMPILER = Path(sys.argv.pop(1)).resolve(strict=True)
    unittest.main()
