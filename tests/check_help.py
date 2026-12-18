"""Portable check for the public Agni help contract. Run inside a fresh result directory."""
import argparse
import tempfile
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import subprocess
import tomllib

parser = argparse.ArgumentParser()
parser.add_argument("agni",type=Path)
parser.add_argument("out", type=Path, nargs="?")
parser.add_argument("--revision", default="local")
parser.add_argument("--features",type=Path,default=Path(__file__).resolve().parent.parent /
                    "features.toml")
args = parser.parse_args()
exe = args.agni.resolve(strict=True)
scratch = tempfile.TemporaryDirectory(prefix="agni-cli-") if not args.out else None
out = args.out.resolve() if args.out else Path(scratch.name) / "results"
out.mkdir()
cwd = out / "empty directory"
cwd.mkdir()
mode = args.features.resolve(strict=True)
verbs = tomllib.loads(mode.read_text(encoding="utf8"))["cli"]["commands"]
guides = ["files","projects","codegen","cache","output"]
env = {k:v for k,v in os.environ.items() if k not in
       ("AGNI_COLOR","NO_COLOR","CLICOLOR_FORCE","FORCE_COLOR","CRUX_COLOR",
        "AGNI_DIAGNOSTIC_STYLE","AGNI_COMPILER","CRUX_COMPILER")}
opts = dict(AGNI_DAEMON="off", AGNI_HOME=str(out/"home"), AGNI_CONFIG_DIR=str(out/"config"),
            AGNI_PROGRESS="never", TERM="xterm-256color")
env.update(opts)
sha = lambda p: hashlib.sha256(p.read_bytes()).hexdigest()
metadata=dict(binary=sha(exe),cwd=str(cwd),revision=args.revision,host=platform.platform(),
              env=opts,features=str(mode),inventory=sha(mode),runs=[],checks={},failures=[])
def save():
    (out/"report.json").write_text(json.dumps(metadata, indent=2)+"\n",encoding="utf8")
def check(key,value):
    if key in metadata["checks"]:
        raise ValueError(key)
    metadata["checks"][key]=bool(value)
    if not value:
        metadata["failures"].append(key)
    save()
def run(label,*params,rc=0,extra=None):
    cmd=[str(exe), *params]
    r=subprocess.run(cmd,cwd=cwd,env=dict(env,**(extra or {})),input=b"",
                     capture_output=True,timeout=30)
    for stream in ["stdout","stderr"]:
        (out/(label+"."+stream)).write_bytes(getattr(r,stream))
    metadata["runs"].append(dict(label=label,cmd=cmd,env=extra,rc=r.returncode))
    if rc is not None:
        check(label+"-exit",r.returncode==rc)
    return (r.stdout.decode("utf8").replace("\r\n","\n"),
            r.stderr.decode("utf8").replace("\r\n","\n"))
def plain(label,*params,**kwargs):
    a,b=run(label,*params,**kwargs)
    check(label+"-clean",bool(a) and not b and "\033" not in a)
    check(label+"-canonical",not re.search(r"\b(?:agnic|cruxc?)\b",a,re.I))
    return a
def strip(s):
    return re.sub(r"\033\[[0-9;]*m","",s)

top=plain("overview","--help")
check("overview-commands",all(re.search(r"\b"+re.escape(v)+r"\b",top) for v in verbs))
check("overview-controls",all(token in top for token in [
    "hello.agni","agni fmt [FILE|DIR|@LIST]...","--build-dir","--copy-to","AGNI_BUILD_DIR",
    "[build]","--quiet","--verbose","--color=","--diagnostic-style="]))
for i,argv in enumerate([[],["ui"],["-h"],["help"],["--help","--color=never"]]):
    check("equivalent"+str(i),plain("overview"+str(i),*argv)==top)
for name in verbs+guides:
    page=plain("topic-"+name,"help",name)
    check("content-"+name,"agni help "+name in page and "\nUsage\n" in page and
          "\nExamples\n" in page and "agni " in page)
    check("width-"+name,all(len(line)<=80 for line in page.splitlines()))
    if name in ("fmt","bind-c","help") or name in guides:
        continue
    check("same-"+name,plain("verb-"+name,name,"--help")==page)
    check("short-"+name,plain("short-"+name,name,"-h")==page)
check("formatter-contract","relative to the current directory" in plain("fmt","fmt","--help"))
check("binding-contract","chapter 25, Binding overlays" in plain("binding","bind-c","--help"))
for i,prefix in enumerate([["--help"],["help","test"],["capabilities","--help"]]):
    a,b=run("color"+str(i),*prefix,"--color=always")
    plain_text=plain("never"+str(i),*prefix,"--color=never")
    check("colored"+str(i),not b and "\033[" in a and strip(a)==plain_text)
    check("no-color"+str(i),plain("off"+str(i),*prefix,extra={"NO_COLOR":"1"})==plain_text)
    check("env"+str(i),plain("nocolor"+str(i),*prefix,"--color=never",
                              extra={"AGNI_COLOR":"always"})==plain_text)
for i,argv in enumerate([["help","unknown-topic"],["help","test","build"],
                         ["run","--help","--color=invalid"],["help","--unknown"]]):
    a,b=run("invalid"+str(i),*argv,rc=2)
    check("usage"+str(i),not a and "usage: agni help" in b and "error:" in b and "\033" not in b)
a,b=run("invalid-color","help","unknown-topic","--color=always",rc=2)
check("error-color",not a and "\033[" in b and "usage:" in strip(b))
check("no-project-generated",not list(cwd.iterdir()))
a,b=run("machine","capabilities","--format","json")
j=json.loads(a)
check("machine-clean",not b and "\033" not in a)
check("inventory",j["commands"]==verbs and j["schema_version"]=="2.0")
a,b=run("machine-error","check","--help","--format","json",rc=1)
check("machine-error-clean",not b and "\033" not in a and
      json.loads(a)["diagnostics"][0]["code"]=="PKG0001")
print(len(metadata["runs"]),"commands,",len(metadata["checks"]),"checks,",metadata["failures"])
raise SystemExit(int(bool(metadata["failures"])))
