"""Verify a fresh CMake install of Agni. --release retains the verified stage for packaging."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import shutil
import stat
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
from release_payload import (  # noqa: E402
    PORTABLE_HOST_FILES_SCHEMA,
    PORTABLE_HOST_SLUGS,
    PORTABLE_TOOLCHAIN_SCHEMA,
    ROOT,
    VENDOR,
    detect_binary_machine,
    portable_staged_files,
    staged_files,
    target_is_windows,
)
import vendor_c  # noqa: E402

SAMPLE = b"module m;\nfn f( a:i32 ) {   g(a); }\n"
PRETTY = b"module m;\nfn f(a: i32) {\n    g(a);\n}\n"


def detect_host_target() -> str:
    machine = platform.machine().lower()
    if machine in ("x86_64", "amd64", "x64"):
        arch = "x64"
    elif machine in ("arm64", "aarch64"):
        arch = "arm64"
    else:
        arch = machine
    if sys.platform.startswith("win"):
        return f"windows-{arch}"
    if sys.platform == "darwin":
        return f"macos-{arch}"
    if sys.platform.startswith("linux"):
        return f"linux-{arch}"
    raise ValueError(f"unsupported host platform: {sys.platform} ({machine})")


def verify_native(tool, work, *, target=None):
    """Build from a clean directory with the installed driver and host LLVM/SDK only."""
    work.mkdir()
    host_target = target or detect_host_target()
    windows = target_is_windows(host_target)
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
    bind = ("bind-c", "--header", header, "--module", "native_ffi", "--target", host_target, "--out")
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


def clean_agni_env(work, prefix_name="home"):
    env = {k: v for k, v in os.environ.items() if not k.upper().startswith("AGNI_")}
    env.update(AGNI_DAEMON="off", AGNI_HOME=str(work / prefix_name),
               AGNI_STD_CACHE=str(work / f"{prefix_name}-std-cache"),
               AGNI_PARTITION_CACHE=str(work / f"{prefix_name}-partitions"))
    return env


def build_std_index(prefix, work):
    windows = os.name == "nt"
    tool = prefix / "bin" / ("agni.exe" if windows else "agni")
    out_dir = prefix / "share/agni/agents"
    out_dir.mkdir(parents=True, exist_ok=True)
    env = clean_agni_env(work, "index-home")
    result = subprocess.run([tool, "api", "--emit-std-index", "--out-dir", out_dir], cwd=work,
                            env=env, stdin=subprocess.DEVNULL, capture_output=True, timeout=300)
    if result.returncode != 0:
        raise ValueError(f"api --emit-std-index failed (exit {result.returncode}): "
                         f"{result.stdout[:400]!r} {result.stderr[:400]!r}")
    manifest_path = out_dir / "bundle.json"
    if not manifest_path.is_file():
        raise ValueError(f"missing agent bundle manifest: {manifest_path}")
    bundle = json.loads(manifest_path.read_text(encoding="utf-8"))
    if not isinstance(bundle, dict) or not isinstance(bundle.get("files"), dict):
        raise ValueError(f"invalid agent bundle manifest: {manifest_path}")
    for name in ("std-index.json", "std-coverage.json"):
        path = out_dir / name
        if not path.is_file():
            raise ValueError(f"api --emit-std-index did not emit {name}")
        data = path.read_bytes()
        if not data:
            raise ValueError(f"api --emit-std-index emitted empty {name}")
        bundle["files"][name] = {
            "bytes": len(data),
            "sha256": hashlib.sha256(data).hexdigest(),
        }
    manifest_path.write_bytes(
        (json.dumps(bundle, indent=2, sort_keys=True, ensure_ascii=False) + "\n").encode("utf-8")
    )


def verify(prefix, work, build=None, native=False, *, expected_version=None, target=None):
    host_target = target or detect_host_target()
    windows = target_is_windows(host_target)
    entries = staged_files(
        prefix,
        windows,
        release=build is not None,
        target=host_target,
        require_binary=build is not None or native,
    )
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

    query_env = clean_agni_env(work, "query-home")

    def run_query(*args):
        result = subprocess.run([tool, *args], cwd=work, input=b"", capture_output=True,
                                env=query_env, timeout=300)
        if result.returncode != 0:
            raise ValueError(f"query {args}: exit {result.returncode}: "
                             f"{result.stdout[:400]!r} {result.stderr[:400]!r}")
        return result.stdout

    for args in (
        ("guide", "--format", "json"),
        ("examples", "--format", "json"),
        ("explain", "E0202", "--format", "json"),
        ("api", "std::fs::read_to_string", "--format", "json"),
        ("search", "read text file", "--format", "json"),
        ("context", "--format", "json"),
    ):
        parsed = json.loads(run_query(*args))
        if not isinstance(parsed, dict) or parsed.get("status") != "ok":
            raise ValueError(f"expected status=ok JSON object for {args}, got {parsed!r}")

    agents_template = run_query("guide", "--template", "agents").replace(b"\r\n", b"\n")
    if not agents_template:
        raise ValueError("guide --template agents returned empty output")
    plain_app = work / "plain-app"
    run_query("new", plain_app)
    if (plain_app / "AGENTS.md").exists():
        raise ValueError("plain agni new unexpectedly created AGENTS.md")
    agents_app = work / "agents-app"
    run_query("new", "--agents", agents_app)
    agents_md = agents_app / "AGENTS.md"
    if not agents_md.is_file() or agents_md.read_bytes().replace(b"\r\n", b"\n") != agents_template:
        raise ValueError("agni new --agents did not write AGENTS.md matching guide --template agents")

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
        api_out = json.loads(run_query("api", "std::fs::read_to_string", "--format", "json"))
        if (not isinstance(api_out, dict) or api_out.get("status") != "ok"
                or not isinstance(api_out.get("data"), dict)
                or api_out["data"].get("path") != "std::fs::read_to_string"):
            raise ValueError(f"relocated api query without stdlib failed: {api_out!r}")
        search_out = json.loads(run_query("search", "read text file", "--format", "json"))
        if (not isinstance(search_out, dict) or search_out.get("status") != "ok"
                or not isinstance(search_out.get("data"), dict)
                or not isinstance(search_out["data"].get("items"), list)
                or not search_out["data"]["items"]):
            raise ValueError(f"relocated search query without stdlib failed: {search_out!r}")
    finally:
        hidden.rename(std)
    run(*check)
    if native or build is not None:
        verify_native(tool, work / "native smoke", target=host_target)


def _sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as fh:
        while chunk := fh.read(1024 * 1024):
            digest.update(chunk)
    return digest.hexdigest()


def _copy_tree_regular_only(src: Path, dst: Path) -> None:
    if not src.is_dir():
        raise ValueError(f"expected directory {src}")
    for root, dirs, filenames in os.walk(src, followlinks=False):
        dirs.sort()
        filenames.sort()
        root_p = Path(root)
        for d in dirs:
            dp = root_p / d
            if dp.is_symlink():
                raise ValueError(f"refusing symlink directory in portable stage input: {dp}")
            (dst / dp.relative_to(src)).mkdir(parents=True, exist_ok=True)
        for name in filenames:
            fp = root_p / name
            st = fp.lstat()
            if not stat.S_ISREG(st.st_mode):
                raise ValueError(f"refusing non-regular file in portable stage input: {fp}")
            out = dst / fp.relative_to(src)
            out.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(fp, out)
            if os.name != "nt":
                mode = stat.S_IMODE(st.st_mode)
                out.chmod(0o755 if mode & 0o111 else 0o644)


def _classify_host_file(rel: str) -> tuple[str, str]:
    if rel in ("bin/agni", "bin/agni.exe"):
        return "compiler-cli", "agni"
    if rel.startswith("lib/agni/llvm/bin/"):
        return "host-tool", "llvm"
    if rel.startswith("lib/agni/llvm/lib/clang/"):
        return "clang-resource", "llvm"
    if rel.startswith("lib/agni/llvm/lib/"):
        return "host-lib", "llvm"
    if rel.startswith("lib/agni/vendor/"):
        return "vendor", "vendor"
    if rel.startswith("share/agni/stdlib/"):
        return "stdlib", "stdlib"
    if rel.startswith("share/agni/agents/"):
        return "agent-data", "agents"
    if rel.startswith("share/agni/debug/"):
        return "debug", "debug"
    if rel.startswith("share/licenses/"):
        return "license", "licenses"
    if rel in ("README.md", "LICENSE"):
        return "doc", "agni"
    return "asset", "agni"


def generate_portable_manifests(
    prefix: Path,
    target: str,
    *,
    compiler_build_id: str,
    version: str,
    llvm_version: str,
) -> tuple[dict, dict]:
    """Generate schema-1 host-files.json and toolchain.json for a staged portable root."""
    if target not in PORTABLE_HOST_SLUGS:
        raise ValueError(f"unsupported portable target {target!r}")
    _, ext = PORTABLE_HOST_SLUGS[target]
    windows = ext == "zip"
    host_os = "windows" if windows else "linux"
    host_arch = "aarch64" if "arm64" in target else "x86_64"

    # Collect host-files.json entries (exclude toolchain.json, host-files.json, share/agni/targets/**).
    host_entries: list[dict] = []
    for root, dirs, filenames in os.walk(prefix, followlinks=False):
        dirs.sort()
        filenames.sort()
        for name in filenames:
            fp = Path(root) / name
            st = fp.lstat()
            if not stat.S_ISREG(st.st_mode):
                raise ValueError(f"non-regular entry in portable prefix: {fp}")
            rel = fp.relative_to(prefix).as_posix()
            if rel in ("toolchain.json", "host-files.json") or rel.startswith("share/agni/targets/"):
                continue
            role, component = _classify_host_file(rel)
            is_exec = (
                rel in ("bin/agni", "bin/agni.exe")
                or rel.startswith("lib/agni/llvm/bin/")
                or (not windows and os.name != "nt" and bool(stat.S_IMODE(st.st_mode) & 0o111))
            )
            item: dict = {
                "path": rel,
                "size": st.st_size,
                "sha256": _sha256_file(fp),
                "role": role,
                "executable": is_exec,
                "component": component,
            }
            if rel in ("bin/agni", "bin/agni.exe") or rel.startswith("lib/agni/llvm/bin/"):
                try:
                    item["machine"] = detect_binary_machine(fp)
                except ValueError:
                    pass
            host_entries.append(item)
    host_entries.sort(key=lambda entry: entry["path"])

    host_files_doc = {"schema": PORTABLE_HOST_FILES_SCHEMA, "files": host_entries}
    hf_path = prefix / "host-files.json"
    hf_path.write_bytes(
        (json.dumps(host_files_doc, indent=2, sort_keys=True, ensure_ascii=False) + "\n").encode("utf-8")
    )
    hf_sha = _sha256_file(hf_path)

    # Locate bundled tool paths (relative POSIX only).
    def find_rel(*candidates: str) -> str | None:
        for cand in candidates:
            if (prefix / cand).is_file():
                return cand
        return None

    tools: dict[str, str] = {}
    role_candidates = {
        "llvm": ("lib/agni/llvm/bin/LLVM-C.dll", "lib/agni/llvm/lib/libLLVM-23.so", "lib/agni/llvm/lib/libLLVM.so"),
        "clang": ("lib/agni/llvm/bin/clang.exe", "lib/agni/llvm/bin/clang"),
        "lldElf": ("lib/agni/llvm/bin/ld.lld.exe", "lib/agni/llvm/bin/ld.lld"),
        "lldCoff": ("lib/agni/llvm/bin/lld-link.exe", "lib/agni/llvm/bin/lld-link"),
        "lldMinGW": ("lib/agni/llvm/bin/ld.lld.exe", "lib/agni/llvm/bin/ld.lld"),
        "ar": ("lib/agni/llvm/bin/llvm-ar.exe", "lib/agni/llvm/bin/llvm-ar"),
        "libclang": ("lib/agni/llvm/bin/libclang.dll", "lib/agni/llvm/lib/libclang.so"),
        "symbolizer": ("lib/agni/llvm/bin/llvm-symbolizer.exe", "lib/agni/llvm/bin/llvm-symbolizer"),
    }
    for role, cands in role_candidates.items():
        found = find_rel(*cands)
        if found is not None:
            tools[role] = found
    if not tools:
        raise ValueError("no bundled LLVM tools found under lib/agni/llvm/")

    # Resource dir (relative POSIX path).
    resource_dir = "lib/agni/llvm/lib/clang/23"
    clang_dir = prefix / "lib/agni/llvm/lib/clang"
    if clang_dir.is_dir():
        vers = sorted(p.name for p in clang_dir.iterdir() if p.is_dir())
        if vers:
            resource_dir = f"lib/agni/llvm/lib/clang/{vers[-1]}"

    # Bundled target SDK references.
    targets_dir = prefix / "share/agni/targets"
    targets_list: list[dict] = []
    sdk_schemas: set[int] = set()
    runtime_abis: set[int] = set()
    if targets_dir.is_dir():
        for tdir in sorted(targets_dir.iterdir(), key=lambda p: p.name):
            manifest_path = tdir / "target-sdk.json"
            if not tdir.is_dir() or not manifest_path.is_file():
                continue
            sdk_doc = json.loads(manifest_path.read_text(encoding="utf-8"))
            if type(sdk_doc.get("schema")) is int:
                sdk_schemas.add(sdk_doc["schema"])
            if type(sdk_doc.get("runtimeAbi")) is int:
                runtime_abis.add(sdk_doc["runtimeAbi"])
            targets_list.append(
                {
                    "profile": tdir.name,
                    "manifest": f"share/agni/targets/{tdir.name}/target-sdk.json",
                    "sha256": _sha256_file(manifest_path),
                }
            )
    if not targets_list:
        raise ValueError("portable prefix has no bundled target SDK under share/agni/targets/")

    slug, _ = PORTABLE_HOST_SLUGS[target]
    tc_doc = {
        "schema": PORTABLE_TOOLCHAIN_SCHEMA,
        "id": f"{version}-portable-{slug}-{compiler_build_id}",
        "compilerBuildId": compiler_build_id,
        "host": {"os": host_os, "arch": host_arch},
        "mode": "bundled",
        "defaultProfile": target,
        "llvm": {"version": llvm_version, "resourceDir": resource_dir},
        "tools": tools,
        "inventory": {"path": "host-files.json", "sha256": hf_sha},
        "sdkSchemas": sorted(sdk_schemas or {1, 2}),
        "runtimeAbis": sorted(runtime_abis or {1}),
        "features": ["native", "c-import", "c-source"],
        "mandatoryFeatures": ["native"],
        "targets": targets_list,
    }
    tc_path = prefix / "toolchain.json"
    tc_path.write_bytes(
        (json.dumps(tc_doc, indent=2, sort_keys=True, ensure_ascii=False) + "\n").encode("utf-8")
    )
    return tc_doc, host_files_doc


def _set_tree_readonly(root: Path, readonly: bool) -> list[tuple[Path, int]]:
    saved: list[tuple[Path, int]] = []
    if os.name == "nt":
        return saved
    for dirpath, dirnames, filenames in os.walk(root, topdown=False):
        for name in filenames:
            p = Path(dirpath) / name
            mode = stat.S_IMODE(p.lstat().st_mode)
            saved.append((p, mode))
            if readonly:
                p.chmod(mode & ~0o222)
        dp = Path(dirpath)
        mode = stat.S_IMODE(dp.lstat().st_mode)
        saved.append((dp, mode))
        if readonly:
            dp.chmod(mode & ~0o222)
    return saved


def _restore_modes(saved: list[tuple[Path, int]]) -> None:
    for p, mode in reversed(saved):
        try:
            p.chmod(mode)
        except OSError:
            pass


def verify_portable(
    prefix: Path,
    work: Path,
    *,
    expected_version: str | None = None,
    target: str | None = None,
) -> None:
    """Verify relocated portable prefix with empty developer PATH and read-only install."""
    host_target = target or detect_host_target()
    if host_target not in PORTABLE_HOST_SLUGS:
        raise ValueError(f"unsupported portable target: {host_target!r}")
    _, ext = PORTABLE_HOST_SLUGS[host_target]
    windows = ext == "zip"
    portable_staged_files(prefix, host_target, require_binary=True)

    tool = prefix / "bin" / ("agni.exe" if windows else "agni")
    env = {k: v for k, v in os.environ.items() if not k.upper().startswith("AGNI_")}
    for name in ("LIB", "LIBPATH", "INCLUDE", "CPATH", "C_INCLUDE_PATH", "CPLUS_INCLUDE_PATH",
                 "OBJC_INCLUDE_PATH", "LIBRARY_PATH", "LD_LIBRARY_PATH", "COMPILER_PATH",
                 "GCC_EXEC_PREFIX", "LINK", "_LINK_", "PKG_CONFIG_PATH", "PKG_CONFIG_LIBDIR",
                 "VCToolsInstallDir", "WindowsSdkDir", "VCINSTALLDIR"):
        env.pop(name, None)
    env.update(
        AGNI_DAEMON="off",
        AGNI_HOME=str(work / "portable-home"),
        AGNI_STD_CACHE=str(work / "portable-std-cache"),
        AGNI_PARTITION_CACHE=str(work / "portable-parts"),
    )
    env["PATH"] = str(Path(os.environ["SystemRoot"]) / "System32") if windows else "/usr/bin:/bin"

    saved_modes = _set_tree_readonly(prefix, True)
    try:
        def run(*args, want=0):
            result = subprocess.run([tool, *args], cwd=work, env=env, stdin=subprocess.DEVNULL,
                                    capture_output=True, timeout=300)
            if result.returncode != want:
                raise ValueError(f"portable {args}: exit {result.returncode}, expected {want}: "
                                 f"{result.stdout[:400]!r} {result.stderr[:400]!r}")
            return result.stdout

        if expected_version is not None:
            actual = run("--version").decode("utf-8").strip()
            if actual != f"agni {expected_version}":
                raise ValueError(f"expected agni {expected_version}, got {actual!r}")
        caps = json.loads(run("capabilities", "--format", "json"))
        if caps.get("component") != "agni" or caps.get("compiler") != "agni":
            raise ValueError("expected a unified portable Agni installation")
        if caps.get("portable_flavor") is not True:
            raise ValueError(f"expected portable_flavor=true, got {caps.get('portable_flavor')!r}")
        if caps.get("toolchain_mode") != "bundled":
            raise ValueError(f"expected toolchain_mode='bundled', got {caps.get('toolchain_mode')!r}")
        if caps.get("default_profile") != host_target:
            raise ValueError(
                f"expected default_profile={host_target!r}, got {caps.get('default_profile')!r}"
            )
        src = work / "portable_probe.agni"
        src.write_text(
            "module main;\nimport std::math;\nfn main(): i32 { if (math::PI > 3.0) { return 42; } return 1; }\n",
            encoding="utf-8",
        )
        out = work / ("portable_probe.exe" if windows else "portable_probe")
        # Zero-flag native build: must select host_target automatically via toolchain.json defaultProfile.
        run("build", src, "-o", out, "--format", "json")
        prog = subprocess.run([out], cwd=work, env=env, stdin=subprocess.DEVNULL,
                              capture_output=True, timeout=30)
        if prog.returncode != 42:
            raise ValueError(f"unexpected portable probe exit code {prog.returncode}: {prog.stderr[:400]!r}")
    finally:
        _restore_modes(saved_modes)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("cmake")
    parser.add_argument("build_dir", type=Path)
    parser.add_argument("prefix", type=Path)
    parser.add_argument("--config", default="")
    parser.add_argument("--flavor", choices=("legacy", "portable"), default="legacy",
                        help="distribution flavor (default: legacy)")
    parser.add_argument("--target", default="", help="target profile for portable flavor")
    parser.add_argument("--version", default="", help="release version string for portable manifests")
    parser.add_argument("--compiler-build-id", default="dev", help="compiler build ID for portable toolchain.json")
    parser.add_argument("--llvm-version", default="", help="LLVM version string for portable toolchain.json")
    parser.add_argument("--llvm-stage", type=Path, default=None,
                        help="staged host LLVM directory containing bin/ and lib/ (portable flavor)")
    parser.add_argument("--target-sdk", type=Path, default=None,
                        help="staged native target SDK directory containing target-sdk.json and files.json")
    parser.add_argument("--release", action="store_true", help="require full vendor stage and retain a fresh prefix")
    parser.add_argument("--native", action="store_true",
                        help="require native LLVM, linker and C interop smoke tests (implied by --release)")
    parser.add_argument("--skip-verify", action="store_true",
                        help="skip relocated smoke execution (manifest/layout verification only)")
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
            build_std_index(prefix, work)
            if args.flavor == "portable":
                host_target = args.target.strip() or detect_host_target()
                if host_target not in PORTABLE_HOST_SLUGS:
                    raise ValueError(f"unsupported portable target {host_target!r}")
                if args.llvm_stage is not None:
                    _copy_tree_regular_only(args.llvm_stage, prefix / "lib/agni/llvm")
                if args.target_sdk is not None:
                    _copy_tree_regular_only(args.target_sdk, prefix / "share/agni/targets" / host_target)
                # Portable archives carry target-specific vendors strictly inside the target SDK,
                # never in a flat host lib/agni/vendor tree.
                flat_vendor = prefix / "lib/agni/vendor"
                if flat_vendor.exists():
                    shutil.rmtree(flat_vendor)
                for doc_name in ("README.md", "LICENSE"):
                    dst = prefix / doc_name
                    if not dst.is_file():
                        src = ROOT / doc_name
                        if src.is_file():
                            shutil.copyfile(src, dst)
                        elif args.release:
                            raise ValueError(f"missing required release file {doc_name} at {src}")
                        else:
                            dst.write_text(f"Agni portable toolchain ({doc_name})\n", encoding="utf-8")
                ver = args.version.strip().lstrip("v") or "0.0.0"
                llvm_ver = args.llvm_version.strip() or os.environ.get("AGNI_LLVM_VERSION", "23")
                generate_portable_manifests(
                    prefix,
                    host_target,
                    compiler_build_id=args.compiler_build_id,
                    version=ver,
                    llvm_version=llvm_ver,
                )
                if args.skip_verify:
                    portable_staged_files(prefix, host_target, require_binary=True)
                else:
                    verify_portable(prefix, work, expected_version=args.version.strip().lstrip("v") or None,
                                    target=host_target)
            else:
                verify(prefix, work, args.build_dir if args.release else None, native=args.native)
            print(f"stage-install: verified {prefix}")
    except (OSError, ValueError, vendor_c.Refused, subprocess.SubprocessError) as exc:
        print(f"stage-install: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
