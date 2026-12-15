"""Compare complete compiler reports across direct, cached, resident and project commands."""
import argparse
import copy
import hashlib
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import uuid

TESTS = Path(__file__).resolve().parent
sys.path.insert(0, str(TESTS))
from compiler_pair import daemon_environment
from diagnostic_parity_cases import CASES, LIMIT_EVIDENCE, RESTORE
from host_timing import SCALE
from schema_check import validate
from test_diagnostic_registry import declared_rules
import test_diagnostics_a7 as a7

ROOT = TESTS.parent
SCHEMAS = {"1.2": a7.SCHEMA,
           "1.1": json.loads((ROOT / "docs/diagnostics.schema.json").read_text(encoding="utf-8"))}
ORIGINAL = json.loads((a7.CASES / "expected.json").read_text(encoding="utf-8"))
TABLE = {"E0202", "E0203", "E0204", "E0205", "E0207", "E0208", "E0209", "E0302", "E0863", "E0902"}
SPLITS = {"E0100", "E0213", "E0901"}  # E0212 retired in L-OWN.7 union inference.
EARLIER_REJECTIONS = {
    "borrow.exclusive-from-shared", "storage.borrowed-layout", "borrow.move-restore", "borrow.place-origin",
    "async.task-group",           # tasks keyword unreserved in L7.12 (0 emitters in src).
    "borrow.deferred-temporary",  # L7.7 lazy defer (registering_defer is permanently null).
    "borrow.deferred-loan",       # L7.7 lazy defer.
    "borrow.deferred-result",     # L7.7 lazy defer.
    "borrow.temporary-field",     # L-OWN.4b D2.6 materializes Member rvalue base with is_place=true.
    "linear.projection",          # L-OWN.4b D2.6 materializes Member rvalue base with is_place=true.
}

# Supplement A7 with paths that cannot be reached by the frozen examples.
# Each entry gives the source after the module header, code, kind and rule.
EXTRA = {
    "exclusive": ("fn main(){var x=1;let r=&mut x;x=2;discard r;}",
                  "E0202", "proven", "borrow.access-while-exclusive"),
    "possible": ("fn f(c:bool){var x=1;var y=2;var r=&y;if(c){r=&x;}x=3;discard r;} fn main(){}",
                 "E0202", "conservative", "borrow.possible-conflict"),
    "field": ("struct Item{x:i32;} struct Pair{a:own Item;b:own Item;} fn take(v:own Item){} "
              "fn f(c:bool,p:Pair){if(c){take(move p.a);}take(move p.a);} fn main(){}",
              "E0203", "conservative", "move.field-incoming-path"),
    "syntax": ("fn f(a:&i32):&i32 from a.x,a{return a;} fn main(){}",
               "E0204", "proven", "borrow.mixed-source-path"),
    "return": ("fn f(a:&i32,b:&i32):&i32 from a{return b;} fn main(){}",
               "E0204", "proven", "borrow.return-input"),
    "escape": ("fn f(){let y=1;var r=&y;{let x=2;r=&x;}let z=*r;} fn main(){}",
               "E0204", "proven", "borrow.storage-escape"),
    "joined": ("fn f(c:bool,a:&i32,b:&i32):&i32 from a{var v=a;if(c){v=b;}if(c){return a;}return v;} fn main(){}",
               "E0204", "conservative", "borrow.possible-return-source"),
    "move": ("struct Item{x:i32;} fn take(v:own Item){} fn main(){let v=new Item{x:1}; /* 😀 */ take(v);}",
             "E0205", "proven", "move.consuming-argument"),
    "storage": ("ref struct V{p:&i32;} struct S{v:V;} fn main(){}",
                "E0207", "proven", "storage.nested-ref-struct"),
    "self": ("ref struct V{p:&V;} fn main(){}", "E0207", "proven", "storage.self-reference"),
    "overwrite": ("linear struct Ticket{id:u32;} fn put(t:&mut Ticket){*t=Ticket{id:1};} fn main(){}",
                  "E0208", "proven", "linear.indirect-overwrite"),
    "pending": ("linear struct Ticket{id:u32;} fn lose(t:Ticket?){} fn main(){}",
                "E0208", "conservative", "linear.possible-pending"),
    "generator": ("import std::iter; gen fn f():i32{let n=2;let r=&n;yield 1;let q=*r;yield q;} fn main(){}",
                  "E0209", "conservative", "borrow.frame-suspension"),
    "rollback": ("import std::task; linear struct Ticket{id:u32;} fn Ticket.finish(self:Ticket){} "
                 "async fn f(t:Ticket){(move t).finish();} fn main(){}",
                 "E0208", "conservative", "linear.rollback"),
    "share": ("struct Bad{ptr:u8*;} fn need<T:Share>(x:&T){} fn test(x:&Bad){need(x);} fn main(){}",
              "E0863", "proven", "marker.share-bound"),
    "invariant": ("struct P impl unsafe Transfer{p:u8*;} fn main(){}",
                  "E0863", "proven", "marker.missing-invariant"),
    "assertion": ("struct P impl Share{a:i32;} fn main(){}", "E0863", "proven", "marker.inferred"),
    "generic": ("struct Box1<T>{v:T;} fn main():i32{let x=3;let b=Box1<&i32>{v:&x};return *b.v;}",
                "E0213", "proven", "generic.borrowed-type"),
    "try": ("enum E{bad} fn parse():i32 fails E{return err(E.bad);} fn main(){let v=try parse();}",
            "E0302", "proven", "try.no-failure-contract"),
    "limit": ("fn f(flag:bool){var x=1;var y=2;var v=&mut y;while(flag){let w=&mut x;*v=3;v=move w;}} fn main(){}",
              "E0902", "conservative", "borrow.reborrow-identity"),
    "match": ("enum Err{bad} fn work():i32 fails Err{return ok(1);}\r\n"
              "fn run(b:i32):i32 fails Err{ /* 😀 */ match b {0 => work(), _ => work(),} return ok(0);}"
              "\r\nfn main(){}\r\n", "E0301", "proven", "result.unhandled-match"),
    "lint": ("fn same(x:i32):i32{return x as i32;} fn main():i32{return same(0);}",
             "W0921", None, None),
}
assert not CASES.keys() & (ORIGINAL.keys() | EXTRA.keys())
EXTRA.update({name: (case.body, case.code, case.kind, case.rule) for name, case in CASES.items()})

# The outer list is a choice. The edits inside each choice must stay together.
REVIEWED = {
    "match": [["try ", ";"], ["discard ", ";"]],
    "statement": [["try "], ["discard "]],
    "move": [["move "]],
    "variant": [[" ok(", ")"], [" err(", ")"]],
    "conversion": [[" as i32"]],
    "borrow": [["&"]],
}


def examples_by_rule():
    examples = {}
    for case, records in ORIGINAL.items():
        for d in records:
            examples.setdefault((d["code"], d["kind"], d["rule"]), []).append(case)
    for case, (_, code, kind, rule) in EXTRA.items():
        if rule:
            examples.setdefault((code, kind, rule), []).append(case)
    assert examples.keys() <= {(code, kind, rule) for _, code, kind, rule in declared_rules()}, examples
    return examples


def inventory(examples):
    # Report examples separately from producer references. Finding a reference
    # in the source does not establish that an example executed that branch.
    references = {}
    for filename in ("async_transform.cpp", "borrow_results.hpp", "borrowing.cpp", "checker.cpp",
                     "codegen/instances.cpp", "diagnostic_rules.hpp", "modules.cpp", "parser.cpp"):
        lines = (ROOT / "src" / filename).read_text(encoding="utf-8").splitlines()
        for number, line in enumerate(lines, 1):
            # require_unsafe lives beside the rule declarations. Only count
            # arguments to fail here, never the declaration or its renderer.
            pattern = (r"\bfail\(source, (\w+)," if filename == "diagnostic_rules.hpp"
                       else r"diagnostic_rules::(\w+)")
            for symbol in re.findall(pattern, line):
                references.setdefault(symbol, []).append(f"{filename}:{number}")
    rules = declared_rules()
    for symbol, code, kind, rule in sorted(rules, key=lambda row: row[1:]):
        cases = examples.get((code, kind, rule), ["GAP"])
        print(code, kind, rule, ",".join(cases), *references.get(symbol, ["no direct reference"]))
    print(f"{len(examples)} of {len(rules)} distinct rules have cross-path examples.")
    for label, codes in (("Acceptance table", TABLE), ("Split codes", SPLITS),
                         ("Other checks", {code for _, code, _, _ in rules} - TABLE - SPLITS)):
        selected = [(code, kind, rule) for _, code, kind, rule in rules if code in codes]
        print(f"{label}: {sum(item in examples for item in selected)} of {len(selected)} rules.")


def fixture(folder, name):
    src = folder / "src"
    if name in ORIGINAL:
        case, = a7.CASES.glob(name + "_*")
        if case.is_dir():
            shutil.copytree(case, src)
            return src / "main.agni"
        src.mkdir(parents=True)
        return Path(shutil.copyfile(case, src / case.name))
    src.mkdir(parents=True)
    if name in CASES and CASES[name].library:
        (src / "lib.agni").write_bytes(("module lib; " + CASES[name].library).encode())
    source = src / "main.agni"
    source.write_bytes(("module main; " + EXTRA[name][0]).encode())
    return source


def compare(expected, actual, label):
    # All paths run on the same absolute files. Do not normalize filenames,
    # message text, order or any field of an edit or an origin.
    assert actual == expected, (label, expected, actual)


def reject_change(report, mutate):
    changed = copy.deepcopy(report)
    mutate(changed["diagnostics"][0])
    validate(changed, SCHEMAS["1.2"])
    try:
        compare(report, changed, "negative control")
    except AssertionError:
        return
    raise AssertionError("accepted a changed record")


def repair(source, fix):
    original = source.read_bytes()
    result = original
    previous = len(original) + 1
    for edit in sorted(fix["edits"], key=lambda e: e["start_byte"], reverse=True):
        assert Path(edit["file"]) == source, edit
        assert edit["original_sha256"] == hashlib.sha256(original).hexdigest(), edit
        start, end = edit["start_byte"], edit["end_byte"]
        assert 0 <= start <= end <= len(original) and start < previous and end <= previous, edit
        original[:start].decode()
        original[:end].decode()
        result = result[:start] + edit["replacement"].encode() + result[end:]
        previous = start
    return result


class Runner:
    def __init__(self, root, compiler, tool):
        self.root, self.compiler, self.tool = root, compiler, tool
        self.env = daemon_environment("parity-" + uuid.uuid4().hex)
        self.env.update(AGNI_DAEMON="off", AGNI_DAEMON_IDLE_SECS="300",
                        AGNI_STD_CACHE=str(root / "std"))
        self.requests = 0

    def invoke(self, *args, success=True):
        # The resident process inherits the initial directory. On Windows it
        # may still be releasing that directory when the stop reply arrives.
        run = subprocess.run(args, cwd=self.compiler.parent, env=self.env, capture_output=True, timeout=120 * SCALE)
        assert run.returncode == (0 if success else 1), (args, run.returncode, run.stdout, run.stderr)
        return json.loads(run.stdout)

    def daemon_status(self, running):
        status = self.invoke(self.compiler, "--daemon-status", "--format", "json", success=running)
        assert status["status"] == ("running" if running else "stopped"), status
        if running:
            assert status["requests_served"] == self.requests, (self.requests, status)

    def manifest(self, source):
        self.source = source
        self.folder = source.parent.parent
        manifest = self.folder / "agni.toml"
        manifest.write_text('[package]\nname = "parity"\nversion = "0.1.0"\n'
                            f'entry = "src/{source.name}"\n', encoding="utf-8")
        self.offline = ["--manifest-path", manifest, "--offline"]

    def report(self, mode, cmd, version, status, lint=False, timing=None):
        resident = mode in ("resident", "project-resident")
        project = mode.startswith("project")
        if project:
            args = [self.tool, cmd, *self.offline]
        else:
            args = [self.compiler, cmd, self.source, "--module-root", self.source.parent,
                    "--cache-root", self.folder / mode]
            if mode == "direct":
                args.append("--no-incremental")
            if cmd == "build":
                args.extend(["-o", self.folder / (mode + ".exe")])
        args.extend(["--daemon" if resident else "--no-daemon", "--format", "json", "-j", "2"])
        if version:
            args.extend(["--diagnostics-version", version])
        if lint:
            args.append("--lint")
        if timing:
            args.extend(["--timings", timing])
        report = self.invoke(*args, success=status == "success")
        if project:
            assert report["schema_version"] == "1.0", report
            report = json.loads(report["compiler_report_json"])
        if resident:
            self.requests += 1
        validate(report, SCHEMAS[version or "1.1"])
        assert report["command"] == cmd and report["status"] == status, report
        assert report["schema_version"] == (version or "1.1"), report
        return report

    def matrix(self, name, status, lint=False):
        checks = {}
        for cmd in (["check"] if lint else ["check", "build"]):
            for version in ("1.2", None):
                reference = self.report("direct", cmd, version, status, lint)
                if cmd == "check":
                    checks[version] = reference
                else:
                    compare(checks[version]["diagnostics"], reference["diagnostics"], (name, version))
                for mode in ("private", "private", "resident", "project", "project-resident"):
                    selected = "1.1" if version is None and mode == "project" else version
                    current = self.report(mode, cmd, selected, status, lint)
                    compare(reference, current, (name, cmd, version, mode))
        self.daemon_status(True)
        return checks["1.2"]

    def verify_fixes(self, name, report):
        source = self.source
        original = source.read_bytes()
        diagnostic = report["diagnostics"][0]
        if name == "match":
            reject_change(report, lambda d: d["fixes"][0]["edits"][1].update(replacement=","))
            reject_change(report, lambda d: d["fixes"][0]["edits"].pop())
        lint = name == "lint"
        fixes = diagnostic["fixes"]
        if name in REVIEWED:
            assert [[e["replacement"] for e in f["edits"]] for f in fixes] == REVIEWED[name], fixes
        elif name in CASES and CASES[name].code == "E0205":
            assert not fixes, diagnostic
        else:
            assert len(fixes) == 1, fixes
            assert len(fixes[0]["edits"]) == 1, fixes
        if name == "move":
            # The same edit coordinates on the same path can belong to a new revision.
            try:
                source.write_bytes(original.replace(b"x:1", b"x:2"))
                changed, = self.report("resident", "check", "1.2", "error")["diagnostics"]
                assert changed["rule"] == diagnostic["rule"], changed
                new_fix, = changed["fixes"]
                assert new_fix["edits"][0]["original_sha256"] != fixes[0]["edits"][0]["original_sha256"]
                repair(source, new_fix)
                try:
                    repair(source, fixes[0])
                except AssertionError:
                    pass
                else:
                    raise AssertionError("accepted a stale edit after a same-size change")
            finally:
                source.write_bytes(original)
        if not lint:
            for flags in (["--dry-run"], []):
                refused = self.invoke(self.tool, "fix", *self.offline, *flags, "--format", "json", success=False)
                assert "PKG0010" in [d["code"] for d in refused["diagnostics"]], refused
                failures = json.loads(refused["compiler_report_json"])["diagnostics"]
                assert diagnostic["code"] in [d["code"] for d in failures], failures
                assert source.read_bytes() == original
        for fix in fixes:
            assert fix["applicability"] == ("machine_applicable" if lint else "requires_review"), fix
            replacement = repair(source, fix)
            try:
                if lint:
                    self.invoke(self.tool, "fix", *self.offline, "--dry-run", "--format", "json")
                    assert source.read_bytes() == original
                    self.invoke(self.tool, "fix", *self.offline, "--format", "json")
                    assert source.read_bytes() == replacement
                else:
                    source.write_bytes(replacement)
                result = self.report("resident", "check", "1.2", "success", lint)
                assert result["diagnostics"] == [], result
            finally:
                source.write_bytes(original)

    def case(self, name):
        source = fixture(self.root / name, name)
        self.manifest(source)
        status = "success" if name == "lint" else "error"
        if name in ("p12", "p13", "p18") or (name in EXTRA and EXTRA[name][1] == "E0902"):
            status = "unsupported"
        report = self.matrix(name, status, name == "lint")
        diagnostics = report["diagnostics"]
        if name in ORIGINAL:
            assert len(diagnostics) == len(ORIGINAL[name]), report
            for diagnostic, expected in zip(diagnostics, ORIGINAL[name]):
                a7.verify(diagnostic, expected, source)
        else:
            d, = diagnostics
            assert (d["code"], d.get("kind"), d.get("rule")) == EXTRA[name][1:], d
        if name == "generator":
            assert diagnostics[0]["attempted"]["operation"] == "yield", report
        if name == "syntax":
            assert report["checks"]["syntax"] == "failed", report
        if name == "p06":
            reject_change(report, lambda d: d["origin"][1].update(role="loan"))
        withheld = name in CASES and CASES[name].code == "E0205"
        if withheld:
            d, = diagnostics
            expected = "p.a" if name == "move-import" else "x"
            assert d["attempted"] == {"operation": "pass-by-value", "place": expected}, d
            assert a7.location(d["primary_span"], source.parent)[2] == expected, d
            origin, = d["origin"]
            contract = "lib.agni" if name == "move-import" else "main.agni"
            assert origin["role"] == "contract", d
            assert a7.location(origin["span"], source.parent) == (contract, 1, "v"), d
        if withheld or name in REVIEWED or name in ("p14", "lint"):
            self.verify_fixes(name, report)
        if name in CASES:
            if name not in REVIEWED:
                assert not diagnostics[0]["fixes"], report
            if CASES[name].code == "E0902":
                d, = diagnostics
                origin, = d["origin"]
                primary, role, evidence = LIMIT_EVIDENCE[name]
                assert a7.location(d["primary_span"], source.parent)[2] == primary, d
                assert origin["role"] == role and a7.location(origin["span"], source.parent)[2] == evidence, d
                assert {"message": origin["message"], "span": origin["span"]} in d["related"], d
            original = source.read_bytes()
            try:
                source.write_bytes(("module main; " + CASES[name].control()).encode())
                direct = self.report("direct", "check", "1.2", "success")
                assert not direct["diagnostics"], direct
                compare(direct, self.report("resident", "check", "1.2", "success"), (name, "control"))
            finally:
                source.write_bytes(original)
        print(name, *[d["code"] for d in diagnostics], flush=True)

    def edit_dependency(self):
        src = self.root / "edited" / "src"
        src.mkdir(parents=True)
        main = src / "main.agni"
        main.write_bytes(b"module main; import lib; fn main():i32{return lib::value();}")
        self.manifest(main)
        lib = src / "lib.agni"
        good = b"module lib; pub fn value():i32{var x=1;let r=&x;discard r;x=2;return x;}"
        bad = good.replace(b"discard r;x=2;", b"x=2;discard r;")
        lib.write_bytes(good)
        timing = self.folder / "timings.json"
        for version, hit in (("1.2", False), ("1.1", True)):
            self.report("private", "build", version, "success", timing=timing)
            assert json.loads(timing.read_bytes())["cache_hit"] is hit
            self.report("resident", "check", version, "success")
            self.report("project-resident", "check", version, "success")
        lib.write_bytes(bad)
        record, = self.matrix("edited", "error")["diagnostics"]
        assert record["rule"] == "borrow.exclusive-while-shared" and Path(record["primary_span"]["file"]) == lib
        lib.write_bytes(good)
        for mode in ("private", "resident", "project-resident"):
            assert not self.report(mode, "check", "1.2", "success")["diagnostics"]
        self.daemon_status(True)
        print("dependency edit and restore", flush=True)

    def earlier_rejections(self, selected):
        # These programs fail before the intended check. Keep the earlier
        # verdict visible without counting it as evidence for the later rule.
        for target, body, change, code, status, phase in (
            ("E0202", "fn f(x:&i32){let y=&mut *x;} fn main(){}", ("&mut *x", "&*x"),
             "E0104", "error", "types"),
            ("E0207", "c ref struct V{p:&i32;} fn main(){}", ("c ref", "ref"),
             "E0901", "unsupported", "syntax"),
            ("E0902", RESTORE, ("take(move p.rest,move p.rest)", "move p.rest"),
             "E0201", "error", "ownership"),
            ("E0902", "fn main(){let x=1;let p=&(x+1);let y=*p;}", ("let p=&(x+1);", "let t=x+1;let p=&t;"),
             "E0204", "error", "ownership"),
        ):
            if selected and target not in selected:
                continue
            src = self.root / ("guard-" + target + "-" + code) / "src"
            src.mkdir(parents=True)
            self.manifest(src / "main.agni")
            self.source.write_bytes(("module main; " + body).encode())
            report = self.report("direct", "check", "1.2", status)
            diagnostic, = report["diagnostics"]
            assert diagnostic["code"] == code and report["checks"][phase] in ("failed", "unsupported"), report
            if code == "E0204":
                assert diagnostic["rule"] == "borrow.temporary-receiver", report
            if phase != "ownership":
                assert report["checks"]["ownership"] == "not_run", report
            self.source.write_bytes(("module main; " + body.replace(*change)).encode())
            assert not self.report("direct", "check", "1.2", "success")["diagnostics"]


def main():
    if not __debug__:
        raise SystemExit("Diagnostic parity requires Python assertions")
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("compiler", type=Path, nargs="?")
    parser.add_argument("tool", type=Path, nargs="?")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--inventory", action="store_true", help="list rule coverage and producer references only")
    mode.add_argument("--full", action="store_true", help="include every original A7 case and all extra examples")
    mode.add_argument("--code", action="append", help="select a code and its controls, repeat for more codes")
    args = parser.parse_args()
    examples = examples_by_rule()
    if args.inventory:
        inventory(examples)
        return
    if not args.compiler or not args.tool:
        parser.error("pass the compiler and project driver together")
    if args.full:
        missing = {rule for _, code, kind, rule in declared_rules()
                   if code in TABLE | SPLITS and (code, kind, rule) not in examples}
        assert missing == EARLIER_REJECTIONS, ("update coverage and recheck earlier rejections", missing)
    names = [*ORIGINAL, *EXTRA] if args.full else ["p06", "match", "lint"]
    if args.code:
        by_code = {code: set() for code in args.code}
        for (code, _, _), cases in examples.items():
            if code in by_code:
                by_code[code].update(cases)
        if "W0921" in by_code:
            by_code["W0921"].add("lint")
        for code, cases in by_code.items():
            if not cases:
                parser.error(f"no examples for {code}")
        names = sorted(set.union(*by_code.values()))
    with tempfile.TemporaryDirectory(prefix="diagnostic-parity-") as directory:
        runner = Runner(Path(directory).resolve(), args.compiler.resolve(), args.tool.resolve())
        runner.daemon_status(False)
        try:
            runner.edit_dependency()
            for name in names:
                runner.case(name)
            if args.full or args.code:
                runner.earlier_rejections(args.code)
            runner.daemon_status(True)
        finally:
            subprocess.run([runner.compiler, "--daemon-stop"], cwd=runner.root, env=runner.env,
                           capture_output=True, timeout=30 * SCALE)
        runner.daemon_status(False)
        print(f"{len(names)} cases and a dependency edit. {runner.requests} requests served.")


if __name__ == "__main__":
    main()
