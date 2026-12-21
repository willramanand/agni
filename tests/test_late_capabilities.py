"""Late generic instances must agree with the same types formed in signatures."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time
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
        self.env = dict(os.environ, AGNI_DAEMON="off", AGNI_STD_CACHE="off",
                        AGNI_INTERNAL_SINK_CHECK="", AGNI_INTERNAL_BORROW_SMALL="")
        self.env.pop("CRUX_DAEMON", None)

    def invoke(self, *args, **env):
        return subprocess.run([COMPILER, *args], cwd=self.root, env={**self.env, **env},
                              capture_output=True, text=True, timeout=120)

    def check(self, text, code=None, message="", *, workers=1, **env):
        path = self.root / "main.agni"
        path.write_bytes(text.encode("utf-8"))
        result = self.invoke("check", path, "--format", "json", "--diagnostics-version", "1.2",
                             "-j", str(workers), **env)
        self.assertEqual(result.returncode, int(code is not None), (text, result.stdout, result.stderr))
        report = json.loads(result.stdout)
        self.assertEqual(report["status"] == "success", code is None, report)
        errors = [d for d in report["diagnostics"] if d["severity"] == "error"]
        if code:
            self.assertTrue(errors, report)
            self.assertEqual({d["code"] for d in errors}, {code}, report)
            self.assertIn(message, errors[0]["message"])
        return errors

    def check_site(self, text, code, message, spelling, **options):
        errors = self.check(text, code, message, **options)
        self.assertEqual(len(errors), 1, errors)
        span = errors[0]["primary_span"]
        self.assertEqual(Path(span["file"]).resolve(), (self.root / "main.agni").resolve())
        self.assertEqual(text.encode()[span["start_byte"]:span["end_byte"]], spelling.encode())
        return errors[0]["message"]

    def test_recursive_copy_argument(self):
        guard = "struct Guard<X: Copy> { n: u8; }"
        # Guard is deliberately a phantom. A cycle through its argument
        # changes Copy without creating an infinite by-value layout.
        check = "let g: Guard<A<u8>>? = null;"
        control = source(A.replace("own B", "own A"), "", extra=guard, body=check)
        expected = self.check_site(control, "E0102", "owner", check)
        for signature in (False, True):
            for reverse in (False, True):
                field = "tag: Guard<A<T>>;"
                fields = [field, "next: own A<T>?;"]
                if reverse:
                    fields.reverse()
                a = "struct A<T> { " + " ".join(fields) + " v: T; }"
                text = source(a, "", signature=signature, extra=guard, body="")
                with self.subTest(signature=signature, reverse=reverse):
                    actual = self.check_site(text, "E0102", "owner", field,
                                             workers=3 if reverse else 1)
                    self.assertEqual(actual, expected)
                    self.check(text.replace("own A<T>?", "A<T>*"))
                    after = text.replace(guard + "\n", "") + "\n" + guard
                    self.check_site(after, "E0102", "owner", field)
                    self.check_site(text.replace(guard, "type Guard<X: Copy> = u8;"),
                                    "E0102", "owner", field)
        # The first failing parameter wins. A wrapper also reads the
        # unfinished record, even though the wrapper itself has no traits.
        pair = "struct Pair<X: Copy, Y: Copy> { n: u8; }"
        tag = "tag: Pair<A<T>?, A<T>>;"
        text = source(f"struct A<T> {{ {tag} next: own A<T>?; v:T; }}", "", extra=pair, body="")
        self.check_site(text, "E0102", "bound of 'X' in Pair", tag)
        self.check(source("struct A<T: Copy> { tag: Guard<T>; v: T; }", "", extra=guard, body=""))

    def test_recursive_copy_edit(self):
        daemon = dict(AGNI_DAEMON="1", AGNI_DAEMON_ID="copy-" + uuid.uuid4().hex)
        self.addCleanup(self.invoke, "--daemon-stop", **daemon)
        field = "tag: Guard<B<T>>;"
        text = source(A.replace("v: T;", field + " v: T;"),
                      extra="struct Guard<X: Copy> { n: u8; }", body="")
        # A second use of the same failed group must stay silent.
        text += "\nfn again() { let b: B<u8>? = null; }"
        self.check_site(text, "E0102", "owner", field, **daemon)
        self.check(text.replace("back: A<T>", "back: A<T>*"), **daemon)
        self.check_site(text, "E0102", "owner", field, **daemon)

    def test_recursive_copy_origin(self):
        field = "tag: Guard<A<T>>;"
        dep = self.root / "dep.agni"
        content = ("module dep;\nstruct Guard<X: Copy> { n: u8; }\n"
                   f"struct A<T> {{ {field} next: own A<T>?; v: T; }}\n"
                   "pub struct Holder<T> { a: A<T>?; }")
        dep.write_bytes(content.encode())
        for early in ("", "fn early(x: &dep::Holder<u8>) {}"):
            text = f"module main; import dep; {early} fn main() {{ let a: dep::Holder<u8>? = null; }}"
            errors = self.check(text, "E0102", "owner")
            self.assertEqual(len(errors), 1, errors)
            span = errors[0]["primary_span"]
            self.assertEqual(Path(span["file"]).resolve(), dep.resolve())
            self.assertEqual(content[span["start_byte"]:span["end_byte"]], field)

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

    def test_concrete_signature_arrays(self):
        for declaration, site in (
                ("struct Bag<T> { items: T[1]; }", "items: T[1];"),
                ("struct Bag<T> { items: T[1]?; }", "items: T[1]?;"),
                ("struct Bag<T> { items: (T[1], u8); }", "items: (T[1], u8);"),
                ("enum Bag<T> { full { items: T[1] }, empty }", "items")):
            with self.subTest(declaration=declaration):
                prefix = "module main; enum Err { bad } " + declaration
                bag = "Bag<Result<u8, Err>>"
                body = prefix + f" fn main() {{ let a: {bag}? = null; }}"
                early = prefix + f" fn early(a: &{bag}) {{}} fn main() {{}}"
                expected = self.check_site(body, "E0301", "array element", site)
                actual = self.check_site(early, "E0301", "array element", site, workers=3)
                self.assertEqual(actual, expected)
                self.check(early.replace("Result<u8, Err>", "u8"))
                self.check(early.replace("T[1]", "T*[1]"))

    def test_signature_array_behind_owner(self):
        # The element is a sibling with a provisional Result bit. Its
        # declaration can come before or after the recursive owner.
        a = "struct A<T> { next: own B<T>?; table: own Bag<T>?; v: T; }"
        site = "items: B<T>[1];"
        bag = f"struct Bag<T> {{ {site} }}"
        daemon = dict(AGNI_DAEMON="1", AGNI_DAEMON_ID="array-" + uuid.uuid4().hex)
        self.addCleanup(self.invoke, "--daemon-stop", **daemon)
        for order in ((a, B, bag), (bag, B, a)):
            prefix = "\n".join(("module main;", "enum Err { bad }", *order))
            for first in ("A", "B"):
                with self.subTest(order=order, first=first):
                    ty = f"{first}<Result<u8, Err>>"
                    text = prefix + f"\nfn early(x: &{ty}) {{}} fn main() {{ let a: {ty}? = null; }}"
                    self.check_site(text, "E0301", "array element", site, **daemon)
                    self.check(text.replace("back: A<T>", "back: A<T>*"), **daemon)
                    self.check_site(text, "E0301", "array element", site, **daemon)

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
                src = folder / "main.agni"
                src.write_text(text, encoding="utf-8")
                exe = folder / ("main.exe" if os.name == "nt" else "main")
                timing = folder / "time.json"
                result = self.invoke("build", src, "-o", exe, "--cache-root", folder / "cache",
                                     "--timings", timing, "-j", "2", *([] if i < 3 else ["--release"]),
                                     AGNI_STD_CACHE=str(self.root / "std"), AGNI_STD_SNAPSHOT="on",
                                     AGNI_INTERNAL_RECHECK_INSTANCES=str(int(i == 5)))
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                if i == 1:
                    counters = json.loads(timing.read_text(encoding="utf-8"))["counters"]
                    self.assertEqual(counters["std_snapshot_hit"], 1, counters)
                run = subprocess.run([exe], cwd=folder, text=True, capture_output=True, timeout=15)
                self.assertEqual((run.returncode, run.stdout.splitlines()), (0, ["dropped"]),
                                 run.stderr)

    def test_failed_group_and_retry(self):
        daemon = dict(AGNI_DAEMON="1", AGNI_DAEMON_ID="late-" + uuid.uuid4().hex)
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

    def test_std_snapshot_capability_parity(self):
        std_cache = self.root / "std-cap-cache"
        shared = """module main;
import std::memory;
import std::sync;
import std::cell;
import std::collection::array_list;
struct Packed { a: u32; b: u32; }
struct Padded { a: u8; b: u64; }
struct InnerPad<T> { tag: u8; val: T; }
struct OuterPad<T> { inner: InnerPad<T>; }
struct NullablePtr { p: u8*?; }
linear struct Tok { n: i32; }
fn need_share<T: Share>(v: &T) {}
fn need_transfer<T: Transfer>(v: T) {}
fn need_reload<T: ReloadSafe>(v: T) {}
fn need_plain<T: Plain>(v: T) {}
"""
        cases = [
            ("ok", shared + """fn main() {
    let p = Packed { a: 1, b: 2 };
    need_share(&p);
    need_transfer(p);
    need_reload(p);
    need_plain(p);
    need_plain(OuterPad<u8> { inner: InnerPad<u8> { tag: 1, val: 2 } });
    discard memory::zeroed<Packed>();
    discard memory::c_zeroed<NullablePtr>();
    let m: sync::Mutex<Packed> = sync::Mutex<Packed>.new(p);
    let c: cell::Cell<Packed> = cell::Cell<Packed>.new(p);
    discard c.get();
    let list = array_list::ArrayList<Packed>.new();
    need_share(&m);
    need_transfer(move m);
    need_share(&list);
    need_transfer(move list);
}""", None),
            ("fail-plain-nested-padded", shared + "fn main() { let o = OuterPad<u64> { inner: InnerPad<u64> { tag: 1, val: 2 } }; need_plain(o); }", "E0832"),
            ("fail-share-cell", shared + "fn main() { let c = cell::Cell<i32>.new(1); need_share(&c); }", "E0863"),
            ("fail-transfer-cell", shared + "fn main() { var v: u8 = 0; let c = cell::Cell<u8*>.new(&raw mut v); need_transfer(move c); }", "E0863"),
            ("fail-transfer-ptr-list", shared + """fn main() {
    var list = array_list::ArrayList<u8*>.new();
    need_transfer(move list);
}""", "E0863"),
            ("fail-reload-ptr", shared + "fn main() { let x: u8*? = null; need_reload(x); }", "E0864"),
            ("fail-plain-padded", shared + "fn main() { let p = Padded { a: 1, b: 2 }; need_plain(p); }", "E0832"),
            ("fail-zero-bool", shared + "fn main() { discard memory::zeroed<bool>(); }", "E0832"),
            ("fail-linear-cell", shared + "fn main() { let c = cell::Cell<Tok>.new(Tok { n: 1 }); }", "E0126"),
        ]
        for label, text, expected in cases:
            with self.subTest(case=label):
                src = self.root / f"{label}.agni"
                src.write_text(text, encoding="utf-8")
                t_clean = self.root / f"{label}.clean.json"
                t_warm = self.root / f"{label}.warm.json"
                # `build` (full stdlib) populates `std.agnimod` under L5.3 and verifies snapshot hits;
                # `check` also verifies parity across clean and cached runs.
                clean = self.invoke("check", src, "--format", "json", "--diagnostics-version", "1.2",
                                    "--timings", t_clean, "-j", "2", AGNI_STD_SNAPSHOT="off")
                pop_exe = self.root / f"{label}.warm{'.exe' if os.name == 'nt' else ''}"
                self.invoke("build", src, "-o", pop_exe, "--format", "json", "--diagnostics-version", "1.2",
                            "--cache-root", self.root / f"c-pop-{label}", "-j", "2",
                            AGNI_STD_CACHE=str(std_cache), AGNI_STD_SNAPSHOT="on")
                warm = self.invoke("build", src, "-o", pop_exe, "--format", "json", "--diagnostics-version", "1.2",
                                   "--cache-root", self.root / f"c-warm-{label}", "--timings", t_warm, "-j", "2",
                                   AGNI_STD_CACHE=str(std_cache), AGNI_STD_SNAPSHOT="on")
                self.assertEqual(clean.returncode, int(expected is not None), clean.stdout + clean.stderr)
                self.assertEqual(warm.returncode, clean.returncode, warm.stdout + warm.stderr)
                clean_rep = json.loads(clean.stdout)
                warm_rep = json.loads(warm.stdout)
                clean_codes = [d["code"] for d in clean_rep["diagnostics"] if d["severity"] == "error"]
                warm_codes = [d["code"] for d in warm_rep["diagnostics"] if d["severity"] == "error"]
                self.assertEqual(clean_codes, warm_codes)
                if expected:
                    self.assertIn(expected, warm_codes, warm_rep)
                else:
                    warm_counters = json.loads(t_warm.read_text(encoding="utf-8"))["counters"]
                    self.assertEqual(warm_counters["std_snapshot_hit"], 1, warm_counters)

        # Corrupted snapshot bytes must fail verification and fall back cleanly.
        snaps = list(std_cache.rglob("*.agnimod"))
        self.assertTrue(snaps, list(std_cache.rglob("*")))
        for snap in snaps:
            raw = bytearray(snap.read_bytes())
            self.assertGreater(len(raw), 64)
            raw[-17] ^= 0xFF
            snap.write_bytes(bytes(raw))
        t_corrupt = self.root / "corrupt.json"
        rebuilt = self.invoke("build", self.root / "ok.agni", "-o", self.root / ("ok.corrupt" + (".exe" if os.name == "nt" else "")),
                              "--cache-root", self.root / "c-corrupt",
                              "--format", "json", "--diagnostics-version", "1.2", "--timings", t_corrupt, "-j", "2",
                              AGNI_STD_CACHE=str(std_cache), AGNI_STD_SNAPSHOT="on")
        self.assertEqual(rebuilt.returncode, 0, rebuilt.stdout + rebuilt.stderr)
        corrupt_counters = json.loads(t_corrupt.read_text(encoding="utf-8"))["counters"]
        self.assertEqual(corrupt_counters["std_snapshot_hit"], 0, corrupt_counters)

    def test_p06_linear_scaling(self):
        std_cache = self.root / "std-p06-cache"
        env = dict(AGNI_STD_CACHE=str(std_cache), AGNI_STD_SNAPSHOT="on")
        def make_p06(depth, late=False):
            lines = ["module main;", "struct S0 { v: u64; }"]
            for i in range(1, depth + 1):
                lines.append(f"struct S{i} {{ a: (own S{i-1})?; b: (own S{i-1})?; }}")
            lines.append("fn need<T: Share>(v: &T) {} fn main() {}")
            if late:
                lines.append(f"enum E {{ link {{ child: (own E)?, graph: S{depth} }}, bad {{ ptr: u8* }} }}")
                lines.append("fn probe(e: &E) { need(e); }")
            else:
                lines.append(f"fn probe(s: &S{depth}) {{ need(s); }}")
            return "\n".join(lines) + "\n"

        warm_src = self.root / "p06_warm.agni"
        warm_src.write_text(make_p06(8), encoding="utf-8")
        self.assertEqual(self.invoke("check", warm_src, **env).returncode, 0)

        for depth in (8, 16, 24):
            src = self.root / f"p06_{depth}.agni"
            src.write_text(make_p06(depth), encoding="utf-8")
            best = float("inf")
            for _ in range(3):
                t0 = time.perf_counter()
                res = self.invoke("check", src, **env)
                dt = time.perf_counter() - t0
                self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
                best = min(best, dt)
            if depth == 24:
                # Report a slow run without skipping the late diagnostic below.
                with self.subTest(depth=depth):
                    self.assertLess(best, 0.3, f"p06 depth 24 took {best:.3f}s (>= 0.3s)")

        late_src = self.root / "p06_24_late.agni"
        late_src.write_text(make_p06(24, late=True), encoding="utf-8")
        self.check(make_p06(24, late=True), "E0863", "E.bad.ptr", **env)


if __name__ == "__main__":
    COMPILER = Path(sys.argv.pop(1)).resolve(strict=True)
    unittest.main()
