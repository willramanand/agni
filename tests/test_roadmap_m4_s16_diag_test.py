"""M4-S16 tests: sensitive-field redaction (std::log, std::diag) and deterministic test fixtures (std::test)."""

import json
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


DEFAULT_CANARIES = {
    "Password": "CANARY_PW_1001",
    "passwd": "CANARY_PASSWD_1002",
    "SECRET": "CANARY_SECRET_1003",
    "token": "CANARY_TOKEN_1004",
    "Authorization": "Bearer CANARY_AUTH_1005",
    "Proxy-Authorization": "Basic CANARY_PAUTH_1006",
    "cookie": "CANARY_COOKIE_1007",
    "Set-Cookie": "CANARY_SETCOOKIE_1008",
    "api_key": "CANARY_APIKEY_1009",
    "API-KEY": "CANARY_APIKEY2_1010",
    "X-Api-Key": "CANARY_XAPIKEY_1011",
    "private_key": "CANARY_PRIVKEY_1012",
    "access_token": "CANARY_ACCESSTOKEN_1013",
    "refresh_token": "CANARY_REFRESHTOKEN_1014",
}


LOG_REDACTION_SOURCE = r"""module main;

import std::io::stdio as stdio;
import std::log::Field;
import std::log::FieldSensitivity;
import std::log::JsonLogger;
import std::log::Level;
import std::log::LogBuffer;
import std::log::RedactionPolicy;
import std::string::StringView;

fn main(): i32 {
    let buf = LogBuffer::new();
    let logger = JsonLogger::to_writer(buf.clone(), Level::info);

    // 1. Default policy: explicit sensitive, redacted, direct struct literal, and all 14 default keys.
    let f_sens = Field::sensitive("custom_secret", "CANARY_EXPLICIT_SENSITIVE_9001");
    if (f_sens.value != "[REDACTED]" || f_sens.sensitivity != FieldSensitivity::sensitive) {
        return 1;
    }
    let f_red = Field::redacted("session_id");
    if (f_red.value != "[REDACTED]" || f_red.sensitivity != FieldSensitivity::sensitive) {
        return 2;
    }
    let f_direct = Field {
        key: "direct_secret",
        value: "CANARY_DIRECT_STRUCT_9002",
        sensitivity: FieldSensitivity::sensitive,
    };

    // Debug record filtered out by min_level.
    let dbg_fields: Field[1] = [Field::of("note", "SHOULD_NOT_APPEAR")];
    logger.debug("filtered", &dbg_fields);

    let fields: Field[18] = [
        Field::of("method", "GET"),
        f_sens,
        f_red,
        f_direct,
        Field::of("Password", "CANARY_PW_1001"),
        Field::of("passwd", "CANARY_PASSWD_1002"),
        Field::of("SECRET", "CANARY_SECRET_1003"),
        Field::of("token", "CANARY_TOKEN_1004"),
        Field::of("Authorization", "Bearer CANARY_AUTH_1005"),
        Field::of("Proxy-Authorization", "Basic CANARY_PAUTH_1006"),
        Field::of("cookie", "CANARY_COOKIE_1007"),
        Field::of("Set-Cookie", "CANARY_SETCOOKIE_1008"),
        Field::of("api_key", "CANARY_APIKEY_1009"),
        Field::of("API-KEY", "CANARY_APIKEY2_1010"),
        Field::of("X-Api-Key", "CANARY_XAPIKEY_1011"),
        Field::of("private_key", "CANARY_PRIVKEY_1012"),
        Field::of("access_token", "CANARY_ACCESSTOKEN_1013"),
        Field::of("refresh_token", "CANARY_REFRESHTOKEN_1014"),
    ];
    logger.info("default_check", &fields);

    // 2. Derived logger with explicit_only + custom redacted key shares sink without mutating original.
    let explicit = logger.with_redaction(
        RedactionPolicy::explicit_only().with_redacted_key("x-custom-secret")
    );
    let custom_fields: Field[4] = [
        Field::of("Authorization", "allowed_under_explicit_only"),
        Field::of("X-Custom-Secret", "CANARY_CUSTOM_KEY_9003"),
        Field::sensitive("pin", "CANARY_PIN_UNDER_EXPLICIT_9004"),
        Field::of("req_id", "abc-123"),
    ];
    explicit.warn("explicit_check", &custom_fields);

    // 3. Original logger still uses default redaction policy (immutable with_redaction).
    let fmt_fields: Field[2] = [
        Field::of("authorization", "CANARY_FORMAT_AUTH_9005"),
        Field::of("status", "500"),
    ];
    let formatted = logger.format_record(
        Level::error,
        "format_check",
        &fmt_fields
    );

    let out = buf.to_string();
    discard stdio::print(out.view());
    discard stdio::print(formatted.view());
    return 0;
}
"""


DIAG_AND_TEST_FIXTURES_SOURCE = r"""module main;

import std::collection::array_list::ArrayList;
import std::context::Reason;
import std::diag;
import std::diag::OwnedTag;
import std::diag::OwnedValue;
import std::diag::Tag;
import std::diag::Value;
import std::io;
import std::io::ErrorKind;
import std::io::IoError;
import std::string::String;
import std::test::ScriptedCancel;
import std::test::ShortReader;
import std::test::ShortWriter;

fn kind_eq(a: ErrorKind, b: ErrorKind): bool {
    let ta: i32 = match a {
        .interrupted => 1,
        .broken_pipe => 2,
        .cancelled => 3,
        _ => 0,
    };
    let tb: i32 = match b {
        .interrupted => 1,
        .broken_pipe => 2,
        .cancelled => 3,
        _ => 0,
    };
    return ta == tb;
}

fn bytes_eq(a: Slice<u8>, b: Slice<u8>): bool {
    if (a.len() != b.len()) {
        return false;
    }
    var i: usize = 0;
    while (i < a.len()) {
        if (a[i] != b[i]) {
            return false;
        }
        i += 1;
    }
    return true;
}

fn test_diag_redaction(): i32 {
    let t = Tag::redacted("authorization");
    if (t.key != "authorization" || t.value != Value::from_str("[REDACTED]")) {
        return 1;
    }
    let ot = OwnedTag::redacted("api_key");
    if (ot.key.view() != "api_key" || ot.value != OwnedValue::str { value: String::from("[REDACTED]") }) {
        return 2;
    }
    if (!diag::is_sensitive_key("password") || !diag::is_sensitive_key("PASSWORD")) {
        return 3;
    }
    if (!diag::is_sensitive_key("Passwd") || !diag::is_sensitive_key("secret")) {
        return 4;
    }
    if (!diag::is_sensitive_key("Token") || !diag::is_sensitive_key("Authorization")) {
        return 5;
    }
    if (!diag::is_sensitive_key("proxy-authorization") || !diag::is_sensitive_key("COOKIE")) {
        return 6;
    }
    if (!diag::is_sensitive_key("set-cookie") || !diag::is_sensitive_key("api_key")) {
        return 7;
    }
    if (!diag::is_sensitive_key("api-key") || !diag::is_sensitive_key("X-API-KEY")) {
        return 8;
    }
    if (!diag::is_sensitive_key("private_key") || !diag::is_sensitive_key("access_token") || !diag::is_sensitive_key("REFRESH_TOKEN")) {
        return 9;
    }
    if (diag::is_sensitive_key("method") || diag::is_sensitive_key("status") || diag::is_sensitive_key("request_id") || diag::is_sensitive_key("token_count") || diag::is_sensitive_key("")) {
        return 10;
    }
    return 0;
}

fn test_short_reader(): i32 {
    // 1. Fixed 1-byte reads
    let payload = "hello".bytes();
    var r1 = ShortReader::new(payload, 1);
    var out = ArrayList<u8>::new();
    var buf: u8[8] = [0; 8];
    while (true) {
        match r1.read(&mut buf) {
            ok(n) => {
                if (n == 0) {
                    break;
                }
                if (n != 1) {
                    return 20;
                }
                out.extend_from_slice(buf[0..n]);
            },
            err(_) => { return 21; },
        }
    }
    if (!bytes_eq(out.as_slice(), payload)) {
        return 22;
    }
    if (r1.reads_performed() != 6 || r1.bytes_delivered() != 5 || r1.remaining() != 0) {
        return 23;
    }

    // 2. Scheduled chunks [2, 1, 3, 1], then unbounded remainder
    let sched: usize[4] = [2, 1, 3, 1];
    let data = "0123456789".bytes();
    var rs = ShortReader::with_schedule(data, &sched);
    var got_sizes: usize[5] = [0; 5];
    var total: usize = 0;
    var k: usize = 0;
    while (k < 5) {
        match rs.read(&mut buf) {
            ok(n) => {
                got_sizes[k] = n;
                total += n;
            },
            err(_) => { return 24; },
        }
        k += 1;
    }
    if (got_sizes[0] != 2 || got_sizes[1] != 1 || got_sizes[2] != 3 || got_sizes[3] != 1 || got_sizes[4] != 3) {
        return 25;
    }
    if (total != 10 || rs.reads_performed() != 5 || rs.bytes_delivered() != 10 || rs.remaining() != 0) {
        return 26;
    }

    // 3. Injected interrupted error retried transparently by read_exact
    var ri = ShortReader::new("abcdef".bytes(), 2).with_error_at(
        1,
        IoError { kind: ErrorKind::interrupted, code: 0 }
    );
    var exact_buf: u8[6] = [0; 6];
    match io::read_exact(&mut ri, &mut exact_buf) {
        ok() => {},
        err(_) => { return 27; },
    }
    if (!bytes_eq(&exact_buf, "abcdef".bytes()) || ri.reads_performed() != 4 || ri.bytes_delivered() != 6 || ri.remaining() != 0) {
        return 28;
    }

    // 4. Both transient interrupt (op 0) and terminal error (op 2)
    var rf = ShortReader::new("uvwxyz".bytes(), 2)
        .with_interrupt_at(0)
        .with_error_at(2, IoError { kind: ErrorKind::broken_pipe, code: 32 });
    match rf.read(&mut buf) {
        ok(_) => { return 29; },
        err(e) => {
            if (!kind_eq(e.kind, ErrorKind::interrupted)) {
                return 30;
            }
        },
    }
    match rf.read(&mut buf) {
        ok(n) => {
            if (n != 2 || !bytes_eq(buf[0..2], "uv".bytes())) {
                return 31;
            }
        },
        err(_) => { return 32; },
    }
    match rf.read(&mut buf) {
        ok(_) => { return 33; },
        err(e) => {
            if (!kind_eq(e.kind, ErrorKind::broken_pipe) || e.code != 32) {
                return 34;
            }
        },
    }
    if (rf.reads_performed() != 3 || rf.bytes_delivered() != 2 || rf.remaining() != 4) {
        return 35;
    }
    return 0;
}

fn test_short_writer(): i32 {
    // 1. Short writes + write_all + flush
    var w = ShortWriter::new(2);
    match io::write_all(&mut w, "abcdefg".bytes()) {
        ok() => {},
        err(_) => { return 40; },
    }
    match w.flush() {
        ok() => {},
        err(_) => { return 41; },
    }
    if (w.writes_performed() != 4 || w.flushes_performed() != 1) {
        return 42;
    }
    if (!bytes_eq(w.written_bytes(), "abcdefg".bytes())) {
        return 43;
    }

    // 2. Injected terminal error on write index 1 after accepting first chunk
    var wf = ShortWriter::new(3).with_error_at(
        1,
        IoError { kind: ErrorKind::broken_pipe, code: 32 }
    );
    match io::write_all(&mut wf, "hello world".bytes()) {
        ok() => { return 44; },
        err(e) => {
            if (!kind_eq(e.kind, ErrorKind::broken_pipe) || e.code != 32) {
                return 45;
            }
        },
    }
    if (wf.writes_performed() != 2 || !bytes_eq(wf.written_bytes(), "hel".bytes())) {
        return 46;
    }
    return 0;
}

fn test_scripted_cancel(): i32 {
    // 1. Immediate cancellation when cancel_after == 0
    let c0 = ScriptedCancel::new(0);
    if (!c0.ctx().is_done() || c0.steps() != 0 || c0.remaining_steps() != 0) {
        return 50;
    }
    if let r = c0.ctx().reason() {
        if (r != Reason::cancelled) {
            return 51;
        }
    } else {
        return 51;
    }

    // 2. Fires on exact 3rd step
    var c3 = ScriptedCancel::new(3);
    let ctx = c3.ctx();
    if (ctx.is_done() || c3.steps() != 0 || c3.remaining_steps() != 3) {
        return 52;
    }
    c3.step();
    if (ctx.is_done() || c3.steps() != 1 || c3.remaining_steps() != 2) {
        return 53;
    }
    c3.step();
    if (ctx.is_done() || c3.steps() != 2 || c3.remaining_steps() != 1) {
        return 54;
    }
    c3.step();
    if (!ctx.is_done() || c3.steps() != 3 || c3.remaining_steps() != 0) {
        return 55;
    }
    match ctx.check() {
        ok() => { return 56; },
        err(e) => {
            if (!kind_eq(e.kind, ErrorKind::cancelled)) {
                return 57;
            }
        },
    }
    c3.step();
    if (!ctx.is_done() || c3.steps() != 4 || c3.remaining_steps() != 0) {
        return 58;
    }
    return 0;
}

fn main(): i32 {
    let r1 = test_diag_redaction();
    if (r1 != 0) { return r1; }
    let r2 = test_short_reader();
    if (r2 != 0) { return r2; }
    let r3 = test_short_writer();
    if (r3 != 0) { return r3; }
    let r4 = test_scripted_cancel();
    if (r4 != 0) { return r4; }
    return 0;
}
"""


class M4S16DiagTestFixtures(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="m4_s16-")
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)
        self.env = dict(
            os.environ,
            AGNI_STD_CACHE=str(self.root / "std-cache"),
            AGNI_INTERNAL_SINK_CHECK="",
            AGNI_INTERNAL_BORROW_SMALL="",
        )
        self.env.pop("AGNI_DAEMON", None)

    def _build(self, name: str, source: str, mode: str) -> Path:
        src = self.root / f"{name}.agni"
        src.write_text(source, encoding="utf-8")
        exe = self.root / (f"{name}_{mode}.exe" if os.name == "nt" else f"{name}_{mode}")
        flags = ["build", str(src), "-o", str(exe), "--cache-root", str(self.root / f"cache-{mode}")]
        if mode == "release":
            flags.append("--release")
        res = subprocess.run(
            [str(COMPILER), *flags],
            cwd=self.root,
            env=self.env,
            capture_output=True,
            text=True,
            timeout=120,
        )
        self.assertEqual(res.returncode, 0, (name, mode, res.stdout, res.stderr))
        return exe

    def test_json_logger_redaction(self):
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                exe = self._build("log_redaction", LOG_REDACTION_SOURCE, mode)
                run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
                self.assertEqual(run.returncode, 0, (mode, run.returncode, run.stdout, run.stderr))
                raw = run.stdout
                self.assertNotIn("SHOULD_NOT_APPEAR", raw)
                for canary in DEFAULT_CANARIES.values():
                    self.assertNotIn(canary, raw)
                for canary in (
                    "CANARY_EXPLICIT_SENSITIVE_9001",
                    "CANARY_DIRECT_STRUCT_9002",
                    "CANARY_CUSTOM_KEY_9003",
                    "CANARY_PIN_UNDER_EXPLICIT_9004",
                    "CANARY_FORMAT_AUTH_9005",
                ):
                    self.assertNotIn(canary, raw)

                lines = [json.loads(line) for line in raw.strip().splitlines()]
                self.assertEqual(len(lines), 3, raw)

                rec0 = lines[0]
                self.assertEqual(rec0["level"], "info")
                self.assertEqual(rec0["msg"], "default_check")
                f0 = rec0["fields"]
                self.assertEqual(f0["method"], "GET")
                self.assertEqual(f0["custom_secret"], "[REDACTED]")
                self.assertEqual(f0["session_id"], "[REDACTED]")
                self.assertEqual(f0["direct_secret"], "[REDACTED]")
                for key in DEFAULT_CANARIES:
                    self.assertEqual(f0[key], "[REDACTED]", key)

                rec1 = lines[1]
                self.assertEqual(rec1["level"], "warn")
                self.assertEqual(rec1["msg"], "explicit_check")
                f1 = rec1["fields"]
                self.assertEqual(f1["Authorization"], "allowed_under_explicit_only")
                self.assertEqual(f1["X-Custom-Secret"], "[REDACTED]")
                self.assertEqual(f1["pin"], "[REDACTED]")
                self.assertEqual(f1["req_id"], "abc-123")

                rec2 = lines[2]
                self.assertEqual(rec2["level"], "error")
                self.assertEqual(rec2["msg"], "format_check")
                f2 = rec2["fields"]
                self.assertEqual(f2["authorization"], "[REDACTED]")
                self.assertEqual(f2["status"], "500")

    def test_diag_and_test_fixtures(self):
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                exe = self._build("diag_and_fixtures", DIAG_AND_TEST_FIXTURES_SOURCE, mode)
                run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
                self.assertEqual(run.returncode, 0, (mode, run.returncode, run.stdout, run.stderr))


if __name__ == "__main__":
    if len(sys.argv) > 1 and Path(sys.argv[1]).is_file():
        sys.argv.pop(1)
    unittest.main()
