"""Verify a fresh CMake install of Agni. --release retains the verified stage for packaging."""
import argparse
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
from release_payload import VENDOR, staged_files  # noqa: E402
import vendor_c  # noqa: E402

SAMPLE = b"module m;\nfn f( a:i32 ) {   g(a); }\n"
PRETTY = b"module m;\nfn f(a: i32) {\n    g(a);\n}\n"


def verify(prefix, work, build=None):
    windows = os.name == "nt"
    entries = staged_files(prefix, windows, release=build is not None)
    if build is not None:
        for p, name in entries:
            if name.startswith(VENDOR + "/"):
                source = build / "vendor-stage" / p.relative_to(prefix / VENDOR)
                if source.read_bytes() != p.read_bytes():
                    raise ValueError(f"staged vendor data differs from build: {name}")

    tool = prefix / "bin" / ("agni.exe" if windows else "agni")
    env = dict(os.environ, AGNI_DAEMON="off", AGNI_HOME=str(work / "home"),
               AGNI_STD_CACHE=str(work / "std-cache"), AGNI_PARTITION_CACHE=str(work / "partitions"))
    env.pop("AGNI_FMT_ENGINE", None)

    def run(*args, data=b"", want=0, engine=None):
        result = subprocess.run([tool, *args], cwd=work, input=data, capture_output=True,
                                env=dict(env, AGNI_FMT_ENGINE=engine) if engine else env, timeout=300)
        if result.returncode != want:
            raise ValueError(f"{args}: exit {result.returncode}, expected {want}: "
                             f"{result.stdout[:400]!r} {result.stderr[:400]!r}")
        return result.stdout

    caps = json.loads(run("capabilities", "--format", "json"))
    if caps.get("component") != "agni" or caps.get("compiler") != "agni":
        raise ValueError("expected a unified Agni installation")
    fmt = ["fmt", "--stdin", "--stdin-filepath", str(work / "sample.agni")]
    for engine in (None, "agni", "cxx"):
        if run(*fmt, data=SAMPLE, engine=engine) != PRETTY:
            raise ValueError(f"unexpected formatted bytes for engine {engine}")
    run(*fmt, "--check", data=SAMPLE, want=1)
    run(*fmt, "--check", data=PRETTY)
    run(*fmt, data=b"module m;\nfn f( {", want=2)

    src = work / "probe.agni"
    src.write_text("module probe;\nimport std::math;\npub fn pi(): f64 { return math::PI; }\n", encoding="utf-8")
    check = ["check", src, "--format", "json"]
    run(*check)
    # A second process with the same caches must not silently find a checkout copy.
    std = prefix / "share/agni/stdlib"
    hidden = std.with_name("stdlib.absent")
    std.rename(hidden)
    try:
        failure = json.loads(run(*check, want=1))
        if not any(d["code"] == "E0110" for d in failure.get("diagnostics", [])):
            raise ValueError(f"expected a missing module diagnostic, got {failure}")
    finally:
        hidden.rename(std)
    run(*check)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("cmake")
    parser.add_argument("build_dir", type=Path)
    parser.add_argument("prefix", type=Path)
    parser.add_argument("--config", default="")
    parser.add_argument("--release", action="store_true", help="require full vendor stage and retain a fresh prefix")
    args = parser.parse_args()
    try:
        root = args.prefix.absolute()
        # The release uses the verified tree directly. Repeated CTests get a private child.
        root.mkdir(parents=True, exist_ok=not args.release)
        with tempfile.TemporaryDirectory(dir=None if args.release else root, prefix="agni-stage-") as td:
            work = Path(td)
            prefix = root if args.release else work / "prefix"
            install = [args.cmake, "--install", str(args.build_dir), "--prefix", str(prefix)]
            if args.config:
                install += ["--config", args.config]
            subprocess.run(install, check=True, timeout=300)
            verify(prefix, work, args.build_dir if args.release else None)
            print(f"stage-install: verified {prefix}")
    except (OSError, ValueError, vendor_c.Refused, subprocess.SubprocessError) as exc:
        print(f"stage-install: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
