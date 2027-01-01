"""Compile the inventory evidence and verify the unified capability document."""
import copy
import json
import os
from pathlib import Path
import platform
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

HOST = "windows-x64" if os.name == "nt" else ("linux-arm64" if platform.machine().lower() in ("aarch64", "arm64") else "linux-x64")
CROSS = "linux-x64" if HOST == "linux-arm64" else "linux-arm64"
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
        return ROOT / name, []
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
    extra = []
    if "arch" in group[-1].attrs:
        want_arch = group[-1].attrs["arch"] or ""
        host_machine = platform.machine().lower()
        host_arch = "x86_64" if host_machine in ("x86_64", "amd64") else ("aarch64" if host_machine in ("aarch64", "arm64") else host_machine)
        if want_arch != host_arch:
            cross_target = "linux-x64" if want_arch == "x86_64" else ("linux-arm64" if want_arch == "aarch64" else want_arch)
            extra = ["--target", cross_target]
    return entry, extra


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


def profiles(tool, cwd):
    return [t["name"] for t in report(cwd, tool, "capabilities")["targets"]]


def llvm_objects(tool, cwd, src):
    # Two independently compiled modules exercise the worker pool. Give each
    # invocation a fresh cache and compare the serial and parallel artifacts.
    src.write_text("module main; import alpha; fn main(): i32 { return alpha::answer(); }\n", encoding="utf-8")
    (cwd / "alpha.agni").write_text("module alpha; pub fn answer(): i32 { return 42; }\n", encoding="utf-8")
    for target in profiles(tool, cwd):
        objects = []
        for jobs in ("1", "2"):
            out = cwd / (target + jobs)
            timing = cwd / "timing.json"
            report(cwd, tool, "build", src, "--target", target, "--backend=llvm", "--emit-obj", "-j", jobs,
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
    commands = data["cli"]["commands"]
    for bad in ([*commands, "ui"], [*commands, "migrate"], [*commands, "self-update"], [*commands, "agnic"],
                [*commands, "--daemon-serve"], [c for c in commands if c != "ui"]):
        broken = copy.deepcopy(data)
        broken["cli"]["commands"] = bad
        try:
            gen_features.validate(broken)
        except ValueError:
            continue
        raise AssertionError(f"generator accepted invalid commands {bad}")
    for section in ("compiler", "project"):
        broken = copy.deepcopy(data)
        broken[section] = {"commands": commands}
        try:
            gen_features.validate(broken)
        except ValueError:
            continue
        raise AssertionError(f"generator accepted a second {section} command list")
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
            cli_probe(name, "E0004" if code is None else None, None, None, None)
        except AssertionError as error:
            require("CLI outcome" in str(error), error)
            continue
        raise AssertionError(f"accepted reversed outcome for {name}")


def validate_report(doc, inventory, target):
    expected = gen_features.fields(inventory)
    require(expected.keys() == {"schema_version", "edition", "minimum_compiler_version", "features",
                                "commands", "supported_seed_cases", "supported_syntax_seed_cases",
                                "supported_c_interop_seed_cases", "sources", "language_server"},
            "incomplete feature inventory")
    require({"check", "build", "run", "doc", "bind-c", "fmt", "daemon", "lint", "upgrade", "help", "ui"}
            <= set(doc["commands"]), "missing standalone or project commands")
    constants = {
        "component": "agni", "compiler": "agni", "host": HOST,
        "formatter": {"command": "agni fmt", "engine": "shared_frontend",
                      "syntax": "implemented_parser_subset", "semantic_checking": False},
        "cross_target_checking": True, "cross_compilation": "sdk_required",
        "debug_info": ["none", "lines", "full"], "diagnostics_versions": ["1.1", "1.2"],
        "emit_kinds": ["mir", "llvm-ir", "asm", "obj", "dylib"],
        "coverage_formats": ["json", "lcov", "summary"],
        "cli_schemas": {
            "emit_json": {"version": "1.0", "fields": ["schema_version", "kind", "target", "opt_level", "blocks"]},
            "test_json": {"version": "1.0", "fields": ["schema_version", "results", "summary"]},
            "coverage_json": {"version": "1.0", "fields": ["schema_version", "files", "total_line_pct", "total_branch_pct"]},
            "inspect_symbol": {"version": "1.0", "fields": ["schema_version", "kind", "symbol", "signature", "fields", "variants", "is_copy", "fails", "visibility", "import_path", "doc", "span"]},
            "inspect_layout": {"version": "1.0", "fields": ["schema_version", "target_triple", "types"]},
            "inspect_ownership": {"version": "1.0", "fields": ["schema_version", "file", "events"]},
            "audit_orphans": {"version": "1.0", "fields": ["schema_version", "unreachable_pub", "field_anomalies", "unused_dependencies", "circular_imports"]},
            "context_slice": {"version": "1.0", "fields": ["schema_version", "target", "token_budget", "estimated_tokens", "enclosing", "referenced_contracts", "diagnostics", "verification_command"]},
            "debug_probe": {"version": "1.0", "fields": ["schema_version", "target", "stop_reason", "location", "locals", "eval", "registers", "memory", "stack"]},
            "flight_recorder": {"version": "1.0", "env": "AGNI_FLIGHT_RECORDER", "fields": ["schema_version", "signal", "panic_message", "process_id", "thread_id", "threads", "frames"]},
        },
        "unsafe_checks": {"settings": ["on", "off"], "default": {"O0": "on", "O2": "off"},
                          "checks": ["alignment", "zero_address", "address_overflow", "overlap", "slice_length"]},
        "ownership_analysis": "intraprocedural_loans_resource_moves_and_cleanup",
        "conservative_analysis_diagnostic": "E0902", "parser_recovery": "statements_and_declarations",
        "semantic_recovery": "declarations", "cache_scope": "whole_local_module_graph",
    }
    versions = {"tool_version", "compiler_version", "language_version", "syntax_addendum_version", "llvm_version"}
    dynamic = {"target_model", "builtin_annotations", "targets", "sanitizers",
               "default_profile", "portable_flavor", "toolchain_mode"}
    keys = expected.keys() | constants.keys() | versions | dynamic
    require(doc.keys() == keys, f"{target}: unexpected or missing fields {doc.keys() ^ keys}")
    for key, value in {**expected, **constants}.items():
        if key == "cross_compilation":
            require(doc[key] in ("sdk_required", "available"), f"{target}: invalid cross_compilation {doc[key]}")
            require(doc[key] != "native_builds_unsupported", f"{target}: legacy cross_compilation value emitted")
            continue
        require(json.dumps(doc[key], sort_keys=True) == json.dumps(value, sort_keys=True),
                f"{target}: stale capability field {key}")
    require(all(isinstance(doc[k], str) and doc[k] for k in versions), "missing version")
    require(doc["tool_version"] == doc["compiler_version"], "tool and compiler differ")
    require(doc["features"]["generators"]["status"] == "removed", "generator policy")
    for feature in ("parallel_codegen", "inprocess_llvm", "object_generation", "binding_generation"):
        require(doc["features"][feature]["targets"] == ["*"], f"{feature}: portable target scope")
    require(doc["features"]["native_linking"]["targets"] == ["windows-x64", "linux-x64", "linux-arm64"],
            "linking requires a matching native toolchain")
    require(doc["default_profile"] == HOST, doc["default_profile"])
    require(type(doc["portable_flavor"]) is bool, doc["portable_flavor"])
    require(doc["toolchain_mode"] in ("bundled", "system", "development"), doc["toolchain_mode"])
    profiles = doc["targets"]
    names = [p["name"] for p in profiles]
    expected_targets = {f"{os_name}-{arch}" for os_name in ("linux", "windows", "macos")
                        for arch in ("x64", "arm64")} | {"windows-x64-gnu"}
    require(names[0] == HOST and len(names) == len(set(names)) and
            set(names) == expected_targets, names)
    model = doc["target_model"]
    require(model.keys() == {"name", "os", "arch", "abi", "environment", "llvm_triple", "pointer_bits", "families"}
            and model["name"] == target, model)
    profile = profiles[names.index(target)]
    caps = profile.get("capabilities")
    require(isinstance(caps, dict) and
            caps.keys() == {"check", "objects", "link", "execution", "sdk_required", "sdk_present", "provider",
                            "reasons"},
            profile)
    require(caps["check"] is True and caps["objects"] is True and
            caps["link"].keys() == {"executable", "static", "shared"} and
            caps["execution"].keys() == {"direct", "runner"} and
            isinstance(caps["reasons"], list),
            caps)
    expected_codegen = "host_only" if target == HOST else ("external_sdk" if caps["link"]["executable"] else "codegen_only")
    expected_exec = ("available_requires_host_C_toolchain" if target == HOST else
                     ("runner_qemu_user" if caps["execution"]["runner"] == "qemu-user" else "unavailable"))
    require({k: v for k, v in profile.items() if k != "capabilities"} ==
            {**model, "triple": model["llvm_triple"], "standard_library": "source_modules",
             "code_generation": expected_codegen, "native_execution": expected_exec},
            profile)
    annotations = doc["builtin_annotations"]
    require(annotations and all({"name", "argument", "attaches", "effective"} <= a.keys()
                                and type(a["effective"]) is bool for a in annotations), "builtin annotations")
    choices = ["address", "fuzzer", "address,fuzzer"] + (["thread"] if HOST in ("linux-x64", "linux-arm64") else [])
    if target != HOST:
        choices = []
    require(doc["sanitizers"] == [s for s in choices if s in doc["sanitizers"]], "sanitizer profile")


def capabilities(inventory, cwd, tool):
    def read(*args):
        result = invoke(cwd, tool, "capabilities", *args)
        require(not result.stderr, result.stderr)
        return json.loads(result.stdout, object_pairs_hook=unique_fields)

    host = read("--format", "json", "--target", HOST)
    validate_report(host, inventory, HOST)
    for args in ((), ("--json",), ("--format", "human")):
        require(read(*args) == host, f"capabilities {args} changed the default report")
    cross = read("--target", CROSS, "--format", "json")
    validate_report(cross, inventory, CROSS)
    for key in host.keys() - {"target_model", "sanitizers"}:
        require(host[key] == cross[key], f"unexpected target-dependent field {key}")
    for args, code, status in (
        (("--target", "invalid-target", "--format", "json"), "E0901", "unsupported"),
        (("--json", "--target", "invalid-target"), "E0901", "unsupported"),
        (("unexpected.agni", "--format", "json"), "E0005", "error"),
        (("--format", "json", "--target"), "E0005", "error"),
        (("--format", "json", "--release"), "E0005", "error"),
    ):
        result = invoke(cwd, tool, "capabilities", *args, exit_code=1)
        failure = json.loads(result.stdout, object_pairs_hook=unique_fields)
        require(not result.stderr and failure["schema_version"] == "1.1" and
                failure["command"] == "capabilities" and failure["status"] == status and
                [d["code"] for d in failure["diagnostics"]] == [code], (args, failure))
    for args, code in ((("--format",), b"E0005"), (("--format", "html"), b"E0005"),
                       (("--format", "human", "--target", "invalid-target"), b"E0901")):
        result = invoke(cwd, tool, "capabilities", *args, exit_code=1)
        require(not result.stdout and code in result.stderr, (args, result))


def cli_probe(name, want, cwd, tool, programs):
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
        doc = report(cwd, tool, "doc", src)
        require("modules" in doc, doc.keys())
    elif name == "@bad_doc":
        src.write_text("module main;\n/// F.\n/// @param y wrong\nfn f(x: i32) {}\nfn main() {}", encoding="utf-8")
        failure = invoke(cwd, tool, "doc", src, "--format", "json", exit_code=1)
        require(not failure.stdout and re.findall(rb"error (E\d{4}):", failure.stderr) == [want.encode()],
                failure.stderr)
    elif name == "@cross_check":
        report(cwd, tool, "check", src, "--target", CROSS)
    elif name == "@bad_target":
        report(cwd, tool, "check", src, "--target", "invalid-target", want=want)
    elif name == "@llvm_objects":
        llvm_objects(tool, cwd, src)
    elif name == "@bad_jobs":
        report(cwd, tool, "build", src, "--target", CROSS, "--emit-obj", "--backend=llvm", "-j", "0", want=want)
    elif name == "@cross_object":
        out = cwd / "objects"
        report(cwd, tool, "build", src, "--target", CROSS, "--emit-obj", "-o", out)
        require(any(p.suffix in (".obj", ".o") and p.stat().st_size for p in out.iterdir()), "no object")
    elif name == "@cross_link":
        report(cwd, tool, "build", src, "--target", CROSS, want=want)
    elif name == "@sources":
        plan = cwd / "plan.toml"
        plan.write_text('schema_version=2\nentry_package="p_main"\n[[packages]]\nid="p_main"\nroot='
                        + json.dumps(cwd.as_posix()) + '\nsource_root="."\nentry="main.agni"\n', encoding="utf-8")
        report(cwd, tool, "check", src, "--source-plan", plan)
    elif name == "@missing_plan":
        report(cwd, tool, "check", src, "--source-plan", cwd / "missing.toml", want=want)
    elif name == "@native":
        src.write_bytes((ROOT / "examples/memory/ownership_move.agni").read_bytes())
        exe = cwd / ("main.exe" if os.name == "nt" else "main")
        timing = cwd / "build.json"
        for hit in (False, True):
            report(cwd, tool, "build", src, "-o", exe, "-j", "2", "--backend=llvm", "--trace-resources",
                   "--cache-root", cwd / "cache", "--timings", timing)
            require(json.loads(timing.read_bytes())["cache_hit"] is hit, "unexpected build cache state")
        trace = invoke(cwd, exe, exit_code=42).stderr
        require(b"agni.alloc" in trace and b"agni.free" in trace, trace)
    elif name == "@missing_symbol":
        src.write_text("module main; extern C fn no_link_inventory_1234(): c_int;\n"
                       "fn main(): i32 { var v=0; unsafe { v=no_link_inventory_1234(); } return v; }",
                       encoding="utf-8")
        report(cwd, tool, "build", src, want=want)
    elif name == "@host_c":
        entry, _ = program("interop::abs", None, programs, cwd)
        invoke(cwd, tool, "run", entry, exit_code=7)
    elif name == "@unsafe_host_c":
        src.write_text("module main; extern C fn abs(v: c_int): c_int; fn main(): i32 { return abs(-7); }",
                       encoding="utf-8")
        report(cwd, tool, "build", src, want=want)
    elif name == "@bind":
        header = cwd / "demo.h"
        header.write_text("int sum(int a, int b);\n", encoding="utf-8")
        for target in profiles(tool, cwd):
            out = cwd / (target + ".agni")
            invoke(cwd, tool, "bind-c", "--header", header, "--module", "demo", "--target", target, "--out", out)
            require("sum(" in out.read_text(encoding="utf-8"), f"{target}: no generated function")
            report(cwd, tool, "check", out, "--target", target)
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
        report(cwd, tool, "check", "--offline", "--manifest-path", "demo/agni.toml")
    elif name == "@bad_project":
        report(cwd, tool, "check", "--offline", "--manifest-path", "missing.toml", want=want)
    else:
        raise AssertionError(f"unknown CLI evidence {name}")


def evidence(inventory, root, tool):
    programs = manual_programs()
    cases = {}
    if os.environ.get("AGNI_TEST_NO_LIBCLANG") == "1":
        # Keep unavailable probes out of the pass count. The tool can still consume existing bindings.
        invoke(root, tool, "bind-c", "--help")
        src = root / "shapes.agni"
        src.write_bytes((ROOT / f"tests/bind_c/fixture/shapes.{HOST}.agni.golden").read_bytes())
        report(root, tool, "check", src)
        print("No libclang. Verified pre-generated bindings only. Skipping @bind and @binding_collision.")
    for key, feature in inventory["feature"].items():
        if key == "binding_generation" and os.environ.get("AGNI_TEST_NO_LIBCLANG") == "1":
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
                cli_probe(name, want, cwd, tool, programs)
            else:
                src, extra = program(name, want, programs, cwd)
                report(cwd, tool, "check", src, "--module-root", src.parent, "--cache-root", root / "cache", *extra, want=want)
        except (AssertionError, ValueError, KeyError, OSError, subprocess.TimeoutExpired) as error:
            print(f"{', '.join(keys)} ({name}): {error}", flush=True)
            failures += 1
    negative = sum(code is not None for _, code in cases)
    print(f"{len(cases)-negative} positive cases, {negative} exact negative cases, {failures} failures")
    require(not failures, "feature evidence failed")


if __name__ == "__main__":
    _, executable, work_path = sys.argv
    tool = Path(executable).resolve()
    work = work_dir(work_path)
    os.environ.setdefault("AGNI_DAEMON", "off")
    inventory = tomllib.loads((ROOT / "features.toml").read_text(encoding="utf-8"))
    gen_features.generate(inventory, check=True)
    validation_controls(inventory)
    with tempfile.TemporaryDirectory(dir=work) as temp:
        capabilities(inventory, Path(temp), tool)
        evidence(inventory, Path(temp), tool)
