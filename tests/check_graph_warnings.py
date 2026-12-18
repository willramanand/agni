"""Offline locked fixture for project warning order. No registry, network, or companion tool."""
import argparse
import tempfile
import gzip
import hashlib
import importlib.util
import io
import json
import os
import platform
import re
import subprocess
import tarfile
from pathlib import Path
from unittest.mock import patch

p = argparse.ArgumentParser()
p.add_argument("agni", type=Path)
p.add_argument("out", type=Path, nargs="?")
p.add_argument("--revision", default="local")
p.add_argument("--registry-test", type=Path,
               default=Path(__file__).resolve().with_name("test_registry_cli.py"))
args = p.parse_args()
exe = args.agni.resolve(strict=True)
scratch = tempfile.TemporaryDirectory(prefix="agni-cli-") if not args.out else None
out = args.out.resolve() if args.out else Path(scratch.name) / "results"
out.mkdir()
home = out / "home"
config = out / "config"
config.mkdir()
cwd = out / "app"
(cwd / "src").mkdir(parents=True)
sha = lambda data: hashlib.sha256(data).hexdigest()
# Use the repository test fixture's Python tree hash. Its module-level build discovery reads
# build-directory variables at import only. No registry tests, server, or child tools run here.
ref = args.registry_test.resolve(strict=True)
spec = importlib.util.spec_from_file_location("registry_fixture", ref)
reg = importlib.util.module_from_spec(spec)
with patch.dict(os.environ, {"AGNI_BUILD_DIR":str(exe.parent)}):
    spec.loader.exec_module(reg)

url = "https://127.0.0.1:1"
folder = home / "registry" / sha(url.encode())[:24]
index = folder / "index" / "me" / "nu" / "menulib"
index.parent.mkdir(parents=True)
(folder / "config.json").write_text(json.dumps(dict(index=url+"/index", dl=url+"/archives",
                                                     api=url+"/api/v1")), encoding="utf-8")
lib = {"agni.toml": b'[package]\nname = "menulib"\nversion = "0.1.0"\nentry = "src/lib.agni"\n',
       "src/lib.agni": b'module menulib;\npub fn answer(): i32 { return 42; }\n'}
buf = io.BytesIO()
with tarfile.open(mode="w",fileobj=buf,format=tarfile.USTAR_FORMAT) as tf:
    for name, data in sorted(lib.items()):
        info = tarfile.TarInfo(name)
        info.size = len(data)
        tf.addfile(info, io.BytesIO(data))
raw = gzip.compress(buf.getvalue(),mtime=0)
with tarfile.open(mode="r:gz",fileobj=io.BytesIO(raw)) as tf:
    tree = reg.blake3_tree_checksum(tf)
archive = sha(raw)
(out/"archive.tar.gz").write_bytes(raw)
checkout = folder / "src" / ("menulib-0.1.0-" + archive[:12])
(checkout / "src").mkdir(parents=True)
for name,data in lib.items():
    (checkout / name).write_bytes(data)
def populate(yanked):
    row = dict(name="menulib", vers="0.1.0", cksum=archive, tree_blake3=tree,
               deps=[], features={"default":[]}, yanked=yanked)
    payload = (json.dumps(row) + "\n").encode()
    index.write_bytes(payload)
    (out / ("yanked.ndjson" if yanked else "original.ndjson")).write_bytes(payload)
populate(False)
(cwd / "agni.toml").write_bytes(
    b'[package]\nname = "demo"\nversion = "0.1.0"\nentry = "src/main.agni"\n'
    b'[dependencies]\nmenulib = "^0.1.0"\n')
(cwd / "src/main.agni").write_bytes(
    b'module main;\nimport std::io;\nimport menulib;\nfn main(): i32 {\n'
    b'    discard io::println("OUT-42");\n    discard io::eprintln("ERR-42");\n'
    b'    return menulib::answer();\n}\n')
opts = dict(AGNI_HOME=str(home), AGNI_CONFIG_DIR=str(config), AGNI_REGISTRY_URL=url,
            AGNI_DAEMON="off", AGNI_PROGRESS="never", AGNI_JOBS="1",
            AGNI_CACHE_DIR=str(out/"cache"), AGNI_STD_CACHE=str(out/"std"),
            AGNI_PARTITION_CACHE=str(out/"part"))
env = {k:v for k,v in os.environ.items() if not k.startswith(("AGNI_REGISTRY", "CRUX_REGISTRY"))
       and k not in ("AGNI_COMPILER", "CRUX_COMPILER", "AGNI_COLOR", "CRUX_COLOR",
                     "AGNI_BUILD_DIR", "CRUX_BUILD_DIR", "AGNI_DIAGNOSTIC_STYLE", "NO_COLOR")}
env.update(opts)
lock = cwd / "agni.lock"
report = dict(revision=args.revision, host=platform.platform(), exe=sha(exe.read_bytes()),
              fixture=sha(ref.read_bytes()), env=opts, cwd=str(cwd), archive=archive, tree=tree,
              runs=[], failures=[])
def save():
    (out/"report.json").write_text(json.dumps(report, indent=2),encoding="utf-8")
def check(test, label):
    if not test:
        report["failures"].append(label)
    save()
def run(label, command, *flags):
    cmd = [str(exe),command,"--offline"]
    if command != "fetch":
        cmd.append("--locked")
    cmd.extend(flags)
    r = subprocess.run(cmd,env=env,cwd=cwd,capture_output=True,timeout=150)
    for k in ("stdout","stderr"):
        (out/(label+"."+k)).write_bytes(getattr(r,k))
    report["runs"].append(dict(label=label,cmd=cmd,rc=r.returncode))
    check(r.returncode == (42 if command == "run" else 0), label+"-exit")
    if command != "fetch":
        check(sha(lock.read_bytes()) == report["lock"], label+"-lock")
    return (r.stdout.decode().replace("\r\n","\n"), r.stderr.decode().replace("\r\n","\n"))
run("seed","fetch")
if not lock.is_file() or report["failures"]:
    raise SystemExit(f"Offline fixture setup failed. See {out / 'seed.stderr'}")
report["lock"] = sha(lock.read_bytes())
populate(True)
warning = "locked registry package 'menulib' 0.1.0 is yanked"
for command in ("check","run"):
    for style,color,quiet in [("short","never",False),("rich","never",False),
                              ("rich","always",False),("rich","always",True)]:
        label = f"{command}-{style}-{color}" + ("-quiet" if quiet else "")
        a,b = run(label,command,"--diagnostic-style="+style, "--color="+color,
                  *(["--quiet"] if quiet else []))
        check(("\033" in b) == (color == "always" and not quiet), label+"-color")
        clean = re.sub(r"\x1b\[[0-9;]*m","",b)
        prefix = "warning (project): " if style == "rich" else "warning: "
        expected = "" if quiet else prefix + warning + "\n"
        if command == "run":
            expected += "ERR-42\n"
            check(a == "OUT-42\n",label+"-stdout")
        check(clean == expected, label+"-stderr")
    a,b = run(command+"-json", command, "--format","json","--color=always","--diagnostic-style=rich")
    envelope = json.loads(a)
    check(envelope["warnings"] == [warning],command+"-warnings-array")
    check(not b and "\033" not in a,command+"-json-clean")
    if command == "run":
        check(envelope["program_stdout"].splitlines() == ["OUT-42"],"json-program-stdout")
        check(envelope["program_stderr"].splitlines() == ["ERR-42"],"json-program-stderr")
print(len(report["runs"]), "commands, failures", report["failures"])
raise SystemExit(int(bool(report["failures"])))
