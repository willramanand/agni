"""Compile the inventory evidence and compare both capability documents."""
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
import test_manual

HOST = "windows-x64" if os.name == "nt" else "linux-x64"
CROSS = "linux-arm64"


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
    if name.endswith(".cx"):
        return ROOT / name
    matches = programs.get(name, [])
    require(len(matches) == 1, f"expected one example with module {name}, found {len(matches)}")
    group = matches[0]
    for block in group:
        require(not block.error and "ignore" not in block.attrs, f"unusable block {block.chapter}:{block.line}")
        path = test_manual.safe_relative(block.attrs.get("file", "main.cx"))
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


def lsp_capabilities(cwd, tool):
    messages = [
        {"id": 1, "method": "initialize", "params": {"processId": None, "rootUri": None, "capabilities": {}}},
        {"method": "initialized", "params": {}},
        {"id": 2, "method": "shutdown", "params": None},
        {"method": "exit"},
    ]
    wire = b""
    for msg in messages:
        body = json.dumps({"jsonrpc": "2.0", **msg}).encode()
        wire += f"Content-Length: {len(body)}\r\n\r\n".encode() + body
    output = invoke(cwd, tool, "lsp", "--stdio", stdin=wire).stdout
    while output:
        header, _, rest = output.partition(b"\r\n\r\n")
        size = int(re.search(rb"Content-Length: (\d+)", header)[1])
        obj = json.loads(rest[:size])
        output = rest[size:]
        if obj.get("id") == 1:
            return obj["result"]["capabilities"]
    raise AssertionError("no initialize response")


def cli_probe(name, want, cwd, cc, tool):
    src = cwd / "main.cx"
    src.write_text("module main;\nfn main(): i32 { return 42; }\n", encoding="utf-8")
    if name == "@formatter":
        invoke(cwd, tool, "fmt", src)
        invoke(cwd, tool, "fmt", "--check", src)
    elif name == "@lsp":
        caps = lsp_capabilities(cwd, tool)
        require(caps.get("hoverProvider") and "codeActionProvider" in caps, caps)
    elif name == "@doc":
        doc = report(cwd, cc, "doc", src)
        require("modules" in doc, doc.keys())
    elif name == "@cross_check":
        report(cwd, cc, "check", src, "--target", CROSS)
    elif name == "@cross_object":
        out = cwd / "objects"
        report(cwd, cc, "build", src, "--target", CROSS, "--emit-obj", "-o", out)
        require(any(p.suffix in (".obj", ".o") and p.stat().st_size for p in out.iterdir()), "no object")
    elif name == "@cross_link":
        report(cwd, cc, "build", src, "--target", CROSS, want=want)
    elif name == "@sources":
        plan = cwd / "plan.toml"
        plan.write_text('schema_version=2\nentry_package="p_main"\n[[packages]]\nid="p_main"\nroot='
                        + json.dumps(cwd.as_posix()) + '\nsource_root="."\nentry="main.cx"\n', encoding="utf-8")
        report(cwd, cc, "check", src, "--source-plan", plan)
    elif name == "@native":
        src.write_bytes((ROOT / "examples/ownership.cx").read_bytes())
        exe = cwd / ("main.exe" if os.name == "nt" else "main")
        timing = cwd / "build.json"
        for hit in (False, True):
            report(cwd, cc, "build", src, "-o", exe, "-j", "2", "--backend=llvm", "--trace-resources",
                   "--cache-root", cwd / "cache", "--timings", timing)
            require(json.loads(timing.read_bytes())["cache_hit"] is hit, "unexpected build cache state")
        trace = invoke(cwd, exe, exit_code=42).stderr
        require(b"crux.alloc" in trace and b"crux.free" in trace, trace)
    elif name == "@host_c":
        program("interop::abs", None, manual_programs(), cwd)
        invoke(cwd, cc, "run", src, exit_code=7)
    elif name == "@bind":
        header = cwd / "demo.h"
        header.write_text("int sum(int a, int b);\n", encoding="utf-8")
        out = cwd / "demo.cx"
        invoke(cwd, tool, "bind-c", "--header", header, "--module", "demo", "--target", HOST, "--out", out)
        require("sum(" in out.read_text(encoding="utf-8"), "no generated function")
        report(cwd, cc, "check", out)
    elif name == "@project":
        report(cwd, tool, "new", "demo")
        report(cwd, tool, "check", "--offline", "--manifest-path", "demo/crux.toml")
    elif name == "@bad_project":
        report(cwd, tool, "check", "--offline", "--manifest-path", "missing.toml", want=want)
    else:
        raise AssertionError(f"unknown CLI evidence {name}")


def evidence(inventory, root, cc, tool):
    programs = manual_programs()
    cases = {}
    for key, feature in inventory["feature"].items():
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
                cli_probe(name, want, cwd, cc, tool)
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
    cc, tool, work = (Path(arg).resolve() for arg in sys.argv[1:])
    os.environ.setdefault("CLYNX_DAEMON", "off")
    work.mkdir(exist_ok=True, parents=True)
    inventory = tomllib.loads((ROOT / "features.toml").read_text(encoding="utf-8"))
    with tempfile.TemporaryDirectory(dir=work) as temp:
        evidence(inventory, Path(temp), cc, tool)
