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
p.add_argument("--registry-test", type=Path, default=None)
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
ref = Path(__file__).resolve()

_IV = (
    0x6A09E667, 0xBB67AE85, 0x3C6EF372, 0xA54FF53A,
    0x510E527F, 0x9B05688C, 0x1F83D9AB, 0x5BE0CD19,
)
_PERM = (2, 6, 3, 10, 7, 0, 4, 13, 1, 11, 12, 5, 9, 14, 15, 8)
_M32 = 0xFFFFFFFF


def _rotr32(v: int, n: int) -> int:
    return ((v >> n) | (v << (32 - n))) & _M32


def _g(st: list[int], a: int, b: int, c: int, d: int, mx: int, my: int) -> None:
    st[a] = (st[a] + st[b] + mx) & _M32
    st[d] = _rotr32(st[d] ^ st[a], 16)
    st[c] = (st[c] + st[d]) & _M32
    st[b] = _rotr32(st[b] ^ st[c], 12)
    st[a] = (st[a] + st[b] + my) & _M32
    st[d] = _rotr32(st[d] ^ st[a], 8)
    st[c] = (st[c] + st[d]) & _M32
    st[b] = _rotr32(st[b] ^ st[c], 7)


def _compress(cv: list[int], block: bytes, counter: int, block_len: int, flags: int) -> list[int]:
    m = [int.from_bytes(block[4 * i : 4 * (i + 1)], "little") for i in range(16)]
    st = [
        cv[0], cv[1], cv[2], cv[3], cv[4], cv[5], cv[6], cv[7],
        _IV[0], _IV[1], _IV[2], _IV[3],
        counter & _M32, (counter >> 32) & _M32, block_len, flags,
    ]
    for rnd in range(7):
        _g(st, 0, 4, 8, 12, m[0], m[1])
        _g(st, 1, 5, 9, 13, m[2], m[3])
        _g(st, 2, 6, 10, 14, m[4], m[5])
        _g(st, 3, 7, 11, 15, m[6], m[7])
        _g(st, 0, 5, 10, 15, m[8], m[9])
        _g(st, 1, 6, 11, 12, m[10], m[11])
        _g(st, 2, 7, 8, 13, m[12], m[13])
        _g(st, 3, 4, 9, 14, m[14], m[15])
        if rnd < 6:
            m = [m[_PERM[i]] for i in range(16)]
    for i in range(8):
        st[i] ^= st[i + 8]
        st[i + 8] ^= cv[i]
    return st


def blake3_hash(data: bytes) -> str:
    chunk_start, chunk_end, parent, root = 1, 2, 4, 8
    chunk_cvs: list[list[int]] = []
    pos = 0
    chunk_idx = 0
    while True:
        chunk = data[pos : pos + 1024]
        cv = list(_IV)
        blocks = max(1, (len(chunk) + 63) // 64)
        for bi in range(blocks):
            blk = chunk[bi * 64 : (bi + 1) * 64]
            fl = (chunk_start if bi == 0 else 0) | (chunk_end if bi == blocks - 1 else 0)
            if len(data) <= 1024 and bi == blocks - 1:
                fl |= root
            padded = blk.ljust(64, b"\x00")
            words = _compress(cv, padded, chunk_idx, len(blk), fl)
            cv = words[:8]
        chunk_cvs.append(cv)
        pos += 1024
        chunk_idx += 1
        if pos >= len(data):
            break
    while len(chunk_cvs) > 1:
        nxt: list[list[int]] = []
        for i in range(0, len(chunk_cvs), 2):
            if i + 1 < len(chunk_cvs):
                blk = b"".join(w.to_bytes(4, "little") for w in (chunk_cvs[i] + chunk_cvs[i + 1]))
                fl = parent | (root if len(chunk_cvs) == 2 else 0)
                nxt.append(_compress(list(_IV), blk, 0, 64, fl)[:8])
            else:
                nxt.append(chunk_cvs[i])
        chunk_cvs = nxt
    return b"".join(w.to_bytes(4, "little") for w in chunk_cvs[0]).hex()


def blake3_tree_checksum(tf: tarfile.TarFile) -> str:
    entries: list[tuple[str, bytes]] = []
    for m in tf.getmembers():
        if m.isfile():
            f = tf.extractfile(m)
            entries.append((m.name, f.read() if f else b""))
    entries.sort(key=lambda kv: kv[0])
    buf = bytearray(b"agni-git-tree-1\n")
    for name, raw in entries:
        buf.extend(name.encode("utf-8"))
        buf.append(0)
        buf.extend(str(len(raw)).encode("ascii"))
        buf.append(0)
        buf.extend(raw)
    return blake3_hash(bytes(buf))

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
    tree = blake3_tree_checksum(tf)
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
