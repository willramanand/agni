"""Regression tests for FR-810 (`Instant + Duration` and `Instant - Duration`)."""

import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
from agni_tool import unittest_agni


EXE = ".exe" if os.name == "nt" else ""
AGNI = unittest_agni()


class KilnBatch8InstantOpsTests(unittest.TestCase):
    def setUp(self) -> None:
        td = tempfile.TemporaryDirectory(prefix="kiln-batch8-instant-ops-")
        self.addCleanup(td.cleanup)
        self.tmp = Path(td.name)
        self.env = dict(
            os.environ,
            AGNI_DAEMON="off",
            AGNI_STD_CACHE=str(self.tmp / "std-cache"),
            AGNI_COLOR="never",
        )

    def _write(self, name: str, code: str) -> Path:
        path = self.tmp / name
        path.write_text(code, encoding="utf-8")
        return path

    def _run(self, args: list[str]) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [str(AGNI), *args],
            cwd=self.tmp,
            env=self.env,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=120,
        )

    def _build_and_run(
        self, src: Path, *, release: bool = False, expect_nonzero: bool = False
    ) -> subprocess.CompletedProcess[str]:
        mode = "rel" if release else "dbg"
        exe = self.tmp / f"{src.stem}_{mode}{EXE}"
        args = ["build", str(src), "-o", str(exe), "--cache-root", str(self.tmp / f"cache-{mode}")]
        if release:
            args.append("--release")
        build = self._run(args)
        self.assertEqual(build.returncode, 0, f"build ({mode}) failed:\n{build.stdout}\n{build.stderr}")
        run = subprocess.run(
            [str(exe)],
            cwd=self.tmp,
            env=self.env,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=60,
        )
        if expect_nonzero:
            self.assertNotEqual(
                run.returncode,
                0,
                f"run ({mode}) unexpectedly succeeded:\n{run.stdout}\n{run.stderr}",
            )
        else:
            self.assertEqual(
                run.returncode,
                0,
                f"run ({mode}) exit={run.returncode}:\n{run.stdout}\n{run.stderr}",
            )
        return run

    def test_add_sub_arithmetic_and_ordering(self) -> None:
        src = self._write(
            "instant_add_sub.agni",
            """module main;
import std::time::{Duration, Instant};

fn main(): i32 {
    let t = Instant::now();
    let zero = Duration::from_secs(0);
    let d_ns = Duration::from_nanos(123);
    let d_ms = Duration::from_millis(25);
    let d_s = Duration::from_secs(2);

    // Zero identity.
    if (t + zero != t) { return 1; }
    if (t - zero != t) { return 2; }

    // Single additions and ordering.
    let t_ns = t + d_ns;
    if (!(t_ns > t) || !(t < t_ns)) { return 3; }
    if (t_ns.duration_since(t) != d_ns) { return 4; }

    let t_ms = t + d_ms;
    if (!(t_ms > t_ns)) { return 5; }
    if (t_ms.duration_since(t) != d_ms) { return 6; }

    let t_s = t + d_s;
    if (!(t_s > t_ms)) { return 7; }
    if (t_s.duration_since(t) != d_s) { return 8; }

    // Chained additions.
    let t_chain = t + d_s + d_ms + d_ns;
    if (t_chain.duration_since(t) != d_s + d_ms + d_ns) { return 9; }

    // Subtractions and algebraic identities.
    if ((t + d_ms) - d_ms != t) { return 10; }
    if ((t + d_s) - d_ms != t + (d_s - d_ms)) { return 11; }
    if ((t_chain - d_ns - d_ms - d_s) != t) { return 12; }

    return 0;
}
""",
        )
        self._build_and_run(src, release=False)
        self._build_and_run(src, release=True)

    def test_compound_assign(self) -> None:
        src = self._write(
            "instant_compound.agni",
            """module main;
import std::time::{Duration, Instant};

fn main(): i32 {
    let base = Instant::now();
    var t = base;
    let d1 = Duration::from_millis(40);
    let d2 = Duration::from_nanos(750);

    t += d1;
    if (t.duration_since(base) != d1) { return 1; }

    t += d2;
    if (t.duration_since(base) != d1 + d2) { return 2; }

    t -= d1;
    if (t.duration_since(base) != d2) { return 3; }

    t -= d2;
    if (t != base) { return 4; }

    t += Duration::from_secs(0);
    t -= Duration::from_secs(0);
    if (t != base) { return 5; }

    return 0;
}
""",
        )
        self._build_and_run(src, release=False)
        self._build_and_run(src, release=True)

    def test_checked_sub(self) -> None:
        src = self._write(
            "instant_checked_sub.agni",
            """module main;
import std::time::{Duration, Instant};

fn main(): i32 {
    let t = Instant::now();
    let d = Duration::from_millis(15);
    let shifted = t + d;

    if let back = shifted.checked_sub(d) {
        if (back != t) { return 1; }
    } else {
        return 2;
    }

    if let same = t.checked_sub(Duration::from_secs(0)) {
        if (same != t) { return 3; }
    } else {
        return 4;
    }

    // Duration exceeding u64::MAX nanoseconds (as_nanos() == null).
    if let _bad = t.checked_sub(Duration::from_secs(18446744073709551615)) {
        return 5;
    }

    // u64-nanos-representable duration (~584 years) exceeding monotonic uptime.
    if let _bad = t.checked_sub(Duration::from_secs(18446744073)) {
        return 6;
    }

    return 0;
}
""",
        )
        self._build_and_run(src, release=False)
        self._build_and_run(src, release=True)

    def test_add_overflow_panics(self) -> None:
        src = self._write(
            "instant_add_overflow.agni",
            """module main;
import std::time::{Duration, Instant};

fn main(): i32 {
    let t = Instant::now();
    let _bad = t + Duration::from_secs(18446744073709551615);
    return 0;
}
""",
        )
        self._build_and_run(src, release=False, expect_nonzero=True)
        self._build_and_run(src, release=True, expect_nonzero=True)

    def test_sub_underflow_huge_duration_panics(self) -> None:
        src = self._write(
            "instant_sub_underflow_huge.agni",
            """module main;
import std::time::{Duration, Instant};

fn main(): i32 {
    let t = Instant::now();
    let _bad = t - Duration::from_secs(18446744073709551615);
    return 0;
}
""",
        )
        self._build_and_run(src, release=False, expect_nonzero=True)
        self._build_and_run(src, release=True, expect_nonzero=True)

    def test_sub_underflow_uptime_panics(self) -> None:
        src = self._write(
            "instant_sub_underflow_uptime.agni",
            """module main;
import std::time::{Duration, Instant};

fn main(): i32 {
    let t = Instant::now();
    let _bad = t - Duration::from_secs(18446744073);
    return 0;
}
""",
        )
        self._build_and_run(src, release=False, expect_nonzero=True)
        self._build_and_run(src, release=True, expect_nonzero=True)

    def test_generic_ops_bounds(self) -> None:
        src = self._write(
            "instant_generic_ops.agni",
            """module main;
import std::ops;
import std::time::{Duration, Instant};

fn advance<T: ops::Add<Duration> + ops::Sub<Duration> + Copy>(x: T, d: Duration): T {
    return x + d;
}

fn rewind<T: ops::Add<Duration> + ops::Sub<Duration> + Copy>(x: T, d: Duration): T {
    return x - d;
}

fn main(): i32 {
    let t = Instant::now();
    let d = Duration::from_millis(33);
    let t2 = advance(t, d);
    if (t2.duration_since(t) != d) { return 1; }
    let t3 = rewind(t2, d);
    if (t3 != t) { return 2; }
    return 0;
}
""",
        )
        self._build_and_run(src, release=False)
        self._build_and_run(src, release=True)


if __name__ == "__main__":
    unittest.main()
