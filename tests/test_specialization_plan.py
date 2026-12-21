"""Pin generic destructor closure, placement and deterministic worker output."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile


SOURCE = """module main;
struct Marker {}
struct Holder<T> { item: T; n: i32; }
drop fn Holder(self: &mut Self) { new Marker {}; }
fn leaf<T>(x: T): i32 { let b = Holder<T> { item: move x, n: 6 }; return b.n; }
fn relay<T>(x: T): i32 { return leaf(move x) + 1; }
fn dead<T>(x: T): i32 { return leaf(move x); }
fn main(): i32 {
    let a: u8 = 9;
    let b: u16 = 10;
    return relay(a) + relay(b) + relay(a) + 21;
}
"""


def build(executable, root, name, jobs, placement):
    cache = root / name
    report = root / f"{name}.json"
    output = root / (name + ".exe" if os.name == "nt" else name + ".out")
    env = dict(os.environ, AGNI_DAEMON="off", AGNI_STD_CACHE="off",
               AGNI_INTERNAL_PARTITION_MEMO="off", AGNI_INTERNAL_INSTANCES=placement,
               AGNI_INTERNAL_INSTANCE_VERDICT_REPORT=str(report),
               AGNI_INSTANCE_VERDICT_CACHE=str(root / "verdict"))
    subprocess.run([executable, "build", root / "main.agni", "--cache-root", cache,
                    "-o", output, "-j", str(jobs)], env=env, check=True, timeout=120)
    run = subprocess.run([output], capture_output=True, timeout=20)
    if (run.returncode, run.stdout, run.stderr) != (42, b"", b""):
        raise AssertionError((name, run.returncode, run.stdout, run.stderr))
    verdict = json.loads(report.read_text(encoding="utf-8"))
    expected = {
        f"agni_fn_main${fn}(N{len(arg)}:{arg})"
        for fn in ("relay", "leaf", "$drop.Holder")
        for arg in ("u8", "u16")
    }
    if set(verdict["instances"]) != expected or verdict["total_instances"] != len(expected):
        raise AssertionError((name, verdict))
    label = "new" if name == "serial" else "reused"
    if verdict[label] != len(expected) or set(verdict["instances"].values()) != {label}:
        raise AssertionError((name, verdict))
    metadata, = cache.rglob("metadata.json")
    units = json.loads(metadata.read_text(encoding="utf-8"))["cgus"]
    names = ["main", "<instances>"] if placement == "owned" else ["main"]
    if [unit["name"] for unit in units] != names:
        raise AssertionError((name, units))
    return list(verdict["instances"]), [(unit["key"], unit["digest"]) for unit in units]


def main(executable):
    with tempfile.TemporaryDirectory(prefix="agni-specialization-") as directory:
        root = Path(directory)
        (root / "main.agni").write_text(SOURCE, encoding="utf-8")
        serial = build(executable, root, "serial", 1, "owned")
        parallel = build(executable, root, "parallel", 2, "owned")
        if serial != parallel:
            raise AssertionError((serial, parallel))
        build(executable, root, "copies", 2, "copies")


if __name__ == "__main__":
    main(Path(sys.argv[1]).resolve())
