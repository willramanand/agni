"""Check Agni source and project diagnostics in an isolated directory."""
import argparse
import tempfile
import hashlib
import json
import os
import platform
import sys
import subprocess
from pathlib import Path

parser = argparse.ArgumentParser()
parser.add_argument("agni", type=Path)
parser.add_argument("out", type=Path, nargs="?")
parser.add_argument("--revision", default="local")
args = parser.parse_args()
cli = args.agni.resolve(strict=True)
scratch = tempfile.TemporaryDirectory(prefix="agni-cli-") if not args.out else None
out = args.out.resolve() if args.out else Path(scratch.name) / "results"
out.mkdir()
cwd = out / "package"
(cwd / "src").mkdir(parents=True)
(cwd / "agni.toml").write_text(
    '[package]\nname="sample"\nversion="0.1.0"\nentry="src/main.agni"\n', encoding="utf-8")
warn = ("module main;\nfn narrow(x: i32): u8 { return x as u8; }\n"
        "fn main(): i32 { let n = narrow(7); if (n == 7) { return 0; } return 1; }\n")
(cwd / "src/main.agni").write_bytes(warn.encode())
loan = "module main; fn main(){var x=1;let r=&x;x=2;discard r;}"
scalar = 'fn main(): i32 { let label = "' + 'é' * 18 + '";\treturn "bad"; }'
multi = "module main;\nfn flag(): bool { return true; }\nfn main(): i32 { return flag(\n); }\n"
fixtures = {"scalar": "module main;\n" + scalar + "\n", "loan": loan + "\n",
            "multi": multi, "warn": warn}
for name, body in fixtures.items():
    (out / (name + ".agni")).write_bytes(body.encode())
opts = dict(AGNI_HOME=str(out / "home"), AGNI_DAEMON="off", AGNI_PROGRESS="never",
            AGNI_CACHE_DIR=str(out / "cache"), AGNI_STD_CACHE=str(out / "std"),
            AGNI_PARTITION_CACHE=str(out / "part"), AGNI_JOBS="1", TERM="xterm-256color")
env = {k: v for k,v in os.environ.items() if k not in
       ("AGNI_COLOR", "AGNI_DIAGNOSTIC_STYLE", "NO_COLOR", "AGNI_COMPILER",
        "CRUX_COLOR", "CRUX_DIAGNOSTIC_STYLE", "CRUX_COMPILER")}
env.update(opts)
sha = lambda p: hashlib.sha256(p.read_bytes()).hexdigest()
runs, failures, checks = [], [], {}
data = dict(revision=args.revision, host=platform.platform(), cwd=str(cwd), env=opts,
            binaries={str(cli):sha(cli)}, runs=runs, failures=failures,
            fixtures={str(p):sha(p) for p in [*out.glob("*.agni"),cwd/"src/main.agni",cwd/"agni.toml"]},
            checks=checks)
def save():
    (out / "report.json").write_text(json.dumps(data, indent=2), encoding="utf-8")
def expect(label, yes):
    checks[label] = bool(yes)
    if not yes:
        failures.append(label)
    save()
def invoke(label, tool, params, want, extra=None):
    cmd = [str(tool), *map(str,params)]
    extra = extra or {}
    run = subprocess.run(cmd, cwd=cwd, env=dict(env, **extra), capture_output=True, timeout=90)
    runs.append(dict(label=label, cmd=cmd, rc=run.returncode, env=extra))
    (out / (label + ".stdout")).write_bytes(run.stdout)
    (out / (label + ".stderr")).write_bytes(run.stderr)
    expect(label + "-exit", run.returncode == want)
    return run.stdout.decode("utf-8"), run.stderr.decode("utf-8")
def machine(label, tool, params, want):
    a, b = invoke(label, tool, [*params, "--format", "json", "--color=always",
                                "--diagnostic-style=rich"], want)
    expect(label + "-no-ansi", "\033" not in a + b)
    return json.loads(a)
def standalone(name, *tail):
    return ["check", out / (name + ".agni"), *tail]
def rich(label, name, want, *tail):
    a, b = invoke(label, cli, standalone(name,"--color=never","--diagnostic-style=rich",*tail),want)
    expect(label + "-no-ansi", "\033" not in a + b)
    return b
rich_loan = rich("loan", "loan", 1)
expect("loan-one-line", rich_loan.count(loan) == 1)
expect("loan-help", all(x in rich_loan for x in ["E0202", "agni explain E0202",
       "Finish using the borrowed value", "[rule violation]"]))
expect("loan-origin", rich_loan.count("shared loan taken here") == 1)
for version in ("1.1","1.2"):
    j = machine("loan-"+version, cli, standalone("loan","--diagnostics-version",version),1)
    expect("shape-"+version, j["schema_version"] == version and j["diagnostics"][0]["code"] == "E0202")
for name in ("scalar", "multi"):
    j = machine(name+"-json", cli, standalone(name), 1)
    span = j["diagnostics"][0]["primary_span"]
    rich_text = rich(name, name, 1)
    if name == "scalar":
        expect("column-after-tab", span["start_line"] == 2 and span["start_column"] > scalar.index("\t")+1)
        prefix = scalar[:span["start_column"] - 1].replace("\t", "    ")
        expected = scalar.replace("\t", "    ") + "\n  | " + (" " * len(prefix)) + "^"
        expect("aligned-caret", expected in rich_text.replace("\r\n", "\n"))
    else:
        expect("multi-fixture", span["start_line"] < span["end_line"])
        coords = "{start_line}:{start_column}..{end_line}:{end_column}".format(**span)
        expect("end-coordinate", coords in rich_text)
for style in ("short", "plain"):
    a, b = invoke(style, cli, standalone("loan", "--color=never", "--diagnostic-style="+style), 1)
    expect("unchanged-"+style, "error E0202" in b and all(x not in a+b for x in ["\033","-->","agni explain"]))
for denied in (False,True):
    flags = ["--lint"] + (["--deny-warnings"] if denied else [])
    status = int(denied)
    label = "warn" + str(status)
    b = rich(label, "warn", status, *flags)
    expect(label+"-explain", "warning[W0925]" in b and "agni explain W0925" in b)
    expect(label+"-outcome", ("--deny-warnings" in b) == denied)
    j = machine(label+"-json", cli, standalone("warn", *flags), status)
    expect(label+"-severity", j["diagnostics"][0]["severity"] == "warning")
    params = ["check", "--manifest-path", cwd/"agni.toml", "--offline", *flags]
    a, b = invoke(label+"-proj", cli, [*params, "--diagnostic-style=rich"], status, {"NO_COLOR":"1"})
    expect(label+"-project", "W0925" in b and "\033" not in a+b and
           ("--deny-warnings" in b) == denied)
    pj = machine(label+"-project-json", cli, params, status)
    nested = json.loads(pj["compiler_report_json"])
    expect(label+"-nested", nested["diagnostics"][0]["severity"] == "warning" and
           nested["status"] == j["status"] and "\033" not in pj["compiler_report_json"])
for color in ("always","never"):
    a, b = invoke("option-"+color, cli, ["check", "--misspelled", "--color="+color,
                                          "--diagnostic-style=rich"], 1)
    expect("option-color-"+color, ("\033" in b) == (color == "always"))
    expect("option-help-"+color, "error[PKG0001]" in b and "agni --help" in b)
    a, b = invoke("source-"+color, cli, standalone("loan","--color="+color,"--diagnostic-style=rich"), 1)
    expect("source-color-"+color, ("\033" in b) == (color=="always"))
    expect("source-help-"+color, "agni explain E0202" in b)
pj = machine("project-bad-flag", cli, ["check", "--misspelled"], 1)
expect("bad-flag-json", pj["diagnostics"][0]["code"] == "PKG0001")
for style in ("short","plain"):
    a,b = invoke("option-"+style, cli, ["check","--misspelled","--color=never","--diagnostic-style="+style],1)
    expect("option-compact-"+style, "PKG0001: unknown option" in b and "help:" not in b and "\033" not in b)
print(len(runs), "runs,", len(checks), "checks,", len(failures), "failures", failures)
sys.exit(1 if failures else 0)
