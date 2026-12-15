"""Compile the inventory evidence and compare both capability documents."""
import copy
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import tomllib

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tests"))
sys.path.insert(0, str(ROOT / "scripts"))
import gen_features
import test_lsp
import test_manual
from work_dir import work_dir

HOST = "windows-x64" if os.name == "nt" else "linux-x64"
CROSS = "linux-arm64"
CLI_OUTCOMES = {name: code for key in gen_features.CLI_PAIRS
                for name, code in gen_features.cli_contracts(key).items()}


def require(condition, detail):
    if not condition:
        raise AssertionError(detail)


def manual_programs():
    programs = {}
    for path in sorted((ROOT / "docs/manual").glob("*.md")):
        blocks, errors = test_manual.parse_chapter(path)
        require(not errors, errors)
        for group in test_manual.chapter_groups(blocks):
            name = re.search(r"^module (\w+(?:::\w+)+);", group[-1].code, re.M)
            if name:
                programs.setdefault(name[1], []).append(group)
    return programs


def program(name, want, programs, cwd):
    if name.endswith(".agni"):
        return ROOT / name
    matches = programs.get(name, [])
    require(len(matches) == 1, f"expected one example with module {name}, found {len(matches)}")
    group = matches[0]
    for block in group:
        require(not block.error and "ignore" not in block.attrs, f"unusable block {block.chapter}:{block.line}")
        path = test_manual.safe_relative(block.attrs.get("file", "main.agni"))
        require(path, "invalid manual fixture path")
        entry = cwd / path
        entry.parent.mkdir(exist_ok=True, parents=True)
        entry.write_text(block.code, encoding="utf-8", newline="\n")
    require(group[-1].attrs.get("expect-error") == want, "inventory and manual disagree on expected code")
    return entry


def invoke(cwd, *args, exit_code=0, stdin=b""):
    run = subprocess.run(args, cwd=cwd, input=stdin, capture_output=True, timeout=120)
    require(run.returncode == exit_code, (args, run.returncode, run.stdout[:900], run.stderr[:900]))
    return run


def report(cwd, *args, want=None):
    run = invoke(cwd, *args, "--format", "json", exit_code=1 if want else 0)
    data = json.loads(run.stdout)
    errors = [d["code"] for d in data.get("diagnostics", []) if d.get("severity", "error") == "error"]
    # Parser recovery can emit the same code at more than one source location.
    require(set(errors) == ({want} if want else set()), f"expected {want}, got {errors}")
    return data


def lsp_probe(cwd, tool, src, want):
    client = test_lsp.Client(cwd, tool=tool)
    try:
        caps = client.initialize()["capabilities"]
        require(caps.get("hoverProvider") and "codeActionProvider" in caps, caps)
        client.open(src, src.read_text(encoding="utf-8"))
        errors = [d["code"] for d in test_lsp.errors(client.diagnostics(src, 1))]
        require(errors == ([want] if want else []), f"LSP wanted {want}, got {errors}")
        require(client.stop() == 0, "language server failed on shutdown")
    finally:
        client.close()


def profiles(cc, cwd):
    return [t["name"] for t in report(cwd, cc, "capabilities")["targets"]]


def llvm_objects(cc, cwd, src):
    # Two independently compiled modules exercise the worker pool. Give each
    # invocation a fresh cache and compare the serial and parallel artifacts.
    src.write_text("module main; import alpha; fn main(): i32 { return alpha::answer(); }\n", encoding="utf-8")
    (cwd / "alpha.agni").write_text("module alpha; pub fn answer(): i32 { return 42; }\n", encoding="utf-8")
    for target in profiles(cc, cwd):
        objects = []
        for jobs in ("1", "2"):
            out = cwd / (target + jobs)
            timing = cwd / "timing.json"
            report(cwd, cc, "build", src, "--target", target, "--backend=llvm", "--emit-obj", "-j", jobs,
                   "--cache-root", cwd / ("cache-" + out.name), "--timings", timing, "-o", out)
            counters = json.loads(timing.read_bytes())["counters"]
            require(counters["cgus_built"] == counters["llvm_cgus"] == 2, (target, jobs, counters))
            files = {p.name: p.read_bytes() for p in out.iterdir() if p.suffix in (".obj", ".o")}
            require(len(files) == 2 and all(files.values()), (target, jobs, files.keys()))
            objects.append(files)
        require(objects[0] == objects[1], f"{target}: parallel objects differ from serial objects")


def unique_fields(pairs):
    fields = dict(pairs)
    require(len(fields) == len(pairs), "duplicate key in capability report")
    return fields


def validation_controls(data):
    for field, value in (("stages", "unknown"), ("owner", "src/missing-owner.cpp"),
                         ("targets", ["invalid"]), ("evidence", ["manual::generators"]), ("status", "stable"),
                         ("negative", []), ("also", ["parallel_codegen"]), ("diagnostics", ["E9999"])):
        broken = copy.deepcopy(data)
        broken["feature"]["generators"][field] = value
        try:
            gen_features.validate(broken)
        except ValueError:
            continue
        raise AssertionError(f"generator accepted invalid {field} in the gen fn entry")
    for test, code in (("@formatter", "E0004"), ("@bad_formatter", "E0003"), ("@bad_doc", "E0702"),
                       ("types::chained", "E0004")):
        broken = copy.deepcopy(data)
        broken["feature"]["formatter"]["negative"] = [{"test": test, "code": code}]
        try:
            gen_features.validate(broken)
        except ValueError:
            continue
        raise AssertionError(f"generator accepted {test} as a formatter rejection with {code}")
    for name, code in CLI_OUTCOMES.items():
        try:
            cli_probe(name, "E0004" if code is None else None, None, None, None, None)
        except AssertionError as error:
            require("CLI outcome" in str(error), error)
            continue
        raise AssertionError(f"accepted reversed outcome for {name}")


def projections(inventory, cwd, cc, tool):
    expected = gen_features.fields(inventory)
    for target in (HOST, CROSS):
        reports = []
        for kind, binary in (("compiler", cc), ("project", tool)):
            result = invoke(cwd, binary, "capabilities", "--format", "json", "--target", target)
            doc = json.loads(result.stdout, object_pairs_hook=unique_fields)
            for key, value in {**expected, **inventory[kind]}.items():
                require(doc[key] == value, f"{kind}: stale field {key}")
            require(doc["host"] == HOST and doc["target_model"]["name"] == target, "wrong profile")
            require(doc["compiler_version"] and doc["language_version"], "missing version")
            require(not {"stage", "unsupported", "unsupported_details", "scheduler"} & doc.keys(),
                    "legacy capability flags remain")
            require(doc["features"]["generators"]["status"] == "removed", "generator policy")
            for feature in ("parallel_codegen", "inprocess_llvm", "object_generation", "binding_generation"):
                require(doc["features"][feature]["targets"] == ["*"], f"{feature}: portable target scope")
            require(doc["features"]["native_linking"]["targets"] == ["windows-x64", "linux-x64"],
                    "linking requires a matching native toolchain")
            reports.append(doc)
        for key in ("target_model", "compiler_version", "language_version", "diagnostics_versions", "sanitizers"):
            require(reports[0][key] == reports[1][key], f"{target}: inconsistent {key}")
        require("bind-c" not in reports[0]["commands"] and "bind-c" in reports[1]["commands"], "command scope")


def cli_probe(name, want, cwd, cc, tool, programs):
    require(name in CLI_OUTCOMES and CLI_OUTCOMES[name] == want, f"{name}: incompatible CLI outcome {want}")
    src = cwd / "main.agni"
    src.write_text("module main;\nfn main(): i32 { return 42; }\n", encoding="utf-8")
    if name == "@formatter":
        invoke(cwd, tool, "fmt", src)
        invoke(cwd, tool, "fmt", "--check", src)
    elif name == "@bad_formatter":
        src.write_text("module main; fn main() { let x = 1 < 2 < 3; }", encoding="utf-8")
        failure = invoke(cwd, tool, "fmt", "--check", src, "--format", "json", exit_code=2)
        codes = [d["code"] for d in json.loads(failure.stdout)["diagnostics"]]
        require(codes == ["FMT0003", want], f"unexpected formatter errors {codes}")
    elif name in ("@lsp", "@bad_lsp"):
        if name == "@bad_lsp":
            src.write_text("module main; fn main(){var x=1; let r=&mut x; x=2; discard r;}", encoding="utf-8")
        lsp_probe(cwd, tool, src, want)
    elif name == "@doc":
        doc = report(cwd, cc, "doc", src)
        require("modules" in doc, doc.keys())
    elif name == "@bad_doc":
        src.write_text("module main;\n/// F.\n/// @param y wrong\nfn f(x: i32) {}\nfn main() {}", encoding="utf-8")
        failure = invoke(cwd, cc, "doc", src, "--format", "json", exit_code=1)
        require(not failure.stdout and re.findall(rb"error (E\d{4}):", failure.stderr) == [want.encode()],
                failure.stderr)
    elif name == "@cross_check":
        report(cwd, cc, "check", src, "--target", CROSS)
    elif name == "@bad_target":
        report(cwd, cc, "check", src, "--target", "invalid-target", want=want)
    elif name == "@llvm_objects":
        llvm_objects(cc, cwd, src)
    elif name == "@bad_jobs":
        report(cwd, cc, "build", src, "--target", CROSS, "--emit-obj", "--backend=llvm", "-j", "0", want=want)
    elif name == "@cross_object":
        out = cwd / "objects"
        report(cwd, cc, "build", src, "--target", CROSS, "--emit-obj", "-o", out)
        require(any(p.suffix in (".obj", ".o") and p.stat().st_size for p in out.iterdir()), "no object")
    elif name == "@cross_link":
        report(cwd, cc, "build", src, "--target", CROSS, want=want)
    elif name == "@sources":
        plan = cwd / "plan.toml"
        plan.write_text('schema_version=2\nentry_package="p_main"\n[[packages]]\nid="p_main"\nroot='
                        + json.dumps(cwd.as_posix()) + '\nsource_root="."\nentry="main.agni"\n', encoding="utf-8")
        report(cwd, cc, "check", src, "--source-plan", plan)
    elif name == "@missing_plan":
        report(cwd, cc, "check", src, "--source-plan", cwd / "missing.toml", want=want)
    elif name == "@native":
        src.write_bytes((ROOT / "examples/ownership.agni").read_bytes())
        exe = cwd / ("main.exe" if os.name == "nt" else "main")
        timing = cwd / "build.json"
        for hit in (False, True):
            report(cwd, cc, "build", src, "-o", exe, "-j", "2", "--backend=llvm", "--trace-resources",
                   "--cache-root", cwd / "cache", "--timings", timing)
            require(json.loads(timing.read_bytes())["cache_hit"] is hit, "unexpected build cache state")
        trace = invoke(cwd, exe, exit_code=42).stderr
        require(b"crux.alloc" in trace and b"crux.free" in trace, trace)
    elif name == "@missing_symbol":
        src.write_text("module main; extern C fn no_link_inventory_1234(): c_int;\n"
                       "fn main(): i32 { var v=0; unsafe { v=no_link_inventory_1234(); } return v; }",
                       encoding="utf-8")
        report(cwd, cc, "build", src, want=want)
    elif name == "@host_c":
        entry = program("interop::abs", None, programs, cwd)
        invoke(cwd, cc, "run", entry, exit_code=7)
    elif name == "@unsafe_host_c":
        src.write_text("module main; extern C fn abs(v: c_int): c_int; fn main(): i32 { return abs(-7); }",
                       encoding="utf-8")
        report(cwd, cc, "build", src, want=want)
    elif name == "@bind":
        header = cwd / "demo.h"
        header.write_text("int sum(int a, int b);\n", encoding="utf-8")
        for target in profiles(cc, cwd):
            out = cwd / (target + ".agni")
            invoke(cwd, tool, "bind-c", "--header", header, "--module", "demo", "--target", target, "--out", out)
            require("sum(" in out.read_text(encoding="utf-8"), f"{target}: no generated function")
            report(cwd, cc, "check", out, "--target", target)
    elif name == "@binding_collision":
        header = cwd / "bad.h"
        header.write_text("int match(void);\nint match_(void);\n", encoding="utf-8")
        out = cwd / "bad.agni"
        failure = invoke(cwd, tool, "bind-c", "--header", header, "--module", "demo", "--target", CROSS,
                         "--out", out, exit_code=1)
        require(not out.exists() and re.findall(rb"error\[(E\d{4})\]", failure.stderr) == [want.encode()],
                failure.stderr)
    elif name == "@project":
        report(cwd, tool, "new", "demo")
        manifest = "demo/crux.toml" if tool.stem.lower().startswith("crux") else "demo/agni.toml"
        report(cwd, tool, "check", "--offline", "--manifest-path", manifest)
    elif name == "@bad_project":
        report(cwd, tool, "check", "--offline", "--manifest-path", "missing.toml", want=want)
    else:
        raise AssertionError(f"unknown CLI evidence {name}")


def evidence(inventory, root, cc, tool):
    programs = manual_programs()
    cases = {}
    if os.environ.get("CRUX_TEST_NO_LIBCLANG") == "1":
        # Keep unavailable probes out of the pass count. The tool can still consume existing bindings.
        invoke(root, tool, "bind-c", "--help")
        src = root / "shapes.agni"
        src.write_bytes((ROOT / f"tests/bind_c/fixture/shapes.{HOST}.agni.golden").read_bytes())
        report(root, cc, "check", src)
        print("No libclang. Verified pre-generated bindings only. Skipping @bind and @binding_collision.")
    for key, feature in inventory["feature"].items():
        if key == "binding_generation" and os.environ.get("CRUX_TEST_NO_LIBCLANG") == "1":
            continue
        for name in feature["evidence"]:
            cases.setdefault((name, None), []).append(key)
        for negative in feature["negative"]:
            cases.setdefault((negative["test"], negative["code"]), []).append(key)
    failures = 0
    for index, ((name, want), keys) in enumerate(cases.items()):
        cwd = root / str(index)
        cwd.mkdir()
        try:
            if name.startswith("@"):
                cli_probe(name, want, cwd, cc, tool, programs)
            else:
                src = program(name, want, programs, cwd)
                report(cwd, cc, "check", src, "--module-root", src.parent, "--cache-root", root / "cache", want=want)
        except (AssertionError, ValueError, KeyError, OSError, subprocess.TimeoutExpired) as error:
            print(f"{', '.join(keys)} ({name}): {error}", flush=True)
            failures += 1
    negative = sum(code is not None for _, code in cases)
    print(f"{len(cases)-negative} positive cases, {negative} exact negative cases, {failures} failures")
    require(not failures, "feature evidence failed")


if __name__ == "__main__":
    cc, tool = (Path(arg).resolve() for arg in sys.argv[1:3])
    work = work_dir(sys.argv[3])
    os.environ.setdefault("AGNI_DAEMON", "off")
    inventory = tomllib.loads((ROOT / "features.toml").read_text(encoding="utf-8"))
    gen_features.generate(inventory, check=True)
    validation_controls(inventory)
    with tempfile.TemporaryDirectory(dir=work) as temp:
        projections(inventory, Path(temp), cc, tool)
        evidence(inventory, Path(temp), cc, tool)
