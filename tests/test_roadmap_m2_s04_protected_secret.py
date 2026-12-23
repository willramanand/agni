"""Roadmap M2-S04: ProtectedBytes (OS page locking, dump exclusion, redaction, wipe) and GuardedAllocator."""

import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


class ProtectedSecretAndGuardedTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="m2-s04-")
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)
        self.env = dict(
            os.environ,
            AGNI_DAEMON="off",
            AGNI_STD_CACHE=str(self.root / "std-cache"),
            AGNI_INTERNAL_SINK_CHECK="",
            AGNI_INTERNAL_BORROW_SMALL="",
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

    def check_fail(self, source, expected_code):
        path = self.root / "fail.agni"
        path.write_text(source, encoding="utf-8")
        res = self.invoke("check", str(path), "--cache-root", str(self.root / "cache"))
        self.assertNotEqual(res.returncode, 0, (source, res.stdout, res.stderr))
        combined = res.stdout + "\n" + res.stderr
        self.assertIn(expected_code, combined, (expected_code, combined))

    def build_exe(self, source, name="main"):
        src = self.root / f"{name}.agni"
        exe = self.root / (f"{name}.exe" if os.name == "nt" else name)
        src.write_text(source, encoding="utf-8")
        res = self.invoke(
            "build", str(src), "-o", str(exe), "--cache-root", str(self.root / "cache")
        )
        self.assertEqual(res.returncode, 0, (res.stdout, res.stderr))
        return exe

    def build_and_run(self, source, expected_exit=0):
        exe = self.build_exe(source)
        run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
        self.assertEqual(run.returncode, expected_exit, (run.stdout, run.stderr))

    def test_protected_bytes_policies_operations_and_lifecycle(self):
        is_windows = "true" if os.name == "nt" else "false"
        is_linux = "true" if sys.platform.startswith("linux") else "false"
        self.build_and_run(
            f"""module main;
import std::fmt;
import std::memory::protected::DumpExclusion;
import std::memory::protected::LockMode;
import std::memory::protected::ProtectError;
import std::memory::protected::ProtectedBytes;
import std::memory::protected::ProtectedInitError;
import std::memory::protected::Protection;
import std::memory::protected::ProtectionOutcome;
import std::string::String;
import std::string::StringView;

fn check_send_sync<T: Transfer + Share>(_v: &T): bool {{
    return true;
}}

fn take_by_move(var s: ProtectedBytes): bool {{
    if (!s.matches("top-secret-key".bytes())) {{
        return false;
    }}
    s.wipe();
    let exposed = s.expose();
    if (exposed.len() != 14) {{
        return false;
    }}
    var i: usize = 0;
    while (i < exposed.len()) {{
        if (exposed[i] != 0) {{
            return false;
        }}
        i += 1;
    }}
    return !s.matches("top-secret-key".bytes());
}}

fn main(): i32 {{
    let is_windows = {is_windows};
    let is_linux = {is_linux};

    // 1. Empty zero-page handle.
    let empty_opts = Protection::new().with_locking(.required).with_dump_exclusion(.required);
    let empty = match ProtectedBytes::from_slice("".bytes(), empty_opts) {{
        ok(b) => move b,
        err(_) => {{ return 1; }},
    }};
    if (!empty.is_empty() || empty.len() != 0 || !empty.matches("".bytes())) {{
        return 2;
    }}
    let er = empty.protection();
    if (er.locking != .disabled || er.dump_exclusion != .disabled || er.locked_bytes != 0 || er.page_size == 0) {{
        return 3;
    }}

    // 2. Disabled locking & dump exclusion.
    let disabled_opts = Protection::new().with_locking(.disabled).with_dump_exclusion(.disabled);
    let s_dis = match ProtectedBytes::from_slice("alpha".bytes(), disabled_opts) {{
        ok(b) => move b,
        err(_) => {{ return 10; }},
    }};
    if (s_dis.len() != 5 || s_dis.is_empty()) {{ return 11; }}
    if (!s_dis.matches("alpha".bytes()) || s_dis.matches("alphb".bytes()) || s_dis.matches("alph".bytes())) {{
        return 12;
    }}
    let dr = s_dis.protection();
    if (dr.locking != .disabled || dr.dump_exclusion != .disabled || dr.locked_bytes != 0) {{
        return 13;
    }}
    if (!(dr.description() == "ProtectionReport(locking=disabled, dump_exclusion=disabled)")) {{
        return 14;
    }}

    // 3. Redaction via fmt::Describe and interpolation.
    if (!(s_dis.description() == "ProtectedBytes(redacted)")) {{
        return 20;
    }}
    var buf_storage: u8[64] = [0; 64];
    var fbuf = fmt::Buffer::over(&mut buf_storage);
    match fbuf.try_write($"{{s_dis}}") {{
        ok() => {{}},
        err(_) => {{ return 21; }},
    }}
    let fbytes = fbuf.as_bytes();
    let expected = "ProtectedBytes(redacted)".bytes();
    if (fbytes.len() != expected.len()) {{
        return 22;
    }}
    var fi: usize = 0;
    while (fi < fbytes.len()) {{
        if (fbytes[fi] != expected[fi]) {{
            return 22;
        }}
        fi += 1;
    }}

    // 4. Best-effort policy.
    let best = match ProtectedBytes::from_slice("best-secret".bytes(), Protection::new()) {{
        ok(b) => move b,
        err(_) => {{ return 30; }},
    }};
    let br = best.protection();
    if (is_windows) {{
        if (br.locking != .applied || br.locked_bytes < br.page_size) {{ return 31; }}
        if (br.dump_exclusion != .unsupported) {{ return 32; }}
    }}
    if (is_linux) {{
        if (br.dump_exclusion != .applied && br.dump_exclusion != .denied) {{ return 33; }}
    }}
    if (!check_send_sync(&best)) {{ return 34; }}

    // 5. Required locking succeeds for small allocation.
    let req_lock = Protection::new().with_locking(.required).with_dump_exclusion(.disabled);
    let locked = match ProtectedBytes::from_slice("locked-material".bytes(), req_lock) {{
        ok(b) => move b,
        err(_) => {{ return 40; }},
    }};
    let lr = locked.protection();
    if (lr.locking != .applied || lr.locked_bytes != lr.page_size) {{ return 41; }}
    if (lr.dump_exclusion != .disabled) {{ return 42; }}
    if (!locked.matches("locked-material".bytes())) {{ return 43; }}

    // 6. Required dump exclusion reports unsupported on Windows/macOS.
    if (!is_linux) {{
        let req_dump = Protection::new().with_locking(.required).with_dump_exclusion(.required);
        match ProtectedBytes::from_slice("never-copied".bytes(), req_dump) {{
            ok(_) => {{ return 50; }},
            err(e) => {{
                if (e != .dump_exclusion_unsupported) {{ return 51; }}
            }},
        }}
    }}

    // 7. Giant required lock request triggers lock_denied (or allocation_failed on low-quota hosts).
    if (is_windows) {{
        let giant_len: usize = 512 * 1024 * 1024;
        match ProtectedBytes::zeroed(giant_len, req_lock) {{
            ok(_) => {{ return 55; }},
            err(e) => {{
                if (e != .lock_denied && e != .allocation_failed) {{ return 56; }}
            }},
        }}
    }}

    // 8. Overflowing length fails with invalid_length.
    let huge_len: usize = 9223372036854775807;
    match ProtectedBytes::zeroed(huge_len, disabled_opts) {{
        ok(_) => {{ return 58; }},
        err(e) => {{
            if (e != .invalid_length) {{ return 59; }}
        }},
    }}

    // 9. zeroed() produces all zeros.
    let z = match ProtectedBytes::zeroed(64, req_lock) {{
        ok(b) => move b,
        err(_) => {{ return 60; }},
    }};
    let zb = z.expose();
    var zi: usize = 0;
    while (zi < zb.len()) {{
        if (zb[zi] != 0) {{ return 61; }}
        zi += 1;
    }}

    // 10. init_with() writes directly into protected locked page, then moves & wipes.
    let inited = match ProtectedBytes::init_with(14, req_lock, fn(dst: SliceMut<u8>) {{
        let src = "top-secret-key".bytes();
        var i: usize = 0;
        while (i < src.len()) {{
            dst[i] = src[i];
            i += 1;
        }}
    }}) {{
        ok(b) => move b,
        err(_) => {{ return 70; }},
    }};
    if (!inited.matches("top-secret-key".bytes())) {{ return 71; }}
    if (!take_by_move(move inited)) {{ return 72; }}

    // 11. try_init_with() succeeds and propagates callback error after wiping/releasing.
    let tri_ok = match ProtectedBytes::try_init_with(4, req_lock, fn(dst: SliceMut<u8>): void fails i32 {{
        dst[0] = 0xAA;
        dst[1] = 0xBB;
        dst[2] = 0xCC;
        dst[3] = 0xDD;
        return ok();
    }}) {{
        ok(b) => move b,
        err(_) => {{ return 80; }},
    }};
    let tb = tri_ok.expose();
    if (tb[0] != 0xAA || tb[1] != 0xBB || tb[2] != 0xCC || tb[3] != 0xDD) {{
        return 81;
    }}
    match ProtectedBytes::try_init_with(16, req_lock, fn(dst: SliceMut<u8>): void fails i32 {{
        dst[0] = 0x5A;
        dst[15] = 0xA5;
        return err(77);
    }}) {{
        ok(_) => {{ return 82; }},
        err(e) => {{
            match (move e) {{
                .protect {{ cause: _ }} => {{ return 83; }},
                .callback {{ cause }} => {{
                    if (cause != 77) {{ return 84; }}
                }},
            }}
        }},
    }}

    // 12. Repeated alloc/lock/drop cycles release pages cleanly.
    var iter: usize = 0;
    while (iter < 64) {{
        let tmp = match ProtectedBytes::from_slice("cycle-secret-data".bytes(), req_lock) {{
            ok(b) => move b,
            err(_) => {{ return 90; }},
        }};
        if (!tmp.matches("cycle-secret-data".bytes())) {{ return 91; }}
        iter += 1;
    }}

    return 0;
}}
""",
            expected_exit=0,
        )

    def test_protected_bytes_compile_fail_no_copy_and_no_eq(self):
        self.check_fail(
            """module main;
import std::memory::protected::ProtectedBytes;
import std::memory::protected::Protection;

fn main(): i32 {
    let a = match ProtectedBytes::from_slice("secret".bytes(), Protection::new().with_locking(.disabled)) {
        ok(b) => move b,
        err(_) => { return 1; },
    };
    let b = a;
    return if (a.len() == b.len()) { 0 } else { 1 };
}
""",
            "E0205",
        )
        self.check_fail(
            """module main;
import std::memory::protected::ProtectedBytes;
import std::memory::protected::Protection;

fn main(): i32 {
    let a = match ProtectedBytes::from_slice("secret".bytes(), Protection::new().with_locking(.disabled)) {
        ok(b) => move b,
        err(_) => { return 1; },
    };
    let b = match ProtectedBytes::from_slice("secret".bytes(), Protection::new().with_locking(.disabled)) {
        ok(x) => move x,
        err(_) => { return 2; },
    };
    return if (a == b) { 0 } else { 1 };
}
""",
            "E",
        )

    def test_guarded_allocator_with_containers_and_zero_leaks(self):
        self.build_and_run(
            """module main;
import std::collection::array_list::ArrayList;
import std::collection::hash_map::Map;
import std::memory::alloc_ref::AllocRef;
import std::memory::core::Allocator;
import std::memory::core::Layout;
import std::memory::guarded::GuardedAllocator;
import std::sync::arc::AtomicShared;

fn main(): i32 {
    let guard = AtomicShared<GuardedAllocator>::new(GuardedAllocator::new());
    let aref = AllocRef::shared(guard.clone());
    if (guard.get().page_size() == 0 || guard.get().live_allocations() != 0) {
        return 1;
    }

    // 1. ArrayList::using triggers alloc, multiple realloc growths, and free.
    {
        var list = ArrayList<u64>::using(aref.clone());
        var i: u64 = 0;
        while (i < 200) {
            list.push(i * 3 + 1);
            i += 1;
        }
        if (guard.get().live_allocations() == 0 || guard.get().live_bytes() == 0) {
            return 2;
        }
        i = 0;
        while (i < 200) {
            if (list[i as usize] != i * 3 + 1) {
                return 3;
            }
            i += 1;
        }
    }
    if (guard.get().live_allocations() != 0 || guard.get().live_bytes() != 0) {
        return 4;
    }

    // 2. Map::using exercises allocations, resizing, lookups, and teardown.
    {
        var m = Map<u64, u64>::using(aref.clone());
        var k: u64 = 0;
        while (k < 64) {
            m.insert(k, k * 10 + 7);
            k += 1;
        }
        k = 0;
        while (k < 64) {
            if let v = m.get(&k) {
                if (*v != k * 10 + 7) {
                    return 5;
                }
            } else {
                return 6;
            }
            k += 1;
        }
    }
    if (guard.get().live_allocations() != 0 || guard.get().live_bytes() != 0) {
        return 7;
    }

    // 3. Direct zero-sized and aligned allocations.
    let zlayout = match Layout::from_size_align(0, 8) {
        ok(l) => l,
        err(_) => { return 8; },
    };
    let zptr = match guard.get().alloc(zlayout) {
        ok(p) => p,
        err(_) => { return 9; },
    };
    if (guard.get().live_allocations() != 1) {
        return 10;
    }
    unsafe {
        guard.get().free(zptr, zlayout);
    }
    if (guard.get().live_allocations() != 0 || guard.get().live_bytes() != 0) {
        return 11;
    }

    // 4. Alignment above page size is rejected cleanly.
    let too_aligned = match Layout::from_size_align(16, guard.get().page_size() * 2) {
        ok(l) => l,
        err(_) => { return 12; },
    };
    match guard.get().alloc(too_aligned) {
        ok(_) => { return 13; },
        err(e) => {
            match e {
                .invalid_layout => {},
                .out_of_memory => { return 14; },
            }
        },
    }

    if (guard.get().total_allocations() < 4) {
        return 15;
    }
    return 0;
}
""",
            expected_exit=0,
        )

    def test_guarded_allocator_catches_one_byte_overflow_in_subprocess(self):
        exe = self.build_exe(
            """module main;
import std::memory::core::Allocator;
import std::memory::core::Layout;
import std::memory::guarded::GuardedAllocator;

fn main(): i32 {
    let g = GuardedAllocator::new();
    let layout = match Layout::from_size_align(17, 1) {
        ok(l) => l,
        err(_) => { return 1; },
    };
    let ptr = match g.alloc(layout) {
        ok(p) => p,
        err(_) => { return 2; },
    };
    unsafe {
        // Valid last byte.
        ptr.add(16).write_volatile(0x42);
        // 1-byte overflow right onto trailing guard page: must fault.
        ptr.add(17).write_volatile(0x99);
        g.free(ptr, layout);
    }
    return 0;
}
""",
            name="overflow_guard",
        )
        run = subprocess.run([str(exe)], cwd=self.root, capture_output=True, text=True, timeout=30)
        self.assertNotEqual(run.returncode, 0, "expected guard page fault on 1-byte overflow")


if __name__ == "__main__":
    COMPILER = Path(sys.argv.pop(1)).resolve(strict=True)
    unittest.main()
