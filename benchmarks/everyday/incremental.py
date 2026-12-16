"""Focused incremental comparison. Run on an idle host, with fresh output directories.

python benchmarks/everyday/incremental.py OUT --compiler first=PATH --compiler rc=PATH \
    --compiler candidate=PATH --reps 10
Run again with a different OUT and --verify for untimed correctness checks.
Each PATH names a release agnic executable. No imports, no everyday timing loop.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import random
import statistics
import subprocess
import time


def source(step):
    public = step in ("public", "instance")
    k = 3 if step in ("clean", "warm") else 4
    arg = ", y: i64" if public else ""
    extra = " + y" if public else ""
    lib = f"""module lib;
pub struct BoxVal<T> {{ pub val: T; }}
pub fn box_val<T>(v: T): BoxVal<T> {{ return BoxVal<T> {{ val: move v }}; }}
fn private_factor(): i64 {{ return {k}; }}
pub fn compute(x: i64{arg}): i64 {{ return x * private_factor(){extra}; }}
"""
    call = "10, 5" if public else "10"
    total = "let s = b.val as u64;"
    if step == "instance":
        total = "let more = lib::box_val<u64>(7); let s = (b.val as u64) + more.val;"
    main = f"""module main;
import lib;
fn main(): i32 {{
    let b = lib::box_val<i64>(lib::compute({call}));
    {total}
    return s as i32;
}}
"""
    return {"lib.agni": lib, "main.agni": main}


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def sequence(root, exe, opt, daemon, verify, log):
    src = root / "src"
    src.mkdir(parents=True)
    (root / "agni.toml").write_text('[package]\nname = "inc_ab"\nversion = "0.1.0"\n')
    output = root / ("app.exe" if os.name == "nt" else "app")
    env = dict(os.environ, AGNI_DAEMON_ID=hashlib.sha256(str(root).encode()).hexdigest()[:16],
               AGNI_STD_CACHE=str(root / "std"))
    base = [str(exe), str(src / "main.agni"), "--module-root", str(src), f"--opt-level={opt}",
            "-j", "1", "--daemon" if daemon else "--no-daemon"]
    try:
        for step, want in (("check", None), ("clean", 30), ("warm", 30), ("private", 40),
                           ("public", 45), ("instance", 52)):
            files = source("clean" if step == "check" else step)
            for name, content in files.items():
                dest = src / name
                if not dest.exists() or dest.read_bytes() != content.encode():
                    dest.write_bytes(content.encode())
            timings = root / (step + ".json")
            cmd = [*base, "--cache-root", str(root / ("check" if want is None else "cache")),
                   "--timings", str(timings)]
            cmd.insert(1, "check" if want is None else "build")
            if want is None:
                cmd.remove(f"--opt-level={opt}")
            else:
                cmd += ["-o", str(output)]
                if verify and not daemon:
                    cmd.append("--verify-incremental")
            start = time.perf_counter_ns()
            subprocess.run(cmd, cwd=root, env=env, check=True, stdout=subprocess.DEVNULL, timeout=60)
            elapsed = (time.perf_counter_ns() - start) / 1e6
            if want is not None:
                actual = subprocess.run([output], cwd=root, timeout=10).returncode
                if actual != want:
                    raise RuntimeError(f"{root} {step} returned {actual}, expected {want}")
                if verify and daemon:
                    clean = root / ("clean-" + output.name)
                    subprocess.run([str(exe), "build", *base[1:-1], "--no-daemon", "--no-incremental",
                                    "-o", clean], cwd=root, env=env, check=True, stdout=subprocess.DEVNULL)
                    if subprocess.run([clean], cwd=root, timeout=10).returncode != actual:
                        raise RuntimeError(f"{root} {step} clean output mismatch")
            obs = dict(run=root.name, step=step, command=cmd, sources={n: sha(src/n) for n in files},
                       timings=str(timings), output=want, size=output.stat().st_size if want else None)
            if not verify:
                obs["ms"] = elapsed
            print(json.dumps(obs), file=log, flush=True)
            yield step, elapsed
    finally:
        if daemon:
            subprocess.run([exe, "--daemon-stop"], cwd=root, env=env, stdout=subprocess.DEVNULL, timeout=15)


def stats(values):
    return dict(median=statistics.median(values), min=min(values), max=max(values),
                iqr=statistics.quantiles(values, method="inclusive")[2] -
                    statistics.quantiles(values, method="inclusive")[0])


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("out", type=Path)
    ap.add_argument("--compiler", action="append", required=True, metavar="LABEL=PATH")
    ap.add_argument("--reps", type=int, default=10)
    ap.add_argument("--verify", action="store_true")
    ap.add_argument("--o2-direct", action="store_true", help="repeat only the flagged O2 direct mode")
    args = ap.parse_args()
    compilers = {}
    for item in args.compiler:
        name, path = item.split("=", 1)
        if not name.isidentifier() or name in compilers:
            ap.error("use distinct compiler labels that are valid identifiers")
        compilers[name] = Path(path).resolve(strict=True)
    if args.reps < 5 and not args.verify:
        ap.error("at least five measured repetitions are required")
    out = args.out.resolve()
    out.mkdir(parents=True)
    (out / "inputs.json").write_text(json.dumps({k: [str(v), sha(v)] for k, v in compilers.items()}, indent=2))
    rng = random.Random(620)
    summary = {}
    with (out / "raw.jsonl").open("x") as log:
        modes = [(2, False), (2, True), (0, False), (0, True)]
        for opt, daemon in modes[:1] if args.o2_direct else modes:
            mode = f"O{opt}-" + ("daemon" if daemon else "direct")
            rows = {}
            for rep in ([0] if args.verify else range(-1, args.reps)):
                names = list(compilers)
                # Cycle positions, then reverse every complete round.
                r = rep % len(names)
                order = names[r:] + names[:r]
                if (rep // len(names)) % 2:
                    order.reverse()
                for name in order:
                    path = out / f"{mode}-{rep}-{name}"
                    for step, ms in sequence(path, compilers[name], opt, daemon, args.verify, log):
                        if rep >= 0:
                            rows.setdefault(step, {}).setdefault(name, []).append(ms)
            if args.verify:
                continue
            reference = next(iter(compilers))
            summary[mode] = {}
            for step, groups in rows.items():
                summary[mode][step] = {}
                for name, samples in groups.items():
                    delta = [x-y for x, y in zip(samples, groups[reference], strict=True)]
                    boots = sorted(statistics.median(rng.choices(delta, k=len(delta))) for _ in range(2000))
                    summary[mode][step][name] = dict(ms=stats(samples), paired_ms=stats(delta),
                                                    paired_median_ci95_ms=[boots[50], boots[1949]])
            (out / "summary.json").write_text(json.dumps(summary, indent=2))
            print(mode, summary[mode]["public"], flush=True)


if __name__ == "__main__":
    main()
