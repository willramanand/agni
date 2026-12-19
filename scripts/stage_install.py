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


def verify_native(tool, work):
    """Build from a clean directory with the installed driver and host LLVM/SDK only."""
    work.mkdir()
    windows = os.name == "nt"
    env = {k: v for k, v in os.environ.items() if not k.upper().startswith("AGNI_")}
    for key in ("AGNI_LLVM_LIBRARY", "AGNI_LIBCLANG", "AGNI_CLANG", "AGNI_LLD",
                "AGNI_LLVM_AR", "AGNI_LLVM_SYMBOLIZER"):
        if key in os.environ:
            env[key] = os.environ[key]
    if windows:
        for name in ("LIB", "LIBPATH", "INCLUDE", "VCToolsInstallDir", "WindowsSdkDir", "VCINSTALLDIR"):
            env.pop(name, None)
    env.update(AGNI_DAEMON="off", AGNI_HOME=str(work / "home"),
               AGNI_STD_CACHE=str(work / "std-cache"), AGNI_PARTITION_CACHE=str(work / "parts"))
    env["PATH"] = str(Path(os.environ["SystemRoot"]) / "System32") if windows else "/usr/bin:/bin"

    def invoke(*args, want=0, override=None):
        result = subprocess.run([tool, *args], cwd=work, env={**env, **(override or {})},
                                stdin=subprocess.DEVNULL, capture_output=True, timeout=300)
        if result.returncode != want:
            raise ValueError(f"installed {args}: exit {result.returncode}, expected {want}: "
                             f"{result.stdout[:500]!r} {result.stderr[:500]!r}")
        return result

    src = work / "native.agni"
    src.write_text("module main;\nimport std::math;\nfn main(): i32 { "
                   "if (math::PI > 3.0) { return 42; } return 1; }\n", encoding="utf-8")
    out = work / ("probe.exe" if windows else "probe")
    build = ("build", src, "-o", out, "--format", "json")
    invoke(*build)
    program = subprocess.run([out], cwd=work, env=env, stdin=subprocess.DEVNULL,
                             capture_output=True, timeout=30)
    if program.returncode != 42:
        raise ValueError(f"unexpected native result {program.returncode}: {program.stderr[:400]!r}")

    # A regular file in cwd must never be a relative tool override. The same output
    # and warm caches must not suppress diagnostics when a requested tool is missing.
    relative = out.name
    for name in ("AGNI_LLVM_LIBRARY", "AGNI_CLANG", "AGNI_LLD"):
        for bad in (relative, str(work / "absent-tool")):
            result = invoke(*build, want=1, override={name: bad})
            issues = json.loads(result.stdout).get("diagnostics", [])
            if not any(d.get("code") == "E9000" and name in d.get("message", "") for d in issues):
                raise ValueError(f"{name}: missing tool refusal expected, got {issues}")
    invoke(*build)

    # Exercise both loaders and llvm-ar / lld-link /lib. Use distinct outputs so
    # generated declarations cannot satisfy the missing-library control.
    app = work / "native-project"
    invoke("new", app)
    source = app / "calc"
    source.mkdir()
    header = source / "calc.h"
    header.write_text("int native_add(int a, int b);\n", encoding="utf-8")
    system_headers = "#include <stdio.h>\n#include <vcruntime.h>\n" if windows else ""
    (source / "calc.c").write_text(system_headers + '#include "calc.h"\nint native_add(int a, int b) '
                                   "{ return a + b; }\n", encoding="utf-8")
    bind = ("bind-c", "--header", header, "--module", "native_ffi", "--target",
            "windows-x64" if windows else "linux-x64", "--out")
    refused = invoke(*bind, work / "invalid.agni", want=1, override={"AGNI_LIBCLANG": relative})
    if b"AGNI_LIBCLANG must be an absolute path" not in refused.stderr:
        raise ValueError(f"relative AGNI_LIBCLANG was not refused: {refused.stderr[:400]!r}")
    invoke(*bind, work / "bindings.agni", "--clang-builtins")
    invoke(*bind, work / "fallback.agni", "--force-clang-fallback")
    for generated in ("bindings.agni", "fallback.agni"):
        if b"native_add" not in (work / generated).read_bytes():
            raise ValueError(f"missing native_add in {generated}")
    manifest = app / "agni.toml"
    with manifest.open("a", encoding="utf-8") as stream:
        stream.write('\n[c-source.calc]\npath = "calc"\nfiles = ["calc.c"]\n'
                     'headers = ["calc.h"]\nmodule = "calc"\n')
    (app / "src/main.agni").write_text(
        "module main;\nimport calc;\nfn main(): i32 { "
        "unsafe { return calc::native_add(20, 22); } }\n", encoding="utf-8")
    project = ("run", "--offline", "--manifest-path", manifest)
    invoke(*project, want=42)
    invoke(*project, "--release", "--locked", want=42)
    invoke(*project, "--locked", want=42)


def verify(prefix, work, build=None, native=False, *, expected_version=None):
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

    if expected_version is not None:
        actual = run("--version").decode("utf-8").strip()
        if actual != f"agni {expected_version}":
            raise ValueError(f"expected agni {expected_version}, got {actual!r}")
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
    if native or build is not None:
        verify_native(tool, work / "native smoke")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("cmake")
    parser.add_argument("build_dir", type=Path)
    parser.add_argument("prefix", type=Path)
    parser.add_argument("--config", default="")
    parser.add_argument("--release", action="store_true", help="require full vendor stage and retain a fresh prefix")
    parser.add_argument("--native", action="store_true",
                        help="require native LLVM, linker and C interop smoke tests (implied by --release)")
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
            verify(prefix, work, args.build_dir if args.release else None, native=args.native)
            print(f"stage-install: verified {prefix}")
    except (OSError, ValueError, vendor_c.Refused, subprocess.SubprocessError) as exc:
        print(f"stage-install: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
