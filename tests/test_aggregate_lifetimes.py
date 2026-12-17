"""Test integer-field temporary lifetimes for a native agnic build.

python3 -I tests/test_aggregate_lifetimes.py /path/to/agnic [NEW_WORK] [--sanitize=address]
The compiler may itself be sanitized. --sanitize instruments the generated programs.
"""
import argparse
from contextlib import ExitStack
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest


COMMON = """
struct Chunk { lead: i32; tag: i32; pad: i32[16]; }
struct Item { n: i32; }
struct Held { lead: i32; tag: i32; item: own Item; pad: i32[16]; }
drop fn Held(self: &mut Held) { assert(self.item.n == self.tag, "invalid owner"); }
@codegen::noinline fn make(n: i32): Chunk {
    return Chunk { lead: 99, tag: n, pad: [0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0] };
}
@codegen::noinline fn hold(n: i32): Held {
    return Held { lead: 99, tag: n, item: new Item { n: n }, pad: [0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0] };
}
"""

# Fourteen early returns plus the final fallthrough. Exercise every exit at runtime too.
EXITS = " ".join(f"if (x == {n}) {{ return {n}; }}" for n in range(14)) + " return 14;"
SYNC = "module main;\n" + COMMON + """
@codegen::noinline fn read(): i32 { return make(1).tag + make(2).tag + make(3).tag; }
@codegen::noinline fn combine(x: &i32, n: i32, y: &i32): i32 { return *x * 100 + n * 10 + *y; }
@codegen::noinline fn overlap(): i32 { return combine(&make(1).tag, make(2).tag, &make(3).tag); }
@codegen::noinline fn retained(): i32 { return combine(&hold(1).tag, hold(2).tag, &hold(3).tag); }
@codegen::noinline fn owned(): i32 { return hold(1).tag + hold(2).tag + hold(3).tag; }
@codegen::noinline fn verify(n: i32) { assert(n == 9, "wrong deferred tag"); }
@codegen::noinline fn exits(x: i32): i32 { defer verify(hold(9).tag); EXITS }
@codegen::noinline fn plain_exits(x: i32): i32 { defer verify(make(9).tag); EXITS }
@codegen::noinline fn maybe(okay: bool): Result<i32, i32> { if (okay) { return ok(3); } return err(7); }
@codegen::noinline fn attempt(okay: bool): Result<i32, i32> {
    defer hold(8);
    let s = hold(2).tag + (try maybe(okay)) + hold(6).tag;
    return ok(s);
}
fn main(): i32 {
    if (read() != 6) { return 1; }
    if (overlap() != 123) { return 2; }
    if (retained() != 123 || owned() != 6) { return 3; }
    for (var n: i32 = 0; n < 15; n += 1) {
        if (exits(n) != n || plain_exits(n) != n) { return 4; }
    }
    let a = match attempt(true) { ok(n) => n, err(_) => 0, };
    let b = match attempt(false) { ok(_) => 0, err(n) => n, };
    if (a != 11 || b != 7) { return 5; }
    return 42;
}
""".replace("EXITS", EXITS)

ASYNC = "module main;\nimport std::task;\n" + COMMON + """
async fn delay(): i32 {
    await task::yield_now();
    return 8;
}
async fn sample(): i32 {
    let x = make(1).tag + make(2).tag;
    let held = hold(3);
    let wait = await delay();
    let y = held.tag + wait + hold(4).tag;
    return x + y + make(5).tag;
}
async fn main(): i32 {
    let n = await sample();
    if (n != 23) { return 5; }
    return 42;
}
"""


class Lifetimes(unittest.TestCase):
    def destinations(self, ir, name, producer, typ, values):
        start = re.search(r"^define [^\n]*@crux_fn_main\$" + re.escape(name) + r"\(", ir, re.M)
        self.assertIsNotNone(start, name)
        body = ir[start.start():ir.index("\n}", start.end())]
        slots = re.findall(r"(%[\w.$]+) = alloca %crux_user_main\." + typ + r"\b", body)
        calls = re.findall(r"call void @crux_fn_main\$" + producer +
                           r"\(ptr [^,]*sret\(%crux_user_main\." + typ +
                           r"\)[^,]* (%[\w.$]+), i32 (\d+)\)", body)
        self.assertEqual([int(n) for _, n in calls], values, name)
        self.assertTrue(all(slot in slots for slot, _ in calls), (name, slots, calls))
        return slots, [slot for slot, _ in calls]

    def check_sync(self, ir):
        for name, producer, typ in (("exits", "hold", "Held"), ("plain_exits", "make", "Chunk")):
            slots, calls = self.destinations(ir, name, producer, typ, [9] * 15)
            self.assertEqual(len(slots), 1, name)
            self.assertEqual(calls, [slots[0]] * 15, name)
        slots, calls = self.destinations(ir, "read", "make", "Chunk", [1, 2, 3])
        self.assertEqual(len(slots), 1)
        self.assertEqual(calls, [slots[0]] * 3)
        # Only the middle argument is a scalar read. Its slot can be reused
        # for the third argument while the first reference is still live.
        _, calls = self.destinations(ir, "overlap", "make", "Chunk", [1, 2, 3])
        self.assertNotEqual(calls[0], calls[1])
        self.assertEqual(calls[1], calls[2])
        for name in ("retained", "owned"):
            _, calls = self.destinations(ir, name, "hold", "Held", [1, 2, 3])
            self.assertEqual(len(set(calls)), 3, name)

    def check_trace(self, stderr, groups):
        # Groups are concurrent Held owners, dropped in reverse order. Ignore
        # unrelated executor resources, but reject unexpected runtime diagnostics.
        events, ids = [], []
        for line in stderr.splitlines():
            parts = line.split()
            self.assertIn(parts[0], ("crux.alloc", "crux.free", "crux.drop"), line)
            if parts[-1] == "main.Item":
                if parts[0] == "crux.alloc":
                    ids.append(parts[1])
                events.append((parts[0], parts[1]))
            elif parts[-1] == "main.Held":
                events.append((parts[0], None))
        self.assertEqual(len(ids), sum(groups))
        self.assertEqual(len(ids), len(set(ids)))
        expected = []
        for size in groups:
            expected.extend(("crux.alloc", i) for i in ids[:size])
            for i in reversed(ids[:size]):
                expected.extend([("crux.drop", None), ("crux.free", i)])
            ids = ids[size:]
        self.assertEqual(events, expected)

    def test_native(self):
        # retained, owned, 15 deferred calls, try success + defer, try error + defer.
        for case, source, groups in (("sync", SYNC, [3, 3] + [1] * 15 + [2, 1, 1, 1]),
                                     ("async", ASYNC, [2])):
            for opt in (0, 2):
                with self.subTest(case=case, opt=opt):
                    cwd = work / f"{case}-O{opt}"
                    cwd.mkdir()
                    src = cwd / "main.agni"
                    src.write_text(source, encoding="utf-8")
                    exe = cwd / ("app.exe" if os.name == "nt" else "app")
                    cache = cwd / "cache"
                    command = [compiler, "build", src, "-o", exe, "--cache-root", cache, "--no-daemon",
                               "-j", "1", "--trace-resources", f"--opt-level={opt}"]
                    if opt == 0:
                        command.append("--emit-llvm")
                    if args.sanitize:
                        command.append("--sanitize=" + args.sanitize)
                    print(json.dumps(list(map(str, command))), flush=True)
                    subprocess.run(command, cwd=cwd, env=env, check=True)
                    run = subprocess.run([exe], cwd=cwd, env=env, text=True, stderr=subprocess.PIPE)
                    (cwd / "trace.txt").write_text(run.stderr, encoding="utf-8")
                    self.assertEqual(run.returncode, 42, run.stderr)
                    self.check_trace(run.stderr, groups)
                    if opt == 0:
                        ir = "".join(p.read_text(encoding="utf-8") for p in cache.glob("cache/*/ir/*.ll"))
                        # The LLVM printer quotes symbols containing '$' in sanitizer builds.
                        ir = re.sub(r'@"(crux_fn_main\$[\w.$]+)"', r'@\1', ir)
                        if case == "sync":
                            self.check_sync(ir)
                        else:
                            # Async frames retain their previous statement-temporary path.
                            _, calls = self.destinations(ir, "sample$op.poll", "make", "Chunk", [1, 2, 5])
                            self.assertNotEqual(calls[0], calls[1])

    def test_temporary_cannot_escape(self):
        src = work / "escape.agni"
        src.write_text("module main;\n" + COMMON + """
fn escaped(seed: &i32): &i32 from seed { return &make(*seed).tag; }
fn main(): i32 { let n: i32 = 42; return *escaped(&n); }
""", encoding="utf-8")
        check = subprocess.run([compiler, "check", src, "--cache-root", work / "negative", "--no-daemon",
                                "-j", "1", "--format", "json"], cwd=work, env=env, stdout=subprocess.PIPE)
        (work / "escape.json").write_bytes(check.stdout)
        self.assertEqual(check.returncode, 1, check.stdout)
        diagnostic, = json.loads(check.stdout)["diagnostics"]
        self.assertEqual(diagnostic["code"], "E0204")
        self.assertIn("seed", diagnostic["message"])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("compiler", type=Path)
    parser.add_argument("work", type=Path, nargs="?")
    parser.add_argument("--sanitize", choices=("address", "thread"))
    args = parser.parse_args()
    compiler = args.compiler.resolve(strict=True)
    with ExitStack() as cleanup:
        if args.work is None:
            work = Path(cleanup.enter_context(tempfile.TemporaryDirectory(prefix="agni-aggregate-")))
        else:
            work = args.work.resolve()
            work.mkdir(parents=True)
        env = dict(os.environ, AGNI_HOME=str(work / "home"), AGNI_DAEMON="off",
                   AGNI_PARTITION_CACHE=str(work / "partitions"), AGNI_STD_CACHE=str(work / "std"))
        unittest.main(argv=[__file__], verbosity=2)
