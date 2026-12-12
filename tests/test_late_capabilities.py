"""Late generic instances must agree with the same types formed in signatures."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
import uuid


A = "struct A<T> { next: own B<T>?; v: T; }"
B = "struct B<T> { back: A<T>; }"
NEED = "fn need<T: Copy>() {}"
DROP = 'drop fn A(self: &mut Self) { discard io::println("dropped"); }'


def source(a=A, b=B, *, first="A", signature=False, reverse=False, extra="", body="need<B<u8>>();"):
    early = f"fn early(x: &{first}<u8>) {{}}" if signature else ""
    start = f"let start: {first}<u8>? = null;"
    declarations = [b, a] if reverse else [a, b]
    return "\n".join(["module main;", extra, *declarations, early, NEED,
                      f"fn main() {{ {start} {body} }}"])


class LateCapabilities(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="late-caps-")
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)
        self.env = dict(os.environ, CLYNX_DAEMON="off", CLYNX_STD_CACHE="off",
                        CRUX_INTERNAL_SINK_CHECK="", CRUX_INTERNAL_BORROW_SMALL="")
        self.env.pop("CRUX_DAEMON", None)

    def invoke(self, *args, **env):
        return subprocess.run([COMPILER, *args], cwd=self.root, env={**self.env, **env},
                              capture_output=True, text=True, timeout=120)

    def check(self, text, code=None, message="", **env):
        path = self.root / "main.cx"
        path.write_text(text, encoding="utf-8")
        result = self.invoke("check", path, "--format", "json", "--diagnostics-version", "1.2",
                             "-j", "1", **env)
        self.assertEqual(result.returncode, int(code is not None), (text, result.stdout, result.stderr))
        report = json.loads(result.stdout)
        self.assertEqual(report["status"] == "success", code is None, report)
        errors = [d for d in report["diagnostics"] if d["severity"] == "error"]
        if code:
            self.assertTrue(errors, report)
            self.assertEqual({d["code"] for d in errors}, {code}, report)
            self.assertIn(message, errors[0]["message"])
        return errors

    def test_copy(self):
        shapes = [(A, B),
                  (A, "enum B<T> { item { back: A<T> }, empty }"),
                  (A, "struct B<T> { back: (A<T>, u8); }"),
                  ("enum A<T> { link { next: own B<T>?, v: T }, empty }", B)]
        for a, b in shapes:
            for reverse in (False, True):
                for first in ("A", "B"):
                    with self.subTest(a=a, b=b, reverse=reverse, first=first):
                        text = dict(first=first, reverse=reverse)
                        early = self.check(source(a, b, **text, signature=True), "E0102", "Copy")
                        late = self.check(source(a, b, **text), "E0102", "Copy")
                        self.assertEqual(late[0]["message"], early[0]["message"])
        # A raw pointer back to A leaves B copyable.
        for first in ("A", "B"):
            self.check(source(b="struct B<T> { back: A<T>*; }", first=first))

    def test_late_obligations(self):
        for signature in (False, True):
            with self.subTest(signature=signature):
                linear = A.replace("v: T;", "v: T; token: Token;")
                extra = "linear struct Token { n: u8; } struct Box<X> { value: X; }"
                self.check(source(linear, extra=extra, signature=signature,
                                  body="let x: Box<B<u8>>? = null;"), "E0126", "linear")
                result = A.replace("v: T;", "v: T; answer: Result<i32, Err>;")
                self.check(source(result, extra="enum Err { bad }", signature=signature,
                                  body="let a: B<u8>[1]? = null;"), "E0301", "array element")

    def test_nested_argument_cannot_publish_provisional_facts(self):
        # Checking whether Box admits its argument asks for B's linear
        # bit. The cached record also carries B's still-incomplete Result
        # bit. A later array check must see the settled value.
        for arg in ("B<T>", "B<T>?"):
            extra = "enum Err { bad } struct Box<X> { value: X; }"
            a = A.replace("v: T;", f"later: own Box<{arg}>?; v: T; answer: Result<i32, Err>;")
            element = arg.replace("T", "u8")
            for signature in (False, True):
                with self.subTest(arg=arg, signature=signature):
                    self.check(source(a, extra=extra, signature=signature,
                                      body=f"let a: ({element})[1]? = null;"), "E0301", "array element")

    def test_drop(self):
        # Each project is new. Only the std snapshot is shared. A template
        # first instantiated in a generic body also reaches substitution.
        direct = "let x = B<u8> { back: A<u8> { v: 3, next: null } };"
        extra = "import std::io;\n" + DROP
        generic = "\n".join(["module main;", "import std::io;", A, B, DROP,
                             "fn make<U>(v: U) { let a: A<U>? = null;",
                             "let b = B<U> { back: A<U> { v: move v, next: null } }; }",
                             "fn main() { make(3); }"])
        cases = [source(signature=True, extra=extra, body=direct),
                 source(extra=extra, body=direct),
                 source(first="B", reverse=True, extra=extra, body=direct),
                 source(reverse=True, extra=extra, body=direct), generic, generic]
        for i, text in enumerate(cases):
            with self.subTest(case=i):
                folder = self.root / str(i)
                folder.mkdir()
                src = folder / "main.cx"
                src.write_text(text, encoding="utf-8")
                exe = folder / ("main.exe" if os.name == "nt" else "main")
                timing = folder / "time.json"
                result = self.invoke("build", src, "-o", exe, "--cache-root", folder / "cache",
                                     "--timings", timing, "-j", "2", *([] if i < 3 else ["--release"]),
                                     CLYNX_STD_CACHE=str(self.root / "std"), CLYNX_STD_SNAPSHOT="on",
                                     CRUX_INTERNAL_RECHECK_INSTANCES=str(int(i == 5)))
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                if i == 1:
                    counters = json.loads(timing.read_text(encoding="utf-8"))["counters"]
                    self.assertEqual(counters["std_snapshot_hit"], 1, counters)
                run = subprocess.run([exe], cwd=folder, text=True, capture_output=True, timeout=15)
                self.assertEqual((run.returncode, run.stdout.splitlines()), (0, ["dropped"]),
                                 run.stderr)

    def test_failed_group_and_retry(self):
        daemon = dict(CLYNX_DAEMON="1", CLYNX_DAEMON_ID="late-" + uuid.uuid4().hex)
        self.addCleanup(self.invoke, "--daemon-stop", **daemon)
        bad = source(A.replace("own B<T>?", "B<T>"), body="let again: B<u8>? = null;")
        self.check(bad, "E0102", "recursive by-value", **daemon)
        # The array is spelled while A's fields are resolving. B needs A's
        # final Result bit before the queued storage check. One failure
        # poisons the whole group, including the repeated B use.
        array = """module main;
enum Err { bad }
struct A<T> { next: own B<T>?; table: own Bag<T>?; v: T; }
struct B<T> { back: A<T>; }
struct Bag<T> { items: B<T>[1]; }
fn main() {
    let start: A<Result<u8, Err>>? = null;
    let again: B<Result<u8, Err>>? = null;
    let unrelated: A<i32>? = null;
}"""
        errors = self.check(array, "E0301", "array element", **daemon)
        self.assertEqual(len(errors), 1, errors)
        self.check("module main; fn main() {}", **daemon)
        self.check(array.replace("Result<u8, Err>", "u8"), **daemon)
        self.check(array, "E0301", "array element", **daemon)
        self.check(source(body="let again: B<u8>? = null;"), **daemon)
        self.check(source(), "E0102", "Copy", **daemon)
        self.check(source(b="struct B<T> { back: A<T>*; }"), **daemon)
        status = self.invoke("--daemon-status", "--format", "json", **daemon)
        self.assertGreaterEqual(json.loads(status.stdout)["requests_served"], 8)


if __name__ == "__main__":
    COMPILER = Path(sys.argv.pop(1)).resolve(strict=True)
    unittest.main()
