"""Integration tests for target CLI flags, target doctor, capabilities, --no-run manifest, and runner."""
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

HOST = "windows-x64" if os.name == "nt" else "linux-x64"
CROSS = "linux-arm64"


def require(condition, detail):
    if not condition:
        raise AssertionError(detail)


def run_cli(tool, cwd, *args, env=None, exit_code=None):
    merged = os.environ.copy()
    merged.setdefault("AGNI_DAEMON", "off")
    if env is not None:
        for k, v in env.items():
            if v is None:
                merged.pop(k, None)
            else:
                merged[k] = v
    proc = subprocess.run([str(tool), *args], cwd=cwd, env=merged, capture_output=True, text=True, timeout=120)
    if exit_code is not None:
        require(proc.returncode == exit_code, (args, proc.returncode, proc.stdout, proc.stderr))
    return proc


def make_fake_sdk(sdk_dir: Path, profile="linux-arm64", triple="aarch64-unknown-linux-gnu", schema=1,
                  abi="aapcs64", runtime_abi=1, include_roots=None, library_roots=None, raw_manifest=None,
                  with_files_json=True):
    sdk_dir.mkdir(parents=True, exist_ok=True)
    (sdk_dir / "sysroot" / "usr" / "include").mkdir(parents=True, exist_ok=True)
    (sdk_dir / "sysroot" / "usr" / "lib").mkdir(parents=True, exist_ok=True)
    builtins_rel = "lib/libagni_builtins.a"
    builtins_file = sdk_dir / builtins_rel
    builtins_file.parent.mkdir(parents=True, exist_ok=True)
    builtins_file.write_bytes(b"!<arch>\n")
    builtins_sha = hashlib.sha256(builtins_file.read_bytes()).hexdigest()
    rt_o0_rel = "lib/runtime-O0.o"
    rt_o0_file = sdk_dir / rt_o0_rel
    rt_o0_file.write_bytes(b"\x7fELF\x02\x01")
    rt_o0_sha = hashlib.sha256(rt_o0_file.read_bytes()).hexdigest()
    rt_o2_rel = "lib/runtime-O2.o"
    rt_o2_file = sdk_dir / rt_o2_rel
    rt_o2_file.write_bytes(b"\x7fELF\x02\x01")
    rt_o2_sha = hashlib.sha256(rt_o2_file.read_bytes()).hexdigest()
    if raw_manifest is not None:
        (sdk_dir / "target-sdk.json").write_text(raw_manifest, encoding="utf-8")
    else:
        manifest = {
            "schema": schema,
            "id": f"sdk-{profile}-v1",
            "profile": profile,
            "triple": triple,
            "abi": abi,
            "libc": "glibc",
            "cpu": "generic",
            "sysroot": "sysroot",
            "interpreter": "/lib/ld-linux-aarch64.so.1",
            "includeRoots": include_roots if include_roots is not None else ["sysroot/usr/include"],
            "libraryRoots": library_roots if library_roots is not None else ["sysroot/usr/lib"],
            "runtimeAbi": runtime_abi,
            "runtimeVariants": {
                "O0": {"path": rt_o0_rel, "sha256": rt_o0_sha, "pic": True},
                "O2": {"path": rt_o2_rel, "sha256": rt_o2_sha, "pic": True},
            },
            "builtins": {"path": builtins_rel, "sha256": builtins_sha, "pic": True},
            "inventory": "files.json",
        }
        (sdk_dir / "target-sdk.json").write_text(json.dumps(manifest), encoding="utf-8")
    if with_files_json:
        inv = {
            "schema": 1,
            "files": [
                {"path": builtins_rel, "sha256": builtins_sha, "size": builtins_file.stat().st_size, "kind": "file"},
                {"path": rt_o0_rel, "sha256": rt_o0_sha, "size": rt_o0_file.stat().st_size, "kind": "file"},
                {"path": rt_o2_rel, "sha256": rt_o2_sha, "size": rt_o2_file.stat().st_size, "kind": "file"},
            ],
        }
        (sdk_dir / "files.json").write_text(json.dumps(inv), encoding="utf-8")
    return sdk_dir


def test_capabilities(tool, work: Path):
    proc = run_cli(tool, work, "capabilities", "--format", "json", env={"AGNI_TARGET_SDK": None}, exit_code=0)
    require(not proc.stderr, proc.stderr)
    doc = json.loads(proc.stdout)
    require(doc["schema_version"] == "2.0", doc["schema_version"])
    require(doc["cross_compilation"] != "native_builds_unsupported", doc["cross_compilation"])
    require(doc["cross_compilation"] in ("sdk_required", "available"), doc["cross_compilation"])
    by_name = {t["name"]: t for t in doc["targets"]}
    require(HOST in by_name and CROSS in by_name, by_name.keys())
    host_caps = by_name[HOST]["capabilities"]
    require(host_caps["check"] is True and host_caps["objects"] is True, host_caps)
    require(host_caps["link"]["executable"] is True and host_caps["link"]["static"] is True
            and host_caps["link"]["shared"] is True, host_caps)
    require(host_caps["execution"]["direct"] is True and host_caps["provider"] == "host_native", host_caps)
    cross_caps = by_name[CROSS]["capabilities"]
    require(cross_caps["check"] is True and cross_caps["objects"] is True, cross_caps)
    require(cross_caps["execution"]["direct"] is False, cross_caps)
    require(cross_caps["sdk_required"] is True, cross_caps)


def test_target_doctor(tool, work: Path):
    # Host target
    proc = run_cli(tool, work, "target", "doctor", "--target", HOST, "--format", "json",
                   env={"AGNI_TARGET_SDK": None}, exit_code=0)
    doc = json.loads(proc.stdout)
    require(doc["schema"] == 1 and doc["host"] == HOST and doc["target"] == HOST, doc)
    require(doc["provider"] == "host_native" and doc["check"] is True and doc["objects"] is True, doc)
    require(doc["link"] == {"executable": True, "static": True, "shared": True}, doc)
    require(doc["execution"] == {"direct": True, "runner": "none"}, doc)

    # Unknown target still emits single valid JSON doc on stdout
    proc = run_cli(tool, work, "target", "doctor", "--target", "bogus-os-cpu", "--format", "json", exit_code=1)
    doc = json.loads(proc.stdout)
    require(doc["schema"] == 1 and any(r["reason"] == "target_unknown" for r in doc["reasons"]), doc)

    # Unknown subcommand and bad option emit valid JSON when --format json
    proc = run_cli(tool, work, "target", "nope", "--format", "json", exit_code=1)
    doc = json.loads(proc.stdout)
    require(doc["schema"] == 1 and doc["reasons"], doc)
    proc = run_cli(tool, work, "target", "doctor", "--bad-flag", "--format=json", exit_code=1)
    require(not proc.stderr, proc.stderr)
    doc = json.loads(proc.stdout)
    require(doc["schema"] == 1 and doc["reasons"], doc)
    for empty_arg in ("--target=", "--target-sdk="):
        proc = run_cli(tool, work, "target", "doctor", empty_arg, "--format=json", exit_code=1)
        require(not proc.stderr, proc.stderr)
        doc = json.loads(proc.stdout)
        require(doc["schema"] == 1 and doc["reasons"], (empty_arg, doc))

    # Missing SDK on foreign target
    proc = run_cli(tool, work, "target", "doctor", "--target", CROSS, "--format", "json",
                   env={"AGNI_TARGET_SDK": None}, exit_code=1)
    doc = json.loads(proc.stdout)
    require(doc["check"] is True and doc["objects"] is True and doc["link"]["executable"] is False, doc)
    require(any(r["reason"] == "sdk_missing" for r in doc["reasons"]), doc)

    # Precedence: CLI > env; env never overrides host target
    env_missing = str(work / "env-missing-sdk")
    cli_missing = str(work / "cli-missing-sdk")
    proc = run_cli(tool, work, "target", "doctor", "--target", CROSS, "--format", "json",
                   env={"AGNI_TARGET_SDK": env_missing}, exit_code=1)
    doc = json.loads(proc.stdout)
    require(doc["sdk"]["source"] == "env", doc["sdk"])

    proc = run_cli(tool, work, "target", "doctor", "--target", CROSS, "--target-sdk", cli_missing,
                   "--format", "json", env={"AGNI_TARGET_SDK": env_missing}, exit_code=1)
    doc = json.loads(proc.stdout)
    require(doc["sdk"]["source"] == "cli", doc["sdk"])

    proc = run_cli(tool, work, "target", "doctor", "--target", HOST, "--format", "json",
                   env={"AGNI_TARGET_SDK": env_missing}, exit_code=0)
    doc = json.loads(proc.stdout)
    require(doc["provider"] == "host_native" and doc["sdk"]["source"] == "none", doc)

    # Explicit --target-sdk mismatch on host target NEVER falls back to host_native
    arm_sdk = make_fake_sdk(work / "arm-sdk")
    proc = run_cli(tool, work, "target", "doctor", "--target", HOST, "--target-sdk", str(arm_sdk),
                   "--format", "json", exit_code=1)
    doc = json.loads(proc.stdout)
    require(doc["provider"] != "host_native", doc)
    require(any(r["reason"] == "sdk_target_mismatch" for r in doc["reasons"]), doc)

    # Negative manifest validation: duplicate key, bad schema, path traversal, case collision
    dup_raw = '{"schema":1,"schema":1,"profile":"linux-arm64","triple":"aarch64-unknown-linux-gnu"}'
    dup_sdk = make_fake_sdk(work / "dup-sdk", raw_manifest=dup_raw)
    proc = run_cli(tool, work, "target", "doctor", "--target", CROSS, "--target-sdk", str(dup_sdk),
                   "--format", "json", exit_code=1)
    doc = json.loads(proc.stdout)
    require(any("duplicate" in r.get("detail", "") for r in doc["reasons"]), doc)

    bad_schema_sdk = make_fake_sdk(work / "bad-schema-sdk", schema=99)
    proc = run_cli(tool, work, "target", "doctor", "--target", CROSS, "--target-sdk", str(bad_schema_sdk),
                   "--format", "json", exit_code=1)
    doc = json.loads(proc.stdout)
    require(any(r["reason"] == "unsupported_mode" for r in doc["reasons"]), doc)

    trav_sdk = make_fake_sdk(work / "trav-sdk", include_roots=["../escape"])
    proc = run_cli(tool, work, "target", "doctor", "--target", CROSS, "--target-sdk", str(trav_sdk),
                   "--format", "json", exit_code=1)
    doc = json.loads(proc.stdout)
    require(any(r["reason"] == "sysroot_incomplete" for r in doc["reasons"]), doc)

    case_sdk = make_fake_sdk(work / "case-sdk", include_roots=["sysroot/usr/include", "SYSROOT/USR/INCLUDE"])
    proc = run_cli(tool, work, "target", "doctor", "--target", CROSS, "--target-sdk", str(case_sdk),
                   "--format", "json", exit_code=1)
    doc = json.loads(proc.stdout)
    require(any(r["reason"] == "sysroot_incomplete" for r in doc["reasons"]), doc)

    # Schema v1 lock: reject non-int runtimeAbi and mismatched abi
    str_rt_sdk = make_fake_sdk(work / "str-rt-sdk", runtime_abi="agni-rt-v1")
    proc = run_cli(tool, work, "target", "doctor", "--target", CROSS, "--target-sdk", str(str_rt_sdk),
                   "--format", "json", exit_code=1)
    doc = json.loads(proc.stdout)
    require(any(r["reason"] == "sysroot_incomplete" for r in doc["reasons"]), doc)

    bad_abi_sdk = make_fake_sdk(work / "bad-abi-sdk", abi="gnu")
    proc = run_cli(tool, work, "target", "doctor", "--target", CROSS, "--target-sdk", str(bad_abi_sdk),
                   "--format", "json", exit_code=1)
    doc = json.loads(proc.stdout)
    require(any(r["reason"] == "sdk_target_mismatch" for r in doc["reasons"]), doc)

    # Schema v1 lock: reject files.json entry missing kind="file"
    nokind_sdk = make_fake_sdk(work / "nokind-sdk", with_files_json=False)
    bfile = nokind_sdk / "lib" / "libagni_builtins.a"
    (nokind_sdk / "files.json").write_text(
        json.dumps({"schema": 1, "files": [{"path": "lib/libagni_builtins.a",
                                            "sha256": hashlib.sha256(bfile.read_bytes()).hexdigest(),
                                            "size": bfile.stat().st_size}]}),
        encoding="utf-8",
    )
    proc = run_cli(tool, work, "target", "doctor", "--target", CROSS, "--target-sdk", str(nokind_sdk),
                   "--verify", "--format", "json", exit_code=1)
    doc = json.loads(proc.stdout)
    require(doc["verify"]["files_verified"] is False and any(r["reason"] == "sdk_changed" for r in doc["reasons"]), doc)

    # Schema v1 lock: reject non-hex sha256 and missing runtimeVariants file on disk
    badhex_sdk = make_fake_sdk(work / "badhex-sdk")
    m = json.loads((badhex_sdk / "target-sdk.json").read_text(encoding="utf-8"))
    m["runtimeVariants"]["O0"]["sha256"] = "z" * 64
    (badhex_sdk / "target-sdk.json").write_text(json.dumps(m), encoding="utf-8")
    proc = run_cli(tool, work, "target", "doctor", "--target", CROSS, "--target-sdk", str(badhex_sdk),
                   "--format", "json", exit_code=1)
    doc = json.loads(proc.stdout)
    require(any(r["reason"] == "runtime_variant_missing" for r in doc["reasons"]), doc)

    missing_var_sdk = make_fake_sdk(work / "missing-var-sdk")
    (missing_var_sdk / "lib" / "runtime-O0.o").unlink()
    proc = run_cli(tool, work, "target", "doctor", "--target", CROSS, "--target-sdk", str(missing_var_sdk),
                   "--format", "json", exit_code=1)
    doc = json.loads(proc.stdout)
    require(any(r["reason"] == "runtime_variant_missing" for r in doc["reasons"]), doc)

    # --verify detects tampered SDK file (sdk_changed)
    tamper_sdk = make_fake_sdk(work / "tamper-sdk")
    (tamper_sdk / "lib" / "libagni_builtins.a").write_bytes(b"TAMPERED")
    proc = run_cli(tool, work, "target", "doctor", "--target", CROSS, "--target-sdk", str(tamper_sdk),
                   "--verify", "--format", "json", exit_code=1)
    doc = json.loads(proc.stdout)
    require(doc["verify"]["requested"] is True and doc["verify"]["files_verified"] is False, doc)
    require(any(r["reason"] == "sdk_changed" for r in doc["reasons"]), doc)

    # --verify detects missing files.json
    nofiles_sdk = make_fake_sdk(work / "nofiles-sdk", with_files_json=False)
    proc = run_cli(tool, work, "target", "doctor", "--target", CROSS, "--target-sdk", str(nofiles_sdk),
                   "--verify", "--format", "json", exit_code=1)
    doc = json.loads(proc.stdout)
    require(doc["verify"]["files_verified"] is False and any(r["reason"] == "sdk_changed" for r in doc["reasons"]), doc)


def test_direct_file_cli(tool, work: Path):
    src = work / "main.agni"
    src.write_text("module main;\nfn main(): i32 { return 7; }\n", encoding="utf-8")

    # Cross check & --emit-obj need no SDK
    run_cli(tool, work, "check", str(src), "--target", CROSS, env={"AGNI_TARGET_SDK": None}, exit_code=0)
    obj_dir = work / "objs"
    run_cli(tool, work, "build", str(src), "--target", CROSS, "--emit-obj", "-o", str(obj_dir),
            env={"AGNI_TARGET_SDK": None}, exit_code=0)
    require(any(p.suffix == ".o" for p in obj_dir.iterdir()), "expected emitted .o file")

    # --cpu=native refused on foreign target
    proc = run_cli(tool, work, "check", str(src), "--target", CROSS, "--cpu=native", "--format", "json", exit_code=1)
    require("cpu_native_cross" in proc.stdout, proc.stdout)

    # Explicit --target-sdk missing NEVER falls back to host native
    missing = str(work / "missing-sdk")
    proc = run_cli(tool, work, "build", str(src), "--target-sdk", missing, "--format", "json", exit_code=1)
    require("sdk_missing" in proc.stdout, proc.stdout)

    # Explicit valid --target-sdk passes check and --emit-obj without demanding executable link
    valid_sdk = make_fake_sdk(work / "valid-check-sdk")
    run_cli(tool, work, "check", str(src), "--target", CROSS, "--target-sdk", str(valid_sdk), exit_code=0)
    run_cli(tool, work, "build", str(src), "--target", CROSS, "--target-sdk", str(valid_sdk),
            "--emit-obj", "-o", str(work / "objs-sdk"), exit_code=0)

    # AGNI_TARGET_SDK does NOT implicitly switch host target build
    exe = work / ("host_ok.exe" if os.name == "nt" else "host_ok")
    run_cli(tool, work, "build", str(src), "-o", str(exe), env={"AGNI_TARGET_SDK": missing}, exit_code=0)
    require(exe.exists(), "host native build should succeed despite AGNI_TARGET_SDK")

    # --runner rejected on check
    run_cli(tool, work, "check", str(src), "--runner", "qemu-user", "--format", "json", exit_code=1)

    # --runner qemu-user refused cleanly on Windows
    if os.name == "nt":
        proc = run_cli(tool, work, "run", str(src), "--runner", "qemu-user", exit_code=1)
        require("unsupported_mode" in proc.stdout or "unsupported_mode" in proc.stderr, proc.stdout + proc.stderr)


def test_project_no_run_manifest(tool, work: Path):
    proj = work / "proj"
    run_cli(tool, work, "new", str(proj), exit_code=0)
    (proj / "src" / "main.agni").write_text(
        "module main;\nfn add(a: i32, b: i32): i32 { return a + b; }\n"
        "test \"adds\" { assert(add(2, 3) == 5); }\n"
        "fn main(): i32 { return 0; }\n",
        encoding="utf-8",
    )
    tests_dir = proj / "tests"
    tests_dir.mkdir(exist_ok=True)
    # Test program panics if executed; --no-run MUST NOT execute it.
    (tests_dir / "no_exec.agni").write_text(
        "module no_exec;\nfn main(): i32 { return 99; }\n",
        encoding="utf-8",
    )

    proc = run_cli(tool, proj, "test", "--no-run", "--format", "json", env={"AGNI_TARGET_SDK": None}, exit_code=0)
    doc = json.loads(proc.stdout)
    require(doc["schema"] == 1 and doc["target"] == HOST, doc)
    require(doc["triple"] and doc["profile"] == "dev" and doc["build_id"] and doc["runtime_id"], doc)
    require(len(doc["tests"]) >= 2, doc["tests"])

    build_root = proj / ".agni" / "build"
    abs_win_re = re.compile(r"^[A-Za-z]:[\\/]")
    for t in doc["tests"]:
        exe_rel = t["executable"]
        require(not exe_rel.startswith("/") and not exe_rel.startswith("\\") and not abs_win_re.match(exe_rel), exe_rel)
        require("\\" not in exe_rel and ".." not in exe_rel.split("/"), exe_rel)
        require(t["cwd"] == ".", t)
        require(t["mode"] == "0755", t)
        require(t["timeout_ms"] > 0, t)
        require(len(t["sha256"]) == 64, t)
        for arg in t["argv"]:
            require(not arg.startswith("/") and not abs_win_re.match(arg), arg)
        if t["kind"] == "unit":
            require("--agni-test-run" not in t["argv"], t["argv"])
        actual_path = build_root / exe_rel
        require(actual_path.is_file(), f"missing built binary {actual_path}")
        require(hashlib.sha256(actual_path.read_bytes()).hexdigest() == t["sha256"], f"digest mismatch for {exe_rel}")

    # Verify the emitted unit argv actually executes unit tests (failing test must exit nonzero).
    fail_proj = work / "fail_proj"
    run_cli(tool, work, "new", str(fail_proj), exit_code=0)
    (fail_proj / "src" / "main.agni").write_text(
        "module main;\ntest \"fails\" { assert(false); }\nfn main(): i32 { return 0; }\n",
        encoding="utf-8",
    )
    proc = run_cli(tool, fail_proj, "test", "--no-run", "--format", "json", env={"AGNI_TARGET_SDK": None}, exit_code=0)
    fdoc = json.loads(proc.stdout)
    unit_entries = [t for t in fdoc["tests"] if t["kind"] == "unit"]
    require(len(unit_entries) == 1, fdoc)
    u = unit_entries[0]
    require("--agni-test-run" not in u["argv"], u["argv"])
    unit_bin = fail_proj / ".agni" / "build" / u["executable"]
    exec_proc = subprocess.run([str(unit_bin), *u["argv"][1:]], cwd=fail_proj / ".agni" / "build",
                               capture_output=True, text=True, timeout=60)
    require(exec_proc.returncode != 0, (exec_proc.returncode, exec_proc.stdout, exec_proc.stderr))

    # Invalid flag combinations
    run_cli(tool, proj, "test", "--no-run", "--list", "--format", "json", exit_code=1)
    run_cli(tool, proj, "test", "--no-run", "--runner=qemu-user", "--format", "json", exit_code=1)
    missing = str(work / "proj-missing-sdk")
    proc = run_cli(tool, proj, "build", "--target", CROSS, f"--target-sdk={missing}", "--format", "json", exit_code=1)
    require("sdk_missing" in proc.stdout, proc.stdout)
    # Note: space-separated `--runner qemu-user` / `--target-sdk PATH` on project
    # commands require Wave 2 adding "--runner"/"--target-sdk" to CommandRoute.cpp.
    if os.name == "nt":
        proc = run_cli(tool, proj, "run", "--runner=qemu-user", "--format", "json", exit_code=1)
        require("unsupported_mode" in proc.stdout or "unsupported_mode" in proc.stderr, proc.stdout + proc.stderr)


if __name__ == "__main__":
    if len(sys.argv) != 2:
        raise SystemExit("usage: test_target_cli.py <path-to-agni>")
    tool = Path(sys.argv[1]).resolve()
    require(tool.is_file(), f"compiler not found: {tool}")
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp)
        test_capabilities(tool, work)
        test_target_doctor(tool, work)
        test_direct_file_cli(tool, work)
        test_project_no_run_manifest(tool, work)
    print("test_target_cli: OK")
