"""Record or replay LC1 check verdicts on the same inputs and host.

Use a fresh path for --capture. --compare never updates the baseline.
The default corpus includes std and test roots. --focused selects synthetic
controls only. The purpose is differential testing, not a timing benchmark.
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass
from hashlib import sha256
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tests"))
from schema_check import validate
from test_doc_examples_std import module_import

SCHEMA = json.loads((ROOT / "docs/diagnostics-1.2.schema.json").read_text(encoding="utf-8"))


@dataclass(frozen=True)
class Case:
    name: str
    source: Path
    target: str = ""
    expected: str | None = "success"  # A diagnostic code for negative controls.
    reason: str = ""


def controls():
    # Same shared suffix and recursive failure as test_marker_shared_graph.
    for depth in (1, 8, 16, 24):
        graph = "module main; struct S0 { v: u64; }\n" + "".join(
            f"struct S{i} {{ a: (own S{i-1})?; b: (own S{i-1})?; }}\n"
            for i in range(1, depth + 1))
        graph += "fn need<T: Share>(v: &T) {} fn main() {}\n"
        yield f"p06-{depth}", graph + f"fn probe(s: &S{depth}) {{ need(s); }}", "success", ""
        yield (f"p06-{depth}-late", graph + "enum E { link { child: (own E)?, "
               f"graph: S{depth} }}," + " bad { ptr: u8* } } fn probe(e: &E) { need(e); }",
               "E0863", "E.bad.ptr")

    head = ("module main; fn need<T: Share>(v: &T) {} struct M<T> { p: T*?; }\n"
            "/// Invariant: access is synchronized.\n"
            "M<T: Transfer> impl unsafe Share;\n")
    yield "conditional", head + "fn f(x: &M<i32>) { need(x); } fn main() {}", "success", ""
    yield ("conditional-fail", head + "fn f(x: &M<u8*>) { need(x); } fn main() {}",
           "E0863", "'T' is Transfer")
    head = ("module main; fn need<T: Share>(v: &T) {} "
            "fn a<T: Share>(v:&T){need(v);} ")
    yield "distinct-bounds", head + "fn b<T>(v:&T){need(v);} fn main() {}", "E0863", "Share"
    head = ("module main; struct Item { x:u32; } fn need<T: Copy>(v: &T) {} "
            "fn main() {} ")
    yield "tuple", head + "fn f(x: &(Item,u32)){need(x);}", "success", ""
    yield "owned", head + "fn f(x:&(Item,own Item)){need(x);}", "E0102", "owner"
    yield ("destructor", head + "drop fn Item(self:&mut Item){} fn f(x:&Item){need(x);}",
           "E0102", "destructor")
    head = "module main; import std::memory; struct S { v:bool; } fn main(){"
    yield "zero-bool", head + "let s=memory::c_zeroed<S>();}", "success", ""
    yield "plain-bool", head + "let s=memory::zeroed<S>();}", "E0832", "bool"
    yield ("zero-pointer", head.replace("bool", "u8*") + "let s=memory::c_zeroed<S>();}",
           "E0832", "non-null")
    head = ("module main; fn need<ref T: Copy>(v:&T) {} "
            "ref struct V{p:&u32;} fn f(v:&V){need(v);} fn main(){}")
    yield "shared", head, "success", ""
    yield "exclusive", head.replace("p:&u32", "p:&mut u32"), "E0102", "exclusive reference"
    head = ("module main; struct Box2<V>{v:V;} fn first<T>(x:&Box2<T>){} "
            "fn need<T:Transfer>(x:&T){} fn second<T:Transfer>(x:&Box2<T>){need(&x.v);} "
            "fn main(){}")
    yield "declaration-scope", head, "success", ""
    yield "missing-bound", head.replace("second<T:Transfer>", "second<T>"), "E0863", "Transfer"
    head = ("module main; fn need<ref T:Transfer>(x:&T){} "
            "fn main(){let c=1;let f=fn():i32 => c;need(&f);}")
    yield "closure", head, "success", ""
    yield ("closure-cell", head.replace("fn need", "import std::cell::Cell; fn need")
           .replace("c=1", "c=Cell.new(1)").replace("=> c;", "=> c.get();"), "E0863", "InteriorMut")
    head = ("module main; import std::task; fn send<T:Transfer>(x:&T){} "
            "async fn one():u32{return 1;} fn main(){let op=one();send(&op);}")
    yield "frame", head, "success", ""
    yield "local-frame", head.replace("async fn", "@task::local async fn"), "E0863", "@task::local"
    head = ("module main; struct State { n:i32; } "
            "fn need<T:ReloadSafe>(){} fn main(){need<State>();}")
    yield "reload", head, "success", ""
    yield "reload-pointer", head.replace("n:i32", "n:u8*"), "E0864", "ReloadSafe"
    yield ("linear", "module main; linear struct Txn { n:i32; } fn main(){let t=Txn{n:1};}",
           "E0208", "a linear value is not consumed")


def cases(work, focused):
    def write(name, code):
        folder = work / name
        folder.mkdir()
        source = folder / "main.agni"
        source.write_bytes(code.encode())
        return source

    for name, code, verdict, reason in controls():
        yield Case(name, write(name, code), expected=verdict, reason=reason)
    if focused:
        return

    std = ROOT / "stdlib"
    modules = sorted("::".join(p.relative_to(std).with_suffix("").parts)
                     for p in (std / "std").rglob("*.agni"))
    if not modules:
        raise ValueError("no std modules")
    code = "module doc_entry;\n" + "".join(map(module_import, modules)) + "fn main() {}\n"
    for target in ("windows-x64", "linux-x64"):
        yield Case(target, write(target, code), target)
    for directory in (std, ROOT / "tests"):
        files = sorted(directory.rglob("*.agni"))
        if not files:
            raise ValueError(f"no fixtures in {directory}")
        for source in files:
            # Standalone fixture checks include intentional negatives and
            # support modules normally imported in project context.
            yield Case(source.relative_to(ROOT).as_posix(), source,
                       expected="success" if directory == std else None)


def normalized(value, work):
    if isinstance(value, dict):
        return {k: normalized(v, work) for k, v in value.items()}
    if isinstance(value, list):
        return [normalized(v, work) for v in value]
    if isinstance(value, str):
        for directory, label in ((work, "$generated"), (ROOT, "$source")):
            value = value.replace(str(directory) + os.sep, label + "/")
            value = value.replace(directory.as_posix() + "/", label + "/")
    return value


def check(compiler, case, work):
    args = [compiler, "check", case.source, "--format", "json", "--diagnostics-version", "1.2",
            "-j", "1"]
    if case.target:
        args += ["--target", case.target]
    env = {k: v for k, v in os.environ.items() if not k.startswith(("CRUX_", "AGNI_"))}
    env.update(AGNI_DAEMON="off", AGNI_STD_CACHE="off")
    run = subprocess.run(args, cwd=work, env=env, capture_output=True, timeout=240)
    try:
        data = json.loads(run.stdout)
        validate(data, SCHEMA)
    except (ValueError, AssertionError) as error:
        raise ValueError(f"{case.name}: invalid compiler report, exit {run.returncode}, "
                         f"{run.stderr[:512]!r}") from error
    success = data["status"] == "success"
    diagnostics = data["diagnostics"]
    if (run.returncode not in (0, 1) or success != (run.returncode == 0)
            or data["command"] != "check" or (case.target and data["target"] != case.target)
            or any(d["code"] == "E9000" for d in diagnostics)):
        raise ValueError(f"{case.name}: unexpected exit {run.returncode} or report {data!r}")
    if case.expected == "success" and not success:
        raise ValueError(f"{case.name}: expected success, got {data!r}")
    if case.expected not in (None, "success"):
        errors = [d for d in diagnostics if d["severity"] == "error"]
        if (success or [d["code"] for d in errors] != [case.expected]
                or case.reason not in errors[0]["message"]):
            raise ValueError(f"{case.name}: expected {case.expected} {case.reason!r}, got {data!r}")
    return {"exit": run.returncode, "report": normalized(data, work)}


def compare(before, after):
    differences = []
    for key in sorted(before.keys() | after.keys()):
        if key not in before or key not in after:
            differences.append(f"{key}: case added or removed")
        elif before[key] != after[key]:
            differences.append(f"{key}: {before[key]!r} -> {after[key]!r}")
    return differences


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("compiler", type=Path)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--capture", type=Path)
    mode.add_argument("--compare", type=Path)
    parser.add_argument("--focused", action="store_true")
    parser.add_argument("--jobs", type=int, default=2)
    args = parser.parse_args()
    compiler = args.compiler.resolve(strict=True)
    if args.capture and args.capture.exists():
        parser.error("refusing to overwrite a baseline")
    if args.jobs < 1:
        parser.error("--jobs must be positive")
    baseline = json.loads(args.compare.read_bytes()) if args.compare else None
    with tempfile.TemporaryDirectory(prefix="lc1-") as temp:
        work = Path(temp).resolve()
        corpus = list(cases(work, args.focused))
        inputs = {c.name: sha256(c.source.read_bytes()).hexdigest() for c in corpus}
        if len(inputs) != len(corpus):
            raise ValueError("duplicate case names")
        if baseline is not None and baseline["inputs"] != inputs:
            parser.error("baseline and current corpus differ")
        with ThreadPoolExecutor(max_workers=args.jobs) as pool:
            reports = dict(zip(inputs, pool.map(lambda c: check(compiler, c, work), corpus)))
    count = sum(v["exit"] == 0 for v in reports.values())
    print(f"checked {len(reports)} inputs, {count} accepted, {len(reports)-count} rejected")
    if args.capture:
        with args.capture.open("x", encoding="utf-8") as output:
            json.dump({"compiler_sha256": sha256(compiler.read_bytes()).hexdigest(),
                       "inputs": inputs, "reports": reports}, output, indent=2)
    else:
        failures = compare(baseline["reports"], reports)
        for error in failures[:10]:
            print(error, file=sys.stderr)
        print(f"{len(failures)} differences")
        return int(bool(failures))
    return 0


if __name__ == "__main__":
    sys.exit(main())
