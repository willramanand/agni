"""Focused incremental comparison. Run on an idle host, with fresh output directories.

python benchmarks/everyday/incremental.py OUT --compiler first=PATH --compiler rc=PATH \
    --compiler candidate=PATH --reference first --reps 10 --wait-idle 12
With --wait-idle, sample host load before each compiler sequence, outside the timed
region. Record all samples, including a failed load check. Each sequence includes
all five builds so the probe never runs between a private and a public edit.
Ordinary runs measure wall time only. Use fresh directories with --counters for
work accounting or --verify for clean comparisons. Neither reports wall samples.
Keep the same compiler order to match repetitions. A warmup has index -1.
Each PATH names a release agni executable. No imports, no everyday timing loop.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import random
import statistics
import subprocess
import sys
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


def environment(root):
    # Keep the toolchain, isolate cache state and exclude inherited verification
    # switches and internal test instrumentation even for ordinary wall runs.
    env = {k: v for k, v in os.environ.items()
           if not k.upper().startswith(("CRUX_", "AGNI_")) or k.upper() in {
               "AGNI_LLVM_LIBRARY", "AGNI_LIBCLANG", "AGNI_CLANG", "AGNI_LLD",
               "AGNI_LLVM_AR", "AGNI_LLVM_SYMBOLIZER"}}
    return dict(env, AGNI_HOME=str(root / "home"),
                AGNI_DAEMON_ID=hashlib.sha256(str(root).encode()).hexdigest()[:16],
                AGNI_STD_CACHE=str(root / "std"), AGNI_PARTITION_CACHE=str(root / "partition"))


def is_linux_target(target):
    if target:
        return target.startswith("linux-")
    return os.name != "nt"


def is_foreign_target(target):
    if not target:
        return False
    import platform
    machine = platform.machine().lower()
    host_arch = "arm64" if machine in ("aarch64", "arm64") else "x64"
    host_os = "windows" if os.name == "nt" else ("macos" if sys.platform == "darwin" else "linux")
    return target != f"{host_os}-{host_arch}"


def run_target_command(output, *, runner=None, target_sysroot=None):
    if runner == "qemu-user":
        if os.name == "nt":
            raise RuntimeError("qemu-user runner is supported on Linux hosts only")
        if not target_sysroot:
            raise RuntimeError("--runner qemu-user requires --target-sysroot")
        return ["qemu-aarch64", "-L", str(target_sysroot), str(output)]
    return [str(output)]


def sequence(root, exe, opt, daemon, kind, log, *, target=None, target_sdk=None,
             runner=None, target_sysroot=None):
    src = root / "src"
    src.mkdir(parents=True)
    (root / "agni.toml").write_text('[package]\nname = "inc_ab"\nversion = "0.1.0"\n')
    exe_suffix = "" if is_linux_target(target) else (".exe" if os.name == "nt" else "")
    output = root / ("app" + exe_suffix)
    foreign = is_foreign_target(target)
    can_exec = (not foreign) or (runner == "qemu-user")
    env = environment(root)
    verify = kind == "verify"
    base = [str(exe), str(src / "main.agni"), "--module-root", str(src), f"--opt-level={opt}",
            "-j", "1", "--daemon" if daemon else "--no-daemon"]
    if target:
        base += ["--target", target]
    if target_sdk:
        base += ["--target-sdk", str(target_sdk)]
    try:
        for step, want in (("check", None), ("clean", 30), ("warm", 30), ("private", 40),
                           ("public", 45), ("instance", 52)):
            files = source("clean" if step == "check" else step)
            for name, content in files.items():
                dest = src / name
                if not dest.exists() or dest.read_bytes() != content.encode():
                    dest.write_bytes(content.encode())
            timings = root / (step + ".json")
            cmd = [*base, "--cache-root", str(root / ("check" if want is None else "cache"))]
            if kind == "counters":
                cmd += ["--timings", str(timings)]
            cmd.insert(1, "check" if want is None else "build")
            if want is None:
                cmd.remove(f"--opt-level={opt}")
            else:
                cmd += ["-o", str(output)]
                if verify and not daemon:
                    cmd.append("--verify-incremental")
            start = time.perf_counter_ns() if kind == "wall" else None
            result = subprocess.run(cmd, cwd=root, env=env, check=True, timeout=60,
                                    stdout=subprocess.DEVNULL, stderr=subprocess.PIPE if verify else None)
            elapsed = (time.perf_counter_ns() - start) / 1e6 if start is not None else None
            obs = dict(run=root.name, step=step, kind=kind, command=cmd,
                       target=target, target_sdk=str(target_sdk) if target_sdk else None,
                       runner=runner, sources={n: sha(src/n) for n in files}, output=want)
            if kind == "counters":
                obs["timings"] = str(timings)
                obs["objects"] = {str(p.relative_to(root)): p.stat().st_size
                                  for p in (root / "cache").rglob("*") if p.suffix in (".obj", ".o")}
            if want is not None:
                if can_exec:
                    actual = subprocess.run(
                        run_target_command(output, runner=runner, target_sysroot=target_sysroot),
                        cwd=root, timeout=10,
                    ).returncode
                    if actual != want:
                        raise RuntimeError(f"{root} {step} returned {actual}, expected {want}")
                else:
                    actual = None
                    obs["run_skipped"] = "cross-target-no-runner"
                if verify and daemon:
                    clean = root / ("clean-" + output.name)
                    shadow = root / ("shadow-" + step)
                    clean_cmd = [str(exe), "build", *base[1:-1], "--no-daemon", "--no-incremental",
                                 "--cache-root", str(shadow / "cache"), "-o", str(clean)]
                    rerun = subprocess.run(clean_cmd, cwd=root, env=environment(shadow), check=True,
                                           stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, timeout=60)
                    if can_exec:
                        clean_rc = subprocess.run(
                            run_target_command(clean, runner=runner, target_sysroot=target_sysroot),
                            cwd=root, timeout=10,
                        ).returncode
                        if clean_rc != actual:
                            raise RuntimeError(f"{root} {step} clean output mismatch")
                    if result.stderr != rerun.stderr:
                        raise RuntimeError(f"{root} {step} clean diagnostics mismatch: "
                                           f"{result.stderr!r} vs {rerun.stderr!r}")
                    obs.update(clean_command=clean_cmd, binary_sha256=sha(output),
                               clean_sha256=sha(clean), stderr_equal=True)
            obs["size"] = output.stat().st_size if want is not None else None
            if elapsed is not None:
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
    ap.add_argument("--reference", help="compiler label for paired wall-time deltas")
    modes = ap.add_mutually_exclusive_group()
    modes.add_argument("--verify", dest="kind", action="store_const", const="verify",
                       help="compare builds with clean results outside timing")
    modes.add_argument("--counters", dest="kind", action="store_const", const="counters",
                       help="collect --timings records outside wall-time measurements")
    ap.set_defaults(kind="wall")
    ap.add_argument("--o2-direct", action="store_true", help="repeat only the flagged O2 direct mode")
    ap.add_argument("--wait-idle", type=int, help="wait for CPU use at or below this percentage")
    ap.add_argument("--max-wait", type=int, default=90, help="seconds to wait for a quiet host")
    ap.add_argument("--quiet-cpu", type=int, default=25, help="reject load above this percentage")
    ap.add_argument("--target", help="explicit target profile (e.g. linux-x64, linux-arm64)")
    ap.add_argument("--target-sdk", type=Path, help="explicit target SDK root directory")
    ap.add_argument("--runner", choices=("qemu-user",), help="explicit runner for foreign-target verification")
    ap.add_argument("--target-sysroot", type=Path, help="target sysroot path for --runner qemu-user")
    args = ap.parse_args()
    target_sdk = args.target_sdk.resolve() if args.target_sdk else None
    if target_sdk is not None and not target_sdk.is_dir():
        ap.error(f"--target-sdk directory not found: {target_sdk}")
    target_sysroot = args.target_sysroot.resolve() if args.target_sysroot else None
    if args.runner == "qemu-user" and (target_sysroot is None or not target_sysroot.is_dir()):
        ap.error("--runner qemu-user requires an existing --target-sysroot directory")
    if args.wait_idle is not None:
        if not 0 <= args.wait_idle <= args.quiet_cpu <= 100 or args.max_wait < 0:
            ap.error("require 0 <= wait-idle <= quiet-cpu <= 100 and nonnegative max-wait")
        sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "scripts"))
        import benchmark_builds
    compilers = {}
    for item in args.compiler:
        name, path = item.split("=", 1)
        if not name.isidentifier() or name in compilers:
            ap.error("use distinct compiler labels that are valid identifiers")
        compilers[name] = Path(path).resolve(strict=True)
    if args.kind == "wall" and args.reference is None:
        ap.error("choose a --reference from the supplied compiler labels")
    if args.reference is not None and args.reference not in compilers:
        ap.error("unknown --reference")
    if args.kind == "wall" and args.reps < 5:
        ap.error("at least five measured repetitions are required")
    if args.reps < 1:
        ap.error("--reps must be positive")
    out = args.out.resolve()
    out.mkdir(parents=True)
    (out / "inputs.json").write_text(json.dumps({k: [str(v), sha(v)] for k, v in compilers.items()}, indent=2))
    (out / "plan.json").write_text(json.dumps(dict(kind=args.kind, reference=args.reference,
        compilers=list(compilers), jobs=1, reps=1 if args.kind == "verify" else args.reps,
        target=args.target, target_sdk=str(target_sdk) if target_sdk else None,
        runner=args.runner, o2_direct=args.o2_direct, wait_idle=args.wait_idle, max_wait=args.max_wait,
        quiet_cpu=args.quiet_cpu, bootstrap_seed=620, harness_sha256=sha(Path(__file__))), indent=2))
    rng = random.Random(620)
    summary = {}
    with (out / "raw.jsonl").open("x") as log:
        modes = [(2, False), (2, True), (0, False), (0, True)]
        for opt, daemon in modes[:1] if args.o2_direct else modes:
            mode = f"O{opt}-" + ("daemon" if daemon else "direct")
            rows = {}
            for rep in ([0] if args.kind == "verify" else range(-1, args.reps)):
                names = list(compilers)
                # Cycle positions, then reverse every complete round.
                r = rep % len(names)
                order = names[r:] + names[:r]
                if (rep // len(names)) % 2:
                    order.reverse()
                for name in order:
                    path = out / f"{mode}-{rep}-{name}"
                    if args.wait_idle is not None:
                        load = benchmark_builds.gate(args)
                        with (out / "load.jsonl").open("a") as samples:
                            print(json.dumps(dict(run=path.name, time_ns=time.time_ns(), **load)), file=samples)
                        if load["contended"] or load.get("cpu_percent") is None:
                            raise RuntimeError(f"no quiet load reading for {path.name}: {load}")
                    for step, ms in sequence(
                        path, compilers[name], opt, daemon, args.kind, log,
                        target=args.target, target_sdk=target_sdk,
                        runner=args.runner, target_sysroot=target_sysroot,
                    ):
                        if rep >= 0 and ms is not None:
                            rows.setdefault(step, {}).setdefault(name, []).append(ms)
            if args.kind != "wall":
                continue
            reference = args.reference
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
